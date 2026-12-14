#include "Pch.h"
#include "Terrain\Generation\TerrainGpuMesh.h"
#include "Terrain\Generation\TerrainGpuNoise.h"
#include "Terrain\Generation\TerrainGeneration.h"
#include "Terrain\Geometry\TerrainLod.h"
#include "UI\RuntimeUI.h"
#include "Graphics\DirectX12\Rendering\Renderer.h"
#include "Assets\Material\MaterialManager.h"
#include "Graphics\Camera\CameraRenderSubmission.h"
#include "Graphics\Camera\CameraUtils.h"
#include "Graphics\Renderer\ModelRenderSubmission.h"
#include "Graphics\Texture\TextureManager.h"
#include "Core\Profiling\FrameProfiler.h"
#include "Core\Time\TimeManager.h"
#include <imgui.h>
#include "Core\Logging\Logger.h"
#include "Core\Math\MathTypes.h"
#include "Core\Math\Transform.h"
#include "Core\Math\Geometry.h"

namespace Engine
{
	namespace
	{
		constexpr float MODEL_LOD_SCREEN_ERROR_PIXELS = 1.0f;

		std::size_t selectModelLodIndex(const MeshResource& mesh, const Matrix& meshWorldMatrix,
			const AABB& meshWorldBounds, const Vector3& cameraPosition, const Vector3& cameraForward,
			const Matrix& projection, const Vector2& viewportSize, const float nearClip) noexcept
		{
			if (mesh.lods.empty() || !std::isfinite(viewportSize.y) || viewportSize.y <= 0.0f
				|| !std::isfinite(projection._22) || !std::isfinite(projection._34)
				|| !std::isfinite(nearClip) || nearClip <= 0.0f
				|| !std::isfinite(cameraPosition.x) || !std::isfinite(cameraPosition.y)
				|| !std::isfinite(cameraPosition.z))
				return 0;

			const float forwardLengthSquared = cameraForward.x * cameraForward.x
				+ cameraForward.y * cameraForward.y + cameraForward.z * cameraForward.z;
			if (!std::isfinite(forwardLengthSquared) || forwardLengthSquared <= 0.0f)
				return 0;
			const float inverseForwardLength = 1.0f / std::sqrt(forwardLengthSquared);
			const Vector3 relativeCenter = Vector3(meshWorldBounds.Center) - cameraPosition;
			const float cameraDepth = (relativeCenter.x * cameraForward.x
				+ relativeCenter.y * cameraForward.y + relativeCenter.z * cameraForward.z)
				* inverseForwardLength;
			const Vector3& extents = meshWorldBounds.Extents;
			const float boundsRadius = std::sqrt(extents.x * extents.x + extents.y * extents.y
				+ extents.z * extents.z);
			const float worldScale = std::sqrt(
				meshWorldMatrix._11 * meshWorldMatrix._11 + meshWorldMatrix._12 * meshWorldMatrix._12
				+ meshWorldMatrix._13 * meshWorldMatrix._13
				+ meshWorldMatrix._21 * meshWorldMatrix._21 + meshWorldMatrix._22 * meshWorldMatrix._22
				+ meshWorldMatrix._23 * meshWorldMatrix._23
				+ meshWorldMatrix._31 * meshWorldMatrix._31 + meshWorldMatrix._32 * meshWorldMatrix._32
				+ meshWorldMatrix._33 * meshWorldMatrix._33);
			const float projectionScale = std::abs(projection._22) * viewportSize.y * 0.5f;
			const bool perspective = std::abs(projection._34) > 1.0e-6f;
			if (!std::isfinite(cameraDepth) || !std::isfinite(boundsRadius)
				|| !std::isfinite(worldScale) || worldScale <= 0.0f
				|| !std::isfinite(projectionScale) || projectionScale <= 0.0f)
				return 0;

			float depthScale = 1.0f;
			if (perspective)
			{
				const float nearestDepth = cameraDepth - boundsRadius;
				if (!std::isfinite(nearestDepth) || nearestDepth <= nearClip)
					return 0;
				depthScale = 1.0f / nearestDepth;
			}

			std::size_t selectedLod = 0;
			for (std::size_t index = 0; index < mesh.lods.size(); ++index)
			{
				const float geometricError = mesh.lods[index].geometricError;
				if (!std::isfinite(geometricError) || geometricError < 0.0f)
					return 0;
				const float screenError = geometricError * worldScale * projectionScale * depthScale;
				if (!std::isfinite(screenError) || screenError > MODEL_LOD_SCREEN_ERROR_PIXELS)
					break;
				selectedLod = index + 1;
			}
			return selectedLod;
		}

		struct CachedSkinningVertex
		{
			ModelVertex vertex;
			Vector4 previousPosition;
			float positionW;
		};
		static_assert(sizeof(ModelVertex) == 96 && offsetof(ModelVertex, position) == 0
			&& offsetof(ModelVertex, normal) == 12
			&& offsetof(ModelVertex, tangent) == 24 && offsetof(ModelVertex, bitangent) == 36
			&& offsetof(ModelVertex, boneIndices) == 72 && offsetof(ModelVertex, boneWeights) == 80);
		static_assert(offsetof(CachedSkinningVertex, previousPosition) == 96
			&& offsetof(CachedSkinningVertex, positionW) == 112 && sizeof(CachedSkinningVertex) == 116);

		bool validateTerrainDrawResources(const TerrainGpuMeshData& terrain, ID3D12Device& device)
		{
			const auto& vertices = terrain.resource;
			const auto& indices = terrain.chunkIndexResource;
			const auto& metadata = terrain.chunkMetadataResource;
			const auto& vertexView = terrain.vertexBufferView;
			const auto& indexView = terrain.chunkDrawIndexBufferView;
			const auto& center = terrain.localBounds.Center;
			const auto& extents = terrain.localBounds.Extents;
			if (!vertices || !vertices->get() || !indices || !indices->get() || !metadata || !metadata->get()
				|| terrain.chunkCount == 0 || !validateTerrainLodSettings(terrain.lodSettings)
				|| !std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z)
				|| !std::isfinite(extents.x) || !std::isfinite(extents.y) || !std::isfinite(extents.z)
				|| extents.x < 0 || extents.y < 0 || extents.z < 0
				|| metadata->getDescription().Width != static_cast<std::uint64_t>(terrain.chunkCount) * TerrainGpuMeshData::CHUNK_METADATA_STRIDE
				|| vertexView.BufferLocation != vertices->get()->GetGPUVirtualAddress()
				|| terrain.vertexCount == 0
				|| vertexView.StrideInBytes != sizeof(ModelVertex)
				|| vertexView.SizeInBytes != static_cast<std::uint64_t>(terrain.vertexCount) * sizeof(ModelVertex)
				|| vertexView.SizeInBytes > vertices->getDescription().Width
				|| indexView.BufferLocation != indices->get()->GetGPUVirtualAddress()
				|| indexView.Format != DXGI_FORMAT_R32_UINT
				|| indexView.SizeInBytes != indices->getDescription().Width
				|| terrain.indexCount == 0 || terrain.indexCount > indexView.SizeInBytes / sizeof(std::uint32_t))
			{
				LOG_ERROR("[TerrainDraw] Invalid GPU terrain resources or buffer views.");
				return false;
			}
			for (ID3D12Resource* resource : { vertices->get(), indices->get(), metadata->get() })
			{
				Microsoft::WRL::ComPtr<ID3D12Device> owner;
				if (FAILED(resource->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != &device)
				{
					LOG_ERROR("[TerrainDraw] GPU terrain resource belongs to another device.");
					return false;
				}
			}
			return true;
		}

