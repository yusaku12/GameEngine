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

		bool validateChunkSnapshots(const std::span<const ChunkSnapshot> cpuChunks, const std::uint32_t width,
			const std::uint32_t height, const TerrainChunkSettings& chunks, const std::uint64_t indexCount)
		{
			const auto columns = (width - 2) / chunks.cellsPerChunk + 1;
			const auto rows = (height - 2) / chunks.cellsPerChunk + 1;
			if (cpuChunks.size() != static_cast<std::size_t>(columns) * rows)
			{
				LOG_ERROR("[TerrainTopology] Invalid GPU chunk metadata count.");
				return false;
			}
			std::uint64_t total = 0;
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
			return true;
		}
	}

	bool TerrainGpuMesh::recordChunks(const TerrainGpuMeshData& gpu,
		const TerrainChunkSettings& chunks, const TerrainLodSettings& lod, const bool cpuSnapshot,
		const TerrainGpuHeightData* sculptSource, const TerrainSculptBounds* sculptBounds, const bool erosion)
	{
		if ((sculptSource != nullptr) != (sculptBounds != nullptr))
		{
			LOG_ERROR("[TerrainTopology] GPU sculpt comparison requires both source and bounds.");
			return false;
		}
		if (!validateTerrainChunkSettings(chunks) || !validateTerrainLodSettings(lod))
		{
			LOG_ERROR("[TerrainTopology] GPU backend or topology settings are invalid.");
			return false;
		}
		const auto width = gpu.gridWidth;
		const auto height = width == 0 ? 0 : gpu.vertexCount / width;
		if (width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| gpu.vertexCount != width * height || !gpu.resource || !gpu.resource->get()
			|| gpu.resource->getDescription().Width < static_cast<std::uint64_t>(gpu.vertexCount) * sizeof(ModelVertex))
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
		const std::uint32_t zero = 0;
		try
		{
			m_chunkMetadata = std::make_shared<DX12Resource>();
			m_chunkOutput = std::make_shared<DX12Resource>();
			if (!m_chunkMetadata->initialize(*m_device.Get(), { .description = topologyBuffer(metadataBytes) })
				|| !m_chunkOutput->initialize(*m_device.Get(), { .description = topologyBuffer(indexBytes) })
				|| !m_topologyStatus.initialize(*m_device.Get(), { .description = topologyBuffer(sizeof(zero)) })
				|| !m_topologyStatusUpload.initialize(*m_device.Get(), m_fence, sizeof(zero))
				|| !m_topologyStatusUpload.write(std::as_bytes(std::span(&zero, 1)))
				|| !m_readback.initialize(*m_device.Get(), m_fence,
					sizeof(zero) + (cpuSnapshot ? metadataBytes + indexBytes : 0)))
				return false;
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TerrainTopology] Cannot allocate topology recording resources.");
			return false;
		}

		if (!gpu.resource->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !m_topologyStatus.transition(m_commands, D3D12_RESOURCE_STATE_COPY_DEST))
			return false;
		m_commands.getForRecording()->CopyBufferRegion(m_topologyStatus.get(), 0, m_topologyStatusUpload.get(), 0, sizeof(zero));
		if (!m_topologyStatus.transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| (sculptSource && !recordSculptComparison(gpu, *sculptSource, *sculptBounds))
			|| (erosion && !recordErosionValidation())
			|| !m_chunkPipeline.bind(m_commands)
			|| !m_chunkMetadata->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		auto* native = m_commands.getForRecording();
		native->SetComputeRoot32BitConstants(0, static_cast<UINT>(recipe.size()), recipe.data(), 0);
		native->SetComputeRootShaderResourceView(1, gpu.resource->get()->GetGPUVirtualAddress());
		native->SetComputeRootUnorderedAccessView(3, m_chunkMetadata->get()->GetGPUVirtualAddress());
		native->SetComputeRootUnorderedAccessView(5, m_topologyStatus.get()->GetGPUVirtualAddress());
		native->Dispatch(count, 1, 1);
		D3D12_RESOURCE_BARRIER statusBarrier{};
		statusBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		statusBarrier.UAV.pResource = m_topologyStatus.get();
		native->ResourceBarrier(1, &statusBarrier);
		if (!m_chunkMetadata->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !m_indexPipeline.bind(m_commands)
			|| !m_chunkOutput->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		native->SetComputeRoot32BitConstants(0, static_cast<UINT>(recipe.size()), recipe.data(), 0);
		native->SetComputeRootShaderResourceView(2, m_chunkMetadata->get()->GetGPUVirtualAddress());
		native->SetComputeRootUnorderedAccessView(4, m_chunkOutput->get()->GetGPUVirtualAddress());
		native->SetComputeRootUnorderedAccessView(5, m_topologyStatus.get()->GetGPUVirtualAddress());
		native->Dispatch(count, 1, 1);
		if (!m_topologyStatus.transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
			return false;
		native->CopyBufferRegion(m_readback.get(), 0, m_topologyStatus.get(), 0, sizeof(zero));
		if (cpuSnapshot)
		{
			if (!m_chunkMetadata->transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE)
				|| !m_chunkOutput->transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
				return false;
			native->CopyBufferRegion(m_readback.get(), sizeof(zero), m_chunkMetadata->get(), 0, metadataBytes);
			native->CopyBufferRegion(m_readback.get(), sizeof(zero) + metadataBytes, m_chunkOutput->get(), 0, indexBytes);
		}
		if (!m_chunkOutput->transition(m_commands, D3D12_RESOURCE_STATE_COMMON)
			|| !m_chunkMetadata->transition(m_commands, D3D12_RESOURCE_STATE_COMMON)
			|| !gpu.resource->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
			return false;
		return true;
	}

	bool TerrainGpuMesh::validateTopology(TerrainGpuMetrics* metrics, bool* modified)
	{
		std::uint32_t status = 0;
		const auto copyStart = std::chrono::steady_clock::now();
		if (!m_readback.read(std::as_writable_bytes(std::span(&status, 1))))
			return false;
		recordTerrainReadback(TerrainReadbackKind::TopologyStatus, sizeof(status), metrics);
		if (metrics)
		{
			metrics->milliseconds += std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - copyStart).count();
		}
		// The high bit carries GPU sculpt change detection; every other bit remains a validation failure.
		const auto errors = modified ? status & 0x7FFFFFFFu : status;
		if (errors != 0)
		{
			LOG_ERROR("[TerrainTopology] GPU topology validation failed (flags 0x{:X}).", errors);
			return false;
		}
		if (!m_topologyStatusUpload.finalize())
		{
			LOG_ERROR("[TerrainTopology] Cannot retire topology validation resources.");
			return false;
		}
		m_topologyStatus.finalize();
		if (modified)
			*modified = (status & 0x80000000u) != 0;
		return true;
	}

	bool TerrainGpuMesh::publishTopology(TerrainGpuMeshData& gpu, const TerrainLodSettings& lod)
	{
		if (!m_readback.finalize())
			return false;
		gpu.chunkIndexResource = m_chunkOutput;
		gpu.chunkCount = static_cast<std::uint32_t>(m_chunkMetadata->getDescription().Width / sizeof(ChunkSnapshot));
		gpu.chunkDrawIndexBufferView = { m_chunkOutput->get()->GetGPUVirtualAddress(),
			static_cast<UINT>(m_chunkOutput->getDescription().Width), DXGI_FORMAT_R32_UINT };
		gpu.chunkMetadataResource = m_chunkMetadata;
		gpu.lodSettings = lod;
		m_chunkOutput.reset();
		m_chunkMetadata.reset();
		return true;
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
		if (!m_available.load(std::memory_order_acquire) || !drain())
		{
			LOG_ERROR("[TerrainTopology] GPU backend is unavailable.");
			return false;
		}
		const auto width = gpu.gridWidth;
		const auto height = width == 0 ? 0 : gpu.vertexCount / width;
		if (cpuSnapshot && (width < 2 || height < 2 || model.meshes.size() != 1
			|| model.meshes[0].vertices.size() != gpu.vertexCount
			|| model.meshes[0].indices.size() != static_cast<std::size_t>(width - 1) * (height - 1) * 6))
		{
			LOG_ERROR("[TerrainTopology] Expected a matching complete CPU terrain grid.");
			return false;
		}
		if (!m_commands.begin(m_fence))
			return false;
		if (!recordChunks(gpu, chunks, lod, cpuSnapshot))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			return false;
		}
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
			|| !m_topologyStatusUpload.markUsed(m_pendingFence)
			|| !m_readback.markPending(m_pendingFence) || !drain())
		{
			m_available.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainTopology] Failed to retire topology generation.");
			return false;
		}
		const auto wait = std::chrono::steady_clock::now() - waitStart;
		if (metrics)
		{
			++metrics->submissionCount;
			metrics->submissionWaitMilliseconds += std::chrono::duration<double, std::milli>(wait).count();
			metrics->milliseconds += std::chrono::duration<double, std::milli>(wait).count();
		}
		if (stopped() || !validateTopology(metrics))
			return false;
		if (!cpuSnapshot)
		{
			if (!publishTopology(gpu, lod))
				return false;
			metadata.clear();
			snapshot = {};
			snapshot.settings = lod;
			return true;
		}
		const auto columns = (width - 2) / chunks.cellsPerChunk + 1;
		const auto count = static_cast<std::uint32_t>(m_chunkMetadata->getDescription().Width / sizeof(ChunkSnapshot));
		const auto metadataBytes = m_chunkMetadata->getDescription().Width;
		const auto indexBytes = m_chunkOutput->getDescription().Width;
		const auto indexCount = indexBytes / sizeof(std::uint32_t);
		const std::uint32_t zero = 0;
		std::chrono::steady_clock::duration readbackTime{};
		std::vector<ChunkSnapshot> cpuChunks(count);
		auto copyStart = std::chrono::steady_clock::now();
		if (!m_readback.read(std::as_writable_bytes(std::span(cpuChunks)), sizeof(zero)))
			return false;
		recordTerrainReadback(TerrainReadbackKind::ChunkMetadata, metadataBytes, metrics);
		if (metrics)
		{
			metrics->milliseconds += std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - copyStart).count();
		}
		if (!validateChunkSnapshots(cpuChunks, width, height, chunks, indexCount))
			return false;
		std::vector<std::uint32_t> cpuIndices;
		if (cpuSnapshot)
		{
			cpuIndices.resize(static_cast<std::size_t>(indexCount));
			copyStart = std::chrono::steady_clock::now();
			if (!m_readback.read(std::as_writable_bytes(std::span(cpuIndices)), sizeof(zero) + metadataBytes))
				return false;
			readbackTime += std::chrono::steady_clock::now() - copyStart;
			recordTerrainReadback(TerrainReadbackKind::LodIndices, indexBytes, metrics);
			if (metrics)
			{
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
		if (cpuSnapshot)
			replacement.meshes.reserve(count);
		chunkMetadata.reserve(count);
		lodSnapshot.chunks.reserve(count);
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
		gpu.chunkDrawIndexBufferView = { m_chunkOutput->get()->GetGPUVirtualAddress(),
			static_cast<UINT>(indexBytes), DXGI_FORMAT_R32_UINT };
		gpu.chunkMetadataResource = m_chunkMetadata;
		gpu.lodSettings = lod;
		m_chunkOutput.reset();
		m_chunkMetadata.reset();
		return true;
	}

	bool TerrainGpuMesh::readChunkMetadata(const TerrainGpuMeshData& gpu, const TerrainChunkSettings& chunks,
		std::vector<TerrainChunk>& metadata, TerrainLodSnapshot& snapshot)
	{
		const std::scoped_lock lock(m_mutex);
		if (!m_available.load(std::memory_order_acquire) || !drain()
			|| !validateTerrainChunkSettings(chunks) || !validateTerrainLodSettings(gpu.lodSettings))
		{
			LOG_ERROR("[TerrainTopology] Cannot read metadata without a valid GPU backend and settings.");
			return false;
		}
		const auto width = gpu.gridWidth;
		const auto height = width ? gpu.vertexCount / width : 0;
		if (width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| gpu.vertexCount != width * height || !gpu.chunkMetadataResource || !gpu.chunkMetadataResource->get()
			|| gpu.chunkMetadataResource->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
			|| gpu.chunkDrawIndexBufferView.SizeInBytes % sizeof(std::uint32_t) != 0)
		{
			LOG_ERROR("[TerrainTopology] Invalid GPU topology for metadata snapshot.");
			return false;
		}
		const auto columns = (width - 2) / chunks.cellsPerChunk + 1;
		const auto rows = (height - 2) / chunks.cellsPerChunk + 1;
		const auto count = columns * rows;
		const auto bytes = static_cast<std::uint64_t>(count) * sizeof(ChunkSnapshot);
		Microsoft::WRL::ComPtr<ID3D12Device> resourceDevice;
		if (gpu.chunkCount != count || gpu.chunkMetadataResource->getDescription().Width != bytes
			|| FAILED(gpu.chunkMetadataResource->get()->GetDevice(IID_PPV_ARGS(&resourceDevice)))
			|| resourceDevice.Get() != m_device.Get())
		{
			LOG_ERROR("[TerrainTopology] GPU metadata does not match the terrain or device.");
			return false;
		}
		if (!m_readback.initialize(*m_device.Get(), m_fence, bytes) || !m_commands.begin(m_fence))
			return false;
		// Immutable buffers in COMMON may be concurrently promoted for reads on the direct and compute queues.
		m_commands.getForRecording()->CopyBufferRegion(m_readback.get(), 0, gpu.chunkMetadataResource->get(), 0, bytes);
		if (!m_commands.close())
		{
			m_available.store(false, std::memory_order_release);
			return false;
		}
		ID3D12CommandList* lists[]{ m_commands.getForExecution() };
		if (!m_queue.execute(lists))
			return false;
		m_submitted = true;
		m_input = gpu.chunkMetadataResource;
		m_pendingFence = m_fence.signal(*m_queue.get());
		if (!m_pendingFence || !m_commands.markSubmitted(m_pendingFence)
			|| !m_readback.markPending(m_pendingFence) || !drain())
		{
			m_available.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainTopology] Cannot retire metadata snapshot readback.");
			return false;
		}
		std::vector<ChunkSnapshot> cpuChunks(count);
		if (!m_readback.read(std::as_writable_bytes(std::span(cpuChunks))) || !m_readback.finalize()
			|| !validateChunkSnapshots(cpuChunks, width, height, chunks,
				gpu.chunkDrawIndexBufferView.SizeInBytes / sizeof(std::uint32_t)))
			return false;
		recordTerrainReadback(TerrainReadbackKind::ChunkMetadata, bytes);
		std::vector<TerrainChunk> replacement;
		replacement.reserve(count);
		TerrainLodSnapshot lod;
		lod.settings = gpu.lodSettings;
		lod.chunks.reserve(count);
		for (std::uint32_t i = 0; i < count; ++i)
		{
			const auto& chunk = cpuChunks[i];
			auto bounds = makeAABB(chunk.minimum, chunk.maximum);
			bounds.Extents = Vector3::Max(chunk.maximum - Vector3(bounds.Center),
				Vector3(bounds.Center) - chunk.minimum);
			replacement.push_back({ i % columns, i / columns, chunk.x, chunk.z, chunk.cellsX, chunk.cellsZ, i, bounds });
			lod.chunks.push_back({ chunk.levels, chunk.levelCount });
		}
		metadata = std::move(replacement);
		snapshot = std::move(lod);
		return true;
	}
}
