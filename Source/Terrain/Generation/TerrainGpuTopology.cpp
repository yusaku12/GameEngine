#include "Pch.h"
#include "Terrain\Generation\TerrainGpuMesh.h"
#include "Terrain\Data\Heightmap.h"
#include "Terrain\Generation\TerrainBuild.h"
#include "Assets\Model\Resource\ModelResource.h"
#include "Core\Logging\Logger.h"
#include <limits>

namespace Engine
{
	namespace
	{
		struct ChunkSnapshot
		{
			std::uint32_t x, z, cellsX, cellsZ;
			Vector3 minimum;
			std::uint32_t offset;
			Vector3 maximum;
			std::uint32_t count;
			std::uint32_t levelCount;
			std::array<std::uint32_t, 3> padding;
			std::array<TerrainLodRange, 5> levels;
		};
		static_assert(sizeof(ChunkSnapshot) == TerrainGpuMeshData::CHUNK_METADATA_STRIDE && offsetof(ChunkSnapshot, levels) == 64);

		std::uint32_t chunkIndexCount(const std::uint32_t cellsX, const std::uint32_t cellsZ,
			const TerrainLodSettings& lod) noexcept
		{
			// Match TerrainTopology.hlsl totalSize so the index buffer can be allocated before dispatch.
			std::uint32_t total = cellsX * cellsZ * 6;
			std::uint32_t previous = total;
			if (!lod.enabled || cellsX <= 2 || cellsZ <= 2)
				return total;
			for (std::uint32_t level = 1; level <= lod.maxLevel; ++level)
			{
				const auto step = 1u << level;
				const auto innerX = (cellsX - 3) / step + 1;
				const auto innerZ = (cellsZ - 3) / step + 1;
				const auto count = (2 * innerX * innerZ + 2 * (cellsX + innerX + cellsZ + innerZ)) * 3;
				if (count >= previous)
					break;
				total += count;
				previous = count;
			}
			return total;
		}

		D3D12_RESOURCE_DESC topologyBuffer(const std::uint64_t bytes)
		{
			D3D12_RESOURCE_DESC description{};
			description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			description.Width = bytes;
			description.Height = 1;
			description.DepthOrArraySize = 1;
			description.MipLevels = 1;
			description.SampleDesc = { 1, 0 };
			description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			return description;
		}
	}

