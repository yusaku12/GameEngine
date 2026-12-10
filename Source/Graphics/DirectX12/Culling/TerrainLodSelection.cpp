#include "Pch.h"
#include "Graphics\DirectX12\Culling\TerrainLodSelection.h"
#include "Graphics\DirectX12\Culling\GpuOcclusionCulling.h"
#include "Graphics\Renderer\RenderItem.h"
#include "Graphics\Lighting\CascadedShadow.h"
#include "Terrain\Generation\TerrainGpuMesh.h"
#include "Graphics\Shader\Shader.h"
#include "Core\Logging\Logger.h"

namespace Engine
{
	namespace
	{
		D3D12_RESOURCE_DESC drawBuffer(const std::uint64_t bytes)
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

		void counterBarrier(ID3D12GraphicsCommandList& commands, ID3D12Resource& resource)
		{
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			barrier.UAV.pResource = &resource;
			commands.ResourceBarrier(1, &barrier);
		}
	}

	bool DX12TerrainLodSelection::initialize(ID3D12Device& device)
	{
		if (m_signature)
			return true;
		DX12Shader shader, reset, occlusion;
		DX12ComputePipeline selectionPipeline, resetPipeline, occlusionPipeline;
		std::array<D3D12_ROOT_PARAMETER, 6> parameters{};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters[0].Constants = { 0, 0, 1 };
		for (std::uint32_t index = 0; index < 2; ++index)
		{
			parameters[index + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			parameters[index + 1].Descriptor.ShaderRegister = index;
			parameters[index + 3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			parameters[index + 3].Descriptor.ShaderRegister = index;
		}
		parameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters[5].Constants = { 1, 0, 24 };
		D3D12_INDIRECT_ARGUMENT_DESC argument{};
		argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
		const D3D12_COMMAND_SIGNATURE_DESC description{ sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 1, &argument, 0 };
		if (!shader.load({ "Assets\\Shaders\\Compiled\\TerrainLod_csMain_cs.cso" })
			|| !reset.load({ "Assets\\Shaders\\Compiled\\TerrainLod_csReset_cs.cso" })
			|| !occlusion.load({ "Assets\\Shaders\\Compiled\\TerrainLod_csOcclusion_cs.cso" })
			|| !selectionPipeline.initialize(device, shader, parameters)
			|| !resetPipeline.initialize(device, reset, parameters)
			|| !occlusionPipeline.initialize(device, occlusion, parameters, {}, true))
			return false;
		Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
		const auto result = device.CreateCommandSignature(&description, nullptr, IID_PPV_ARGS(&signature));
		if (FAILED(result))
		{
			LOG_ERROR("[TerrainDraw] Cannot create indirect signature (HRESULT: 0x{:08X}).", static_cast<unsigned long>(result));
			return false;
		}
		m_pipeline.swap(selectionPipeline);
		m_resetPipeline.swap(resetPipeline);
		m_occlusionPipeline.swap(occlusionPipeline);
		m_signature = std::move(signature);
		return true;
	}

	bool DX12TerrainLodSelection::record(DX12CommandList& commands, ID3D12Device& device, const DX12Fence& fence,
		const std::span<const RenderItem> items, const Vector3& camera, const CameraFrustum* cameraFrustum,
		const std::span<const CameraFrustum> shadowFrusta)
	{
		if ((m_recorded && !m_pending) || (m_pending && (!m_fence || !m_fence->isComplete(m_pending)))
			|| (m_fence && m_fence != &fence))
		{
			LOG_ERROR("[TerrainDraw] Frame resources are still in use or the completion fence changed.");
			return false;
		}
		m_pending = 0;
		m_recorded = m_occlusionRecorded = false;
		m_views.clear();
		m_batches.clear();
		m_itemIndices.assign(items.size(), UINT32_MAX);
		std::uint64_t bytes = 0;
		for (std::size_t i = 0; i < items.size(); ++i)
		{
			const auto& item = items[i];
			if (!item.terrainGpuMesh)
				continue;
			const auto& terrain = *item.terrainGpuMesh;
			if (!item.terrainLodSettings || !validateTerrainLodSettings(*item.terrainLodSettings)
				|| !terrain.chunkMetadataResource || !terrain.chunkMetadataResource->get()
				|| terrain.chunkIndexBufferViews.empty()
				|| terrain.chunkIndexBufferViews.size() > 64u * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION
				|| terrain.chunkMetadataResource->getDescription().Width
					!= terrain.chunkIndexBufferViews.size() * TerrainGpuMeshData::CHUNK_METADATA_STRIDE
				|| item.baseVertex != 0 || item.pass == RenderPassType::Transparent
				|| !std::isfinite(camera.x) || !std::isfinite(camera.y) || !std::isfinite(camera.z)
				|| (!shadowFrusta.empty() && shadowFrusta.size() != SHADOW_CASCADE_COUNT))
			{
				LOG_ERROR("[TerrainDraw] Invalid GPU topology, material or view inputs.");
				return false;
			}
			const auto& settings = *item.terrainLodSettings;
			View view{};
			view.world = item.worldMatrix;
			view.camera = camera;
			view.distance = settings.distance;
			view.chunkCount = static_cast<std::uint32_t>(terrain.chunkIndexBufferViews.size());
			view.maxLevel = settings.maxLevel;
			view.lodEnabled = settings.enabled ? 1u : 0u;
			view.shadow = isShadowPass(item.pass) ? 1u : 0u;
			const auto* frustum = view.shadow && !shadowFrusta.empty()
				? &shadowFrusta[shadowCascadeIndex(item.pass)] : (view.shadow ? nullptr : cameraFrustum);
			if (frustum && frustum->valid)
			{
				view.canCull = 1;
				for (std::size_t plane = 0; plane < view.planes.size(); ++plane)
				{
					const auto& equation = frustum->planes[plane];
					view.planes[plane] = Vector4(static_cast<float>(equation[0]), static_cast<float>(equation[1]),
						static_cast<float>(equation[2]), static_cast<float>(equation[3]));
				}
			}
			m_itemIndices[i] = static_cast<std::uint32_t>(m_batches.size());
			const DrawRange range{ bytes, m_batches.size() * 16u, view.chunkCount };
			m_batches.push_back({ &terrain, range, item.pass == RenderPassType::Opaque || item.pass == RenderPassType::AlphaTest });
			m_views.push_back(view);
			bytes += (static_cast<std::uint64_t>(view.chunkCount) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) + 15) & ~std::uint64_t{ 15 };
		}
		if (m_batches.empty())
			return true;
		if (m_batches.size() > 64u * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
		{
			LOG_ERROR("[TerrainDraw] Terrain batch count exceeds the dispatch limit.");
			return false;
		}
		if (!initialize(device))
			return false;
		const auto viewBytes = m_views.size() * sizeof(View), counterBytes = m_batches.size() * 16u;
		if ((!m_input.get() || m_input.getSize() < viewBytes) && !m_input.initialize(device, fence, viewBytes))
			return false;
		if ((!m_output.get() || m_output.getDescription().Width < bytes)
			&& !m_output.initialize(device, { .description = drawBuffer(bytes) }))
			return false;
		if ((!m_counts.get() || m_counts.getDescription().Width < counterBytes)
			&& !m_counts.initialize(device, { .description = drawBuffer(counterBytes) }))
			return false;
		if (!m_input.write(std::as_bytes(std::span(m_views)))
			|| !m_output.transition(commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !m_counts.transition(commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !m_resetPipeline.bind(commands))
			return false;
		auto& native = *commands.getForRecording();
		native.SetComputeRoot32BitConstant(0, static_cast<UINT>(m_batches.size()), 0);
		native.SetComputeRootUnorderedAccessView(4, m_counts.get()->GetGPUVirtualAddress());
		native.Dispatch((static_cast<UINT>(m_batches.size()) + 63) / 64, 1, 1);
		counterBarrier(native, *m_counts.get());
		if (!m_pipeline.bind(commands))
			return false;
		for (std::size_t batch = 0; batch < m_batches.size(); ++batch)
		{
			bindBatch(native, batch);
			native.Dispatch((m_views[batch].chunkCount + 63) / 64, 1, 1);
		}
		if (!m_output.transition(commands, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)
			|| !m_counts.transition(commands, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT))
			return false;
		m_fence = &fence;
		m_recorded = true;
		return true;
	}

	void DX12TerrainLodSelection::bindBatch(ID3D12GraphicsCommandList& commands, const std::size_t batch) const
	{
		const auto& entry = m_batches[batch];
		commands.SetComputeRootShaderResourceView(1, entry.terrain->chunkMetadataResource->get()->GetGPUVirtualAddress());
		commands.SetComputeRootShaderResourceView(2, m_input.getGpuVirtualAddress() + batch * sizeof(View));
		commands.SetComputeRootUnorderedAccessView(3, m_output.get()->GetGPUVirtualAddress() + entry.range.argumentOffset);
		commands.SetComputeRootUnorderedAccessView(4, m_counts.get()->GetGPUVirtualAddress() + entry.range.countOffset);
	}

	bool DX12TerrainLodSelection::recordOcclusion(DX12CommandList& commands, const GpuOcclusionHierarchy& hierarchy,
		const Matrix& viewProjection, const D3D12_VIEWPORT& viewport)
	{
		if (m_batches.empty())
			return true;
		if (!m_recorded || m_occlusionRecorded || m_pending || !hierarchy.width || !hierarchy.height || !hierarchy.mipCount)
		{
			LOG_ERROR("[TerrainDraw] Invalid same-frame Hi-Z state.");
			return false;
		}
		if (!m_output.transition(commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !m_counts.transition(commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) || !m_resetPipeline.bind(commands))
			return false;
		auto& native = *commands.getForRecording();
		native.SetComputeRoot32BitConstant(0, 1, 0);
		for (const auto& batch : m_batches)
			if (batch.color)
			{
				native.SetComputeRootUnorderedAccessView(4, m_counts.get()->GetGPUVirtualAddress() + batch.range.countOffset);
				native.Dispatch(1, 1, 1);
			}
		counterBarrier(native, *m_counts.get());
		if (!m_occlusionPipeline.bind(commands))
			return false;
		struct HiZ
		{
			Matrix viewProjection;
			Vector4 viewport;
			std::uint32_t width, height, mips, descriptor;
		};
		static_assert(sizeof(HiZ) == 24 * sizeof(std::uint32_t));
		const HiZ parameters{ viewProjection, Vector4(viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height),
			hierarchy.width, hierarchy.height, hierarchy.mipCount, hierarchy.descriptorIndex };
		native.SetComputeRoot32BitConstants(5, 24, &parameters, 0);
		for (std::size_t batch = 0; batch < m_batches.size(); ++batch)
			if (m_batches[batch].color)
			{
				bindBatch(native, batch);
				native.Dispatch((m_views[batch].chunkCount + 63) / 64, 1, 1);
			}
		if (!m_output.transition(commands, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)
			|| !m_counts.transition(commands, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT))
			return false;
		m_occlusionRecorded = true;
		return true;
	}

	DX12TerrainLodSelection::DrawRange DX12TerrainLodSelection::drawRange(const std::size_t itemIndex) const noexcept
	{
		const auto batch = itemIndex < m_itemIndices.size() ? m_itemIndices[itemIndex] : UINT32_MAX;
		return batch < m_batches.size() ? m_batches[batch].range : DrawRange{};
	}

	bool DX12TerrainLodSelection::execute(ID3D12GraphicsCommandList& commands, const std::size_t itemIndex) const noexcept
	{
		const auto range = drawRange(itemIndex);
		if (!range.maximum)
			return false;
		commands.ExecuteIndirect(m_signature.Get(), range.maximum, m_output.get(),
			range.argumentOffset, m_counts.get(), range.countOffset);
		return true;
	}

	bool DX12TerrainLodSelection::markSubmitted(const std::uint64_t fence)
	{
		if (!m_recorded)
			return true;
		if (m_pending || !m_input.markUsed(fence))
		{
			LOG_ERROR("[TerrainDraw] Cannot mark view inputs as submitted.");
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
		m_counts.finalize();
		m_pipeline.finalize();
		m_resetPipeline.finalize();
		m_occlusionPipeline.finalize();
		m_signature.Reset();
		m_views.clear();
		m_batches.clear();
		m_itemIndices.clear();
		m_fence = nullptr;
		m_pending = 0;
		m_recorded = m_occlusionRecorded = false;
		return true;
	}
}
