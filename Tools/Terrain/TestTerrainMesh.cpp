#include "Pch.h"
#include "Core\Logging\Logger.h"
#include "Graphics\DirectX12\Device\Device.h"
#include "Graphics\Model\ModelGpuCache.h"
#include "Terrain\Generation\TerrainBuild.h"
#include "Terrain\Generation\TerrainGpuMesh.h"
#include "Terrain\Generation\TerrainGpuNoise.h"
#include "Graphics\DirectX12\Culling\TerrainLodSelection.h"
#include "Graphics\DirectX12\Culling\GpuOcclusionCulling.h"
#include "Graphics\Renderer\RenderQueue.h"
#include "Graphics\DirectX12\Rendering\Renderer.h"
#include "Graphics\DirectX12\Diagnostics\FrameCapture.h"
#include "Graphics\Camera\CameraRenderSubmission.h"
#include "Graphics\Camera\CameraUtils.h"
#include "Graphics\Shader\Shader.h"
#include "Assets\Material\MaterialAsset.h"
#include "Core\Scene\Scene.h"
#include "Core\Profiling\FrameProfiler.h"
#include "Core\Threading\JobSystem.h"
#include "Components\Terrain\TerrainComponent.h"
#include "Components\Physics\Collider\TerrainColliderComponent.h"
#include "Physics\PhysicsMeshAsset.h"
#include "Physics\PhysicsSystem.h"
#include <d3d12sdklayers.h>
#include <cstdio>

namespace
{
	using namespace Engine;

	bool check(const bool condition, const char* message)
	{
		if (!condition)
			std::fprintf(stderr, "FAIL: %s\n", message);
		return condition;
	}

