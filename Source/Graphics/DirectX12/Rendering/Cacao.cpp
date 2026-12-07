#include "Pch.h"
#include "Graphics\DirectX12\Rendering\Cacao.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <vector>

#include <FidelityFX/host/ffx_cacao.h>
#include <FidelityFX/host/backends/dx12/ffx_dx12.h>

#include "Core\Logging\Logger.h"
#include "Graphics\DirectX12\Command\Command.h"

namespace Engine
{
	bool CacaoSettings::validate() const
	{
		if (quality < CacaoQuality::Lowest || quality > CacaoQuality::Highest || !std::isfinite(radius)
			|| radius <= 0.0f || !std::isfinite(strength) || strength < 0.0f || strength > 5.0f)
		{
			LOG_ERROR("[CACAO] Invalid quality, radius or strength.");
			return false;
		}
		return true;
	}

	struct Cacao::Implementation
	{
		std::vector<std::max_align_t> scratch;
		FfxCacaoContext context{};
		bool created = false;

		~Implementation()
		{
			if (created)
			{
				const FfxErrorCode result = ffxCacaoContextDestroy(&context);
				if (result != FFX_OK)
					LOG_ERROR("[CACAO] Context destruction failed ({}).", static_cast<int>(result));
			}
		}
	};

	Cacao::Cacao() = default;
	Cacao::~Cacao()
	{
		finalize();
	}

	bool Cacao::initialize(ID3D12Device& device, DX12ShaderVisibleDescriptorHeaps& descriptorHeaps,
						   const std::uint32_t width,
						   const std::uint32_t height)
	{
		DX12DescriptorHeap& heap = descriptorHeaps.resourceHeap();
		if (m_implementation || width < MIN_DIMENSION || height < MIN_DIMENSION || !heap.isShaderVisible()
			|| descriptorHeaps.samplerHeap().get() == nullptr)
		{
			LOG_ERROR("[CACAO] Invalid initialization state, dimensions or descriptor heap.");
			return false;
		}

		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT_R8_UNORM};
		if (FAILED(device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))
			|| (support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) == 0
			|| (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0)
		{
			LOG_ERROR("[CACAO] R8_UNORM shader loads and typed UAV stores are required.");
			return false;
		}