		/**
		 * @brief モデル頂点の入力レイアウト
		 * @details
		 * - POSITION: float3
		 * - NORMAL: float3
		 * - TANGENT: float3
		 * - BITANGENT: float3
		 * - COLOR: float4
		 * - TEXCOORD: float2
		 * - BLENDINDICES: uint4 (16bit each)
		 * - BLENDWEIGHT: float4
		 */
		constexpr std::array MODEL_INPUT_LAYOUT = {
			D3D12_INPUT_ELEMENT_DESC{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, static_cast<UINT>(offsetof(ModelVertex, position)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			D3D12_INPUT_ELEMENT_DESC{ "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, static_cast<UINT>(offsetof(ModelVertex, normal)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			D3D12_INPUT_ELEMENT_DESC{ "TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, static_cast<UINT>(offsetof(ModelVertex, tangent)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			D3D12_INPUT_ELEMENT_DESC{ "BITANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, static_cast<UINT>(offsetof(ModelVertex, bitangent)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			D3D12_INPUT_ELEMENT_DESC{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, static_cast<UINT>(offsetof(ModelVertex, color)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			D3D12_INPUT_ELEMENT_DESC{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, static_cast<UINT>(offsetof(ModelVertex, texCoord)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			D3D12_INPUT_ELEMENT_DESC{ "BLENDINDICES", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, static_cast<UINT>(offsetof(ModelVertex, boneIndices)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			D3D12_INPUT_ELEMENT_DESC{ "BLENDWEIGHT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, static_cast<UINT>(offsetof(ModelVertex, boneWeights)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			D3D12_INPUT_ELEMENT_DESC{ "TEXCOORD", 4, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			D3D12_INPUT_ELEMENT_DESC{ "TEXCOORD", 5, DXGI_FORMAT_R32_FLOAT, 1, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		};

		bool colorsEqual(const Color& left, const Color& right) noexcept
		{
			return left.x == right.x && left.y == right.y
				&& left.z == right.z && left.w == right.w;
		}

		float halton(const std::uint32_t index, const std::uint32_t base) noexcept
		{
			float value = 0.0f;
			float fraction = 1.0f;
			std::uint32_t remaining = index;
			while (remaining > 0)
			{
				fraction /= static_cast<float>(base);
				value += fraction * static_cast<float>(remaining % base);
				remaining /= base;
			}
			return value;
		}

		std::array<std::uint32_t, 2> estimateFsr3RenderSize(
			const std::uint32_t displayWidth, const std::uint32_t displayHeight,
			const Fsr3QualityMode qualityMode) noexcept
		{
			float scale = 1.5f;
			switch (qualityMode)
			{
			case Fsr3QualityMode::Balanced:
				scale = 1.7f;
				break;
			case Fsr3QualityMode::Performance:
				scale = 2.0f;
				break;
			case Fsr3QualityMode::UltraPerformance:
				scale = 3.0f;
				break;
			case Fsr3QualityMode::Quality:
			default:
				break;
			}
			return {
				std::max(1u, static_cast<std::uint32_t>(static_cast<float>(displayWidth) / scale)),
				std::max(1u, static_cast<std::uint32_t>(static_cast<float>(displayHeight) / scale)),
			};
		}

		bool isFullScreenViewport(const CameraViewport& viewport) noexcept
		{
			constexpr float tolerance = 0.0001f;
			return std::abs(viewport.x) <= tolerance && std::abs(viewport.y) <= tolerance
				&& std::abs(viewport.width - 1.0f) <= tolerance
				&& std::abs(viewport.height - 1.0f) <= tolerance;
		}
	}

	bool DX12Renderer::initialize(const HWND hwnd, const std::uint32_t width, const std::uint32_t height,
		const ExecutionMode mode, const bool enableRuntimeUi)
	{
		if (hwnd == nullptr || width == 0 || height == 0)
			return false;

		if (!finalize())
			return false;
		m_mode = mode;
		m_runtimeUiEnabled = enableRuntimeUi;

		const auto rollbackInitialization = [this]
			{
				if (!finalize())
					LOG_CRITICAL("[DX12] Renderer初期化失敗後のリソース解放に失敗しました");
			};

		DX12DeviceConfig deviceConfig{};
#if defined(_DEBUG)
		deviceConfig.enableDebugLayer = true;
		deviceConfig.enableGpuBasedValidation = true;
		deviceConfig.enableDxgiDebug = true;
#endif
		if (!m_device.initialize(deviceConfig))
			return false;

		if (!m_directQueue.initialize(*m_device.get(), DX12CommandQueueType::DIRECT)
			|| !m_directFence.initialize(*m_device.get())
			|| !m_shaderVisibleDescriptorHeaps.initialize(*m_device.get(), m_directFence)
			|| !TextureManager::instance().initialize(m_device, m_directQueue, m_directFence,
				m_shaderVisibleDescriptorHeaps)
			|| !m_modelGpuCache.initialize(m_device, m_directFence)
			|| !m_materialGpuCache.initialize(m_device, m_directFence)
			|| !DebugPrimitive::instance().initialize(m_device, m_directFence,
				m_shaderVisibleDescriptorHeaps)
			|| !m_particleRenderer.initialize(m_device, m_directFence, m_shaderVisibleDescriptorHeaps))
		{
			rollbackInitialization();
			return false;
		}
		auto& samplerHeap = m_shaderVisibleDescriptorHeaps.samplerHeap();
		const auto iblSamplerAllocation = samplerHeap.allocate();
		if (!iblSamplerAllocation || !iblSamplerAllocation->gpu)
		{
			LOG_ERROR("[Image Based Light] Cannot allocate the shared sampler descriptor.");
			if (iblSamplerAllocation && !samplerHeap.release(iblSamplerAllocation->cpu.index))
				LOG_ERROR("[Image Based Light] Cannot release the invalid sampler allocation.");
			rollbackInitialization();
			return false;
		}
		m_iblSampler = *iblSamplerAllocation;
		const D3D12_SAMPLER_DESC iblSampler{
			.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
			.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
			.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
			.MaxAnisotropy = 1,
			.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
			.MaxLOD = D3D12_FLOAT32_MAX,
		};
		m_device.get()->CreateSampler(&iblSampler, m_iblSampler->cpu.native);
		const auto materialSamplerAllocation = samplerHeap.allocate();
		if (!materialSamplerAllocation || !materialSamplerAllocation->gpu)
		{
			LOG_ERROR("[Material] Cannot allocate the shared wrap sampler descriptor.");
			if (materialSamplerAllocation && !samplerHeap.release(materialSamplerAllocation->cpu.index))
				LOG_ERROR("[Material] Cannot release the invalid sampler allocation.");
			rollbackInitialization();
			return false;
		}
		m_materialSampler = *materialSamplerAllocation;
		const D3D12_SAMPLER_DESC materialSampler{
			.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP,
			.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP,
			.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP,
			.MaxAnisotropy = 1,
			.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
			.MaxLOD = D3D12_FLOAT32_MAX,
		};
		m_device.get()->CreateSampler(&materialSampler, m_materialSampler->cpu.native);
		const auto shadowSamplerAllocation = samplerHeap.allocate();
		if (!shadowSamplerAllocation || !shadowSamplerAllocation->gpu)
		{
			LOG_ERROR("[Shadow] Cannot allocate the shared comparison sampler descriptor.");
			if (shadowSamplerAllocation && !samplerHeap.release(shadowSamplerAllocation->cpu.index))
				LOG_ERROR("[Shadow] Cannot release the invalid sampler allocation.");
			rollbackInitialization();
			return false;
		}
		m_shadowSampler = *shadowSamplerAllocation;
		const D3D12_SAMPLER_DESC shadowSampler{
			.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT,
			.AddressU = D3D12_TEXTURE_ADDRESS_MODE_BORDER,
			.AddressV = D3D12_TEXTURE_ADDRESS_MODE_BORDER,
			.AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER,
			.MaxAnisotropy = 1,
			.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL,
			.BorderColor = { 1.0f, 1.0f, 1.0f, 1.0f },
			.MaxLOD = D3D12_FLOAT32_MAX,
		};
		m_device.get()->CreateSampler(&shadowSampler, m_shadowSampler->cpu.native);
		constexpr std::array iblPaths{
			"Assets/IBL/Kloppenheim06/irradiance.dds",
			"Assets/IBL/Kloppenheim06/prefiltered.dds",
			"Assets/IBL/Kloppenheim06/brdf.dds",
			"Assets/IBL/Kloppenheim06/environment.dds",
		};
		const TextureLoadDesc iblLoadDesc{ .colorSpace = TextureColorSpace::Linear, .generateMips = false };
		for (std::size_t index = 0; index < iblPaths.size(); ++index)
		{
			const TextureHandle handle = TextureManager::instance().load(iblPaths[index], iblLoadDesc);
			const Texture* texture = TextureManager::instance().get(handle);
			const TextureResourceInfo* info = texture != nullptr ? texture->getResourceInfo() : nullptr;
			const TextureType expectedType = index == 2 ? TextureType::Texture2D : TextureType::TextureCube;
			if (info == nullptr || info->type != expectedType || info->format != DXGI_FORMAT_R16G16B16A16_FLOAT
				|| info->srvIndex == TextureHandle::INVALID_INDEX
				|| (index == 1 && info->mipLevels < 2))
			{
				LOG_ERROR("[Image Based Light] Invalid or missing baked resource: {}", iblPaths[index]);
				rollbackInitialization();
				return false;
			}
			m_imageBasedLightDescriptorIndices[index] = info->srvIndex;
			if (index == 1)
				m_sssrEnvironmentTexture = handle;
			else if (index == 2)
				m_sssrBrdfTexture = handle;
		}
		if (!m_postProcess.initialize(*m_device.get(), m_directFence, m_shaderVisibleDescriptorHeaps))
		{
			rollbackInitialization();
			return false;
		}

		if (!m_gpuProfiler.initialize(*m_device.get(), *m_directQueue.get(), m_directFence)
			|| !m_particleGpuProfiler.initialize(*m_device.get(), *m_directQueue.get(), m_directFence))
		{
			rollbackInitialization();
			return false;
		}

		DX12SwapChainConfig swapChainConfig{};
		swapChainConfig.bufferCount = FRAME_COUNT;
		if (!m_swapChain.initialize(
			*m_device.get(),
			*m_device.getFactory(),
			*m_directQueue.get(),
			hwnd,
			width,
			height,
			swapChainConfig))
		{
			rollbackInitialization();
			return false;
		}

		if (!m_gameRtvHeap.initialize(*m_device.get(), {
				.type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
				.capacity = 8,
				.shaderVisible = false,
			})
			|| !m_dsvHeap.initialize(*m_device.get(), {
				.type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
				.capacity = 2 + SHADOW_CASCADE_COUNT,
				.shaderVisible = false,
				})
				|| !createGameRenderTarget(width, height, m_cameraClearColor)
			|| !createDepthBuffer(width, height)
			|| !createDeferredRenderTargets(width, height)
			|| !createShadowMap())
		{
			rollbackInitialization();
			return false;
		}

		for (std::uint32_t frame = 0; frame < FRAME_COUNT; ++frame)
		{
			if (!m_presentationLists[frame].initialize(*m_device.get(), DX12CommandQueueType::DIRECT))
			{
				rollbackInitialization();
				return false;
			}
			if (!m_lightingBuffers[frame].initialize(*m_device.get(), m_directFence,
				(sizeof(LightingConstants) + 255u) & ~std::size_t{ 255 }))
			{
				rollbackInitialization();
				return false;
			}
			if (!m_deferredConstantsBuffers[frame].initialize(*m_device.get(), m_directFence,
				(sizeof(DeferredPassConstants) + 255u) & ~std::size_t{ 255 }))
			{
				rollbackInitialization();
				return false;
			}
			if (!m_commandLists[frame].initialize(*m_device.get(), DX12CommandQueueType::DIRECT)
				|| !m_finishCommandLists[frame].initialize(*m_device.get(), DX12CommandQueueType::DIRECT)
				|| !m_queryCommandLists[frame].initialize(*m_device.get(), DX12CommandQueueType::DIRECT)
				|| !m_deferredLightingCommandLists[frame].initialize(*m_device.get(), DX12CommandQueueType::DIRECT))
			{
				rollbackInitialization();
				return false;
			}
		}

		if (enableRuntimeUi && !m_runtimeUi.initialize(*m_device.get(), *m_directQueue.get()))
		{
			rollbackInitialization();
			return false;
		}
		if (mode == ExecutionMode::Editor)
		{
			m_imguiSystem = std::make_unique<ImGuiSystem>();
			if (!m_imguiSystem->initialize(*m_device.get(), *m_directQueue.get(), hwnd,
				m_shaderVisibleDescriptorHeaps)
				|| !m_imguiSystem->updateGameTextureView(*m_device.get(), *m_gameRenderTarget.get()))
			{
				rollbackInitialization();
				return false;
			}
		}

		if (!m_shaderManager.initialize(
			mode == ExecutionMode::Runtime ? ShaderMode::Runtime : ShaderMode::Development,
			"Assets/Shaders",
			[this](ShaderID /*id*/) { m_psoRebuildPending = true; }))
		{
			LOG_ERROR("[DX12] ShaderManager の初期化に失敗しました");
			rollbackInitialization();
			return false;
		}

		const ShaderCompileDesc modelVertexShaderDesc{
			.sourcePath = "Assets/Shaders/Model.hlsl",
			.outputPath = "Assets/Shaders/Compiled/Model_vsMain_vs.cso",
			.entryPoint = "vsMain",
			.stage = ShaderStage::Vertex,
			.shaderModel = ShaderModel::SM_6_6,
			.languageVersion = HlslLanguageVersion::Hlsl2021,
			.debug = true,
			.optimize = true,
		};
		const ShaderCompileDesc modelPixelShaderDesc{
			.sourcePath = "Assets/Shaders/Model.hlsl",
			.outputPath = "Assets/Shaders/Compiled/Model_psMain_ps.cso",
			.entryPoint = "psMain",
			.stage = ShaderStage::Pixel,
			.shaderModel = ShaderModel::SM_6_6,
			.languageVersion = HlslLanguageVersion::Hlsl2021,
			.debug = true,
			.optimize = true,
		};
		m_modelVertexShaderID = m_shaderManager.registerShader(modelVertexShaderDesc);
		ShaderCompileDesc skinningComputeShaderDesc = modelVertexShaderDesc;
		skinningComputeShaderDesc.outputPath = "Assets/Shaders/Compiled/Model_csSkinning_cs.cso";
		skinningComputeShaderDesc.entryPoint = "csSkinning";
		skinningComputeShaderDesc.stage = ShaderStage::Compute;
		m_skinningComputeShaderID = m_shaderManager.registerShader(skinningComputeShaderDesc);
		m_modelPixelShaderID = m_shaderManager.registerShader(modelPixelShaderDesc);
		ShaderCompileDesc alphaTestPixelShaderDesc = modelPixelShaderDesc;
		alphaTestPixelShaderDesc.outputPath = "Assets/Shaders/Compiled/Model_psAlphaTest_ps.cso";
		alphaTestPixelShaderDesc.entryPoint = "psAlphaTest";
		m_alphaTestPixelShaderID = m_shaderManager.registerShader(alphaTestPixelShaderDesc);
		ShaderCompileDesc gbufferPixelShaderDesc = modelPixelShaderDesc;
		gbufferPixelShaderDesc.outputPath = "Assets/Shaders/Compiled/Model_psGBuffer_ps.cso";
		gbufferPixelShaderDesc.entryPoint = "psGBuffer";
		m_gbufferPixelShaderID = m_shaderManager.registerShader(gbufferPixelShaderDesc);
		gbufferPixelShaderDesc.outputPath = "Assets/Shaders/Compiled/Model_psGBufferAlphaTest_ps.cso";
		gbufferPixelShaderDesc.entryPoint = "psGBufferAlphaTest";
		m_gbufferAlphaTestPixelShaderID = m_shaderManager.registerShader(gbufferPixelShaderDesc);
		ShaderCompileDesc depthAlphaTestPixelShaderDesc = modelPixelShaderDesc;
		depthAlphaTestPixelShaderDesc.outputPath = "Assets/Shaders/Compiled/Model_psDepthAlphaTest_ps.cso";
		depthAlphaTestPixelShaderDesc.entryPoint = "psDepthAlphaTest";
		m_depthAlphaTestPixelShaderID = m_shaderManager.registerShader(depthAlphaTestPixelShaderDesc);
		const ShaderCompileDesc deferredVertexShaderDesc{
			.sourcePath = "Assets/Shaders/Deferred.hlsl",
			.outputPath = "Assets/Shaders/Compiled/Deferred_vsMain_vs.cso",
			.entryPoint = "vsMain",
			.stage = ShaderStage::Vertex,
			.shaderModel = ShaderModel::SM_6_6,
			.languageVersion = HlslLanguageVersion::Hlsl2021,
			.debug = true,
			.optimize = true,
		};
		m_deferredVertexShaderID = m_shaderManager.registerShader(deferredVertexShaderDesc);
		const ShaderCompileDesc deferredComputeShaderDesc{
			.sourcePath = "Assets/Shaders/Deferred.hlsl",
			.outputPath = "Assets/Shaders/Compiled/Deferred_csLighting_cs.cso",
			.entryPoint = "csLighting",
			.stage = ShaderStage::Compute,
			.shaderModel = ShaderModel::SM_6_6,
			.languageVersion = HlslLanguageVersion::Hlsl2021,
			.debug = true,
			.optimize = true,
		};
		m_deferredLightingComputeShaderID = m_shaderManager.registerShader(deferredComputeShaderDesc);
		ShaderCompileDesc sssrEnvironmentDesc = deferredComputeShaderDesc;
		sssrEnvironmentDesc.sourcePath = "Assets/Shaders/SssrEnvironment.hlsl";
		sssrEnvironmentDesc.outputPath = "Assets/Shaders/Compiled/SssrEnvironment_csMain_cs.cso";
		sssrEnvironmentDesc.entryPoint = "csMain";
		m_sssrEnvironmentShaderID = m_shaderManager.registerShader(sssrEnvironmentDesc);
		ShaderCompileDesc deferredPixelShaderDesc = deferredComputeShaderDesc;
		deferredPixelShaderDesc.outputPath = "Assets/Shaders/Compiled/Deferred_psDebug_ps.cso";
		deferredPixelShaderDesc.entryPoint = "psDebug";
		deferredPixelShaderDesc.stage = ShaderStage::Pixel;
		m_deferredDebugPixelShaderID = m_shaderManager.registerShader(deferredPixelShaderDesc);
		ShaderCompileDesc postProcessDesc = deferredVertexShaderDesc;
		postProcessDesc.sourcePath = "Assets/Shaders/PostProcess.hlsl";
		postProcessDesc.outputPath = "Assets/Shaders/Compiled/PostProcess_vsMain_vs.cso";
		m_postProcessVertexShaderID = m_shaderManager.registerShader(postProcessDesc);
		postProcessDesc.stage = ShaderStage::Pixel;
		postProcessDesc.entryPoint = "psToneMapping";
		postProcessDesc.outputPath = "Assets/Shaders/Compiled/PostProcess_psToneMapping_ps.cso";
		m_postProcessToneMappingShaderID = m_shaderManager.registerShader(postProcessDesc);
		postProcessDesc.entryPoint = "psOutput";
		postProcessDesc.outputPath = "Assets/Shaders/Compiled/PostProcess_psOutput_ps.cso";
		m_postProcessOutputShaderID = m_shaderManager.registerShader(postProcessDesc);
		postProcessDesc.sourcePath = "Assets/Shaders/PostProcessEffects.hlsl";
		for (std::size_t index = 0; index < POST_PROCESS_BUILTIN_ENTRIES.size(); ++index)
		{
			postProcessDesc.entryPoint = POST_PROCESS_BUILTIN_ENTRIES[index];
			postProcessDesc.outputPath = std::filesystem::path("Assets\\Shaders\\Compiled")
				/ (std::string("PostProcessEffects_") + POST_PROCESS_BUILTIN_ENTRIES[index] + "_ps.cso");
			m_postProcessBuiltinShaderIDs[index] = m_shaderManager.registerShader(postProcessDesc);
		}
		postProcessDesc.sourcePath = "Assets/Shaders/Bloom.hlsl";
		postProcessDesc.stage = ShaderStage::Compute;
		for (std::size_t index = 0; index < POST_PROCESS_BLOOM_ENTRIES.size(); ++index)
		{
			postProcessDesc.entryPoint = POST_PROCESS_BLOOM_ENTRIES[index];
			postProcessDesc.outputPath = std::filesystem::path("Assets\\Shaders\\Compiled")
				/ (std::string("Bloom_") + POST_PROCESS_BLOOM_ENTRIES[index] + "_cs.cso");
			m_postProcessBloomShaderIDs[index] = m_shaderManager.registerShader(postProcessDesc);
		}
		postProcessDesc.sourcePath = "Assets/Shaders/LightShafts.hlsl";
		postProcessDesc.outputPath = "Assets/Shaders/Compiled/LightShafts_csLightShafts_cs.cso";
		postProcessDesc.entryPoint = "csLightShafts";
		m_lightShaftsComputeShaderID = m_shaderManager.registerShader(postProcessDesc);
		postProcessDesc.outputPath = "Assets/Shaders/Compiled/LightShafts_psLightShaftsFallback_ps.cso";
		postProcessDesc.entryPoint = "psLightShaftsFallback";
		postProcessDesc.stage = ShaderStage::Pixel;
		m_lightShaftsFallbackShaderID = m_shaderManager.registerShader(postProcessDesc);
		postProcessDesc.sourcePath = "Assets/Shaders/AutoExposure.hlsl";
		postProcessDesc.outputPath = "Assets/Shaders/Compiled/AutoExposure_csAutoExposure_cs.cso";
		postProcessDesc.entryPoint = "csAutoExposure";
		postProcessDesc.stage = ShaderStage::Compute;
		m_autoExposureComputeShaderID = m_shaderManager.registerShader(postProcessDesc);
		const ShaderCompileDesc debugVertexShaderDesc{
			.sourcePath = "Assets/Shaders/DebugPrimitive.hlsl",
			.outputPath = "Assets/Shaders/Compiled/DebugPrimitive_vsMain_vs.cso",
			.entryPoint = "vsMain",
			.stage = ShaderStage::Vertex,
			.shaderModel = ShaderModel::SM_6_6,
			.languageVersion = HlslLanguageVersion::Hlsl2021,
			.debug = true,
			.optimize = true,
		};
		const ShaderCompileDesc debugPixelShaderDesc{
			.sourcePath = "Assets/Shaders/DebugPrimitive.hlsl",
			.outputPath = "Assets/Shaders/Compiled/DebugPrimitive_psMain_ps.cso",
			.entryPoint = "psMain",
			.stage = ShaderStage::Pixel,
			.shaderModel = ShaderModel::SM_6_6,
			.languageVersion = HlslLanguageVersion::Hlsl2021,
			.debug = true,
			.optimize = true,
		};
		m_debugVertexShaderID = m_shaderManager.registerShader(debugVertexShaderDesc);
		ShaderCompileDesc debugShapeVertexShaderDesc = debugVertexShaderDesc;
		debugShapeVertexShaderDesc.outputPath = "Assets/Shaders/Compiled/DebugPrimitive_vsShape_vs.cso";
		debugShapeVertexShaderDesc.entryPoint = "vsShape";
		m_debugShapeVertexShaderID = m_shaderManager.registerShader(debugShapeVertexShaderDesc);
		m_debugPixelShaderID = m_shaderManager.registerShader(debugPixelShaderDesc);
		ShaderCompileDesc particleShaderDesc = debugVertexShaderDesc;
		particleShaderDesc.sourcePath = "Assets/Shaders/Particles.hlsl";
		particleShaderDesc.outputPath = "Assets/Shaders/Compiled/Particles_vsMain_vs.cso";
		m_particleVertexShaderID = m_shaderManager.registerShader(particleShaderDesc);
		particleShaderDesc.stage = ShaderStage::Pixel;
		particleShaderDesc.entryPoint = "psMain";
		particleShaderDesc.outputPath = "Assets/Shaders/Compiled/Particles_psMain_ps.cso";
		m_particlePixelShaderID = m_shaderManager.registerShader(particleShaderDesc);
		particleShaderDesc.entryPoint = "csSimulate";
		particleShaderDesc.stage = ShaderStage::Compute;
		particleShaderDesc.outputPath = "Assets/Shaders/Compiled/Particles_csSimulate_cs.cso";
		m_particleSimulationShaderID = m_shaderManager.registerShader(particleShaderDesc);
		particleShaderDesc.entryPoint = "csCompact";
		particleShaderDesc.outputPath = "Assets/Shaders/Compiled/Particles_csCompact_cs.cso";
		m_particleCompactionShaderID = m_shaderManager.registerShader(particleShaderDesc);
		particleShaderDesc.entryPoint = "csSortParticles";
		particleShaderDesc.outputPath = "Assets/Shaders/Compiled/Particles_csSortParticles_cs.cso";
		m_particleSortShaderID = m_shaderManager.registerShader(particleShaderDesc);
		particleShaderDesc.stage = ShaderStage::Vertex;
		particleShaderDesc.entryPoint = "vsSorted";
		particleShaderDesc.outputPath = "Assets/Shaders/Compiled/Particles_vsSorted_vs.cso";
		m_particleSortedVertexShaderID = m_shaderManager.registerShader(particleShaderDesc);
		particleShaderDesc.stage = ShaderStage::Pixel;
		particleShaderDesc.entryPoint = "psSorted";
		particleShaderDesc.outputPath = "Assets/Shaders/Compiled/Particles_psSorted_ps.cso";
		m_particleSortedPixelShaderID = m_shaderManager.registerShader(particleShaderDesc);
		const ShaderCompileDesc hizShaderDesc{
			.sourcePath = "Assets/Shaders/HiZ.hlsl",
			.outputPath = "Assets/Shaders/Compiled/HiZ_csMain_cs.cso",
			.entryPoint = "csMain",
			.stage = ShaderStage::Compute,
			.debug = true,
			.optimize = true,
		};
		m_hizShaderID = m_shaderManager.registerShader(hizShaderDesc);
		ShaderCompileDesc occlusionShaderDesc = hizShaderDesc;
		occlusionShaderDesc.sourcePath = "Assets/Shaders/Occlusion.hlsl";
		occlusionShaderDesc.outputPath = "Assets/Shaders/Compiled/Occlusion_csMain_cs.cso";
		m_occlusionShaderID = m_shaderManager.registerShader(occlusionShaderDesc);

		if (!m_shaderManager.loadAll())
		{
			LOG_ERROR("[DX12] Shader CSO のロードに失敗しました");
			rollbackInitialization();
			return false;
		}

		if (!rebuildGraphicsPipelines())
		{
			rollbackInitialization();
			return false;
		}
		if (!TerrainGpuNoise::instance().initialize(*m_device.get())
			|| !TerrainGpuMesh::instance().initialize(*m_device.get()))
		{
			rollbackInitialization();
			return false;
		}

		m_frameFenceValues.fill(0);
		m_lastSubmittedFenceValue = 0;
		m_renderWidth = width;
		m_renderHeight = height;
		m_requestedGameWidth = width;
		m_requestedGameHeight = height;
		return true;
	}

	bool DX12Renderer::prepareTerrainModel(const ModelHandle model,
		const std::shared_ptr<const TerrainGpuMeshData>& gpuMesh)
	{
		if (gpuMesh)
		{
			if (!m_device.get())
			{
				LOG_ERROR("[Renderer] Cannot prepare GPU terrain without an initialized device.");
				return false;
			}
			return validateTerrainDrawResources(*gpuMesh, *m_device.get());
		}
		if (!m_modelGpuCache.getOrCreate(model))
		{
			LOG_ERROR("[Renderer] Failed to prepare terrain model {}:{}.", model.index, model.generation);
			return false;
		}
		return true;
	}

	bool DX12Renderer::finalize()
	{
		TerrainGenerationQueue::instance().shutdown();
		if (!TerrainGpuMesh::instance().shutdown())
			return false;
		if (!TerrainGpuNoise::instance().shutdown())
			return false;
		if (m_lastSubmittedFenceValue != 0 && !m_directFence.waitOnCpu(m_lastSubmittedFenceValue))
			return false;
		if (!m_fsr3Upscaler.finalize())
			return false;
		if (!m_cacao.finalize())
			return false;
		if (!m_sssr.finalize())
			return false;
		if (!m_postProcess.finalize())
			return false;
		m_postProcessRecorded = false;
		m_runtimeUi.finalize();
		for (auto& list : m_presentationLists)
			list.finalize();

		if (m_imguiSystem != nullptr)
		{
			m_imguiSystem->finalize();
			m_imguiSystem.reset();
		}

		if (!m_swapChain.finalize(m_directFence, m_lastSubmittedFenceValue))
			return false;
		if (!m_gpuProfiler.finalize())
			return false;
		if (!m_particleGpuProfiler.finalize())
			return false;

		m_depthBuffer.finalize();
		for (DX12Resource& target : m_gbufferTargets)
			target.finalize();
		m_deferredLightingTarget.finalize();
		for (auto& buffer : m_lightingBuffers)
			if (!buffer.finalize())
				return false;
		for (auto& buffer : m_deferredConstantsBuffers)
			if (!buffer.finalize())
				return false;
		for (auto& view : m_gbufferShaderViews)
		{
			if (view)
			{
				if (!TextureManager::instance().getDescriptorHeap().release(view->cpu.index))
					LOG_ERROR("[Renderer] Failed to release a G-Buffer SRV descriptor.");
				view.reset();
			}
		}
		if (m_depthShaderView)
		{
			if (!TextureManager::instance().getDescriptorHeap().release(m_depthShaderView->cpu.index))
				LOG_ERROR("[Renderer] Failed to release the depth SRV descriptor.");
			m_depthShaderView.reset();
		}
		if (m_deferredLightingShaderView)
		{
			if (!TextureManager::instance().getDescriptorHeap().release(m_deferredLightingShaderView->cpu.index))
				LOG_ERROR("[Renderer] Failed to release the HDR lighting SRV descriptor.");
			m_deferredLightingShaderView.reset();
		}
		if (m_deferredLightingUnorderedView)
		{
			if (!TextureManager::instance().getDescriptorHeap().release(m_deferredLightingUnorderedView->cpu.index))
				LOG_ERROR("[Renderer] Failed to release the HDR lighting UAV descriptor.");
			m_deferredLightingUnorderedView.reset();
		}
		if (m_shadowSrv)
		{
			TextureManager::instance().getDescriptorHeap().release(m_shadowSrv->cpu.index);
			m_shadowSrv.reset();
		}
		m_gameRenderTarget.finalize();
		m_shadowMap.finalize();
		m_gameRtvHeap.finalize();
		m_dsvHeap.finalize();
		m_gameRenderTargetView = {};
		m_gbufferRenderTargetViews = {};
		m_deferredLightingRenderTargetView = {};
		m_depthStencilView = {};
		m_depthReadOnlyStencilView = {};
		m_shadowDepthStencilViews = {};

		ModelRenderSubmissionQueue::instance().clear();
		m_modelRenderQueue.clear();
		m_modelSubmissions.clear();
		for (auto& resources : m_terrainFrameResources)
			resources.clear();
		for (auto& resources : m_vegetationFrameResources)
			resources.clear();
		for (auto& buffer : m_vegetationArgumentBuffers)
			buffer.finalize();
		for (auto& buffer : m_vegetationArgumentUploads)
			if (!buffer.finalize())
				return false;
		m_vegetationSignature.Reset();
		if (!m_particleRenderer.finalize())
			return false;
		if (!DebugPrimitive::instance().finalize())
			return false;
		if (!m_modelGpuCache.finalize())
			return false;
		for (auto& frameBuffers : m_skinningPaletteBuffers)
		{
			for (auto& buffer : frameBuffers)
				if (!buffer->finalize())
					return false;
			frameBuffers.clear();
		}
		m_skinningPaletteBufferCursors.fill(0);
		for (auto& frameBuffers : m_cachedSkinningBuffers)
			frameBuffers.clear();
		m_cachedSkinningBufferCursors.fill(0);
		for (DX12UploadBuffer& buffer : m_modelInstanceBuffers)
			if (!buffer.finalize())
				return false;
		m_modelInstanceConstants.clear();
		m_previousObjectWorldMatrices.clear();
		m_currentObjectWorldMatrices.clear();
		m_previousSkinningPalettes.clear();
		m_currentSkinningPalettes.clear();
		m_animatedMeshBounds.clear();
		for (DX12GpuOcclusionCulling& culling : m_occlusionCulling)
			if (!culling.finalize())
				return false;
		for (DX12TerrainLodSelection& selection : m_terrainLodSelection)
			if (!selection.finalize())
				return false;
		if (!m_materialGpuCache.finalize())
			return false;
		if (m_iblSampler)
		{
			if (!m_shaderVisibleDescriptorHeaps.samplerHeap().release(m_iblSampler->cpu.index))
			{
				LOG_ERROR("[Image Based Light] Cannot release the shared sampler descriptor.");
				return false;
			}
			m_iblSampler.reset();
		}
		if (m_materialSampler)
		{
			if (!m_shaderVisibleDescriptorHeaps.samplerHeap().release(m_materialSampler->cpu.index))
			{
				LOG_ERROR("[Material] Cannot release the shared wrap sampler descriptor.");
				return false;
			}
			m_materialSampler.reset();
		}
		if (m_shadowSampler)
		{
			if (!m_shaderVisibleDescriptorHeaps.samplerHeap().release(m_shadowSampler->cpu.index))
			{
				LOG_ERROR("[Shadow] Cannot release the shared sampler descriptor.");
				return false;
			}
			m_shadowSampler.reset();
		}
		if (!TextureManager::instance().finalize())
			return false;
		if (!m_shaderVisibleDescriptorHeaps.finalize())
			return false;
		m_imageBasedLightDescriptorIndices = {};
		m_imageBasedLightDescriptorIndices = {};

		m_transparentModelPipeline.finalize();
		m_deferredTransparentModelPipeline.finalize();
		m_gbufferAlphaTestModelPipeline.finalize();
		m_gbufferModelPipeline.finalize();
		m_deferredLightingPipeline.finalize();
		m_sssrEnvironmentPipeline.finalize();
		m_deferredDebugPipeline.finalize();
		m_alphaTestModelPipeline.finalize();
		m_depthOnlyModelPipeline.finalize();
		m_depthAlphaTestModelPipeline.finalize();
		m_modelPipeline.finalize();
		m_skinningPipeline.finalize();
		m_occlusionPipeline.finalize();
		m_hizPipeline.finalize();
		m_shaderManager.shutdown();
		m_modelVertexShaderID = 0;
		m_skinningComputeShaderID = 0;
		m_modelPixelShaderID = 0;
		m_alphaTestPixelShaderID = 0;
		m_depthAlphaTestPixelShaderID = 0;
		m_gbufferPixelShaderID = 0;
		m_gbufferAlphaTestPixelShaderID = 0;
		m_deferredVertexShaderID = 0;
		m_deferredLightingComputeShaderID = 0;
		m_sssrEnvironmentShaderID = 0;
		m_deferredDebugPixelShaderID = 0;
		m_postProcessVertexShaderID = 0;
		m_postProcessToneMappingShaderID = 0;
		m_postProcessOutputShaderID = 0;
		m_postProcessBuiltinShaderIDs.fill(0);
		m_postProcessBloomShaderIDs.fill(0);
		m_lightShaftsComputeShaderID = 0;
		m_lightShaftsFallbackShaderID = 0;
		m_autoExposureComputeShaderID = 0;
		m_debugVertexShaderID = 0;
		m_debugShapeVertexShaderID = 0;
		m_debugPixelShaderID = 0;
		m_particleVertexShaderID = 0;
		m_particlePixelShaderID = 0;
		m_particleSimulationShaderID = 0;
		m_particleCompactionShaderID = 0;
		m_particleSortShaderID = 0;
		m_particleSortedVertexShaderID = 0;
		m_particleSortedPixelShaderID = 0;
		m_occlusionShaderID = 0;
		m_hizShaderID = 0;
		m_psoRebuildPending = false;
		for (DX12CommandList& commandList : m_commandLists)
			commandList.finalize();
		for (DX12CommandList& commandList : m_finishCommandLists)
			commandList.finalize();
		for (DX12CommandList& commandList : m_queryCommandLists)
			commandList.finalize();
		for (DX12CommandList& commandList : m_deferredLightingCommandLists)
			commandList.finalize();
		for (DX12ModelCommandRecorder& recorder : m_modelCommandRecorders)
			recorder.finalize();
		m_preparedModelDraws.clear();
		m_executionLists.clear();
		m_queryListRecorded = false;
		m_renderFailed = false;

		m_frameFenceValues.fill(0);
		m_lastSubmittedFenceValue = 0;
		m_renderWidth = 0;
		m_renderHeight = 0;
		m_deferredFrameActive = false;
		m_deferredPassRecorded = false;
		m_postProcessRecorded = false;
		m_deferredDebugView = 0;
		m_cameraPostProcess = {};
		m_frustum.reset();
		m_shadowViewProjection.reset();
		m_viewProjection = Matrix::Identity;
		m_inverseView = Matrix::Identity;
		m_inverseViewProjection = Matrix::Identity;
		m_previousViewProjection = Matrix::Identity;
		m_lastSubmittedViewProjection = Matrix::Identity;
		m_previousRenderCamera = {};
		m_currentRenderCamera = {};
		m_currentRenderSize = Vector2::Zero;
		m_previousRenderSize = Vector2::Zero;
		m_temporalAAJitterIndex = 0;
		m_hasPreviousRenderView = false;
		m_temporalAAActive = false;
		m_dofUnavailableReported = false;
		m_cameraPosition = Vector3::Zero;
		m_cameraNearClip = 0.1f;
		m_cameraFarClip = 1000.0f;
		m_cameraForward = Vector3::UnitZ;
		m_cameraViewport = {};
		m_cameraClearMode = CameraClearMode::SolidColor;
		m_cameraClearColor = Color(0.08f, 0.16f, 0.24f, 1.0f);
		m_gameRenderTargetClearColor = m_cameraClearColor;
		m_cameraCullingMask = UINT32_MAX;
		CameraRenderSubmissionQueue::instance().clear();
		m_statistics = {};
		m_frameStatistics = {};
		m_directFence.finalize();
		m_directQueue.finalize();
		m_device.finalize();
		return true;
	}

	bool DX12Renderer::render()
	{
		if (m_renderFailed)
		{
			LOG_ERROR("[Renderer] Rendering stopped after a failed frame; reinitialize the renderer before reuse.");
			return false;
		}
		m_renderFailed = true;
		const bool succeeded = renderFrame();
		m_renderFailed = !succeeded;
		return succeeded;
	}

	bool DX12Renderer::renderFrame()
	{
		if (m_device.get() == nullptr
			|| (m_mode == ExecutionMode::Editor && (m_imguiSystem == nullptr || !m_imguiSystem->isInitialized())))
			return false;

		RenderView submittedView;
		const bool hasCameraView = CameraRenderSubmissionQueue::instance().consume(submittedView);
		if (hasCameraView)
		{
			setRenderView(submittedView);
		}
		else
		{
			m_viewProjection = Matrix::Identity;
			m_inverseView = Matrix::Identity;
			m_inverseViewProjection = Matrix::Identity;
			m_cameraPosition = Vector3::Zero;
			m_cameraForward = Vector3::UnitZ;
			m_cameraNearClip = 0.1f;
			m_cameraFarClip = 1000.0f;
			m_frustum.reset();
			m_shadowViewProjection.reset();
			m_cameraViewport = {};
			m_cameraClearMode = CameraClearMode::SolidColor;
			m_cameraClearColor = Color(0.08f, 0.16f, 0.24f, 1.0f);
			m_cameraCullingMask = 0;
			m_cameraPostProcess = {};
			m_currentRenderCamera = {};
			m_currentRenderSize = Vector2::Zero;
			m_previousViewProjection = Matrix::Identity;
			m_hasPreviousRenderView = false;
			m_temporalAAActive = false;
			m_temporalAAJitterIndex = 0;
			m_fsr3FrameActive = false;
			m_fsr3JitterIndex = 0;
			m_fsr3JitterOffset = Vector2::Zero;
			m_previousObjectWorldMatrices.clear();
			m_previousSkinningPalettes.clear();
			m_currentSkinningPalettes.clear();
		}

		m_deferredFrameActive = m_deferredRenderingEnabled
			&& m_cameraClearMode != CameraClearMode::Nothing;
		m_deferredPassRecorded = false;
		m_postProcessRecorded = false;
		m_postProcess.resetStatistics();
		const bool clearsColor = m_cameraClearMode == CameraClearMode::SolidColor
			|| m_cameraClearMode == CameraClearMode::Skybox;
		const bool requestedFsr3 = m_fsr3UpscalingEnabled && m_deferredRenderingEnabled
			&& m_cameraClearMode != CameraClearMode::Nothing && m_deferredDebugView == 0;
		if (m_fsr3UpscalingEnabled && !m_deferredRenderingEnabled)
		{
			LOG_ERROR("[Renderer] FSR 3 Upscaling requires Deferred Rendering.");
			return false;
		}
		if (requestedFsr3 && !isFullScreenViewport(m_cameraViewport))
		{
			LOG_ERROR("[Renderer] FSR 3 Upscaling currently requires a full-screen camera viewport.");
			return false;
		}
		if (requestedFsr3 && (!hasCameraView || !m_cameraPostProcess.perspectiveProjection))
		{
			LOG_ERROR("[Renderer] FSR 3 Upscaling requires an active perspective camera.");
			return false;
		}

		bool waitedForGpu = false;
		const auto waitForLastFrame = [this, &waitedForGpu]() -> bool
			{
				if (m_lastSubmittedFenceValue != 0 && !m_directFence.waitOnCpu(m_lastSubmittedFenceValue))
					return false;
				waitedForGpu = true;
				return true;
			};

		if (requestedFsr3)
		{
			const auto displaySize = std::array{ m_requestedGameWidth, m_requestedGameHeight };
			const bool contextNeedsUpdate = !m_fsr3Upscaler.isInitialized()
				|| m_fsr3Upscaler.displaySize() != displaySize
				|| m_fsr3ActiveQualityMode != m_fsr3QualityMode;
			if (contextNeedsUpdate)
			{
				if (!waitForLastFrame())
					return false;
				const bool initialized = m_fsr3Upscaler.isInitialized()
					? m_fsr3Upscaler.resize(m_requestedGameWidth, m_requestedGameHeight, m_fsr3QualityMode)
					: m_fsr3Upscaler.initialize(*m_device.get(),
						TextureManager::instance().getDescriptorHeap(),
						m_requestedGameWidth, m_requestedGameHeight, m_fsr3QualityMode);
				if (!initialized)
					return false;
				m_fsr3ActiveQualityMode = m_fsr3QualityMode;
				m_fsr3JitterIndex = 0;
			}
		}
		else if (m_fsr3Upscaler.isInitialized())
		{
			if (!waitForLastFrame() || !m_fsr3Upscaler.finalize())
				return false;
		}

		const std::array<std::uint32_t, 2> desiredRenderSize = requestedFsr3
			? m_fsr3Upscaler.renderSize()
			: std::array{ m_requestedGameWidth, m_requestedGameHeight };
		const bool renderTargetNeedsResize = desiredRenderSize[0] != m_renderWidth
			|| desiredRenderSize[1] != m_renderHeight;
		const D3D12_RESOURCE_DESC gameTargetDescription = m_gameRenderTarget.get() != nullptr
			? m_gameRenderTarget.get()->GetDesc() : D3D12_RESOURCE_DESC{};
		const bool displayTargetNeedsResize = gameTargetDescription.Width != m_requestedGameWidth
			|| gameTargetDescription.Height != m_requestedGameHeight;
		const bool clearValueNeedsUpdate = clearsColor
			&& !colorsEqual(m_cameraClearColor, m_gameRenderTargetClearColor);
		if (renderTargetNeedsResize || displayTargetNeedsResize || clearValueNeedsUpdate)
		{
			if (!waitedForGpu && !waitForLastFrame())
				return false;
			if ((renderTargetNeedsResize || displayTargetNeedsResize)
				&& !m_postProcess.releaseTargets())
				return false;
			if ((displayTargetNeedsResize || clearValueNeedsUpdate)
				&& (!createGameRenderTarget(m_requestedGameWidth, m_requestedGameHeight, m_cameraClearColor)
					|| (m_imguiSystem != nullptr
						&& !m_imguiSystem->updateGameTextureView(*m_device.get(), *m_gameRenderTarget.get()))))
			{
				return false;
			}
			if (renderTargetNeedsResize
				&& (!createDepthBuffer(desiredRenderSize[0], desiredRenderSize[1])
					|| !createDeferredRenderTargets(desiredRenderSize[0], desiredRenderSize[1])))
				return false;
			m_renderWidth = desiredRenderSize[0];
			m_renderHeight = desiredRenderSize[1];
		}

		m_cacaoFrameActive = m_cacaoEnabled && m_deferredFrameActive && hasCameraView
			&& m_cameraPostProcess.perspectiveProjection && isFullScreenViewport(m_cameraViewport)
			&& m_renderWidth >= Cacao::MIN_DIMENSION && m_renderHeight >= Cacao::MIN_DIMENSION;
		m_cacaoFrameSettings = m_cacaoSettings;
		if (m_cacao.isInitialized()
			&& (!m_cacaoFrameActive || m_cacao.size() != desiredRenderSize))
		{
			if ((!waitedForGpu && !waitForLastFrame()) || !m_cacao.finalize())
				return false;
		}
		if (m_cacaoFrameActive && !m_cacao.isInitialized())
		{
			if ((!waitedForGpu && !waitForLastFrame())
				|| !m_cacao.initialize(*m_device.get(), m_shaderVisibleDescriptorHeaps,
					m_renderWidth, m_renderHeight))
				return false;
		}

		m_shaderManager.processHotReload();
		m_modelGpuCache.collectGarbage();
		m_materialGpuCache.collectGarbage();

		if (m_psoRebuildPending)
		{
			if (m_lastSubmittedFenceValue != 0 && !m_directFence.waitOnCpu(m_lastSubmittedFenceValue))
				return false;
			if (rebuildGraphicsPipelines())
			{
				LOG_INFO("[Renderer] Graphics Pipelines and Material GPU Cache successfully rebuilt via Shader Hot Reload.");
			}
			else
			{
				LOG_ERROR("[Renderer] Failed to rebuild Graphics Pipelines during Shader Hot Reload.");
			}
			m_psoRebuildPending = false;
		}

		m_lighting = LightingFrame::instance().forCamera(m_cameraPosition, m_cameraForward, m_viewProjection,
			m_inverseUnjitteredViewProjection, m_unjitteredProjection, m_cameraNearClip, m_cameraFarClip, hasCameraView);
		if (!m_iblSampler || !m_iblSampler->gpu || !m_materialSampler || !m_materialSampler->gpu
			|| !m_shadowSampler || !m_shadowSampler->gpu)
		{
			LOG_ERROR("[Renderer] A shared sampler descriptor is unavailable.");
			return false;
		}
		m_lighting.iblSamplerDescriptorIndex = m_iblSampler->gpu->index;
		m_lighting.materialSamplerDescriptorIndex = m_materialSampler->gpu->index;
		m_lighting.shadowSamplerDescriptorIndex = m_shadowSampler->gpu->index;
		m_lighting.iblTextureDescriptorIndices = m_imageBasedLightDescriptorIndices;
		if (!m_shadowSrv || !m_shadowSrv->gpu)
		{
			LOG_ERROR("[Renderer] The shared shadow-map SRV descriptor is unavailable.");
			return false;
		}
		m_lighting.shadowTextureDescriptorIndex = m_shadowSrv->gpu->index;
		const auto& lightShafts = m_lighting.lightShafts;
		m_cameraPostProcess.lightShafts = {
			lightShafts.options.x > 0.5f,
			lightShafts.options.y > 0.5f,
			Vector2(lightShafts.screenPosition.x, lightShafts.screenPosition.y),
			Vector3(lightShafts.tint.x, lightShafts.tint.y, lightShafts.tint.z),
			lightShafts.options.z,
			lightShafts.options.w,
			lightShafts.tint.w,
		};
		if (hasCameraView && LightingFrame::instance().hasShadow() && m_lighting.shadowOptions.x > 0.0f)
			m_shadowViewProjection = m_lighting.shadowViewProjection;
		else
		{
			m_shadowViewProjection.reset();
			m_lighting.shadowOptions.x = 0.0f;
		}
		std::vector<ModelHandle> usedModels;
		std::vector<MaterialHandle> usedMaterials;
		if (!buildModelRenderQueue(usedModels, usedMaterials))
			return false;
		m_sssrFrameReceivers.clear();
		for (const ModelRenderSubmission& submission : m_modelSubmissions)
			if (submission.receiveSssr && submission.objectID != 0)
				m_sssrFrameReceivers.push_back(submission.objectID);
		std::sort(m_sssrFrameReceivers.begin(), m_sssrFrameReceivers.end());
		m_sssrFrameReceivers.erase(std::unique(m_sssrFrameReceivers.begin(), m_sssrFrameReceivers.end()),
			m_sssrFrameReceivers.end());
		const bool sssrSupported = m_deferredFrameActive && hasCameraView
			&& m_cameraPostProcess.perspectiveProjection && isFullScreenViewport(m_cameraViewport)
			&& m_renderWidth >= Sssr::MIN_DIMENSION && m_renderHeight >= Sssr::MIN_DIMENSION
			&& m_deferredDebugView == 0;
		m_sssrFrameActive = sssrSupported && !m_sssrFrameReceivers.empty();
		if (!m_sssrFrameReceivers.empty() && !sssrSupported)
		{
			if (!m_sssrUnsupportedReported)
				LOG_WARNING("[SSSR] Requires a full-screen perspective Deferred view of at least 128x128.");
			m_sssrUnsupportedReported = true;
		}
		else
			m_sssrUnsupportedReported = false;
		const bool resetSssrHistory = m_sssrReceivers != m_sssrFrameReceivers
			|| m_sssr.size() != desiredRenderSize || m_cameraPostProcess.temporalHistoryReset
			|| !m_hasPreviousRenderView || m_previousRenderCamera != m_currentRenderCamera
			|| m_previousRenderSize.x != m_currentRenderSize.x || m_previousRenderSize.y != m_currentRenderSize.y
			|| m_sssrHistoryRotation != m_lighting.imageBasedLight.z;
		if (m_sssr.isInitialized() && (!m_sssrFrameActive || resetSssrHistory))
		{
			if ((!waitedForGpu && !waitForLastFrame()) || !m_sssr.finalize())
				return false;
		}
		if (m_sssrFrameActive && !m_sssr.isInitialized())
		{
			const Texture* const texture = TextureManager::instance().get(m_sssrEnvironmentTexture);
			const TextureResourceInfo* const info = texture != nullptr ? texture->getResourceInfo() : nullptr;
			if (info == nullptr || info->resource == nullptr)
			{
				LOG_ERROR("[SSSR] Prefiltered environment is unavailable.");
				return false;
			}
			if ((!waitedForGpu && !waitForLastFrame())
				|| !m_sssr.initialize(*m_device.get(), m_shaderVisibleDescriptorHeaps,
					m_gameRtvHeap, m_renderWidth, m_renderHeight, *info->resource))
				return false;
		}
		m_sssrReceivers = m_sssrFrameReceivers;
		m_sssrHistoryRotation = m_lighting.imageBasedLight.z;
		if (m_imguiSystem != nullptr)
			m_imguiSystem->beginFrame(&m_shaderManager,
				m_imguiSystem->getGameTextureId(), m_requestedGameWidth, m_requestedGameHeight, [this]
				{
					if (ImGui::Begin("Renderer Statistics"))
					{
						ImGui::Text("CPU-visible Objects + GPU Terrain Candidates: %u", m_statistics.visibleObjects);
						bool deferredRenderingEnabled = m_deferredRenderingEnabled;
						if (ImGui::Checkbox("Deferred Rendering", &deferredRenderingEnabled))
							setDeferredRenderingEnabled(deferredRenderingEnabled);
						bool fsr3Enabled = m_fsr3UpscalingEnabled;
						ImGui::BeginDisabled(!m_deferredRenderingEnabled);
						if (ImGui::Checkbox("FSR 3 Upscaling", &fsr3Enabled))
							setFsr3UpscalingEnabled(fsr3Enabled);
						ImGui::EndDisabled();
						if (m_fsr3UpscalingEnabled)
						{
							static constexpr const char* FSR3_QUALITY_MODES[] = {
								"Quality", "Balanced", "Performance", "Ultra Performance"
							};
							int qualityMode = static_cast<int>(m_fsr3QualityMode);
							if (ImGui::Combo("FSR 3 Quality", &qualityMode, FSR3_QUALITY_MODES,
								static_cast<int>(std::size(FSR3_QUALITY_MODES))))
							{
								setFsr3QualityMode(static_cast<Fsr3QualityMode>(qualityMode));
							}
							if (ImGui::IsItemHovered())
								ImGui::SetTooltip("Requires Deferred Rendering, a full-screen perspective camera, and the FidelityFX SDK runtime.");
						}
						bool cacaoEnabled = m_cacaoEnabled;
						ImGui::BeginDisabled(!m_deferredRenderingEnabled);
						if (ImGui::Checkbox("CACAO Ambient Occlusion", &cacaoEnabled))
							setCacaoEnabled(cacaoEnabled);
						ImGui::EndDisabled();
						if (m_cacaoEnabled)
						{
							static constexpr const char* CACAO_QUALITY_MODES[] = {
								"Lowest", "Low", "Medium", "High", "Highest (Adaptive)"
							};
							CacaoSettings settings = m_cacaoSettings;
							int quality = static_cast<int>(settings.quality);
							bool changed = ImGui::Combo("CACAO Quality", &quality, CACAO_QUALITY_MODES,
								static_cast<int>(std::size(CACAO_QUALITY_MODES)));
							settings.quality = static_cast<CacaoQuality>(quality);
							changed |= ImGui::SliderFloat("CACAO Radius", &settings.radius, 0.01f, 10.0f,
								"%.2f", ImGuiSliderFlags_AlwaysClamp);
							changed |= ImGui::SliderFloat("CACAO Strength", &settings.strength, 0.0f, 5.0f,
								"%.2f", ImGuiSliderFlags_AlwaysClamp);
							if (changed)
								setCacaoSettings(settings);
							if (!m_cacaoFrameActive)
								ImGui::TextDisabled("CACAO requires a full-screen perspective Deferred view (at least 16x16).");
						}
						if (m_deferredFrameActive)
						{
							static constexpr const char* DEFERRED_VIEWS[] = {
								"Final Lighting", "Albedo", "Normal", "Metallic", "Roughness",
								"Material AO", "Emission", "Depth", "Shadow Map", "Specular", "CACAO"
							};
							ImGui::BeginDisabled(m_fsr3FrameActive);
							ImGui::Combo("G-Buffer View", &m_deferredDebugView,
								DEFERRED_VIEWS, static_cast<int>(std::size(DEFERRED_VIEWS)));
							ImGui::EndDisabled();
							if (m_deferredDebugView == static_cast<int>(DeferredDebugView::ShadowMap))
								ImGui::SliderInt("Shadow Cascade", &m_shadowDebugCascade, 0,
									static_cast<int>(SHADOW_CASCADE_COUNT) - 1);
						}
						else
						{
							ImGui::TextUnformatted("Forward rendering is active.");
						}
						ImGui::Text("Frustum-culled Objects: %u", m_statistics.culledObjects);
						ImGui::Text("Terrain chunks: %u CPU visible, %u CPU culled, %u shadow candidates",
							m_statistics.terrainVisibleChunks, m_statistics.terrainCulledChunks, m_statistics.terrainShadowChunks);
						ImGui::Text("Terrain triangles: %llu / %llu full",
							static_cast<unsigned long long>(m_statistics.terrainTriangles),
							static_cast<unsigned long long>(m_statistics.terrainFullTriangles));
						if (m_statistics.terrainGpuLodChunks)
							ImGui::Text("GPU visibility/LOD: %u candidates (triangle counts are upper bounds)",
								m_statistics.terrainGpuLodChunks);
						for (std::size_t cascade = 0; cascade < SHADOW_CASCADE_COUNT; ++cascade)
							ImGui::Text("Shadow %u: %u items, %llu triangles",
								static_cast<unsigned>(cascade), m_statistics.shadowItems[cascade],
								static_cast<unsigned long long>(m_statistics.shadowTriangles[cascade]));
						ImGui::Text("Render Items: %u", m_statistics.renderItemCount);
						ImGui::Text("Submitted Direct Draw Calls: %u", m_statistics.drawCallCount);
						ImGui::Text("Submitted ExecuteIndirect Calls: %u", m_statistics.indirectCallCount);
						ImGui::Text("Submitted Model Batches: %u", m_statistics.batchCount);
						ImGui::Text("CPU-known Instances (GPU vegetation excluded): %u", m_statistics.instanceCount);
						ImGui::Checkbox("Model Instancing", &m_enableModelInstancing);
						ImGui::Checkbox("Parallel Model Recording", &m_enableParallelModelRecording);
						ImGui::Text("Model Command Lists: %u", m_statistics.modelCommandListCount);
						ImGui::Text("Model Recording Threads: %u", m_statistics.modelRecordingThreadCount);
						ImGui::Checkbox("GPU Occlusion Culling", &m_enableOcclusionCulling);
						if (ImGui::IsItemHovered())
							ImGui::SetTooltip("Same-frame Hi-Z culling per instance, including current-pose animation bounds. Invalid bounds stay visible. Depth, shadows and transparent draws are unchanged.");
						ImGui::Text("Hi-Z Candidate Batches (last submitted frame): %u", m_statistics.occlusionBatchCount);
						const auto& completed = m_statistics.completedOcclusion;
						ImGui::Text("Executed Indirect Draws (completed slot): %u / %u",
							completed.batches - completed.occludedBatches, completed.batches);
						ImGui::Text("Occluded Color Batches (completed slot): %u", completed.occludedBatches);
						ImGui::Text("Occluded Color Instances (completed slot): %u / %u",
							completed.occludedInstances, completed.instances);
						if (ImGui::IsItemHovered())
							ImGui::SetTooltip("Completed GPU results are statistics only, not current-frame object counts. Instances count per submesh. A zero command count executes no color Draw.");
						ImGui::Text("PSO Switches: %u", m_statistics.psoSwitchCount);
						ImGui::Text("Material Switches: %u", m_statistics.materialSwitchCount);
						ImGui::Text("Vertex Buffer Switches: %u", m_statistics.vertexBufferSwitchCount);
						ImGui::Text("Index Buffer Switches: %u", m_statistics.indexBufferSwitchCount);
					}
					ImGui::End();
				});
		const std::uint32_t frameIndex = m_swapChain.getCurrentBackBufferIndex();
		if (frameIndex >= FRAME_COUNT)
		{
			LOG_ERROR("[DX12] 不正な Back Buffer Index です: {}", frameIndex);
			return false;
		}

		{
			FrameProfiler::ScopedCpuTimer profile(FrameProfileMetric::RenderFenceWait);
			const std::uint64_t frameFenceValue = m_frameFenceValues[frameIndex];
			if (frameFenceValue != 0 && !m_directFence.isComplete(frameFenceValue)
				&& !m_directFence.waitOnCpu(frameFenceValue))
			{
				return false;
			}
		}
		auto& terrainResources = m_terrainFrameResources[frameIndex];
		terrainResources.clear();
		auto& vegetationResources = m_vegetationFrameResources[frameIndex];
		vegetationResources.clear();
		for (const auto& submission : m_modelSubmissions)
		{
			if (submission.terrainGpuMesh)
				terrainResources.push_back(submission.terrainGpuMesh);
			if (submission.gpuVegetation)
				vegetationResources.push_back(submission.gpuVegetation);
		}
		if (!m_occlusionCulling[frameIndex].collectCompletedResults(m_frameStatistics.completedOcclusion))
			return false;
		bool gpuMeasurementAvailable = false;
		std::uint64_t gpuFrameId = 0;
		double gpuMilliseconds = 0.0;
		if (!m_gpuProfiler.collect(frameIndex, gpuMeasurementAvailable, gpuFrameId, gpuMilliseconds))
			return false;
		if (gpuMeasurementAvailable
			&& !FrameProfiler::instance().recordGpuTime(gpuFrameId, gpuMilliseconds))
		{
			return false;
		}
		bool particleGpuAvailable = false;
		std::uint64_t particleGpuFrameId = 0;
		double particleGpuMilliseconds = 0.0;
		if (!m_particleGpuProfiler.collect(frameIndex, particleGpuAvailable, particleGpuFrameId, particleGpuMilliseconds))
			return false;
		if (particleGpuAvailable)
		{
			auto statistics = m_particleFrameStatistics[frameIndex];
			statistics.frameId = particleGpuFrameId;
			statistics.milliseconds = particleGpuMilliseconds;
			ParticleRenderSubmissionQueue::instance().publishGpuStatistics(statistics);
		}

		const Viewport pixelViewport = CameraUtils::toPixelViewport(m_cameraViewport,
			Vector2(static_cast<float>(m_renderWidth), static_cast<float>(m_renderHeight)));
		// ImGui may request a new size above; the current frame still uses the allocated target.
		const auto& displayDescription = m_gameRenderTarget.getDescription();
		const Viewport displayPixelViewport = CameraUtils::toPixelViewport(m_cameraViewport,
			Vector2(static_cast<float>(displayDescription.Width), static_cast<float>(displayDescription.Height)));
		m_deferredConstants = {
			.inverseViewProjection = m_inverseViewProjection,
			.viewport = Vector4(pixelViewport.x, pixelViewport.y, pixelViewport.width, pixelViewport.height),
			.renderSize = Vector4(static_cast<float>(m_renderWidth), static_cast<float>(m_renderHeight),
				m_cameraClearMode == CameraClearMode::Skybox ? 1.0f : 0.0f, m_cacaoFrameActive ? 1.0f : 0.0f),
			.backgroundColor = Vector4(m_cameraClearColor.x, m_cameraClearColor.y,
				m_cameraClearColor.z, m_cameraClearColor.w),
			.clipAndDebug = Vector4(m_cameraNearClip, m_cameraFarClip,
				static_cast<float>(std::clamp(m_deferredDebugView, 0, static_cast<int>(DeferredDebugView::Cacao))),
				static_cast<float>(std::clamp(m_shadowDebugCascade, 0, static_cast<int>(SHADOW_CASCADE_COUNT) - 1))),
		};
		if (m_deferredFrameActive)
		{
			for (const auto& view : m_gbufferShaderViews)
			{
				if (!view || !view->gpu)
				{
					LOG_ERROR("[Renderer] A G-Buffer SRV is not ready for descriptor indexing.");
					return false;
				}
			}
			if (!m_depthShaderView || !m_depthShaderView->gpu)
			{
				LOG_ERROR("[Renderer] The depth SRV is not ready for descriptor indexing.");
				return false;
			}
			std::uint32_t cacaoDescriptorIndex = m_gbufferShaderViews[0]->gpu->index;
			if (m_cacaoFrameActive)
			{
				const auto& cacaoView = m_cacao.shaderView();
				if (!cacaoView || !cacaoView->gpu)
				{
					LOG_ERROR("[Renderer] The CACAO SRV is not ready for descriptor indexing.");
					return false;
				}
				cacaoDescriptorIndex = cacaoView->gpu->index;
			}
			m_deferredConstants.textureDescriptorIndices = {
				m_gbufferShaderViews[0]->gpu->index,
				m_gbufferShaderViews[1]->gpu->index,
				m_gbufferShaderViews[2]->gpu->index,
				m_gbufferShaderViews[3]->gpu->index,
				m_depthShaderView->gpu->index,
				cacaoDescriptorIndex,
				0,
				0,
			};
		}
		DX12CommandList& commandList = m_commandLists[frameIndex];
		if (!m_lightingBuffers[frameIndex].write(std::as_bytes(std::span(&m_lighting, 1)))
			|| (m_deferredFrameActive
				&& !m_deferredConstantsBuffers[frameIndex].write(
					std::as_bytes(std::span(&m_deferredConstants, 1)))))
			return false;
		DX12Resource* const backBuffer = m_swapChain.getCurrentBackBuffer();
		if (backBuffer == nullptr || !commandList.begin(m_directFence)
			|| !backBuffer->transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET))
		{
			return false;
		}
		if (m_deferredFrameActive)
		{
			for (DX12Resource& target : m_gbufferTargets)
				if (!target.transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET))
					return false;
		}
		else if (!m_gameRenderTarget.transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET))
		{
			return false;
		}
		if (!m_gpuProfiler.beginFrame(frameIndex, FrameProfiler::instance().currentFrameId(), commandList))
			return false;

		ID3D12GraphicsCommandList* nativeCommandList = commandList.getForRecording();
		const D3D12_CPU_DESCRIPTOR_HANDLE renderTargetView = m_gameRenderTargetView.native;
		const D3D12_VIEWPORT viewport{ pixelViewport.x, pixelViewport.y,
			pixelViewport.width, pixelViewport.height, pixelViewport.minDepth, pixelViewport.maxDepth };
		const D3D12_VIEWPORT displayViewport{ displayPixelViewport.x, displayPixelViewport.y,
			displayPixelViewport.width, displayPixelViewport.height,
			displayPixelViewport.minDepth, displayPixelViewport.maxDepth };
		const D3D12_RECT scissorRect{
			static_cast<LONG>(std::floor(viewport.TopLeftX)),
			static_cast<LONG>(std::floor(viewport.TopLeftY)),
			static_cast<LONG>(std::ceil(viewport.TopLeftX + viewport.Width)),
			static_cast<LONG>(std::ceil(viewport.TopLeftY + viewport.Height))
		};
		const D3D12_RECT displayScissorRect{
			static_cast<LONG>(std::floor(displayViewport.TopLeftX)),
			static_cast<LONG>(std::floor(displayViewport.TopLeftY)),
			static_cast<LONG>(std::ceil(displayViewport.TopLeftX + displayViewport.Width)),
			static_cast<LONG>(std::ceil(displayViewport.TopLeftY + displayViewport.Height))
		};
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 5> gbufferViews{};
		for (std::size_t index = 0; index < gbufferViews.size(); ++index)
			gbufferViews[index] = m_gbufferRenderTargetViews[index].native;
		if (m_deferredFrameActive)
		{
			nativeCommandList->OMSetRenderTargets(static_cast<UINT>(gbufferViews.size()),
				gbufferViews.data(), FALSE, &m_depthStencilView.native);
		}
		else
		{
			nativeCommandList->OMSetRenderTargets(1, &renderTargetView, FALSE, &m_depthStencilView.native);
		}
		nativeCommandList->RSSetViewports(1, &viewport);
		nativeCommandList->RSSetScissorRects(1, &scissorRect);
		if (m_deferredFrameActive)
		{
			constexpr float CLEAR_COLOR[4]{};
			constexpr float CLEAR_VELOCITY[4]{ 0.0f, 0.0f, 1.0f, 1.0f };
			for (std::size_t index = 0; index < m_gbufferRenderTargetViews.size(); ++index)
				nativeCommandList->ClearRenderTargetView(m_gbufferRenderTargetViews[index].native,
					index == 4 ? CLEAR_VELOCITY : CLEAR_COLOR, 0, nullptr);
		}
		else if (m_cameraClearMode == CameraClearMode::SolidColor || m_cameraClearMode == CameraClearMode::Skybox)
		{
			nativeCommandList->ClearRenderTargetView(renderTargetView, &m_cameraClearColor.x, 1, &scissorRect);
		}
		if (m_cameraClearMode != CameraClearMode::Nothing)
			nativeCommandList->ClearDepthStencilView(
				m_depthStencilView.native, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 1, &scissorRect);
		m_skinningPaletteBufferCursors[frameIndex] = 0;
		if (!renderModelQueue(commandList, frameIndex))
			return false;

		DX12CommandList& finishList = m_finishCommandLists[frameIndex];
		if (!finishList.begin(m_directFence))
			return false;
		if (m_deferredFrameActive)
		{
			if (m_deferredDebugView != 0)
			{
				if (!recordDeferredDebug(finishList, frameIndex))
					return false;
			}
			else
			{
				PostProcessImage input{
					&m_deferredLightingTarget, *m_deferredLightingShaderView->gpu, m_deferredLightingRenderTargetView };
				const PostProcessImage output{ &m_gameRenderTarget,{}, m_gameRenderTargetView };
				const PostProcessImage depth{ &m_depthBuffer, *m_depthShaderView->gpu,{} };
				const PostProcessImage velocity{ &m_gbufferTargets[4], *m_gbufferShaderViews[4]->gpu,{} };
				const D3D12_VIEWPORT& postProcessViewport = m_fsr3FrameActive ? displayViewport : viewport;
				const auto& dofSettings = m_cameraPostProcess.settings;
				const bool requestedDof = m_cameraPostProcess.enabled && m_cameraPostProcess.weight > 0
					&& m_cameraPostProcess.effects.depthOfField > 0 && dofSettings.depthOfFieldEnabled.value
					&& dofSettings.depthOfFieldMaxBlur.value > 0;
				const bool supportedDof = hasCameraView && m_cameraPostProcess.perspectiveProjection
					&& isFullScreenViewport(m_cameraViewport)
					&& m_renderWidth >= DepthOfField::MIN_DIMENSION && m_renderHeight >= DepthOfField::MIN_DIMENSION;
				if (requestedDof && !supportedDof)
				{
					if (!m_dofUnavailableReported)
						LOG_WARNING("[DoF] FidelityFX DoF requires a full-viewport perspective camera and a render size of at least 16x16.");
					m_dofUnavailableReported = true;
				}
				else
					m_dofUnavailableReported = false;
				if (requestedDof && supportedDof)
				{
					const auto* const filtered = m_postProcess.recordDepthOfField(
						finishList, input, depth, m_cameraPostProcess, m_requestedGameHeight);
					if (!filtered)
						return false;
					input = *filtered;
				}
				if (m_fsr3FrameActive)
				{
					if (!m_fsr3Upscaler.isInitialized()
						|| !m_fsr3Upscaler.dispatch(finishList, *input.resource, m_depthBuffer,
							m_gbufferTargets[4], m_fsr3JitterOffset, TimeManager::instance().unscaledDeltaTime(),
							m_cameraNearClip, m_cameraFarClip,
							m_cameraPostProcess.perspectiveProjection
								? 2.0f * std::atan(1.0f / std::max(std::abs(m_unjitteredProjection._22), 0.000001f))
								: 0.0f,
							m_cameraPostProcess.temporalHistoryReset))
						return false;
					input = m_fsr3Upscaler.output();
				}
				PostProcessCameraSnapshot postProcessCamera = m_cameraPostProcess;
				if (m_fsr3FrameActive)
					postProcessCamera.settings.temporalAAEnabled.value = false;
				if (!m_postProcess.record(finishList, input, output, postProcessViewport,
					postProcessCamera, &depth, &velocity))
					return false;
				m_postProcessRecorded = true;
			}
		}
		nativeCommandList = finishList.getForRecording();
		// FSR output uses display dimensions, but the scene depth buffer remains at render resolution.
		const D3D12_CPU_DESCRIPTOR_HANDLE* const debugDepthTarget =
			m_fsr3FrameActive ? nullptr : &m_depthStencilView.native;
		nativeCommandList->OMSetRenderTargets(1, &renderTargetView, FALSE, debugDepthTarget);
		nativeCommandList->RSSetViewports(1, &displayViewport);
		nativeCommandList->RSSetScissorRects(1, &displayScissorRect);
		const CameraFrustum debugFrustum = hasCameraView
			? CameraUtils::buildWorldFrustum(m_viewProjection, Matrix::Identity) : CameraFrustum{};
		if (!DebugPrimitive::instance().render(finishList, frameIndex, m_viewProjection, debugFrustum,
			hasCameraView, debugDepthTarget != nullptr))
			return false;

		const bool hasUi = !RuntimeUI::instance().draws().empty();
		if (hasUi && !m_runtimeUiEnabled)
		{
			LOG_ERROR("[Renderer] Runtime UI draws were submitted while Runtime UI is disabled.");
			return false;
		}
		DX12CommandList* presentation = &finishList;
		if (hasUi)
		{
			if (!finishList.close())
				return false;
			m_executionLists.push_back(finishList.getForExecution());
			if (!m_directQueue.execute(m_executionLists))
				return false;
			const auto sceneFence = m_directFence.signal(*m_directQueue.get());
			if (sceneFence == 0)
				return false;
			m_frameFenceValues[frameIndex] = sceneFence;
			m_lastSubmittedFenceValue = sceneFence;
			if (!markSceneSubmitted(frameIndex, sceneFence, usedModels, usedMaterials))
				return false;
			const bool uiSucceeded = m_runtimeUi.render(*m_gameRenderTarget.get(), RuntimeUI::instance().draws());
			const auto uiFence = m_directFence.signal(*m_directQueue.get());
			if (uiFence == 0)
				return false;
			m_frameFenceValues[frameIndex] = uiFence;
			m_lastSubmittedFenceValue = uiFence;
			if (!uiSucceeded)
				return false;
			presentation = &m_presentationLists[frameIndex];
			if (!presentation->begin(m_directFence))
				return false;
			nativeCommandList = presentation->getForRecording();
			m_executionLists.clear();
		}
		if (m_mode == ExecutionMode::Runtime)
		{
			if (!m_gameRenderTarget.transition(*presentation, D3D12_RESOURCE_STATE_COPY_SOURCE)
				|| !backBuffer->transition(*presentation, D3D12_RESOURCE_STATE_COPY_DEST))
				return false;
			nativeCommandList->CopyResource(backBuffer->get(), m_gameRenderTarget.get());
			if (!m_gameRenderTarget.transition(*presentation, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
				return false;
		}
		else
		{
			if (!m_gameRenderTarget.transition(*presentation, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
				return false;
			const D3D12_CPU_DESCRIPTOR_HANDLE backBufferView = m_swapChain.getCurrentRtv().native;
			nativeCommandList->OMSetRenderTargets(1, &backBufferView, FALSE, nullptr);
			m_imguiSystem->render(*nativeCommandList);
		}

		if (!backBuffer->transition(*presentation, D3D12_RESOURCE_STATE_PRESENT)
			|| !m_gpuProfiler.endFrame(frameIndex, *presentation)
			|| !presentation->close())
			return false;

		ID3D12CommandList* const nativeExecutionList = presentation->getForExecution();
		if (nativeExecutionList == nullptr)
			return false;

		m_executionLists.push_back(nativeExecutionList);
		bool presentSucceeded = false;
		std::uint64_t submittedFenceValue = 0;
		{
			FrameProfiler::ScopedCpuTimer profile(FrameProfileMetric::SubmitAndPresent);
			if (!m_directQueue.execute(m_executionLists))
				return false;
			presentSucceeded = m_swapChain.present(true);
			if (!presentSucceeded)
				m_device.logDeviceRemovedReason();
			submittedFenceValue = m_directFence.signal(*m_directQueue.get());
		}
		if (submittedFenceValue == 0)
		{
			m_device.logDeviceRemovedReason();
			return false;
		}

		// Keep shutdown safe even if resource bookkeeping below fails.
		m_frameFenceValues[frameIndex] = submittedFenceValue;
		m_lastSubmittedFenceValue = submittedFenceValue;
		if (!presentation->markSubmitted(submittedFenceValue)
			|| !m_gpuProfiler.markSubmitted(frameIndex, submittedFenceValue)
			|| (!hasUi && !markSceneSubmitted(frameIndex, submittedFenceValue, usedModels, usedMaterials)))
			return false;
		m_statistics = m_frameStatistics;
		return presentSucceeded;
	}

	bool DX12Renderer::markSceneSubmitted(const std::uint32_t frameIndex, const std::uint64_t submittedFenceValue,
		const std::span<const ModelHandle> usedModels, const std::span<const MaterialHandle> usedMaterials)
	{
		if (m_postProcessRecorded && !m_postProcess.markSubmitted(submittedFenceValue))
			return false;
		if (!m_commandLists[frameIndex].markSubmitted(submittedFenceValue)
			|| !m_lightingBuffers[frameIndex].markUsed(submittedFenceValue)
			|| !m_finishCommandLists[frameIndex].markSubmitted(submittedFenceValue)
			|| !m_modelCommandRecorders[frameIndex].markSubmitted(submittedFenceValue)
			|| (m_queryListRecorded
				&& !m_queryCommandLists[frameIndex].markSubmitted(submittedFenceValue))
			|| (m_deferredPassRecorded
				&& (!m_deferredConstantsBuffers[frameIndex].markUsed(submittedFenceValue)
					|| !m_deferredLightingCommandLists[frameIndex].markSubmitted(submittedFenceValue))))
			return false;
		if (!DebugPrimitive::instance().markFrameUsed(frameIndex, submittedFenceValue))
			return false;
		if (!m_particleRenderer.markSubmitted(frameIndex, submittedFenceValue))
			return false;
		if (m_particleRenderer.getForExecution(frameIndex) != nullptr
			&& !m_particleGpuProfiler.markSubmitted(frameIndex, submittedFenceValue))
			return false;
		for (const ModelHandle handle : usedModels)
		{
			if (!m_modelGpuCache.markUsed(handle, submittedFenceValue))
				return false;
		}
		for (const MaterialHandle handle : usedMaterials)
		{
			if (!m_materialGpuCache.markUsed(handle, submittedFenceValue))
				return false;
		}
		for (std::size_t index = 0; index < m_skinningPaletteBufferCursors[frameIndex]; ++index)
		{
			if (!m_skinningPaletteBuffers[frameIndex][index]->markUsed(submittedFenceValue))
				return false;
		}
		if (!m_modelRenderQueue.getItems().empty()
			&& !m_modelInstanceBuffers[frameIndex].markUsed(submittedFenceValue))
			return false;
		if (m_vegetationArgumentUploads[frameIndex].getSize() > 0
			&& !m_vegetationArgumentUploads[frameIndex].markUsed(submittedFenceValue))
			return false;
		if (!m_occlusionCulling[frameIndex].markSubmitted(submittedFenceValue))
			return false;
		if (!m_terrainLodSelection[frameIndex].markSubmitted(submittedFenceValue))
			return false;

		m_lastSubmittedViewProjection = m_viewProjection;
		m_previousRenderCamera = m_currentRenderCamera;
		m_previousRenderSize = m_currentRenderSize;
		m_hasPreviousRenderView = m_currentRenderCamera.isValid();
		if (m_temporalAAActive)
			++m_temporalAAJitterIndex;
		else
			m_temporalAAJitterIndex = 0;
		if (m_fsr3FrameActive && m_fsr3Upscaler.isInitialized())
			++m_fsr3JitterIndex;
		else
			m_fsr3JitterIndex = 0;
		m_previousObjectWorldMatrices.swap(m_currentObjectWorldMatrices);
		m_currentObjectWorldMatrices.clear();
		m_previousSkinningPalettes.swap(m_currentSkinningPalettes);
		m_currentSkinningPalettes.clear();
		return true;
	}

	bool DX12Renderer::resize(const std::uint32_t width, const std::uint32_t height)
	{
		if (width == 0 || height == 0)
			return true;

		ID3D12Device* const device = m_device.get();
		if (device == nullptr)
		{
			LOG_ERROR("[DX12] 未初期化の Renderer をリサイズしようとしました");
			return false;
		}

		if (!m_swapChain.resize(*device, m_directFence, m_lastSubmittedFenceValue, width, height))
			return false;

		m_frameFenceValues.fill(0);
		m_lastSubmittedFenceValue = 0;
		if (m_mode == ExecutionMode::Runtime)
		{
			m_requestedGameWidth = width;
			m_requestedGameHeight = height;
		}
		return true;
	}

	bool DX12Renderer::createGameRenderTarget(
		const std::uint32_t width, const std::uint32_t height, const Color& clearColor)
	{
		if (m_device.get() == nullptr || m_gameRtvHeap.get() == nullptr || width == 0 || height == 0)
			return false;

		m_runtimeUi.releaseTarget();
		m_gameRenderTarget.finalize();
		D3D12_RESOURCE_DESC description{};
		description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		description.Width = width;
		description.Height = height;
		description.DepthOrArraySize = 1;
		description.MipLevels = 1;
		description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		description.SampleDesc = { 1, 0 };
		description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		description.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		D3D12_CLEAR_VALUE optimizedClearValue{};
		optimizedClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		optimizedClearValue.Color[0] = clearColor.x;
		optimizedClearValue.Color[1] = clearColor.y;
		optimizedClearValue.Color[2] = clearColor.z;
		optimizedClearValue.Color[3] = clearColor.w;
		const DX12ResourceConfig config{
			.description = description,
			.initialState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
			.clearValue = &optimizedClearValue,
		};
		if (!m_gameRenderTarget.initialize(*m_device.get(), config))
			return false;

		if (m_gameRtvHeap.getAllocatedCount() == 0)
		{
			const std::optional<DX12DescriptorAllocation> allocation = m_gameRtvHeap.allocate();
			if (!allocation)
				return false;
			m_gameRenderTargetView = allocation->cpu;
		}
		m_device.get()->CreateRenderTargetView(
			m_gameRenderTarget.get(), nullptr, m_gameRenderTargetView.native);
		m_gameRenderTargetClearColor = clearColor;
		return true;
	}

	void DX12Renderer::setRenderView(const RenderView& view) noexcept
	{
		m_cameraPostProcess = view.postProcess;
		m_cameraPostProcess.temporalHistoryReset = view.camera.temporalHistoryReset;
		m_currentRenderCamera = view.postProcess.cameraGuid;
		m_currentRenderSize = view.camera.viewportSize;
		const bool sameCamera = m_hasPreviousRenderView && !view.camera.temporalHistoryReset
			&& m_previousRenderCamera == m_currentRenderCamera
			&& m_previousRenderSize.x == m_currentRenderSize.x
			&& m_previousRenderSize.y == m_currentRenderSize.y;
		if (view.camera.temporalHistoryReset)
		{
			m_previousObjectWorldMatrices.clear();
			m_previousSkinningPalettes.clear();
			m_currentSkinningPalettes.clear();
		}
		m_fsr3FrameActive = m_fsr3UpscalingEnabled && m_deferredRenderingEnabled
			&& view.clearMode != CameraClearMode::Nothing && m_deferredDebugView == 0;
		const bool requestedTemporalAA = !m_fsr3FrameActive && m_deferredRenderingEnabled
			&& view.clearMode != CameraClearMode::Nothing
			&& view.postProcess.enabled && view.postProcess.weight > 0
			&& view.postProcess.effects.temporalAA > 0
			&& view.postProcess.settings.temporalAAEnabled.value;
		m_temporalAAActive = requestedTemporalAA;
		Matrix projection = view.camera.projection;
		Matrix unjitteredProjection = projection;
		unjitteredProjection._31 -= view.camera.jitter.x;
		unjitteredProjection._32 -= view.camera.jitter.y;
		m_unjitteredProjection = unjitteredProjection;
		m_inverseUnjitteredViewProjection = (view.camera.view * unjitteredProjection).Invert();
		if (requestedTemporalAA)
		{
			if (view.camera.temporalHistoryReset)
				m_temporalAAJitterIndex = 0;
			const std::uint32_t sampleIndex = m_temporalAAJitterIndex % 8 + 1;
			const float width = std::max(view.camera.viewportSize.x, 1.0f);
			const float height = std::max(view.camera.viewportSize.y, 1.0f);
			projection._31 += (halton(sampleIndex, 2) - 0.5f) * 2.0f / width;
			projection._32 += (0.5f - halton(sampleIndex, 3)) * 2.0f / height;
		}
		else if (m_fsr3FrameActive)
		{
			if (view.camera.temporalHistoryReset)
				m_fsr3JitterIndex = 0;
			const std::uint32_t displayWidth = std::max(1u,
				static_cast<std::uint32_t>(std::ceil(view.camera.viewportSize.x)));
			const std::uint32_t displayHeight = std::max(1u,
				static_cast<std::uint32_t>(std::ceil(view.camera.viewportSize.y)));
			auto renderSize = estimateFsr3RenderSize(displayWidth, displayHeight, m_fsr3QualityMode);
			if (m_fsr3Upscaler.isInitialized()
				&& m_fsr3Upscaler.displaySize() == std::array{ displayWidth, displayHeight }
				&& m_fsr3ActiveQualityMode == m_fsr3QualityMode)
				renderSize = m_fsr3Upscaler.renderSize();
			std::uint32_t jitterPhaseCount = 0;
			if (m_fsr3Upscaler.isInitialized()
				&& m_fsr3Upscaler.displaySize() == std::array{ displayWidth, displayHeight }
				&& m_fsr3ActiveQualityMode == m_fsr3QualityMode)
			{
				jitterPhaseCount = m_fsr3Upscaler.jitterPhaseCount();
			}
			else
			{
				const float upscaleRatio = static_cast<float>(displayWidth)
					/ static_cast<float>(renderSize[0]);
				jitterPhaseCount = std::max(1u,
					static_cast<std::uint32_t>(8.0f * upscaleRatio * upscaleRatio));
			}
			const std::uint32_t sampleIndex = m_fsr3JitterIndex % jitterPhaseCount + 1;
			m_fsr3JitterOffset = {
				halton(sampleIndex, 2) - 0.5f,
				halton(sampleIndex, 3) - 0.5f,
			};
			projection._31 += 2.0f * m_fsr3JitterOffset.x / static_cast<float>(renderSize[0]);
			projection._32 -= 2.0f * m_fsr3JitterOffset.y / static_cast<float>(renderSize[1]);
		}
		else
		{
			m_fsr3JitterOffset = Vector2::Zero;
		}
		m_cacaoProjection = projection;
		m_viewProjection = view.camera.view * projection;
		m_inverseView = view.camera.inverseView;
		m_inverseViewProjection = m_viewProjection.Invert();
		m_previousViewProjection = sameCamera ? m_lastSubmittedViewProjection : m_viewProjection;
		m_cameraPosition = view.camera.position;
		m_cameraNearClip = view.camera.nearClip;
		m_cameraFarClip = view.camera.farClip;
		m_cameraForward = view.camera.forward;
		m_frustum = view.frustum;
		m_cameraViewport = view.viewport;
		m_cameraClearMode = view.clearMode;
		m_cameraClearColor = view.backgroundColor;
		m_cameraCullingMask = view.cullingMask;
	}

	bool DX12Renderer::createDepthBuffer(const std::uint32_t width, const std::uint32_t height)
	{
		if (m_device.get() == nullptr || m_dsvHeap.get() == nullptr || width == 0 || height == 0)
			return false;

		m_depthBuffer.finalize();
		D3D12_RESOURCE_DESC description{};
		description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		description.Width = width;
		description.Height = height;
		description.DepthOrArraySize = 1;
		description.MipLevels = 1;
		description.Format = DXGI_FORMAT_R32_TYPELESS;
		description.SampleDesc = { 1, 0 };
		description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		description.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		const D3D12_CLEAR_VALUE clearValue{
			.Format = DXGI_FORMAT_D32_FLOAT,
			.DepthStencil = { 1.0f, 0 },
		};
		const DX12ResourceConfig config{
			.description = description,
			.initialState = D3D12_RESOURCE_STATE_DEPTH_WRITE,
			.clearValue = &clearValue,
		};
		if (!m_depthBuffer.initialize(*m_device.get(), config))
			return false;

		if (m_dsvHeap.getAllocatedCount() == 0)
		{
			const std::optional<DX12DescriptorAllocation> allocation = m_dsvHeap.allocate();
			if (!allocation)
				return false;
			m_depthStencilView = allocation->cpu;
		}
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
		dsv.Format = DXGI_FORMAT_D32_FLOAT;
		dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		m_device.get()->CreateDepthStencilView(m_depthBuffer.get(), &dsv, m_depthStencilView.native);
		if (m_depthReadOnlyStencilView.native.ptr == 0)
		{
			const auto allocation = m_dsvHeap.allocate();
			if (!allocation)
			{
				LOG_ERROR("[Renderer] Failed to allocate the read-only depth DSV.");
				return false;
			}
			m_depthReadOnlyStencilView = allocation->cpu;
		}
		dsv.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
		m_device.get()->CreateDepthStencilView(m_depthBuffer.get(), &dsv, m_depthReadOnlyStencilView.native);
		if (!m_depthShaderView)
			m_depthShaderView = TextureManager::instance().getDescriptorHeap().allocate();
		if (!m_depthShaderView || !m_depthShaderView->gpu)
		{
			LOG_ERROR("[Renderer] Failed to allocate the depth SRV descriptor.");
			return false;
		}
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R32_FLOAT;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		m_device.get()->CreateShaderResourceView(m_depthBuffer.get(), &srv, m_depthShaderView->cpu.native);
		return true;
	}

	bool DX12Renderer::createDeferredRenderTargets(const std::uint32_t width, const std::uint32_t height)
	{
		if (m_device.get() == nullptr || m_gameRtvHeap.get() == nullptr
			|| width == 0 || height == 0)
		{
			LOG_ERROR("[Renderer] Cannot create deferred targets with an invalid device or size.");
			return false;
		}

		constexpr std::array formats = {
			DXGI_FORMAT_R8G8B8A8_UNORM,
			DXGI_FORMAT_R16G16B16A16_FLOAT,
			DXGI_FORMAT_R8G8B8A8_UNORM,
			DXGI_FORMAT_R16G16B16A16_FLOAT,
			DXGI_FORMAT_R16G16B16A16_FLOAT,
		};
		constexpr std::array<float, 4> clearColor{};
		constexpr std::array<float, 4> clearVelocity{ 0.0f, 0.0f, 1.0f, 1.0f };
		for (const DXGI_FORMAT format : formats)
		{
			D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ .Format = format };
			const HRESULT result = m_device.get()->CheckFeatureSupport(
				D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
			const D3D12_FORMAT_SUPPORT1 required =
				D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_SHADER_LOAD;
			if (FAILED(result) || (support.Support1 & required) != required)
			{
				LOG_ERROR("[Renderer] G-Buffer format {} lacks render-target or shader-load support (HRESULT: 0x{:08X}).",
					static_cast<unsigned int>(format), static_cast<unsigned long>(result));
				return false;
			}
		}
		D3D12_FEATURE_DATA_FORMAT_SUPPORT lightingSupport{ .Format = DXGI_FORMAT_R16G16B16A16_FLOAT };
		const HRESULT lightingSupportResult = m_device.get()->CheckFeatureSupport(
			D3D12_FEATURE_FORMAT_SUPPORT, &lightingSupport, sizeof(lightingSupport));
		if (FAILED(lightingSupportResult)
			|| (lightingSupport.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) == 0
			|| (lightingSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0)
		{
			LOG_ERROR("[Renderer] HDR lighting format lacks typed UAV store support (HRESULT: 0x{:08X}).",
				static_cast<unsigned long>(lightingSupportResult));
			return false;
		}
		const auto createTarget = [&](DX12Resource& resource, const DXGI_FORMAT format,
			const DX12CpuDescriptorHandle& renderTargetView,
			const DX12DescriptorAllocation& shaderView,
			const std::array<float, 4>& clearColor, const bool unorderedAccess) -> bool
			{
				D3D12_RESOURCE_DESC description{};
				description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				description.Width = width;
				description.Height = height;
				description.DepthOrArraySize = 1;
				description.MipLevels = 1;
				description.Format = format;
				description.SampleDesc = { 1, 0 };
				description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
				description.Flags = unorderedAccess
					? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
					: D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
				D3D12_CLEAR_VALUE clearValue{};
				clearValue.Format = format;
				std::copy(clearColor.begin(), clearColor.end(), clearValue.Color);
				const DX12ResourceConfig config{
					.description = description,
					.initialState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
					.clearValue = &clearValue,
				};
				if (!resource.initialize(*m_device.get(), config))
					return false;

				m_device.get()->CreateRenderTargetView(resource.get(), nullptr, renderTargetView.native);
				D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = format;
				srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				srv.Texture2D.MipLevels = 1;
				m_device.get()->CreateShaderResourceView(resource.get(), &srv, shaderView.cpu.native);
				return true;
			};

		for (std::size_t index = 0; index < m_gbufferTargets.size(); ++index)
		{
			if (m_gbufferRenderTargetViews[index].native.ptr == 0)
			{
				const auto allocation = m_gameRtvHeap.allocate();
				if (!allocation)
				{
					LOG_ERROR("[Renderer] Failed to allocate G-Buffer RTV {}.", index);
					return false;
				}
				m_gbufferRenderTargetViews[index] = allocation->cpu;
			}
			if (!m_gbufferShaderViews[index])
				m_gbufferShaderViews[index] = TextureManager::instance().getDescriptorHeap().allocate();
			if (!m_gbufferShaderViews[index] || !m_gbufferShaderViews[index]->gpu)
			{
				LOG_ERROR("[Renderer] Failed to allocate G-Buffer SRV {}.", index);
				return false;
			}
			if (!createTarget(m_gbufferTargets[index], formats[index],
				m_gbufferRenderTargetViews[index], *m_gbufferShaderViews[index],
				index == 4 ? clearVelocity : clearColor, false))
			{
				LOG_ERROR("[Renderer] Failed to create G-Buffer target {}.", index);
				return false;
			}
		}

		if (m_deferredLightingRenderTargetView.native.ptr == 0)
		{
			const auto allocation = m_gameRtvHeap.allocate();
			if (!allocation)
			{
				LOG_ERROR("[Renderer] Failed to allocate HDR lighting RTV.");
				return false;
			}
			m_deferredLightingRenderTargetView = allocation->cpu;
		}
		if (!m_deferredLightingShaderView)
			m_deferredLightingShaderView = TextureManager::instance().getDescriptorHeap().allocate();
		if (!m_deferredLightingShaderView || !m_deferredLightingShaderView->gpu)
		{
			LOG_ERROR("[Renderer] Failed to allocate HDR lighting SRV.");
			return false;
		}
		if (!m_deferredLightingUnorderedView)
			m_deferredLightingUnorderedView = TextureManager::instance().getDescriptorHeap().allocate();
		if (!m_deferredLightingUnorderedView || !m_deferredLightingUnorderedView->gpu)
		{
			LOG_ERROR("[Renderer] Failed to allocate HDR lighting UAV.");
			return false;
		}
		if (!createTarget(m_deferredLightingTarget, DXGI_FORMAT_R16G16B16A16_FLOAT,
			m_deferredLightingRenderTargetView, *m_deferredLightingShaderView, clearColor, true))
		{
			LOG_ERROR("[Renderer] Failed to create HDR lighting target.");
			return false;
		}
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		m_device.get()->CreateUnorderedAccessView(m_deferredLightingTarget.get(), nullptr,
			&uav, m_deferredLightingUnorderedView->cpu.native);
		return true;
	}

	bool DX12Renderer::createShadowMap()
	{
		if (m_device.get() == nullptr || m_dsvHeap.get() == nullptr)
			return false;

		m_shadowMap.finalize();
		D3D12_RESOURCE_DESC description{};
		description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		description.Width = SHADOW_CASCADE_SIZE;
		description.Height = SHADOW_CASCADE_SIZE;
		description.DepthOrArraySize = static_cast<UINT16>(SHADOW_CASCADE_COUNT);
		description.MipLevels = 1;
		description.Format = DXGI_FORMAT_R32_TYPELESS;
		description.SampleDesc = { 1, 0 };
		description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		description.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		const D3D12_CLEAR_VALUE clearValue{
			.Format = DXGI_FORMAT_D32_FLOAT,
			.DepthStencil = { 1.0f, 0 },
		};
		const DX12ResourceConfig config{
			.description = description,
			.initialState = D3D12_RESOURCE_STATE_DEPTH_WRITE,
			.clearValue = &clearValue,
		};
		if (!m_shadowMap.initialize(*m_device.get(), config))
			return false;
		for (std::size_t cascade = 0; cascade < SHADOW_CASCADE_COUNT; ++cascade)
		{
			if (m_shadowDepthStencilViews[cascade].native.ptr == 0)
			{
				const std::optional<DX12DescriptorAllocation> allocation = m_dsvHeap.allocate();
				if (!allocation)
					return false;
				m_shadowDepthStencilViews[cascade] = allocation->cpu;
			}
			D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
			dsv.Format = DXGI_FORMAT_D32_FLOAT;
			dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
			dsv.Texture2DArray.FirstArraySlice = static_cast<UINT>(cascade);
			dsv.Texture2DArray.ArraySize = 1;
			m_device.get()->CreateDepthStencilView(m_shadowMap.get(), &dsv, m_shadowDepthStencilViews[cascade].native);
		}
		if (!m_shadowSrv)
			m_shadowSrv = TextureManager::instance().getDescriptorHeap().allocate();
		if (!m_shadowSrv || !m_shadowSrv->gpu)
			return false;
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R32_FLOAT;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2DArray.MipLevels = 1;
		srv.Texture2DArray.ArraySize = static_cast<UINT>(SHADOW_CASCADE_COUNT);
		m_device.get()->CreateShaderResourceView(m_shadowMap.get(), &srv, m_shadowSrv->cpu.native);
		return true;
	}

	bool DX12Renderer::recordDeferredLighting(const std::uint32_t frameIndex)
	{
		if (frameIndex >= FRAME_COUNT || !m_deferredFrameActive
			|| m_deferredLightingShaderView == std::nullopt || m_deferredLightingUnorderedView == std::nullopt
			|| m_depthShaderView == std::nullopt
			|| m_shadowSrv == std::nullopt
			|| !m_deferredLightingShaderView->gpu || !m_deferredLightingUnorderedView->gpu
			|| !m_depthShaderView->gpu || !m_shadowSrv->gpu)
		{
			LOG_ERROR("[Renderer] Deferred Lighting resources are not ready.");
			return false;
		}
		for (const auto& view : m_gbufferShaderViews)
		{
			if (!view || !view->gpu)
			{
				LOG_ERROR("[Renderer] A G-Buffer SRV is not ready for Deferred Lighting.");
				return false;
			}
		}

		DX12CommandList& commandList = m_deferredLightingCommandLists[frameIndex];
		if (!commandList.begin(m_directFence))
			return false;
		constexpr auto shaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
			| D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		for (DX12Resource& target : m_gbufferTargets)
			if (!target.transition(commandList, shaderRead))
				return false;
		if (!m_depthBuffer.transition(commandList, shaderRead)
			|| !m_shadowMap.transition(commandList, shaderRead)
			|| !m_deferredLightingTarget.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
			return false;

		if (m_cacaoFrameActive
			&& !m_cacao.dispatch(commandList, m_depthBuffer, m_cacaoProjection, m_cacaoFrameSettings))
			return false;
		if (m_sssrFrameActive
			&& !m_sssr.prepareEnvironment(commandList, m_sssrEnvironmentPipeline,
				m_imageBasedLightDescriptorIndices[1], m_lighting.imageBasedLight.z))
			return false;

		ID3D12GraphicsCommandList* const native = commandList.getForRecording();
		ID3D12DescriptorHeap* const descriptorHeap = TextureManager::instance().getDescriptorHeap().get();
		if (native == nullptr || descriptorHeap == nullptr)
		{
			LOG_ERROR("[Renderer] Deferred Lighting is missing a command list or shader-visible heap.");
			return false;
		}
		const auto dispatchLighting = [&](const std::uint32_t outputDescriptorIndex,
			const std::uint32_t reflectionDescriptorIndex, const std::uint32_t mode) -> bool
			{
				if (!m_shaderVisibleDescriptorHeaps.bind(*native)
					|| !m_deferredLightingPipeline.bind(commandList))
					return false;
				native->SetComputeRootConstantBufferView(0, m_lightingBuffers[frameIndex].getGpuVirtualAddress());
				native->SetComputeRootConstantBufferView(1, m_deferredConstantsBuffers[frameIndex].getGpuVirtualAddress());
				const std::array reflectionConstants{ mode, reflectionDescriptorIndex, outputDescriptorIndex };
				native->SetComputeRoot32BitConstants(2, static_cast<UINT>(reflectionConstants.size()),
					reflectionConstants.data(), 0);
				native->Dispatch((m_renderWidth + 7) / 8, (m_renderHeight + 7) / 8, 1);
				return true;
			};
		if (m_sssrFrameActive)
		{
			const Texture* const brdf = TextureManager::instance().get(m_sssrBrdfTexture);
			const TextureResourceInfo* const brdfInfo = brdf != nullptr ? brdf->getResourceInfo() : nullptr;
			if (brdfInfo == nullptr || brdfInfo->resource == nullptr)
			{
				LOG_ERROR("[SSSR] BRDF texture is unavailable.");
				return false;
			}
			if (!m_sssr.directLighting().transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				|| !dispatchLighting(m_sssr.directLightingUav()->gpu->index,
					m_gbufferShaderViews[0]->gpu->index, 1)
				|| !m_sssr.directLighting().transition(commandList, shaderRead))
				return false;
			const SssrInputs inputs{
				.color = m_sssr.directLighting(),
				.depth = m_depthBuffer,
				.motionVectors = m_gbufferTargets[4],
				.normal = m_gbufferTargets[1],
				.material = m_gbufferTargets[2],
				.brdf = *brdfInfo->resource,
				.inverseViewProjection = m_inverseViewProjection,
				.projection = m_cacaoProjection,
				.inverseProjection = m_cacaoProjection.Invert(),
				.view = m_inverseView.Invert(),
				.inverseView = m_inverseView,
				.previousViewProjection = m_previousViewProjection,
				.environmentIntensity = m_lighting.imageBasedLight.x > 0.0f ? m_lighting.imageBasedLight.y : 0.0f,
			};
			if (!m_sssr.dispatch(commandList, inputs))
				return false;
		}
		if (!dispatchLighting(m_deferredLightingUnorderedView->gpu->index,
			m_sssrFrameActive ? m_sssr.shaderView()->gpu->index : m_gbufferShaderViews[0]->gpu->index,
			m_sssrFrameActive ? 2 : 0))
			return false;
		if (!m_depthBuffer.transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE)
			|| !m_deferredLightingTarget.transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET)
			|| !commandList.close())
			return false;

		m_deferredPassRecorded = true;
		return true;
	}

	bool DX12Renderer::recordDeferredDebug(DX12CommandList& commandList, const std::uint32_t frameIndex)
	{
		if (frameIndex >= FRAME_COUNT || !m_deferredLightingShaderView || !m_deferredLightingShaderView->gpu
			|| !m_depthShaderView || !m_depthShaderView->gpu
			|| !m_shadowSrv || !m_shadowSrv->gpu)
		{
			LOG_ERROR("[Renderer] Deferred debug resources are not ready.");
			return false;
		}
		for (const auto& view : m_gbufferShaderViews)
		{
			if (!view || !view->gpu)
			{
				LOG_ERROR("[Renderer] A G-Buffer SRV is not ready for Deferred debug.");
				return false;
			}
		}
		if (!m_deferredLightingTarget.transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
			|| !m_depthBuffer.transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
			|| !m_gameRenderTarget.transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET))
			return false;

		ID3D12GraphicsCommandList* const native = commandList.getForRecording();
		ID3D12DescriptorHeap* const descriptorHeap = TextureManager::instance().getDescriptorHeap().get();
		if (native == nullptr || descriptorHeap == nullptr)
		{
			LOG_ERROR("[Renderer] Deferred debug is missing a command list or shader-visible heap.");
			return false;
		}
		if (!m_shaderVisibleDescriptorHeaps.bind(*native))
			return false;
		native->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		native->OMSetRenderTargets(1, &m_gameRenderTargetView.native, FALSE, nullptr);
		const Viewport pixelViewport = CameraUtils::toPixelViewport(m_cameraViewport,
			Vector2(static_cast<float>(m_renderWidth), static_cast<float>(m_renderHeight)));
		const D3D12_VIEWPORT viewport{ pixelViewport.x, pixelViewport.y,
			pixelViewport.width, pixelViewport.height, pixelViewport.minDepth, pixelViewport.maxDepth };
		const D3D12_RECT scissor{
			static_cast<LONG>(std::floor(viewport.TopLeftX)),
			static_cast<LONG>(std::floor(viewport.TopLeftY)),
			static_cast<LONG>(std::ceil(viewport.TopLeftX + viewport.Width)),
			static_cast<LONG>(std::ceil(viewport.TopLeftY + viewport.Height)),
		};
		native->RSSetViewports(1, &viewport);
		native->RSSetScissorRects(1, &scissor);
		if (!m_deferredDebugPipeline.bind(commandList))
			return false;

		native->SetGraphicsRootConstantBufferView(0, m_lightingBuffers[frameIndex].getGpuVirtualAddress());
		native->SetGraphicsRootConstantBufferView(1, m_deferredConstantsBuffers[frameIndex].getGpuVirtualAddress());
		native->DrawInstanced(3, 1, 0, 0);
		return m_depthBuffer.transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	}

	bool DX12Renderer::setDeferredDebugView(const DeferredDebugView view)
	{
		const int value = static_cast<int>(view);
		if (value < 0 || value > static_cast<int>(DeferredDebugView::Cacao))
		{
			LOG_ERROR("[Renderer] Invalid Deferred debug view {}.", value);
			return false;
		}
		m_deferredDebugView = value;
		return true;
	}

	bool DX12Renderer::setCacaoSettings(const CacaoSettings& settings)
	{
		if (!settings.validate())
			return false;
		m_cacaoSettings = settings;
		return true;
	}

	bool DX12Renderer::processImGuiMessage(const HWND hwnd, const UINT message, const WPARAM wparam, const LPARAM lparam)
	{
		return m_imguiSystem != nullptr && m_imguiSystem->processMessage(hwnd, message, wparam, lparam);
	}

	bool DX12Renderer::rebuildGraphicsPipelines()
	{
		const auto modelVertexShader = m_shaderManager.get(m_modelVertexShaderID);
		const auto skinningComputeShader = m_shaderManager.get(m_skinningComputeShaderID);
		const auto modelPixelShader = m_shaderManager.get(m_modelPixelShaderID);
		const auto alphaTestPixelShader = m_shaderManager.get(m_alphaTestPixelShaderID);
		const auto depthAlphaTestPixelShader = m_shaderManager.get(m_depthAlphaTestPixelShaderID);
		const auto gbufferPixelShader = m_shaderManager.get(m_gbufferPixelShaderID);
		const auto gbufferAlphaTestPixelShader = m_shaderManager.get(m_gbufferAlphaTestPixelShaderID);
		const auto deferredVertexShader = m_shaderManager.get(m_deferredVertexShaderID);
		const auto deferredLightingComputeShader = m_shaderManager.get(m_deferredLightingComputeShaderID);
		const auto sssrEnvironmentShader = m_shaderManager.get(m_sssrEnvironmentShaderID);
		const auto deferredDebugPixelShader = m_shaderManager.get(m_deferredDebugPixelShaderID);
		const auto postProcessVertexShader = m_shaderManager.get(m_postProcessVertexShaderID);
		const auto postProcessToneMappingShader = m_shaderManager.get(m_postProcessToneMappingShaderID);
		const auto postProcessOutputShader = m_shaderManager.get(m_postProcessOutputShaderID);
		PostProcessBuiltinShaders postProcessBuiltins;
		for (std::size_t index = 0; index < postProcessBuiltins.size(); ++index)
			postProcessBuiltins[index] = m_shaderManager.get(m_postProcessBuiltinShaderIDs[index]);
		PostProcessBloomShaders postProcessBloom;
		for (std::size_t index = 0; index < postProcessBloom.size(); ++index)
			postProcessBloom[index] = m_shaderManager.get(m_postProcessBloomShaderIDs[index]);
		const auto lightShaftsComputeShader = m_shaderManager.get(m_lightShaftsComputeShaderID);
		const auto lightShaftsFallbackShader = m_shaderManager.get(m_lightShaftsFallbackShaderID);
		const auto autoExposureComputeShader = m_shaderManager.get(m_autoExposureComputeShaderID);
		const auto debugVertexShader = m_shaderManager.get(m_debugVertexShaderID);
		const auto debugShapeVertexShader = m_shaderManager.get(m_debugShapeVertexShaderID);
		const auto debugPixelShader = m_shaderManager.get(m_debugPixelShaderID);
		const auto particleVertexShader = m_shaderManager.get(m_particleVertexShaderID);
		const auto particlePixelShader = m_shaderManager.get(m_particlePixelShaderID);
		const auto particleSimulationShader = m_shaderManager.get(m_particleSimulationShaderID);
		const auto particleCompactionShader = m_shaderManager.get(m_particleCompactionShaderID);
		const auto particleSortShader = m_shaderManager.get(m_particleSortShaderID);
		const auto particleSortedVertexShader = m_shaderManager.get(m_particleSortedVertexShaderID);
		const auto particleSortedPixelShader = m_shaderManager.get(m_particleSortedPixelShaderID);
		const auto hizShader = m_shaderManager.get(m_hizShaderID);
		const auto occlusionShader = m_shaderManager.get(m_occlusionShaderID);
		if (!modelVertexShader || !skinningComputeShader || !modelPixelShader || !alphaTestPixelShader || !depthAlphaTestPixelShader
			|| !gbufferPixelShader || !gbufferAlphaTestPixelShader || !deferredVertexShader
			|| !deferredLightingComputeShader || !sssrEnvironmentShader || !deferredDebugPixelShader
			|| !postProcessVertexShader || !postProcessToneMappingShader || !postProcessOutputShader
			|| !debugVertexShader || !debugShapeVertexShader || !debugPixelShader
			|| !particleVertexShader || !particlePixelShader
			|| !particleSimulationShader || !particleCompactionShader
			|| !particleSortShader || !particleSortedVertexShader || !particleSortedPixelShader
			|| !hizShader || !occlusionShader
			|| !modelVertexShader->isCompiled() || !skinningComputeShader->isCompiled() || !modelPixelShader->isCompiled()
			|| !alphaTestPixelShader->isCompiled() || !depthAlphaTestPixelShader->isCompiled()
			|| !gbufferPixelShader->isCompiled() || !gbufferAlphaTestPixelShader->isCompiled()
			|| !deferredVertexShader->isCompiled() || !deferredLightingComputeShader->isCompiled()
			|| !sssrEnvironmentShader->isCompiled()
			|| !deferredDebugPixelShader->isCompiled()
			|| !postProcessVertexShader->isCompiled() || !postProcessToneMappingShader->isCompiled()
			|| !postProcessOutputShader->isCompiled()
			|| !debugVertexShader->isCompiled() || !debugShapeVertexShader->isCompiled() || !debugPixelShader->isCompiled()
			|| !particleVertexShader->isCompiled()
			|| !particlePixelShader->isCompiled() || !particleSimulationShader->isCompiled()
			|| !particleCompactionShader->isCompiled()
			|| !particleSortShader->isCompiled() || !particleSortedVertexShader->isCompiled()
			|| !particleSortedPixelShader->isCompiled()
			|| !hizShader->isCompiled() || !occlusionShader->isCompiled())
		{
			LOG_ERROR("[DX12] 有効なModel Shaderがロードされていません");
			return false;
		}

		D3D12_ROOT_PARAMETER objectConstants{};
		objectConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		objectConstants.Descriptor.ShaderRegister = 5;
		objectConstants.Descriptor.RegisterSpace = 0;
		objectConstants.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		D3D12_ROOT_PARAMETER bonePalette{};
		bonePalette.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		bonePalette.Descriptor.ShaderRegister = 1;
		bonePalette.Descriptor.RegisterSpace = 0;
		bonePalette.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		D3D12_ROOT_PARAMETER materialConstants{};
		materialConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		materialConstants.Descriptor.ShaderRegister = 2;
		materialConstants.Descriptor.RegisterSpace = 0;
		materialConstants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_PARAMETER materialTextureIndices{};
		materialTextureIndices.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		materialTextureIndices.Constants = { 7, 0, 8 + TERRAIN_LAYER_TEXTURE_COUNT };
		materialTextureIndices.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_PARAMETER materialProperties{};
		materialProperties.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		materialProperties.Constants.ShaderRegister = 3;
		materialProperties.Constants.RegisterSpace = 0;
		materialProperties.Constants.Num32BitValues = 17;
		materialProperties.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_PARAMETER lighting{};
		lighting.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		lighting.Descriptor.ShaderRegister = 4;
		lighting.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		std::array<D3D12_ROOT_PARAMETER, 9> rootParameters = {
			objectConstants, bonePalette, materialConstants,
			materialTextureIndices, materialProperties, lighting,
		};
		auto& cachedSkinningFlag = rootParameters[6];
		cachedSkinningFlag.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		cachedSkinningFlag.Constants = { 5, 0, 1 };
		cachedSkinningFlag.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		rootParameters[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		rootParameters[7].Descriptor.ShaderRegister = 22;
		rootParameters[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		rootParameters[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		rootParameters[8].Constants = { 8, 0, 16 };
		rootParameters[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		const DX12GraphicsPipelineConfig modelConfig{
			.vertexShader = modelVertexShader.get(),
			.pixelShader = modelPixelShader.get(),
			.inputLayout = MODEL_INPUT_LAYOUT,
			.rootParameters = rootParameters,
			.renderTargetFormat = DXGI_FORMAT_R8G8B8A8_UNORM,
			.depthStencilFormat = DXGI_FORMAT_D32_FLOAT,
			.enableDirectResourceHeapIndexing = true,
			.enableDirectSamplerHeapIndexing = true,
		};
		DX12GraphicsPipelineConfig transparentModelConfig = modelConfig;
		transparentModelConfig.enableAlphaBlend = true;
		transparentModelConfig.enableDepthWrite = false;
		DX12GraphicsPipelineConfig alphaTestModelConfig = modelConfig;
		alphaTestModelConfig.pixelShader = alphaTestPixelShader.get();
		alphaTestModelConfig.enableDepthWrite = false;
		alphaTestModelConfig.depthComparison = D3D12_COMPARISON_FUNC_EQUAL;
		DX12GraphicsPipelineConfig opaqueModelConfig = modelConfig;
		opaqueModelConfig.enableDepthWrite = false;
		opaqueModelConfig.depthComparison = D3D12_COMPARISON_FUNC_EQUAL;
		constexpr std::array gbufferFormats = {
			DXGI_FORMAT_R8G8B8A8_UNORM,
			DXGI_FORMAT_R16G16B16A16_FLOAT,
			DXGI_FORMAT_R8G8B8A8_UNORM,
			DXGI_FORMAT_R16G16B16A16_FLOAT,
			DXGI_FORMAT_R16G16B16A16_FLOAT,
		};
		DX12GraphicsPipelineConfig gbufferModelConfig = opaqueModelConfig;
		gbufferModelConfig.pixelShader = gbufferPixelShader.get();
		gbufferModelConfig.renderTargetFormat = DXGI_FORMAT_UNKNOWN;
		gbufferModelConfig.renderTargetFormats = gbufferFormats;
		DX12GraphicsPipelineConfig gbufferAlphaTestModelConfig = gbufferModelConfig;
		gbufferAlphaTestModelConfig.pixelShader = gbufferAlphaTestPixelShader.get();
		DX12GraphicsPipelineConfig deferredTransparentModelConfig = transparentModelConfig;
		deferredTransparentModelConfig.renderTargetFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		DX12GraphicsPipelineConfig depthOnlyModelConfig = modelConfig;
		depthOnlyModelConfig.pixelShader = nullptr;
		depthOnlyModelConfig.renderTargetFormat = DXGI_FORMAT_UNKNOWN;
		DX12GraphicsPipelineConfig depthAlphaTestModelConfig = depthOnlyModelConfig;
		depthAlphaTestModelConfig.pixelShader = depthAlphaTestPixelShader.get();
		DX12GraphicsPipeline nextModelPipeline;
		DX12GraphicsPipeline nextAlphaTestModelPipeline;
		DX12GraphicsPipeline nextTransparentModelPipeline;
		DX12GraphicsPipeline nextDepthOnlyModelPipeline;
		DX12GraphicsPipeline nextDepthAlphaTestModelPipeline;
		DX12GraphicsPipeline nextGBufferModelPipeline;
		DX12GraphicsPipeline nextGBufferAlphaTestModelPipeline;
		DX12GraphicsPipeline nextDeferredTransparentModelPipeline;
		DX12ComputePipeline nextDeferredLightingPipeline;
		DX12ComputePipeline nextSssrEnvironmentPipeline;
		DX12GraphicsPipeline nextDeferredDebugPipeline;
		DX12ComputePipeline nextHiZPipeline;
		DX12ComputePipeline nextOcclusionPipeline;
		DX12ComputePipeline nextSkinningPipeline;

		std::array<D3D12_ROOT_PARAMETER, 4> skinningParameters{};
		skinningParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		skinningParameters[0].Descriptor.ShaderRegister = 20;
		skinningParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		skinningParameters[1].Descriptor.ShaderRegister = 0;
		skinningParameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		skinningParameters[2].Descriptor.ShaderRegister = 1;
		skinningParameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		skinningParameters[3].Constants = { 6, 0, 2 };

		D3D12_ROOT_PARAMETER deferredLightingConstants{};
		deferredLightingConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		deferredLightingConstants.Descriptor.ShaderRegister = 4;
		deferredLightingConstants.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_PARAMETER deferredPassConstants{};
		deferredPassConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		deferredPassConstants.Descriptor.ShaderRegister = 5;
		deferredPassConstants.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		std::array<D3D12_ROOT_PARAMETER, 2> deferredRootParameters{};
		deferredRootParameters[0] = deferredLightingConstants;
		deferredRootParameters[1] = deferredPassConstants;
		const DX12GraphicsPipelineConfig deferredDebugConfig{
			.vertexShader = deferredVertexShader.get(),
			.pixelShader = deferredDebugPixelShader.get(),
			.rootParameters = deferredRootParameters,
			.renderTargetFormat = DXGI_FORMAT_R8G8B8A8_UNORM,
			.enableDirectResourceHeapIndexing = true,
		};
		std::array<D3D12_ROOT_PARAMETER, 3> deferredComputeParameters{};
		std::copy(deferredRootParameters.begin(), deferredRootParameters.end(), deferredComputeParameters.begin());
		for (auto& parameter : deferredComputeParameters)
			parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		deferredComputeParameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		deferredComputeParameters[2].Constants = { 6, 0, 3 };
		std::array<D3D12_ROOT_PARAMETER, 1> environmentParameters{};
		environmentParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		environmentParameters[0].Constants = { 0, 0, 7 };
		if (!nextModelPipeline.initialize(*m_device.get(), opaqueModelConfig)
			|| !nextAlphaTestModelPipeline.initialize(*m_device.get(), alphaTestModelConfig)
			|| !nextTransparentModelPipeline.initialize(*m_device.get(), transparentModelConfig)
			|| !nextDepthOnlyModelPipeline.initialize(*m_device.get(), depthOnlyModelConfig)
			|| !nextDepthAlphaTestModelPipeline.initialize(*m_device.get(), depthAlphaTestModelConfig)
			|| !nextGBufferModelPipeline.initialize(*m_device.get(), gbufferModelConfig)
			|| !nextGBufferAlphaTestModelPipeline.initialize(*m_device.get(), gbufferAlphaTestModelConfig)
			|| !nextDeferredTransparentModelPipeline.initialize(*m_device.get(), deferredTransparentModelConfig)
			|| !nextSkinningPipeline.initialize(*m_device.get(), *skinningComputeShader, skinningParameters)
			|| !nextDeferredLightingPipeline.initialize(*m_device.get(), *deferredLightingComputeShader,
				deferredComputeParameters, {}, true, true)
			|| !nextSssrEnvironmentPipeline.initialize(*m_device.get(), *sssrEnvironmentShader,
				environmentParameters, {}, true, true)
			|| !nextDeferredDebugPipeline.initialize(*m_device.get(), deferredDebugConfig)
			|| !DX12GpuOcclusionCulling::createPipelines(*m_device.get(), *hizShader, *occlusionShader,
				nextHiZPipeline, nextOcclusionPipeline)
			|| !DebugPrimitive::instance().rebuildPipeline(*debugVertexShader, *debugShapeVertexShader, *debugPixelShader)
			|| !m_materialGpuCache.rebuildAll()
			|| !m_particleRenderer.rebuildPipeline(
				*particleVertexShader, *particlePixelShader,
				*particleSimulationShader, *particleCompactionShader,
				*particleSortShader, *particleSortedVertexShader, *particleSortedPixelShader)
			|| !m_postProcess.rebuild(postProcessVertexShader, postProcessToneMappingShader, postProcessOutputShader,
				postProcessBuiltins, postProcessBloom, lightShaftsComputeShader, lightShaftsFallbackShader,
				autoExposureComputeShader))
		{
			return false;
		}
		m_modelPipeline.swap(nextModelPipeline);
		m_skinningPipeline.swap(nextSkinningPipeline);
		m_alphaTestModelPipeline.swap(nextAlphaTestModelPipeline);
		m_transparentModelPipeline.swap(nextTransparentModelPipeline);
		m_depthOnlyModelPipeline.swap(nextDepthOnlyModelPipeline);
		m_depthAlphaTestModelPipeline.swap(nextDepthAlphaTestModelPipeline);
		m_gbufferModelPipeline.swap(nextGBufferModelPipeline);
		m_gbufferAlphaTestModelPipeline.swap(nextGBufferAlphaTestModelPipeline);
		m_deferredTransparentModelPipeline.swap(nextDeferredTransparentModelPipeline);
		m_deferredLightingPipeline.swap(nextDeferredLightingPipeline);
		m_sssrEnvironmentPipeline.swap(nextSssrEnvironmentPipeline);
		m_deferredDebugPipeline.swap(nextDeferredDebugPipeline);
		m_occlusionPipeline.swap(nextOcclusionPipeline);
		m_hizPipeline.swap(nextHiZPipeline);
		return true;
	}

	bool DX12Renderer::buildModelRenderQueue(std::vector<ModelHandle>& usedModels, std::vector<MaterialHandle>& usedMaterials)
	{
		FrameProfiler::ScopedCpuTimer profile(FrameProfileMetric::RenderQueue);
		m_modelRenderQueue.clear();
		m_frameStatistics = {};
		ModelRenderSubmissionQueue::instance().consume(m_modelSubmissions);
		m_modelRenderQueue.reserve(m_modelSubmissions.size());
		usedModels.reserve(m_modelSubmissions.size());
		usedMaterials.reserve(m_modelSubmissions.size());
		std::array<CameraFrustum, SHADOW_CASCADE_COUNT> shadowFrusta{};
		if (m_shadowViewProjection)
		{
			for (std::size_t cascade = 0; cascade < SHADOW_CASCADE_COUNT; ++cascade)
			{
				shadowFrusta[cascade] = CameraUtils::buildWorldFrustum(
					(*m_shadowViewProjection)[cascade], Matrix::Identity);
				// A caster can be arbitrarily far toward the light while affecting a receiver.
				shadowFrusta[cascade].planes[4] = { 0.0, 0.0, 0.0, 1.0 };
				shadowFrusta[cascade].planes[5] = { 0.0, 0.0, 0.0, 1.0 };
			}
		}

		for (const ModelRenderSubmission& batch : m_modelSubmissions)
		{
			if (batch.gpuVegetation)
			{
				const auto& data = *batch.gpuVegetation;
				Microsoft::WRL::ComPtr<ID3D12Device> owner;
				if (!batch.modelSnapshot || batch.instanceTransforms || batch.terrainGpuMesh || batch.terrainLod || batch.skinningPalette
					|| !data.transforms || !data.count || !data.transforms->get() || !data.count->get()
					|| data.capacity > 25000 || data.transforms->getDescription().Width < std::max(1u, data.capacity) * sizeof(Matrix)
					|| data.count->getDescription().Width != sizeof(std::uint32_t)
					|| data.transforms->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
					|| data.count->getCurrentState() != D3D12_RESOURCE_STATE_COMMON
					|| FAILED(data.transforms->get()->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != m_device.get()
					|| FAILED(data.count->get()->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != m_device.get())
				{
					LOG_ERROR("[TerrainVegetation] Invalid GPU vegetation submission/resources.");
					return false;
				}
				if (data.capacity == 0)
					continue;
			}
			ModelRenderSubmission instanceSubmission;
			if (batch.instanceTransforms)
				instanceSubmission = batch;
			const ModelRenderSubmission& submission = batch.instanceTransforms ? instanceSubmission : batch;
			const std::size_t instanceCount = batch.instanceTransforms ? batch.instanceTransforms->size() : 1;
			if (batch.instanceTransforms && (!batch.modelSnapshot || batch.skinningPalette || batch.terrainLod))
			{
				LOG_ERROR("[Renderer] Static instance batches require a model snapshot and no skinning or terrain LOD.");
				continue;
			}
			for (std::size_t instanceIndex = 0; instanceIndex < instanceCount; ++instanceIndex)
			{
				if (batch.instanceTransforms)
				{
					instanceSubmission.worldMatrix = (*batch.instanceTransforms)[instanceIndex] * batch.worldMatrix;
					batch.modelSnapshot->boundingBox.Transform(instanceSubmission.worldBounds, instanceSubmission.worldMatrix);
				}
				if (submission.layer >= 32
					|| (m_cameraCullingMask & (1u << submission.layer)) == 0)
				{
					++m_frameStatistics.culledObjects;
					if (submission.terrainLod)
						m_frameStatistics.terrainCulledChunks += static_cast<std::uint32_t>(submission.terrainLod->chunks.size());
					continue;
				}

				const bool gpuTerrain = submission.terrainGpuMesh != nullptr;
				if (gpuTerrain && (submission.skinningPalette || submission.instanceTransforms))
				{
					LOG_ERROR("[TerrainDraw] GPU terrain does not support instancing or skeletal animation.");
					return false;
				}
				if (gpuTerrain && !validateTerrainDrawResources(*submission.terrainGpuMesh, *m_device.get()))
					return false;
				const bool submitsShadow = m_shadowViewProjection.has_value() && submission.castShadows;
				bool outsideCamera = !gpuTerrain && submission.skinningPalette == nullptr && m_frustum
					&& !isVisible(*m_frustum, submission.worldBounds);
				if (outsideCamera)
					++m_frameStatistics.culledObjects;
				if (outsideCamera && !submitsShadow)
				{
					if (submission.terrainLod)
						m_frameStatistics.terrainCulledChunks += static_cast<std::uint32_t>(submission.terrainLod->chunks.size());
					continue;
				}

				ModelGpuResource* const gpuModel = gpuTerrain ? nullptr
					: m_modelGpuCache.getOrCreate(submission.model, submission.modelSnapshot);
				if (!gpuTerrain && (gpuModel == nullptr || gpuModel->source == nullptr))
					continue;
				if (!gpuTerrain && submission.terrainLod && (submission.terrainLod->chunks.size() != gpuModel->meshes.size()
					|| !validateTerrainLodSettings(submission.terrainLod->settings)))
				{
					LOG_ERROR("[TerrainLod] Queued LOD metadata does not match the model snapshot.");
					continue;
				}

				if (submission.skinningPalette != nullptr)
				{
					m_animatedMeshBounds.resize(gpuModel->meshes.size());
					AABB objectBounds{};
					bool hasBounds = false;
					bool allBoundsValid = true;
					for (std::size_t meshIndex = 0; meshIndex < gpuModel->meshes.size(); ++meshIndex)
					{
						AnimatedMeshBounds& pose = m_animatedMeshBounds[meshIndex];
						pose = {};
						const auto& gpuMesh = gpuModel->meshes[meshIndex];
						if (gpuMesh == nullptr)
							continue;
						pose.valid = gpuMesh->skinningBounds.calculate(*submission.skinningPalette,
							gpuMesh->nodeTransform * submission.worldMatrix, pose.worldBounds);
						if (!pose.valid && submitsShadow)
							pose.valid = gpuMesh->skinningBounds.calculateVertices(
								gpuModel->source->meshes[meshIndex].vertices, *submission.skinningPalette,
								gpuMesh->nodeTransform * submission.worldMatrix, pose.worldBounds);
						allBoundsValid = allBoundsValid && pose.valid;
						if (pose.valid)
						{
							if (hasBounds)
								AABB::CreateMerged(objectBounds, objectBounds, pose.worldBounds);
							else
								objectBounds = pose.worldBounds;
							hasBounds = true;
						}
					}
					outsideCamera = allBoundsValid && hasBounds && m_frustum && !isVisible(*m_frustum, objectBounds);
					if (outsideCamera)
						++m_frameStatistics.culledObjects;
					if (outsideCamera && !submitsShadow)
						continue;
				}

				bool objectVisible = false;
				bool modelResourceUsed = false;
				const auto drawMeshCount = gpuTerrain ? std::size_t{ 1 } : gpuModel->meshes.size();
				const MeshResource gpuTerrainPlaceholder;
				for (std::size_t meshIndex = 0; meshIndex < drawMeshCount; ++meshIndex)
				{
					const ModelGpuMesh* const gpuMesh = gpuTerrain ? nullptr : gpuModel->meshes[meshIndex].get();
					if (!gpuTerrain && gpuMesh == nullptr)
						continue;
					const MeshResource& mesh = gpuTerrain ? gpuTerrainPlaceholder : gpuModel->source->meshes[meshIndex];
					const Matrix meshWorldMatrix = gpuTerrain || submission.gpuVegetation
						? submission.worldMatrix : gpuMesh->nodeTransform * submission.worldMatrix;
					AABB meshWorldBounds = submission.worldBounds;
					if (!gpuTerrain && !submission.gpuVegetation)
						mesh.boundingBox.Transform(meshWorldBounds, meshWorldMatrix);
					const bool boundsCullable = submission.skinningPalette == nullptr
						|| m_animatedMeshBounds[meshIndex].valid;
					if (submission.skinningPalette != nullptr && boundsCullable)
						meshWorldBounds = m_animatedMeshBounds[meshIndex].worldBounds;
					const TerrainChunkLod* terrain = !gpuTerrain && submission.terrainLod ? &submission.terrainLod->chunks[meshIndex] : nullptr;
					std::size_t modelLodIndex = 0;
					if (!gpuTerrain && !terrain && !submission.gpuVegetation && submission.skinningPalette == nullptr)
						modelLodIndex = selectModelLodIndex(mesh, meshWorldMatrix, meshWorldBounds, m_cameraPosition,
							m_cameraForward, m_unjitteredProjection, m_currentRenderSize, m_cameraNearClip);
					if (modelLodIndex != 0
						&& mesh.lods[modelLodIndex - 1].subMeshes.size() != mesh.subMeshes.size())
					{
						LOG_ERROR("[ModelLod] Selected LOD does not match the base submesh layout.");
						continue;
					}
					const bool terrainInCamera = !terrain || !m_frustum || isVisible(*m_frustum, meshWorldBounds);
					std::array<bool, SHADOW_CASCADE_COUNT> inShadow{};
					bool inAnyShadow = false;
					if (submitsShadow)
					{
						for (std::size_t cascade = 0; cascade < SHADOW_CASCADE_COUNT; ++cascade)
						{
							inShadow[cascade] = gpuTerrain || !boundsCullable || isVisible(shadowFrusta[cascade], meshWorldBounds);
							inAnyShadow = inAnyShadow || inShadow[cascade];
						}
					}
					std::uint32_t terrainLevel = 0;
					if (terrain)
					{
						if (terrain->levelCount == 0 || terrain->levelCount > terrain->levels.size()
							|| mesh.subMeshes.size() != 1 || terrain->levels[0].start != mesh.subMeshes[0].indexStart
							|| terrain->levels[0].count != mesh.subMeshes[0].indexCount
							|| !std::ranges::all_of(std::span(terrain->levels).first(terrain->levelCount),
								[&mesh](const auto range)
								{
									return range.count > 0 && range.count % 3 == 0 && range.start % 3 == 0
										&& range.start <= mesh.indices.size() && range.count <= mesh.indices.size() - range.start;
								}))
						{
							LOG_ERROR("[TerrainLod] Queued index ranges do not match full-resolution chunk geometry.");
							continue;
						}
						if (!terrainInCamera)
							++m_frameStatistics.terrainCulledChunks;
						if (!terrainInCamera && !inAnyShadow)
							continue;
						terrainLevel = selectTerrainLod(submission.terrainLod->settings, meshWorldBounds,
							m_cameraPosition, terrain->levelCount);
					}

					const auto submitSubMesh = [&](const std::uint32_t indexStart, const std::uint32_t indexCount,
						const std::uint32_t materialIndex, const SubMeshResource* lodSubMesh)
						{
							const auto availableIndices = gpuTerrain
								? submission.terrainGpuMesh->chunkDrawIndexBufferView.SizeInBytes / sizeof(std::uint32_t) : mesh.indices.size();
							if (indexCount == 0 || indexStart > availableIndices
								|| indexCount > availableIndices - indexStart)
								return;

							MaterialHandle materialHandle = materialIndex < submission.materials.size()
								? submission.materials[materialIndex] : MaterialHandle::Invalid();
							const auto materialSnapshot = submission.materialSnapshots && materialIndex < submission.materialSnapshots->size()
								? (*submission.materialSnapshots)[materialIndex] : (materialIndex == 0 ? submission.materialSnapshot : nullptr);
							MaterialGpuResource* const gpuMaterial = m_materialGpuCache.getOrCreate(materialHandle, materialSnapshot);
							if (gpuMaterial == nullptr || gpuMaterial->source == nullptr)
								return;
							materialHandle = gpuMaterial->handle;
							RenderPassType pass = RenderPassType::Opaque;
							if (gpuMaterial->source->renderState.surfaceType == MaterialSurfaceType::AlphaTest)
								pass = RenderPassType::AlphaTest;
							else if (gpuMaterial->source->renderState.surfaceType == MaterialSurfaceType::Transparent)
								pass = RenderPassType::Transparent;
							const bool useLod = pass == RenderPassType::Opaque && lodSubMesh != nullptr;
							const std::uint32_t drawIndexStart = useLod ? lodSubMesh->indexStart : indexStart;
							const std::uint32_t drawIndexCount = useLod ? lodSubMesh->indexCount : indexCount;
							if (drawIndexCount == 0 || drawIndexStart > availableIndices
								|| drawIndexCount > availableIndices - drawIndexStart)
							{
								if (useLod)
									LOG_ERROR("[ModelLod] Selected LOD index range is outside the mesh index buffer.");
								return;
							}
							if ((gpuTerrain || submission.gpuVegetation) && pass == RenderPassType::Transparent)
							{
								LOG_ERROR("[TerrainDraw] GPU terrain requires an opaque or alpha-test material.");
								return;
							}
							const Vector3 cameraRelativePosition = Vector3(meshWorldBounds.Center) - m_cameraPosition;
							RenderItem colorItem{
								.vertexBuffer = gpuTerrain ? &submission.terrainGpuMesh->vertexBufferView : &gpuMesh->vertexBufferView,
								.indexBuffer = gpuTerrain ? &submission.terrainGpuMesh->chunkDrawIndexBufferView : &gpuMesh->indexBufferView,
								.worldMatrix = meshWorldMatrix,
								.worldBounds = meshWorldBounds,
								.indexStart = drawIndexStart,
								.indexCount = drawIndexCount,
								.objectID = submission.objectID,
								.pipelineID = static_cast<std::uint32_t>(pass),
								.shaderVariantID = gpuMaterial->shaderVariantID,
								.material = materialHandle,
								.materialSnapshot = materialSnapshot,
								.surfaceType = gpuMaterial->source->renderState.surfaceType,
								.materialProperties = submission.materialProperties,
								.textureID = gpuMaterial->baseColorTexture.index,
								.hasSkinWeights = !gpuTerrain && gpuMesh->hasSkinWeights,
								.skinningPalette = submission.skinningPalette,
								.bonePaletteBuffer = gpuTerrain ? nullptr : &gpuModel->bonePaletteBuffer,
								.meshID = static_cast<std::uint32_t>(meshIndex),
								.cameraDepth = cameraRelativePosition.x * m_cameraForward.x
									+ cameraRelativePosition.y * m_cameraForward.y
									+ cameraRelativePosition.z * m_cameraForward.z,
								.pass = pass,
								.animationBoundsValid = submission.skinningPalette != nullptr && boundsCullable,
								.receiveSssr = submission.receiveSssr,
								.terrainGpuMesh = gpuTerrain ? submission.terrainGpuMesh.get() : nullptr,
								.terrainLodSettings = gpuTerrain ? &submission.terrainGpuMesh->lodSettings : nullptr,
								.gpuVegetation = submission.gpuVegetation.get(),
								.vegetationNodeMatrix = submission.gpuVegetation ? gpuMesh->nodeTransform : Matrix::Identity,
							};
							const CameraFrustum* const cullingFrustum = !gpuTerrain && m_frustum ? &*m_frustum : nullptr;
							const bool submitted = terrainInCamera && m_modelRenderQueue.submit(colorItem, cullingFrustum);
							if (submitted && gpuTerrain)
							{
								m_frameStatistics.terrainGpuLodChunks += submission.terrainGpuMesh->chunkCount;
								m_frameStatistics.terrainTriangles += indexCount / 3;
								m_frameStatistics.terrainFullTriangles += indexCount / 3;
							}
							if (submitted && terrain)
							{
								++m_frameStatistics.terrainVisibleChunks;
								++m_frameStatistics.terrainLodChunks[terrainLevel];
								m_frameStatistics.terrainTriangles += indexCount / 3;
								m_frameStatistics.terrainFullTriangles += terrain->levels[0].count / 3;
							}
							bool materialUsed = submitted;
							if (submitted && pass != RenderPassType::Transparent)
							{
								RenderItem depthItem = colorItem;
								depthItem.pipelineID = depthItem.surfaceType == MaterialSurfaceType::AlphaTest ? 1u : 0u;
								depthItem.pass = RenderPassType::DepthOnly;
								m_modelRenderQueue.submit(depthItem);
							}
							if (inAnyShadow && pass != RenderPassType::Transparent)
							{
								RenderItem shadowItem = colorItem;
								shadowItem.pipelineID = colorItem.surfaceType == MaterialSurfaceType::AlphaTest ? 1u : 0u;
								if (useLod)
								{
									shadowItem.indexStart = indexStart;
									shadowItem.indexCount = indexCount;
								}
								if (terrain)
								{
									// Shadows retain full resolution, independent of camera LOD or visibility.
									shadowItem.indexStart = terrain->levels[0].start;
									shadowItem.indexCount = terrain->levels[0].count;
								}
								for (std::size_t cascade = 0; cascade < SHADOW_CASCADE_COUNT; ++cascade)
								{
									if (!inShadow[cascade])
										continue;
									shadowItem.pass = static_cast<RenderPassType>(
										static_cast<std::size_t>(RenderPassType::Shadow) + cascade);
									const bool shadowSubmitted = m_modelRenderQueue.submit(shadowItem);
									if (shadowSubmitted)
									{
										++m_frameStatistics.shadowItems[cascade];
										m_frameStatistics.shadowTriangles[cascade] += shadowItem.indexCount / 3;
									}
									if (shadowSubmitted && (terrain || gpuTerrain))
									{
										m_frameStatistics.terrainShadowChunks += gpuTerrain
											? submission.terrainGpuMesh->chunkCount : 1u;
										m_frameStatistics.terrainShadowTriangles += shadowItem.indexCount / 3;
									}
									materialUsed = shadowSubmitted || materialUsed;
								}
							}
							objectVisible = submitted || objectVisible;
							modelResourceUsed = materialUsed || modelResourceUsed;
							if (materialUsed && std::find(usedMaterials.begin(), usedMaterials.end(), materialHandle) == usedMaterials.end())
								usedMaterials.push_back(materialHandle);
						};

					if (gpuTerrain)
						submitSubMesh(0, submission.terrainGpuMesh->indexCount, 0, nullptr);
					else if (terrain)
					{
						const auto range = terrain->levels[terrainLevel];
						submitSubMesh(range.start, range.count, 0, nullptr);
					}
					else if (mesh.subMeshes.empty())
						submitSubMesh(0, static_cast<std::uint32_t>(mesh.indices.size()), 0, nullptr);
					else
					{
						for (std::size_t subMeshIndex = 0; subMeshIndex < mesh.subMeshes.size(); ++subMeshIndex)
						{
							const SubMeshResource& subMesh = mesh.subMeshes[subMeshIndex];
							const SubMeshResource* lodSubMesh = modelLodIndex == 0 ? nullptr
								: &mesh.lods[modelLodIndex - 1].subMeshes[subMeshIndex];
							submitSubMesh(subMesh.indexStart, subMesh.indexCount, subMesh.materialIndex, lodSubMesh);
						}
					}
				}

				if (objectVisible)
				{
					++m_frameStatistics.visibleObjects;
				}
				if (!gpuTerrain && modelResourceUsed
					&& std::find(usedModels.begin(), usedModels.end(), submission.model) == usedModels.end())
					usedModels.push_back(submission.model);
			}
		}

		if (m_shadowViewProjection)
		{
			std::array<ShadowDepthRange, SHADOW_CASCADE_COUNT> ranges{};
			std::array<float, SHADOW_CASCADE_COUNT> depthScale{};
			for (const RenderItem& item : m_modelRenderQueue.getItems())
			{
				if (!isShadowPass(item.pass))
					continue;
				const std::size_t cascade = shadowCascadeIndex(item.pass);
				const Matrix& matrix = (*m_shadowViewProjection)[cascade];
				if (!item.hasCullableBounds() || !ranges[cascade].include(matrix, item.worldBounds))
				{
					LOG_ERROR("[Shadow] Cannot determine a finite caster depth range for cascade {}.", cascade);
					return false;
				}
			}
			for (std::size_t cascade = 0; cascade < SHADOW_CASCADE_COUNT; ++cascade)
			{
				Matrix& matrix = (*m_shadowViewProjection)[cascade];
				if (!ranges[cascade].apply(matrix, depthScale[cascade]))
				{
					LOG_ERROR("[Shadow] Cannot fit the depth range for cascade {}.", cascade);
					return false;
				}
				m_lighting.shadowViewProjection[cascade] = matrix;
			}
			m_lighting.shadowDepthScale = Vector4(depthScale[0], depthScale[1], depthScale[2], 0.0f);
		}
		m_modelRenderQueue.sort();
		m_frameStatistics.renderItemCount = static_cast<std::uint32_t>(m_modelRenderQueue.getItems().size());
		return true;
	}

	bool DX12Renderer::renderModelQueue(DX12CommandList& commandList, const std::uint32_t frameIndex)
	{
		m_executionLists.clear();
		m_queryListRecorded = false;
		{
			FrameProfiler::ScopedCpuTimer profile(FrameProfileMetric::DrawPreparation);
			if (!prepareModelDraws(frameIndex))
				return false;
		}
		if (!recordSkinning(commandList, frameIndex) || !recordVegetationArguments(commandList, frameIndex))
			return false;
		std::array<CameraFrustum, SHADOW_CASCADE_COUNT> shadowFrusta{};
		if (m_shadowViewProjection)
			for (std::size_t cascade = 0; cascade < SHADOW_CASCADE_COUNT; ++cascade)
			{
				shadowFrusta[cascade] = CameraUtils::buildWorldFrustum((*m_shadowViewProjection)[cascade], Matrix::Identity);
				shadowFrusta[cascade].planes[4] = { 0.0, 0.0, 0.0, 1.0 };
				shadowFrusta[cascade].planes[5] = { 0.0, 0.0, 0.0, 1.0 };
			}
		if (!m_terrainLodSelection[frameIndex].record(commandList, *m_device.get(), m_directFence,
			m_modelRenderQueue.getItems(), m_cameraPosition, m_frustum ? &*m_frustum : nullptr, shadowFrusta))
			return false;
		const bool hasShadow = std::any_of(m_preparedModelDraws.begin(), m_preparedModelDraws.end(),
			[](const DX12PreparedModelDraw& draw) { return isShadowPass(draw.item->pass); });
		if (m_shadowViewProjection.has_value())
		{
			if (!m_shadowMap.transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE))
				return false;
			for (const auto& view : m_shadowDepthStencilViews)
				commandList.getForRecording()->ClearDepthStencilView(
					view.native, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
		}
		if (!commandList.close())
			return false;
		m_executionLists.push_back(commandList.getForExecution());

		const Viewport pixelViewport = CameraUtils::toPixelViewport(m_cameraViewport,
			Vector2(static_cast<float>(m_renderWidth), static_cast<float>(m_renderHeight)));
		DX12ModelRecordingState state{
			.shaderVisibleHeaps = &m_shaderVisibleDescriptorHeaps,
			.lighting = m_lightingBuffers[frameIndex].getGpuVirtualAddress(),
			.colorTarget = m_gameRenderTargetView.native,
			.geometryTargets = {
				m_gbufferRenderTargetViews[0].native, m_gbufferRenderTargetViews[1].native,
				m_gbufferRenderTargetViews[2].native, m_gbufferRenderTargetViews[3].native,
				m_gbufferRenderTargetViews[4].native },
			.deferredTarget = m_deferredLightingRenderTargetView.native,
			.deferred = m_deferredFrameActive,
			.depthTarget = m_depthStencilView.native,
			.shadowTargets = {
				m_shadowDepthStencilViews[0].native, m_shadowDepthStencilViews[1].native,
				m_shadowDepthStencilViews[2].native },
			.viewport = {
				pixelViewport.x, pixelViewport.y, pixelViewport.width, pixelViewport.height,
				pixelViewport.minDepth, pixelViewport.maxDepth },
		};
		state.terrainLods = &m_terrainLodSelection[frameIndex];
		state.vegetationSignature = m_vegetationSignature.Get();
		state.scissor = {
			static_cast<LONG>(std::floor(state.viewport.TopLeftX)), static_cast<LONG>(std::floor(state.viewport.TopLeftY)),
			static_cast<LONG>(std::ceil(state.viewport.TopLeftX + state.viewport.Width)),
			static_cast<LONG>(std::ceil(state.viewport.TopLeftY + state.viewport.Height)) };
		const D3D12_RESOURCE_DESC& shadowDescription = m_shadowMap.getDescription();
		state.shadowViewport = { 0.0f, 0.0f, static_cast<float>(shadowDescription.Width),
			static_cast<float>(shadowDescription.Height), 0.0f, 1.0f };
		state.shadowScissor = { 0, 0, static_cast<LONG>(shadowDescription.Width),
			static_cast<LONG>(shadowDescription.Height) };

		const bool hasColor = std::any_of(m_preparedModelDraws.begin(), m_preparedModelDraws.end(),
			[](const DX12PreparedModelDraw& draw) { return draw.item->pass >= RenderPassType::Opaque; });
		DX12CommandList& queryList = m_queryCommandLists[frameIndex];
		if (hasColor || hasShadow)
		{
			m_queryListRecorded = true;
			if (!queryList.begin(m_directFence))
				return false;
			if (!m_shadowMap.transition(queryList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
				return false;
			ID3D12GraphicsCommandList& native = *queryList.getForRecording();
			native.OMSetRenderTargets(0, nullptr, FALSE, &state.depthTarget);
			native.RSSetViewports(1, &state.viewport);
			native.RSSetScissorRects(1, &state.scissor);
			DX12GpuOcclusionCulling& culling = m_occlusionCulling[frameIndex];
			const bool cullColor = m_enableOcclusionCulling && hasColor
				&& m_cameraClearMode != CameraClearMode::Nothing;
			if ((cullColor && !culling.record(queryList, *m_device.get(), m_directFence,
				m_shaderVisibleDescriptorHeaps, m_depthBuffer,
				m_hizPipeline, m_occlusionPipeline, m_modelRenderQueue, *m_modelInstanceBuffers[frameIndex].get(),
				m_viewProjection, state.viewport, m_enableModelInstancing))
				|| (cullColor && !m_terrainLodSelection[frameIndex].recordOcclusion(
					queryList, culling.getHierarchy(), m_viewProjection, state.viewport)) || !queryList.close())
				return false;
			m_frameStatistics.occlusionBatchCount = cullColor ? culling.getBatchCount() : 0;
			if (m_frameStatistics.occlusionBatchCount != 0)
				state.culling = &culling;
		}

		DX12ModelCommandRecorder& recorder = m_modelCommandRecorders[frameIndex];
		{
			FrameProfiler::ScopedCpuTimer profile(FrameProfileMetric::CommandRecording);
			if (!recorder.record(*m_device.get(), m_directFence, m_preparedModelDraws,
				state, m_enableParallelModelRecording))
				return false;
		}
		if (m_deferredFrameActive && !recordDeferredLighting(frameIndex))
			return false;
		bool queryInserted = !hasColor && !hasShadow;
		bool deferredInserted = !m_deferredFrameActive;
		const auto ranges = recorder.getRanges();
		for (std::size_t index = 0; index < ranges.size(); ++index)
		{
			const RenderPassType pass = m_preparedModelDraws[ranges[index].first].item->pass;
			if (!queryInserted && pass > RenderPassType::Shadow2)
			{
				m_executionLists.push_back(queryList.getForExecution());
				queryInserted = true;
			}
			if (!deferredInserted && pass == RenderPassType::Transparent)
			{
				m_executionLists.push_back(m_deferredLightingCommandLists[frameIndex].getForExecution());
				deferredInserted = true;
			}
			ID3D12CommandList* const native = recorder.getForExecution(index);
			if (native == nullptr)
			{
				LOG_ERROR("[Renderer] Model command list {} was not closed.", index);
				return false;
			}
			m_executionLists.push_back(native);
		}
		const DXGI_FORMAT particleTargetFormat = m_deferredFrameActive
			? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
		const D3D12_CPU_DESCRIPTOR_HANDLE particleTarget = m_deferredFrameActive
			? state.deferredTarget : state.colorTarget;
		const bool particleRenderingEnabled = m_frustum.has_value()
			&& (!m_deferredFrameActive || m_deferredDebugView == 0);
		if (!queryInserted)
			m_executionLists.push_back(queryList.getForExecution());
		if (!deferredInserted)
			m_executionLists.push_back(m_deferredLightingCommandLists[frameIndex].getForExecution());
		if (!m_depthShaderView || !m_depthShaderView->gpu)
		{
			LOG_ERROR("[Renderer] Particle depth SRV is unavailable.");
			return false;
		}
		const ParticleSceneDepth particleDepth{ &m_depthBuffer, m_depthReadOnlyStencilView.native,
			m_depthShaderView->gpu->index, m_inverseViewProjection };
		DX12Resource* const particleSceneColor = m_deferredFrameActive
			? &m_deferredLightingTarget : &m_gameRenderTarget;
		if (!m_particleRenderer.record(frameIndex, m_viewProjection, m_inverseView,
			m_cameraPosition, m_cameraForward, particleTarget, state.depthTarget,
			state.viewport, state.scissor, particleTargetFormat, particleRenderingEnabled,
			&m_particleGpuProfiler, FrameProfiler::instance().currentFrameId(), &particleDepth, particleSceneColor))
		{
			ParticleRenderSubmissionQueue::instance().reportGpuFailure();
			return false;
		}
		m_particleFrameStatistics[frameIndex] = {};
		if (m_particleRenderer.getForExecution(frameIndex) != nullptr)
		{
			m_particleFrameStatistics[frameIndex].drawCalls = m_particleRenderer.drawCount();
			m_particleFrameStatistics[frameIndex].ribbons = m_particleRenderer.renderedRibbonCount();
		}
		if (ID3D12CommandList* const particleList = m_particleRenderer.getForExecution(frameIndex))
			m_executionLists.push_back(particleList);
		const auto& statistics = recorder.getStatistics();
		m_frameStatistics.drawCallCount = statistics.drawCallCount;
		m_frameStatistics.indirectCallCount = statistics.indirectCallCount;
		m_frameStatistics.batchCount = statistics.drawCallCount + statistics.indirectCallCount;
		m_frameStatistics.instanceCount = statistics.instanceCount;
		m_frameStatistics.psoSwitchCount = statistics.psoSwitchCount;
		m_frameStatistics.materialSwitchCount = statistics.materialSwitchCount;
		m_frameStatistics.textureSwitchCount = statistics.textureSwitchCount;
		m_frameStatistics.vertexBufferSwitchCount = statistics.vertexBufferSwitchCount;
		m_frameStatistics.indexBufferSwitchCount = statistics.indexBufferSwitchCount;
		m_frameStatistics.modelCommandListCount = static_cast<std::uint32_t>(ranges.size());
		m_frameStatistics.modelRecordingThreadCount = statistics.recordingThreadCount;
		return true;
	}

	bool DX12Renderer::prepareModelDraws(const std::uint32_t frameIndex)
	{
		m_preparedModelDraws.clear();
		m_currentObjectWorldMatrices.clear();
		m_currentSkinningPalettes.clear();
		if (frameIndex >= FRAME_COUNT)
		{
			LOG_ERROR("[Renderer] Invalid skinning frame index {}.", frameIndex);
			return false;
		}
		m_cachedSkinningBufferCursors[frameIndex] = 0;
		const bool motionBlurHistory = m_deferredFrameActive && m_cameraPostProcess.enabled
			&& m_cameraPostProcess.weight > 0 && m_cameraPostProcess.effects.motionBlur > 0
			&& m_cameraPostProcess.settings.motionBlurEnabled.value
			&& m_cameraPostProcess.settings.motionBlurAmount.value > 0;
		const bool trackSkinningHistory = m_temporalAAActive || m_fsr3FrameActive || motionBlurHistory || m_sssrFrameActive;
		if (!trackSkinningHistory)
			m_previousSkinningPalettes.clear();
		const std::span<const RenderItem> items = m_modelRenderQueue.getItems();
		if (items.empty())
			return true;

		if (frameIndex >= FRAME_COUNT || items.size() > UINT32_MAX)
		{
			LOG_ERROR("[Renderer] Invalid instance buffer frame or item count.");
			return false;
		}
		m_modelInstanceConstants.resize(items.size());
		for (std::size_t index = 0; index < items.size(); ++index)
		{
			const RenderItem& item = items[index];
			const bool shadowPass = isShadowPass(item.pass) && m_shadowViewProjection.has_value();
			const Matrix& viewProjection = shadowPass
				? (*m_shadowViewProjection)[shadowCascadeIndex(item.pass)] : m_viewProjection;
			const std::uint64_t objectMeshKey = (static_cast<std::uint64_t>(item.objectID) << 32)
				| item.meshID;
			const auto previousObject = item.objectID != 0
				? m_previousObjectWorldMatrices.find(objectMeshKey) : m_previousObjectWorldMatrices.end();
			const Matrix& previousWorld = previousObject != m_previousObjectWorldMatrices.end()
				? previousObject->second : item.worldMatrix;
			const Matrix& previousViewProjection = shadowPass ? viewProjection : m_previousViewProjection;
			m_modelInstanceConstants[index] = {
				item.worldMatrix * viewProjection,
				item.worldMatrix,
				previousWorld * previousViewProjection,
				Vector4(item.receiveSssr ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f),
			};
			if (item.objectID != 0 && (item.pass == RenderPassType::Opaque || item.pass == RenderPassType::AlphaTest))
				m_currentObjectWorldMatrices.insert_or_assign(objectMeshKey, item.worldMatrix);
		}
		DX12UploadBuffer& instanceBuffer = m_modelInstanceBuffers[frameIndex];
		const auto instanceBytes = std::as_bytes(std::span<const ModelInstanceConstants>(m_modelInstanceConstants));
		if (instanceBuffer.getSize() < instanceBytes.size())
		{
			const std::uint64_t capacity = std::max<std::uint64_t>(instanceBytes.size(),
				std::max<std::uint64_t>(sizeof(ModelInstanceConstants) * 256, instanceBuffer.getSize() * 2));
			if (!instanceBuffer.initialize(*m_device.get(), m_directFence, capacity))
			{
				LOG_ERROR("[Renderer] Failed to allocate model instance buffer.");
				return false;
			}
		}
		if (!instanceBuffer.write(instanceBytes))
		{
			LOG_ERROR("[Renderer] Failed to upload model instances.");
			return false;
		}

		TextureManager& textureManager = TextureManager::instance();
		DX12UploadBuffer* terrainIdentityPalette = nullptr;
		std::unordered_map<const SkinningPaletteSnapshot*,
			std::unordered_map<std::uint32_t, DX12UploadBuffer*>> uploadedPalettes;
		std::unordered_map<D3D12_GPU_VIRTUAL_ADDRESS,
			std::unordered_map<D3D12_GPU_VIRTUAL_ADDRESS, CachedSkinningBuffer*>> skinnedMeshes;
		MaterialHandle currentMaterial;
		std::shared_ptr<const MaterialAsset> currentMaterialSnapshot;
		D3D12_GPU_VIRTUAL_ADDRESS materialAddress = 0;
		std::array<std::uint32_t, 5> textureDescriptorIndices{};
		std::array<std::uint32_t, TERRAIN_LAYER_TEXTURE_COUNT> terrainTextureDescriptorIndices{};
		m_preparedModelDraws.reserve(items.size());

		for (std::size_t itemIndex = 0; itemIndex < items.size();)
		{
			const RenderItem& item = items[itemIndex];
			const std::size_t batchSize = m_enableModelInstancing
				? m_modelRenderQueue.getInstanceBatchSize(itemIndex) : 1;
			const DX12GraphicsPipeline* requiredPipeline = &m_modelPipeline;
			if (item.pass == RenderPassType::DepthOnly || isShadowPass(item.pass))
			{
				requiredPipeline = item.surfaceType == MaterialSurfaceType::AlphaTest
					? &m_depthAlphaTestModelPipeline : &m_depthOnlyModelPipeline;
			}
			else if (item.pass == RenderPassType::AlphaTest)
			{
				requiredPipeline = m_deferredFrameActive
					? &m_gbufferAlphaTestModelPipeline : &m_alphaTestModelPipeline;
			}
			else if (item.pass == RenderPassType::Transparent)
			{
				requiredPipeline = m_deferredFrameActive
					? &m_deferredTransparentModelPipeline : &m_transparentModelPipeline;
			}
			else if (item.pass == RenderPassType::Opaque && m_deferredFrameActive)
			{
				requiredPipeline = &m_gbufferModelPipeline;
			}
			if (currentMaterial != item.material || currentMaterialSnapshot != item.materialSnapshot)
			{
				const MaterialGpuResource* const currentMaterialResource = m_materialGpuCache.getOrCreate(item.material, item.materialSnapshot);
				if (currentMaterialResource == nullptr || currentMaterialResource->constantBuffer.getGpuVirtualAddress() == 0)
				{
					LOG_ERROR("[Renderer] Failed to resolve material for draw {}.", itemIndex);
					return false;
				}
				materialAddress = currentMaterialResource->constantBuffer.getGpuVirtualAddress();
				const std::array materialTextures = {
					currentMaterialResource->baseColorTexture,
					currentMaterialResource->normalTexture,
					currentMaterialResource->metallicRoughnessTexture,
					currentMaterialResource->ambientOcclusionTexture,
					currentMaterialResource->emissiveTexture,
				};
				for (std::uint32_t textureIndex = 0; textureIndex < materialTextures.size(); ++textureIndex)
				{
					const Texture* texture = textureManager.get(materialTextures[textureIndex]);
					const TextureResourceInfo* textureInfo = texture != nullptr ? texture->getResourceInfo() : nullptr;
					if (textureInfo == nullptr)
					{
						LOG_ERROR("[Renderer] Failed to resolve texture {} for draw {}.", textureIndex, itemIndex);
						return false;
					}
					if (textureInfo->srvIndex == TextureHandle::INVALID_INDEX)
					{
						LOG_ERROR("[Renderer] Material texture {} has no shared SRV descriptor index.", textureIndex);
						return false;
					}
					textureDescriptorIndices[textureIndex] = textureInfo->srvIndex;
				}
				currentMaterial = item.material;
				currentMaterialSnapshot = item.materialSnapshot;
				for (std::size_t index = 0; index < terrainTextureDescriptorIndices.size(); ++index)
				{
					const Texture* texture = textureManager.get(currentMaterialResource->terrainTextures[index]);
					const TextureResourceInfo* info = texture != nullptr ? texture->getResourceInfo() : nullptr;
					if (info == nullptr)
					{
						LOG_ERROR("[Renderer] Failed to resolve terrain texture {} for draw {}.", index, itemIndex);
						return false;
					}
					if (info->srvIndex == TextureHandle::INVALID_INDEX)
					{
						LOG_ERROR("[Renderer] Terrain texture {} has no shared SRV descriptor index.", index);
						return false;
					}
					terrainTextureDescriptorIndices[index] = info->srvIndex;
				}
			}
			const DX12UploadBuffer* bonePalette = item.bonePaletteBuffer;
			if (item.terrainGpuMesh && !bonePalette)
			{
				if (!terrainIdentityPalette)
				{
					SkinningPaletteSnapshot identity{};
					identity.jointCount = 1;
					identity.constants.boneMatrices.fill(Matrix::Identity);
					identity.constants.boneNormalMatrices.fill(Matrix::Identity);
					identity.constants.previousBoneMatrices.fill(Matrix::Identity);
					terrainIdentityPalette = uploadSkinningPalette(frameIndex, identity, nullptr);
					if (!terrainIdentityPalette)
						return false;
				}
				bonePalette = terrainIdentityPalette;
			}
			if (item.skinningPalette != nullptr)
			{
				const SkinningPaletteSnapshot* const snapshot = item.skinningPalette.get();
				auto& palettesByObject = uploadedPalettes[snapshot];
				if (const auto found = palettesByObject.find(item.objectID); found != palettesByObject.end())
				{
					bonePalette = found->second;
				}
				else
				{
					const auto previous = item.objectID != 0 && trackSkinningHistory
						? m_previousSkinningPalettes.find(item.objectID) : m_previousSkinningPalettes.end();
					const SkinningPaletteSnapshot* const previousSnapshot =
						previous != m_previousSkinningPalettes.end() ? previous->second.get() : nullptr;
					if (item.objectID != 0 && trackSkinningHistory)
						m_currentSkinningPalettes.try_emplace(item.objectID, item.skinningPalette);
					DX12UploadBuffer* const uploaded = uploadSkinningPalette(
						frameIndex, *snapshot, previousSnapshot);
					if (uploaded == nullptr)
						return false;
					palettesByObject.emplace(item.objectID, uploaded);
					bonePalette = uploaded;
				}
			}
			if (bonePalette == nullptr || bonePalette->getGpuVirtualAddress() == 0 || materialAddress == 0)
			{
				LOG_ERROR("[Renderer] Invalid resolved GPU bindings for draw {}.", itemIndex);
				return false;
			}
			const D3D12_VERTEX_BUFFER_VIEW* vertices = item.vertexBuffer;
			const D3D12_VERTEX_BUFFER_VIEW* cachedSkinning = nullptr;
			if (item.hasSkinWeights)
			{
				if (vertices == nullptr || vertices->BufferLocation == 0
					|| vertices->StrideInBytes != sizeof(ModelVertex)
					|| vertices->SizeInBytes == 0 || vertices->SizeInBytes % sizeof(ModelVertex) != 0)
				{
					LOG_ERROR("[Renderer] Invalid source vertex buffer for skinning draw {}.", itemIndex);
					return false;
				}
				auto& byPalette = skinnedMeshes[vertices->BufferLocation];
				const auto paletteAddress = bonePalette->getGpuVirtualAddress();
				CachedSkinningBuffer* cached = nullptr;
				if (const auto found = byPalette.find(paletteAddress); found != byPalette.end())
				{
					cached = found->second;
				}
				else
				{
					const std::uint64_t vertexCount = vertices->SizeInBytes / sizeof(ModelVertex);
					const std::uint64_t size = vertexCount * sizeof(CachedSkinningVertex);
					if (size > (std::numeric_limits<UINT>::max)())
					{
						LOG_ERROR("[Renderer] Skinned vertex buffer exceeds DirectX 12 view limits.");
						return false;
					}
					auto& buffers = m_cachedSkinningBuffers[frameIndex];
					const std::size_t index = m_cachedSkinningBufferCursors[frameIndex];
					if (index == buffers.size())
						buffers.push_back(std::make_unique<CachedSkinningBuffer>());
					cached = buffers[index].get();
					if (cached->resource.get() == nullptr || cached->resource.getDescription().Width < size)
					{
						D3D12_RESOURCE_DESC description{};
						description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
						description.Width = size;
						description.Height = 1;
						description.DepthOrArraySize = 1;
						description.MipLevels = 1;
						description.SampleDesc = { 1, 0 };
						description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
						description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
						if (!cached->resource.initialize(*m_device.get(), {
							.description = description,
							.initialState = D3D12_RESOURCE_STATE_COMMON }))
						{
							LOG_ERROR("[Renderer] Failed to allocate a skinned vertex buffer.");
							return false;
						}
					}
					const auto address = cached->resource.get()->GetGPUVirtualAddress();
					cached->vertices = { address, static_cast<UINT>(size), sizeof(CachedSkinningVertex) };
					cached->extra = { address + offsetof(CachedSkinningVertex, previousPosition),
						static_cast<UINT>(size - offsetof(CachedSkinningVertex, previousPosition)),
						sizeof(CachedSkinningVertex) };
					cached->source = vertices->BufferLocation;
					cached->palette = paletteAddress;
					cached->vertexCount = static_cast<std::uint32_t>(vertexCount);
					++m_cachedSkinningBufferCursors[frameIndex];
					byPalette.emplace(paletteAddress, cached);
				}
				vertices = &cached->vertices;
				cachedSkinning = &cached->extra;
			}
			m_preparedModelDraws.push_back({
				.item = &item,
				.pipeline = requiredPipeline,
				.itemIndex = itemIndex,
				.instanceCount = item.gpuVegetation ? 0u : static_cast<std::uint32_t>(batchSize),
				.instances = instanceBuffer.getGpuVirtualAddress() + itemIndex * sizeof(ModelInstanceConstants),
				.material = materialAddress,
				.bones = bonePalette->getGpuVirtualAddress(),
				.vertices = vertices,
				.cachedSkinning = cachedSkinning,
				.textureDescriptorIndices = textureDescriptorIndices,
				.terrainTextureDescriptorIndices = terrainTextureDescriptorIndices,
				.vegetationTransforms = item.gpuVegetation ? item.gpuVegetation->transforms->get()->GetGPUVirtualAddress() : 0,
				});
			itemIndex += batchSize;
		}
		return true;
	}

	bool DX12Renderer::recordVegetationArguments(DX12CommandList& commandList, const std::uint32_t frameIndex)
	{
		if (!std::ranges::any_of(m_preparedModelDraws, [](const auto& draw) { return draw.item->gpuVegetation != nullptr; }))
			return true;
		if (!m_vegetationSignature)
		{
			D3D12_INDIRECT_ARGUMENT_DESC argument{};
			argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
			const D3D12_COMMAND_SIGNATURE_DESC description{ sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 1, &argument, 0 };
			if (FAILED(m_device.get()->CreateCommandSignature(&description, nullptr, IID_PPV_ARGS(&m_vegetationSignature))))
			{
				LOG_ERROR("[TerrainVegetation] Cannot create indexed draw signature.");
				return false;
			}
		}
		const auto items = m_modelRenderQueue.getItems();
		std::vector<D3D12_DRAW_INDEXED_ARGUMENTS> arguments(items.size());
		for (const auto& draw : m_preparedModelDraws)
			if (draw.item->gpuVegetation)
				arguments[draw.itemIndex] = { draw.item->indexCount, 0, draw.item->indexStart, draw.item->baseVertex, 0 };
		const auto bytes = std::as_bytes(std::span(arguments));
		auto& buffer = m_vegetationArgumentBuffers[frameIndex];
		auto& upload = m_vegetationArgumentUploads[frameIndex];
		if (!buffer.get() || buffer.getDescription().Width < bytes.size())
		{
			D3D12_RESOURCE_DESC description{};
			description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			description.Width = bytes.size();
			description.Height = 1;
			description.DepthOrArraySize = description.MipLevels = 1;
			description.SampleDesc = { 1, 0 };
			description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			if (!buffer.initialize(*m_device.get(), { .description = description }))
				return false;
		}
		if (upload.getSize() < bytes.size() && !upload.initialize(*m_device.get(), m_directFence, bytes.size()))
			return false;
		if (!upload.write(bytes) || !buffer.transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST))
			return false;
		auto* const native = commandList.getForRecording();
		native->CopyBufferRegion(buffer.get(), 0, upload.get(), 0, bytes.size());
		for (auto& draw : m_preparedModelDraws)
		{
			if (!draw.item->gpuVegetation)
				continue;
			draw.vegetationArguments = buffer.get();
			draw.vegetationArgumentOffset = draw.itemIndex * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
			native->CopyBufferRegion(buffer.get(), draw.vegetationArgumentOffset + offsetof(D3D12_DRAW_INDEXED_ARGUMENTS, InstanceCount),
				draw.item->gpuVegetation->count->get(), 0, sizeof(std::uint32_t));
		}
		return buffer.transition(commandList, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
	}

	bool DX12Renderer::recordSkinning(DX12CommandList& commandList, const std::uint32_t frameIndex)
	{
		const std::size_t count = m_cachedSkinningBufferCursors[frameIndex];
		if (count == 0)
			return true;
		ID3D12GraphicsCommandList* const native = commandList.getForRecording();
		if (native == nullptr || !m_shaderVisibleDescriptorHeaps.bind(*native)
			|| !m_skinningPipeline.bind(commandList))
			return false;
		for (std::size_t index = 0; index < count; ++index)
		{
			CachedSkinningBuffer& buffer = *m_cachedSkinningBuffers[frameIndex][index];
			if (!buffer.resource.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
				return false;
			const std::uint32_t groups = (buffer.vertexCount + 63) / 64;
			const std::uint32_t groupsX = std::min(groups, 65535u);
			const std::uint32_t constants[]{ buffer.vertexCount, groupsX };
			native->SetComputeRootShaderResourceView(0, buffer.source);
			native->SetComputeRootUnorderedAccessView(1, buffer.resource.get()->GetGPUVirtualAddress());
			native->SetComputeRootConstantBufferView(2, buffer.palette);
			native->SetComputeRoot32BitConstants(3, 2, constants, 0);
			native->Dispatch(groupsX, (groups + groupsX - 1) / groupsX, 1);
			if (!buffer.resource.transition(commandList, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER))
				return false;
		}
		return true;
	}

	DX12UploadBuffer* DX12Renderer::uploadSkinningPalette(const std::uint32_t frameIndex,
		const SkinningPaletteSnapshot& snapshot, const SkinningPaletteSnapshot* previousSnapshot)
	{
		if (frameIndex >= FRAME_COUNT || snapshot.jointCount == 0
			|| snapshot.jointCount > MAX_SKINNING_BONES)
		{
			LOG_ERROR("[Renderer] Invalid skinning palette frame or joint count (frame: {}, joints: {}).",
				frameIndex, snapshot.jointCount);
			return nullptr;
		}

		auto& buffers = m_skinningPaletteBuffers[frameIndex];
		const std::size_t index = m_skinningPaletteBufferCursors[frameIndex];
		if (index == buffers.size())
		{
			auto buffer = std::make_unique<DX12UploadBuffer>();
			if (!buffer->initialize(*m_device.get(), m_directFence, sizeof(SkinningPaletteConstants)))
				return nullptr;
			buffers.push_back(std::move(buffer));
		}

		DX12UploadBuffer* const buffer = buffers[index].get();
		SkinningPaletteConstants constants = snapshot.constants;
		if (previousSnapshot != nullptr && previousSnapshot->skeletonGuid == snapshot.skeletonGuid
			&& previousSnapshot->skeletonSignature == snapshot.skeletonSignature
			&& previousSnapshot->jointCount == snapshot.jointCount)
			constants.previousBoneMatrices = previousSnapshot->constants.boneMatrices;
		else
			constants.previousBoneMatrices = snapshot.constants.boneMatrices;
		if (!buffer->write(std::as_bytes(std::span{ &constants, 1 })))
			return nullptr;
		++m_skinningPaletteBufferCursors[frameIndex];
		return buffer;
	}
} // namespace Engine