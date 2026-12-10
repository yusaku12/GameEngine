#include "Pch.h"
#include "Graphics\DirectX12\Culling\TerrainLodSelection.h"
#include "Graphics\Renderer\RenderItem.h"
#include "Graphics\DirectX12\Command\Fence.h"
#include "Graphics\DirectX12\Command\Command.h"
#include "Graphics\Shader\Shader.h"
#include "Core\Logging\Logger.h"

namespace Engine
{
	bool DX12TerrainLodSelection::record(DX12CommandList& commands, ID3D12Device& device, const DX12Fence& fence,
		const std::span<const RenderItem> items, const Vector3& camera)
	{
		if ((m_recorded && !m_pending) || (m_pending && (!m_fence || !m_fence->isComplete(m_pending)))
			|| (m_fence && m_fence != &fence))
		{
			LOG_ERROR("[TerrainLod] Frame selection resources are still in use.");
			return false;
		}
		m_pending = 0;
		m_recorded = false;
		m_candidates.clear();
		m_itemIndices.assign(items.size(), UINT32_MAX);
		for (std::size_t i = 0; i < items.size(); ++i)
		{
			const auto& item = items[i];
			if (!item.terrainLod)
				continue;
			if (!item.terrainLodSettings || !validateTerrainLodSettings(*item.terrainLodSettings)
				|| item.terrainLod->levelCount == 0 || item.terrainLod->levelCount > 5 || item.baseVertex != 0
				|| !std::isfinite(camera.x) || !std::isfinite(camera.y) || !std::isfinite(camera.z))
			{
				LOG_ERROR("[TerrainLod] Invalid GPU selection inputs.");
				return false;
			}
			m_itemIndices[i] = static_cast<std::uint32_t>(m_candidates.size());
			const auto& settings = *item.terrainLodSettings;
			const auto levels = isShadowPass(item.pass) || !settings.enabled ? 1u
				: std::min(item.terrainLod->levelCount, settings.maxLevel + 1);
			m_candidates.push_back({ Vector3(item.worldBounds.Center), levels,
				Vector3(item.worldBounds.Extents), settings.distance, item.terrainLod->levels });
		}
		if (m_candidates.empty())
			return true;
		if (m_candidates.size() > 64u * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
		{
			LOG_ERROR("[TerrainLod] Terrain draw count exceeds the compute dispatch limit.");
			return false;
		}
		if (!m_signature)
		{
			DX12Shader shader;
			std::array<D3D12_ROOT_PARAMETER, 3> parameters{};
			parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			parameters[0].Constants = { 0, 0, 4 };
			parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			D3D12_INDIRECT_ARGUMENT_DESC argument{};
			argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
			const D3D12_COMMAND_SIGNATURE_DESC description{ sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 1, &argument, 0 };
			if (!shader.load({ "Assets\\Shaders\\Compiled\\TerrainLod_csMain_cs.cso" })
				|| !m_pipeline.initialize(device, shader, parameters))
				return false;
			const auto result = device.CreateCommandSignature(&description, nullptr, IID_PPV_ARGS(&m_signature));
			if (FAILED(result))
			{
				LOG_ERROR("[TerrainLod] Cannot create indirect signature (HRESULT: 0x{:08X}).", static_cast<unsigned long>(result));
				return false;
			}
		}
		if (m_candidates.size() > m_capacity)
		{
			m_capacity = 0;
			const auto bytes = static_cast<std::uint64_t>(m_candidates.size()) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
			D3D12_RESOURCE_DESC description{};
			description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			description.Width = bytes;
			description.Height = 1;
			description.DepthOrArraySize = 1;
			description.MipLevels = 1;
			description.SampleDesc = { 1, 0 };
			description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			if (!m_input.initialize(device, fence, m_candidates.size() * sizeof(Candidate))
				|| !m_output.initialize(device, { .description = description }))
				return false;
			m_capacity = static_cast<std::uint32_t>(m_candidates.size());
		}
		if (!m_input.write(std::as_bytes(std::span(m_candidates))) || !m_pipeline.bind(commands)
			|| !m_output.transition(commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		struct View { Vector3 camera; std::uint32_t count; };
		const View view{ camera, static_cast<std::uint32_t>(m_candidates.size()) };
		auto* native = commands.getForRecording();
		native->SetComputeRoot32BitConstants(0, 4, &view, 0);
		native->SetComputeRootShaderResourceView(1, m_input.getGpuVirtualAddress());
		native->SetComputeRootUnorderedAccessView(2, m_output.get()->GetGPUVirtualAddress());
		native->Dispatch((view.count + 63) / 64, 1, 1);
		if (!m_output.transition(commands, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
			return false;
		m_fence = &fence;
		m_recorded = true;
		return true;
	}

	std::uint32_t DX12TerrainLodSelection::commandIndex(const std::size_t itemIndex) const noexcept
	{
		return itemIndex < m_itemIndices.size() ? m_itemIndices[itemIndex] : UINT32_MAX;
	}

	bool DX12TerrainLodSelection::execute(ID3D12GraphicsCommandList& commands, const std::size_t itemIndex) const noexcept
	{
		const auto index = commandIndex(itemIndex);
		if (index == UINT32_MAX)
			return false;
		commands.ExecuteIndirect(m_signature.Get(), 1, m_output.get(),
			static_cast<std::uint64_t>(index) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), nullptr, 0);
		return true;
	}

	bool DX12TerrainLodSelection::matches(const std::uint32_t command, const std::uint32_t start,
		const std::uint32_t count) const noexcept
	{
		if (command >= m_candidates.size())
			return false;
		const auto& candidate = m_candidates[command];
		return std::ranges::any_of(std::span(candidate.levels).first(candidate.levelCount),
			[&](const auto range) { return range.start == start && range.count == count; });
	}

	bool DX12TerrainLodSelection::markSubmitted(const std::uint64_t fence)
	{
		if (!m_recorded)
			return true;
		if (m_pending || !m_input.markUsed(fence))
		{
			LOG_ERROR("[TerrainLod] Cannot mark selection inputs as submitted.");
			return false;
		}
		m_pending = fence;
		return true;
	}

	bool DX12TerrainLodSelection::finalize()
	{
		if (!m_input.finalize())
			return false;
		m_output.finalize();
		m_pipeline.finalize();
		m_signature.Reset();
		m_candidates.clear();
		m_itemIndices.clear();
		m_fence = nullptr;
		m_pending = 0;
		m_capacity = 0;
		m_recorded = false;
		return true;
	}
}
