#include "Pch.h"
#include "Terrain\Generation\TerrainGpuNoise.h"
#include "Terrain\Data\Heightmap.h"
#include "Terrain\Generation\TerrainBuild.h"
#include "Terrain\Generation\TerrainGpuProfiling.h"
#include "Graphics\Shader\Shader.h"
#include <bit>
#include <cmath>
#include "Core\Logging\Logger.h"

namespace Engine
{
	namespace
	{
		struct Coordinate
		{
			std::uint32_t low, high;
			float fraction;
			std::uint32_t padding = 0;
		};
		static_assert(sizeof(Coordinate) == 16);
		struct Recipe
		{
			std::uint32_t width, height, octaves, seed;
			float persistence, heightScale, heightOffset;
		};
		struct Sample { float height, y; };
		static_assert(sizeof(Recipe) == 28 && sizeof(Sample) == 8);

		bool prepareRecordedSamples(ID3D12Device& device, const DX12Fence& fence,
			const std::uint32_t width, const std::uint32_t height, TerrainGpuNoiseRecording& recording)
		{
			const auto bytes = static_cast<std::uint64_t>(width) * height * sizeof(Sample);
			D3D12_RESOURCE_DESC description{};
			description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			description.Width = bytes;
			description.Height = 1;
			description.DepthOrArraySize = description.MipLevels = 1;
			description.SampleDesc = { 1, 0 };
			description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			auto samples = std::make_shared<DX12Resource>();
			if (!recording.readback.initialize(device, fence, bytes)
				|| !samples->initialize(device, { .description = description }))
				return false;
			recording.samples = std::move(samples);
			return true;
		}

		std::vector<Coordinate> makeCoordinates(const TerrainNoiseSettings& settings, const std::uint32_t octaves)
		{
			std::vector<Coordinate> coordinates;
			coordinates.reserve(static_cast<std::size_t>(settings.width + settings.height) * octaves);
			const auto appendAxis = [&](const std::uint32_t count, const float offset)
				{
					const std::size_t start = coordinates.size();
					coordinates.resize(start + static_cast<std::size_t>(count) * octaves);
					for (std::uint32_t sample = 0; sample < count; ++sample)
					{
						double value = static_cast<double>(sample) / (count - 1) * settings.frequency + offset;
						for (std::uint32_t octave = 0; octave < octaves; ++octave)
						{
							const double cell = std::floor(value);
							const auto bits = static_cast<std::uint64_t>(static_cast<std::int64_t>(cell));
							coordinates[start + static_cast<std::size_t>(octave) * count + sample] = {
								static_cast<std::uint32_t>(bits), static_cast<std::uint32_t>(bits >> 32),
								static_cast<float>(value - cell) };
							value *= settings.lacunarity;
						}
					}
				};
			appendAxis(settings.width, settings.offsetX);
			appendAxis(settings.height, settings.offsetZ);
			return coordinates;
		}
	}

	TerrainGpuNoise& TerrainGpuNoise::instance()
	{
		static TerrainGpuNoise backend;
		return backend;
	}

	bool TerrainGpuNoise::initialize(ID3D12Device& device)
	{
		if (!shutdown())
			return false;
		const std::scoped_lock lock(m_mutex);
		m_initialized.store(true, std::memory_order_release);
		m_device = &device;
		DX12Shader shader;
		DX12Shader flatShader;
		std::array<D3D12_ROOT_PARAMETER, 3> parameters{};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters[0].Constants = { 0, 0, sizeof(Recipe) / sizeof(std::uint32_t) };
		parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		parameters[1].Descriptor.ShaderRegister = 0;
		parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		parameters[2].Descriptor.ShaderRegister = 0;
		if (!shader.load({ "Assets\\Shaders\\Compiled\\TerrainNoise_csMain_cs.cso" })
			|| !m_pipeline.initialize(device, shader, parameters)
			|| !flatShader.load({ "Assets\\Shaders\\Compiled\\TerrainNoise_csFlat_cs.cso" })
			|| !m_flatPipeline.initialize(device, flatShader, parameters)
			|| !m_queue.initialize(device, DX12CommandQueueType::COMPUTE)
			|| !m_fence.initialize(device) || !m_commands.initialize(device, DX12CommandQueueType::COMPUTE))
		{
			LOG_ERROR("[TerrainGpuNoise] Cannot initialize compute pipeline/queue.");
			return false;
		}
		m_profilingAvailable = m_profiler.initialize(device, *m_queue.get(), m_fence);
		if (!m_profilingAvailable)
			LOG_WARNING("[TerrainGpuNoise] GPU timestamp measurements are unavailable.");
		m_available.store(true, std::memory_order_release);
		return true;
	}

	bool TerrainGpuNoise::drain()
	{
		if (!m_submitted)
			return true;
		if (m_pendingFence == 0)
			m_pendingFence = m_fence.signal(*m_queue.get());
		if (m_pendingFence == 0 || !m_fence.waitOnCpu(m_pendingFence))
		{
			LOG_CRITICAL("[TerrainGpuNoise] Cannot retire submitted compute work; resources retained.");
			return false;
		}
		m_submitted = false;
		m_pendingFence = 0;
		return true;
	}

