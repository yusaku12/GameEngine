#include "Pch.h"
#include "Terrain\Generation\TerrainBuildOperation.h"
#include "Terrain\Generation\TerrainGpuMesh.h"
#include "Terrain\Generation\TerrainBuild.h"
#include "Terrain\Generation\TerrainGpuNoise.h"
#include "Terrain\Generation\TerrainGpuProfiling.h"
#include "Terrain\Data\Heightmap.h"
#include "Assets\Model\Resource\ModelResource.h"
#include "Graphics\Shader\Shader.h"
#include "Core\Logging\Logger.h"
#include "Core\Math\MathFunction.h"
#include <cmath>
#include <bit>
#include <limits>

namespace Engine
{
	namespace
	{
		struct Sample { float height, y; };
		struct Axis { float position, uv; };
		struct VertexSnapshot
		{
			Vector3 position, normal, tangent, bitangent;
			Vector4 color;
		};
		static_assert(sizeof(VertexSnapshot) == 64 && offsetof(VertexSnapshot, color) == 48);
		struct Layer
		{
			float minimumHeight, maximumHeight, heightBlend;
			float minimumSlope, maximumSlope, slopeBlend, strength;
		};
		struct Recipe
		{
			std::uint32_t width, height, enabled, layerCount, snapshotEnabled, originX, originZ, endX, endZ;
			float heightScale, heightOffset;
		};
		struct VegetationRecipe
		{
			std::uint32_t width, height, candidateCount, seed;
			float sizeX, sizeZ, heightScale, heightOffset;
			float minimumHeight, maximumHeight, minimumSlope, maximumSlope;
			float minimumScale, maximumScale;
			std::uint32_t padding0, padding1;
			float minimumSpacing = 0, rootOffset = 0;
			std::uint32_t maxInstances = 0, alignToNormal = 0, bucketCount = 0;
		};
		struct SculptRecipe
		{
			std::uint32_t width, height, minX, minZ, maxX, maxZ, mode;
			float sizeX, sizeZ, heightScale, heightOffset, centerX, centerZ, radius, strength, falloff, flattenTarget;
			float firstX, firstZ;
			std::uint32_t captureFlattenTarget;
		};
		static_assert(sizeof(Sample) == 8 && sizeof(Axis) == 8 && sizeof(Layer) == 28 && sizeof(Recipe) == 44);
		static_assert(sizeof(VegetationRecipe) == 84);
		static_assert(sizeof(SculptRecipe) == 80);
		static_assert(sizeof(ModelVertex) == 96 && offsetof(ModelVertex, position) == 0
			&& offsetof(ModelVertex, normal) == 12 && offsetof(ModelVertex, tangent) == 24
			&& offsetof(ModelVertex, bitangent) == 36 && offsetof(ModelVertex, texCoord) == 48
			&& offsetof(ModelVertex, color) == 56 && offsetof(ModelVertex, boneIndices) == 72
			&& offsetof(ModelVertex, boneWeights) == 80);