	bool TerrainGpuMesh::generateChunks(ModelResource& model, TerrainGpuMeshData& gpu,
		const TerrainChunkSettings& chunks, const TerrainLodSettings& lod,
		std::vector<TerrainChunk>& metadata, TerrainLodSnapshot& snapshot,
		const std::atomic<bool>* cancelled, TerrainGpuMetrics* metrics, const bool cpuSnapshot)
	{
		const std::scoped_lock lock(m_mutex);
		const auto stopped = [&] { return cancelled && cancelled->load(std::memory_order_acquire); };
		if (stopped())
			return false;
		if (!m_available.load(std::memory_order_acquire) || !drain()
			|| !validateTerrainChunkSettings(chunks) || !validateTerrainLodSettings(lod))
		{
			LOG_ERROR("[TerrainTopology] GPU backend or topology settings are invalid.");
			return false;
		}
		const auto width = gpu.gridWidth;
		const auto height = width == 0 ? 0 : gpu.vertexCount / width;
		if (width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| gpu.vertexCount != width * height || !gpu.resource || !gpu.resource->get()
			|| gpu.resource->getDescription().Width < static_cast<std::uint64_t>(gpu.vertexCount) * sizeof(ModelVertex)
			|| (cpuSnapshot && (model.meshes.size() != 1 || model.meshes[0].vertices.size() != gpu.vertexCount
				|| model.meshes[0].indices.size() != static_cast<std::size_t>(width - 1) * (height - 1) * 6)))
		{
			LOG_ERROR("[TerrainTopology] Expected a matching complete CPU/GPU terrain grid.");
			return false;
		}
		const auto columns = (width - 2) / chunks.cellsPerChunk + 1;
		const auto rows = (height - 2) / chunks.cellsPerChunk + 1;
		const auto count = columns * rows;
		const auto metadataBytes = static_cast<std::uint64_t>(count) * sizeof(ChunkSnapshot);
		std::uint64_t indexCount = 0;
		for (std::uint32_t z = 0; z < rows; ++z)
			for (std::uint32_t x = 0; x < columns; ++x)
				indexCount += chunkIndexCount(std::min(chunks.cellsPerChunk, width - 1 - x * chunks.cellsPerChunk),
					std::min(chunks.cellsPerChunk, height - 1 - z * chunks.cellsPerChunk), lod);
		const auto indexBytes = indexCount * sizeof(std::uint32_t);
		if (indexCount == 0 || indexBytes > (std::numeric_limits<UINT>::max)())
		{
			LOG_ERROR("[TerrainTopology] Chunk index buffer exceeds DirectX 12 view limits.");
			return false;
		}
		const std::array recipe{ width, height, chunks.cellsPerChunk, lod.maxLevel, lod.enabled ? 1u : 0u,
			static_cast<std::uint32_t>(indexCount) };
		m_chunkMetadata = std::make_shared<DX12Resource>();
		m_chunkOutput = std::make_shared<DX12Resource>();
		if (!m_chunkMetadata->initialize(*m_device.Get(), { .description = topologyBuffer(metadataBytes) })
			|| !m_chunkOutput->initialize(*m_device.Get(), { .description = topologyBuffer(indexBytes) })
			|| !m_readback.initialize(*m_device.Get(), m_fence, metadataBytes + (cpuSnapshot ? indexBytes : 0)))
			return false;

		std::chrono::steady_clock::duration readbackTime{};
		const auto submit = [&]()
			{
				if (!m_commands.close())
				{
					m_available.store(false, std::memory_order_release);
					return false;
				}
				if (stopped())
					return false;
				ID3D12CommandList* lists[]{ m_commands.getForExecution() };
				if (!m_queue.execute(lists))
					return false;
				m_submitted = true;
				m_input = gpu.resource;
				const auto waitStart = std::chrono::steady_clock::now();
				m_pendingFence = m_fence.signal(*m_queue.get());
				if (!m_pendingFence || !m_commands.markSubmitted(m_pendingFence)
					|| !m_readback.markPending(m_pendingFence) || !drain())
				{
					m_available.store(false, std::memory_order_release);
					LOG_ERROR("[TerrainTopology] Failed to retire topology generation.");
					return false;
				}
				readbackTime += std::chrono::steady_clock::now() - waitStart;
				return !stopped();
			};
		const auto abortRecording = [&]()
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				return false;
			};
		if (!m_commands.begin(m_fence))
			return false;
		if (!m_chunkPipeline.bind(m_commands)
			|| !m_chunkMetadata->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return abortRecording();
		auto* native = m_commands.getForRecording();
		native->SetComputeRoot32BitConstants(0, static_cast<UINT>(recipe.size()), recipe.data(), 0);
		native->SetComputeRootShaderResourceView(1, gpu.resource->get()->GetGPUVirtualAddress());
		native->SetComputeRootUnorderedAccessView(3, m_chunkMetadata->get()->GetGPUVirtualAddress());
		native->Dispatch(count, 1, 1);
		if (!m_chunkMetadata->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !m_indexPipeline.bind(m_commands)
			|| !m_chunkOutput->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return abortRecording();
		native->SetComputeRoot32BitConstants(0, static_cast<UINT>(recipe.size()), recipe.data(), 0);
		native->SetComputeRootShaderResourceView(2, m_chunkMetadata->get()->GetGPUVirtualAddress());
		native->SetComputeRootUnorderedAccessView(4, m_chunkOutput->get()->GetGPUVirtualAddress());
		native->Dispatch(count, 1, 1);
		if (!m_chunkMetadata->transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
			return abortRecording();
		native->CopyBufferRegion(m_readback.get(), 0, m_chunkMetadata->get(), 0, metadataBytes);
		if (cpuSnapshot)
		{
			if (!m_chunkOutput->transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
				return abortRecording();
			native->CopyBufferRegion(m_readback.get(), metadataBytes, m_chunkOutput->get(), 0, indexBytes);
		}
		if (!m_chunkOutput->transition(m_commands, D3D12_RESOURCE_STATE_COMMON)
			|| !m_chunkMetadata->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
			return abortRecording();
		if (!submit())
			return false;
		std::vector<ChunkSnapshot> cpuChunks(count);
		auto copyStart = std::chrono::steady_clock::now();
		if (!m_readback.read(std::as_writable_bytes(std::span(cpuChunks))))
			return false;
		readbackTime += std::chrono::steady_clock::now() - copyStart;
		if (metrics)
		{
			metrics->bytes += metadataBytes;
			++metrics->count;
			metrics->milliseconds += std::chrono::duration<double, std::milli>(readbackTime).count();
		}
		readbackTime = {};
		std::uint32_t total = 0;
		for (std::size_t i = 0; i < cpuChunks.size(); ++i)
		{
			const auto& chunk = cpuChunks[i];
			if (chunk.x != (i % columns) * chunks.cellsPerChunk || chunk.z != (i / columns) * chunks.cellsPerChunk
				|| chunk.cellsX != std::min(chunks.cellsPerChunk, width - 1 - chunk.x)
				|| chunk.cellsZ != std::min(chunks.cellsPerChunk, height - 1 - chunk.z)
				|| chunk.levelCount == 0 || chunk.levelCount > 5 || chunk.offset != total
				|| chunk.count > static_cast<std::uint64_t>(chunk.cellsX) * chunk.cellsZ * 30
				|| !std::isfinite(chunk.minimum.x) || !std::isfinite(chunk.minimum.y) || !std::isfinite(chunk.minimum.z)
				|| !std::isfinite(chunk.maximum.x) || !std::isfinite(chunk.maximum.y) || !std::isfinite(chunk.maximum.z)
				|| chunk.minimum.x > chunk.maximum.x || chunk.minimum.y > chunk.maximum.y || chunk.minimum.z > chunk.maximum.z)
			{
				LOG_ERROR("[TerrainTopology] Invalid GPU chunk metadata at {}.", i);
				return false;
			}
			std::uint32_t end = 0;
			for (std::uint32_t level = 0; level < chunk.levelCount; ++level)
			{
				const auto range = chunk.levels[level];
				if (range.start != end || range.count == 0 || range.count % 3
					|| range.start > chunk.count || range.count > chunk.count - range.start)
				{
					LOG_ERROR("[TerrainTopology] Invalid GPU LOD range.");
					return false;
				}
				end += range.count;
			}
			if (end != chunk.count || chunk.levels[0].count != chunk.cellsX * chunk.cellsZ * 6)
			{
				LOG_ERROR("[TerrainTopology] Incomplete GPU chunk topology.");
				return false;
			}
			total += chunk.count;
		}
		if (total != indexCount)
		{
			LOG_ERROR("[TerrainTopology] GPU index count does not match the allocated buffer.");
			return false;
		}
		std::vector<std::uint32_t> cpuIndices;
		if (cpuSnapshot)
		{
			cpuIndices.resize(total);
			copyStart = std::chrono::steady_clock::now();
			if (!m_readback.read(std::as_writable_bytes(std::span(cpuIndices)), metadataBytes))
				return false;
			readbackTime += std::chrono::steady_clock::now() - copyStart;
			if (metrics)
			{
				metrics->bytes += indexBytes;
				++metrics->count;
				metrics->milliseconds += std::chrono::duration<double, std::milli>(readbackTime).count();
			}
		}
		if (!m_readback.finalize())
			return false;
		ModelResource replacement;
		replacement.boundingBox = model.boundingBox;
		replacement.boundingSphere = model.boundingSphere;
		ModelNode node;
		node.name = "Terrain";
		TerrainLodSnapshot lodSnapshot;
		lodSnapshot.settings = lod;
		std::vector<TerrainChunk> chunkMetadata;
		std::vector<D3D12_INDEX_BUFFER_VIEW> views;
		if (cpuSnapshot)
			replacement.meshes.reserve(count);
		chunkMetadata.reserve(count);
		lodSnapshot.chunks.reserve(count);
		views.reserve(count);
		for (std::uint32_t i = 0; i < count; ++i)
		{
			if (stopped())
				return false;
			const auto& chunk = cpuChunks[i];
			MeshResource mesh;
			mesh.boundingBox = makeAABB(chunk.minimum, chunk.maximum);
			mesh.boundingBox.Extents = Vector3::Max(chunk.maximum - Vector3(mesh.boundingBox.Center),
				Vector3(mesh.boundingBox.Center) - chunk.minimum);
			mesh.boundingSphere = BoundingSphere(mesh.boundingBox.Center, Vector3(mesh.boundingBox.Extents).Length());
			if (cpuSnapshot)
			{
				mesh.name = "Terrain " + std::to_string(i % columns) + "," + std::to_string(i / columns);
				const auto stride = chunk.cellsX + 1;
				mesh.vertices.reserve(static_cast<std::size_t>(stride) * (chunk.cellsZ + 1));
				for (std::uint32_t z = 0; z <= chunk.cellsZ; ++z)
				{
					const auto first = model.meshes[0].vertices.begin() + static_cast<std::size_t>(chunk.z + z) * width + chunk.x;
					mesh.vertices.insert(mesh.vertices.end(), first, first + stride);
				}
				mesh.indices.reserve(chunk.count);
				for (const auto global : std::span(cpuIndices).subspan(chunk.offset, chunk.count))
				{
					if (global >= gpu.vertexCount || global % width < chunk.x || global % width > chunk.x + chunk.cellsX
						|| global / width < chunk.z || global / width > chunk.z + chunk.cellsZ)
					{
						LOG_ERROR("[TerrainTopology] GPU index is outside its chunk.");
						return false;
					}
					mesh.indices.push_back((global / width - chunk.z) * stride + global % width - chunk.x);
				}
				mesh.subMeshes.push_back({ .indexCount = chunk.levels[0].count });
				node.meshIndices.push_back(i);
			}
			chunkMetadata.push_back({ i % columns, i / columns, chunk.x, chunk.z, chunk.cellsX, chunk.cellsZ, i, mesh.boundingBox });
			lodSnapshot.chunks.push_back({ chunk.levels, chunk.levelCount });
			views.push_back({ m_chunkOutput->get()->GetGPUVirtualAddress() + static_cast<std::uint64_t>(chunk.offset) * 4,
				chunk.count * 4, DXGI_FORMAT_R32_UINT });
			if (cpuSnapshot)
				replacement.meshes.push_back(std::move(mesh));
		}
		if (stopped())
			return false;
		if (cpuSnapshot)
			replacement.nodes.push_back(std::move(node));
		model = std::move(replacement);
		metadata = std::move(chunkMetadata);
		snapshot = std::move(lodSnapshot);
		gpu.chunkIndexResource = m_chunkOutput;
		gpu.chunkCount = count;
		gpu.chunkIndexBufferViews = std::move(views);
		gpu.chunkDrawIndexBufferView = { m_chunkOutput->get()->GetGPUVirtualAddress(),
			static_cast<UINT>(indexBytes), DXGI_FORMAT_R32_UINT };
		gpu.chunkMetadataResource = m_chunkMetadata;
		gpu.lodSettings = lod;
		m_chunkOutput.reset();
		m_chunkMetadata.reset();
		return true;
	}
}
