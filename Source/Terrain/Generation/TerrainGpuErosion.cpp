#include "Pch.h"
#include "Terrain\Generation\TerrainGpuMesh.h"
#include "Terrain\Generation\TerrainErosion.h"
#include "Graphics\Shader\Shader.h"
#include "Core\Logging\Logger.h"

namespace Engine
{
	namespace
	{
		struct ErosionRecipe
		{
			std::uint32_t width, height, droplets, seed, lifetime, radius, step, groups;
			float inertia, capacity, minimumSlope, depositRate, erosionRate, evaporation, gravity, initialWater;
			float initialSpeed, heightScale, heightOffset;
			std::uint32_t padding = 0;
		};
		static_assert(sizeof(ErosionRecipe) == 80);

		enum class ErosionPass : std::size_t { Clear, Rain, Initialize, Flux, Exchange, Transport, Finish, Reduce, Validate };
	}

	bool TerrainGpuMesh::initializeErosion(ID3D12Device& device)
	{
		std::array<D3D12_ROOT_PARAMETER, 14> parameters{};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters[0].Constants = { 0, 0, sizeof(ErosionRecipe) / sizeof(std::uint32_t) };
		for (std::uint32_t index = 0; index < 5; ++index)
		{
			parameters[index + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			parameters[index + 1].Descriptor.ShaderRegister = index;
		}
		for (std::uint32_t index = 0; index < 8; ++index)
		{
			parameters[index + 6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			parameters[index + 6].Descriptor.ShaderRegister = index;
		}
		const std::array entries{ "csClear", "csRain", "csInit", "csFlux", "csExchange",
			"csTransport", "csFinish", "csReduce", "csValidate" };
		for (std::size_t index = 0; index < entries.size(); ++index)
		{
			DX12Shader shader;
			if (!shader.load({ std::format("Assets\\Shaders\\Compiled\\TerrainErosion_{}_cs.cso", entries[index]) })
				|| !m_erosionPipelines[index].initialize(device, shader, parameters))
			{
				LOG_ERROR("[TerrainErosion] Cannot initialize the GPU grid erosion pipelines.");
				return false;
			}
		}
		return true;
	}

	bool TerrainGpuMesh::recordErosion(ID3D12Resource& source, const std::uint32_t width, const std::uint32_t height,
		const TerrainMeshSettings& mesh, const TerrainErosionSettings& settings, const std::atomic<bool>* cancelled)
	{
		const auto count = static_cast<std::uint64_t>(width) * height;
		const auto groups = static_cast<std::uint32_t>((count + 255) / 256);
		const auto allocate = [&](auto& resource, const std::uint64_t bytes)
		{
			D3D12_RESOURCE_DESC description{};
			description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			description.Width = bytes;
			description.Height = 1;
			description.DepthOrArraySize = description.MipLevels = 1;
			description.SampleDesc = { 1, 0 };
			description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			auto created = std::make_unique<DX12Resource>();
			if (!created->initialize(*m_device.Get(), { .description = description }))
				return false;
			resource = std::move(created);
			return true;
		};
		auto& rain = m_erosionScratch[0];
		auto& cells = m_erosionScratch[1];
		auto& working = m_erosionScratch[2];
		auto& flux0 = m_erosionScratch[3];
		auto& flux1 = m_erosionScratch[4];
		auto& budgets = m_erosionScratch[5];
		if (!allocate(rain, count * sizeof(std::uint32_t)) || !allocate(cells, count * 32)
			|| !allocate(working, count * 32) || !allocate(flux0, count * 16) || !allocate(flux1, count * 16)
			|| !allocate(budgets, groups * sizeof(TerrainGpuErosionBudget)) || !allocate(m_erosionOutput, count * 8)
			|| !allocate(m_erosionBudget, sizeof(TerrainGpuErosionBudget)) || !allocate(m_erosionStatus, sizeof(std::uint32_t)))
			return false;
		ErosionRecipe recipe{ width, height, settings.droplets, settings.seed, settings.maxLifetime, settings.radius, 0, groups,
			settings.inertia, settings.capacity, settings.minSlope, settings.depositRate, settings.erosionRate,
			settings.evaporation, settings.gravity, settings.initialWater, settings.initialSpeed, mesh.heightScale, mesh.heightOffset };
		auto* const native = m_commands.getForRecording();
		const auto bind = [&](const ErosionPass pass, DX12Resource& inputCells, DX12Resource& inputFlux,
			DX12Resource& outputCells, DX12Resource& outputFlux)
		{
			if (!m_erosionPipelines[static_cast<std::size_t>(pass)].bind(m_commands))
				return false;
			native->SetComputeRoot32BitConstants(0, sizeof(recipe) / sizeof(std::uint32_t), &recipe, 0);
			const std::array inputs{ &source, inputCells.get(), inputFlux.get(), budgets->get(), m_erosionStatus->get() };
			for (std::uint32_t index = 0; index < inputs.size(); ++index)
				native->SetComputeRootShaderResourceView(index + 1, inputs[index]->GetGPUVirtualAddress());
			const std::array outputs{ rain->get(), outputCells.get(), outputFlux.get(), m_erosionOutput->get(),
				budgets->get(), m_erosionBudget->get(), m_erosionStatus->get(), m_erosionStatus->get() };
			for (std::uint32_t index = 0; index < outputs.size(); ++index)
				native->SetComputeRootUnorderedAccessView(index + 6, outputs[index]->GetGPUVirtualAddress());
			return true;
		};
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		if (!rain->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !m_erosionStatus->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !bind(ErosionPass::Clear, *cells, *flux0, *cells, *flux0))
			return false;
		native->Dispatch(static_cast<UINT>((count + 63) / 64), 1, 1);
		native->ResourceBarrier(1, &barrier);
		if (!bind(ErosionPass::Rain, *cells, *flux0, *cells, *flux0))
			return false;
		native->Dispatch((settings.droplets + 63) / 64, 1, 1);
		native->ResourceBarrier(1, &barrier);
		if (!cells->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !flux0->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !bind(ErosionPass::Initialize, *cells, *flux0, *cells, *flux0))
			return false;
		native->Dispatch(static_cast<UINT>((count + 63) / 64), 1, 1);
		if (!cells->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !flux0->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
			return false;
		for (std::uint32_t step = 0; step < settings.maxLifetime; ++step)
		{
			if (cancelled && cancelled->load(std::memory_order_acquire))
				return false;
			recipe.step = step;
			auto& previousFlux = step % 2 == 0 ? *flux0 : *flux1;
			auto& nextFlux = step % 2 == 0 ? *flux1 : *flux0;
			if (!nextFlux.transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				|| !bind(ErosionPass::Flux, *cells, previousFlux, *working, nextFlux))
				return false;
			native->Dispatch(static_cast<UINT>((count + 63) / 64), 1, 1);
			if (!nextFlux.transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
				|| !working->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				|| !bind(ErosionPass::Exchange, *cells, nextFlux, *working, nextFlux))
				return false;
			native->Dispatch(static_cast<UINT>((count + 63) / 64), 1, 1);
			if (!working->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
				|| !cells->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				|| !bind(ErosionPass::Transport, *working, nextFlux, *cells, nextFlux))
				return false;
			native->Dispatch(static_cast<UINT>((count + 63) / 64), 1, 1);
			if (!cells->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
				return false;
		}
		if (!m_erosionOutput->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !budgets->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !bind(ErosionPass::Finish, *cells, *flux0, *working, *flux1))
			return false;
		native->Dispatch(groups, 1, 1);
		if (!m_erosionOutput->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !budgets->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !m_erosionBudget->transition(m_commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !bind(ErosionPass::Reduce, *cells, *flux0, *working, *flux1))
			return false;
		native->Dispatch(1, 1, 1);
		return m_erosionBudget->transition(m_commands, D3D12_RESOURCE_STATE_COMMON)
			&& m_erosionStatus->transition(m_commands, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}

	bool TerrainGpuMesh::recordErosionValidation()
	{
		if (!m_erosionStatus || !m_erosionPipelines[static_cast<std::size_t>(ErosionPass::Validate)].bind(m_commands))
		{
			LOG_ERROR("[TerrainErosion] Missing GPU erosion validation state.");
			return false;
		}
		auto* const native = m_commands.getForRecording();
		native->SetComputeRootShaderResourceView(5, m_erosionStatus->get()->GetGPUVirtualAddress());
		native->SetComputeRootUnorderedAccessView(13, m_topologyStatus.get()->GetGPUVirtualAddress());
		native->Dispatch(1, 1, 1);
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		barrier.UAV.pResource = m_topologyStatus.get();
		native->ResourceBarrier(1, &barrier);
		return true;
	}
}
