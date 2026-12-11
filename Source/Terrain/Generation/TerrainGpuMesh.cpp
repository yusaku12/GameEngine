#include "Pch.h"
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
		struct Recipe { std::uint32_t width, height, enabled, layerCount, snapshotEnabled, originX, originZ, endX, endZ; };
		struct VegetationRecipe
		{
			std::uint32_t width, height, candidateCount, seed;
			float sizeX, sizeZ, heightScale, heightOffset;
			float minimumHeight, maximumHeight, minimumSlope, maximumSlope;
			float minimumScale, maximumScale;
			std::uint32_t padding0, padding1;
		};
		struct SculptRecipe
		{
			std::uint32_t width, height, minX, minZ, maxX, maxZ, mode;
			float sizeX, sizeZ, heightScale, heightOffset, centerX, centerZ, radius, strength, falloff, flattenTarget;
		};
		static_assert(sizeof(Sample) == 8 && sizeof(Axis) == 8 && sizeof(Layer) == 28 && sizeof(Recipe) == 36);
		static_assert(sizeof(VegetationRecipe) == 64);
		static_assert(sizeof(SculptRecipe) == 68);
		static_assert(sizeof(ModelVertex) == 96 && offsetof(ModelVertex, position) == 0
			&& offsetof(ModelVertex, normal) == 12 && offsetof(ModelVertex, tangent) == 24
			&& offsetof(ModelVertex, bitangent) == 36 && offsetof(ModelVertex, texCoord) == 48
			&& offsetof(ModelVertex, color) == 56 && offsetof(ModelVertex, boneIndices) == 72
			&& offsetof(ModelVertex, boneWeights) == 80);

		bool validateGpuHeightInput(const TerrainGpuHeightData& input, const Heightmap& heights,
			const TerrainMeshSettings& settings, ID3D12Device& device, const std::atomic<bool>* cancelled)
		{
			Microsoft::WRL::ComPtr<ID3D12Device> owner;
			if (!input.resource || !input.resource->get()
				|| input.width != heights.width() || input.height != heights.height()
				|| input.heightScale != settings.heightScale || input.heightOffset != settings.heightOffset
				|| input.resource->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
				|| input.resource->getDescription().Width != heights.samples().size() * sizeof(Sample)
				|| input.samples.size() != heights.samples().size()
				|| FAILED(input.resource->get()->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != &device)
			{
				LOG_ERROR("[TerrainGpuMesh] GPU heights do not match the terrain, transform or device.");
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
		std::array<D3D12_ROOT_PARAMETER, 5> topologyParameters{};
		topologyParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		topologyParameters[0].Constants = { 0, 0, 6 };
		for (std::uint32_t index = 0; index < 2; ++index)
		{
			topologyParameters[index + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			topologyParameters[index + 1].Descriptor.ShaderRegister = index;
			topologyParameters[index + 3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			topologyParameters[index + 3].Descriptor.ShaderRegister = index;
		}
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
		std::array<D3D12_ROOT_PARAMETER, 3> vegetationParameters{};
		vegetationParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		vegetationParameters[0].Constants = { 0, 0, sizeof(VegetationRecipe) / sizeof(std::uint32_t) };
		vegetationParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		vegetationParameters[1].Descriptor.ShaderRegister = 0;
		vegetationParameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		std::array<D3D12_ROOT_PARAMETER, 4> sculptParameters{};
		sculptParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		sculptParameters[0].Constants = { 0, 0, sizeof(SculptRecipe) / sizeof(std::uint32_t) };
		sculptParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		sculptParameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		sculptParameters[2].Descriptor.ShaderRegister = 1;
		sculptParameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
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
			|| !sculptInfluenceShader.load({ "Assets\\Shaders\\Compiled\\TerrainSculptInfluence_csMain_cs.cso" })
			|| !m_sculptInfluencePipeline.initialize(device, sculptInfluenceShader, sculptInfluenceParameters))
		{
			LOG_ERROR("[TerrainGpuMesh] Cannot initialize the GPU sculpt pipeline.");
			return false;
		}
		if (vegetationShader.load({ "Assets\\Shaders\\Compiled\\TerrainVegetation_csMain_cs.cso" })
			&& m_vegetationPipeline.initialize(device, vegetationShader, vegetationParameters))
		{
			m_vegetationAvailable.store(true, std::memory_order_release);
		}
		else
		{
			m_vegetationPipeline.finalize();
			LOG_WARNING("[TerrainGpuMesh] GPU vegetation candidate pipeline is unavailable; CPU placement remains active.");
		}
		m_noiseProfilingAvailable = m_noiseProfiler.initialize(device, *m_queue.get(), m_fence);
		m_meshProfilingAvailable = m_meshProfiler.initialize(device, *m_queue.get(), m_fence);
		m_vegetationProfilingAvailable = m_vegetationProfiler.initialize(device, *m_queue.get(), m_fence);
		if (!m_noiseProfilingAvailable || !m_meshProfilingAvailable || !m_vegetationProfilingAvailable)
			LOG_WARNING("[TerrainGpuMesh] Some GPU timestamp measurements are unavailable.");
		m_available.store(true, std::memory_order_release);
		m_initialized.store(true, std::memory_order_release);
		return true;
	}

	bool TerrainGpuMesh::drain()
	{
		if (!m_submitted)
			return true;
		if (m_pendingFence == 0)
			m_pendingFence = m_fence.signal(*m_queue.get());
		if (m_pendingFence == 0 || !m_fence.waitOnCpu(m_pendingFence))
		{
			LOG_CRITICAL("[TerrainGpuMesh] Cannot retire submitted compute work; resources retained.");
			return false;
		}
		m_submitted = false;
		m_pendingFence = 0;
		m_input.reset();
		m_previousInput.reset();
		return true;
	}

	bool TerrainGpuMesh::shutdown()
	{
		m_available.store(false, std::memory_order_release);
		m_vegetationAvailable.store(false, std::memory_order_release);
		const std::scoped_lock lock(m_mutex);
		if (!drain() || !m_noiseProfiler.finalize() || !m_meshProfiler.finalize()
			|| !m_vegetationProfiler.finalize() || !m_readback.finalize() || !m_samples.finalize()
			|| !m_axes.finalize() || !m_layers.finalize()
			|| !m_noise.coordinates.finalize() || !m_noise.readback.finalize()
			|| !m_vegetationInput.finalize() || !m_vegetationReadback.finalize())
			return false;
		if (!m_sculptUpload.finalize() || !m_sculptReadback.finalize())
			return false;
		m_noiseProfilingAvailable = false;
		m_meshProfilingAvailable = false;
		m_vegetationProfilingAvailable = false;
		m_noise.samples.reset();
		m_snapshot.finalize();
		m_chunkMetadata.reset();
		m_chunkOutput.reset();
		m_vegetationOutput.finalize();
		m_sculptOutput.reset();
		m_sculptSnapshot.finalize();
		m_sculptInfluence.finalize();
		m_initialized.store(false, std::memory_order_release);
		m_output.reset();
		m_commands.finalize();
		m_vegetationPipeline.finalize();
		m_sculptPipeline.finalize();
		m_sculptInfluencePipeline.finalize();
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
		const TerrainGpuHeightData* gpuSamples, const bool cpuSnapshot, const TerrainGpuMeshUpdate* update)
	{
		return generateInternal(&heights, nullptr, nullptr, false, settings, material, destination, gpuDestination,
			cancelled, stage, metrics, gpuSamples, cpuSnapshot, update);
	}

	bool TerrainGpuMesh::generateFromNoise(const TerrainNoiseSettings& noise, const TerrainMeshSettings& settings,
		const TerrainMaterialSettings& material, Heightmap& heights, ModelResource& destination,
		std::shared_ptr<TerrainGpuMeshData>& gpuDestination, const std::atomic<bool>* cancelled,
		std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics, const bool cpuSnapshot)
	{
		return generateInternal(nullptr, &heights, &noise, false, settings, material, destination, gpuDestination,
			cancelled, stage, metrics, nullptr, cpuSnapshot, nullptr);
	}

	bool TerrainGpuMesh::generateFromFlat(const Heightmap& heights, const TerrainMeshSettings& settings,
		const TerrainMaterialSettings& material, ModelResource& destination,
		std::shared_ptr<TerrainGpuMeshData>& gpuDestination, const std::atomic<bool>* cancelled,
		std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics, const bool cpuSnapshot)
	{
		return generateInternal(&heights, nullptr, nullptr, true, settings, material, destination, gpuDestination,
			cancelled, stage, metrics, nullptr, cpuSnapshot, nullptr);
	}

	bool TerrainGpuMesh::generateInternal(const Heightmap* heights, Heightmap* noiseHeights,
		const TerrainNoiseSettings* noise, const bool flat, const TerrainMeshSettings& settings, const TerrainMaterialSettings& material,
		ModelResource& destination, std::shared_ptr<TerrainGpuMeshData>& gpuDestination,
		const std::atomic<bool>* cancelled, std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics,
		const TerrainGpuHeightData* gpuSamples, const bool cpuSnapshot, const TerrainGpuMeshUpdate* update)
	{
		if (!validateTerrainMeshSettings(settings) || !validateTerrainMaterial(material))
			return false;
		if (noise && !validateTerrainNoiseSettings(*noise))
			return false;
		const auto width = noise ? noise->width : heights->width();
		const auto height = noise ? noise->height : heights->height();
		if (width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| (!noise && heights->samples().size() != static_cast<std::size_t>(width) * height))
		{
			LOG_ERROR("[TerrainGpuMesh] Invalid heightmap dimensions or sample count.");
			return false;
		}
		const auto stopped = [&] { return cancelled && cancelled->load(std::memory_order_acquire); };
		if (stopped())
			return false;
		const bool generatedHeights = noise || flat;
		std::unique_lock lock(m_mutex);
		if (!m_available.load(std::memory_order_acquire))
		{
			LOG_ERROR("[TerrainGpuMesh] Compute backend is unavailable.");
			return false;
		}
		if (!drain())
			return false;
		if (gpuSamples && noise)
		{
			LOG_ERROR("[TerrainGpuMesh] Noise generation cannot reuse existing GPU heights.");
			return false;
		}
		if (gpuSamples && !validateGpuHeightInput(*gpuSamples, *heights, settings, *m_device.Get(), cancelled))
			return false;

		std::vector<Sample> samples;
		if (!generatedHeights && !gpuSamples)
			samples.reserve(heights->samples().size());
		if (!noise)
		{
			for (std::uint32_t z = 0; z < height; ++z)
			{
				if (stopped())
					return false;
				for (std::uint32_t x = 0; x < width; ++x)
				{
					const float sample = heights->samples()[static_cast<std::size_t>(z) * width + x];
					if (flat && sample != heights->samples().front())
					{
						LOG_ERROR("[TerrainGpuMesh] Flat GPU generation requires uniform height samples.");
						return false;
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
		if (update)
		{
			const auto& previous = update->previous;
			const auto& changed = update->changed;
			if (noise || flat || cpuSnapshot || !previous || !previous->resource || !previous->resource->get()
				|| !previous->heights || previous->gridWidth != width || previous->vertexCount != width * height
				|| previous->meshSettings != settings || previous->materialSettings != material
				|| previous->resource->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
				|| previous->resource->getDescription().Width != outputBytes
				|| previous->heights->samples.size() != heights->samples().size()
				|| changed.minX > changed.maxX || changed.minZ > changed.maxZ
				|| changed.maxX >= width || changed.maxZ >= height)
			{
				LOG_ERROR("[TerrainGpuMesh] Invalid or incompatible partial mesh update.");
				return false;
			}
			Microsoft::WRL::ComPtr<ID3D12Device> previousDevice;
			if (FAILED(previous->resource->get()->GetDevice(IID_PPV_ARGS(&previousDevice)))
				|| previousDevice.Get() != m_device.Get())
			{
				LOG_ERROR("[TerrainGpuMesh] Partial mesh source belongs to a different or unavailable device.");
				return false;
			}
			for (std::uint32_t z = 0; z < height; ++z)
			{
				if (stopped())
					return false;
				for (std::uint32_t x = 0; x < width; ++x)
					if ((x < changed.minX || x > changed.maxX || z < changed.minZ || z > changed.maxZ)
						&& heights->samples()[static_cast<std::size_t>(z) * width + x]
							!= previous->heights->samples[static_cast<std::size_t>(z) * width + x])
					{
						LOG_ERROR("[TerrainGpuMesh] Height changes extend outside the partial update rectangle.");
						return false;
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
			return false;
		}
		std::shared_ptr<DX12Resource> uploadedSamples;
		if (!generatedHeights && !gpuSamples)
		{
			uploadedSamples = std::make_shared<DX12Resource>();
			D3D12_RESOURCE_DESC sampleDescription = description;
			sampleDescription.Width = samples.size() * sizeof(Sample);
			sampleDescription.Flags = D3D12_RESOURCE_FLAG_NONE;
			if (!uploadedSamples->initialize(*m_device.Get(), { .description = sampleDescription }))
				return false;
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
			return false;
		if (uploadedSamples)
		{
			if (!uploadedSamples->transition(m_commands, D3D12_RESOURCE_STATE_COPY_DEST))
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				return false;
			}
			m_commands.getForRecording()->CopyBufferRegion(uploadedSamples->get(), 0, m_samples.get(), 0,
				samples.size() * sizeof(Sample));
			if (!uploadedSamples->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				return false;
			}
		}
		if (update)
		{
			if (!m_output->transition(m_commands, D3D12_RESOURCE_STATE_COPY_DEST))
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				return false;
			}
			// Buffers in COMMON implicitly promote to a read state; the old grid remains read-only on both queues.
			m_commands.getForRecording()->CopyBufferRegion(m_output->get(), 0, update->previous->resource->get(), 0, outputBytes);
		}
		TerrainGpuTimestamp noiseTimestamp;
		TerrainGpuTimestamp meshTimestamp;
		if ((noise && (!noiseTimestamp.begin(metrics && m_noiseProfilingAvailable ? &m_noiseProfiler : nullptr, m_commands)
			|| !TerrainGpuNoise::instance().record(*noise, settings, *m_device.Get(), m_fence, m_commands, m_noise)
			|| !noiseTimestamp.end(m_commands)))
			|| (flat && !TerrainGpuNoise::instance().recordFlat(width, height, heights->samples().front(),
				settings, *m_device.Get(), m_fence, m_commands, m_noise))
			|| !m_pipeline.bind(m_commands) || !m_output->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| (cpuSnapshot && !m_snapshot.transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			return false;
		}
		const Recipe recipe{ width, height, material.enabled ? 1u : 0u, material.layerCount, cpuSnapshot ? 1u : 0u,
			region.minX, region.minZ, region.maxX, region.maxZ };
		auto* list = m_commands.getForRecording();
		list->SetComputeRoot32BitConstants(0, sizeof(Recipe) / sizeof(std::uint32_t), &recipe, 0);
		list->SetComputeRootShaderResourceView(1, generatedHeights ? m_noise.samples->get()->GetGPUVirtualAddress()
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
			return false;
		}
		list->Dispatch((region.maxX - region.minX + 8) / 8, (region.maxZ - region.minZ + 8) / 8, 1);
		if (!meshTimestamp.end(m_commands))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			return false;
		}
		if (uploadedSamples && !uploadedSamples->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			return false;
		}
		if (generatedHeights)
		{
			if (!m_noise.samples->transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				return false;
			}
			list->CopyBufferRegion(m_noise.readback.get(), 0, m_noise.samples->get(), 0,
				static_cast<std::uint64_t>(width) * height * sizeof(Sample));
			if (!m_noise.samples->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				return false;
			}
		}
		if (cpuSnapshot && !m_snapshot.transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			return false;
		}
		if (cpuSnapshot)
			list->CopyBufferRegion(m_readback.get(), 0, m_snapshot.get(), 0, snapshotBytes);
		// GENERIC_READ includes graphics-only states; hand off through COMMON after the compute fence.
		if (!m_output->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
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
		m_input = gpuSamples ? gpuSamples->resource : uploadedSamples;
		m_previousInput = update ? update->previous->resource : nullptr;
		const auto readbackStart = std::chrono::steady_clock::now();
		if (stage && (cpuSnapshot || generatedHeights))
			stage->store(TerrainGenerationStage::GpuReadback, std::memory_order_relaxed);
		m_pendingFence = m_fence.signal(*m_queue.get());
		if (m_pendingFence == 0 || !m_commands.markSubmitted(m_pendingFence)
			|| (!gpuSamples && !generatedHeights && !m_samples.markUsed(m_pendingFence))
			|| (noise && !m_noise.coordinates.markUsed(m_pendingFence))
			|| (generatedHeights && !m_noise.readback.markPending(m_pendingFence))
			|| !m_axes.markUsed(m_pendingFence)
			|| !m_layers.markUsed(m_pendingFence) || (cpuSnapshot && !m_readback.markPending(m_pendingFence))
			|| !noiseTimestamp.submit(m_pendingFence) || !meshTimestamp.submit(m_pendingFence) || !drain())
		{
			m_available.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainGpuMesh] Compute submission/readback synchronization failed.");
			return false;
		}
		const auto readbackWait = std::chrono::steady_clock::now() - readbackStart;
		if (metrics && (!noiseTimestamp.collect(metrics->noiseMilliseconds)
			|| !meshTimestamp.collect(metrics->meshMilliseconds)))
		{
			m_available.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainGpuMesh] Cannot collect compute timestamps.");
			return false;
		}
		if (stopped())
			return false;
		std::chrono::steady_clock::duration readbackCopy{};
		Heightmap generatedNoiseHeights;
		if (generatedHeights)
		{
			std::vector<Sample> noiseSamples(static_cast<std::size_t>(width) * height);
			const auto copyStart = std::chrono::steady_clock::now();
			const bool read = m_noise.readback.read(std::as_writable_bytes(std::span(noiseSamples)));
			readbackCopy += std::chrono::steady_clock::now() - copyStart;
			if (!read || stopped())
				return false;
			std::vector<float> values;
			if (noise)
				values.reserve(noiseSamples.size());
			bool matches = true;
			for (std::size_t index = 0; index < noiseSamples.size(); ++index)
			{
				if (index % 4096 == 0 && stopped())
					return false;
				const auto& sample = noiseSamples[index];
				if (noise)
					values.push_back(sample.height);
				matches = matches && sample.y == settings.heightOffset + sample.height * settings.heightScale
					&& (!flat || sample.height == heights->samples()[index]);
			}
			if (noise && !generatedNoiseHeights.assign(width, height, values))
				return false;
			if (!matches)
			{
				LOG_ERROR("[TerrainGpuMesh] GPU heights or height transform differ from the CPU snapshot.");
				return false;
			}
			if (noise)
				heights = &generatedNoiseHeights;
		}
		ModelResource model;
		MeshResource mesh;
		if (cpuSnapshot)
		{
			mesh.name = "Terrain";
			mesh.vertices.resize(static_cast<std::size_t>(width) * height);
			if (!buildTerrainGridIndices(width, height, mesh.indices))
				return false;
			std::vector<VertexSnapshot> snapshots(mesh.vertices.size());
			const auto copyStart = std::chrono::steady_clock::now();
			const bool read = m_readback.read(std::as_writable_bytes(std::span(snapshots)));
			readbackCopy += std::chrono::steady_clock::now() - copyStart;
			if (!read || stopped())
				return false;
			for (std::size_t index = 0; index < snapshots.size(); ++index)
			{
				if (index % 4096 == 0 && stopped())
					return false;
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
				return false;
			m_snapshot.finalize();
		}
		if (metrics)
		{
			metrics->meshVerticesProcessed += static_cast<std::uint64_t>(region.maxX - region.minX + 1)
				* (region.maxZ - region.minZ + 1);
			if (cpuSnapshot || generatedHeights)
				metrics->milliseconds += std::chrono::duration<double, std::milli>(readbackWait
					+ readbackCopy).count();
			if (cpuSnapshot)
			{
				metrics->bytes += snapshotBytes;
				++metrics->count;
			}
			if (generatedHeights)
			{
				metrics->bytes += static_cast<std::uint64_t>(width) * height * sizeof(Sample);
				++metrics->count;
			}
		}
		float minimumY = std::numeric_limits<float>::max();
		float maximumY = std::numeric_limits<float>::lowest();
		std::size_t sampleIndex = 0;
		for (const float sample : heights->samples())
		{
			if (sampleIndex++ % 4096 == 0 && stopped())
				return false;
			const float y = settings.heightOffset + sample * settings.heightScale;
			minimumY = std::min(minimumY, y);
			maximumY = std::max(maximumY, y);
		}
		const Vector3 minimum(-settings.sizeX * 0.5f, minimumY, -settings.sizeZ * 0.5f);
		const Vector3 maximum(settings.sizeX * 0.5f, maximumY, settings.sizeZ * 0.5f);
		mesh.boundingBox = makeAABB(minimum, maximum);
		mesh.boundingBox.Extents = Vector3::Max(maximum - Vector3(mesh.boundingBox.Center),
			Vector3(mesh.boundingBox.Center) - minimum);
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
		auto gpuData = std::make_shared<TerrainGpuMeshData>();
		gpuData->resource = m_output;
		gpuData->vertexCount = static_cast<std::uint32_t>(width * height);
		gpuData->indexCount = static_cast<std::uint32_t>(indexCount);
		gpuData->gridWidth = width;
		gpuData->meshSettings = settings;
		gpuData->materialSettings = material;
		gpuData->localBounds = model.boundingBox;
		gpuData->heights = std::make_shared<TerrainGpuHeightData>(
			generatedHeights ? m_noise.samples : (gpuSamples ? gpuSamples->resource : uploadedSamples), width, height,
			settings.heightScale, settings.heightOffset,
			std::vector<float>(heights->samples().begin(), heights->samples().end()));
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
		destination = std::move(model);
		gpuDestination = std::move(gpuData);
		m_output.reset();
		if (noise)
			*noiseHeights = std::move(generatedNoiseHeights);
		return true;
	}

	bool TerrainGpuMesh::sculpt(const Heightmap& source, const TerrainMeshSettings& mesh,
		const TerrainSculptStroke& stroke, Heightmap& destination,
		std::shared_ptr<const TerrainGpuHeightData>& gpuDestination, const std::atomic<bool>* cancelled,
		std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics,
		std::optional<TerrainSculptBounds>* changed, const std::shared_ptr<const TerrainGpuHeightData>& gpuSource)
	{
		const auto width = source.width(), height = source.height();
		if (!validateTerrainSculptBrush(stroke.brush) || !validateTerrainMeshSettings(mesh)
			|| width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| source.samples().size() != static_cast<std::size_t>(width) * height || stroke.points.empty()
			|| !std::isfinite(stroke.flattenTarget) || stroke.flattenTarget < 0 || stroke.flattenTarget > 1
			|| ((stroke.brush.mode == TerrainSculptMode::Raise || stroke.brush.mode == TerrainSculptMode::Lower)
				&& mesh.heightScale <= 0))
		{
			LOG_ERROR("[TerrainSculpt] Invalid GPU stroke or heightmap.");
			return false;
		}
		const auto stopped = [&] { return cancelled && cancelled->load(std::memory_order_acquire); };
		if (stopped())
			return false;
		std::vector<TerrainSculptBounds> bounds;
		bounds.reserve(stroke.points.size());
		TerrainSculptBounds dirty{ width - 1, height - 1, 0, 0 };
		for (const auto& point : stroke.points)
		{
			TerrainSculptBounds stamp;
			if (stopped() || !terrainSculptBounds(width, height, mesh, stroke.brush, point.x, point.z, stamp))
				return false;
			bounds.push_back(stamp);
			dirty.minX = std::min(dirty.minX, stamp.minX);
			dirty.minZ = std::min(dirty.minZ, stamp.minZ);
			dirty.maxX = std::max(dirty.maxX, stamp.maxX);
			dirty.maxZ = std::max(dirty.maxZ, stamp.maxZ);
		}
		std::vector<Sample> samples;
		if (!gpuSource)
		{
			samples.reserve(source.samples().size());
			for (const float sample : source.samples())
				samples.push_back({ sample, mesh.heightOffset + sample * mesh.heightScale });
		}
		const auto bytes = static_cast<std::uint64_t>(width) * height * sizeof(Sample);
		const auto dirtyWidth = dirty.maxX - dirty.minX + 1;
		const auto dirtyHeight = dirty.maxZ - dirty.minZ + 1;
		const auto dirtyBytes = static_cast<std::uint64_t>(dirtyWidth) * dirtyHeight * sizeof(Sample);
		const std::scoped_lock lock(m_mutex);
		if (!m_available.load(std::memory_order_acquire) || !drain())
		{
			LOG_ERROR("[TerrainSculpt] GPU backend is unavailable.");
			return false;
		}
		if (gpuSource && !validateGpuHeightInput(*gpuSource, source, mesh, *m_device.Get(), cancelled))
			return false;
		D3D12_RESOURCE_DESC description{};
		description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		description.Width = bytes;
		description.Height = 1;
		description.DepthOrArraySize = description.MipLevels = 1;
		description.SampleDesc = { 1, 0 };
		description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		m_sculptOutput = std::make_shared<DX12Resource>();
		auto influenceDescription = description;
		influenceDescription.Width = static_cast<std::uint64_t>(width) * height * sizeof(std::uint32_t);
		if ((gpuSource ? !m_sculptUpload.finalize()
			: (!m_sculptUpload.initialize(*m_device.Get(), m_fence, bytes)
				|| !m_sculptUpload.write(std::as_bytes(std::span(samples)))))
			|| !m_sculptReadback.initialize(*m_device.Get(), m_fence, dirtyBytes)
			|| !m_sculptOutput->initialize(*m_device.Get(), { .description = description })
			|| !m_sculptSnapshot.initialize(*m_device.Get(), { .description = description })
			|| !m_sculptInfluence.initialize(*m_device.Get(), { .description = influenceDescription }))
			return false;
		const auto abortRecording = [&]()
			{
				if (!m_commands.close())
					m_available.store(false, std::memory_order_release);
				return false;
			};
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
				if (gpuSource)
					m_input = gpuSource->resource;
				m_pendingFence = m_fence.signal(*m_queue.get());
				if (!m_pendingFence || !m_commands.markSubmitted(m_pendingFence)
					|| (!gpuSource && !m_sculptUpload.markUsed(m_pendingFence))
					|| !m_sculptReadback.markPending(m_pendingFence) || !drain())
				{
					m_available.store(false, std::memory_order_release);
					LOG_ERROR("[TerrainSculpt] Cannot retire GPU brush work.");
					return false;
				}
				return !stopped();
			};
		if (!m_commands.begin(m_fence))
			return false;
		if (!m_sculptOutput->transition(m_commands, D3D12_RESOURCE_STATE_COPY_DEST))
			return abortRecording();
		m_commands.getForRecording()->CopyBufferRegion(m_sculptOutput->get(), 0,
			gpuSource ? gpuSource->resource->get() : m_sculptUpload.get(), 0, bytes);
		if (!m_sculptOutput->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !m_sculptSnapshot.transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
			return abortRecording();
		std::uint32_t batchStamps = 0;
		std::uint64_t batchSamples = 0;
		for (std::size_t i = 0; i < stroke.points.size(); ++i)
		{
			if (stopped())
				return abortRecording();
			const auto& stamp = bounds[i];
			const auto stampSamples = static_cast<std::uint64_t>(stamp.maxX - stamp.minX + 1)
				* (stamp.maxZ - stamp.minZ + 1);
			if (batchStamps && (batchStamps == 32 || batchSamples + stampSamples > 1048576))
			{
				if (!submit() || !m_commands.begin(m_fence))
					return false;
				batchStamps = 0;
				batchSamples = 0;
			}
			if (stroke.brush.mode == TerrainSculptMode::Smooth)
			{
				if (!m_sculptOutput->transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE)
					|| !m_sculptSnapshot.transition(m_commands, D3D12_RESOURCE_STATE_COPY_DEST))
					return abortRecording();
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
					return abortRecording();
			}
			const auto& point = stroke.points[i];
			const double strength = stroke.brush.mode == TerrainSculptMode::Raise
				|| stroke.brush.mode == TerrainSculptMode::Lower
				? static_cast<double>(stroke.brush.strength) / mesh.heightScale : stroke.brush.strength;
			const float logStrength = strength > 0 ? static_cast<float>(std::log2(strength))
				: -(std::numeric_limits<float>::max)();
			const SculptRecipe recipe{ width, height, stamp.minX, stamp.minZ, stamp.maxX, stamp.maxZ,
				static_cast<std::uint32_t>(stroke.brush.mode), mesh.sizeX, mesh.sizeZ, mesh.heightScale,
				mesh.heightOffset, point.x, point.z, stroke.brush.radius, logStrength,
				stroke.brush.falloff, stroke.flattenTarget };
			if (!m_sculptInfluence.transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				|| !m_sculptInfluencePipeline.bind(m_commands))
				return abortRecording();
			auto* list = m_commands.getForRecording();
			list->SetComputeRoot32BitConstants(0, sizeof(recipe) / sizeof(std::uint32_t), &recipe, 0);
			list->SetComputeRootUnorderedAccessView(1, m_sculptInfluence.get()->GetGPUVirtualAddress());
			list->Dispatch((stamp.maxX - stamp.minX + 8) / 8, (stamp.maxZ - stamp.minZ + 8) / 8, 1);
			if (!m_sculptInfluence.transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
				|| !m_sculptPipeline.bind(m_commands))
				return abortRecording();
			list->SetComputeRoot32BitConstants(0, sizeof(recipe) / sizeof(std::uint32_t), &recipe, 0);
			list->SetComputeRootShaderResourceView(1, m_sculptSnapshot.get()->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(2, m_sculptInfluence.get()->GetGPUVirtualAddress());
			list->SetComputeRootUnorderedAccessView(3, m_sculptOutput->get()->GetGPUVirtualAddress());
			list->Dispatch((stamp.maxX - stamp.minX + 8) / 8, (stamp.maxZ - stamp.minZ + 8) / 8, 1);
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			barrier.UAV.pResource = m_sculptOutput->get();
			list->ResourceBarrier(1, &barrier);
			++batchStamps;
			batchSamples += stampSamples;
		}
		if (!m_sculptOutput->transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
			return abortRecording();
		for (std::uint32_t z = 0; z < dirtyHeight; ++z)
		{
			const auto sourceOffset = (static_cast<std::uint64_t>(dirty.minZ + z) * width + dirty.minX) * sizeof(Sample);
			m_commands.getForRecording()->CopyBufferRegion(m_sculptReadback.get(),
				static_cast<std::uint64_t>(z) * dirtyWidth * sizeof(Sample), m_sculptOutput->get(), sourceOffset,
				static_cast<std::uint64_t>(dirtyWidth) * sizeof(Sample));
		}
		if (!m_sculptOutput->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
			return abortRecording();
		if (stage)
			stage->store(TerrainGenerationStage::GpuReadback, std::memory_order_relaxed);
		const auto waitStart = std::chrono::steady_clock::now();
		if (!submit())
			return false;
		std::vector<Sample> readback(static_cast<std::size_t>(dirtyWidth) * dirtyHeight);
		if (!m_sculptReadback.read(std::as_writable_bytes(std::span(readback))) || stopped())
			return false;
		std::vector<float> heights(source.samples().begin(), source.samples().end());
		std::optional<TerrainSculptBounds> actualChanges;
		for (std::uint32_t z = 0; z < dirtyHeight; ++z)
			for (std::uint32_t x = 0; x < dirtyWidth; ++x)
			{
				const auto& sample = readback[static_cast<std::size_t>(z) * dirtyWidth + x];
				if (!std::isfinite(sample.height) || sample.height < 0 || sample.height > 1
					|| sample.y != mesh.heightOffset + sample.height * mesh.heightScale)
				{
					LOG_ERROR("[TerrainSculpt] GPU brush produced invalid or inconsistent height samples.");
					return false;
				}
				const auto sampleX = dirty.minX + x, sampleZ = dirty.minZ + z;
				const auto index = static_cast<std::size_t>(sampleZ) * width + sampleX;
				if (sample.height != heights[index])
				{
					if (!actualChanges)
						actualChanges = TerrainSculptBounds{ sampleX, sampleZ, sampleX, sampleZ };
					else
					{
						actualChanges->minX = std::min(actualChanges->minX, sampleX);
						actualChanges->minZ = std::min(actualChanges->minZ, sampleZ);
						actualChanges->maxX = std::max(actualChanges->maxX, sampleX);
						actualChanges->maxZ = std::max(actualChanges->maxZ, sampleZ);
					}
				}
				heights[index] = sample.height;
			}
		Heightmap replacement;
		if (!replacement.assign(width, height, heights))
			return false;
		auto gpu = std::make_shared<TerrainGpuHeightData>(
			m_sculptOutput, width, height, mesh.heightScale, mesh.heightOffset, std::move(heights));
		if (!m_sculptUpload.finalize() || !m_sculptReadback.finalize())
		{
			LOG_ERROR("[TerrainSculpt] Cannot retire GPU brush staging resources.");
			return false;
		}
		if (metrics)
		{
			metrics->milliseconds += std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - waitStart).count();
			metrics->bytes += dirtyBytes;
			metrics->sculptHeightUploadBytes += gpuSource ? 0 : bytes;
			++metrics->count;
		}
		destination = std::move(replacement);
		gpuDestination = std::move(gpu);
		if (changed)
			*changed = actualChanges;
		m_sculptOutput.reset();
		m_sculptSnapshot.finalize();
		m_sculptInfluence.finalize();
		return true;
	}

	bool TerrainGpuMesh::generateVegetationCandidates(const Heightmap& heights, const TerrainMeshSettings& mesh,
		const TerrainVegetationLayer& layer, std::vector<TerrainVegetationCandidate>& destination,
		const std::atomic<bool>* cancelled, TerrainGpuMetrics* metrics,
		const std::shared_ptr<const TerrainGpuHeightData>& gpuSamples)
	{
		if (!validateTerrainMeshSettings(mesh) || !isVegetationAvailable())
		{
			LOG_ERROR("[TerrainGpuMesh] GPU vegetation candidate generation is unavailable or has invalid mesh settings.");
			return false;
		}
		const std::uint32_t width = heights.width();
		const std::uint32_t height = heights.height();
		if (width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| heights.samples().size() != static_cast<std::size_t>(width) * height)
		{
			LOG_ERROR("[TerrainGpuMesh] Invalid heightmap for GPU vegetation candidate generation.");
			return false;
		}
		const double candidateCountValue = std::ceil(
			static_cast<double>(mesh.sizeX) * mesh.sizeZ * layer.density);
		if (!std::isfinite(candidateCountValue) || candidateCountValue < 0
			|| candidateCountValue > TERRAIN_VEGETATION_MAX_CANDIDATES)
		{
			LOG_ERROR("[TerrainGpuMesh] GPU vegetation candidate count exceeds the validated budget.");
			return false;
		}
		const auto candidateCount = static_cast<std::uint32_t>(candidateCountValue);
		std::vector<TerrainVegetationCandidate> prepared;
		try
		{
			prepared.resize(candidateCount);
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TerrainGpuMesh] Cannot allocate GPU vegetation candidate readback.");
			return false;
		}
		const auto stopped = [&] { return cancelled && cancelled->load(std::memory_order_acquire); };
		if (stopped())
			return false;
		const std::scoped_lock lock(m_mutex);
		if (!m_available.load(std::memory_order_acquire) || !m_vegetationAvailable.load(std::memory_order_acquire)
			|| !drain() || !m_vegetationInput.finalize() || !m_vegetationReadback.finalize())
		{
			LOG_ERROR("[TerrainGpuMesh] Cannot prepare GPU vegetation resources.");
			return false;
		}
		if (gpuSamples)
		{
			Microsoft::WRL::ComPtr<ID3D12Device> inputDevice;
			if (!gpuSamples->resource || !gpuSamples->resource->get()
				|| gpuSamples->width != width || gpuSamples->height != height
				|| gpuSamples->resource->getDescription().Width != heights.samples().size() * sizeof(Sample)
				|| gpuSamples->resource->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
				|| gpuSamples->samples.size() != heights.samples().size()
				|| !std::equal(gpuSamples->samples.begin(), gpuSamples->samples.end(), heights.samples().begin())
				|| FAILED(gpuSamples->resource->get()->GetDevice(IID_PPV_ARGS(&inputDevice)))
				|| inputDevice.Get() != m_device.Get())
			{
				LOG_ERROR("[TerrainGpuMesh] GPU vegetation samples do not match the heightmap or device.");
				return false;
			}
		}
		if (candidateCount == 0)
		{
			destination = std::move(prepared);
			return true;
		}
		std::vector<Sample> samples;
		if (!gpuSamples)
		{
			samples.reserve(heights.samples().size());
			for (const float heightSample : heights.samples())
				samples.push_back({ heightSample, 0.0f });
		}
		m_vegetationOutput.finalize();
		const std::uint64_t outputBytes = static_cast<std::uint64_t>(candidateCount) * sizeof(TerrainVegetationCandidate);
		D3D12_RESOURCE_DESC description{};
		description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		description.Width = outputBytes;
		description.Height = 1;
		description.DepthOrArraySize = description.MipLevels = 1;
		description.SampleDesc = { 1, 0 };
		description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		if ((!gpuSamples && (!m_vegetationInput.initialize(*m_device.Get(), m_fence, samples.size() * sizeof(Sample))
			|| !m_vegetationInput.write(std::as_bytes(std::span(samples)))))
			|| !m_vegetationOutput.initialize(*m_device.Get(), { .description = description })
			|| !m_vegetationReadback.initialize(*m_device.Get(), m_fence, outputBytes)
			|| !m_commands.begin(m_fence))
		{
			LOG_ERROR("[TerrainGpuMesh] Cannot allocate GPU vegetation buffers.");
			return false;
		}
		if (!m_vegetationPipeline.bind(m_commands)
			|| !m_vegetationOutput.transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
		{
			if (!m_commands.close())
				m_vegetationAvailable.store(false, std::memory_order_release);
			return false;
		}
		const VegetationRecipe recipe{
			width, height, candidateCount, layer.seed,
			mesh.sizeX, mesh.sizeZ, mesh.heightScale, mesh.heightOffset,
			layer.minimumHeight, layer.maximumHeight, layer.minimumSlope, layer.maximumSlope,
			layer.minimumScale, layer.maximumScale, 0, 0
		};
		ID3D12GraphicsCommandList* const list = m_commands.getForRecording();
		list->SetComputeRoot32BitConstants(0, sizeof(recipe) / sizeof(std::uint32_t), &recipe, 0);
		list->SetComputeRootShaderResourceView(1, gpuSamples ? gpuSamples->resource->get()->GetGPUVirtualAddress()
			: m_vegetationInput.getGpuVirtualAddress());
		list->SetComputeRootUnorderedAccessView(2, m_vegetationOutput.get()->GetGPUVirtualAddress());
		TerrainGpuTimestamp timestamp;
		if (!timestamp.begin(metrics && m_vegetationProfilingAvailable ? &m_vegetationProfiler : nullptr, m_commands))
		{
			if (!m_commands.close())
				m_vegetationAvailable.store(false, std::memory_order_release);
			return false;
		}
		list->Dispatch((candidateCount + 63) / 64, 1, 1);
		if (!timestamp.end(m_commands))
		{
			if (!m_commands.close())
				m_vegetationAvailable.store(false, std::memory_order_release);
			return false;
		}
		if (!m_vegetationOutput.transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
		{
			if (!m_commands.close())
				m_vegetationAvailable.store(false, std::memory_order_release);
			return false;
		}
		list->CopyBufferRegion(m_vegetationReadback.get(), 0, m_vegetationOutput.get(), 0, outputBytes);
		if (!m_commands.close() || stopped())
			return false;
		ID3D12CommandList* lists[]{ m_commands.getForExecution() };
		if (!m_queue.execute(lists))
			return false;
		m_submitted = true;
		if (gpuSamples)
			m_input = gpuSamples->resource;
		const auto readbackStart = std::chrono::steady_clock::now();
		m_pendingFence = m_fence.signal(*m_queue.get());
		if (m_pendingFence == 0 || !m_commands.markSubmitted(m_pendingFence)
			|| (!gpuSamples && !m_vegetationInput.markUsed(m_pendingFence))
			|| !m_vegetationReadback.markPending(m_pendingFence) || !timestamp.submit(m_pendingFence) || !drain())
		{
			m_vegetationAvailable.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainGpuMesh] GPU vegetation submission/readback synchronization failed.");
			return false;
		}
		const auto readbackWait = std::chrono::steady_clock::now() - readbackStart;
		if (metrics && !timestamp.collect(metrics->vegetationMilliseconds))
		{
			m_vegetationAvailable.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainGpuMesh] Cannot collect vegetation compute timestamps.");
			return false;
		}
		const auto copyStart = std::chrono::steady_clock::now();
		if (stopped() || !m_vegetationReadback.read(std::as_writable_bytes(std::span(prepared))))
			return false;
		if (metrics)
		{
			metrics->milliseconds += std::chrono::duration<double, std::milli>(
				readbackWait + (std::chrono::steady_clock::now() - copyStart)).count();
			metrics->bytes += outputBytes;
			++metrics->count;
		}
		if (!m_vegetationInput.finalize() || !m_vegetationReadback.finalize())
		{
			m_vegetationAvailable.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainGpuMesh] Cannot retire GPU vegetation staging resources.");
			return false;
		}
		m_vegetationOutput.finalize();
		destination = std::move(prepared);
		return true;
	}
}