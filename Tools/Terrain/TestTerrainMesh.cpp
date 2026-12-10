#include "Pch.h"
#include "Core\Logging\Logger.h"
#include "Graphics\DirectX12\Device\Device.h"
#include "Graphics\Model\ModelGpuCache.h"
#include "Terrain\Generation\TerrainBuild.h"
#include "Terrain\Generation\TerrainGpuMesh.h"
#include "Terrain\Generation\TerrainGpuNoise.h"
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

	bool runTests(DX12Device& device)
	{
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
			&& result.gpuMesh->chunkIndices.size() == result.model.meshes.size(), "chunk/LOD GPU geometry"))
			return false;
		DX12Fence fence;
		ModelGpuCache cache;
		if (!fence.initialize(*device.get()) || !cache.initialize(device, fence))
			return false;
		const auto model = ModelManager::instance().create(std::move(result.model));
		const auto* cachedResource = model.isValid() ? cache.getOrCreate(model, {}, result.gpuMesh) : nullptr;
		const bool cached = cachedResource && cachedResource->terrainGpuMesh == result.gpuMesh
			&& std::all_of(cachedResource->meshes.begin(), cachedResource->meshes.end(),
				[](const auto& mesh) { return mesh && !mesh->vertexBuffer.get(); });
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
	for (UINT64 i = 0; i < info->GetNumStoredMessagesAllowedByRetrievalFilter(); ++i)
	{
		SIZE_T bytes = 0;
		info->GetMessage(i, nullptr, &bytes);
		std::vector<std::byte> storage(bytes);
		auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
		if (SUCCEEDED(info->GetMessage(i, message, &bytes)) && message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
		{
			std::fprintf(stderr, "D3D12 validation: %s\n", message->pDescription);
			success = false;
		}
	}
	device.finalize();
	Logger::instance().finalize();
	if (success)
		std::puts("Terrain mesh GPU regression tests passed.");
	return success ? 0 : 1;
}
