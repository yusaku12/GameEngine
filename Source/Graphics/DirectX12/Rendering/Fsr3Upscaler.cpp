#include "Pch.h"
#include "Graphics\DirectX12\Rendering\Fsr3Upscaler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string_view>
#include <vector>

#include "Graphics\DirectX12\Command\Command.h"
#include "Graphics\DirectX12\Device\Device.h"
#include "Graphics\Texture\TextureManager.h"
#include "Core\Logging\Logger.h"
#include "Core\Containers\String.h"

#if !defined(_WINDOWS) && !defined(PLATFORM_WINDOWS)
#define PLATFORM_WINDOWS
#endif

#pragma warning(push, 0)
#include <ffx_api_loader.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_upscale.h>
#pragma warning(pop)

namespace Engine
{
	struct Fsr3Upscaler::Implementation
	{
		HMODULE module = nullptr;
		ffxFunctions functions{};
		ffxContext context = nullptr;
		std::uint64_t versionId = 0;
		std::int32_t jitterPhaseCount = 0;
		bool historyValid = false;
		ffxCreateBackendDX12Desc backend{};
		ffxOverrideVersion overrideVersion{};
		ffxCreateContextDescUpscale createDescription{};
	};

	namespace
	{
		constexpr const wchar_t* FSR3_LOADER_DLL = L"amd_fidelityfx_loader_dx12.dll";
		constexpr std::uint32_t FSR3_CONTEXT_FLAGS =
			FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE
			| FFX_UPSCALE_ENABLE_AUTO_EXPOSURE
			| FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION
			| FFX_UPSCALE_ENABLE_DEBUG_CHECKING;

		bool queryFsr3Version(ffxFunctions& functions, ID3D12Device& device, std::uint64_t& versionId)
		{
			std::uint64_t versionCount = 0;
			ffxQueryDescGetVersions versions{};
			versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
			versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
			versions.device = &device;
			versions.outputCount = &versionCount;
			if (functions.Query(nullptr, &versions.header) != FFX_API_RETURN_OK || versionCount == 0)
			{
				LOG_ERROR("[FidelityFX] Failed to query available FSR upscaler versions.");
				return false;
			}

			std::vector<std::uint64_t> versionIds(versionCount);
			std::vector<const char*> versionNames(versionCount);
			versions.versionIds = versionIds.data();
			versions.versionNames = versionNames.data();
			if (functions.Query(nullptr, &versions.header) != FFX_API_RETURN_OK)
			{
				LOG_ERROR("[FidelityFX] Failed to enumerate available FSR upscaler versions.");
				return false;
			}

			for (std::size_t index = 0; index < versionIds.size(); ++index)
			{
				const char* const name = versionNames[index];
				if (name != nullptr && std::string_view(name).find("3.1.") != std::string_view::npos)
				{
					versionId = versionIds[index];
					LOG_INFO("[FidelityFX] Selected FSR 3 provider: {}.", name);
					return true;
				}
			}

			LOG_ERROR("[FidelityFX] The installed SDK runtime does not provide an FSR 3.1 upscaler.");
			return false;
		}

		bool isValidQualityMode(const Fsr3QualityMode qualityMode) noexcept
		{
			switch (qualityMode)
			{
			case Fsr3QualityMode::Quality:
			case Fsr3QualityMode::Balanced:
			case Fsr3QualityMode::Performance:
			case Fsr3QualityMode::UltraPerformance:
				return true;
			default:
				return false;
			}
		}

		std::uint32_t toSdkQualityMode(const Fsr3QualityMode qualityMode) noexcept
		{
			switch (qualityMode)
			{
			case Fsr3QualityMode::Quality:
				return FFX_UPSCALE_QUALITY_MODE_QUALITY;
			case Fsr3QualityMode::Balanced:
				return FFX_UPSCALE_QUALITY_MODE_BALANCED;
			case Fsr3QualityMode::Performance:
				return FFX_UPSCALE_QUALITY_MODE_PERFORMANCE;
			case Fsr3QualityMode::UltraPerformance:
				return FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE;
			default:
				return UINT32_MAX;
			}
		}

		void outputFidelityFxMessage(const std::uint32_t type, const wchar_t* message)
		{
			if (message != nullptr)
			{
				OutputDebugStringW(L"[FidelityFX] ");
				OutputDebugStringW(message);
				OutputDebugStringW(L"\n");
			}
			const String text = String::fromWide(message);
			if (type == FFX_API_MESSAGE_TYPE_ERROR)
				LOG_ERROR("[FidelityFX] {}", text.c_str());
			else
				LOG_WARNING("[FidelityFX] {}", text.c_str());
		}
	}