		auto implementation = std::make_unique<Implementation>();
		const std::size_t scratchSize = ffxGetScratchMemorySizeDX12(FFX_CACAO_CONTEXT_COUNT);
		implementation->scratch.resize((scratchSize + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
		FfxCacaoContextDescription description{};
		description.width = width;
		description.height = height;
		description.useDownsampledSsao = false;
		FfxErrorCode result = ffxGetInterfaceDX12(&description.backendInterface, ffxGetDeviceDX12(&device),
												  implementation->scratch.data(), scratchSize, FFX_CACAO_CONTEXT_COUNT);
		if (result != FFX_OK)
		{
			LOG_ERROR("[CACAO] DX12 backend initialization failed ({}).", static_cast<int>(result));
			return false;
		}
		result = ffxCacaoContextCreate(&implementation->context, &description);
		if (result != FFX_OK)
		{
			LOG_ERROR("[CACAO] Context creation failed ({}).", static_cast<int>(result));
			return false;
		}
		implementation->created = true;

		D3D12_RESOURCE_DESC output{};
		output.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		output.Width = width;
		output.Height = height;
		output.DepthOrArraySize = 1;
		output.MipLevels = 1;
		output.Format = DXGI_FORMAT_R8_UNORM;
		output.SampleDesc = {1, 0};
		output.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		const DX12ResourceConfig config{
			.description = output,
			.initialState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		};
		if (!m_output.initialize(device, config))
			return false;
		auto shaderView = heap.allocate();
		if (!shaderView || !shaderView->gpu)
		{
			LOG_ERROR("[CACAO] Could not allocate the output SRV.");
			m_output.finalize();
			return false;
		}
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = output.Format;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		device.CreateShaderResourceView(m_output.get(), &srv, shaderView->cpu.native);
		m_heap = &heap;
		m_shaderView = shaderView;
		m_size = {width, height};
		m_implementation = std::move(implementation);
		LOG_INFO("[CACAO] Created native-resolution context: {}x{}.", width, height);
		return true;
	}

	bool Cacao::finalize()
	{
		if (m_implementation && m_implementation->created)
		{
			const FfxErrorCode result = ffxCacaoContextDestroy(&m_implementation->context);
			if (result != FFX_OK)
			{
				LOG_ERROR("[CACAO] Context destruction failed ({}).", static_cast<int>(result));
				return false;
			}
			m_implementation->created = false;
		}
		m_implementation.reset();
		if (m_shaderView && m_heap && !m_heap->release(m_shaderView->cpu.index))
			return false;
		m_shaderView.reset();
		m_output.finalize();
		m_heap = nullptr;
		m_size = {};
		return true;
	}

	bool Cacao::isInitialized() const noexcept
	{
		return m_implementation && m_implementation->created && m_output.get() && m_shaderView;
	}

	bool Cacao::dispatch(DX12CommandList& commandList, DX12Resource& depth, const Matrix& projection,
						 const CacaoSettings& settings)
	{
		if (!settings.validate())
			return false;
		const auto& description = depth.getDescription();
		if (!isInitialized() || !commandList.getForRecording() || !depth.get() || description.Width != m_size[0]
			|| description.Height != m_size[1] || description.Format != DXGI_FORMAT_R32_TYPELESS
			|| description.SampleDesc.Count != 1 || !std::isfinite(projection._11) || projection._11 <= 0.0f
			|| !std::isfinite(projection._22) || projection._22 <= 0.0f)
		{
			LOG_ERROR("[CACAO] Invalid depth texture, projection or settings.");
			return false;
		}
		FfxCacaoSettings sdkSettings = FFX_CACAO_DEFAULT_SETTINGS;
		sdkSettings.qualityLevel = static_cast<FfxCacaoQuality>(settings.quality);
		sdkSettings.radius = settings.radius;
		sdkSettings.shadowMultiplier = settings.strength;
		sdkSettings.generateNormals = true;
		const FfxErrorCode settingsResult = ffxCacaoUpdateSettings(&m_implementation->context, &sdkSettings, false);
		if (settingsResult != FFX_OK)
		{
			LOG_ERROR("[CACAO] Settings update failed ({}).", static_cast<int>(settingsResult));
			return false;
		}

		const D3D12_RESOURCE_STATES depthState = depth.getCurrentState();
		constexpr auto outputState =
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		if (!depth.transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !m_output.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		FfxFloat32x4x4 sdkProjection{};
		FfxFloat32x4x4 normalsToView{};
		static_assert(sizeof(sdkProjection) == sizeof(projection));
		std::memcpy(sdkProjection, &projection, sizeof(sdkProjection));
		std::memcpy(normalsToView, &Matrix::Identity, sizeof(normalsToView));
		FfxCacaoDispatchDescription dispatch{};
		dispatch.commandList = ffxGetCommandListDX12(commandList.getForRecording());
		dispatch.depthBuffer = ffxGetResourceDX12(depth.get(), ffxGetResourceDescriptionDX12(depth.get()),
												  L"CACAO depth", FFX_RESOURCE_STATE_COMPUTE_READ);
		dispatch.outputBuffer = ffxGetResourceDX12(m_output.get(), ffxGetResourceDescriptionDX12(m_output.get()),
												   L"CACAO visibility", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
		dispatch.proj = &sdkProjection;
		dispatch.normalsToView = &normalsToView;
		dispatch.normalUnpackMul = 1.0f;
		const FfxErrorCode result = ffxCacaoContextDispatch(&m_implementation->context, &dispatch);
		if (result != FFX_OK)
		{
			LOG_ERROR("[CACAO] Dispatch failed ({}).", static_cast<int>(result));
			return false;
		}
		return depth.transition(commandList, depthState) && m_output.transition(commandList, outputState);
	}
} // namespace Engine