	bool compareGpuSnapshot(DX12Device& device, const ModelResource& model,
		const TerrainGpuMeshData& gpu)
	{
		DX12CommandQueue queue;
		DX12Fence fence;
		DX12CommandList commands;
		DX12ReadbackBuffer readback;
		const auto bytes = gpu.resource->getDescription().Width;
		if (!queue.initialize(*device.get(), DX12CommandQueueType::COMPUTE)
			|| !fence.initialize(*device.get())
			|| !commands.initialize(*device.get(), DX12CommandQueueType::COMPUTE)
			|| !readback.initialize(*device.get(), fence, bytes) || !commands.begin(fence)
			|| !gpu.resource->transition(commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
			return false;
		commands.getForRecording()->CopyBufferRegion(readback.get(), 0, gpu.resource->get(), 0, bytes);
		if (!gpu.resource->transition(commands, D3D12_RESOURCE_STATE_COMMON) || !commands.close())
			return false;
		ID3D12CommandList* lists[]{ commands.getForExecution() };
		if (!queue.execute(lists))
			return false;
		const auto submitted = fence.signal(*queue.get());
		if (!submitted || !commands.markSubmitted(submitted) || !readback.markPending(submitted)
			|| !fence.waitOnCpu(submitted))
			return false;
		const auto& mesh = model.meshes[0];
		std::vector<ModelVertex> vertices(mesh.vertices.size());
		std::vector<std::uint32_t> indices(mesh.indices.size());
		const bool read = readback.read(std::as_writable_bytes(std::span(vertices)))
			&& readback.read(std::as_writable_bytes(std::span(indices)), vertices.size() * sizeof(ModelVertex));
		const bool equal = read && indices == mesh.indices
			&& std::memcmp(vertices.data(), mesh.vertices.data(), vertices.size() * sizeof(ModelVertex)) == 0;
		const bool retired = readback.finalize();
		commands.finalize();
		fence.finalize();
		queue.finalize();
		return check(equal && retired, "GPU vertex weights and indices must match CPU snapshot exactly");
	}

	bool testMesh(DX12Device& device, const Heightmap& heights,
		const TerrainMeshSettings& settings, const TerrainMaterialSettings& material, const bool flat)
	{
		ModelResource model;
		std::shared_ptr<TerrainGpuMeshData> gpu;
		TerrainGpuMetrics metrics;
		const bool built = flat
			? TerrainGpuMesh::instance().generateFromFlat(heights, settings, material, model, gpu, nullptr, nullptr, &metrics)
			: TerrainGpuMesh::instance().generate(heights, settings, material, model, gpu, nullptr, nullptr, &metrics);
		const auto count = heights.samples().size();
		if (!check(built && gpu && model.meshes.size() == 1, "mesh generation")
			|| !check(metrics.count == (flat ? 2u : 1u)
				&& metrics.bytes == count * (64u + (flat ? 8u : 0u)),
				"readback must exclude all indices and must not regenerate"))
			return false;
		for (std::size_t i = 0; i < count; ++i)
		{
			const auto& vertex = model.meshes[0].vertices[i];
			const float expectedY = settings.heightOffset + heights.samples()[i] * settings.heightScale;
			const auto& color = vertex.color;
			if (!check(vertex.position.y == expectedY, "CPU/GPU height transform")
				|| !check(std::isfinite(vertex.normal.y) && std::isfinite(color.x) && std::isfinite(color.y)
					&& std::isfinite(color.z) && std::isfinite(color.w), "finite normals and weights")
				|| !check(material.enabled
					? color.x >= 0 && color.y >= 0 && color.z >= 0 && color.w >= 0
						&& std::abs(color.x + color.y + color.z + color.w - 1.0f) < 2e-6f
					: color == Vector4(1, 1, 1, 1), "normalized weights or disabled-material white"))
				return false;
		}
		return compareGpuSnapshot(device, model, *gpu);
	}

	bool readBuffer(DX12Device& device, ID3D12Resource& source, const D3D12_RESOURCE_STATES state,
		std::span<std::byte> destination)
	{
		DX12CommandQueue queue;
		DX12Fence fence;
		DX12CommandList commands;
		DX12ReadbackBuffer readback;
		if (!queue.initialize(*device.get(), DX12CommandQueueType::DIRECT) || !fence.initialize(*device.get())
			|| !commands.initialize(*device.get(), DX12CommandQueueType::DIRECT)
			|| !readback.initialize(*device.get(), fence, destination.size()) || !commands.begin(fence))
			return false;
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = { &source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE };
		auto* native = commands.getForRecording();
		native->ResourceBarrier(1, &barrier);
		native->CopyBufferRegion(readback.get(), 0, &source, 0, destination.size());
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		native->ResourceBarrier(1, &barrier);
		if (!commands.close())
			return false;
		ID3D12CommandList* lists[]{ commands.getForExecution() };
		if (!queue.execute(lists))
			return false;
		const auto submitted = fence.signal(*queue.get());
		return submitted && commands.markSubmitted(submitted) && readback.markPending(submitted)
			&& fence.waitOnCpu(submitted) && readback.read(destination);
	}

	bool testTopologyCapacityGuard(DX12Device& device, const TerrainGpuMeshData& gpu, const std::size_t indexCount)
	{
		DX12Shader shader;
		DX12ComputePipeline pipeline;
		DX12CommandQueue queue;
		DX12Fence fence;
		DX12CommandList commands;
		DX12UploadBuffer upload;
		DX12Resource output;
		const std::vector<std::uint32_t> expected(indexCount, UINT32_MAX);
		const auto bytes = std::as_bytes(std::span(expected));
		std::array<D3D12_ROOT_PARAMETER, 5> parameters{};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters[0].Constants = { 0, 0, 6 };
		for (std::uint32_t index = 0; index < 2; ++index)
		{
			parameters[index + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			parameters[index + 1].Descriptor.ShaderRegister = index;
			parameters[index + 3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			parameters[index + 3].Descriptor.ShaderRegister = index;
		}
		if (!shader.load({ "Assets\\Shaders\\Compiled\\TerrainTopology_csIndices_cs.cso" })
			|| !pipeline.initialize(*device.get(), shader, parameters)
			|| !queue.initialize(*device.get(), DX12CommandQueueType::COMPUTE)
			|| !fence.initialize(*device.get()) || !commands.initialize(*device.get(), DX12CommandQueueType::COMPUTE)
			|| !upload.initialize(*device.get(), fence, bytes.size()) || !upload.write(bytes)
			|| !output.initialize(*device.get(), { .description = gpu.chunkIndexResource->getDescription() })
			|| !commands.begin(fence) || !pipeline.bind(commands)
			|| !output.transition(commands, D3D12_RESOURCE_STATE_COPY_DEST))
			return false;
		const std::array recipe{ 37u, 19u, 16u, 4u, 1u, 0u };
		auto* native = commands.getForRecording();
		D3D12_RESOURCE_BARRIER metadataBarrier{};
		metadataBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		metadataBarrier.Transition = { gpu.chunkMetadataResource->get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
		native->ResourceBarrier(1, &metadataBarrier);
		native->CopyBufferRegion(output.get(), 0, upload.get(), 0, bytes.size());
		if (!output.transition(commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		native->SetComputeRoot32BitConstants(0, static_cast<UINT>(recipe.size()), recipe.data(), 0);
		native->SetComputeRootShaderResourceView(2, gpu.chunkMetadataResource->get()->GetGPUVirtualAddress());
		native->SetComputeRootUnorderedAccessView(4, output.get()->GetGPUVirtualAddress());
		native->Dispatch(static_cast<UINT>(gpu.chunkIndexBufferViews.size()), 1, 1);
		std::swap(metadataBarrier.Transition.StateBefore, metadataBarrier.Transition.StateAfter);
		native->ResourceBarrier(1, &metadataBarrier);
		if (!output.transition(commands, D3D12_RESOURCE_STATE_COMMON) || !commands.close())
			return false;
		ID3D12CommandList* lists[]{ commands.getForExecution() };
		if (!queue.execute(lists))
			return false;
		const auto submitted = fence.signal(*queue.get());
		if (!submitted || !commands.markSubmitted(submitted) || !upload.markUsed(submitted) || !fence.waitOnCpu(submitted))
			return false;
		std::vector<std::uint32_t> actual(expected.size());
		return readBuffer(device, *output.get(), D3D12_RESOURCE_STATE_COMMON,
			std::as_writable_bytes(std::span(actual)))
			&& check(actual == expected, "index generation must not write chunks beyond the declared capacity");
	}

	bool testSelection(DX12Device& device, const std::vector<TerrainChunk>& chunks,
		const TerrainLodSnapshot& lod, const TerrainGpuMeshData& gpu, const bool detailed)
	{
		DX12CommandQueue queue;
		DX12Fence fence;
		DX12CommandList commands;
		DX12TerrainLodSelection selection;
		if (!queue.initialize(*device.get(), DX12CommandQueueType::DIRECT) || !fence.initialize(*device.get())
			|| !commands.initialize(*device.get(), DX12CommandQueueType::DIRECT))
			return false;
		RenderQueue items;
		DX12ShaderVisibleDescriptorHeaps heaps;
		DX12DescriptorHeap clearHeap;
		DX12Resource hierarchy;
		std::optional<DX12DescriptorAllocation> srv, uav, clearUav;
		if (detailed)
		{
			D3D12_RESOURCE_DESC description{};
			description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			description.Width = description.Height = 4;
			description.DepthOrArraySize = description.MipLevels = 1;
			description.Format = DXGI_FORMAT_R32_FLOAT;
			description.SampleDesc = { 1, 0 };
			description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			if (!heaps.initialize(*device.get(), fence)
				|| !clearHeap.initialize(*device.get(), { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, false })
				|| !hierarchy.initialize(*device.get(), { .description = description }))
				return false;
			srv = heaps.resourceHeap().allocate();
			uav = heaps.resourceHeap().allocate();
			clearUav = clearHeap.allocate();
			if (!srv || !uav || !clearUav || !srv->gpu || !uav->gpu)
				return false;
			D3D12_SHADER_RESOURCE_VIEW_DESC source{};
			source.Format = description.Format;
			source.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			source.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			source.Texture2D.MipLevels = 1;
			device.get()->CreateShaderResourceView(hierarchy.get(), &source, srv->cpu.native);
			D3D12_UNORDERED_ACCESS_VIEW_DESC target{};
			target.Format = description.Format;
			target.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device.get()->CreateUnorderedAccessView(hierarchy.get(), nullptr, &target, uav->cpu.native);
			device.get()->CreateUnorderedAccessView(hierarchy.get(), nullptr, &target, clearUav->cpu.native);
		}
		const std::array cameras{ Vector3::Zero, Vector3(0, 70, 0), Vector3(0, 100, 0),
			Vector3(0, 220, 0), Vector3(0, 420, 0), Vector3(1000, 500, -1000) };
		const auto boxFrustum = [](const double x, const double z, const double extent)
			{
				CameraFrustum result;
				result.valid = true;
				result.planes = { std::array{ 1.0, 0.0, 0.0, extent - x }, { -1.0, 0.0, 0.0, extent + x },
					{ 0.0, 0.0, 1.0, extent - z }, { 0.0, 0.0, -1.0, extent + z },
					{ 0.0, 0.0, 0.0, 1.0 }, { 0.0, 0.0, 0.0, 1.0 } };
				return result;
			};
		for (std::uint32_t scenario = 0; scenario < (detailed ? 16u : 6u); ++scenario)
		{
			const Vector3 camera = cameras[scenario % cameras.size()];
			const Matrix world = scenario < 6 ? Matrix::Identity
				: Matrix::CreateScale(-1.3f, 0.7f, 1.9f) * Matrix::CreateRotationY(0.37f) * Matrix::CreateTranslation(37, 13, -21);
			CameraFrustum cameraFrustum = boxFrustum(scenario == 10 ? 10000 : 21.3, -17.9, 18.7);
			if (scenario == 11)
				cameraFrustum.valid = false;
			const CameraFrustum* frustum = scenario < 6 ? nullptr : &cameraFrustum;
			const std::array shadowFrusta{ boxFrustum(-30.1, 0, 22.7), boxFrustum(17.3, -17.9, 35.1), boxFrustum(60.3, 10.1, 28.7) };
			items.clear();
			for (std::uint32_t object = 0; object < (scenario == 14 ? 2u : 1u); ++object)
				for (const auto pass : { RenderPassType::Opaque, RenderPassType::DepthOnly,
					RenderPassType::Shadow, RenderPassType::Shadow1, RenderPassType::Shadow2 })
				{
					RenderItem item;
					item.vertexBuffer = &gpu.vertexBufferView;
					item.indexBuffer = &gpu.chunkDrawIndexBufferView;
					item.indexCount = gpu.indexCount;
					item.worldMatrix = object == 0 ? world : world * Matrix::CreateTranslation(23.7f, 17.1f, -31.3f);
					item.objectID = object + 1;
					item.terrainGpuMesh = &gpu;
					item.terrainLodSettings = &lod.settings;
					item.pass = pass;
					if (!items.submit(item))
						return false;
				}
			items.sort();
			if (!commands.begin(fence)
				|| !selection.record(commands, *device.get(), fence, items.getItems(), camera, frustum,
					frustum ? std::span(shadowFrusta) : std::span<const CameraFrustum>{}))
				return false;
			if (scenario >= 12)
			{
				const std::array<float, 4> depth{ scenario == 12 ? 0.0f : 1.0f, 0, 0, 0 };
				if (!heaps.bind(*commands.getForRecording())
					|| !hierarchy.transition(commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
					return false;
				commands.getForRecording()->ClearUnorderedAccessViewFloat(uav->gpu->native, clearUav->cpu.native, hierarchy.get(), depth.data(), 0, nullptr);
				const auto view = Matrix(DirectX::XMMatrixLookToLH(Vector3(0, 500, 0), Vector3(0, -1, 0), Vector3::UnitZ));
				if (!hierarchy.transition(commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
					|| !selection.recordOcclusion(commands, { 4, 4, 1, srv->gpu->index },
						view * CameraUtils::buildOrthographic(2000, 1, 0.1f, 2000), { 0, 0, 4, 4, 0, 1 }))
					return false;
			}
			if (!commands.close())
				return false;
			ID3D12CommandList* lists[]{ commands.getForExecution() };
			if (!queue.execute(lists))
				return false;
			const auto submitted = fence.signal(*queue.get());
			if (!submitted || !commands.markSubmitted(submitted) || !selection.markSubmitted(submitted)
				|| !fence.waitOnCpu(submitted))
				return false;
			std::vector<std::byte> draws(selection.arguments()->GetDesc().Width);
			std::vector<std::uint32_t> counters(selection.counts()->GetDesc().Width / 4);
			if (!readBuffer(device, *selection.arguments(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, draws)
				|| !readBuffer(device, *selection.counts(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
					std::as_writable_bytes(std::span(counters))))
				return false;
			for (std::size_t i = 0; i < items.getItems().size(); ++i)
			{
				const auto& item = items.getItems()[i];
				const auto stream = selection.drawRange(i);
				const auto count = counters[stream.countOffset / 4];
				if (!check(stream.maximum == chunks.size() && count <= stream.maximum && items.getInstanceBatchSize(i) == 1,
					"bounded GPU compact counts with independent whole-terrain instances"))
					return false;
				std::vector<std::pair<std::uint32_t, std::uint32_t>> expected, actual;
				for (std::size_t chunk = 0; chunk < chunks.size(); ++chunk)
				{
					if (scenario == 12 && item.pass == RenderPassType::Opaque)
						continue;
					AABB bounds;
					chunks[chunk].bounds.Transform(bounds, item.worldMatrix);
					const auto* planes = frustum && isShadowPass(item.pass) ? &shadowFrusta[shadowCascadeIndex(item.pass)] : frustum;
					if (planes && !isVisible(*planes, bounds))
						continue;
					const auto level = isShadowPass(item.pass) ? 0
						: selectTerrainLod(lod.settings, bounds, camera, lod.chunks[chunk].levelCount);
					const auto range = lod.chunks[chunk].levels[level];
					const auto offset = static_cast<std::uint32_t>((gpu.chunkIndexBufferViews[chunk].BufferLocation
						- gpu.chunkDrawIndexBufferView.BufferLocation) / 4);
					expected.emplace_back(offset + range.start, range.count);
				}
				for (std::uint32_t command = 0; command < count; ++command)
				{
					D3D12_DRAW_INDEXED_ARGUMENTS draw{};
					std::memcpy(&draw, draws.data() + stream.argumentOffset + command * sizeof(draw), sizeof(draw));
					if (!check(draw.InstanceCount == 1 && draw.BaseVertexLocation == 0 && draw.StartInstanceLocation == 0,
						"whole-terrain streams must retain the shared instance constants"))
						return false;
					actual.emplace_back(draw.StartIndexLocation, draw.IndexCountPerInstance);
				}
				std::ranges::sort(expected);
				std::ranges::sort(actual);
				if (!check(actual == expected, "compacted GPU frustum/LOD commands and independent shadow casters must match CPU reference"))
				{
					std::fprintf(stderr, "Scenario %u, pass %u: actual %zu, expected %zu\n", scenario, static_cast<unsigned>(item.pass),
						actual.size(), expected.size());
					return false;
				}
			}
		}
		const bool finalized = selection.finalize();
		return (detailed ? heaps.finalize() : true) && finalized;
	}

	bool testTopology(DX12Device& device, const std::uint32_t width, const std::uint32_t height,
		const std::uint32_t chunkCells, const bool enabled, const std::uint32_t maxLevel)
	{
		Heightmap heights;
		std::vector<float> samples(static_cast<std::size_t>(width) * height);
		for (std::size_t i = 0; i < samples.size(); ++i)
			samples[i] = static_cast<float>((i * 13 + i / width * 19) % 101) / 100.0f;
		ModelResource model;
		std::shared_ptr<TerrainGpuMeshData> gpu;
		TerrainMeshSettings settings;
		settings.sizeX = 123.456f;
		settings.sizeZ = 87.654f;
		if (!heights.assign(width, height, samples)
			|| !TerrainGpuMesh::instance().generate(heights, settings, {}, model, gpu))
			return false;
		auto reference = model;
		const TerrainChunkSettings chunkSettings{ chunkCells };
		const TerrainLodSettings lodSettings{ enabled, maxLevel, 50.0f };
		std::vector<TerrainChunk> chunks, expectedChunks;
		TerrainLodSnapshot lod, expectedLod;
		TerrainGpuMetrics topologyMetrics;
		if (!partitionTerrainModel(reference, width, height, chunkSettings, expectedChunks)
			|| !buildTerrainLods(reference, expectedChunks, lodSettings, expectedLod)
			|| !TerrainGpuMesh::instance().generateChunks(model, *gpu, chunkSettings, lodSettings, chunks, lod, nullptr, &topologyMetrics)
			|| !check(chunks.size() == expectedChunks.size(), "GPU chunk count"))
			return false;
		if (!check(topologyMetrics.count == 2 && topologyMetrics.bytes == chunks.size() * 104
			+ gpu->chunkIndexResource->getDescription().Width, "topology readback metrics must include both CPU snapshots"))
			return false;
		std::vector<std::uint32_t> indices(gpu->chunkIndexResource->getDescription().Width / 4);
		if (!readBuffer(device, *gpu->chunkIndexResource->get(), D3D12_RESOURCE_STATE_COMMON,
			std::as_writable_bytes(std::span(indices))))
			return false;
		if (width == 37 && height == 19 && chunkCells == 16 && enabled && maxLevel == 4
			&& !testTopologyCapacityGuard(device, *gpu, indices.size()))
			return false;
		for (std::size_t i = 0; i < chunks.size(); ++i)
		{
			const auto& a = model.meshes[i];
			const auto& b = reference.meshes[i];
			if (!check(a.indices == b.indices && a.vertices.size() == b.vertices.size()
				&& std::memcmp(a.vertices.data(), b.vertices.data(), a.vertices.size() * sizeof(ModelVertex)) == 0
				&& Vector3(a.boundingBox.Center) == Vector3(b.boundingBox.Center)
				&& Vector3(a.boundingBox.Extents) == Vector3(b.boundingBox.Extents)
				&& lod.chunks[i].levelCount == expectedLod.chunks[i].levelCount,
				"GPU chunks, partial edges, bounds and LODs must match the reference"))
				return false;
			const auto offset = (gpu->chunkIndexBufferViews[i].BufferLocation
				- gpu->chunkIndexResource->get()->GetGPUVirtualAddress()) / 4;
			for (std::size_t j = 0; j < a.indices.size(); ++j)
			{
				const auto local = a.indices[j];
				const auto expected = (chunks[i].sampleZ + local / (chunks[i].cellsX + 1)) * width
					+ chunks[i].sampleX + local % (chunks[i].cellsX + 1);
				if (!check(indices[offset + j] == expected, "GPU draw indices must address the shared full grid"))
					return false;
			}
			for (std::uint32_t level = 0; level < lod.chunks[i].levelCount; ++level)
			{
				const auto range = lod.chunks[i].levels[level], expectedRange = expectedLod.chunks[i].levels[level];
				if (!check(range.start == expectedRange.start && range.count == expectedRange.count, "GPU LOD ranges"))
					return false;
				if (width > 129 || height > 129)
					continue;
				const auto stride = chunks[i].cellsX + 1;
				std::unordered_map<std::uint64_t, std::uint32_t> edges;
				std::uint64_t area = 0;
				for (std::uint32_t j = range.start; j < range.start + range.count; j += 3)
				{
					const std::array triangle{ a.indices[j], a.indices[j + 1], a.indices[j + 2] };
					const auto ax = static_cast<std::int64_t>(triangle[0] % stride), az = static_cast<std::int64_t>(triangle[0] / stride);
					const auto bx = static_cast<std::int64_t>(triangle[1] % stride), bz = static_cast<std::int64_t>(triangle[1] / stride);
					const auto cx = static_cast<std::int64_t>(triangle[2] % stride), cz = static_cast<std::int64_t>(triangle[2] / stride);
					const auto signedArea = (bz - az) * (cx - ax) - (bx - ax) * (cz - az);
					if (!check(signedArea > 0, "LOD triangles must have positive winding and nonzero area"))
						return false;
					area += static_cast<std::uint64_t>(signedArea);
					for (std::size_t edge = 0; edge < 3; ++edge)
					{
						const auto first = triangle[edge], second = triangle[(edge + 1) % 3];
						++edges[(static_cast<std::uint64_t>(std::min(first, second)) << 32) | std::max(first, second)];
					}
				}
				std::uint32_t border = 0;
				for (const auto& [key, uses] : edges)
				{
					if (uses == 2)
						continue;
					const auto first = static_cast<std::uint32_t>(key >> 32), second = static_cast<std::uint32_t>(key);
					const auto x1 = first % stride, z1 = first / stride, x2 = second % stride, z2 = second / stride;
					const bool fullEdge = (x1 == x2 && (x1 == 0 || x1 == chunks[i].cellsX) && z2 == z1 + 1)
						|| (z1 == z2 && (z1 == 0 || z1 == chunks[i].cellsZ) && x2 == x1 + 1);
					if (!check(uses == 1 && fullEdge, "LOD boundaries must retain every unit edge without internal cracks"))
						return false;
					++border;
				}
				if (!check(area == static_cast<std::uint64_t>(chunks[i].cellsX) * chunks[i].cellsZ * 2
					&& border == 2 * (chunks[i].cellsX + chunks[i].cellsZ), "LOD must cover the entire chunk exactly"))
					return false;
			}
		}
		return (chunks.size() > 64 && chunks.size() != 4096)
			|| testSelection(device, chunks, lod, *gpu, width == 37 && height == 19 && chunkCells == 16);
	}

	bool testSnapshotFreeBuild(DX12Device& device)
	{
		Heightmap heights;
		std::vector<float> samples(37u * 19u);
		for (std::size_t i = 0; i < samples.size(); ++i)
			samples[i] = static_cast<float>((i * 13) % 97) / 96.0f;
		TerrainMeshSettings settings;
		settings.sizeX = 123.456f;
		settings.sizeZ = 87.654f;
		settings.heightOffset = -3.25f;
		if (!heights.assign(37, 19, samples))
			return false;
		TerrainBuildRequest request;
		request.heightmap = heights;
		request.mesh = settings;
		request.chunks.cellsPerChunk = 16;
		request.lod = { true, 4, 50.0f };
		request.material.enabled = true;
		request.material.layers[1].slopeBlend = 0;
		request.cpuModel = false;
		TerrainBuildResult result;
		TerrainBuildMetrics metrics;
		if (!buildTerrain(request, result, nullptr, nullptr, &metrics)
			|| !check(result.gpuMesh && result.model.meshes.empty() && result.model.nodes.empty()
				&& metrics.modelVertexBytes == 0 && metrics.modelIndexBytes == 0
				&& metrics.gpu.count == 1 && metrics.gpu.bytes == result.chunks.size() * 104,
				"GPU terrain build must read back only chunk metadata, not vertices or indices"))
			return false;
		if (!testSelection(device, result.chunks, *result.lod, *result.gpuMesh, false))
			return false;
		for (const auto source : { TerrainBuildSource::Flat, TerrainBuildSource::Noise })
		{
			TerrainBuildRequest generated;
			generated.source = source;
			generated.flatWidth = generated.noise.width = 37;
			generated.flatHeight = generated.noise.height = 19;
			generated.gpuNoise = source == TerrainBuildSource::Noise;
			generated.chunks.cellsPerChunk = 16;
			generated.cpuModel = false;
			TerrainBuildResult generatedResult;
			TerrainBuildMetrics generatedMetrics;
			if (!buildTerrain(generated, generatedResult, nullptr, nullptr, &generatedMetrics)
				|| !check(generatedResult.model.meshes.empty() && generatedMetrics.gpu.count == 2
					&& generatedMetrics.gpu.bytes == samples.size() * 8 + generatedResult.chunks.size() * 104,
					"generated heights must not trigger vertex or LOD index readback"))
				return false;
		}
		std::weak_ptr<DX12Resource> retiredVertices, retiredIndices;
		std::weak_ptr<const DX12Resource> retiredMetadata;
		{
			TerrainBuildResult temporary;
			if (!buildTerrain(request, temporary))
				return false;
			retiredVertices = temporary.gpuMesh->resource;
			retiredIndices = temporary.gpuMesh->chunkIndexResource;
			retiredMetadata = temporary.gpuMesh->chunkMetadataResource;
		}
		if (!check(retiredVertices.expired() && retiredIndices.expired() && retiredMetadata.expired(),
			"completed terrain backend must not retain unreferenced GPU geometry"))
			return false;

		request.cpuModel = true;
		TerrainBuildResult reference;
		if (!buildTerrain(request, reference))
			return false;
		std::vector<std::byte> actual(result.gpuMesh->resource->getDescription().Width);
		std::vector<std::byte> expected(actual.size());
		std::vector<std::byte> actualIndices(result.gpuMesh->chunkIndexResource->getDescription().Width);
		std::vector<std::byte> expectedIndices(actualIndices.size());
		if (!readBuffer(device, *result.gpuMesh->resource->get(), D3D12_RESOURCE_STATE_COMMON, actual)
			|| !readBuffer(device, *reference.gpuMesh->resource->get(), D3D12_RESOURCE_STATE_COMMON, expected)
			|| !readBuffer(device, *result.gpuMesh->chunkIndexResource->get(), D3D12_RESOURCE_STATE_COMMON, actualIndices)
			|| !readBuffer(device, *reference.gpuMesh->chunkIndexResource->get(), D3D12_RESOURCE_STATE_COMMON, expectedIndices)
			|| !check(actual == expected && actualIndices == expectedIndices,
				"snapshot-free GPU geometry must match the compatibility path"))
			return false;
		if (!PhysicsSystem::instance().initialize())
			return false;
		struct PhysicsScope { ~PhysicsScope() { PhysicsSystem::instance().shutdown(); } } physics;
		std::vector<std::shared_ptr<const PhysicsMeshAsset>> expectedCollision, actualCollision;
		if (!cookTerrainChunks(reference.model, expectedCollision)
			|| !cookTerrainChunks(heights, settings, request.chunks, actualCollision)
			|| !check(expectedCollision.size() == actualCollision.size(), "heightmap collision chunk count"))
			return false;
		for (std::size_t i = 0; i < actualCollision.size(); ++i)
			if (!check(std::ranges::equal(expectedCollision[i]->getCookedData(), actualCollision[i]->getCookedData()),
				"heightmap collision must match compatibility model collision"))
				return false;
		std::atomic<bool> cancelled{ true };
		const auto previous = actualCollision;
		if (!check(!cookTerrainChunks(heights, settings, request.chunks, actualCollision, &cancelled)
			&& actualCollision == previous, "cancelled collision cooking must preserve prior assets"))
			return false;
		for (const auto point : { std::pair{ 16u, 16u }, std::pair{ 35u, 18u } })
		{
			auto edited = samples;
			edited[static_cast<std::size_t>(point.second) * 37 + point.first] = 0.4321f;
			Heightmap changedHeightmap;
			TerrainCollisionReuse reuse{ point.first, point.second, point.first, point.second, previous };
			std::vector<std::shared_ptr<const PhysicsMeshAsset>> partial, complete;
			if (!changedHeightmap.assign(37, 19, edited)
				|| !cookTerrainChunks(changedHeightmap, settings, request.chunks, partial, nullptr, &reuse)
				|| !cookTerrainChunks(changedHeightmap, settings, request.chunks, complete))
				return false;
			for (std::size_t i = 0; i < partial.size(); ++i)
			{
				const auto column = static_cast<std::uint32_t>(i % 3);
				const auto row = static_cast<std::uint32_t>(i / 3);
				const bool affected = point.first >= column * 16 && point.first <= std::min(column * 16 + 16, 36u)
					&& point.second >= row * 16 && point.second <= std::min(row * 16 + 16, 18u);
				if (!check((partial[i] != previous[i]) == affected
					&& std::ranges::equal(partial[i]->getCookedData(), complete[i]->getCookedData()),
					"dirty collision must match full cooking and include shared chunk borders"))
					return false;
			}
		}
		TerrainCollisionReuse invalidReuse{ 0, 0, 37, 0, previous };
		if (!check(!cookTerrainChunks(heights, settings, request.chunks, actualCollision, nullptr, &invalidReuse)
			&& actualCollision == previous, "invalid collision reuse must preserve previous output"))
			return false;
		struct QueueScope { ~QueueScope() { TerrainGenerationQueue::instance().shutdown(); } } queue;
		{
			Scene scene({}, "Terrain collider test");
			auto* object = scene.createGameObject();
			auto* component = object ? object->addComponent<TerrainComponent>() : nullptr;
			if (!component || !component->setChunkSettings(request.chunks) || !component->setTerrain(heights, settings))
				return false;
			auto* collider = object->addComponent<TerrainColliderComponent>();
			if (!collider)
				return false;
			scene.update(0.0f);
			if (!check(collider->getChunkAssets().size() == expectedCollision.size(),
				"adding a collider after GPU terrain generation must cook all chunks"))
				return false;
			const auto original = collider->getChunkAssets().front();
			collider->setEnabled(false);
			collider->setEnabled(true);
			if (!check(collider->getChunkAssets().front() == original,
				"reenabling an unchanged terrain collider must reuse cooked assets"))
				return false;
			auto changed = settings;
			changed.heightOffset += 1;
			if (!component->setTerrain(heights, changed)
				|| !check(collider->getChunkAssets().size() == expectedCollision.size()
					&& collider->getChunkAssets().front() != original,
					"terrain regeneration must replace active collider assets"))
				return false;
			const std::vector<std::shared_ptr<const PhysicsMeshAsset>> beforeStroke(
				collider->getChunkAssets().begin(), collider->getChunkAssets().end());
			component->setSculptModeEnabled(true);
			if (!component->beginSculptStroke(-changed.sizeX * 0.5f + 2, -changed.sizeZ * 0.5f + 2)
				|| !component->finishSculptStroke())
				return false;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (component->getGenerationStatus().pending() && std::chrono::steady_clock::now() < deadline)
			{
				TerrainGenerationQueue::instance().applyCompleted(
					[](const ModelHandle, const std::shared_ptr<const TerrainGpuMeshData>& gpu) { return gpu != nullptr; });
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			std::vector<std::shared_ptr<const PhysicsMeshAsset>> rebuiltCollision;
			if (!check(component->getGenerationStatus().stage == TerrainGenerationStage::Applied,
				"sculpt stroke must complete before inspecting collision")
				|| !cookTerrainChunks(component->getHeightmap(), changed, request.chunks, rebuiltCollision))
				return false;
			for (std::size_t i = 0; i < beforeStroke.size(); ++i)
				if (!check((collider->getChunkAssets()[i] != beforeStroke[i]) == (i == 0)
					&& std::ranges::equal(collider->getChunkAssets()[i]->getCookedData(),
						rebuiltCollision[i]->getCookedData()), "sculpt must recook only affected collision chunks"))
					return false;
		}

		TerrainComponent terrain;
		if (!terrain.setChunkSettings(request.chunks) || !terrain.setLodSettings(request.lod)
			|| !terrain.setMaterialSettings(request.material)
			|| !terrain.setTerrain(heights, settings))
			return false;
		const auto handle = terrain.getModel();
		const auto cached = ModelManager::instance().get(handle);
		if (!check(handle.isValid() && terrain.getModel() == handle && cached
			&& cached->meshes.size() == reference.model.meshes.size(),
			"compatibility model must be created once on demand"))
			return false;
		for (std::size_t i = 0; i < cached->meshes.size(); ++i)
			if (!check(cached->meshes[i].indices == reference.model.meshes[i].indices
				&& cached->meshes[i].vertices.size() == reference.model.meshes[i].vertices.size()
				&& std::memcmp(cached->meshes[i].vertices.data(), reference.model.meshes[i].vertices.data(),
					cached->meshes[i].vertices.size() * sizeof(ModelVertex)) == 0,
				"lazy compatibility model must retain exact GPU vertices and LOD indices"))
				return false;
		settings.heightOffset += 1;
		if (!terrain.setTerrain(heights, settings))
			return false;
		const auto next = terrain.getModel();
		if (!check(next.isValid() && next != handle && !ModelManager::instance().get(handle),
			"regeneration must invalidate the old lazy model and generate a new one"))
			return false;

		TerrainComponent asynchronous;
		if (!asynchronous.requestTerrain(heights, settings))
			return false;
		bool prepared = false;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (asynchronous.getGenerationStatus().pending() && std::chrono::steady_clock::now() < deadline)
		{
			TerrainGenerationQueue::instance().applyCompleted(
				[&](const ModelHandle model, const std::shared_ptr<const TerrainGpuMeshData>& gpu)
				{
					prepared = !model.isValid() && gpu != nullptr;
					return prepared;
				});
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		const auto status = asynchronous.getGenerationStatus();
		return check(status.stage == TerrainGenerationStage::Applied && prepared && status.buildMetrics
			&& status.buildMetrics->gpu.count == 1 && status.buildMetrics->modelVertexBytes == 0
			&& status.buildMetrics->modelIndexBytes == 0,
			"background terrain must publish without CPU geometry and preserve frame-barrier preparation");
	}

	bool testHeadlessBuild()
	{
		TerrainBuildRequest request;
		request.cpuModel = false;
		if (!request.heightmap.createFlat(5, 7, 0.25f))
			return false;
		TerrainBuildResult result;
		return check(buildTerrain(std::move(request), result) && !result.gpuMesh
			&& !result.model.meshes.empty() && !result.model.meshes.front().vertices.empty()
			&& !result.model.meshes.front().indices.empty(),
			"headless terrain must retain its CPU rendering model");
	}

	bool validationMessages(ID3D12InfoQueue& info)
	{
		bool success = true;
		for (UINT64 i = 0; i < info.GetNumStoredMessagesAllowedByRetrievalFilter(); ++i)
		{
			SIZE_T bytes = 0;
			if (FAILED(info.GetMessage(i, nullptr, &bytes)))
				return false;
			std::vector<std::byte> storage(bytes);
			auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
			if (FAILED(info.GetMessage(i, message, &bytes)))
				return false;
			if (message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
			{
				std::fprintf(stderr, "D3D12 validation: %s\n", message->pDescription);
				success = false;
			}
		}
		return success;
	}

	bool testRendering()
	{
		const std::unique_ptr<std::remove_pointer_t<HWND>, decltype(&DestroyWindow)> window(
			CreateWindowExW(0, L"STATIC", L"Terrain GPU regression", WS_OVERLAPPEDWINDOW,
				0, 0, 256, 256, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr), &DestroyWindow);
		auto renderer = std::make_unique<DX12Renderer>();
		struct RetireRenderer
		{
			DX12Renderer& renderer;
			~RetireRenderer() { renderer.finalize(); }
		} retire{ *renderer };
		if (!window || !renderer->initialize(window.get(), 256, 256, ExecutionMode::Runtime, false))
			return false;
		renderer->setCacaoEnabled(false);
		renderer->setFsr3UpscalingEnabled(false);
		TerrainBuildRequest request;
		request.source = TerrainBuildSource::Noise;
		request.gpuNoise = true;
		request.noise.width = 146;
		request.noise.height = 114;
		request.noise.seed = 123;
		request.mesh.heightScale = 8;
		request.chunks.cellsPerChunk = 16;
		request.lod = { true, 4, 7.3f };
		request.cpuModel = false;
		TerrainBuildResult built;
		if (!buildTerrain(std::move(request), built))
			return false;
		if (!check(renderer->prepareTerrainModel(ModelHandle{}, built.gpuMesh),
			"GPU terrain preparation must not require a CPU model"))
			return false;
		auto drawOnlyGpuMesh = std::make_shared<TerrainGpuMeshData>(*built.gpuMesh);
		drawOnlyGpuMesh->chunkIndexBufferViews.clear();
		if (!check(renderer->prepareTerrainModel(ModelHandle{}, drawOnlyGpuMesh),
			"GPU terrain drawing must not require CPU chunk index views"))
			return false;
		auto invalidGpuMesh = std::make_shared<TerrainGpuMeshData>(*built.gpuMesh);
		invalidGpuMesh->vertexBufferView.StrideInBytes = 0;
		if (!check(!renderer->prepareTerrainModel(ModelHandle{}, invalidGpuMesh),
			"invalid GPU terrain geometry must be rejected before publication"))
			return false;
		invalidGpuMesh->vertexBufferView = built.gpuMesh->vertexBufferView;
		invalidGpuMesh->localBounds.Center.x = std::numeric_limits<float>::quiet_NaN();
		if (!check(!renderer->prepareTerrainModel(ModelHandle{}, invalidGpuMesh),
			"invalid GPU terrain bounds must be rejected before publication"))
			return false;
		invalidGpuMesh->localBounds = built.gpuMesh->localBounds;
		++invalidGpuMesh->chunkCount;
		if (!check(!renderer->prepareTerrainModel(ModelHandle{}, invalidGpuMesh),
			"GPU terrain chunk count must match the metadata buffer"))
			return false;
		invalidGpuMesh.reset();
		Microsoft::WRL::ComPtr<ID3D12Device> device;
		Microsoft::WRL::ComPtr<ID3D12InfoQueue> info;
		if (FAILED(built.gpuMesh->resource->get()->GetDevice(IID_PPV_ARGS(&device)))
			|| FAILED(device.As(&info)))
			return false;
		info->ClearStoredMessages();
		auto compatibility = built.applied;
		compatibility.source = TerrainBuildSource::Heightmap;
		compatibility.gpuNoise = false;
		compatibility.gpuHeights = built.gpuMesh->heights;
		compatibility.cpuModel = true;
		TerrainBuildResult compatibilityResult;
		if (!buildTerrain(std::move(compatibility), compatibilityResult))
			return false;
		const auto modelSnapshot = std::make_shared<ModelResource>(std::move(compatibilityResult.model));
		const auto cpuModel = ModelManager::instance().create(*modelSnapshot);
		Heightmap flat;
		ModelResource occluder;
		TerrainMeshSettings occluderSettings;
		occluderSettings.sizeX = occluderSettings.sizeZ = 27.3f;
		occluderSettings.heightOffset = 12.0f;
		if (!flat.createFlat(2, 2, 0) || !buildTerrainModel(flat, occluderSettings, occluder))
			return false;
		const auto occluderSnapshot = std::make_shared<ModelResource>(std::move(occluder));
		const auto occluderModel = ModelManager::instance().create(*occluderSnapshot);
		if (!cpuModel.isValid() || !occluderModel.isValid())
			return false;
		Scene lights({}, "Terrain test light");
		auto* sun = lights.createGameObject();
		auto* light = sun ? sun->addComponent<LightComponent>() : nullptr;
		LightSettings lightSettings;
		lightSettings.castsShadow = true;
		lightSettings.shadowDistance = 150;
		if (!light || !light->setSettings(lightSettings))
			return false;
		sun->getTransform()->setEulerAngles(DirectX::XM_PIDIV2, 0, 0);
		LightingFrame::instance().capture(nullptr, lights);
		auto material = std::make_shared<MaterialAsset>();
		material->baseColor = Vector4(0.2f, 0.6f, 0.3f, 1);
		material->emissiveColor = Vector3(0.1f, 0.2f, 0.05f);
		material->emissiveIntensity = 1;
		const auto sameImage = [](const DirectX::ScratchImage& a, const DirectX::ScratchImage& b)
			{
				if (a.GetPixelsSize() == 0 || a.GetPixelsSize() != b.GetPixelsSize())
					return false;
				if (std::memcmp(a.GetPixels(), b.GetPixels(), a.GetPixelsSize()) == 0)
					return true;
				DirectX::ScratchImage left, right;
				if (FAILED(DirectX::Convert(a.GetImages(), a.GetImageCount(), a.GetMetadata(),
					DXGI_FORMAT_R32G32B32A32_FLOAT, DirectX::TEX_FILTER_DEFAULT, 0, left))
					|| FAILED(DirectX::Convert(b.GetImages(), b.GetImageCount(), b.GetMetadata(),
						DXGI_FORMAT_R32G32B32A32_FLOAT, DirectX::TEX_FILTER_DEFAULT, 0, right)))
					return false;
				float maximum = 0;
				std::size_t changed = 0;
				for (std::size_t i = 0; i < left.GetPixelsSize(); i += sizeof(float))
				{
					float x, y;
					std::memcpy(&x, left.GetPixels() + i, sizeof(x));
					std::memcpy(&y, right.GetPixels() + i, sizeof(y));
					maximum = std::max(maximum, std::abs(x - y));
					changed += x != y ? 1 : 0;
				}
				std::fprintf(stderr, "Image mismatch: %zu channels, maximum error %.9f\n", changed, maximum);
				return false;
			};
		for (const bool deferred : { false, true })
			for (const Vector3 position : { Vector3(0, 30, 0), Vector3(35, 40, -20), Vector3(1000, 30, 1000) })
			{
				const bool offscreen = position.x == 1000;
				const bool mixed = deferred && position.x == 0;
				const auto viewMaterial = std::make_shared<MaterialAsset>(*material);
				viewMaterial->renderState.surfaceType = deferred ? MaterialSurfaceType::AlphaTest : MaterialSurfaceType::Opaque;
				renderer->setDeferredRenderingEnabled(deferred);
				RenderView view;
				view.camera.position = position;
				view.camera.forward = Vector3(0, -1, 0);
				view.camera.nearClip = 0.1f;
				view.camera.farClip = 200;
				view.camera.view = Matrix(DirectX::XMMatrixLookToLH(position, view.camera.forward, Vector3::UnitZ));
				view.camera.projection = CameraUtils::buildOrthographic(55, 1, 0.1f, 200);
				view.camera.viewProjection = view.camera.view * view.camera.projection;
				view.camera.inverseView = view.camera.view.Invert();
				view.camera.inverseProjection = view.camera.projection.Invert();
				view.camera.inverseViewProjection = view.camera.viewProjection.Invert();
				view.camera.viewportSize = Vector2(256, 256);
				view.camera.inverseViewportSize = Vector2(1.0f / 256, 1.0f / 256);
				view.frustum = CameraUtils::buildWorldFrustum(view.camera.projection, view.camera.inverseView);
				DX12FrameCapture reference;
				for (std::uint32_t variant = 0; variant < 3; ++variant)
				{
					renderer->setOcclusionCullingEnabled(variant == 2);
					for (std::uint32_t repeat = 0; repeat < 3; ++repeat)
					{
						CameraRenderSubmissionQueue::instance().submit(view);
						ModelRenderSubmission submission;
						if (variant == 0)
						{
							submission.model = cpuModel;
							submission.modelSnapshot = modelSnapshot;
							submission.terrainLod = built.lod;
						}
						submission.materialSnapshot = viewMaterial;
						submission.terrainGpuMesh = variant == 0 ? nullptr : drawOnlyGpuMesh;
						submission.worldBounds = variant == 0 ? modelSnapshot->boundingBox : built.gpuMesh->localBounds;
						submission.objectID = 123;
						ModelRenderSubmissionQueue::instance().submit(std::move(submission));
						if (mixed)
						{
							ModelRenderSubmission plane;
							plane.model = occluderModel;
							plane.modelSnapshot = occluderSnapshot;
							plane.materialSnapshot = viewMaterial;
							plane.worldBounds = occluderSnapshot->boundingBox;
							plane.objectID = 124;
							plane.castShadows = false;
							ModelRenderSubmissionQueue::instance().submit(std::move(plane));
						}
						const auto frame = FrameProfiler::instance().beginFrame();
						const bool rendered = renderer->render();
						const bool ended = FrameProfiler::instance().endFrame(frame, 0.1);
						if (!check(rendered && ended, "terrain rendering and frame-slot reuse"))
							return false;
					}
					DX12FrameCapture capture;
					const auto& statistics = renderer->getStatistics();
					if (!renderer->captureFrame(capture) || !validationMessages(*info.Get())
						|| !check((variant == 0 ? (offscreen ? statistics.terrainVisibleChunks == 0 : statistics.terrainVisibleChunks != 0)
							: statistics.terrainGpuLodChunks == built.chunks.size())
							&& (offscreen || (statistics.terrainShadowChunks != 0
								&& std::ranges::all_of(statistics.shadowItems, [](const auto count) { return count != 0; }))),
							"terrain must draw color, depth and all shadow cascades")
						|| !check(variant == 0 || (statistics.renderItemCount == (mixed ? 7u : 5u)
							&& statistics.instanceCount == (mixed ? 7u : 5u)
							&& statistics.indirectCallCount == (mixed && variant == 2 ? 6u : 5u)
							&& statistics.drawCallCount == (mixed ? (variant == 2 ? 1u : 2u) : 0u)),
							"GPU terrain must prepare exactly five items/instances/indirect calls, independent of chunk count"))
						return false;
					if (variant == 0)
					{
						const auto* image = capture.display.GetImage(0, 0, 0);
						if (!offscreen && !check(image && std::memcmp(image->pixels,
							image->pixels + (image->height / 2) * image->rowPitch + (image->width / 2) * 4, 4) != 0,
							"pixel comparison must contain visible terrain rather than two clear frames"))
							return false;
						reference = std::move(capture);
					}
					else if (!check(sameImage(reference.display, capture.display)
						&& (!deferred || sameImage(reference.hdr, capture.hdr)),
						"GPU LOD/Hi-Z rendering must match CPU-reference pixels, including shadows"))
					{
						std::fprintf(stderr, "Variant %u, deferred=%u, camera=(%.2f,%.2f,%.2f)\n",
							variant, deferred ? 1u : 0u, position.x, position.y, position.z);
						return false;
					}
				}
			}
		const std::weak_ptr<const TerrainGpuMeshData> retiredTerrain = drawOnlyGpuMesh;
		drawOnlyGpuMesh.reset();
		built.gpuMesh.reset();
		RenderView retireView;
		retireView.camera.position = Vector3(0, 30, 0);
		retireView.camera.forward = Vector3(0, -1, 0);
		retireView.camera.nearClip = 0.1f;
		retireView.camera.farClip = 200;
		retireView.camera.view = Matrix(DirectX::XMMatrixLookToLH(
			retireView.camera.position, retireView.camera.forward, Vector3::UnitZ));
		retireView.camera.projection = CameraUtils::buildOrthographic(55, 1, 0.1f, 200);
		retireView.camera.viewProjection = retireView.camera.view * retireView.camera.projection;
		retireView.camera.inverseView = retireView.camera.view.Invert();
		retireView.camera.inverseProjection = retireView.camera.projection.Invert();
		retireView.camera.inverseViewProjection = retireView.camera.viewProjection.Invert();
		retireView.camera.viewportSize = Vector2(256, 256);
		retireView.camera.inverseViewportSize = Vector2(1.0f / 256, 1.0f / 256);
		retireView.frustum = CameraUtils::buildWorldFrustum(retireView.camera.projection, retireView.camera.inverseView);
		for (std::uint32_t frame = 0; frame < 3; ++frame)
		{
			CameraRenderSubmissionQueue::instance().submit(retireView);
			ModelRenderSubmission plane;
			plane.model = occluderModel;
			plane.modelSnapshot = occluderSnapshot;
			plane.materialSnapshot = material;
			plane.worldBounds = occluderSnapshot->boundingBox;
			ModelRenderSubmissionQueue::instance().submit(std::move(plane));
			const auto profile = FrameProfiler::instance().beginFrame();
			if (!renderer->render() || !FrameProfiler::instance().endFrame(profile, 0.1)
				|| !check(frame != 0 || !retiredTerrain.expired(),
					"submitted terrain must survive until its frame slot is reusable"))
				return false;
		}
		if (!check(retiredTerrain.expired(), "retired terrain resources must be released after frame-slot reuse"))
			return false;
		ModelManager::instance().unload(cpuModel);
		ModelManager::instance().unload(occluderModel);
		const bool valid = validationMessages(*info.Get());
		info.Reset();
		device.Reset();
		const bool finalized = renderer->finalize();
		return valid && finalized;
	}

	bool testGpuSculpt(DX12Device& device)
	{
		constexpr std::uint32_t width = 37, height = 19;
		std::vector<float> original(width * height);
		for (std::size_t i = 0; i < original.size(); ++i)
			original[i] = static_cast<float>((i * 13) % 97) / 96.0f;
		Heightmap source;
		TerrainMeshSettings mesh;
		mesh.sizeX = 80;
		mesh.sizeZ = 50;
		mesh.heightScale = 15;
		mesh.heightOffset = -3;
		if (!source.assign(width, height, original))
			return false;
		TerrainMaterialSettings material;
		material.enabled = true;
		material.layers[1].slopeBlend = 0;
		ModelResource originalModel;
		std::shared_ptr<TerrainGpuMeshData> previous;
		if (!TerrainGpuMesh::instance().generate(source, mesh, material, originalModel, previous,
			nullptr, nullptr, nullptr, nullptr, false))
			return false;
		std::vector<std::byte> originalBytes(previous->resource->getDescription().Width);
		std::vector<std::byte> originalHeightBytes(previous->heights->resource->getDescription().Width);
		if (!readBuffer(device, *previous->resource->get(), D3D12_RESOURCE_STATE_COMMON, originalBytes)
			|| !readBuffer(device, *previous->heights->resource->get(), D3D12_RESOURCE_STATE_COMMON, originalHeightBytes))
			return false;
		for (const auto mode : { TerrainSculptMode::Raise, TerrainSculptMode::Lower,
			TerrainSculptMode::Flatten, TerrainSculptMode::Smooth })
		{
			TerrainSculptStroke stroke;
			stroke.brush.mode = mode;
			stroke.brush.radius = 6;
			stroke.brush.strength = mode == TerrainSculptMode::Raise || mode == TerrainSculptMode::Lower ? 0.5f : 0.3f;
			stroke.flattenTarget = 0.37f;
			for (std::uint32_t i = 0; i < 35; ++i)
				stroke.points.push_back({ static_cast<float>(i % 7) - 3, static_cast<float>(i % 5) - 2 });
			auto expected = original;
			std::vector<float> scratch;
			for (const auto& point : stroke.points)
			{
				bool changed = false;
				if (!applyTerrainSculptStamp(expected, width, height, mesh, stroke.brush,
					point.x, point.z, stroke.flattenTarget, scratch, changed))
					return false;
			}
			Heightmap result;
			std::shared_ptr<const TerrainGpuHeightData> gpu;
			TerrainGpuMetrics metrics;
			std::optional<TerrainSculptBounds> changedBounds;
			if (!TerrainGpuMesh::instance().sculpt(source, mesh, stroke, result, gpu, nullptr, nullptr, &metrics, &changedBounds)
				|| !check(gpu && gpu->resource && metrics.count == 1
					&& metrics.bytes < original.size() * sizeof(float) * 2 && changedBounds
					&& metrics.sculptHeightUploadBytes == original.size() * sizeof(float) * 2,
					"GPU sculpt must retain heights and read back only the dirty rectangle"))
				return false;
			Heightmap retainedResult;
			auto retainedGpu = previous->heights;
			TerrainGpuMetrics retainedMetrics;
			std::optional<TerrainSculptBounds> retainedBounds;
			if (!TerrainGpuMesh::instance().sculpt(source, mesh, stroke, retainedResult, retainedGpu,
				nullptr, nullptr, &retainedMetrics, &retainedBounds, retainedGpu)
				|| !check(retainedGpu != previous->heights && retainedMetrics.sculptHeightUploadBytes == 0
					&& std::ranges::equal(retainedResult.samples(), result.samples()) && retainedBounds
					&& retainedBounds->minX == changedBounds->minX && retainedBounds->minZ == changedBounds->minZ
					&& retainedBounds->maxX == changedBounds->maxX && retainedBounds->maxZ == changedBounds->maxZ,
					"retained GPU heights must match uploaded strokes without a CPU height upload"))
				return false;
			Heightmap nextUploaded, nextRetained;
			std::shared_ptr<const TerrainGpuHeightData> nextUploadedGpu, nextRetainedGpu;
			if (!TerrainGpuMesh::instance().sculpt(result, mesh, stroke, nextUploaded, nextUploadedGpu)
				|| !TerrainGpuMesh::instance().sculpt(retainedResult, mesh, stroke, nextRetained, nextRetainedGpu,
					nullptr, nullptr, nullptr, nullptr, retainedGpu)
				|| !check(std::ranges::equal(nextUploaded.samples(), nextRetained.samples()),
					"consecutive retained GPU strokes must match CPU-uploaded inputs"))
				return false;
			for (std::size_t i = 0; i < expected.size(); ++i)
				if (!check(std::abs(result.samples()[i] - expected[i]) < 2e-5f
					&& (result.samples()[i] == original[i]
						|| (i % width >= changedBounds->minX && i % width <= changedBounds->maxX
							&& i / width >= changedBounds->minZ && i / width <= changedBounds->maxZ)),
					"GPU sculpt must match ordered CPU stamps within floating-point tolerance"))
					return false;
			ModelResource model;
			std::shared_ptr<TerrainGpuMeshData> gpuMesh;
			if (!TerrainGpuMesh::instance().generate(result, mesh, material, model, gpuMesh,
				nullptr, nullptr, nullptr, gpu.get(), false))
				return false;
			TerrainGpuMeshUpdate update{ previous, *changedBounds };
			ModelResource partialModel;
			std::shared_ptr<TerrainGpuMeshData> partial;
			TerrainGpuMetrics partialMetrics;
			if (!TerrainGpuMesh::instance().generate(result, mesh, material, partialModel, partial,
				nullptr, nullptr, &partialMetrics, gpu.get(), false, &update)
				|| !check(partialMetrics.meshVerticesProcessed
					== static_cast<std::uint64_t>(std::min(width - 1, changedBounds->maxX + 1)
						- (changedBounds->minX > 0 ? changedBounds->minX - 1 : 0) + 1)
						* (std::min(height - 1, changedBounds->maxZ + 1)
						- (changedBounds->minZ > 0 ? changedBounds->minZ - 1 : 0) + 1)
					&& partialMetrics.meshVerticesProcessed < width * height,
					"partial GPU mesh must process exactly the changed rectangle and normal halo"))
				return false;
			std::vector<std::byte> fullBytes(gpuMesh->resource->getDescription().Width);
			std::vector<std::byte> partialBytes(fullBytes.size());
			if (!readBuffer(device, *gpuMesh->resource->get(), D3D12_RESOURCE_STATE_COMMON, fullBytes)
				|| !readBuffer(device, *partial->resource->get(), D3D12_RESOURCE_STATE_COMMON, partialBytes)
				|| !check(fullBytes == partialBytes && partial->resource != previous->resource,
					"partial GPU mesh must match a full rebuild and preserve the previous buffer"))
				return false;
			std::atomic<bool> cancelled{ true };
			const auto oldGpu = gpu;
			const auto oldSamples = std::vector<float>(result.samples().begin(), result.samples().end());
			if (!check(!TerrainGpuMesh::instance().sculpt(source, mesh, stroke, result, gpu, &cancelled)
				&& gpu == oldGpu && std::ranges::equal(result.samples(), oldSamples),
				"cancelled GPU sculpt must preserve both outputs"))
				return false;
		}
		for (const float heightScale : { 1.0f, std::numeric_limits<float>::denorm_min() })
		{
			Heightmap flat, result;
			TerrainMeshSettings tinyMesh;
			tinyMesh.sizeX = tinyMesh.sizeZ = 10;
			tinyMesh.heightScale = heightScale;
			TerrainSculptStroke stroke;
			stroke.brush.radius = 1;
			stroke.brush.strength = std::numeric_limits<float>::denorm_min();
			stroke.points.push_back({ 0, 0 });
			std::shared_ptr<const TerrainGpuHeightData> gpu;
			if (!flat.createFlat(3, 3) || !TerrainGpuMesh::instance().sculpt(flat, tinyMesh, stroke, result, gpu)
				|| !check(result.samples()[4] == (heightScale == 1.0f
					? std::numeric_limits<float>::denorm_min() : 1.0f),
					"GPU sculpt must preserve subnormal strength and height scale"))
				return false;
		}
		{
			TerrainSculptStroke edge;
			edge.brush.mode = TerrainSculptMode::Smooth;
			edge.brush.radius = 5;
			edge.brush.strength = 1;
			edge.points.push_back({ -mesh.sizeX * 0.5f, -mesh.sizeZ * 0.5f });
			auto expected = original;
			std::vector<float> scratch;
			bool changed = false;
			Heightmap result;
			std::shared_ptr<const TerrainGpuHeightData> gpu;
			if (!applyTerrainSculptStamp(expected, width, height, mesh, edge.brush,
				edge.points[0].x, edge.points[0].z, 0, scratch, changed)
				|| !TerrainGpuMesh::instance().sculpt(source, mesh, edge, result, gpu))
				return false;
			for (std::size_t i = 0; i < expected.size(); ++i)
				if (!check(std::abs(result.samples()[i] - expected[i]) < 2e-6f,
					"GPU smooth must clamp the snapshot halo at terrain edges"))
					return false;
			std::optional<TerrainSculptBounds> bounds;
			if (!TerrainGpuMesh::instance().sculpt(source, mesh, edge, result, gpu, nullptr, nullptr, nullptr, &bounds)
				|| !bounds)
				return false;
			ModelResource fullModel, partialModel;
			std::shared_ptr<TerrainGpuMeshData> full, partial;
			TerrainGpuMeshUpdate update{ previous, *bounds };
			if (!TerrainGpuMesh::instance().generate(result, mesh, material, fullModel, full,
				nullptr, nullptr, nullptr, gpu.get(), false)
				|| !TerrainGpuMesh::instance().generate(result, mesh, material, partialModel, partial,
					nullptr, nullptr, nullptr, gpu.get(), false, &update))
				return false;
			std::vector<std::byte> fullBytes(full->resource->getDescription().Width), partialBytes(fullBytes.size());
			if (!readBuffer(device, *full->resource->get(), D3D12_RESOURCE_STATE_COMMON, fullBytes)
				|| !readBuffer(device, *partial->resource->get(), D3D12_RESOURCE_STATE_COMMON, partialBytes)
				|| !check(fullBytes == partialBytes, "partial mesh update must handle terrain-edge halos"))
				return false;
			update.changed = { width - 1, height - 1, width - 1, height - 1 };
			const auto retained = partial;
			if (!check(!TerrainGpuMesh::instance().generate(result, mesh, material, partialModel, partial,
				nullptr, nullptr, nullptr, gpu.get(), false, &update) && partial == retained,
				"out-of-bounds height changes must reject a partial update without replacing its output"))
				return false;
		}
		{
			TerrainBuildRequest request;
			request.heightmap = source;
			request.mesh = mesh;
			request.material = material;
			request.chunks.cellsPerChunk = 16;
			request.cpuModel = false;
			request.sculptStroke.emplace();
			request.sculptStroke->brush.radius = 3;
			request.sculptStroke->points.push_back({ 0, 0 });
			request.sculptPreviousMesh = previous;
			request.gpuHeights = previous->heights;
			TerrainBuildResult partial, full;
			TerrainBuildMetrics partialMetrics, fullMetrics;
			if (!buildTerrain(request, partial, nullptr, nullptr, &partialMetrics))
				return false;
			request.sculptPreviousMesh.reset();
			request.gpuHeights.reset();
			if (!buildTerrain(request, full, nullptr, nullptr, &fullMetrics)
				|| !check(partialMetrics.gpu.meshVerticesProcessed < fullMetrics.gpu.meshVerticesProcessed
					&& fullMetrics.gpu.meshVerticesProcessed == width * height
					&& partialMetrics.gpu.sculptHeightUploadBytes == 0
					&& fullMetrics.gpu.sculptHeightUploadBytes == original.size() * sizeof(float) * 2,
					"sculpt builds must use the partial mesh dispatch"))
				return false;
			std::vector<std::byte> partialBytes(partial.gpuMesh->resource->getDescription().Width);
			std::vector<std::byte> fullBytes(partialBytes.size());
			std::vector<std::byte> partialChunks(partial.gpuMesh->chunkMetadataResource->getDescription().Width);
			std::vector<std::byte> fullChunks(partialChunks.size());
			if (!readBuffer(device, *partial.gpuMesh->resource->get(), D3D12_RESOURCE_STATE_COMMON, partialBytes)
				|| !readBuffer(device, *full.gpuMesh->resource->get(), D3D12_RESOURCE_STATE_COMMON, fullBytes)
				|| !readBuffer(device, *partial.gpuMesh->chunkMetadataResource->get(), D3D12_RESOURCE_STATE_COMMON, partialChunks)
				|| !readBuffer(device, *full.gpuMesh->chunkMetadataResource->get(), D3D12_RESOURCE_STATE_COMMON, fullChunks)
				|| !check(partialBytes == fullBytes && partialChunks == fullChunks,
					"partial sculpt builds must match full geometry and chunk bounds"))
				return false;
		}
		{
			TerrainSculptStroke stroke;
			stroke.points.push_back({ 0, 0 });
			auto mismatch = std::make_shared<TerrainGpuHeightData>(*previous->heights);
			mismatch->samples[0] = mismatch->samples[0] == 0.0f ? 1.0f : 0.0f;
			Heightmap result = source;
			auto output = previous->heights;
			if (!check(!TerrainGpuMesh::instance().sculpt(source, mesh, stroke, result, output,
				nullptr, nullptr, nullptr, nullptr, mismatch)
				&& output == previous->heights && std::ranges::equal(result.samples(), source.samples()),
				"mismatched retained GPU heights must preserve both outputs"))
				return false;
		}
		std::vector<std::byte> retainedBytes(originalBytes.size());
		std::vector<std::byte> retainedHeightBytes(originalHeightBytes.size());
		if (!readBuffer(device, *previous->resource->get(), D3D12_RESOURCE_STATE_COMMON, retainedBytes)
			|| !readBuffer(device, *previous->heights->resource->get(), D3D12_RESOURCE_STATE_COMMON, retainedHeightBytes)
			|| !check(retainedBytes == originalBytes && retainedHeightBytes == originalHeightBytes,
				"partial updates and GPU strokes must not modify live source buffers"))
			return false;
		{
			TerrainBuildRequest request;
			request.cpuModel = false;
			request.sculptStroke.emplace();
			request.skipUnchangedSculpt = true;
			request.sculptStroke->points.push_back({ 0, 0 });
			TerrainBuildResult result;
			if (!request.heightmap.createFlat(5, 5, 1)
				|| !buildTerrain(request, result)
				|| !check(result.unchanged && !result.gpuMesh,
					"an unchanged GPU stroke must not rebuild dependent resources"))
				return false;
			request.skipUnchangedSculpt = false;
			TerrainBuildResult rebuilt;
			if (!buildTerrain(request, rebuilt)
				|| !check(!rebuilt.unchanged && rebuilt.gpuMesh,
					"a no-op stroke must build resources unless explicitly skipped"))
				return false;
		}
		return true;
	}

	bool runTests(DX12Device& device)
	{
		if (!testGpuSculpt(device) || !testSnapshotFreeBuild(device))
			return false;
		for (const auto dimensions : { std::pair{ 2u, 2u }, { 3u, 7u }, { 4u, 4u }, { 4u, 5u },
			{ 5u, 5u }, { 6u, 7u }, { 17u, 17u }, { 18u, 35u },
			{ 33u, 33u }, { 37u, 19u }, { 66u, 50u }, { 129u, 70u }, { 1025u, 1025u } })
			for (const auto chunkCells : { 16u, 17u, 31u, 64u, 1024u })
				if (!testTopology(device, dimensions.first, dimensions.second, chunkCells, true, 4))
					return false;
		for (const auto maxLevel : { 1u, 2u, 3u, 4u })
			if (!testTopology(device, 37, 19, 16, false, maxLevel)
				|| !testTopology(device, 37, 19, 16, true, maxLevel))
				return false;
		TerrainMeshSettings settings;
		TerrainMaterialSettings material;
		material.enabled = true;
		material.layers[1].slopeBlend = 0;
		material.layers[1].minimumSlope = 0;
		material.layers[1].maximumSlope = 0;
		material.layers[1].minimumHeight = 0;
		material.layers[1].maximumHeight = 1;
		material.layers[2].strength = 0;
		material.layers[3].strength = 0;
		for (const float value : { 0.0f, 0.37f, 1.0f, std::numeric_limits<float>::denorm_min() })
		{
			Heightmap flat;
			if (!flat.createFlat(33, 17, value) || !testMesh(device, flat, settings, material, true))
				return false;
		}
		{
			Heightmap maximum;
			TerrainMaterialSettings disabled;
			if (!maximum.createFlat(Heightmap::MAX_DIMENSION, Heightmap::MAX_DIMENSION, 0.25f)
				|| !testMesh(device, maximum, settings, disabled, true))
				return false;
		}
		{
			Heightmap flat;
			ModelResource model;
			std::shared_ptr<TerrainGpuMeshData> gpu;
			if (!flat.createFlat(2, 2, 0.5f)
				|| !TerrainGpuMesh::instance().generateFromFlat(flat, settings, material, model, gpu))
				return false;
			for (const auto& vertex : model.meshes[0].vertices)
				if (!check(vertex.color == Vector4(0, 1, 0, 0), "zero-width slope band must cover a flat surface"))
					return false;
			auto tinyMaterial = material;
			tinyMaterial.layers[1].strength = std::numeric_limits<float>::denorm_min();
			if (!TerrainGpuMesh::instance().generateFromFlat(flat, settings, tinyMaterial, model, gpu))
				return false;
			for (const auto& vertex : model.meshes[0].vertices)
				if (!check(vertex.color.y == tinyMaterial.layers[1].strength, "subnormal layer strength must survive GPU arithmetic"))
					return false;
		}
		Heightmap ramp;
		std::vector<float> samples(37 * 19);
		for (std::size_t z = 0; z < 19; ++z)
			for (std::size_t x = 0; x < 37; ++x)
				samples[z * 37 + x] = static_cast<float>(x + z) / 54.0f;
		if (!ramp.assign(37, 19, samples))
			return false;
		material.layers[1].minimumSlope = 1;
		material.layers[1].maximumSlope = 45;
		for (const float blend : { 0.0f, 0.00001f, 0.5f, 5.0f, std::numeric_limits<float>::denorm_min() })
		{
			material.layers[1].slopeBlend = blend;
			if (!testMesh(device, ramp, settings, material, false))
				return false;
		}
		for (const float scale : { 0.0f, 100000.0f, std::numeric_limits<float>::denorm_min() })
		{
			settings.heightScale = scale;
			settings.heightOffset = -0.5f;
			if (!testMesh(device, ramp, settings, material, false))
				return false;
		}
		settings = {};
		for (const float scale : { 0.0f, 20.0f, std::numeric_limits<float>::denorm_min() })
		{
			TerrainNoiseSettings noise;
			noise.width = 17;
			noise.height = 9;
			noise.offsetX = -100000;
			noise.offsetZ = 100000;
			noise.octaves = 12;
			noise.lacunarity = 4;
			settings.heightScale = scale;
			Heightmap heights;
			ModelResource model;
			std::shared_ptr<TerrainGpuMeshData> gpu;
			TerrainGpuMetrics metrics;
			if (!TerrainGpuMesh::instance().generateFromNoise(noise, settings, material,
				heights, model, gpu, nullptr, nullptr, &metrics)
				|| !check(metrics.count == 2 && metrics.bytes == heights.samples().size() * 72u,
					"chained noise must not regenerate or read back indices"))
				return false;
			for (std::size_t index = 0; index < heights.samples().size(); ++index)
				if (!check(model.meshes[0].vertices[index].position.y == heights.samples()[index] * scale,
					"chained height transform must agree without CPU regeneration"))
					return false;
			if (!compareGpuSnapshot(device, model, *gpu))
				return false;
		}
		settings = {};
		TerrainBuildRequest request;
		request.source = TerrainBuildSource::Noise;
		request.gpuNoise = true;
		request.noise.width = 37;
		request.noise.height = 19;
		request.material = material;
		request.chunks.cellsPerChunk = 16;
		request.lod.enabled = true;
		TerrainBuildResult result;
		if (!check(buildTerrain(std::move(request), result) && result.gpuMesh
			&& result.gpuMesh->chunkIndexBufferViews.size() == result.model.meshes.size(), "chunk/LOD GPU geometry"))
			return false;
		std::vector<std::byte> metadata(result.gpuMesh->chunkMetadataResource->getDescription().Width), retained(metadata.size());
		TerrainBuildRequest replacementRequest;
		replacementRequest.source = TerrainBuildSource::Flat;
		replacementRequest.chunks.cellsPerChunk = 31;
		TerrainBuildResult replacement;
		TerrainBuildMetrics replacementMetrics;
		if (!readBuffer(device, *result.gpuMesh->chunkMetadataResource->get(), D3D12_RESOURCE_STATE_COMMON, metadata)
			|| !buildTerrain(std::move(replacementRequest), replacement, nullptr, nullptr, &replacementMetrics)
			|| !readBuffer(device, *result.gpuMesh->chunkMetadataResource->get(), D3D12_RESOURCE_STATE_COMMON, retained)
			|| !check(metadata == retained
				&& result.gpuMesh->chunkMetadataResource != replacement.gpuMesh->chunkMetadataResource,
				"queued terrain metadata must survive the next worker build unchanged")
			|| !check(replacementMetrics.generatedGpuMeshBytes == replacement.gpuMesh->resource->getDescription().Width
				+ replacement.gpuMesh->chunkIndexResource->getDescription().Width
				+ replacement.gpuMesh->chunkMetadataResource->getDescription().Width,
				"retained GPU geometry accounting must include immutable chunk metadata")
			|| !testSelection(device, result.chunks, *result.lod, *result.gpuMesh, false))
			return false;
		DX12Fence fence;
		ModelGpuCache cache;
		if (!fence.initialize(*device.get()) || !cache.initialize(device, fence))
			return false;
		const auto model = ModelManager::instance().create(std::move(result.model));
		const auto* cachedResource = model.isValid() ? cache.getOrCreate(model, {}, result.gpuMesh) : nullptr;
		const bool cached = cachedResource && cachedResource->terrainGpuMesh == result.gpuMesh
			&& std::all_of(cachedResource->meshes.begin(), cachedResource->meshes.end(),
				[](const auto& mesh) { return mesh && !mesh->vertexBuffer.get() && !mesh->indexBuffer.get(); });
		ModelManager::instance().unload(model);
		cache.collectGarbage();
		const bool finalized = cache.finalize();
		fence.finalize();
		if (!check(cached && finalized, "narrow-weight GPU model cache must remain usable"))
			return false;
		std::atomic<bool> cancelled{ true };
		ModelResource untouched;
		std::shared_ptr<TerrainGpuMeshData> gpu;
		return check(!TerrainGpuMesh::instance().generate(ramp, settings, material, untouched, gpu, &cancelled)
			&& untouched.meshes.empty() && !gpu, "cancelled build must not publish");
	}
}

int main()
{
	using namespace Engine;
	LoggerConfig logger;
	logger.useFile = false;
	if (!Logger::instance().initialize(logger))
		return 1;
	DX12Device device;
	if (!device.initialize({ .enableDebugLayer = true, .enableGpuBasedValidation = true }))
		return 1;
	Microsoft::WRL::ComPtr<ID3D12InfoQueue> info;
	if (FAILED(device.get()->QueryInterface(IID_PPV_ARGS(&info))))
		return 1;
	info->ClearStoredMessages();
	if (!TerrainGpuNoise::instance().initialize(*device.get()) || !TerrainGpuMesh::instance().initialize(*device.get()))
	{
		validationMessages(*info.Get());
		return 1;
	}
	bool success = runTests(device);
	success = TerrainGpuMesh::instance().shutdown() && success;
	success = TerrainGpuNoise::instance().shutdown() && success;
	if (success)
		success = testHeadlessBuild();
	success = validationMessages(*info.Get()) && success;
	info.Reset();
	device.finalize();
	if (success && JobSystem::instance().initialize(2))
	{
		success = testRendering();
		JobSystem::instance().finalize();
	}
	else
		success = false;
	Logger::instance().finalize();
	if (success)
		std::puts("Terrain GPU mesh, topology, LOD and rendering regression tests passed.");
	return success ? 0 : 1;
}
