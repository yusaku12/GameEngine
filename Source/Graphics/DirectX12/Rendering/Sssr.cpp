#include "Pch.h"
#include "Graphics\DirectX12\Rendering\Sssr.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <vector>

#include <FidelityFX/host/ffx_sssr.h>
#include <FidelityFX/host/backends/dx12/ffx_dx12.h>

#include "Core\Logging\Logger.h"
#include "Graphics\DirectX12\Command\Command.h"
#include "Graphics\DirectX12\Pipeline\Pipeline.h"

namespace Engine
{
	struct Sssr::Implementation
	{
		std::vector<std::max_align_t> scratch;
		FfxSssrContext context{};
		bool created = false;

		~Implementation()
		{
			if (created)
			{
				const FfxErrorCode result = ffxSssrContextDestroy(&context);
				if (result != FFX_OK)
					LOG_ERROR("[SSSR] Context destruction failed ({}).", static_cast<int>(result));
			}
		}
	};

	Sssr::Sssr() = default;
	Sssr::~Sssr()
	{
		finalize();
	}

	bool Sssr::initialize(ID3D12Device& device, DX12ShaderVisibleDescriptorHeaps& descriptorHeaps,
						  DX12DescriptorHeap& rtvHeap,
						  const std::uint32_t width, const std::uint32_t height, ID3D12Resource& environment)
	{
		DX12DescriptorHeap& shaderHeap = descriptorHeaps.resourceHeap();
		DX12DescriptorHeap& samplerHeap = descriptorHeaps.samplerHeap();
		if (m_implementation || width < MIN_DIMENSION || height < MIN_DIMENSION || !shaderHeap.isShaderVisible()
			|| !samplerHeap.isShaderVisible() || samplerHeap.get() == nullptr
			|| rtvHeap.isShaderVisible() || shaderHeap.get() == nullptr || rtvHeap.get() == nullptr
			|| shaderHeap.get()->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
			|| samplerHeap.get()->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
			|| rtvHeap.get()->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
		{
			LOG_ERROR("[SSSR] Invalid initialization state, dimensions or descriptor heaps.");
			return false;
		}
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT_R16G16B16A16_FLOAT};
		if (FAILED(device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))
			|| (support.Support1 & (D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_SHADER_LOAD
								   | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW))
				!= (D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_SHADER_LOAD
					| D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW)
			|| (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0)
		{
			LOG_ERROR("[SSSR] RGBA16F render target, shader load and typed UAV store support is required.");
			return false;
		}
		auto implementation = std::make_unique<Implementation>();
		const std::size_t scratchSize = ffxGetScratchMemorySizeDX12(FFX_SSSR_CONTEXT_COUNT);
		implementation->scratch.resize((scratchSize + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
		FfxSssrContextDescription description{};
		description.renderSize = {width, height};
		description.normalsHistoryBufferFormat = FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT;
		FfxErrorCode result = ffxGetInterfaceDX12(&description.backendInterface, ffxGetDeviceDX12(&device),
												  implementation->scratch.data(), scratchSize, FFX_SSSR_CONTEXT_COUNT);
		if (result != FFX_OK)
		{
			LOG_ERROR("[SSSR] DX12 backend initialization failed ({}).", static_cast<int>(result));
			return false;
		}
		result = ffxSssrContextCreate(&implementation->context, &description);
		if (result != FFX_OK)
		{
			LOG_ERROR("[SSSR] Context creation failed ({}).", static_cast<int>(result));
			return false;
		}
		implementation->created = true;

		const D3D12_RESOURCE_DESC sourceEnvironment = environment.GetDesc();
		if (sourceEnvironment.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
			|| sourceEnvironment.DepthOrArraySize != 6 || sourceEnvironment.Width != sourceEnvironment.Height
			|| sourceEnvironment.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || sourceEnvironment.MipLevels == 0
			|| sourceEnvironment.SampleDesc.Count != 1)
		{
			LOG_ERROR("[SSSR] Invalid prefiltered environment cubemap.");
			return false;
		}
		D3D12_RESOURCE_DESC output{};
		output.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		output.Width = width;
		output.Height = height;
		output.DepthOrArraySize = 1;
		output.MipLevels = 1;
		output.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		output.SampleDesc = {1, 0};
		output.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		D3D12_CLEAR_VALUE clear{};
		clear.Format = output.Format;
		const DX12ResourceConfig config{
			.description = output,
			.initialState = D3D12_RESOURCE_STATE_RENDER_TARGET,
			.clearValue = &clear,
		};
		if (!m_output.initialize(device, config))
			return false;
		m_shaderHeap = &shaderHeap;
		m_descriptorHeaps = &descriptorHeaps;
		m_rtvHeap = &rtvHeap;
		m_shaderView = shaderHeap.allocate();
		m_renderTargetView = rtvHeap.allocate();
		m_directLightingUav = shaderHeap.allocate();
		m_environmentSampler = samplerHeap.allocate();
		if (!m_shaderView || !m_shaderView->gpu || !m_renderTargetView
			|| !m_directLightingUav || !m_directLightingUav->gpu
			|| !m_environmentSampler || !m_environmentSampler->gpu)
		{
			LOG_ERROR("[SSSR] Could not allocate the output descriptors or environment sampler.");
			finalize();
			return false;
		}
		const D3D12_SAMPLER_DESC environmentSampler{
			.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
			.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
			.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
			.MaxAnisotropy = 1,
			.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS,
			.MaxLOD = D3D12_FLOAT32_MAX,
		};
		device.CreateSampler(&environmentSampler, m_environmentSampler->cpu.native);
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = output.Format;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		device.CreateShaderResourceView(m_output.get(), &srv, m_shaderView->cpu.native);
		device.CreateRenderTargetView(m_output.get(), nullptr, m_renderTargetView->cpu.native);
		output.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		const DX12ResourceConfig directConfig{
			.description = output,
			.initialState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
		};
		D3D12_RESOURCE_DESC rotated = sourceEnvironment;
		rotated.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		const DX12ResourceConfig environmentConfig{
			.description = rotated,
			.initialState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
		};
		if (!m_directLighting.initialize(device, directConfig) || !m_environment.initialize(device, environmentConfig))
		{
			finalize();
			return false;
		}
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = output.Format;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device.CreateUnorderedAccessView(m_directLighting.get(), nullptr, &uav, m_directLightingUav->cpu.native);
		m_environmentUavs.reserve(rotated.MipLevels);
		for (std::uint32_t mip = 0; mip < rotated.MipLevels; ++mip)
		{
			const auto allocation = shaderHeap.allocate();
			if (!allocation || !allocation->gpu)
			{
				LOG_ERROR("[SSSR] Could not allocate the environment UAV.");
				if (allocation)
					shaderHeap.release(allocation->cpu.index);
				finalize();
				return false;
			}
			m_environmentUavs.push_back(*allocation);
			D3D12_UNORDERED_ACCESS_VIEW_DESC environmentUav{};
			environmentUav.Format = rotated.Format;
			environmentUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
			environmentUav.Texture2DArray.MipSlice = mip;
			environmentUav.Texture2DArray.ArraySize = 6;
			device.CreateUnorderedAccessView(m_environment.get(), nullptr, &environmentUav, allocation->cpu.native);
		}
		m_size = {width, height};
		m_implementation = std::move(implementation);
		return true;
	}

	bool Sssr::finalize()
	{
		if (m_implementation && m_implementation->created)
		{
			const FfxErrorCode result = ffxSssrContextDestroy(&m_implementation->context);
			if (result != FFX_OK)
			{
				LOG_ERROR("[SSSR] Context destruction failed ({}).", static_cast<int>(result));
				return false;
			}
			m_implementation->created = false;
		}
		m_implementation.reset();
		if (m_shaderView && m_shaderHeap && !m_shaderHeap->release(m_shaderView->cpu.index))
			return false;
		m_shaderView.reset();
		if (m_directLightingUav && m_shaderHeap && !m_shaderHeap->release(m_directLightingUav->cpu.index))
			return false;
		m_directLightingUav.reset();
		for (const auto& allocation : m_environmentUavs)
			if (!m_shaderHeap->release(allocation.cpu.index))
				return false;
		m_environmentUavs.clear();
		if (m_environmentSampler)
		{
			if (m_descriptorHeaps == nullptr
				|| !m_descriptorHeaps->samplerHeap().release(m_environmentSampler->cpu.index))
			{
				LOG_ERROR("[SSSR] Could not release the environment sampler descriptor.");
				return false;
			}
			m_environmentSampler.reset();
		}
		if (m_renderTargetView && m_rtvHeap && !m_rtvHeap->release(m_renderTargetView->cpu.index))
			return false;
		m_renderTargetView.reset();
		m_output.finalize();
		m_directLighting.finalize();
		m_environment.finalize();
		m_shaderHeap = nullptr;
		m_descriptorHeaps = nullptr;
		m_rtvHeap = nullptr;
		m_size = {};
		m_environmentPrepared = false;
		return true;
	}

	bool Sssr::isInitialized() const noexcept
	{
		return m_implementation && m_implementation->created && m_output.get() && m_shaderView
			&& m_renderTargetView && m_directLighting.get() && m_directLightingUav
			&& m_environment.get() && m_environmentSampler && m_environmentSampler->gpu;
	}

	bool Sssr::prepareEnvironment(DX12CommandList& commandList, const DX12ComputePipeline& pipeline,
								  const std::uint32_t sourceDescriptorIndex, const float rotation)
	{
		if (!isInitialized() || !commandList.getForRecording() || m_shaderHeap == nullptr
			|| m_shaderHeap->get() == nullptr
			|| sourceDescriptorIndex >= m_shaderHeap->get()->GetDesc().NumDescriptors
			|| !std::isfinite(rotation))
		{
			LOG_ERROR("[SSSR] Invalid environment rotation inputs.");
			return false;
		}
		if (m_environmentPrepared && m_environmentRotation == rotation)
			return true;
		if (!m_environment.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;
		ID3D12GraphicsCommandList* const native = commandList.getForRecording();
		if (native == nullptr || m_descriptorHeaps == nullptr || !m_descriptorHeaps->bind(*native)
			|| !pipeline.bind(commandList))
			return false;
		const auto description = m_environment.getDescription();
		for (std::uint32_t mip = 0; mip < m_environmentUavs.size(); ++mip)
		{
			struct Constants
			{
				std::uint32_t width, height, mip;
				float rotation;
				std::uint32_t samplerIndex, sourceDescriptorIndex, targetDescriptorIndex;
			};
			const Constants constants{std::max(1u, static_cast<std::uint32_t>(description.Width) >> mip),
				std::max(1u, description.Height >> mip), mip, rotation, m_environmentSampler->gpu->index,
				sourceDescriptorIndex, m_environmentUavs[mip].gpu->index};
			native->SetComputeRoot32BitConstants(0, 7, &constants, 0);
			native->Dispatch((constants.width + 7) / 8, (constants.height + 7) / 8, 6);
		}
		if (!m_environment.transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
			| D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
			return false;
		m_environmentRotation = rotation;
		m_environmentPrepared = true;
		return true;
	}

	bool Sssr::dispatch(DX12CommandList& commandList, const SssrInputs& inputs)
	{
		constexpr auto shaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
			| D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		const std::array resources{&inputs.color, &inputs.depth, &inputs.motionVectors, &inputs.normal, &inputs.material};
		if (!isInitialized() || !commandList.getForRecording() || !std::isfinite(inputs.environmentIntensity)
			|| inputs.environmentIntensity < 0.0f)
		{
			LOG_ERROR("[SSSR] Invalid context, command list or environment intensity.");
			return false;
		}
		for (const DX12Resource* resource : resources)
		{
			const auto& description = resource->getDescription();
			if (!resource->get() || description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
				|| description.Width != m_size[0] || description.Height != m_size[1]
				|| description.SampleDesc.Count != 1 || resource->getCurrentState() != shaderRead)
			{
				LOG_ERROR("[SSSR] Input textures must match the render size and be in shader-read state.");
				return false;
			}
		}
		const auto brdfDescription = inputs.brdf.GetDesc();
		if (!m_environmentPrepared || brdfDescription.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
			|| brdfDescription.DepthOrArraySize != 1)
		{
			LOG_ERROR("[SSSR] Invalid prefiltered environment cubemap or BRDF texture.");
			return false;
		}
		if (!m_output.transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET))
			return false;
		constexpr float clear[4]{};
		commandList.getForRecording()->ClearRenderTargetView(m_renderTargetView->cpu.native, clear, 0, nullptr);
		if (!m_output.transition(commandList, shaderRead))
			return false;
		const auto sdkResource = [](ID3D12Resource* resource, const wchar_t* name)
			{
				return ffxGetResourceDX12(resource, ffxGetResourceDescriptionDX12(resource),
										  name, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);
			};
		FfxSssrDispatchDescription dispatch{};
		dispatch.commandList = ffxGetCommandListDX12(commandList.getForRecording());
		dispatch.color = sdkResource(inputs.color.get(), L"SSSR direct lighting");
		dispatch.depth = sdkResource(inputs.depth.get(), L"SSSR depth");
		dispatch.motionVectors = sdkResource(inputs.motionVectors.get(), L"SSSR velocity");
		dispatch.normal = sdkResource(inputs.normal.get(), L"SSSR normal");
		dispatch.materialParameters = sdkResource(inputs.material.get(), L"SSSR material");
		dispatch.environmentMap = sdkResource(m_environment.get(), L"SSSR environment");
		dispatch.brdfTexture = sdkResource(&inputs.brdf, L"SSSR BRDF");
		dispatch.output = sdkResource(m_output.get(), L"SSSR output");
		static_assert(sizeof(Matrix) == sizeof(dispatch.view));
		std::memcpy(dispatch.invViewProjection, &inputs.inverseViewProjection, sizeof(Matrix));
		std::memcpy(dispatch.projection, &inputs.projection, sizeof(Matrix));
		std::memcpy(dispatch.invProjection, &inputs.inverseProjection, sizeof(Matrix));
		std::memcpy(dispatch.view, &inputs.view, sizeof(Matrix));
		std::memcpy(dispatch.invView, &inputs.inverseView, sizeof(Matrix));
		std::memcpy(dispatch.prevViewProjection, &inputs.previousViewProjection, sizeof(Matrix));
		dispatch.renderSize = {m_size[0], m_size[1]};
		dispatch.motionVectorScale = {1.0f, 1.0f};
		dispatch.iblFactor = inputs.environmentIntensity;
		dispatch.normalUnPackMul = 1.0f;
		dispatch.roughnessChannel = 1;
		dispatch.isRoughnessPerceptual = true;
		dispatch.temporalStabilityFactor = 0.9f;
		dispatch.depthBufferThickness = 0.015f;
		dispatch.roughnessThreshold = 0.2f;
		dispatch.varianceThreshold = 0.0f;
		dispatch.maxTraversalIntersections = 64;
		dispatch.minTraversalOccupancy = 4;
		dispatch.samplesPerQuad = 1;
		dispatch.temporalVarianceGuidedTracingEnabled = 1;
		const FfxErrorCode result = ffxSssrContextDispatch(&m_implementation->context, &dispatch);
		if (result != FFX_OK)
		{
			LOG_ERROR("[SSSR] Dispatch failed ({}).", static_cast<int>(result));
			return false;
		}
		return true;
	}
} // namespace Engine
