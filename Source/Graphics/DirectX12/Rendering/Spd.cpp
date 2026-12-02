#include "Pch.h"
#include "Graphics\DirectX12\Rendering\Spd.h"

#include <bit>
#include <cstddef>
#include <vector>

#include <FidelityFX/host/ffx_spd.h>
#include <FidelityFX/host/backends/dx12/ffx_dx12.h>

#include "Core\Logging\Logger.h"
#include "Graphics\DirectX12\Command\Command.h"

namespace Engine
{
	struct Spd::Implementation
	{
		std::vector<std::max_align_t> scratch;
		FfxSpdContext context{};
		bool created = false;

		~Implementation()
		{
			if (created)
			{
				const FfxErrorCode result = ffxSpdContextDestroy(&context);
				if (result != FFX_OK)
					LOG_ERROR("[SPD] Context destruction failed ({}).", static_cast<int>(result));
			}
		}
	};

	Spd::Spd() = default;
	Spd::~Spd()
	{
		finalize();
	}

	bool Spd::initialize(ID3D12Device& device)
	{
		if (m_implementation)
		{
			LOG_ERROR("[SPD] Context is already initialized.");
			return false;
		}
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ DXGI_FORMAT_R32_FLOAT };
		const auto required = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
		if (FAILED(device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))
			|| (support.Support2 & required) != required)
		{
			LOG_ERROR("[SPD] R32_FLOAT typed UAV loads and stores are required.");
			return false;
		}
		auto implementation = std::make_unique<Implementation>();
		const std::size_t scratchSize = ffxGetScratchMemorySizeDX12(FFX_SPD_CONTEXT_COUNT);
		implementation->scratch.resize((scratchSize + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
		FfxSpdContextDescription description{};
		description.flags = FFX_SPD_SAMPLER_LOAD | FFX_SPD_WAVE_INTEROP_LDS | FFX_SPD_MATH_NONPACKED;
		description.downsampleFilter = FFX_SPD_DOWNSAMPLE_FILTER_MAX;
		FfxErrorCode result = ffxGetInterfaceDX12(&description.backendInterface, ffxGetDeviceDX12(&device),
			implementation->scratch.data(), scratchSize, FFX_SPD_CONTEXT_COUNT);
		if (result != FFX_OK)
		{
			LOG_ERROR("[SPD] DX12 backend initialization failed ({}).", static_cast<int>(result));
			return false;
		}
		result = ffxSpdContextCreate(&implementation->context, &description);
		if (result != FFX_OK)
		{
			LOG_ERROR("[SPD] Context creation failed ({}).", static_cast<int>(result));
			return false;
		}
		implementation->created = true;
		m_implementation = std::move(implementation);
		LOG_INFO("[SPD] Created FP32 maximum-depth downsampler.");
		return true;
	}

	bool Spd::finalize()
	{
		if (isInitialized())
		{
			const FfxErrorCode result = ffxSpdContextDestroy(&m_implementation->context);
			if (result != FFX_OK)
			{
				LOG_ERROR("[SPD] Context destruction failed ({}).", static_cast<int>(result));
				return false;
			}
			m_implementation->created = false;
		}
		m_implementation.reset();
		return true;
	}

	bool Spd::isInitialized() const noexcept
	{
		return m_implementation && m_implementation->created;
	}

	bool Spd::supports(const D3D12_RESOURCE_DESC& description) noexcept
	{
		// The SDK always binds mip 6 and generates at most 12 lower mip levels.
		const auto largest = std::max(description.Width, static_cast<UINT64>(description.Height));
		return description.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
			&& description.Format == DXGI_FORMAT_R32_FLOAT && description.DepthOrArraySize == 1
			&& description.SampleDesc.Count == 1 && description.SampleDesc.Quality == 0
			&& (description.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0
			&& (description.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0
			&& std::has_single_bit(description.Width) && std::has_single_bit(description.Height)
			&& largest >= 64 && largest <= (1u << SPD_MAX_MIP_LEVELS)
			&& description.MipLevels == std::bit_width(largest);
	}

	bool Spd::dispatch(DX12CommandList& commandList, DX12Resource& hierarchy)
	{
		if (!isInitialized() || !commandList.getForRecording() || !hierarchy.get()
			|| !supports(hierarchy.getDescription()))
		{
			LOG_ERROR("[SPD] Invalid context, command list or depth mip chain.");
			return false;
		}
		const D3D12_RESOURCE_STATES originalState = hierarchy.getCurrentState();
		if (!hierarchy.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		barrier.UAV.pResource = hierarchy.get();
		auto* const native = commandList.getForRecording();
		native->ResourceBarrier(1, &barrier);
		FfxSpdDispatchDescription dispatch{};
		dispatch.commandList = ffxGetCommandListDX12(native);
		dispatch.resource = ffxGetResourceDX12(hierarchy.get(), ffxGetResourceDescriptionDX12(hierarchy.get()),
			L"SPD maximum-depth hierarchy", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
		const FfxErrorCode result = ffxSpdContextDispatch(&m_implementation->context, &dispatch);
		if (result != FFX_OK)
		{
			LOG_ERROR("[SPD] Dispatch failed ({}).", static_cast<int>(result));
			return false;
		}
		native->ResourceBarrier(1, &barrier);
		return hierarchy.transition(commandList, originalState);
	}
}
