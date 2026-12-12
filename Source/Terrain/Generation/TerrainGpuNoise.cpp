#include "Pch.h"
#include "Terrain\Generation\TerrainGpuNoise.h"
#include "Terrain\Data\Heightmap.h"
#include "Terrain\Geometry\TerrainMeshBuilder.h"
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

		bool prepareRecordedSamples(ID3D12Device& device,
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
			if (!samples->initialize(device, { .description = description }))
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
			|| !m_flatPipeline.initialize(device, flatShader, parameters))
		{
			LOG_ERROR("[TerrainGpuNoise] Cannot initialize compute pipelines.");
			return false;
		}
		m_available.store(true, std::memory_order_release);
		return true;
	}

	bool TerrainGpuNoise::shutdown()
	{
		m_available.store(false, std::memory_order_release);
		const std::scoped_lock lock(m_mutex);
		m_flatPipeline.finalize();
		m_pipeline.finalize();
		m_device.Reset();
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
			|| !prepareRecordedSamples(device, settings.width, settings.height, recording)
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
		const TerrainMeshSettings& mesh, ID3D12Device& device,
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
		if (!recording.coordinates.finalize() || !prepareRecordedSamples(device, width, height, recording)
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