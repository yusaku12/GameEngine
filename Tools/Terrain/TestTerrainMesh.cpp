#include "Pch.h"
#include "Core\Logging\Logger.h"
#include "Graphics\DirectX12\Device\Device.h"
#include "Graphics\Model\ModelGpuCache.h"
#include "Terrain\Generation\TerrainBuild.h"
#include "Terrain\Generation\TerrainGpuMesh.h"
#include "Terrain\Generation\TerrainGpuNoise.h"
#include "Graphics\DirectX12\Culling\TerrainLodSelection.h"
#include "Graphics\Renderer\RenderQueue.h"
#include "Graphics\DirectX12\Rendering\Renderer.h"
#include "Graphics\DirectX12\Diagnostics\FrameCapture.h"
#include "Graphics\Camera\CameraRenderSubmission.h"
#include "Graphics\Camera\CameraUtils.h"
#include "Assets\Material\MaterialAsset.h"
#include "Core\Scene\Scene.h"
#include "Core\Profiling\FrameProfiler.h"
#include "Core\Threading\JobSystem.h"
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

	bool testSelection(DX12Device& device, const std::vector<TerrainChunk>& chunks,
		const TerrainLodSnapshot& lod, const TerrainGpuMeshData& gpu)
	{
		DX12CommandQueue queue;
		DX12Fence fence;
		DX12CommandList commands;
		DX12TerrainLodSelection selection;
		if (!queue.initialize(*device.get(), DX12CommandQueueType::DIRECT) || !fence.initialize(*device.get())
			|| !commands.initialize(*device.get(), DX12CommandQueueType::DIRECT))
			return false;
		RenderQueue items;
		for (std::size_t i = 0; i < chunks.size(); ++i)
			for (const auto pass : { RenderPassType::Opaque, RenderPassType::DepthOnly,
				RenderPassType::Shadow, RenderPassType::Shadow1, RenderPassType::Shadow2 })
			{
				RenderItem item;
				item.vertexBuffer = &gpu.vertexBufferView;
				item.indexBuffer = &gpu.chunkIndexBufferViews[i];
				item.worldBounds = chunks[i].bounds;
				item.indexCount = lod.chunks[i].levels[0].count;
				item.terrainLod = &lod.chunks[i];
				item.terrainLodSettings = &lod.settings;
				item.pass = pass;
				if (!items.submit(item))
					return false;
			}
		items.sort();
		for (const Vector3 camera : { Vector3::Zero, Vector3(0, 70, 0), Vector3(0, 100, 0),
			Vector3(0, 220, 0), Vector3(0, 420, 0), Vector3(1000, 500, -1000) })
		{
			if (!commands.begin(fence)
				|| !selection.record(commands, *device.get(), fence, items.getItems(), camera) || !commands.close())
				return false;
			ID3D12CommandList* lists[]{ commands.getForExecution() };
			if (!queue.execute(lists))
				return false;
			const auto submitted = fence.signal(*queue.get());
			if (!submitted || !commands.markSubmitted(submitted) || !selection.markSubmitted(submitted)
				|| !fence.waitOnCpu(submitted))
				return false;
			std::vector<D3D12_DRAW_INDEXED_ARGUMENTS> draws(items.getItems().size());
			if (!readBuffer(device, *selection.arguments(),
				D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
				std::as_writable_bytes(std::span(draws))))
				return false;
			for (std::size_t i = 0; i < items.getItems().size(); ++i)
			{
				const auto& item = items.getItems()[i];
				const auto& draw = draws[selection.commandIndex(i)];
				const auto level = isShadowPass(item.pass) ? 0
					: selectTerrainLod(lod.settings, item.worldBounds, camera, item.terrainLod->levelCount);
				const auto range = item.terrainLod->levels[level];
				if (!check(draw.IndexCountPerInstance == range.count && draw.StartIndexLocation == range.start
					&& draw.InstanceCount == 1 && draw.BaseVertexLocation == 0 && draw.StartInstanceLocation == 0,
					"GPU per-view selection must agree for depth/color and retain full shadow cascades"))
					return false;
			}
		}
		return selection.finalize();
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
		return chunks.size() > 64 || testSelection(device, chunks, lod, *gpu);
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
		TerrainBuildResult built;
		if (!buildTerrain(std::move(request), built))
			return false;
		Microsoft::WRL::ComPtr<ID3D12Device> device;
		Microsoft::WRL::ComPtr<ID3D12InfoQueue> info;
		if (FAILED(built.gpuMesh->resource->get()->GetDevice(IID_PPV_ARGS(&device)))
			|| FAILED(device.As(&info)))
			return false;
		info->ClearStoredMessages();
		const auto modelSnapshot = std::make_shared<ModelResource>(std::move(built.model));
		const auto cpuModel = ModelManager::instance().create(*modelSnapshot);
		const auto gpuModel = ModelManager::instance().create(*modelSnapshot);
		if (!cpuModel.isValid() || !gpuModel.isValid())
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
				return a.GetPixelsSize() != 0 && a.GetPixelsSize() == b.GetPixelsSize()
					&& std::memcmp(a.GetPixels(), b.GetPixels(), a.GetPixelsSize()) == 0;
			};
		for (const bool deferred : { false, true })
			for (const Vector3 position : { Vector3(0, 30, 0), Vector3(35, 40, -20) })
			{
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
						submission.model = variant == 0 ? cpuModel : gpuModel;
						submission.modelSnapshot = modelSnapshot;
						submission.materialSnapshot = material;
						submission.terrainLod = built.lod;
						submission.terrainGpuMesh = variant == 0 ? nullptr : built.gpuMesh;
						submission.worldBounds = modelSnapshot->boundingBox;
						submission.objectID = 123;
						ModelRenderSubmissionQueue::instance().submit(std::move(submission));
						const auto frame = FrameProfiler::instance().beginFrame();
						const bool rendered = renderer->render();
						const bool ended = FrameProfiler::instance().endFrame(frame, 0.1);
						if (!check(rendered && ended, "terrain rendering and frame-slot reuse"))
							return false;
					}
					DX12FrameCapture capture;
					const auto& statistics = renderer->getStatistics();
					if (!renderer->captureFrame(capture)
						|| !check(statistics.terrainVisibleChunks != 0 && statistics.terrainShadowChunks != 0
							&& std::ranges::all_of(statistics.shadowItems, [](const auto count) { return count != 0; }),
							"terrain must draw color, depth and all shadow cascades")
						|| !check(variant == 0 || (statistics.terrainGpuLodChunks != 0
							&& statistics.indirectCallCount > statistics.terrainVisibleChunks),
							"GPU LOD must use indirect draws for depth and shadows as well as color"))
						return false;
					if (variant == 0)
					{
						const auto* image = capture.display.GetImage(0, 0, 0);
						if (!check(image && std::memcmp(image->pixels,
							image->pixels + (image->height / 2) * image->rowPitch + (image->width / 2) * 4, 4) != 0,
							"pixel comparison must contain visible terrain rather than two clear frames"))
							return false;
						reference = std::move(capture);
					}
					else if (!check(sameImage(reference.display, capture.display)
						&& (!deferred || sameImage(reference.hdr, capture.hdr)),
						"GPU LOD/Hi-Z rendering must match CPU-reference pixels, including shadows"))
						return false;
				}
			}
		ModelManager::instance().unload(cpuModel);
		ModelManager::instance().unload(gpuModel);
		const bool valid = validationMessages(*info.Get());
		built.gpuMesh.reset();
		info.Reset();
		device.Reset();
		const bool finalized = renderer->finalize();
		return valid && finalized;
	}

	bool runTests(DX12Device& device)
	{
		for (const auto dimensions : { std::pair{ 2u, 2u }, { 3u, 7u }, { 17u, 17u }, { 18u, 35u },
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
		return 1;
	bool success = runTests(device);
	success = TerrainGpuMesh::instance().shutdown() && success;
	success = TerrainGpuNoise::instance().shutdown() && success;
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
