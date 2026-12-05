#include "Pch.h"
#include "Graphics\DirectX12\Rendering\DepthOfField.h"

#include <cmath>
#include <cstddef>
#include <vector>
#include <FidelityFX/host/ffx_dof.h>
#include <FidelityFX/host/backends/dx12/ffx_dx12.h>

#include "Core\Logging\Logger.h"
#include "Graphics\DirectX12\Command\Command.h"
#include "Graphics\DirectX12\Resource\Resource.h"

namespace Engine
{
	struct DepthOfField::Implementation
	{
		std::vector<std::max_align_t> scratch;
		FfxDofContext context{};
		bool created = false;
	};

	DepthOfField::DepthOfField() = default;

	DepthOfField::~DepthOfField()
	{
		if (!finalize())
			LOG_CRITICAL("[DoF] Context shutdown failed.");
	}

	bool DepthOfField::initialize(ID3D12Device& device, const std::uint32_t width,
		const std::uint32_t height, const float maxRadius)
	{
		if (m_implementation || width < MIN_DIMENSION || height < MIN_DIMENSION
			|| width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION
			|| !std::isfinite(maxRadius) || maxRadius <= 0 || maxRadius > 16)
		{
			LOG_ERROR("[DoF] Invalid context dimensions, radius or initialization state.");
			return false;
		}
		auto implementation = std::make_unique<Implementation>();
		const std::size_t scratchSize = ffxGetScratchMemorySizeDX12(FFX_DOF_CONTEXT_COUNT);
		implementation->scratch.resize((scratchSize + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
		FfxDofContextDescription description{};
		description.resolution = { width, height };
		description.quality = 5;
		description.cocLimitFactor = maxRadius / static_cast<float>(height);
		FfxErrorCode result = ffxGetInterfaceDX12(&description.backendInterface, ffxGetDeviceDX12(&device),
			implementation->scratch.data(), scratchSize, FFX_DOF_CONTEXT_COUNT);
		if (result != FFX_OK)
		{
			LOG_ERROR("[DoF] DX12 backend initialization failed ({}).", static_cast<int>(result));
			return false;
		}
		result = ffxDofContextCreate(&implementation->context, &description);
		if (result != FFX_OK)
		{
			LOG_ERROR("[DoF] Context creation failed ({}).", static_cast<int>(result));
			return false;
		}
		implementation->created = true;
		m_implementation = std::move(implementation);
		m_size = { width, height };
		m_maxRadius = maxRadius;
		return true;
	}

	bool DepthOfField::finalize()
	{
		if (isInitialized())
		{
			const FfxErrorCode result = ffxDofContextDestroy(&m_implementation->context);
			if (result != FFX_OK)
			{
				LOG_ERROR("[DoF] Context destruction failed ({}).", static_cast<int>(result));
				return false;
			}
			m_implementation->created = false;
		}
		m_implementation.reset();
		m_size = {};
		m_maxRadius = 0;
		return true;
	}

	bool DepthOfField::isInitialized() const noexcept
	{
		return m_implementation && m_implementation->created;
	}

	bool DepthOfField::dispatch(DX12CommandList& commandList, DX12Resource& color, DX12Resource& depth,
		DX12Resource& output, const float cocScale, const float cocBias)
	{
		if (!isInitialized() || !commandList.getForRecording() || !color.get() || !depth.get() || !output.get()
			|| color.get() == output.get() || !std::isfinite(cocScale) || !std::isfinite(cocBias))
		{
			LOG_ERROR("[DoF] Invalid context, command list, resources or circle of confusion.");
			return false;
		}
		const auto validTexture = [this](const D3D12_RESOURCE_DESC& desc)
			{
				return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width == m_size[0]
					&& desc.Height == m_size[1] && desc.DepthOrArraySize == 1
					&& desc.SampleDesc.Count == 1 && desc.SampleDesc.Quality == 0;
			};
		const auto& colorDesc = color.getDescription();
		const auto& depthDesc = depth.getDescription();
		const auto& outputDesc = output.getDescription();
		if (!validTexture(colorDesc) || !validTexture(depthDesc) || !validTexture(outputDesc)
			|| colorDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT
			|| outputDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT
			|| depthDesc.Format != DXGI_FORMAT_R32_TYPELESS
			|| (outputDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
		{
			LOG_ERROR("[DoF] Incompatible color, depth or output textures.");
			return false;
		}
		const auto depthState = depth.getCurrentState();
		if (!color.transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !depth.transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !output.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		FfxDofDispatchDescription dispatch{};
		dispatch.commandList = ffxGetCommandListDX12(commandList.getForRecording());
		dispatch.color = ffxGetResourceDX12(color.get(), ffxGetResourceDescriptionDX12(color.get()),
			L"DoF color", FFX_RESOURCE_STATE_COMPUTE_READ);
		dispatch.depth = ffxGetResourceDX12(depth.get(), ffxGetResourceDescriptionDX12(depth.get()),
			L"DoF depth", FFX_RESOURCE_STATE_COMPUTE_READ);
		dispatch.output = ffxGetResourceDX12(output.get(), ffxGetResourceDescriptionDX12(output.get()),
			L"DoF output", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
		dispatch.cocScale = cocScale;
		dispatch.cocBias = cocBias;
		const FfxErrorCode result = ffxDofContextDispatch(&m_implementation->context, &dispatch);
		if (result != FFX_OK)
		{
			LOG_ERROR("[DoF] Dispatch failed ({}).", static_cast<int>(result));
			return false;
		}
		return depth.transition(commandList, depthState)
			&& output.transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
				| D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}
}