	Fsr3Upscaler::Fsr3Upscaler() = default;
	Fsr3Upscaler::~Fsr3Upscaler() = default;

	bool Fsr3Upscaler::initialize(ID3D12Device& device, DX12DescriptorHeap& srvHeap,
		const std::uint32_t displayWidth,
		const std::uint32_t displayHeight, const Fsr3QualityMode qualityMode)
	{
		if (m_implementation != nullptr || displayWidth == 0 || displayHeight == 0
			|| !isValidQualityMode(qualityMode))
		{
			LOG_ERROR("[FidelityFX] Invalid initialization state or display size.");
			return false;
		}

		auto implementation = std::make_unique<Implementation>();
		implementation->module = LoadLibraryExW(FSR3_LOADER_DLL, nullptr,
			LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (implementation->module == nullptr)
		{
			LOG_ERROR("[FidelityFX] Failed to load {} (Win32 error {}).",
				"amd_fidelityfx_loader_dx12.dll", GetLastError());
			return false;
		}
		ffxLoadFunctions(&implementation->functions, implementation->module);
		if (implementation->functions.CreateContext == nullptr
			|| implementation->functions.DestroyContext == nullptr
			|| implementation->functions.Query == nullptr
			|| implementation->functions.Dispatch == nullptr)
		{
			LOG_ERROR("[FidelityFX] The loaded SDK API DLL is missing required exports.");
			FreeLibrary(implementation->module);
			return false;
		}

		if (!queryFsr3Version(implementation->functions, device, implementation->versionId))
		{
			FreeLibrary(implementation->module);
			return false;
		}

		m_device = &device;
		m_srvHeap = &srvHeap;
		m_implementation = std::move(implementation);
		m_displaySize = { displayWidth, displayHeight };
		m_qualityMode = qualityMode;
		if (!createContext(qualityMode) || !createOutput())
		{
			finalize();
			return false;
		}
		return true;
	}

	bool Fsr3Upscaler::resize(const std::uint32_t displayWidth, const std::uint32_t displayHeight,
		const Fsr3QualityMode qualityMode)
	{
		if (!isInitialized() || displayWidth == 0 || displayHeight == 0
			|| !isValidQualityMode(qualityMode))
		{
			LOG_ERROR("[FidelityFX] Cannot resize an uninitialized upscaler or to an empty display size.");
			return false;
		}
		if (m_displaySize[0] == displayWidth && m_displaySize[1] == displayHeight
			&& m_qualityMode == qualityMode)
			return true;

		if (m_implementation->functions.DestroyContext(&m_implementation->context, nullptr)
			!= FFX_API_RETURN_OK)
		{
			LOG_ERROR("[FidelityFX] Failed to destroy the previous upscaler context.");
			return false;
		}
		m_implementation->historyValid = false;
		m_renderSize = {};
		releaseOutput();
		m_displaySize = { displayWidth, displayHeight };
		m_qualityMode = qualityMode;
		if (!createContext(qualityMode) || !createOutput())
		{
			finalize();
			return false;
		}
		return true;
	}

	bool Fsr3Upscaler::finalize()
	{
		if (m_implementation != nullptr)
		{
			if (m_implementation->context != nullptr
				&& m_implementation->functions.DestroyContext(&m_implementation->context, nullptr) != FFX_API_RETURN_OK)
			{
				LOG_ERROR("[FidelityFX] Failed to destroy the upscaler context.");
				return false;
			}
		}
		releaseOutput();
		if (m_implementation != nullptr && m_implementation->module != nullptr)
		{
			if (!FreeLibrary(m_implementation->module))
			{
				LOG_ERROR("[FidelityFX] Failed to unload the SDK runtime (Win32 error {}).", GetLastError());
				return false;
			}
		}
		m_implementation.reset();
		m_device = nullptr;
		m_srvHeap = nullptr;
		m_displaySize = {};
		m_renderSize = {};
		return true;
	}

	bool Fsr3Upscaler::dispatch(DX12CommandList& commandList, DX12Resource& color,
		DX12Resource& depth, DX12Resource& motionVectors, const Vector2& jitterOffset,
		const float frameTimeDeltaSeconds, const float cameraNear, const float cameraFar,
		const float cameraFovAngleVertical, const bool reset)
	{
		if (!isInitialized() || commandList.getForRecording() == nullptr
			|| color.get() == nullptr || depth.get() == nullptr || motionVectors.get() == nullptr
			|| m_outputResource.get() == nullptr
			|| !std::isfinite(frameTimeDeltaSeconds) || frameTimeDeltaSeconds < 0.0f
			|| !std::isfinite(jitterOffset.x) || !std::isfinite(jitterOffset.y)
			|| !std::isfinite(cameraNear) || !std::isfinite(cameraFar)
			|| !std::isfinite(cameraFovAngleVertical) || cameraNear <= 0.0f
			|| cameraFar <= cameraNear || cameraFovAngleVertical <= 0.0f
			|| cameraFovAngleVertical > 3.1415927f)
		{
			LOG_ERROR("[FidelityFX] Invalid resources or frame parameters for FSR 3 dispatch.");
			return false;
		}

		if (!color.transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !depth.transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !motionVectors.transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !m_outputResource.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;

		FfxApiResource colorResource = ffxApiGetResourceDX12(
			color.get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		FfxApiResource depthResource = ffxApiGetResourceDX12(
			depth.get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		depthResource.description.format = FFX_API_SURFACE_FORMAT_R32_FLOAT;
		FfxApiResource motionResource = ffxApiGetResourceDX12(
			motionVectors.get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		FfxApiResource outputResource = ffxApiGetResourceDX12(
			m_outputResource.get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);

		ffxDispatchDescUpscale dispatchDescription{};
		dispatchDescription.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
		dispatchDescription.commandList = commandList.getForRecording();
		dispatchDescription.color = colorResource;
		dispatchDescription.depth = depthResource;
		dispatchDescription.motionVectors = motionResource;
		dispatchDescription.output = outputResource;
		dispatchDescription.jitterOffset = { jitterOffset.x, jitterOffset.y };
		dispatchDescription.motionVectorScale = {
			static_cast<float>(m_renderSize[0]), static_cast<float>(m_renderSize[1]) };
		dispatchDescription.renderSize = { m_renderSize[0], m_renderSize[1] };
		dispatchDescription.upscaleSize = { m_displaySize[0], m_displaySize[1] };
		dispatchDescription.enableSharpening = false;
		dispatchDescription.sharpness = 0.0f;
		dispatchDescription.frameTimeDelta = frameTimeDeltaSeconds * 1000.0f;
		dispatchDescription.preExposure = 1.0f;
		dispatchDescription.reset = reset || !m_implementation->historyValid;
		dispatchDescription.cameraNear = cameraNear;
		dispatchDescription.cameraFar = cameraFar;
		dispatchDescription.cameraFovAngleVertical = cameraFovAngleVertical;
		dispatchDescription.viewSpaceToMetersFactor = 1.0f;

		if (m_implementation->functions.Dispatch(&m_implementation->context,
			&dispatchDescription.header) != FFX_API_RETURN_OK)
		{
			LOG_ERROR("[FidelityFX] FSR 3 dispatch failed.");
			return false;
		}
		if (!depth.transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE)
			|| !motionVectors.transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
				| D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			|| !m_outputResource.transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
			return false;
		m_implementation->historyValid = true;
		return true;
	}

	bool Fsr3Upscaler::isInitialized() const noexcept
	{
		return m_implementation != nullptr && m_implementation->context != nullptr;
	}

	std::uint32_t Fsr3Upscaler::jitterPhaseCount() const noexcept
	{
		return m_implementation != nullptr && m_implementation->jitterPhaseCount > 0
			? static_cast<std::uint32_t>(m_implementation->jitterPhaseCount) : 0;
	}

	bool Fsr3Upscaler::createContext(const Fsr3QualityMode qualityMode)
	{
		if (m_device == nullptr || m_implementation == nullptr
			|| m_displaySize[0] == 0 || m_displaySize[1] == 0)
			return false;

		m_implementation->backend = {};
		m_implementation->backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
		m_implementation->backend.device = m_device;
		m_implementation->overrideVersion = {};
		m_implementation->overrideVersion.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
		m_implementation->overrideVersion.versionId = m_implementation->versionId;
		m_implementation->createDescription = {};
		m_implementation->createDescription.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		m_implementation->createDescription.header.pNext = &m_implementation->overrideVersion.header;
		m_implementation->overrideVersion.header.pNext = &m_implementation->backend.header;
		m_implementation->createDescription.flags = FSR3_CONTEXT_FLAGS;
		m_implementation->createDescription.maxUpscaleSize = { m_displaySize[0], m_displaySize[1] };
		m_implementation->createDescription.fpMessage = outputFidelityFxMessage;
		m_implementation->createDescription.maxRenderSize = { m_displaySize[0], m_displaySize[1] };

		if (m_implementation->functions.CreateContext(&m_implementation->context,
			&m_implementation->createDescription.header, nullptr) != FFX_API_RETURN_OK)
		{
			LOG_ERROR("[FidelityFX] Failed to create the FSR 3 context.");
			return false;
		}

		ffxQueryDescUpscaleGetRenderResolutionFromQualityMode renderResolution{};
		renderResolution.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
		renderResolution.header.pNext = &m_implementation->overrideVersion.header;
		m_implementation->overrideVersion.header.pNext = &m_implementation->backend.header;
		renderResolution.displayWidth = m_displaySize[0];
		renderResolution.displayHeight = m_displaySize[1];
		renderResolution.qualityMode = toSdkQualityMode(qualityMode);
		renderResolution.pOutRenderWidth = &m_renderSize[0];
		renderResolution.pOutRenderHeight = &m_renderSize[1];
		if (m_implementation->functions.Query(&m_implementation->context, &renderResolution.header)
			!= FFX_API_RETURN_OK || m_renderSize[0] == 0 || m_renderSize[1] == 0)
		{
			LOG_ERROR("[FidelityFX] Failed to query FSR 3 render dimensions.");
			m_implementation->functions.DestroyContext(&m_implementation->context, nullptr);
			return false;
		}

		ffxQueryDescUpscaleGetJitterPhaseCount jitterPhaseCount{};
		jitterPhaseCount.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
		jitterPhaseCount.header.pNext = &m_implementation->overrideVersion.header;
		jitterPhaseCount.renderWidth = m_renderSize[0];
		jitterPhaseCount.displayWidth = m_displaySize[0];
		jitterPhaseCount.pOutPhaseCount = &m_implementation->jitterPhaseCount;
		if (m_implementation->functions.Query(&m_implementation->context, &jitterPhaseCount.header)
			!= FFX_API_RETURN_OK || m_implementation->jitterPhaseCount <= 0)
		{
			LOG_ERROR("[FidelityFX] Failed to query the FSR 3 jitter phase count.");
			m_implementation->functions.DestroyContext(&m_implementation->context, nullptr);
			return false;
		}
		return true;
	}

	bool Fsr3Upscaler::createOutput()
	{
		if (m_device == nullptr || m_srvHeap == nullptr
			|| m_displaySize[0] == 0 || m_displaySize[1] == 0)
			return false;

		m_outputSrv = m_srvHeap->allocate();
		m_outputUav = m_srvHeap->allocate();
		if (!m_outputSrv || !m_outputSrv->gpu || !m_outputUav || !m_outputUav->gpu)
		{
			LOG_ERROR("[FidelityFX] Failed to allocate output descriptors.");
			releaseOutput();
			return false;
		}
		D3D12_RESOURCE_DESC description{};
		description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		description.Width = m_displaySize[0];
		description.Height = m_displaySize[1];
		description.DepthOrArraySize = 1;
		description.MipLevels = 1;
		description.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		description.SampleDesc = { 1, 0 };
		description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		const DX12ResourceConfig config{
			.description = description,
			.initialState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
		};
		if (!m_outputResource.initialize(*m_device, config))
		{
			LOG_ERROR("[FidelityFX] Failed to create the output texture.");
			releaseOutput();
			return false;
		}

		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = description.Format;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		m_device->CreateShaderResourceView(m_outputResource.get(), &srv, m_outputSrv->cpu.native);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = description.Format;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		m_device->CreateUnorderedAccessView(m_outputResource.get(), nullptr, &uav, m_outputUav->cpu.native);
		m_outputImage = { &m_outputResource, *m_outputSrv->gpu,{}, *m_outputUav->gpu };
		return true;
	}

	void Fsr3Upscaler::releaseOutput()
	{
		m_outputImage = {};
		m_outputResource.finalize();
		if (m_srvHeap != nullptr)
		{
			if (m_outputSrv && !m_srvHeap->release(m_outputSrv->cpu.index))
				LOG_ERROR("[FidelityFX] Failed to release the output SRV descriptor.");
			if (m_outputUav && !m_srvHeap->release(m_outputUav->cpu.index))
				LOG_ERROR("[FidelityFX] Failed to release the output UAV descriptor.");
		}
		m_outputSrv.reset();
		m_outputUav.reset();
	}
}