	bool TerrainGpuNoise::shutdown()
	{
		m_available.store(false, std::memory_order_release);
		const std::scoped_lock lock(m_mutex);
		if (!drain() || !m_profiler.finalize() || !m_readback.finalize() || !m_coordinates.finalize())
			return false;
		m_profilingAvailable = false;
		m_output.reset();
		m_commands.finalize();
		m_flatPipeline.finalize();
		m_pipeline.finalize();
		m_fence.finalize();
		m_queue.finalize();
		m_device.Reset();
		m_initialized.store(false, std::memory_order_release);
		return true;
	}

	bool TerrainGpuNoise::generate(const TerrainNoiseSettings& settings, Heightmap& destination, const std::atomic<bool>* cancelled,
		std::atomic<TerrainGenerationStage>* stage, TerrainGpuMetrics* metrics,
		const TerrainMeshSettings* mesh, std::shared_ptr<const TerrainGpuHeightData>* gpuDestination)
	{
		if (!validateTerrainNoiseSettings(settings) || (mesh && !validateTerrainMeshSettings(*mesh)))
			return false;
		if (gpuDestination && !mesh)
		{
			LOG_ERROR("[TerrainGpuNoise] GPU mesh samples require terrain mesh settings.");
			return false;
		}
		const auto stopped = [&] { return cancelled && cancelled->load(std::memory_order_acquire); };
		if (stopped())
			return false;
		const std::scoped_lock lock(m_mutex);
		if (!isAvailable())
		{
			LOG_ERROR("[TerrainGpuNoise] GPU backend is unavailable; initialize the renderer before requesting GPU noise.");
			return false;
		}
		if (!drain())
			return false;
		const std::uint32_t octaves = settings.mode == TerrainNoiseMode::Perlin ? 1 : settings.octaves;
		const auto coordinates = makeCoordinates(settings, octaves);
		const auto bytes = static_cast<std::uint64_t>(settings.width) * settings.height * sizeof(Sample);
		D3D12_RESOURCE_DESC description{};
		description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		description.Width = bytes;
		description.Height = 1;
		description.DepthOrArraySize = description.MipLevels = 1;
		description.SampleDesc = { 1, 0 };
		description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		std::vector<Sample> samples(static_cast<std::size_t>(settings.width) * settings.height);
		m_output = std::make_shared<DX12Resource>();
		if (!m_coordinates.initialize(*m_device.Get(), m_fence, coordinates.size() * sizeof(Coordinate))
			|| !m_coordinates.write(std::as_bytes(std::span(coordinates)))
			|| !m_readback.initialize(*m_device.Get(), m_fence, bytes)
			|| !m_output->initialize(*m_device.Get(), { .description = description })
			|| !m_commands.begin(m_fence) || !m_pipeline.bind(m_commands)
			|| !m_output->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		const Recipe recipe{ settings.width, settings.height, octaves, settings.seed, settings.persistence,
			mesh ? mesh->heightScale : 0.0f, mesh ? mesh->heightOffset : 0.0f };
		auto* list = m_commands.getForRecording();
		list->SetComputeRoot32BitConstants(0, sizeof(Recipe) / sizeof(std::uint32_t), &recipe, 0);
		list->SetComputeRootShaderResourceView(1, m_coordinates.getGpuVirtualAddress());
		list->SetComputeRootUnorderedAccessView(2, m_output->get()->GetGPUVirtualAddress());
		TerrainGpuTimestamp timestamp;
		if (!timestamp.begin(metrics && m_profilingAvailable ? &m_profiler : nullptr, m_commands))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			return false;
		}
		list->Dispatch((settings.width + 7) / 8, (settings.height + 7) / 8, 1);
		if (!timestamp.end(m_commands))
		{
			if (!m_commands.close())
				m_available.store(false, std::memory_order_release);
			return false;
		}
		if (!m_output->transition(m_commands, D3D12_RESOURCE_STATE_COPY_SOURCE))
			return false;
		list->CopyBufferRegion(m_readback.get(), 0, m_output->get(), 0, bytes);
		if (!m_output->transition(m_commands, D3D12_RESOURCE_STATE_COMMON))
			return false;
		if (!m_commands.close())
			return false;
		if (stopped())
			return false;
		ID3D12CommandList* lists[]{ m_commands.getForExecution() };
		if (!m_queue.execute(lists))
			return false;
		m_submitted = true;
		const auto readbackStart = std::chrono::steady_clock::now();
		if (stage)
			stage->store(TerrainGenerationStage::GpuReadback, std::memory_order_relaxed);
		m_pendingFence = m_fence.signal(*m_queue.get());
		if (m_pendingFence == 0 || !m_commands.markSubmitted(m_pendingFence)
			|| !m_coordinates.markUsed(m_pendingFence) || !m_readback.markPending(m_pendingFence)
			|| !timestamp.submit(m_pendingFence)
			|| !drain())
		{
			m_available.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainGpuNoise] Compute submission/readback synchronization failed.");
			return false;
		}
		const auto readbackWait = std::chrono::steady_clock::now() - readbackStart;
		if (metrics && !timestamp.collect(metrics->noiseMilliseconds))
		{
			m_available.store(false, std::memory_order_release);
			LOG_ERROR("[TerrainGpuNoise] Cannot collect compute timestamps.");
			return false;
		}
		const auto copyStart = std::chrono::steady_clock::now();
		if (stopped() || !m_readback.read(std::as_writable_bytes(std::span(samples))) || stopped())
			return false;
		if (metrics)
		{
			metrics->milliseconds += std::chrono::duration<double, std::milli>(
				readbackWait + (std::chrono::steady_clock::now() - copyStart)).count();
			metrics->bytes += bytes;
			++metrics->count;
		}
		std::vector<float> heights;
		heights.reserve(samples.size());
		bool matches = true;
		for (const auto& sample : samples)
		{
			heights.push_back(sample.height);
			if (mesh && sample.y != mesh->heightOffset + sample.height * mesh->heightScale)
				matches = false;
		}
		if (!destination.assign(settings.width, settings.height, heights))
			return false;
		if (gpuDestination)
		{
			if (matches)
				*gpuDestination = std::make_shared<TerrainGpuHeightData>(
					m_output, settings.width, settings.height, mesh->heightScale, mesh->heightOffset, std::move(heights));
			else
			{
				LOG_WARNING("[TerrainGpuNoise] GPU height transform differs from CPU; using CPU-prepared mesh samples.");
				gpuDestination->reset();
			}
		}
		return true;
	}

	bool TerrainGpuNoise::record(const TerrainNoiseSettings& settings, const TerrainMeshSettings& mesh,
		ID3D12Device& device, const DX12Fence& fence, DX12CommandList& commands, TerrainGpuNoiseRecording& recording)
	{
		if (!validateTerrainNoiseSettings(settings) || !validateTerrainMeshSettings(mesh))
			return false;
		const std::scoped_lock lock(m_mutex);
		if (!isAvailable() || m_device.Get() != &device || commands.getForRecording() == nullptr)
		{
			LOG_ERROR("[TerrainGpuNoise] Cannot record noise on an unavailable backend, device, or command list.");
			return false;
		}
		const std::uint32_t octaves = settings.mode == TerrainNoiseMode::Perlin ? 1 : settings.octaves;
		const auto coordinates = makeCoordinates(settings, octaves);
		if (!recording.coordinates.initialize(device, fence, coordinates.size() * sizeof(Coordinate))
			|| !recording.coordinates.write(std::as_bytes(std::span(coordinates)))
			|| !prepareRecordedSamples(device, fence, settings.width, settings.height, recording)
			|| !m_pipeline.bind(commands)
			|| !recording.samples->transition(commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		const Recipe recipe{ settings.width, settings.height, octaves, settings.seed, settings.persistence,
			mesh.heightScale, mesh.heightOffset };
		auto* list = commands.getForRecording();
		list->SetComputeRoot32BitConstants(0, sizeof(Recipe) / sizeof(std::uint32_t), &recipe, 0);
		list->SetComputeRootShaderResourceView(1, recording.coordinates.getGpuVirtualAddress());
		list->SetComputeRootUnorderedAccessView(2, recording.samples->get()->GetGPUVirtualAddress());
		list->Dispatch((settings.width + 7) / 8, (settings.height + 7) / 8, 1);
		return recording.samples->transition(commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}

	bool TerrainGpuNoise::recordFlat(const std::uint32_t width, const std::uint32_t height, const float value,
		const TerrainMeshSettings& mesh, ID3D12Device& device, const DX12Fence& fence,
		DX12CommandList& commands, TerrainGpuNoiseRecording& recording)
	{
		if (width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| !std::isfinite(value) || value < 0.0f || value > 1.0f || !validateTerrainMeshSettings(mesh))
		{
			LOG_ERROR("[TerrainGpuNoise] Invalid flat height grid.");
			return false;
		}
		const std::scoped_lock lock(m_mutex);
		if (!isAvailable() || m_device.Get() != &device || commands.getForRecording() == nullptr)
		{
			LOG_ERROR("[TerrainGpuNoise] Cannot record flat heights on an unavailable backend, device, or command list.");
			return false;
		}
		if (!recording.coordinates.finalize() || !prepareRecordedSamples(device, fence, width, height, recording)
			|| !m_flatPipeline.bind(commands)
			|| !recording.samples->transition(commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		const Recipe recipe{ width, height, 0, std::bit_cast<std::uint32_t>(value), 0.0f,
			mesh.heightScale, mesh.heightOffset };
		auto* list = commands.getForRecording();
		list->SetComputeRoot32BitConstants(0, sizeof(Recipe) / sizeof(std::uint32_t), &recipe, 0);
		list->SetComputeRootUnorderedAccessView(2, recording.samples->get()->GetGPUVirtualAddress());
		list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		return recording.samples->transition(commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}
}