		bool validateGpuHeightInput(const TerrainGpuHeightData& input, const Heightmap& heights,
			ID3D12Device& device, const std::atomic<bool>* cancelled)
		{
			Microsoft::WRL::ComPtr<ID3D12Device> owner;
			if (!input.resource || !input.resource->get()
				|| input.width != heights.width() || input.height != heights.height()
				|| input.resource->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
				|| input.resource->getDescription().Width != heights.samples().size() * sizeof(Sample)
				|| (!input.samples.empty() && input.samples.size() != heights.samples().size())
				|| FAILED(input.resource->get()->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != &device)
			{
				LOG_ERROR("[TerrainGpuMesh] GPU heights do not match the terrain or device.");
				return false;
			}
			for (std::size_t i = 0; i < input.samples.size(); ++i)
			{
				if (i % 4096 == 0 && cancelled && cancelled->load(std::memory_order_acquire))
					return false;
				if (input.samples[i] != heights.samples()[i])
				{
					LOG_ERROR("[TerrainGpuMesh] GPU heights differ from the CPU heightmap.");
					return false;
				}
			}
			return true;
		}

		bool validateGpuHeightResource(const TerrainGpuHeightData& input, ID3D12Device& device)
		{
			Microsoft::WRL::ComPtr<ID3D12Device> owner;
			if (input.width < 2 || input.height < 2 || input.width > Heightmap::MAX_DIMENSION
				|| input.height > Heightmap::MAX_DIMENSION || !input.resource || !input.resource->get()
				|| input.resource->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
				|| input.resource->getDescription().Width != static_cast<std::uint64_t>(input.width) * input.height * sizeof(Sample)
				|| FAILED(input.resource->get()->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != &device)
			{
				LOG_ERROR("[TerrainGpuMesh] Invalid canonical GPU height resource.");
				return false;
			}
			return true;
		}
	}

	TerrainGpuMesh& TerrainGpuMesh::instance()
	{
		static TerrainGpuMesh backend;
		return backend;
	}

	bool TerrainGpuMesh::initialize(ID3D12Device& device)
	{
		if (!shutdown())
			return false;
		const std::scoped_lock lock(m_mutex);
		m_device = &device;
		DX12Shader shader;
		DX12Shader vegetationShader;
		DX12Shader sculptShader, sculptInfluenceShader;
		DX12Shader chunkShader, indexShader;
		std::array<D3D12_ROOT_PARAMETER, 6> topologyParameters{};
		topologyParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		topologyParameters[0].Constants = { 0, 0, 6 };
		for (std::uint32_t index = 0; index < 2; ++index)
		{
			topologyParameters[index + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			topologyParameters[index + 1].Descriptor.ShaderRegister = index;
			topologyParameters[index + 3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			topologyParameters[index + 3].Descriptor.ShaderRegister = index;
		}
		topologyParameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		topologyParameters[5].Descriptor.ShaderRegister = 2;
		std::array<D3D12_ROOT_PARAMETER, 6> parameters{};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters[0].Constants = { 0, 0, sizeof(Recipe) / sizeof(std::uint32_t) };
		for (std::uint32_t index = 0; index < 3; ++index)
		{
			parameters[index + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			parameters[index + 1].Descriptor.ShaderRegister = index;
		}
		parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		parameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		parameters[5].Descriptor.ShaderRegister = 1;
		std::array<D3D12_ROOT_PARAMETER, 9> vegetationParameters{};
		vegetationParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		vegetationParameters[0].Constants = { 0, 0, sizeof(VegetationRecipe) / sizeof(std::uint32_t) };
		vegetationParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		vegetationParameters[1].Descriptor.ShaderRegister = 0;
		vegetationParameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		for (std::uint32_t index = 1; index < 7; ++index)
		{
			vegetationParameters[index + 2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			vegetationParameters[index + 2].Descriptor.ShaderRegister = index;
		}
		std::array<D3D12_ROOT_PARAMETER, 6> sculptParameters{};
		sculptParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		sculptParameters[0].Constants = { 0, 0, sizeof(SculptRecipe) / sizeof(std::uint32_t) };
		sculptParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		sculptParameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		sculptParameters[2].Descriptor.ShaderRegister = 1;
		sculptParameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		sculptParameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		sculptParameters[4].Descriptor.ShaderRegister = 2;
		sculptParameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		sculptParameters[5].Descriptor.ShaderRegister = 1;
		std::array<D3D12_ROOT_PARAMETER, 2> sculptInfluenceParameters{};
		sculptInfluenceParameters[0] = sculptParameters[0];
		sculptInfluenceParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		if (!shader.load({ "Assets\\Shaders\\Compiled\\TerrainMesh_csMain_cs.cso" })
			|| !m_pipeline.initialize(device, shader, parameters)
			|| !chunkShader.load({ "Assets\\Shaders\\Compiled\\TerrainTopology_csChunks_cs.cso" })
			|| !indexShader.load({ "Assets\\Shaders\\Compiled\\TerrainTopology_csIndices_cs.cso" })
			|| !m_chunkPipeline.initialize(device, chunkShader, topologyParameters)
			|| !m_indexPipeline.initialize(device, indexShader, topologyParameters)
			|| !m_queue.initialize(device, DX12CommandQueueType::COMPUTE)
			|| !m_fence.initialize(device) || !m_commands.initialize(device, DX12CommandQueueType::COMPUTE))
		{
			LOG_ERROR("[TerrainGpuMesh] Cannot initialize compute pipeline/queue.");
			return false;
		}
		if (!sculptShader.load({ "Assets\\Shaders\\Compiled\\TerrainSculpt_csMain_cs.cso" })
			|| !m_sculptPipeline.initialize(device, sculptShader, sculptParameters)
			|| !sculptShader.load({ "Assets\\Shaders\\Compiled\\TerrainSculpt_csPrepare_cs.cso" })
			|| !m_sculptPreparePipeline.initialize(device, sculptShader, sculptParameters)
			|| !sculptShader.load({ "Assets\\Shaders\\Compiled\\TerrainSculpt_csCompare_cs.cso" })
			|| !m_sculptComparePipeline.initialize(device, sculptShader, sculptParameters)
			|| !sculptInfluenceShader.load({ "Assets\\Shaders\\Compiled\\TerrainSculptInfluence_csMain_cs.cso" })
			|| !m_sculptInfluencePipeline.initialize(device, sculptInfluenceShader, sculptInfluenceParameters))
		{
			LOG_ERROR("[TerrainGpuMesh] Cannot initialize the GPU sculpt pipeline.");
			return false;
		}
		if (vegetationShader.load({ "Assets\\Shaders\\Compiled\\TerrainVegetation_csMain_cs.cso" })
			&& m_vegetationPipeline.initialize(device, vegetationShader, vegetationParameters))
		{
			const std::array entries{ "csClear", "csHash", "csSelect", "csCount", "csScan", "csEmit" };
			bool ready = true;
			for (std::size_t index = 0; index < entries.size(); ++index)
			{
				if (!vegetationShader.load({ std::format("Assets\\Shaders\\Compiled\\TerrainVegetation_{}_cs.cso", entries[index]) })
					|| !m_vegetationPlacementPipelines[index].initialize(device, vegetationShader, vegetationParameters))
				{
					ready = false;
					break;
				}
			}
			m_vegetationAvailable.store(ready, std::memory_order_release);
			if (!ready)
				LOG_WARNING("[TerrainGpuMesh] GPU vegetation placement is unavailable; CPU compatibility placement remains active.");
		}
		else
		{
			m_vegetationPipeline.finalize();
			for (auto& pipeline : m_vegetationPlacementPipelines)
				pipeline.finalize();
			LOG_WARNING("[TerrainGpuMesh] GPU vegetation candidate pipeline is unavailable; CPU placement remains active.");
		}
		if (!initializeErosion(device))
			return false;
		m_noiseProfilingAvailable = m_noiseProfiler.initialize(device, *m_queue.get(), m_fence);
		m_meshProfilingAvailable = m_meshProfiler.initialize(device, *m_queue.get(), m_fence);
		m_vegetationProfilingAvailable = m_vegetationProfiler.initialize(device, *m_queue.get(), m_fence);
		m_erosionProfilingAvailable = m_erosionProfiler.initialize(device, *m_queue.get(), m_fence);
		if (!m_noiseProfilingAvailable || !m_meshProfilingAvailable || !m_vegetationProfilingAvailable || !m_erosionProfilingAvailable)
			LOG_WARNING("[TerrainGpuMesh] Some GPU timestamp measurements are unavailable.");
		m_available.store(true, std::memory_order_release);
		m_initialized.store(true, std::memory_order_release);
		return true;
	}

	bool TerrainGpuMesh::drain(TerrainGpuMetrics* metrics)
	{
		if (!m_submitted)
			return true;
		if (m_pendingFence == 0)
			m_pendingFence = m_fence.signal(*m_queue.get());
		if (metrics && m_pendingFence != 0 && !m_fence.isComplete(m_pendingFence))
			++metrics->cpuFenceWaitCount;
		if (m_pendingFence == 0 || (!m_fence.isComplete(m_pendingFence) && !m_fence.waitOnCpu(m_pendingFence)))
		{
			LOG_CRITICAL("[TerrainGpuMesh] Cannot retire submitted compute work; resources retained.");
			return false;
		}
		m_submitted = false;
		m_pendingFence = 0;
		m_input.reset();
		m_previousInput.reset();
		m_vegetationPendingResources.clear();
		return true;
	}

	bool TerrainGpuMesh::shutdown()
	{
		m_available.store(false, std::memory_order_release);
		m_vegetationAvailable.store(false, std::memory_order_release);
		const std::scoped_lock lock(m_mutex);
		if (!drain() || !m_noiseProfiler.finalize() || !m_meshProfiler.finalize()
			|| !m_vegetationProfiler.finalize() || !m_erosionProfiler.finalize() || !m_readback.finalize() || !m_samples.finalize()
			|| !m_axes.finalize() || !m_layers.finalize() || !m_topologyStatusUpload.finalize()
			|| !m_noise.coordinates.finalize()
			|| !m_vegetationReadback.finalize())
			return false;
		m_noiseProfilingAvailable = false;
		m_meshProfilingAvailable = false;
		m_vegetationProfilingAvailable = false;
		m_erosionProfilingAvailable = false;
		m_erosionScratch = {};
		m_erosionOutput.reset();
		m_erosionBudget.reset();
		m_erosionStatus.reset();
		m_noise.samples.reset();
		m_snapshot.finalize();
		m_chunkMetadata.reset();
		m_chunkOutput.reset();
		m_topologyStatus.finalize();
		m_sculptOutput.reset();
		m_sculptSnapshot.finalize();
		m_sculptInfluence.finalize();
		m_initialized.store(false, std::memory_order_release);
		m_output.reset();
		m_commands.finalize();
		m_vegetationPipeline.finalize();
		for (auto& pipeline : m_vegetationPlacementPipelines)
			pipeline.finalize();
		m_sculptPipeline.finalize();
		m_sculptPreparePipeline.finalize();
		m_sculptComparePipeline.finalize();
		m_sculptInfluencePipeline.finalize();
		for (auto& pipeline : m_erosionPipelines)
			pipeline.finalize();
		m_pipeline.finalize();
		m_chunkPipeline.finalize();
		m_indexPipeline.finalize();
		m_fence.finalize();
		m_queue.finalize();
		m_device.Reset();
		return true;
	}

	bool TerrainGpuMesh::generate(const Heightmap& heights, const TerrainMeshSettings& settings,
		const TerrainMaterialSettings& material, ModelResource& destination,
		std::shared_ptr<TerrainGpuMeshData>& gpuDestination,
		const std::atomic<bool>* cancelled, std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics,
		const TerrainGpuHeightData* gpuSamples, const bool cpuSnapshot, const TerrainGpuMeshUpdate* update,
		const bool cpuHeightSnapshot, const TerrainGpuTopologySettings* topology, const TerrainErosionSettings* erosion)
	{
		return generateInternal(&heights, nullptr, false, settings, material, &destination, gpuDestination,
			cancelled, stage, metrics, gpuSamples, cpuSnapshot, update, cpuHeightSnapshot, topology, nullptr, nullptr, erosion).finishSynchronously();
	}

	TerrainBuildOperation TerrainGpuMesh::generateSculptOperation(const TerrainGpuHeightData& source, const TerrainSculptStroke& stroke,
		const TerrainMeshSettings& mesh, const TerrainMaterialSettings& material, const TerrainGpuTopologySettings& topology,
		std::shared_ptr<TerrainGpuMeshData>& gpuDestination, bool& modified,
		const std::atomic<bool>* cancelled, std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics,
		const std::shared_ptr<const TerrainGpuMeshData>& previous, TerrainBuildExecution* execution)
	{
		if (!validateTerrainSculptBrush(stroke.brush) || !validateTerrainMeshSettings(mesh)
			|| stroke.points.empty() || !std::isfinite(stroke.flattenTarget)
			|| stroke.flattenTarget < 0 || stroke.flattenTarget > 1
			|| ((stroke.brush.mode == TerrainSculptMode::Raise || stroke.brush.mode == TerrainSculptMode::Lower)
				&& mesh.heightScale <= 0))
		{
			LOG_ERROR("[TerrainSculpt] Invalid canonical GPU stroke.");
			co_return false;
		}
		if (previous && (!previous->heights || previous->heights->resource != source.resource))
		{
			LOG_ERROR("[TerrainSculpt] Partial mesh must belong to the captured GPU height generation.");
			co_return false;
		}
		TerrainSculptBounds dirty{ source.width, source.height, 0, 0 };
		for (const auto& point : stroke.points)
		{
			if (cancelled && cancelled->load(std::memory_order_acquire))
				co_return false;
			TerrainSculptBounds stamp;
			if (!terrainSculptBounds(source.width, source.height, mesh, stroke.brush, point.x, point.z, stamp))
				co_return false;
			dirty.minX = std::min(dirty.minX, stamp.minX);
			dirty.minZ = std::min(dirty.minZ, stamp.minZ);
			dirty.maxX = std::max(dirty.maxX, stamp.maxX);
			dirty.maxZ = std::max(dirty.maxZ, stamp.maxZ);
		}
		const TerrainGpuMeshUpdate update{ previous, dirty };
		co_return co_await generateInternal(nullptr, nullptr, false, mesh, material, nullptr, gpuDestination,
			cancelled, stage, metrics, &source, false, &update, false, &topology, &stroke, &modified, nullptr, execution);
	}

	TerrainBuildOperation TerrainGpuMesh::generateOperation(TerrainBuildRequest& request,
		std::shared_ptr<TerrainGpuMeshData>& gpuDestination, bool& modified, TerrainBuildExecution* execution,
		const std::atomic<bool>* cancelled, std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics)
	{
		const TerrainGpuTopologySettings topology{ request.chunks, request.lod };
		if (request.sculptStroke)
			co_return co_await generateSculptOperation(*request.gpuHeights, *request.sculptStroke, request.mesh,
				request.material, topology, gpuDestination, modified, cancelled, stage, metrics,
				request.sculptPreviousMesh, execution);
		const auto* noise = request.source == TerrainBuildSource::Noise ? &request.noise : nullptr;
		const bool flat = request.source == TerrainBuildSource::Flat;
		co_return co_await generateInternal(&request.heightmap, noise, flat,
			request.mesh, request.material, nullptr, gpuDestination, cancelled, stage, metrics,
			request.gpuHeights.get(), false, nullptr, false, &topology, nullptr, nullptr,
			request.applyErosion ? &request.erosion : nullptr, execution);
	}

	bool TerrainGpuMesh::readHeightSnapshot(const TerrainGpuHeightData& gpu, Heightmap& destination,
		TerrainGpuMetrics* metrics)
	{
		const std::scoped_lock lock(m_mutex);
		if (!m_available.load(std::memory_order_acquire) || !drain())
		{
			LOG_ERROR("[TerrainGpuMesh] Cannot read heights without an available GPU backend.");
			return false;
		}
		const auto count = static_cast<std::uint64_t>(gpu.width) * gpu.height;
		const auto bytes = count * sizeof(Sample);
		Microsoft::WRL::ComPtr<ID3D12Device> resourceDevice;
		if (gpu.width < 2 || gpu.height < 2 || gpu.width > Heightmap::MAX_DIMENSION
			|| gpu.height > Heightmap::MAX_DIMENSION || !std::isfinite(gpu.heightScale)
			|| !std::isfinite(gpu.heightOffset) || !gpu.resource || !gpu.resource->get()
			|| gpu.resource->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
			|| gpu.resource->getDescription().Width != bytes
			|| FAILED(gpu.resource->get()->GetDevice(IID_PPV_ARGS(&resourceDevice)))
			|| resourceDevice.Get() != m_device.Get())
		{
			LOG_ERROR("[TerrainGpuMesh] Invalid GPU height generation for snapshot.");
			return false;
		}
		if (!m_readback.initialize(*m_device.Get(), m_fence, bytes) || !m_commands.begin(m_fence))
			return false;
		m_commands.getForRecording()->CopyBufferRegion(m_readback.get(), 0, gpu.resource->get(), 0, bytes);
		if (!m_commands.close())
		{
			m_available.store(false, std::memory_order_release);
			return false;
		}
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
			LOG_ERROR("[TerrainGpuMesh] Cannot retire height snapshot readback.");
			return false;
		}
		const auto wait = std::chrono::steady_clock::now() - waitStart;
		std::vector<Sample> samples(static_cast<std::size_t>(count));
		const auto copyStart = std::chrono::steady_clock::now();
		if (!m_readback.read(std::as_writable_bytes(std::span(samples))) || !m_readback.finalize())
			return false;
		recordTerrainReadback(TerrainReadbackKind::Heights, bytes, metrics);
		if (metrics)
		{
			++metrics->submissionCount;
			metrics->submissionWaitMilliseconds += std::chrono::duration<double, std::milli>(wait).count();
			metrics->milliseconds += std::chrono::duration<double, std::milli>(
				wait + std::chrono::steady_clock::now() - copyStart).count();
		}
		std::vector<float> values;
		values.reserve(samples.size());
		for (const auto& sample : samples)
		{
			if (!std::isfinite(sample.height) || sample.height < 0 || sample.height > 1
				|| sample.y != gpu.heightOffset + sample.height * gpu.heightScale)
			{
				LOG_ERROR("[TerrainGpuMesh] GPU height snapshot contains invalid or inconsistent samples.");
				return false;
			}
			values.push_back(sample.height);
		}
		return destination.assign(gpu.width, gpu.height, values);
	}

	TerrainBuildOperation TerrainGpuMesh::generateInternal(const Heightmap* heights,
		const TerrainNoiseSettings* noise, const bool flat, const TerrainMeshSettings& settings, const TerrainMaterialSettings& material,
		ModelResource* destination, std::shared_ptr<TerrainGpuMeshData>& gpuDestination,
		const std::atomic<bool>* cancelled, std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics,
		const TerrainGpuHeightData* gpuSamples, const bool cpuSnapshot, const TerrainGpuMeshUpdate* update,
		const bool cpuHeightSnapshot, const TerrainGpuTopologySettings* topology,
		const TerrainSculptStroke* sculpt, bool* modified, const TerrainErosionSettings* erosion, TerrainBuildExecution* execution)
	{
		if (!validateTerrainMeshSettings(settings) || !validateTerrainMaterial(material))
			co_return false;
		if (cpuSnapshot && !destination)
		{
			LOG_ERROR("[TerrainGpuMesh] A CPU model snapshot requires a destination.");
			co_return false;
		}
		if ((noise || flat) && (cpuSnapshot || cpuHeightSnapshot))
		{
			LOG_ERROR("[TerrainGpuMesh] Noise and flat generation require GPU-only heights and geometry.");
			co_return false;
		}
		if (noise && !validateTerrainNoiseSettings(*noise))
			co_return false;
		if (erosion && (cpuSnapshot || cpuHeightSnapshot || !topology || sculpt || update || !validateTerrainErosionSettings(*erosion)))
		{
			LOG_ERROR("[TerrainErosion] GPU grid erosion requires valid settings, GPU-only snapshots and combined topology.");
			co_return false;
		}
		if (topology && (cpuSnapshot || !validateTerrainChunkSettings(topology->chunks)
			|| !validateTerrainLodSettings(topology->lod)))
		{
			LOG_ERROR("[TerrainGpuMesh] Combined topology requires a GPU-only model and valid topology settings.");
			co_return false;
		}
		const bool canonical = !cpuHeightSnapshot && !cpuSnapshot;
		const auto width = noise ? noise->width : (canonical && gpuSamples ? gpuSamples->width : heights->width());
		const auto height = noise ? noise->height : (canonical && gpuSamples ? gpuSamples->height : heights->height());
		if (width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| (!noise && !(canonical && gpuSamples) && heights->samples().size() != static_cast<std::size_t>(width) * height))
		{
			LOG_ERROR("[TerrainGpuMesh] Invalid heightmap dimensions or sample count.");
			co_return false;
		}
		const auto stopped = [&] { return cancelled && cancelled->load(std::memory_order_acquire); };
		if (stopped())
			co_return false;
		const bool generatedHeights = noise || flat;
		std::unique_lock lock(m_mutex);
		if (!m_available.load(std::memory_order_acquire))
		{
			LOG_ERROR("[TerrainGpuMesh] Compute backend is unavailable.");
			co_return false;
		}
		if (!drain())
			co_return false;
		m_erosionScratch = {};
		m_erosionOutput.reset();
		m_erosionBudget.reset();
		m_erosionStatus.reset();
		if (gpuSamples && noise)
		{
			LOG_ERROR("[TerrainGpuMesh] Noise generation cannot reuse existing GPU heights.");
			co_return false;
		}
		if (gpuSamples && !(canonical ? validateGpuHeightResource(*gpuSamples, *m_device.Get())
			: validateGpuHeightInput(*gpuSamples, *heights, *m_device.Get(), cancelled)))
			co_return false;

		std::vector<Sample> samples;
		if (!generatedHeights && !gpuSamples)
			samples.reserve(heights->samples().size());
		if (!noise && !(canonical && gpuSamples))
		{
			for (std::uint32_t z = 0; z < height; ++z)
			{
				if (stopped())
					co_return false;
				for (std::uint32_t x = 0; x < width; ++x)
				{
					const float sample = heights->samples()[static_cast<std::size_t>(z) * width + x];
					if (flat && sample != heights->samples().front())
					{
						LOG_ERROR("[TerrainGpuMesh] Flat GPU generation requires uniform height samples.");
						co_return false;
					}
					if (!generatedHeights && !gpuSamples)
						samples.push_back({ sample, settings.heightOffset + sample * settings.heightScale });
				}
			}
		}
		std::vector<Axis> axes;
		axes.reserve(static_cast<std::size_t>(width) + height);
		const auto appendAxis = [&](const std::uint32_t count, const float size, const float repeat)
			{
				for (std::uint32_t index = 0; index < count; ++index)
				{
					const float u = static_cast<float>(index) / static_cast<float>(count - 1);
					axes.push_back({ (u - 0.5f) * size, u * repeat });
				}
			};
		appendAxis(width, settings.sizeX, settings.uvRepeatX);
		appendAxis(height, settings.sizeZ, settings.uvRepeatZ);
		std::array<Layer, TERRAIN_LAYER_COUNT> layers{};
		for (std::size_t index = 0; index < layers.size(); ++index)
		{
			const auto& layer = material.layers[index];
			layers[index] = { layer.minimumHeight, layer.maximumHeight, layer.heightBlend,
				layer.minimumSlope, layer.maximumSlope, layer.slopeBlend, layer.strength };
		}
		const auto vertexBytes = static_cast<std::uint64_t>(width) * height * sizeof(ModelVertex);
		const auto snapshotBytes = static_cast<std::uint64_t>(width) * height * sizeof(VertexSnapshot);
		const auto indexCount = static_cast<std::uint64_t>(width - 1) * (height - 1) * 6;
		const auto outputBytes = vertexBytes + indexCount * sizeof(std::uint32_t);
		TerrainSculptBounds region{ 0, 0, width - 1, height - 1 };
		if (update && (update->previous || !sculpt))
		{
			const auto& previous = update->previous;
			const auto& changed = update->changed;
			if (noise || flat || cpuSnapshot || !previous || !previous->resource || !previous->resource->get()
				|| !previous->heights || previous->gridWidth != width || previous->vertexCount != width * height
				|| previous->meshSettings != settings || previous->materialSettings != material
				|| previous->resource->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
				|| previous->resource->getDescription().Width != outputBytes
				|| (!canonical && !previous->heights->samples.empty()
					&& previous->heights->samples.size() != heights->samples().size())
				|| changed.minX > changed.maxX || changed.minZ > changed.maxZ
				|| changed.maxX >= width || changed.maxZ >= height)
			{
				LOG_ERROR("[TerrainGpuMesh] Invalid or incompatible partial mesh update.");
				co_return false;
			}
			Microsoft::WRL::ComPtr<ID3D12Device> previousDevice;
			if (FAILED(previous->resource->get()->GetDevice(IID_PPV_ARGS(&previousDevice)))
				|| previousDevice.Get() != m_device.Get())
			{
				LOG_ERROR("[TerrainGpuMesh] Partial mesh source belongs to a different or unavailable device.");
				co_return false;
			}
			for (std::uint32_t z = 0; !canonical && !previous->heights->samples.empty() && z < height; ++z)
			{
				if (stopped())
					co_return false;
				for (std::uint32_t x = 0; x < width; ++x)
					if ((x < changed.minX || x > changed.maxX || z < changed.minZ || z > changed.maxZ)
						&& heights->samples()[static_cast<std::size_t>(z) * width + x]
							!= previous->heights->samples[static_cast<std::size_t>(z) * width + x])
					{
						LOG_ERROR("[TerrainGpuMesh] Height changes extend outside the partial update rectangle.");
						co_return false;
					}
			}
			region = { changed.minX > 0 ? changed.minX - 1 : 0,
				changed.minZ > 0 ? changed.minZ - 1 : 0,
				std::min(width - 1, changed.maxX + 1), std::min(height - 1, changed.maxZ + 1) };
		}
		D3D12_RESOURCE_DESC description{};
		description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		description.Width = outputBytes;
		description.Height = 1;
		description.DepthOrArraySize = description.MipLevels = 1;
		description.SampleDesc = { 1, 0 };
		description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		D3D12_RESOURCE_DESC snapshotDescription = description;
		snapshotDescription.Width = snapshotBytes;
		try
		{
			m_output = std::make_shared<DX12Resource>();
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TerrainGpuMesh] Cannot allocate the GPU-resident terrain resource.");
			co_return false;
		}
		std::shared_ptr<DX12Resource> uploadedSamples;
		if (!generatedHeights && !gpuSamples)
		{
			uploadedSamples = std::make_shared<DX12Resource>();
			D3D12_RESOURCE_DESC sampleDescription = description;
			sampleDescription.Width = samples.size() * sizeof(Sample);
			sampleDescription.Flags = D3D12_RESOURCE_FLAG_NONE;
			if (!uploadedSamples->initialize(*m_device.Get(), { .description = sampleDescription }))
				co_return false;
		}
		if (!cpuSnapshot)
			m_snapshot.finalize();
		if ((gpuSamples || generatedHeights ? !m_samples.finalize()
			: (!m_samples.initialize(*m_device.Get(), m_fence, samples.size() * sizeof(Sample))
				|| !m_samples.write(std::as_bytes(std::span(samples)))))
			|| !m_axes.initialize(*m_device.Get(), m_fence, axes.size() * sizeof(Axis))
			|| !m_axes.write(std::as_bytes(std::span(axes)))
			|| !m_layers.initialize(*m_device.Get(), m_fence, sizeof(layers))
			|| !m_layers.write(std::as_bytes(std::span(layers)))
			|| (cpuSnapshot
				? (!m_readback.initialize(*m_device.Get(), m_fence, snapshotBytes)
					|| !m_snapshot.initialize(*m_device.Get(), { .description = snapshotDescription }))
				: !m_readback.finalize())
			|| !m_output->initialize(*m_device.Get(), { .description = description })
			|| !m_commands.begin(m_fence))
			co_return false;
		if (sculpt)
		{
			if (stage)
				stage->store(TerrainGenerationStage::Sculpt, std::memory_order_relaxed);
			if (!recordSculpt(*gpuSamples, settings, *sculpt, cancelled))
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				co_return false;
			}
			if (stage)
				stage->store(TerrainGenerationStage::Mesh, std::memory_order_relaxed);
		}
		if (uploadedSamples)
		{
			if (!uploadedSamples->transition(m_commands, D3D12_RESOURCE_STATE_COPY_DEST))
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				co_return false;
			}
			m_commands.getForRecording()->CopyBufferRegion(uploadedSamples->get(), 0, m_samples.get(), 0,
				samples.size() * sizeof(Sample));
			if (!uploadedSamples->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				co_return false;
			}
		}
		if (update && update->previous)
		{
			if (!m_output->transition(m_commands, D3D12_RESOURCE_STATE_COPY_DEST))
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				co_return false;
			}
			// Buffers in COMMON implicitly promote to a read state; the old grid remains read-only on both queues.
			m_commands.getForRecording()->CopyBufferRegion(m_output->get(), 0, update->previous->resource->get(), 0, outputBytes);
		}
		TerrainGpuTimestamp noiseTimestamp;
		TerrainGpuTimestamp meshTimestamp;
		TerrainGpuTimestamp erosionTimestamp;
		if ((noise && (!noiseTimestamp.begin(metrics && m_noiseProfilingAvailable ? &m_noiseProfiler : nullptr, m_commands)
			|| !TerrainGpuNoise::instance().record(*noise, settings, *m_device.Get(), m_fence, m_commands, m_noise)
			|| !noiseTimestamp.end(m_commands)))
			|| (flat && !TerrainGpuNoise::instance().recordFlat(width, height, heights->samples().front(),
				settings, *m_device.Get(), m_commands, m_noise)))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			co_return false;
		}
		if (erosion)
		{
			if (stage)
				stage->store(TerrainGenerationStage::Erosion, std::memory_order_relaxed);
			auto* const input = generatedHeights ? m_noise.samples->get()
				: gpuSamples ? gpuSamples->resource->get() : uploadedSamples->get();
			if (!erosionTimestamp.begin(metrics && m_erosionProfilingAvailable ? &m_erosionProfiler : nullptr, m_commands)
				|| !recordErosion(*input, width, height, settings, *erosion, cancelled) || !erosionTimestamp.end(m_commands))
			{
				if (!stopped())
					LOG_ERROR("[TerrainErosion] Cannot record GPU grid erosion.");
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				co_return false;
			}
			if (stage)
				stage->store(TerrainGenerationStage::Mesh, std::memory_order_relaxed);
		}
		if (!m_pipeline.bind(m_commands) || !m_output->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| (cpuSnapshot && !m_snapshot.transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			co_return false;
		}
		const Recipe recipe{ width, height, material.enabled ? 1u : 0u, material.layerCount, cpuSnapshot ? 1u : 0u,
			region.minX, region.minZ, region.maxX, region.maxZ, settings.heightScale, settings.heightOffset };
		auto* list = m_commands.getForRecording();
		list->SetComputeRoot32BitConstants(0, sizeof(Recipe) / sizeof(std::uint32_t), &recipe, 0);
		list->SetComputeRootShaderResourceView(1, erosion ? m_erosionOutput->get()->GetGPUVirtualAddress()
			: sculpt ? m_sculptOutput->get()->GetGPUVirtualAddress()
			: generatedHeights ? m_noise.samples->get()->GetGPUVirtualAddress()
			: (gpuSamples ? gpuSamples->resource->get()->GetGPUVirtualAddress()
				: uploadedSamples->get()->GetGPUVirtualAddress()));
		list->SetComputeRootShaderResourceView(2, m_axes.getGpuVirtualAddress());
		list->SetComputeRootShaderResourceView(3, m_layers.getGpuVirtualAddress());
		list->SetComputeRootUnorderedAccessView(4, m_output->get()->GetGPUVirtualAddress());
		list->SetComputeRootUnorderedAccessView(5, cpuSnapshot
			? m_snapshot.get()->GetGPUVirtualAddress() : m_output->get()->GetGPUVirtualAddress());
		if (!meshTimestamp.begin(metrics && m_meshProfilingAvailable ? &m_meshProfiler : nullptr, m_commands))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			co_return false;
		}
		list->Dispatch((region.maxX - region.minX + 8) / 8, (region.maxZ - region.minZ + 8) / 8, 1);
		if (!meshTimestamp.end(m_commands))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			co_return false;
		}
		if (uploadedSamples && !uploadedSamples->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			co_return false;
		}
		if (generatedHeights && !m_noise.samples->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			co_return false;
		}
		if (cpuSnapshot && !m_snapshot.transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			co_return false;
		}
		if (cpuSnapshot)
			list->CopyBufferRegion(m_readback.get(), 0, m_snapshot.get(), 0, snapshotBytes);
		// Topology consumes mesh writes on the same list; the final output is handed off through COMMON.
		if (!m_output->transition(m_commands, topology ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
			: D3D12_RESOURCE_STATE_COMMON))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			co_return false;
		}
		if (topology)
		{
			TerrainGpuMeshData grid;
			grid.resource = m_output;
			grid.gridWidth = width;
			grid.vertexCount = width * height;
			grid.meshSettings = settings;
			if (!recordChunks(grid, topology->chunks, topology->lod, false, sculpt ? gpuSamples : nullptr,
				sculpt ? &update->changed : nullptr, erosion != nullptr))
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				co_return false;
			}
		}
		if (sculpt && !m_sculptOutput->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			co_return false;
		}
		if (erosion && !m_erosionOutput->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			co_return false;
		}
		if (!m_commands.close())
		{
			m_available.store(false, std::memory_order_release);
			co_return false;
		}
		if (stopped())
			co_return false;
		ID3D12CommandList* lists[]{ m_commands.getForExecution() };
		const auto submissionStart = std::chrono::steady_clock::now();
		if (!m_queue.execute(lists))
			co_return false;
		m_submitted = true;
		m_input = gpuSamples ? gpuSamples->resource : uploadedSamples;
		m_previousInput = update && update->previous ? update->previous->resource : nullptr;
		const auto readbackStart = std::chrono::steady_clock::now();
		if (stage && (topology || cpuSnapshot))
			stage->store(TerrainGenerationStage::GpuReadback, std::memory_order_relaxed);
		m_pendingFence = m_fence.signal(*m_queue.get());
		if (m_pendingFence == 0 || !m_commands.markSubmitted(m_pendingFence)
			|| (!gpuSamples && !generatedHeights && !m_samples.markUsed(m_pendingFence))
			|| (noise && !m_noise.coordinates.markUsed(m_pendingFence))
			|| !m_axes.markUsed(m_pendingFence)
			|| !m_layers.markUsed(m_pendingFence) || (cpuSnapshot && !m_readback.markPending(m_pendingFence))
			|| (topology && (!m_topologyStatusUpload.markUsed(m_pendingFence)
				|| !m_readback.markPending(m_pendingFence)))
			|| !noiseTimestamp.submit(m_pendingFence) || !meshTimestamp.submit(m_pendingFence)
			|| !erosionTimestamp.submit(m_pendingFence))
		{
			m_available.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainGpuMesh] Compute submission/readback synchronization failed.");
			co_return false;
		}
		if (metrics)
			metrics->submissionMilliseconds += std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - submissionStart).count();
		if (execution && !(co_await execution->completion(m_fence, m_pendingFence)))
		{
			m_available.store(false, std::memory_order_release);
			co_return false;
		}
		if (!drain(metrics))
		{
			m_available.store(false, std::memory_order_release);
			co_return false;
		}
		const auto readbackWait = std::chrono::steady_clock::now() - readbackStart;
		if (metrics)
		{
			if (execution)
				metrics->completionMilliseconds += std::chrono::duration<double, std::milli>(readbackWait).count();
			else
				metrics->submissionWaitMilliseconds += std::chrono::duration<double, std::milli>(readbackWait).count();
			++metrics->submissionCount;
			if (topology && !execution)
				metrics->milliseconds += std::chrono::duration<double, std::milli>(readbackWait).count();
		}
		if (metrics && (!noiseTimestamp.collect(metrics->noiseMilliseconds)
			|| !meshTimestamp.collect(metrics->meshMilliseconds) || !erosionTimestamp.collect(metrics->erosionMilliseconds)))
		{
			m_available.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainGpuMesh] Cannot collect compute timestamps.");
			co_return false;
		}
		if (erosion)
		{
			m_erosionScratch = {};
			m_erosionStatus.reset();
		}
		if (stopped())
			co_return false;
		bool sculptModified = false;
		if (topology && !validateTopology(metrics, sculpt ? &sculptModified : nullptr))
			co_return false;
		std::chrono::steady_clock::duration readbackCopy{};
		MeshResource mesh;
		if (cpuSnapshot)
		{
			mesh.name = "Terrain";
			mesh.vertices.resize(static_cast<std::size_t>(width) * height);
			if (!buildTerrainGridIndices(width, height, mesh.indices))
				co_return false;
			std::vector<VertexSnapshot> snapshots(mesh.vertices.size());
			const auto copyStart = std::chrono::steady_clock::now();
			const bool read = m_readback.read(std::as_writable_bytes(std::span(snapshots)));
			readbackCopy += std::chrono::steady_clock::now() - copyStart;
			if (!read || stopped())
				co_return false;
			for (std::size_t index = 0; index < snapshots.size(); ++index)
			{
				if (index % 4096 == 0 && stopped())
					co_return false;
				const auto& source = snapshots[index];
				auto& vertex = mesh.vertices[index];
				vertex.position = source.position;
				vertex.normal = source.normal;
				vertex.tangent = source.tangent;
				vertex.bitangent = source.bitangent;
				vertex.color = source.color;
				vertex.texCoord = Vector2(axes[index % width].uv, axes[width + index / width].uv);
			}
			if (!m_readback.finalize())
				co_return false;
			m_snapshot.finalize();
		}
		if (metrics && cpuSnapshot)
			metrics->milliseconds += std::chrono::duration<double, std::milli>((topology
				? std::chrono::steady_clock::duration{} : readbackWait)
				+ readbackCopy).count();
		if (cpuSnapshot)
			recordTerrainReadback(TerrainReadbackKind::Vertices, snapshotBytes, metrics);
		float minimumY = std::numeric_limits<float>::max();
		float maximumY = std::numeric_limits<float>::lowest();
		std::size_t sampleIndex = 0;
		if (!cpuSnapshot)
		{
			minimumY = settings.heightOffset;
			maximumY = settings.heightOffset + settings.heightScale;
		}
		for (const float sample : !cpuSnapshot ? std::span<const float>{} : heights->samples())
		{
			if (sampleIndex++ % 4096 == 0 && stopped())
				co_return false;
			const float y = settings.heightOffset + sample * settings.heightScale;
			minimumY = std::min(minimumY, y);
			maximumY = std::max(maximumY, y);
		}
		const Vector3 minimum(-settings.sizeX * 0.5f, minimumY, -settings.sizeZ * 0.5f);
		const Vector3 maximum(settings.sizeX * 0.5f, maximumY, settings.sizeZ * 0.5f);
		mesh.boundingBox = makeAABB(minimum, maximum);
		mesh.boundingBox.Extents = Vector3::Max(maximum - Vector3(mesh.boundingBox.Center),
			Vector3(mesh.boundingBox.Center) - minimum);
		auto gpuData = std::make_shared<TerrainGpuMeshData>();
		gpuData->resource = m_output;
		gpuData->vertexCount = static_cast<std::uint32_t>(width * height);
		gpuData->indexCount = static_cast<std::uint32_t>(indexCount);
		gpuData->gridWidth = width;
		gpuData->meshSettings = settings;
		gpuData->materialSettings = material;
		gpuData->localBounds = mesh.boundingBox;
		gpuData->heights = std::make_shared<TerrainGpuHeightData>(
			erosion ? m_erosionOutput : sculpt ? m_sculptOutput : generatedHeights ? m_noise.samples : (gpuSamples ? gpuSamples->resource : uploadedSamples),
			width, height,
			gpuSamples && !sculpt && !erosion ? gpuSamples->heightScale : settings.heightScale,
			gpuSamples && !sculpt && !erosion ? gpuSamples->heightOffset : settings.heightOffset,
			canonical ? std::vector<float>{} : std::vector<float>(heights->samples().begin(), heights->samples().end()));
		if (erosion)
		{
			gpuData->erosionBudget = m_erosionBudget;
			m_erosionOutput.reset();
			m_erosionBudget.reset();
		}
		const D3D12_GPU_VIRTUAL_ADDRESS address = m_output->get()->GetGPUVirtualAddress();
		gpuData->vertexBufferView = {
			.BufferLocation = address,
			.SizeInBytes = static_cast<UINT>(vertexBytes),
			.StrideInBytes = sizeof(ModelVertex),
		};
		gpuData->indexBufferView = {
			.BufferLocation = address + vertexBytes,
			.SizeInBytes = static_cast<UINT>(indexCount * sizeof(std::uint32_t)),
			.Format = DXGI_FORMAT_R32_UINT,
		};
		if (topology && !publishTopology(*gpuData, topology->lod))
			co_return false;
		if (sculpt)
		{
			m_sculptOutput.reset();
			m_sculptSnapshot.finalize();
			m_sculptInfluence.finalize();
			*modified = sculptModified;
		}
		if (destination)
		{
			ModelResource model;
			mesh.boundingSphere = BoundingSphere(mesh.boundingBox.Center, Vector3(mesh.boundingBox.Extents).Length());
			model.boundingBox = mesh.boundingBox;
			model.boundingSphere = mesh.boundingSphere;
			if (cpuSnapshot)
			{
				mesh.subMeshes.push_back({ .indexCount = static_cast<std::uint32_t>(indexCount) });
				model.meshes.push_back(std::move(mesh));
				ModelNode node;
				node.name = "Terrain";
				node.meshIndices.push_back(0);
				model.nodes.push_back(std::move(node));
			}
			*destination = std::move(model);
		}
		gpuDestination = std::move(gpuData);
		m_output.reset();
		co_return true;
	}

	bool TerrainGpuMesh::recordSculptStamp(const std::uint32_t width, const std::uint32_t height,
		const TerrainMeshSettings& mesh, const TerrainSculptStroke& stroke, const std::size_t index,
		const TerrainSculptBounds& stamp, const D3D12_GPU_VIRTUAL_ADDRESS originalSamples)
	{
		if (stroke.brush.mode == TerrainSculptMode::Smooth)
		{
			if (!m_sculptOutput->transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE)
				|| !m_sculptSnapshot.transition(m_commands, D3D12_RESOURCE_STATE_COPY_DEST))
				return false;
			const auto firstX = stamp.minX > 0 ? stamp.minX - 1 : 0;
			const auto lastX = std::min(width - 1, stamp.maxX + 1);
			const auto firstZ = stamp.minZ > 0 ? stamp.minZ - 1 : 0;
			const auto lastZ = std::min(height - 1, stamp.maxZ + 1);
			for (auto z = firstZ; z <= lastZ; ++z)
			{
				const auto offset = (static_cast<std::uint64_t>(z) * width + firstX) * sizeof(Sample);
				m_commands.getForRecording()->CopyBufferRegion(m_sculptSnapshot.get(), offset,
					m_sculptOutput->get(), offset, static_cast<std::uint64_t>(lastX - firstX + 1) * sizeof(Sample));
			}
			if (!m_sculptOutput->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				|| !m_sculptSnapshot.transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
				return false;
		}
		const auto& point = stroke.points[index];
		const double strength = stroke.brush.mode == TerrainSculptMode::Raise
			|| stroke.brush.mode == TerrainSculptMode::Lower
			? static_cast<double>(stroke.brush.strength) / mesh.heightScale : stroke.brush.strength;
		const float logStrength = strength > 0 ? static_cast<float>(std::log2(strength))
			: -(std::numeric_limits<float>::max)();
		const SculptRecipe recipe{ width, height, stamp.minX, stamp.minZ, stamp.maxX, stamp.maxZ,
			static_cast<std::uint32_t>(stroke.brush.mode), mesh.sizeX, mesh.sizeZ, mesh.heightScale,
			mesh.heightOffset, point.x, point.z, stroke.brush.radius, logStrength,
			stroke.brush.falloff, stroke.flattenTarget, stroke.points.front().x, stroke.points.front().z,
			stroke.captureFlattenTarget ? 1u : 0u };
		if (!m_sculptInfluence.transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !m_sculptInfluencePipeline.bind(m_commands))
			return false;
		auto* list = m_commands.getForRecording();
		list->SetComputeRoot32BitConstants(0, sizeof(recipe) / sizeof(std::uint32_t), &recipe, 0);
		list->SetComputeRootUnorderedAccessView(1, m_sculptInfluence.get()->GetGPUVirtualAddress());
		list->Dispatch((stamp.maxX - stamp.minX + 8) / 8, (stamp.maxZ - stamp.minZ + 8) / 8, 1);
		if (!m_sculptInfluence.transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !m_sculptPipeline.bind(m_commands))
			return false;
		list->SetComputeRoot32BitConstants(0, sizeof(recipe) / sizeof(std::uint32_t), &recipe, 0);
		list->SetComputeRootShaderResourceView(1, m_sculptSnapshot.get()->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(2, m_sculptInfluence.get()->GetGPUVirtualAddress());
		list->SetComputeRootUnorderedAccessView(3, m_sculptOutput->get()->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(4, originalSamples);
		list->Dispatch((stamp.maxX - stamp.minX + 8) / 8, (stamp.maxZ - stamp.minZ + 8) / 8, 1);
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		barrier.UAV.pResource = m_sculptOutput->get();
		list->ResourceBarrier(1, &barrier);
		return true;
	}

	bool TerrainGpuMesh::recordSculpt(const TerrainGpuHeightData& source, const TerrainMeshSettings& mesh,
		const TerrainSculptStroke& stroke, const std::atomic<bool>* cancelled)
	{
		const auto width = source.width, height = source.height;
		D3D12_RESOURCE_DESC description = source.resource->getDescription();
		description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		auto influenceDescription = description;
		influenceDescription.Width = static_cast<std::uint64_t>(width) * height * sizeof(std::uint32_t);
		try
		{
			m_sculptOutput = std::make_shared<DX12Resource>();
			if (!m_sculptOutput->initialize(*m_device.Get(), { .description = description })
				|| !m_sculptSnapshot.initialize(*m_device.Get(), { .description = description })
				|| !m_sculptInfluence.initialize(*m_device.Get(), { .description = influenceDescription }))
				return false;
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TerrainSculpt] Cannot allocate canonical GPU stroke resources.");
			return false;
		}
		if (!m_sculptOutput->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !m_sculptPreparePipeline.bind(m_commands))
			return false;
		SculptRecipe recipe{};
		recipe.width = width;
		recipe.height = height;
		recipe.heightScale = mesh.heightScale;
		recipe.heightOffset = mesh.heightOffset;
		auto* list = m_commands.getForRecording();
		list->SetComputeRoot32BitConstants(0, sizeof(recipe) / sizeof(std::uint32_t), &recipe, 0);
		list->SetComputeRootUnorderedAccessView(3, m_sculptOutput->get()->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(4, source.resource->get()->GetGPUVirtualAddress());
		list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		barrier.UAV.pResource = m_sculptOutput->get();
		list->ResourceBarrier(1, &barrier);
		if (!m_sculptSnapshot.transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
			return false;
		for (std::size_t index = 0; index < stroke.points.size(); ++index)
		{
			if (cancelled && cancelled->load(std::memory_order_acquire))
				return false;
			TerrainSculptBounds stamp;
			if (!terrainSculptBounds(width, height, mesh, stroke.brush,
				stroke.points[index].x, stroke.points[index].z, stamp)
				|| !recordSculptStamp(width, height, mesh, stroke, index, stamp,
					source.resource->get()->GetGPUVirtualAddress()))
				return false;
		}
		return m_sculptOutput->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}

	bool TerrainGpuMesh::recordSculptComparison(const TerrainGpuMeshData& gpu, const TerrainGpuHeightData& source,
		const TerrainSculptBounds& bounds)
	{
		if (!m_sculptComparePipeline.bind(m_commands))
			return false;
		SculptRecipe recipe{};
		recipe.width = source.width;
		recipe.height = source.height;
		recipe.minX = bounds.minX;
		recipe.minZ = bounds.minZ;
		recipe.maxX = bounds.maxX;
		recipe.maxZ = bounds.maxZ;
		recipe.heightScale = gpu.meshSettings.heightScale;
		recipe.heightOffset = gpu.meshSettings.heightOffset;
		auto* list = m_commands.getForRecording();
		list->SetComputeRoot32BitConstants(0, sizeof(recipe) / sizeof(std::uint32_t), &recipe, 0);
		list->SetComputeRootShaderResourceView(1, m_sculptOutput->get()->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(4, source.resource->get()->GetGPUVirtualAddress());
		list->SetComputeRootUnorderedAccessView(5, m_topologyStatus.get()->GetGPUVirtualAddress());
		list->Dispatch((bounds.maxX - bounds.minX + 8) / 8, (bounds.maxZ - bounds.minZ + 8) / 8, 1);
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		barrier.UAV.pResource = m_topologyStatus.get();
		list->ResourceBarrier(1, &barrier);
		return true;
	}

	TerrainBuildOperation TerrainGpuMesh::generateVegetationOperation(const std::shared_ptr<const TerrainGpuHeightData>& heights,
		const TerrainMeshSettings& mesh, const TerrainVegetationSettings& settings,
		TerrainGpuVegetationPlacement& destination, const std::atomic<bool>* cancelled, TerrainGpuMetrics* metrics,
		TerrainBuildExecution* execution)
	{
		if (!heights || !isVegetationAvailable() || !validateTerrainVegetation(settings, mesh))
		{
			LOG_ERROR("[TerrainGpuMesh] GPU vegetation requires valid settings, GPU heights and available pipelines.");
			co_return false;
		}
		const auto stopped = [&] { return cancelled && cancelled->load(std::memory_order_acquire); };
		const std::scoped_lock lock(m_mutex);
		if (stopped() || !drain())
			co_return false;
		if (!m_available.load(std::memory_order_acquire) || !validateGpuHeightResource(*heights, *m_device.Get()))
		{
			LOG_ERROR("[TerrainGpuMesh] GPU vegetation backend or height resource is unavailable.");
			co_return false;
		}
		struct LayerResources
		{
			VegetationRecipe recipe;
			std::array<std::shared_ptr<DX12Resource>, 7> buffers;
		};
		std::array<LayerResources, TERRAIN_VEGETATION_LAYERS> layers{};
		TerrainGpuVegetationPlacement prepared;
		bool anyLayer = false;
		for (std::size_t index = 0; index < layers.size(); ++index)
		{
			const auto& layer = settings.layers[index];
			if (!settings.enabled || !layer.enabled)
				continue;
			anyLayer = true;
			auto& resources = layers[index];
			const auto candidates = static_cast<std::uint32_t>(std::ceil(
				static_cast<double>(mesh.sizeX) * mesh.sizeZ * layer.density));
			const auto capacity = std::min(candidates, layer.maxInstances);
			const auto buckets = std::bit_ceil(std::max(2u, candidates * 2));
			resources.recipe = { heights->width, heights->height, candidates, layer.seed,
				mesh.sizeX, mesh.sizeZ, mesh.heightScale, mesh.heightOffset,
				layer.minimumHeight, layer.maximumHeight, layer.minimumSlope, layer.maximumSlope,
				layer.minimumScale, layer.maximumScale, 0, 0,
				layer.minimumSpacing, layer.heightOffset, layer.maxInstances, layer.alignToNormal ? 1u : 0u, buckets };
			const std::array<std::uint64_t, 7> sizes{
				std::max(1u, candidates) * sizeof(TerrainVegetationCandidate),
				buckets * sizeof(std::uint32_t), std::max(1u, candidates) * sizeof(std::uint32_t),
				std::max(1u, candidates) * sizeof(std::uint32_t),
				std::max(1u, (candidates + 63) / 64) * sizeof(std::uint32_t),
				std::max(1u, capacity) * sizeof(Matrix), sizeof(std::uint32_t)
			};
			for (std::size_t buffer = 0; buffer < sizes.size(); ++buffer)
			{
				D3D12_RESOURCE_DESC description{};
				description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				description.Width = sizes[buffer];
				description.Height = 1;
				description.DepthOrArraySize = description.MipLevels = 1;
				description.SampleDesc = { 1, 0 };
				description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				resources.buffers[buffer] = std::make_shared<DX12Resource>();
				if (!resources.buffers[buffer]->initialize(*m_device.Get(), { .description = description }))
					co_return false;
			}
			auto data = std::make_shared<TerrainGpuVegetationData>();
			data->transforms = resources.buffers[5];
			data->count = resources.buffers[6];
			data->capacity = capacity;
			prepared[index] = std::move(data);
		}
		if (!anyLayer)
		{
			destination = std::move(prepared);
			co_return true;
		}
		if (!m_commands.begin(m_fence))
			co_return false;
		const auto failedRecording = [&]
		{
			LOG_ERROR("[TerrainGpuMesh] Cannot record GPU vegetation placement.");
			if (!m_commands.close())
				m_vegetationAvailable.store(false, std::memory_order_release);
			return false;
		};
		TerrainGpuTimestamp timestamp;
		if (!timestamp.begin(metrics && m_vegetationProfilingAvailable ? &m_vegetationProfiler : nullptr, m_commands))
			co_return failedRecording();
		auto* const native = m_commands.getForRecording();
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		for (std::size_t index = 0; index < layers.size(); ++index)
		{
			if (!prepared[index])
				continue;
			auto& resources = layers[index];
			for (auto& buffer : resources.buffers)
				if (!buffer->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
					co_return failedRecording();
			const auto bind = [&](const DX12ComputePipeline& pipeline)
			{
				if (!pipeline.bind(m_commands))
					return false;
				native->SetComputeRoot32BitConstants(0, sizeof(VegetationRecipe) / sizeof(std::uint32_t), &resources.recipe, 0);
				native->SetComputeRootShaderResourceView(1, heights->resource->get()->GetGPUVirtualAddress());
				for (std::uint32_t buffer = 0; buffer < resources.buffers.size(); ++buffer)
					native->SetComputeRootUnorderedAccessView(buffer + 2, resources.buffers[buffer]->get()->GetGPUVirtualAddress());
				return true;
			};
			const auto groups = (resources.recipe.candidateCount + 63) / 64;
			if (!bind(m_vegetationPlacementPipelines[0]))
				co_return failedRecording();
			native->Dispatch((resources.recipe.bucketCount + 63) / 64, 1, 1);
			native->ResourceBarrier(1, &barrier);
			if (groups > 0)
			{
				if (!bind(m_vegetationPipeline))
					co_return failedRecording();
				native->Dispatch(groups, 1, 1);
				native->ResourceBarrier(1, &barrier);
				for (std::size_t stage = 1; stage <= 3; ++stage)
				{
					if (!bind(m_vegetationPlacementPipelines[stage]))
						co_return failedRecording();
					native->Dispatch(groups, 1, 1);
					native->ResourceBarrier(1, &barrier);
				}
			}
			if (!bind(m_vegetationPlacementPipelines[4]))
				co_return failedRecording();
			native->Dispatch(1, 1, 1);
			native->ResourceBarrier(1, &barrier);
			if (groups > 0)
			{
				if (!bind(m_vegetationPlacementPipelines[5]))
					co_return failedRecording();
				native->Dispatch(groups, 1, 1);
			}
			if (!resources.buffers[5]->transition(m_commands, D3D12_RESOURCE_STATE_COMMON)
				|| !resources.buffers[6]->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
				co_return failedRecording();
		}
		if (!timestamp.end(m_commands))
			co_return failedRecording();
		if (!m_commands.close() || stopped())
			co_return false;
		for (const auto& layer : layers)
			if (layer.buffers[0])
				m_vegetationPendingResources.insert(m_vegetationPendingResources.end(), layer.buffers.begin(), layer.buffers.end());
		ID3D12CommandList* lists[]{ m_commands.getForExecution() };
		const auto submissionStart = std::chrono::steady_clock::now();
		if (!m_queue.execute(lists))
		{
			m_vegetationPendingResources.clear();
			co_return false;
		}
		m_submitted = true;
		m_input = heights->resource;
		const auto start = std::chrono::steady_clock::now();
		m_pendingFence = m_fence.signal(*m_queue.get());
		if (m_pendingFence == 0 || !m_commands.markSubmitted(m_pendingFence) || !timestamp.submit(m_pendingFence))
		{
			m_vegetationAvailable.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainGpuMesh] Cannot retire GPU vegetation generation; resources retained.");
			co_return false;
		}
		if (metrics)
			metrics->submissionMilliseconds += std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - submissionStart).count();
		if (execution && !(co_await execution->completion(m_fence, m_pendingFence)))
		{
			m_vegetationAvailable.store(false, std::memory_order_release);
			co_return false;
		}
		if (!drain(metrics))
		{
			m_vegetationAvailable.store(false, std::memory_order_release);
			co_return false;
		}
		if (metrics)
		{
			++metrics->submissionCount;
			const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			if (execution)
				metrics->completionMilliseconds += elapsed;
			else
				metrics->submissionWaitMilliseconds += elapsed;
			if (!timestamp.collect(metrics->vegetationMilliseconds))
			{
				LOG_ERROR("[TerrainGpuMesh] Cannot collect GPU vegetation timestamps.");
				co_return false;
			}
		}
		if (stopped())
			co_return false;
		destination = std::move(prepared);
		co_return true;
	}

	bool TerrainGpuMesh::readVegetationSnapshot(const TerrainGpuVegetationPlacement& source, TerrainVegetationPlacement& destination)
	{
		const std::scoped_lock lock(m_mutex);
		if (!m_available.load(std::memory_order_acquire) || !drain() || !m_vegetationReadback.finalize())
		{
			LOG_ERROR("[TerrainGpuMesh] Cannot prepare explicit vegetation snapshot.");
			return false;
		}
		TerrainVegetationPlacement prepared;
		for (std::size_t index = 0; index < source.size(); ++index)
		{
			const auto& data = source[index];
			if (!data)
				continue;
			Microsoft::WRL::ComPtr<ID3D12Device> owner;
			if (!data->transforms || !data->count || !data->transforms->get() || !data->count->get()
				|| data->capacity > 25000 || data->transforms->getDescription().Width < std::max(1u, data->capacity) * sizeof(Matrix)
				|| data->count->getDescription().Width != sizeof(std::uint32_t)
				|| data->transforms->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
				|| data->count->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
				|| FAILED(data->transforms->get()->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != m_device.Get()
				|| FAILED(data->count->get()->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != m_device.Get())
			{
				LOG_ERROR("[TerrainGpuMesh] Invalid explicit vegetation snapshot resource.");
				return false;
			}
			const auto bytes = sizeof(std::uint32_t) + data->capacity * sizeof(Matrix);
			if (!m_vegetationReadback.initialize(*m_device.Get(), m_fence, bytes) || !m_commands.begin(m_fence))
				return false;
			auto* const native = m_commands.getForRecording();
			native->CopyBufferRegion(m_vegetationReadback.get(), 0, data->count->get(), 0, sizeof(std::uint32_t));
			if (data->capacity > 0)
				native->CopyBufferRegion(m_vegetationReadback.get(), sizeof(std::uint32_t), data->transforms->get(), 0,
					data->capacity * sizeof(Matrix));
			if (!m_commands.close())
				return false;
			m_vegetationPendingResources = { data->transforms, data->count };
			ID3D12CommandList* lists[]{ m_commands.getForExecution() };
			if (!m_queue.execute(lists))
				return false;
			m_submitted = true;
			m_pendingFence = m_fence.signal(*m_queue.get());
			if (m_pendingFence == 0 || !m_commands.markSubmitted(m_pendingFence)
				|| !m_vegetationReadback.markPending(m_pendingFence) || !drain())
				return false;
			std::vector<std::byte> snapshot(bytes);
			if (!m_vegetationReadback.read(snapshot) || !m_vegetationReadback.finalize())
				return false;
			recordTerrainReadback(TerrainReadbackKind::Vegetation, bytes);
			std::uint32_t count = 0;
			std::memcpy(&count, snapshot.data(), sizeof(count));
			if (count > data->capacity)
			{
				LOG_ERROR("[TerrainGpuMesh] Explicit vegetation snapshot returned an invalid count.");
				return false;
			}
			auto transforms = std::make_shared<std::vector<Matrix>>(count);
			if (count > 0)
				std::memcpy(transforms->data(), snapshot.data() + sizeof(count), count * sizeof(Matrix));
			for (const auto& transform : *transforms)
			{
				std::array<float, 16> values{};
				std::memcpy(values.data(), &transform, sizeof(Matrix));
				if (!std::ranges::all_of(values, [](const float value) { return std::isfinite(value); }))
				{
					LOG_ERROR("[TerrainGpuMesh] Explicit vegetation snapshot returned a non-finite matrix.");
					return false;
				}
			}
			prepared[index] = std::move(transforms);
		}
		destination = std::move(prepared);
		return true;
	}

}