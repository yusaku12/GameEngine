#include "Pch.h"
#include "Graphics\DirectX12\Rendering\ParticleRenderer.h"
#include "Assets\Effects\ParticleBandAppearanceSerialization.h"
#include "Graphics\DirectX12\Diagnostics\GpuProfiler.h"
#include "Graphics\DirectX12\Command\Fence.h"
#include "Graphics\DirectX12\Device\Device.h"
#include "Graphics\Shader\Shader.h"
#include "Graphics\Renderer\SkinningPaletteSnapshot.h"
#include "Graphics\Texture\TextureManager.h"
#include "Core\Containers\String.h"
#include "Core\Logging\Logger.h"
#include "Assets\Model\ModelManager.h"
#include <bit>
#include <cwctype>

namespace Engine
{
	namespace
	{
		constexpr std::uint32_t MAX_GPU_PARTICLES = 8192;
		constexpr std::uint32_t GPU_TRAIL_POINTS = 32;
		constexpr std::uint32_t GPU_TRAIL_STRIDE = 32 + (GPU_TRAIL_POINTS + 1) * 32;
		constexpr std::uint32_t GPU_CURVE_SETS = 4;
		// Each set starts with a smooth flag and ten (key offset, count) descriptors.
		constexpr std::uint32_t GPU_CURVE_SET_WORDS = 11;
		constexpr std::uint32_t GPU_CURVE_TRACK_KEYS = 32;
		static_assert(MAX_GPU_PARTICLES <= 128 * 64);
		static_assert(MAX_GPU_PARTICLES <= 64 * 128);
		static_assert(sizeof(D3D12_DRAW_ARGUMENTS) == 16);
		constexpr D3D12_RESOURCE_STATES GPU_DRAW_DATA_READ_STATE =
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
		constexpr float PARTICLE_PI = 3.14159265358979323846f;

		Vector2 bandScrollPhase(const Vector2& speed, const double playbackTime) noexcept
		{
			const auto phase = [playbackTime](const float value)
				{
					if (value == 0.0f)
						return 0.0f;
					const double period = 1.0 / std::abs(static_cast<double>(value));
					const double offset = std::fmod(playbackTime, period) * value;
					return static_cast<float>(offset - std::floor(offset));
				};
			return Vector2(phase(speed.x), phase(speed.y));
		}

		bool isFinite(const Vector3& value) noexcept
		{
			return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
		}

		bool isFinite(const Vector4& value) noexcept
		{
			return std::isfinite(value.x) && std::isfinite(value.y)
				&& std::isfinite(value.z) && std::isfinite(value.w);
		}

		bool isFinite(const Matrix& value) noexcept
		{
			const std::array elements{
				value._11, value._12, value._13, value._14,
				value._21, value._22, value._23, value._24,
				value._31, value._32, value._33, value._34,
				value._41, value._42, value._43, value._44,
			};
			return std::all_of(elements.begin(), elements.end(),
				[](const float element) { return std::isfinite(element); });
		}

		struct GpuSimulationConstants
		{
			std::array<std::uint32_t, 4> header;
			Vector4 timing;
			Vector4 speedShape;
			std::uint32_t shape;
			Vector3 boxExtents;
			Vector4 direction;
			Vector4 gravityDrag;
			Vector4 sizeRange;
			Vector4 startColor;
			Vector4 endColor;
			Vector4 initialColorMin;
			Vector4 initialColorMax;
			Vector4 rotation;
			std::array<std::uint32_t, 4> flags;
		};
		static_assert(sizeof(GpuSimulationConstants) == 13 * 16);

		struct GpuParticleState
		{
			Vector4 positionAge;
			Vector4 velocityLifetime;
			Vector4 startColor;
			Vector4 endColor;
			Vector4 sizeRotation;
			std::array<std::uint32_t, 4> randomData;
			Vector4 evaluatedColor;
			Vector4 evaluatedSize;
			Vector4 evaluatedVelocity;
		};
		static_assert(sizeof(GpuParticleState) == 144);

		struct GpuSimulationSettings
		{
			Matrix trailWorld;
			Vector4 trailSettings;
			std::uint32_t curveVersion;
			std::uint32_t curveSetCount;
			Vector2 birthSizeScale;
			Vector4 emission; // active time, fixed rate, cycle duration, complete cycle time
			Vector4 emissionPhases; // start and end, each split into high/low
			Vector2 emissionDelay;
			float emissionTailTime;
			std::uint32_t emissionWraps;
			std::array<std::uint32_t, 4> emissionHeader; // table offset, rate keys, bursts, initial count + flag
			Vector3 motionStartOffset;
			float motionDistance;
			Vector3 motionDelta;
			float distanceSpacing;
			Vector3 emitterVelocity;
			float velocityInheritance;
			std::array<std::uint32_t, 4> emissionMesh;
			std::array<std::uint32_t, 4> emissionMeshLayout;
			std::array<std::uint32_t, 4> trailStyle;
		};
		static_assert(sizeof(GpuSimulationSettings) == 256);
		struct GpuEmissionVertex
		{
			Vector3 position;
			std::uint32_t matrixIndex;
			std::array<std::uint32_t, 4> boneIndices;
			Vector4 boneWeights;
		};
		static_assert(sizeof(GpuEmissionVertex) == 48);
		struct GpuEmissionValidation
		{
			std::uint32_t invalidPosition;
			float totalArea;
		};
		static_assert(sizeof(GpuEmissionValidation) == 8);
		constexpr std::uint32_t GPU_SCHEDULER_WORDS = 9;

		Vector2 splitEmissionTime(const double time) noexcept
		{
			const auto high = static_cast<float>(time);
			return Vector2(high, static_cast<float>(time - high));
		}

		constexpr std::size_t GPU_RATE_KEY_WORDS = 2;
		constexpr std::size_t GPU_BURST_WORDS = 6;
		// Randomized bursts are authoring-limited to 8192 events per 1/60 s; deterministic counts saturate.
		constexpr double GPU_MAX_CYCLE_WRAPS = 131072.0;
	}

	bool ParticleRenderer::initialize(DX12Device& device, const DX12Fence& fence,
		DX12ShaderVisibleDescriptorHeaps& descriptorHeaps)
	{
		if (m_device != nullptr || device.get() == nullptr
			|| &TextureManager::instance().getShaderVisibleDescriptorHeaps() != &descriptorHeaps
			|| !descriptorHeaps.samplerHeap().isShaderVisible()
			|| descriptorHeaps.samplerHeap().get() == nullptr
			|| descriptorHeaps.samplerHeap().get()->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
		{
			LOG_ERROR("[ParticleEffect] Invalid particle renderer initialization or shared descriptor heaps.");
			return false;
		}

		m_device = &device;
		m_fence = &fence;
		m_descriptorHeaps = &descriptorHeaps;
		m_quadInstanceCapacities.fill(0);
		m_frameRecorded.fill(false);
		m_frameUsesQuadInstanceBuffer.fill(false);
		for (DX12CommandList& commandList : m_commandLists)
		{
			if (!commandList.initialize(*device.get(), DX12CommandQueueType::DIRECT))
			{
				static_cast<void>(finalize());
				return false;
			}
		}
		m_particleSampler = descriptorHeaps.samplerHeap().allocate();
		if (!m_particleSampler || !m_particleSampler->gpu)
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate the shared particle sampler.");
			if (m_particleSampler && !descriptorHeaps.samplerHeap().release(m_particleSampler->cpu.index))
				LOG_ERROR("[ParticleEffect] Failed to release an invalid sampler allocation.");
			m_particleSampler.reset();
			static_cast<void>(finalize());
			return false;
		}
		m_particleSamplerIndex = m_particleSampler->gpu->index;
		const D3D12_SAMPLER_DESC particleSampler{
			.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT,
			.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
			.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
			.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
			.MaxAnisotropy = 1,
			.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
			.MaxLOD = 0.0f,
		};
		device.get()->CreateSampler(&particleSampler, m_particleSampler->cpu.native);
		return true;
	}

	bool ParticleRenderer::finalize()
	{
		bool succeeded = true;
		for (DX12UploadBuffer& buffer : m_quadInstanceBuffers)
			succeeded = buffer.finalize() && succeeded;
		for (auto& buffer : m_gpuSimulationSettings)
			succeeded = buffer.finalize() && succeeded;
		for (auto& buffer : m_gpuCurveSettings)
			succeeded = buffer.finalize() && succeeded;
		for (std::size_t index = 0; index < FRAME_COUNT; ++index)
		{
			auto& area = m_emissionAreas[index];
			if (area.fenceValue != 0 && (!m_fence || !m_fence->waitOnCpu(area.fenceValue)
				|| !collectEmissionErrors(static_cast<std::uint32_t>(index))))
			{
				LOG_ERROR("[ParticleEffect] Cannot release GPU emission validation resources.");
				return false;
			}
			if (!area.readback.finalize())
				return false;
			area.tree.finalize();
			if (area.uav)
			{
				if (!m_descriptorHeaps || !m_descriptorHeaps->resourceHeap().release(area.uav->cpu.index))
				{
					LOG_ERROR("[ParticleEffect] Failed to release the emission area descriptor.");
					return false;
				}
				area.uav.reset();
			}
			area.capacity = 0;
			area.emitters.clear();
		}
		for (auto& mesh : m_emissionMeshes)
		{
			if (!mesh->geometry->finalize())
				return false;
			if (mesh->srv && (!m_descriptorHeaps
				|| !m_descriptorHeaps->resourceHeap().release(mesh->srv->cpu.index)))
			{
				LOG_ERROR("[ParticleEffect] Failed to release an emission geometry descriptor.");
				return false;
			}
			mesh->srv.reset();
		}
		m_emissionInputs.clear();
		m_emissionMeshes.clear();
		for (auto& frame : m_sortedFrames)
		{
			if (!frame.upload.finalize())
				return false;
			frame.commands.finalize();
			frame.count.finalize();
		}
		if (m_fence != nullptr)
		{
			for (const auto& [id, state] : m_gpuEmitterStates)
			{
				static_cast<void>(id);
				if (state->lastFenceValue != 0 && !m_fence->waitOnCpu(state->lastFenceValue))
				{
					LOG_ERROR("[ParticleEffect] Cannot release GPU particle state before its draw completes.");
					return false;
				}
			}
			for (const auto& retiredBuffers : m_frameRetiredGpuBuffers)
			{
				for (const RetiredGpuBuffer& retired : retiredBuffers)
					if (retired.fenceValue != 0 && !m_fence->waitOnCpu(retired.fenceValue))
					{
						LOG_ERROR("[ParticleEffect] Cannot release a retired GPU particle buffer.");
						return false;
					}
			}
		}
		if (!succeeded)
		{
			LOG_ERROR("[ParticleEffect] Cannot release particle buffers before GPU completion.");
			return false;
		}
		for (DX12CommandList& commandList : m_commandLists)
			commandList.finalize();
		for (std::size_t index = 0; index < FRAME_COUNT; ++index)
		{
			m_sceneCopies[index].finalize();
			if (m_sceneCopyViews[index])
			{
				if (!TextureManager::instance().getDescriptorHeap().release(m_sceneCopyViews[index]->cpu.index))
				{
					LOG_ERROR("[ParticleEffect] Failed to release the scene copy descriptor.");
					succeeded = false;
				}
				m_sceneCopyViews[index].reset();
			}
		}
		for (auto& pipeline : m_forwardPipelines)
			pipeline.finalize();
		for (auto& pipeline : m_deferredPipelines)
			pipeline.finalize();
		m_gpuSimulationPipeline.finalize();
		m_gpuCompactionPipeline.finalize();
		m_sortPipeline.finalize();
		for (auto& pipeline : m_sortedPipelines)
			pipeline.finalize();
		for (auto& signature : m_sortedSignatures)
			signature.Reset();
		if (m_particleSampler)
		{
			if (m_descriptorHeaps == nullptr
				|| !m_descriptorHeaps->samplerHeap().release(m_particleSampler->cpu.index))
			{
				LOG_ERROR("[ParticleEffect] Failed to release the shared particle sampler.");
				return false;
			}
			m_particleSampler.reset();
			m_particleSamplerIndex = 0;
		}
		m_sortedStaging = {};
		m_gpuEmitterStates.clear();
		m_curveBirthScratch.clear();
		m_curveSnapshotWords.clear();
		m_curveSnapshots.clear();
		for (auto& buffers : m_frameRetiredGpuBuffers)
			buffers.clear();
		m_quadInstanceCapacities.fill(0);
		for (auto& usedMeshes : m_usedMeshes)
			usedMeshes.clear();
		m_frameRecorded.fill(false);
		m_frameUsesQuadInstanceBuffer.fill(false);
		m_ribbons.clear();
		m_gpuEmitterSubmissions.clear();
		m_visibleGpuEmitters.clear();
		m_gpuEmitterBatches.clear();
		m_removedGpuEmitters.clear();
		m_drawItems.clear();
		m_quadInstances.clear();
		m_batches.clear();
		m_renderedRibbons = 0;
		m_gpuEmitterDrawCount = 0;
		m_textureCache.clear();
		m_linearTextureCache.clear();
		for (auto& failures : m_failedTextures)
			failures.clear();
		m_meshCache.clear();
		m_failedMeshes.clear();
		m_frameNumber = 0;
		m_device = nullptr;
		m_fence = nullptr;
		m_descriptorHeaps = nullptr;
		ParticleRenderSubmissionQueue::instance().setGpuSortingSupported(false);
		ParticleRenderSubmissionQueue::instance().clear();
		return succeeded;
	}

	bool ParticleRenderer::rebuildPipeline(const DX12Shader& vertexShader,
		const DX12Shader& pixelShader,
		const DX12Shader& simulationShader, const DX12Shader& compactionShader,
		const DX12Shader& sortShader, const DX12Shader& sortedVertexShader, const DX12Shader& sortedPixelShader)
	{
		if (m_device == nullptr || m_device->get() == nullptr)
		{
			LOG_ERROR("[ParticleEffect] Cannot build pipelines before renderer initialization.");
			return false;
		}

		static_assert(sizeof(QuadInstance) == 176 && offsetof(QuadInstance, geometryKind) == 12
			&& offsetof(QuadInstance, rightOrEnd) == 16 && offsetof(QuadInstance, frameBlend) == 28
			&& offsetof(QuadInstance, upOrStartSide) == 32 && offsetof(QuadInstance, endSide) == 44
			&& offsetof(QuadInstance, uvOffset) == 56 && offsetof(QuadInstance, color) == 64
			&& offsetof(QuadInstance, endColor) == 80 && offsetof(QuadInstance, uvBounds) == 96
			&& offsetof(QuadInstance, nextUvBounds) == 112 && offsetof(QuadInstance, bandRange) == 128
			&& offsetof(QuadInstance, bandScroll) == 144 && offsetof(QuadInstance, widthOffset) == 152);
		D3D12_ROOT_PARAMETER viewProjectionConstants{};
		viewProjectionConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		viewProjectionConstants.Constants = { 0, 0, 16 };
		viewProjectionConstants.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		D3D12_ROOT_PARAMETER appearanceConstants{};
		appearanceConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		appearanceConstants.Constants = { 1, 0, 8 };
		appearanceConstants.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_PARAMETER depthConstants{};
		depthConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		depthConstants.Constants = { 2, 0, 28 };
		depthConstants.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_PARAMETER softConstants{};
		softConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		softConstants.Constants = { 3, 0, 1 };
		softConstants.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_PARAMETER distortionConstants{};
		distortionConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		distortionConstants.Constants = { 4, 0, 1 };
		distortionConstants.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_PARAMETER refractionConstants{};
		refractionConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		refractionConstants.Constants = { 5, 0, 1 };
		refractionConstants.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_PARAMETER quadInstanceBuffer{};
		quadInstanceBuffer.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		quadInstanceBuffer.Descriptor.ShaderRegister = 7;
		quadInstanceBuffer.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		D3D12_ROOT_PARAMETER bandCurveBuffer{};
		bandCurveBuffer.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		bandCurveBuffer.Descriptor.ShaderRegister = 18;
		const std::array rootParameters{ viewProjectionConstants, appearanceConstants, depthConstants,
			softConstants, distortionConstants, refractionConstants, quadInstanceBuffer, bandCurveBuffer };
		const DX12GraphicsPipelineConfig config{
			.vertexShader = &vertexShader,
			.pixelShader = &pixelShader,
			.inputLayout = {},
			.rootParameters = rootParameters,
			.depthStencilFormat = DXGI_FORMAT_D32_FLOAT,
			.enableAlphaBlend = true,
			.enableDepthWrite = false,
			.cullMode = D3D12_CULL_MODE_NONE,
			.enableDirectResourceHeapIndexing = true,
			.enableDirectSamplerHeapIndexing = true,
		};
		D3D12_ROOT_PARAMETER gpuParticleBuffer{};
		gpuParticleBuffer.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		gpuParticleBuffer.Descriptor.ShaderRegister = 6;
		gpuParticleBuffer.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		std::array<DX12GraphicsPipeline, BLEND_MODE_COUNT> forward;
		std::array<DX12GraphicsPipeline, BLEND_MODE_COUNT> deferred;
		DX12ComputePipeline gpuSimulation;
		const D3D12_ROOT_PARAMETER gpuSimulationConstants{
			.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
			.Constants = { 0, 0, 52 },
			.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL,
		};
		D3D12_ROOT_PARAMETER gpuSimulationBuffer{};
		gpuSimulationBuffer.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		gpuSimulationBuffer.Descriptor.ShaderRegister = 0;
		D3D12_ROOT_PARAMETER gpuTrailOutput = gpuSimulationBuffer;
		gpuTrailOutput.Descriptor.ShaderRegister = 4;
		D3D12_ROOT_PARAMETER gpuTrailConstants{};
		gpuTrailConstants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		gpuTrailConstants.Descriptor.ShaderRegister = 13;
		D3D12_ROOT_PARAMETER gpuCurveInput{};
		gpuCurveInput.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		gpuCurveInput.Descriptor.ShaderRegister = 15;
		D3D12_ROOT_PARAMETER gpuScheduler = gpuSimulationBuffer;
		gpuScheduler.Descriptor.ShaderRegister = 5;
		const std::array gpuSimulationParameters{ gpuSimulationConstants, gpuSimulationBuffer,
			gpuTrailOutput, gpuTrailConstants, gpuCurveInput, gpuScheduler };
		if (!gpuSimulation.initialize(*m_device->get(), simulationShader, gpuSimulationParameters, {}, true))
		{
			LOG_ERROR("[ParticleEffect] Failed to build the particle simulation compute pipeline.");
			return false;
		}
		DX12ComputePipeline gpuCompaction;
		const D3D12_ROOT_PARAMETER gpuCompactionConstants{
			.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
			.Constants = { 8, 0, 1 },
			.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL,
		};
		D3D12_ROOT_PARAMETER gpuCompactionInput = gpuParticleBuffer;
		gpuCompactionInput.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_PARAMETER gpuCompactionOutput = gpuSimulationBuffer;
		gpuCompactionOutput.Descriptor.ShaderRegister = 1;
		const std::array gpuCompactionParameters{
			gpuCompactionConstants, gpuCompactionInput, gpuCompactionOutput };
		if (!gpuCompaction.initialize(*m_device->get(), compactionShader, gpuCompactionParameters))
		{
			LOG_ERROR("[ParticleEffect] Failed to build the particle compaction compute pipeline.");
			return false;
		}

		DX12ComputePipeline sortPipeline;
		std::array<DX12GraphicsPipeline, 2> sortedPipelines;
		std::array<Microsoft::WRL::ComPtr<ID3D12CommandSignature>, 2> sortedSignatures;
		const bool supportsSorting = m_device->getCapabilities().resourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2;
		if (supportsSorting)
		{
			const auto rootDescriptor = [](const D3D12_ROOT_PARAMETER_TYPE type, const UINT shaderRegister,
				const D3D12_SHADER_VISIBILITY visibility = D3D12_SHADER_VISIBILITY_ALL)
				{
					D3D12_ROOT_PARAMETER parameter{};
					parameter.ParameterType = type;
					parameter.Descriptor.ShaderRegister = shaderRegister;
					parameter.ShaderVisibility = visibility;
					return parameter;
				};
			const auto constants = [](const UINT shaderRegister, const UINT count)
				{
					D3D12_ROOT_PARAMETER parameter{};
					parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
					parameter.Constants = { shaderRegister, 0, count };
					return parameter;
				};
			const auto srv = D3D12_ROOT_PARAMETER_TYPE_SRV;
			const auto uav = D3D12_ROOT_PARAMETER_TYPE_UAV;
			const std::array sortRoots{ constants(11, 8), constants(10, 16),
				rootDescriptor(srv, 6), rootDescriptor(srv, 8), rootDescriptor(srv, 12),
				rootDescriptor(uav, 2), rootDescriptor(uav, 3), rootDescriptor(srv, 14),
				rootDescriptor(srv, 17) };
			if (!sortPipeline.initialize(*m_device->get(), sortShader, sortRoots))
				return false;

			const std::array sortedRoots{ viewProjectionConstants,
				rootDescriptor(D3D12_ROOT_PARAMETER_TYPE_CBV, 2, D3D12_SHADER_VISIBILITY_PIXEL),
				constants(10, 16), rootDescriptor(srv, 9, D3D12_SHADER_VISIBILITY_VERTEX),
				constants(9, 4), rootDescriptor(srv, 11),
				rootDescriptor(srv, 12), rootDescriptor(srv, 13), constants(12, 1),
				rootDescriptor(srv, 16, D3D12_SHADER_VISIBILITY_VERTEX), constants(1, 8),
				rootDescriptor(srv, 17), rootDescriptor(srv, 18) };
			DX12GraphicsPipelineConfig sortedConfig = config;
			sortedConfig.vertexShader = &sortedVertexShader;
			sortedConfig.pixelShader = &sortedPixelShader;
			sortedConfig.rootParameters = sortedRoots;
			sortedConfig.overrideBlend = true;
			// Both channels use source + destination * factor; the shader selects the material's equation.
			sortedConfig.blendOverride = { TRUE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_SRC1_COLOR,
				D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_SRC1_ALPHA, D3D12_BLEND_OP_ADD,
				D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL };
			std::array<D3D12_INDIRECT_ARGUMENT_DESC, 4> arguments{};
			arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
			arguments[0].ShaderResourceView.RootParameterIndex = 3;
			arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
			arguments[1].Constant = { 4, 0, 4 };
			arguments[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
			arguments[2].ShaderResourceView.RootParameterIndex = 9;
			arguments[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
			const D3D12_COMMAND_SIGNATURE_DESC signature{ sizeof(ParticleCommand),
				static_cast<UINT>(arguments.size()), arguments.data(), 0 };
			for (std::size_t index = 0; index < sortedPipelines.size(); ++index)
			{
				sortedConfig.renderTargetFormat = index == 0 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
				if (!sortedPipelines[index].initialize(*m_device->get(), sortedConfig))
					return false;
				const HRESULT result = m_device->get()->CreateCommandSignature(&signature,
					sortedPipelines[index].getRootSignature(), IID_PPV_ARGS(&sortedSignatures[index]));
				if (FAILED(result))
				{
					LOG_ERROR("[ParticleEffect] Failed to create the sorted indirect draw signature (HRESULT: 0x{:08X}).",
						static_cast<unsigned long>(result));
					return false;
				}
			}
		}

		DX12GraphicsPipelineConfig forwardConfig = config;
		forwardConfig.renderTargetFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
		DX12GraphicsPipelineConfig deferredConfig = config;
		deferredConfig.renderTargetFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		for (std::size_t index = 0; index < BLEND_MODE_COUNT; ++index)
		{
			const auto mode = static_cast<ParticleBlendMode>(index);
			forwardConfig.enableAdditiveBlend = mode == ParticleBlendMode::Additive;
			forwardConfig.overrideBlend = mode >= ParticleBlendMode::PremultipliedAlpha;
			if (forwardConfig.overrideBlend)
			{
				D3D12_RENDER_TARGET_BLEND_DESC blend{};
				blend.BlendEnable = TRUE;
				blend.SrcBlend = mode == ParticleBlendMode::Multiply ? D3D12_BLEND_DEST_COLOR : D3D12_BLEND_ONE;
				blend.DestBlend = mode == ParticleBlendMode::PremultipliedAlpha ? D3D12_BLEND_INV_SRC_ALPHA
					: mode == ParticleBlendMode::Screen ? D3D12_BLEND_INV_SRC_COLOR : D3D12_BLEND_ZERO;
				blend.BlendOp = D3D12_BLEND_OP_ADD;
				blend.SrcBlendAlpha = mode == ParticleBlendMode::PremultipliedAlpha ? D3D12_BLEND_ONE : D3D12_BLEND_ZERO;
				blend.DestBlendAlpha = mode == ParticleBlendMode::PremultipliedAlpha ? D3D12_BLEND_ZERO : D3D12_BLEND_ONE;
				blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
				blend.LogicOp = D3D12_LOGIC_OP_NOOP;
				blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
				forwardConfig.blendOverride = blend;
			}
			deferredConfig.enableAdditiveBlend = forwardConfig.enableAdditiveBlend;
			deferredConfig.overrideBlend = forwardConfig.overrideBlend;
			deferredConfig.blendOverride = forwardConfig.blendOverride;
			if (!forward[index].initialize(*m_device->get(), forwardConfig)
				|| !deferred[index].initialize(*m_device->get(), deferredConfig))
			{
				LOG_ERROR("[ParticleEffect] Failed to build particle graphics pipelines for blend mode {}.", index);
				return false;
			}
		}
		for (std::size_t index = 0; index < BLEND_MODE_COUNT; ++index)
		{
			m_forwardPipelines[index].swap(forward[index]);
			m_deferredPipelines[index].swap(deferred[index]);
		}
		m_gpuSimulationPipeline.swap(gpuSimulation);
		m_gpuCompactionPipeline.swap(gpuCompaction);
		m_sortPipeline.swap(sortPipeline);
		for (std::size_t index = 0; index < m_sortedPipelines.size(); ++index)
			m_sortedPipelines[index].swap(sortedPipelines[index]);
		m_sortedSignatures.swap(sortedSignatures);
		ParticleRenderSubmissionQueue::instance().setGpuSortingSupported(supportsSorting);
		return true;
	}

	bool ParticleRenderer::record(const std::uint32_t frameIndex, const Matrix& viewProjection,
		const Matrix& inverseView, const Vector3& cameraPosition, const Vector3& cameraForward,
		const D3D12_CPU_DESCRIPTOR_HANDLE colorTarget, const D3D12_CPU_DESCRIPTOR_HANDLE depthTarget,
		const D3D12_VIEWPORT& viewport, const D3D12_RECT& scissor, const DXGI_FORMAT targetFormat,
		const bool enabled, DX12GpuProfiler* const profiler, const std::uint64_t profileFrameId,
		const ParticleSceneDepth* const sceneDepth, DX12Resource* const sceneColor)
	{
		if (frameIndex >= FRAME_COUNT)
		{
			LOG_ERROR("[ParticleEffect] Invalid frame index {}.", frameIndex);
			return false;
		}

		m_frameRecorded[frameIndex] = false;
		m_frameUsesQuadInstanceBuffer[frameIndex] = false;
		m_frameUsesSort[frameIndex] = false;
		m_usedMeshes[frameIndex].clear();
		m_emissionInputs.clear();
		m_frameGpuEmitterIds[frameIndex].clear();
		if (!collectEmissionErrors(frameIndex))
			return false;
		m_gpuEmitterDrawCount = 0;
		++m_frameNumber;
		auto& submissions = ParticleRenderSubmissionQueue::instance();
		submissions.consume(m_ribbons, m_gpuEmitterBatches, m_removedGpuEmitters);
		for (const std::uint64_t id : m_removedGpuEmitters)
		{
			const auto state = m_gpuEmitterStates.find(id);
			if (state != m_gpuEmitterStates.end())
				state->second->retired = true;
		}
		if (!m_gpuEmitterBatches.empty() && m_sortedSignatures[0] == nullptr)
		{
			LOG_ERROR("[ParticleEffect] GPU particle sorting is unavailable.");
			return false;
		}
		m_gpuEmitterSubmissions.clear();
		m_visibleGpuEmitters.clear();
		try
		{
			m_gpuEmitterSubmissions.reserve(m_gpuEmitterBatches.size());
			m_visibleGpuEmitters.reserve(m_gpuEmitterBatches.size());
			for (const auto& batch : m_gpuEmitterBatches)
			{
				for (const auto& update : batch.updates)
				{
					if (update.settings.maxParticles > MAX_GPU_PARTICLES)
					{
						LOG_ERROR("[ParticleEffect] Unsupported settings reached the GPU particle renderer.");
						return false;
					}
				}
				m_gpuEmitterSubmissions.emplace_back(std::cref(batch.updates.back()));
				if (batch.updates.back().visible)
					m_visibleGpuEmitters.emplace_back(std::cref(batch.updates.back()));
			}
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to stage GPU emitter draw settings.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] GPU emitter draw settings exceed vector capacity.");
			return false;
		}
		const bool supportsSorting = m_sortedSignatures[0] != nullptr;
		const bool sorted = enabled && supportsSorting && !m_visibleGpuEmitters.empty();
		for (const ParticleGpuEmitterSubmission& emitter : m_gpuEmitterSubmissions)
		{
			auto state = m_gpuEmitterStates.find(emitter.id);
			if (state == m_gpuEmitterStates.end())
			{
				try
				{
					auto created = std::make_unique<GpuEmitterState>();
					state = m_gpuEmitterStates.emplace(emitter.id, std::move(created)).first;
				}
				catch (const std::bad_alloc&)
				{
					LOG_ERROR("[ParticleEffect] Failed to allocate GPU emitter state.");
					return false;
				}
				catch (const std::length_error&)
				{
					LOG_ERROR("[ParticleEffect] GPU emitter state map exceeds capacity.");
					return false;
				}
			}
			else if (state->second->retired)
			{
				state->second->needsClear = true;
				state->second->needsSchedulerClear = true;
				state->second->needsTrailClear = state->second->buffers
					&& state->second->buffers->trails.get() != nullptr;
			}
			state->second->retired = false;
		}
		if (!enabled)
		{
			m_ribbons.clear();
		}
		for (auto state = m_gpuEmitterStates.begin(); state != m_gpuEmitterStates.end();)
		{
			if (state->second->retired
				&& (state->second->lastFenceValue == 0 || m_fence == nullptr
					|| m_fence->isComplete(state->second->lastFenceValue)))
			{
				state = m_gpuEmitterStates.erase(state);
			}
			else
				++state;
		}
		if (m_ribbons.empty() && m_gpuEmitterSubmissions.empty())
			return true;

		if (!isFinite(viewProjection) || !isFinite(cameraPosition) || !isFinite(cameraForward))
		{
			LOG_ERROR("[ParticleEffect] Camera data is invalid for particle rendering.");
			return false;
		}
		const std::size_t totalPrimitives = m_ribbons.size();
		std::size_t minimumVertexCount = 0;
		for (const ParticleRenderRibbon& ribbon : m_ribbons)
		{
			if (ribbon.points.size() < 2
				|| ribbon.points.size() - 1 > ((std::numeric_limits<std::size_t>::max)() - minimumVertexCount) / 6)
			{
				LOG_ERROR("[ParticleEffect] Ribbon snapshot exceeds DirectX 12 draw limits.");
				return false;
			}
			minimumVertexCount += (ribbon.points.size() - 1) * 6;
		}
		if (minimumVertexCount > (std::numeric_limits<UINT>::max)())
		{
			LOG_ERROR("[ParticleEffect] Particle snapshot exceeds DirectX 12 draw limits.");
			return false;
		}
		if (targetFormat != DXGI_FORMAT_R16G16B16A16_FLOAT
			&& targetFormat != DXGI_FORMAT_R8G8B8A8_UNORM)
		{
			LOG_ERROR("[ParticleEffect] Unsupported particle render target format {}.", static_cast<int>(targetFormat));
			return false;
		}

		const float cameraForwardLengthSquared = cameraForward.LengthSquared();
		if (!std::isfinite(cameraForwardLengthSquared) || cameraForwardLengthSquared < 1e-8f)
		{
			LOG_ERROR("[ParticleEffect] Camera forward vector is invalid for particle sorting.");
			return false;
		}
		const Vector3 normalizedCameraForward = cameraForward / std::sqrt(cameraForwardLengthSquared);
		Vector3 right = Vector3::TransformNormal(Vector3::UnitX, inverseView);
		Vector3 up = Vector3::TransformNormal(Vector3::UnitY, inverseView);
		if (!std::isfinite(right.LengthSquared()) || right.LengthSquared() < 1e-8f
			|| !std::isfinite(up.LengthSquared()) || up.LengthSquared() < 1e-8f)
		{
			LOG_ERROR("[ParticleEffect] Camera basis is invalid for billboard rendering.");
			return false;
		}
		right.Normalize();
		up -= right * right.Dot(up);
		if (up.LengthSquared() < 1e-8f)
		{
			LOG_ERROR("[ParticleEffect] Camera billboard basis is degenerate.");
			return false;
		}
		up.Normalize();

		try
		{
			m_drawItems.resize(totalPrimitives);
			for (std::size_t index = 0; index < m_ribbons.size(); ++index)
			{
				const auto& ribbon = m_ribbons[index];
				Vector3 center = Vector3::Zero;
				for (std::size_t pointIndex = 0; pointIndex < ribbon.points.size(); ++pointIndex)
					center += (ribbon.points[pointIndex].position - center)
					/ static_cast<float>(pointIndex + 1);
				const float depth = (center - cameraPosition).Dot(normalizedCameraForward);
				if (!std::isfinite(depth))
				{
					LOG_ERROR("[ParticleEffect] Ribbon depth is invalid for sorting.");
					return false;
				}
				m_drawItems[index] = { index, depth };
			}
			if (!sorted)
				std::sort(m_drawItems.begin(), m_drawItems.end(),
					[](const DrawItem& left, const DrawItem& rightItem) { return left.depth > rightItem.depth; });
			m_quadInstances.clear();
			m_quadInstances.reserve(std::min(totalPrimitives, MAX_QUAD_INSTANCES));
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate draw items or quad instances.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] Draw item or quad instance count exceeds the maximum capacity.");
			return false;
		}

		auto& textureManager = TextureManager::instance();
		const Texture* const white = textureManager.get(textureManager.getWhiteTexture());
		const TextureResourceInfo* const whiteInfo = white ? white->getResourceInfo() : nullptr;
		if (whiteInfo == nullptr || whiteInfo->srvIndex
			>= textureManager.getDescriptorHeap().getCapacity())
		{
			LOG_ERROR("[ParticleEffect] Default particle texture is unavailable.");
			return false;
		}
		m_batches.clear();
		m_sortedStaging.trailKeys.clear();
		const auto appendBand = [this, sorted, white = whiteInfo->srvIndex](const ParticleBlendMode blendMode,
			const float depth, const std::uint32_t texture, const bool textured, const QuadInstance& instance)
			{
				const std::uint32_t bandAppearance = textured ? 1u : 2u;
				if (m_batches.empty() || m_batches.back().blendMode != blendMode
					|| m_batches.back().texture != texture || m_batches.back().appearance != bandAppearance
					|| (sorted && m_batches.back().depth != depth))
				{
					m_batches.push_back({ .texture = texture, .blendMode = blendMode,
						.appearance = bandAppearance, .firstInstance = static_cast<std::uint32_t>(m_quadInstances.size()),
						.depth = depth });
					m_batches.back().auxiliaryTextures.fill(white);
				}
				m_quadInstances.push_back(instance);
				++m_batches.back().instanceCount;
			};
		m_renderedRibbons = 0;
		try
		{
			for (const DrawItem& draw : m_drawItems)
			{
				const ParticleRenderRibbon& ribbon = m_ribbons[draw.index];
				const std::size_t segmentCount = ribbon.points.size() - 1;
				std::uint32_t texture = whiteInfo->srvIndex;
				if (!resolveTexture(ribbon.appearance.texturePath, TextureColorSpace::SRGB, texture))
					return false;
				auto& keys = m_sortedStaging.trailKeys;
				const auto widthOffset = static_cast<std::uint32_t>(keys.size());
				for (const auto& key : ribbon.appearance.width)
					keys.push_back({ Vector4(key.value, 0.0f, 0.0f, 0.0f), key.time });
				const auto colorOffset = static_cast<std::uint32_t>(keys.size());
				for (const auto& key : ribbon.appearance.color)
					keys.push_back({ key.value, key.time });
				const Vector2 scroll = bandScrollPhase(ribbon.appearance.uvScroll, ribbon.playbackTime);
				const bool custom = !ParticleBandAppearanceData::isDefault(ribbon.appearance);
				std::array<double, 256> lengths{};
				for (std::size_t index = 1; index < ribbon.points.size(); ++index)
				{
					const auto& a = ribbon.points[index - 1].position;
					const auto& b = ribbon.points[index].position;
					lengths[index] = lengths[index - 1] + std::hypot(
						static_cast<double>(b.x) - a.x, static_cast<double>(b.y) - a.y,
						static_cast<double>(b.z) - a.z);
				}
				const double totalLength = lengths[segmentCount];
				if (!std::isfinite(totalLength))
				{
					LOG_ERROR("[ParticleEffect] Ribbon length is invalid.");
					return false;
				}
				for (std::size_t index = 0; index < ribbon.points.size(); ++index)
				{
					const std::size_t previous = index == 0 ? 0 : index - 1;
					const std::size_t next = std::min(index + 1, ribbon.points.size() - 1);
					const Vector3 tangent = ribbon.points[next].position - ribbon.points[previous].position;
					if (!isFinite(tangent))
					{
						LOG_ERROR("[ParticleEffect] Ribbon tangent is invalid.");
						return false;
					}
					// Large finite tangents can overflow the cross product or its squared length.
					if (std::max({ std::abs(tangent.x), std::abs(tangent.y), std::abs(tangent.z) }) > 1e18f
						&& !std::isfinite(tangent.Cross(normalizedCameraForward).LengthSquared()))
					{
						LOG_ERROR("[ParticleEffect] Ribbon side vector is invalid.");
						return false;
					}
				}
				for (std::size_t segment = 0; segment < segmentCount; ++segment)
				{
					const auto& start = ribbon.points[segment];
					const auto& end = ribbon.points[segment + 1];
					const auto& previous = ribbon.points[segment == 0 ? 0 : segment - 1];
					const auto& next = ribbon.points[std::min(segment + 2, segmentCount)];
					const double begin = custom && totalLength > 0.0 ? lengths[segment] / totalLength : 0.0;
					const double endPosition = custom && totalLength > 0.0 ? lengths[segment + 1] / totalLength : 1.0;
					double sectionStart = begin;
					const auto appendSection = [&](const double sectionEnd)
						{
							if (m_quadInstances.size() >= MAX_QUAD_INSTANCES)
								return false;
							const double span = endPosition - begin;
							const float t0 = span > 0.0 ? static_cast<float>((sectionStart - begin) / span) : 0.0f;
							const float t1 = span > 0.0 ? static_cast<float>((sectionEnd - begin) / span) : 1.0f;
							appendBand(ribbon.blendMode, draw.depth, texture, !ribbon.appearance.texturePath.empty(),
								{ .origin = start.position, .geometryKind = QuadGeometryKind::Ribbon,
									.rightOrEnd = end.position, .upOrStartSide = previous.position, .endSide = next.position,
									.uvOffset = Vector2(start.width, end.width), .color = start.color, .endColor = end.color,
									.uvBounds = Vector4(normalizedCameraForward.x, normalizedCameraForward.y,
										normalizedCameraForward.z, 0.0f),
									.nextUvBounds = Vector4(right.x, right.y, right.z, 0.0f),
									.bandRange = Vector4(t0, t1, static_cast<float>(sectionStart), static_cast<float>(sectionEnd)),
									.bandScroll = scroll, .widthOffset = widthOffset,
									.widthCount = static_cast<std::uint32_t>(ribbon.appearance.width.size()),
									.colorOffset = colorOffset,
									.colorCount = static_cast<std::uint32_t>(ribbon.appearance.color.size()) });
							sectionStart = sectionEnd;
							return true;
						};
					for (const auto& key : ribbon.appearance.width)
						if (key.time > begin && key.time < endPosition && !appendSection(key.time))
						{
							LOG_ERROR("[ParticleEffect] Ribbon vertex budget of {} was exceeded.", MAX_RENDER_VERTICES);
							return false;
						}
					if (!appendSection(endPosition))
					{
						LOG_ERROR("[ParticleEffect] Ribbon vertex budget of {} was exceeded.", MAX_RENDER_VERTICES);
						return false;
					}
				}
				++m_renderedRibbons;
			}
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate particle draw batches.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] Particle draw batches exceed the maximum capacity.");
			return false;
		}
		if (m_quadInstances.empty() && m_gpuEmitterSubmissions.empty())
			return true;

		const bool usesSoftParticles = sorted && std::any_of(m_visibleGpuEmitters.begin(), m_visibleGpuEmitters.end(),
			[](const ParticleGpuEmitterSubmission& emitter) { return emitter.settings.softDistance > 0.0f; });
		const bool usesRefraction = sorted && std::any_of(m_visibleGpuEmitters.begin(), m_visibleGpuEmitters.end(),
			[](const ParticleGpuEmitterSubmission& emitter) { return emitter.settings.refractionPixels != 0.0f; });
		if (usesSoftParticles && (!sceneDepth || !sceneDepth->resource || !sceneDepth->resource->get()
			|| sceneDepth->resource->getCurrentState() != D3D12_RESOURCE_STATE_DEPTH_WRITE
			|| sceneDepth->readOnlyDsv.ptr == 0
			|| sceneDepth->srvIndex >= TextureManager::instance().getDescriptorHeap().getCapacity()
			|| !isFinite(sceneDepth->inverseViewProjection)
			|| !std::isfinite(viewport.TopLeftX) || !std::isfinite(viewport.TopLeftY)
			|| !std::isfinite(viewport.Width) || !std::isfinite(viewport.Height)
			|| viewport.Width <= 0.0f || viewport.Height <= 0.0f
			|| !std::isfinite(viewport.MinDepth) || !std::isfinite(viewport.MaxDepth)
			|| viewport.MaxDepth <= viewport.MinDepth))
		{
			LOG_ERROR("[ParticleEffect] Soft particles require a valid scene depth resource and camera.");
			return false;
		}
		if (usesRefraction && (!sceneColor || !sceneColor->get()
			|| sceneColor->getCurrentState() != D3D12_RESOURCE_STATE_RENDER_TARGET
			|| sceneColor->getDescription().Format != targetFormat
			|| !std::isfinite(viewport.TopLeftX) || !std::isfinite(viewport.TopLeftY)
			|| !std::isfinite(viewport.Width) || !std::isfinite(viewport.Height)
			|| viewport.Width < 1.0f || viewport.Height < 1.0f))
		{
			LOG_ERROR("[ParticleEffect] Refraction requires a valid scene color target.");
			return false;
		}
		if (!m_quadInstances.empty() && !ensureQuadInstanceCapacity(frameIndex, m_quadInstances.size()))
			return false;
		std::size_t gpuUpdateCount = 0;
		for (const auto& batch : m_gpuEmitterBatches)
			gpuUpdateCount += batch.updates.size();
		try
		{
			m_frameGpuEmitterIds[frameIndex].reserve(gpuUpdateCount);
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to retain GPU emitter frame references.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] GPU emitter frame references exceed vector capacity.");
			return false;
		}
		if (!m_gpuEmitterSubmissions.empty() && !prepareEmissionMeshes(frameIndex))
			return false;
		DX12CommandList& commandList = m_commandLists[frameIndex];
		DX12UploadBuffer& quadInstanceBuffer = m_quadInstanceBuffers[frameIndex];
		const auto quadInstanceBytes = std::as_bytes(std::span<const QuadInstance>(m_quadInstances));
		if (!commandList.begin(*m_fence)
			|| (!quadInstanceBytes.empty() && !quadInstanceBuffer.write(quadInstanceBytes)))
		{
			LOG_ERROR("[ParticleEffect] Failed to prepare particle draw resources.");
			return false;
		}
		for (const auto& retired : m_frameRetiredGpuBuffers[frameIndex])
		{
			if (retired.fenceValue != 0 && !m_fence->isComplete(retired.fenceValue))
			{
				LOG_ERROR("[ParticleEffect] Cannot reuse GPU particle buffers before their fence completes.");
				return false;
			}
		}
		m_frameRetiredGpuBuffers[frameIndex].clear();
		m_frameUsesQuadInstanceBuffer[frameIndex] = !quadInstanceBytes.empty();
		if (usesRefraction && !ensureSceneCopy(frameIndex, *sceneColor))
			return false;
		if (profiler != nullptr && !profiler->beginFrame(frameIndex, profileFrameId, commandList))
			return false;

		ID3D12GraphicsCommandList* const native = commandList.getForRecording();
		if (native == nullptr
			|| !textureManager.getShaderVisibleDescriptorHeaps().bind(*native))
		{
			LOG_ERROR("[ParticleEffect] Failed to bind particle pipeline.");
			return false;
		}

		if (usesRefraction)
		{
			D3D12_RESOURCE_BARRIER barriers[2]{};
			for (auto& barrier : barriers)
			{
				barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			}
			barriers[0].Transition.pResource = sceneColor->get();
			barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
			barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
			barriers[1].Transition.pResource = m_sceneCopies[frameIndex].get();
			barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
			barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
			native->ResourceBarrier(2, barriers);
			native->CopyResource(m_sceneCopies[frameIndex].get(), sceneColor->get());
			for (auto& barrier : barriers)
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			native->ResourceBarrier(2, barriers);
		}
		D3D12_RESOURCE_BARRIER depthBarrier{};
		if (usesSoftParticles)
		{
			depthBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			depthBarrier.Transition.pResource = sceneDepth->resource->get();
			depthBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			depthBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
			depthBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
			native->ResourceBarrier(1, &depthBarrier);
		}
		const auto activeDepthTarget = usesSoftParticles ? sceneDepth->readOnlyDsv : depthTarget;
		native->OMSetRenderTargets(1, &colorTarget, FALSE, &activeDepthTarget);
		native->RSSetViewports(1, &viewport);
		native->RSSetScissorRects(1, &scissor);
		native->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		struct CurveRecordingGuard
		{
			std::span<const std::reference_wrapper<const ParticleGpuEmitterSubmission>> submissions;
			decltype(m_gpuEmitterStates)& states;
			bool committed = false;

			~CurveRecordingGuard()
			{
				if (!committed)
					for (const ParticleGpuEmitterSubmission& emitter : submissions)
					{
						auto& state = *states.find(emitter.id)->second;
						state.needsClear = true;
						state.needsSchedulerClear = true;
					}
			}
		} curveRecording{ m_gpuEmitterSubmissions, m_gpuEmitterStates };
		if (!m_gpuEmitterSubmissions.empty())
		{
			if (!prepareGpuCurves(frameIndex) || !m_gpuSimulationPipeline.bind(commandList))
				return false;
			auto& settingsUpload = m_gpuSimulationSettings[frameIndex];
			constexpr auto alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
			const auto required = std::bit_ceil(static_cast<std::uint64_t>(gpuUpdateCount) * alignment);
			if (settingsUpload.getSize() < required && (!settingsUpload.finalize()
				|| !settingsUpload.initialize(*m_device->get(), *m_fence, required)))
				return false;
			std::uint64_t settingsOffset = 0;
			std::size_t emitterIndex = 0;
			for (const auto& batch : m_gpuEmitterBatches)
			for (const ParticleGpuEmitterSubmission& emitter : batch.updates)
			{
				GpuEmitterState& state = *m_gpuEmitterStates.at(emitter.id);
				m_frameGpuEmitterIds[frameIndex].push_back(emitter.id);
				if (state.particleLimit != emitter.settings.maxParticles)
				{
					state.particleLimit = emitter.settings.maxParticles;
					state.needsClear = true;
				}
				if (!ensureGpuEmitterBuffers(state, emitter.settings.maxParticles, frameIndex)
					|| (emitter.settings.trailEnabled && !ensureGpuTrailBuffer(state)))
					return false;
				if (emitter.deltaTime == 0.0f && !emitter.clear && !state.needsClear
					&& !state.needsSchedulerClear && !state.needsTrailClear && !state.needsZeroTimeCleanup
					&& !emitter.motion.resetDistance)
				{
					settingsOffset += alignment;
					++emitterIndex;
					continue;
				}
				auto& particles = state.buffers->particles;
				auto& trails = state.buffers->trails;
				auto& scheduler = state.scheduler;
				if (!particles.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
					|| !scheduler.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
					return false;
				const auto& window = emitter.emission;
				const auto phase = splitEmissionTime(window.phase);
				const auto endPhase = splitEmissionTime(window.endPhase);
				const auto& settings = emitter.settings;
				const auto wraps = static_cast<std::uint32_t>(std::min(window.wraps, GPU_MAX_CYCLE_WRAPS));
				const auto* const emissionMesh = m_emissionInputs[emitterIndex];
				const bool surface = emissionMesh && (settings.shape == ParticleEmissionShape::MeshSurface
					|| settings.shape == ParticleEmissionShape::SkinnedSurface);
				const bool skinned = settings.shape == ParticleEmissionShape::SkinnedSurface
					|| settings.shape == ParticleEmissionShape::SkinnedVertex;
				const auto leaves = !emissionMesh ? 0u
					: surface ? std::bit_ceil(emissionMesh->triangleCount) : 1u;
				const GpuSimulationSettings gpuSettings{ emitter.worldMatrix,
					Vector4(emitter.settings.trailLifetime, emitter.settings.trailWidth, emitter.settings.trailMinDistance,
						static_cast<float>(emitter.settings.blendMode)),
					m_curveSnapshots[emitterIndex].birthVersion, 1u + static_cast<std::uint32_t>(emitter.settings.curveVariants.size()),
					emitter.settings.initialSizeScale,
					Vector4(window.activeTime, settings.emissionRate, settings.duration,
						static_cast<float>(window.completeCycleTime)),
					Vector4(phase.x, phase.y, endPhase.x, endPhase.y),
					splitEmissionTime(window.delay),
					wraps != 0 ? static_cast<float>(settings.duration - window.phase) : window.activeTime,
					wraps,
					{ static_cast<std::uint32_t>(m_curveSnapshots[emitterIndex].wordCount * sizeof(std::uint32_t)),
						static_cast<std::uint32_t>(settings.emissionRateKeys.size()),
						static_cast<std::uint32_t>(settings.bursts.size()),
						window.initial ? (0x80000000u | settings.burstCount) : 0u },
					emitter.motion.segmentStartOffset, emitter.motion.distance, emitter.motion.segmentDelta,
					settings.distancePerParticle, emitter.motion.simulationVelocity, settings.inheritVelocity,
					{ emissionMesh ? emissionMesh->srv->gpu->index : 0u,
						emissionMesh ? m_emissionAreas[frameIndex].uav->gpu->index : 0u,
						emissionMesh ? emissionMesh->vertexCount : 0u,
						emissionMesh ? emissionMesh->triangleCount : 0u },
					{ emissionMesh ? emissionMesh->matrixOffset : 0u, m_curveSnapshots[emitterIndex].poseOffset,
						leaves, skinned ? 1u : 0u },
					{ m_curveSnapshots[emitterIndex].trailVersion, 0u, 0u, 0u } };
				if (!settingsUpload.write(std::as_bytes(std::span(&gpuSettings, 1)), settingsOffset)
					|| (trails.get() && !trails.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)))
					return false;
				GpuSimulationConstants constants{
					{ emitter.settings.maxParticles, (emitter.clear || state.needsClear) ? 1u : 0u,
						(emitter.clear || state.needsSchedulerClear) ? 1u : 0u,
						emitter.motion.resetDistance ? 1u : 0u },
					Vector4(std::bit_cast<float>(emitter.spawnSeed), emitter.deltaTime,
						emitter.settings.lifetimeMin, emitter.settings.lifetimeMax),
					Vector4(emitter.settings.speedMin, emitter.settings.speedMax,
						emitter.settings.shapeRadius,
						emitter.settings.spreadAngleDegrees * (PARTICLE_PI / 180.0f)),
					static_cast<std::uint32_t>(emitter.settings.shape),
					emitter.settings.shape == ParticleEmissionShape::Cone
						? Vector3(0.0f, emitter.settings.coneHeight, 0.0f) : emitter.settings.boxExtents,
					Vector4(emitter.settings.direction.x, emitter.settings.direction.y,
						emitter.settings.direction.z, 0.0f),
					Vector4(emitter.settings.gravity.x, emitter.settings.gravity.y,
						emitter.settings.gravity.z, emitter.settings.drag),
					Vector4(emitter.settings.startSize, emitter.settings.endSize,
						emitter.settings.initialSizeMin, emitter.settings.initialSizeMax),
					emitter.settings.startColor,
					emitter.settings.endColor,
					emitter.settings.initialColorMin,
					emitter.settings.initialColorMax,
					Vector4(emitter.settings.initialRotationMin, emitter.settings.initialRotationMax,
						emitter.settings.angularVelocityMin, emitter.settings.angularVelocityMax),
					{ emitter.settings.randomInitial ? 1u : 0u, trails.get() ? 1u : 0u,
						emitter.settings.trailEnabled ? 1u : 0u,
						(state.needsTrailClear ? 1u : 0u) | (settings.localSpace ? 0u : 8u) },
				};
				native->SetComputeRoot32BitConstants(0, 52, &constants, 0);
				native->SetComputeRootUnorderedAccessView(1, particles.get()->GetGPUVirtualAddress());
				native->SetComputeRootUnorderedAccessView(2, (trails.get() ? trails.get() : particles.get())->GetGPUVirtualAddress());
				native->SetComputeRootConstantBufferView(3, settingsUpload.getGpuVirtualAddress() + settingsOffset);
				native->SetComputeRootShaderResourceView(4,
					m_gpuCurveSettings[frameIndex].getGpuVirtualAddress() + m_curveSnapshots[emitterIndex++].offset);
				native->SetComputeRootUnorderedAccessView(5, scheduler.get()->GetGPUVirtualAddress());
				if (emissionMesh)
				{
					auto& area = m_emissionAreas[frameIndex];
					if (!area.tree.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
						return false;
					D3D12_RESOURCE_BARRIER areaBarrier{};
					areaBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
					areaBarrier.UAV.pResource = area.tree.get();
					native->ResourceBarrier(1, &areaBarrier);
					constexpr std::uint32_t leavesPass = 16;
					constexpr std::uint32_t reducePass = 32;
					native->SetComputeRoot32BitConstant(0, constants.flags[3] | leavesPass, 51);
					native->Dispatch((leaves + 63) / 64, 1, 1);
					native->ResourceBarrier(1, &areaBarrier);
					for (std::uint32_t level = leaves / 2; level != 0; level /= 2)
					{
						const std::array parameters{ level, level };
						native->SetComputeRoot32BitConstants(0, 2, parameters.data(), 0);
						native->SetComputeRoot32BitConstant(0, constants.flags[3] | reducePass, 51);
						native->Dispatch((level + 63) / 64, 1, 1);
						native->ResourceBarrier(1, &areaBarrier);
					}
					native->SetComputeRoot32BitConstants(0, 2, constants.header.data(), 0);
					native->SetComputeRoot32BitConstant(0, constants.flags[3], 51);
				}
				D3D12_RESOURCE_BARRIER schedulerBarrier{};
				schedulerBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
				schedulerBarrier.UAV.pResource = scheduler.get();
				native->ResourceBarrier(1, &schedulerBarrier);
				constexpr std::uint32_t schedulerPass = 4;
				native->SetComputeRoot32BitConstant(0, constants.flags[3] | schedulerPass, 51);
				native->Dispatch(1, 1, 1);
				native->ResourceBarrier(1, &schedulerBarrier);
				native->SetComputeRoot32BitConstant(0, constants.flags[3], 51);
				if (trails.get())
				{
					constexpr std::uint32_t ageTrailPass = 2;
					native->SetComputeRoot32BitConstant(0, constants.flags[3] | ageTrailPass, 51);
					native->Dispatch(1, 1, 1);
					D3D12_RESOURCE_BARRIER trailBarrier{};
					trailBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
					trailBarrier.UAV.pResource = trails.get();
					native->ResourceBarrier(1, &trailBarrier);
					native->SetComputeRoot32BitConstant(0, constants.flags[3], 51);
				}
				native->Dispatch((emitter.settings.maxParticles + 63) / 64, 1, 1);
				if (emissionMesh)
				{
					auto& area = m_emissionAreas[frameIndex];
					if (!area.tree.transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE))
						return false;
					native->CopyBufferRegion(area.readback.get(),
						area.emitters.size() * sizeof(GpuEmissionValidation), area.tree.get(), 0, sizeof(GpuEmissionValidation));
					area.emitters.push_back(emitter.id);
					if (!area.tree.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
						return false;
				}
				if (!particles.transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
					|| (trails.get() && !trails.transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)))
					return false;
				settingsOffset += alignment;
				state.needsClear = false;
				state.needsSchedulerClear = false;
				state.needsTrailClear = false;
				state.needsCompaction = true;
				// A subnormal lifetime may be flushed to zero at birth and requires one expiration update.
				state.needsZeroTimeCleanup = emitter.deltaTime > 0.0f
					&& (window.maySpawn(settings) || emitter.motion.distance > 0.0f)
					&& settings.lifetimeMin < (std::numeric_limits<float>::min)();
			}
			if (enabled && std::any_of(m_visibleGpuEmitters.begin(), m_visibleGpuEmitters.end(),
				[this](const ParticleGpuEmitterSubmission& emitter)
				{
					return m_gpuEmitterStates.at(emitter.id)->needsCompaction;
				}))
			{
				if (!m_gpuCompactionPipeline.bind(commandList))
					return false;
				for (const ParticleGpuEmitterSubmission& emitter : m_visibleGpuEmitters)
				{
					GpuEmitterState& state = *m_gpuEmitterStates.at(emitter.id);
					if (!state.needsCompaction)
						continue;
					GpuEmitterBuffers& buffers = *state.buffers;
					if (!buffers.drawData.transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
						return false;
					native->SetComputeRoot32BitConstant(0, emitter.settings.maxParticles, 0);
					native->SetComputeRootShaderResourceView(1, buffers.particles.get()->GetGPUVirtualAddress());
					native->SetComputeRootUnorderedAccessView(2, buffers.drawData.get()->GetGPUVirtualAddress());
					native->Dispatch(1, 1, 1);
					if (!buffers.drawData.transition(commandList, GPU_DRAW_DATA_READ_STATE))
						return false;
					state.needsCompaction = false;
				}
			}
		}
		struct DepthConstants
		{
			Matrix inverseViewProjection;
			Vector4 viewport;
			Vector4 depthRange;
			Vector4 forward;
		};
		const DepthConstants depthConstants{
			usesSoftParticles ? sceneDepth->inverseViewProjection : Matrix::Identity,
			Vector4(viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height),
			Vector4(viewport.MinDepth, viewport.MaxDepth, 0, 0),
			Vector4(normalizedCameraForward.x, normalizedCameraForward.y, normalizedCameraForward.z, 0),
		};
		static_assert(sizeof(DepthConstants) == 28 * sizeof(float));
		if (sorted)
		{
			const std::array camera{ Vector4(right.x, right.y, right.z, 0), Vector4(up.x, up.y, up.z, 0),
				depthConstants.forward, Vector4(cameraPosition.x, cameraPosition.y, cameraPosition.z, 0) };
			if (!recordSorted(frameIndex, targetFormat, viewProjection, std::as_bytes(std::span(&depthConstants, 1)),
				camera, whiteInfo->srvIndex, usesSoftParticles ? sceneDepth->srvIndex : whiteInfo->srvIndex,
				usesRefraction ? m_sceneCopyViews[frameIndex]->gpu->index : whiteInfo->srvIndex))
				return false;
		}
		else
		{
			auto& keyUpload = m_sortedFrames[frameIndex].upload;
			const auto keyBytes = std::as_bytes(std::span(m_sortedStaging.trailKeys));
			D3D12_GPU_VIRTUAL_ADDRESS keyAddress = quadInstanceBuffer.getGpuVirtualAddress();
			if (!keyBytes.empty())
			{
				const auto required = std::bit_ceil(static_cast<std::uint64_t>(keyBytes.size()));
				if ((keyUpload.getSize() < required && (!keyUpload.finalize()
					|| !keyUpload.initialize(*m_device->get(), *m_fence, required)))
					|| !keyUpload.write(keyBytes))
					return false;
				keyAddress = keyUpload.getGpuVirtualAddress();
				m_frameUsesSort[frameIndex] = true;
			}
			const DX12GraphicsPipeline* boundPipeline = nullptr;
			for (const DrawBatch& batch : m_batches)
			{
				const std::size_t blendIndex = static_cast<std::size_t>(batch.blendMode);
				const DX12GraphicsPipeline* const pipeline = targetFormat == DXGI_FORMAT_R16G16B16A16_FLOAT
					? &m_deferredPipelines[blendIndex] : &m_forwardPipelines[blendIndex];
				if (pipeline != boundPipeline)
				{
					if (!pipeline->bind(commandList))
						return false;
					native->SetGraphicsRoot32BitConstants(0, 16, &viewProjection._11, 0);
					native->SetGraphicsRoot32BitConstants(2, 28, &depthConstants, 0);
					native->SetGraphicsRootShaderResourceView(7, keyAddress);
					boundPipeline = pipeline;
				}
				const std::uint32_t appearance = batch.appearance | (static_cast<std::uint32_t>(batch.blendMode) << 8)
					| (batch.textureFlags << 16);
				const std::array appearanceConstants{ appearance, m_particleSamplerIndex, batch.texture,
					usesSoftParticles ? sceneDepth->srvIndex : whiteInfo->srvIndex,
					batch.auxiliaryTextures[0], batch.auxiliaryTextures[1], batch.auxiliaryTextures[2],
					usesRefraction ? m_sceneCopyViews[frameIndex]->gpu->index : whiteInfo->srvIndex };
				native->SetGraphicsRoot32BitConstants(1, static_cast<UINT>(appearanceConstants.size()),
					appearanceConstants.data(), 0);
				native->SetGraphicsRoot32BitConstants(3, 1, &batch.softDistance, 0);
				native->SetGraphicsRoot32BitConstants(4, 1, &batch.uvDistortion, 0);
				native->SetGraphicsRoot32BitConstants(5, 1, &batch.refractionPixels, 0);
				const auto instanceAddress = quadInstanceBuffer.getGpuVirtualAddress()
					+ static_cast<std::uint64_t>(batch.firstInstance) * sizeof(QuadInstance);
				native->SetGraphicsRootShaderResourceView(6, instanceAddress);
				native->DrawInstanced(QUAD_VERTEX_COUNT, batch.instanceCount, 0, 0);
			}
		}
		if (usesSoftParticles)
		{
			std::swap(depthBarrier.Transition.StateBefore, depthBarrier.Transition.StateAfter);
			native->ResourceBarrier(1, &depthBarrier);
		}
		if (profiler != nullptr && !profiler->endFrame(frameIndex, commandList))
			return false;
		if (!commandList.close())
		{
			LOG_ERROR("[ParticleEffect] Failed to close particle command list.");
			return false;
		}
		curveRecording.committed = true;
		m_frameRecorded[frameIndex] = true;
		return true;
	}

	ID3D12CommandList* ParticleRenderer::getForExecution(const std::uint32_t frameIndex) const noexcept
	{
		return frameIndex < FRAME_COUNT && m_frameRecorded[frameIndex]
			? m_commandLists[frameIndex].getForExecution() : nullptr;
	}

	bool ParticleRenderer::markSubmitted(const std::uint32_t frameIndex, const std::uint64_t fenceValue)
	{
		if (frameIndex >= FRAME_COUNT || fenceValue == 0)
		{
			LOG_ERROR("[ParticleEffect] Invalid frame index or fence while marking particle resources.");
			return false;
		}
		if (!m_frameRecorded[frameIndex])
			return true;
		bool succeeded = m_commandLists[frameIndex].markSubmitted(fenceValue);
		if (m_frameUsesQuadInstanceBuffer[frameIndex])
			succeeded = m_quadInstanceBuffers[frameIndex].markUsed(fenceValue) && succeeded;
		if (m_frameUsesSort[frameIndex])
			succeeded = m_sortedFrames[frameIndex].upload.markUsed(fenceValue) && succeeded;
		if (!m_frameGpuEmitterIds[frameIndex].empty())
		{
			succeeded = m_gpuSimulationSettings[frameIndex].markUsed(fenceValue) && succeeded;
			succeeded = m_gpuCurveSettings[frameIndex].markUsed(fenceValue) && succeeded;
		}
		for (const MeshData* mesh : m_usedMeshes[frameIndex])
			succeeded = mesh->vertexBuffer->markUsed(fenceValue) && succeeded;
		for (EmissionMesh* mesh : m_emissionInputs)
			if (mesh)
			{
				succeeded = mesh->geometry->markUsed(fenceValue) && succeeded;
				mesh->lastFenceValue = fenceValue;
			}
		auto& emissionArea = m_emissionAreas[frameIndex];
		if (!emissionArea.emitters.empty())
		{
			succeeded = emissionArea.readback.markPending(fenceValue) && succeeded;
			emissionArea.fenceValue = fenceValue;
		}
		for (const std::uint64_t id : m_frameGpuEmitterIds[frameIndex])
		{
			const auto state = m_gpuEmitterStates.find(id);
			if (state != m_gpuEmitterStates.end())
				state->second->lastFenceValue = fenceValue;
		}
		for (auto& retired : m_frameRetiredGpuBuffers[frameIndex])
			retired.fenceValue = fenceValue;
		return succeeded;
	}

	bool ParticleRenderer::recordSorted(const std::uint32_t frameIndex, const DXGI_FORMAT format,
		const Matrix& viewProjection, const std::span<const std::byte> depthConstants,
		const std::array<Vector4, 4>& camera, const std::uint32_t white,
		const std::uint32_t depth, const std::uint32_t scene)
	{
		// The signature consumes the first 48 bytes. Compute uses the remaining bytes as the stable sort key.
		static_assert(sizeof(ParticleCommand) == 56 && offsetof(ParticleCommand, draw) == 32
			&& offsetof(ParticleCommand, selection) == 8 && offsetof(ParticleCommand, meshGeometry) == 24
			&& offsetof(ParticleCommand, depth) == 48);
		static_assert(sizeof(ParticleMaterial) == 32 && sizeof(ParticleEmitterDraw) == 176
			&& offsetof(ParticleEmitterDraw, mesh) == 160
			&& sizeof(MeshVertex) == 20 && sizeof(SortedFlipbookFrame) == 8);
		static_assert(sizeof(SortedTrailStyle) == 32 && sizeof(SortedTrailKey) == 32);
		auto& frame = m_sortedFrames[frameIndex];
		auto& list = m_commandLists[frameIndex];
		auto& native = *list.getForRecording();
		auto& device = *m_device->get();
		const auto materialFor = [&](const DrawBatch& batch) -> ParticleMaterial
			{
				return { { batch.texture, batch.auxiliaryTextures[0],
					batch.auxiliaryTextures[1], batch.auxiliaryTextures[2] },
					batch.appearance | (static_cast<std::uint32_t>(batch.blendMode) << 8) | (batch.textureFlags << 16),
					batch.softDistance, batch.uvDistortion, batch.refractionPixels };
			};
		auto& [commands, materials, emitters, ranges, frames, trailStyles, trailKeys] = m_sortedStaging;
		commands.clear();
		materials.clear();
		emitters.clear();
		ranges.clear();
		frames.clear();
		trailStyles.clear();
		auto count = static_cast<std::uint32_t>(m_batches.size());
		try
		{
			commands.reserve(count);
			materials.reserve(count + m_visibleGpuEmitters.size());
			emitters.reserve(m_visibleGpuEmitters.size());
			ranges.reserve(m_visibleGpuEmitters.size());
			for (const DrawBatch& batch : m_batches)
			{
				const auto ordinal = static_cast<std::uint32_t>(commands.size());
				const auto geometry = m_quadInstanceBuffers[frameIndex].getGpuVirtualAddress();
				commands.push_back({ geometry, { batch.firstInstance, 0u, ordinal, 0 }, geometry,
					{ QUAD_VERTEX_COUNT, batch.instanceCount, 0, 0 },
					batch.depth, ordinal });
				materials.push_back(materialFor(batch));
			}
			for (const ParticleGpuEmitterSubmission& emitter : m_visibleGpuEmitters)
			{
				const auto& settings = emitter.settings;
				DrawBatch batch{ .texture = white, .blendMode = settings.blendMode,
					.appearance = settings.texturePath.empty() ? (settings.meshPath.empty() ? 0u : 2u) : 1u,
					.softDistance = settings.softDistance };
				batch.auxiliaryTextures.fill(white);
				std::uint32_t width = 1, height = 1;
				bool valid = resolveTexture(settings.texturePath, TextureColorSpace::SRGB, batch.texture, &width, &height);
				const MeshData* mesh = nullptr;
				if (!settings.meshPath.empty())
				{
					mesh = resolveMesh(settings.meshPath);
					valid = mesh != nullptr && valid;
					if (mesh != nullptr && std::find(m_usedMeshes[frameIndex].begin(),
						m_usedMeshes[frameIndex].end(), mesh) == m_usedMeshes[frameIndex].end())
						m_usedMeshes[frameIndex].push_back(mesh);
				}
				const std::array paths{ &settings.secondaryTexturePath, &settings.maskTexturePath,
					&settings.distortionTexturePath };
				for (std::size_t index = 0; index < paths.size(); ++index)
				{
					if (!paths[index]->empty())
						batch.textureFlags |= 1u << index;
					valid = resolveTexture(*paths[index], index == 0 ? TextureColorSpace::SRGB : TextureColorSpace::Linear,
						batch.auxiliaryTextures[index]) && valid;
				}
				if (!valid && emitter.composite)
				{
					LOG_ERROR("[ParticleEffect] Composite emitter render resources are unavailable.");
					return false;
				}
				batch.uvDistortion = settings.uvDistortion;
				batch.refractionPixels = settings.refractionPixels;
				const Matrix world = settings.localSpace ? emitter.worldMatrix : Matrix::Identity;
				const float worldScale = std::max({ Vector3(world._11, world._12, world._13).Length(),
					Vector3(world._21, world._22, world._23).Length(), Vector3(world._31, world._32, world._33).Length() });
				if (!std::isfinite(worldScale))
				{
					LOG_ERROR("[ParticleEffect] GPU emitter world scale is invalid.");
					return false;
				}
				const auto sequenceOffset = static_cast<std::uint32_t>(frames.size());
				double duration = 0.0;
				if (settings.flipbookPlayback == ParticleFlipbookPlayback::Custom)
					for (const auto& frameDescription : settings.flipbookFrames)
					{
						frames.push_back({ frameDescription.frame, frameDescription.duration });
						duration += frameDescription.duration;
					}
				const Vector4 atlasInset = settings.texturePath.empty() ? Vector4::Zero : Vector4(
					std::min(0.5f / static_cast<float>(width), 0.5f / static_cast<float>(settings.flipbookColumns)),
					std::min(0.5f / static_cast<float>(height), 0.5f / static_cast<float>(settings.flipbookRows)),
					0.0f, 0.0f);
				const std::uint64_t meshAddress = mesh ? mesh->vertexBuffer->getGpuVirtualAddress() : 0;
				emitters.push_back({ world, Vector4(settings.initialSizeScale.x, settings.initialSizeScale.y,
					worldScale, settings.stretchBySpeed),
					Vector4(settings.orientationDirection.x, settings.orientationDirection.y, settings.orientationDirection.z,
						static_cast<float>(settings.orientation)),
					Vector4(settings.uvScroll.x, settings.uvScroll.y, settings.flipbookFramesPerSecond,
						static_cast<float>(duration)),
					atlasInset,
					{ settings.flipbookColumns, settings.flipbookRows, static_cast<std::uint32_t>(settings.flipbookPlayback),
						settings.flipbookLoopCount },
					{ sequenceOffset, static_cast<std::uint32_t>(frames.size()) - sequenceOffset,
						settings.flipbookRandomStartFrame ? 1u : 0u, settings.flipbookFrameBlending ? 1u : 0u },
					{ static_cast<std::uint32_t>(meshAddress), static_cast<std::uint32_t>(meshAddress >> 32),
						mesh ? static_cast<std::uint32_t>(mesh->vertices.size()) : 0u, 0u } });
				const auto* buffers = m_gpuEmitterStates.at(emitter.id)->buffers.get();
				const auto firstStyle = static_cast<std::uint32_t>(trailStyles.size());
				ranges.push_back({ buffers, valid ? settings.maxParticles : 0u, count,
					static_cast<std::uint32_t>(materials.size()), count + (valid ? settings.maxParticles : 0u),
					static_cast<std::uint32_t>(materials.size() + 1), firstStyle });
				materials.push_back(materialFor(batch));
				count += ranges.back().count;
				if (buffers->trails.get())
				{
					const auto& versions = m_gpuEmitterStates.at(emitter.id)->trailVersions;
					const auto appendStyle = [&](const ParticleBandAppearance& style)
					{
						SortedTrailStyle gpuStyle{};
						gpuStyle.uvOffset = bandScrollPhase(style.uvScroll, emitter.playbackTime);
						gpuStyle.widthOffset = static_cast<std::uint32_t>(trailKeys.size());
						gpuStyle.widthCount = static_cast<std::uint32_t>(style.width.size());
						for (const auto& key : style.width)
							trailKeys.push_back({ Vector4(key.value, 0.0f, 0.0f, 0.0f), key.time });
						gpuStyle.colorOffset = static_cast<std::uint32_t>(trailKeys.size());
						gpuStyle.colorCount = static_cast<std::uint32_t>(style.color.size());
						for (const auto& key : style.color)
							trailKeys.push_back({ key.value, key.time });
						trailStyles.push_back(gpuStyle);
						std::uint32_t texture = white;
						if (!resolveTexture(style.texturePath, TextureColorSpace::SRGB, texture))
							return false;
						for (std::size_t mode = 0; mode < BLEND_MODE_COUNT; ++mode)
						{
							DrawBatch trailBatch{ .texture = texture, .blendMode = static_cast<ParticleBlendMode>(mode),
								.appearance = style.texturePath.empty() ? 2u : 1u };
							trailBatch.auxiliaryTextures.fill(white);
							materials.push_back(materialFor(trailBatch));
						}
						return true;
					};
					const ParticleBandAppearance defaultStyle;
					if (!appendStyle(defaultStyle))
						return false;
					for (const auto& version : versions)
						if (!appendStyle(version.inUse ? version.appearance : defaultStyle))
							return false;
					count += settings.maxParticles * GPU_TRAIL_POINTS;
				}
			}
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate staging data for sorted particles.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] Sorted particle staging data exceeds capacity.");
			return false;
		}
		if (count == 0)
			return true;

		constexpr std::uint32_t sortThreads = 128;
		const std::uint32_t capacity = std::bit_ceil(count);
		const auto commandBytes = std::as_bytes(std::span(commands));
		const auto materialBytes = std::as_bytes(std::span(materials));
		const auto emitterBytes = std::as_bytes(std::span(emitters));
		const auto frameBytes = std::as_bytes(std::span(frames));
		const auto trailStyleBytes = std::as_bytes(std::span(trailStyles));
		const auto trailKeyBytes = std::as_bytes(std::span(trailKeys));
		constexpr std::uint64_t materialsOffset = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		const auto align16 = [](const std::uint64_t bytes) { return (bytes + 15) & ~std::uint64_t{ 15 }; };
		const auto emittersOffset = align16(materialsOffset + materialBytes.size());
		const auto framesOffset = align16(emittersOffset + emitterBytes.size());
		const auto trailStylesOffset = align16(framesOffset + frameBytes.size());
		const auto trailKeysOffset = align16(trailStylesOffset + trailStyleBytes.size());
		const auto commandsOffset = align16(trailKeysOffset + trailKeyBytes.size());
		const auto uploadSize = std::bit_ceil(commandsOffset + commandBytes.size());
		if (frame.upload.getSize() < uploadSize && (!frame.upload.finalize()
			|| !frame.upload.initialize(device, *m_fence, uploadSize)))
			return false;
		const auto initializeUav = [&](DX12Resource& buffer, const std::uint64_t bytes)
			{
				if (buffer.get() && buffer.getDescription().Width >= bytes)
					return true;
				buffer.finalize();
				D3D12_RESOURCE_DESC description{};
				description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				description.Width = bytes;
				description.Height = description.DepthOrArraySize = description.MipLevels = 1;
				description.SampleDesc.Count = 1;
				description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				return buffer.initialize(device, { .description = description });
			};
		if (!initializeUav(frame.commands, static_cast<std::uint64_t>(capacity) * sizeof(ParticleCommand))
			|| !initializeUav(frame.count, sizeof(std::uint32_t))
			|| !frame.upload.write(depthConstants)
			|| !frame.upload.write(materialBytes, materialsOffset)
			|| (!emitterBytes.empty() && !frame.upload.write(emitterBytes, emittersOffset))
			|| (!frameBytes.empty() && !frame.upload.write(frameBytes, framesOffset))
			|| (!trailStyleBytes.empty() && !frame.upload.write(trailStyleBytes, trailStylesOffset))
			|| (!trailKeyBytes.empty() && !frame.upload.write(trailKeyBytes, trailKeysOffset))
			|| (!commandBytes.empty() && !frame.upload.write(commandBytes, commandsOffset)))
			return false;
		const auto uploadAddress = frame.upload.getGpuVirtualAddress();
		if (!commandBytes.empty())
		{
			if (!frame.commands.transition(list, D3D12_RESOURCE_STATE_COPY_DEST))
				return false;
			native.CopyBufferRegion(frame.commands.get(), 0, frame.upload.get(), commandsOffset, commandBytes.size());
		}
		if (!frame.commands.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !frame.count.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			|| !m_sortPipeline.bind(list))
			return false;
		native.SetComputeRoot32BitConstants(1, 16, camera.data(), 0);
		native.SetComputeRootShaderResourceView(2, uploadAddress);
		native.SetComputeRootShaderResourceView(3, uploadAddress);
		native.SetComputeRootShaderResourceView(4, emitterBytes.empty() ? uploadAddress : uploadAddress + emittersOffset);
		native.SetComputeRootUnorderedAccessView(5, frame.commands.get()->GetGPUVirtualAddress());
		native.SetComputeRootUnorderedAccessView(6, frame.count.get()->GetGPUVirtualAddress());
		native.SetComputeRootShaderResourceView(7, uploadAddress);
		native.SetComputeRootShaderResourceView(8, trailStyleBytes.empty() ? uploadAddress : uploadAddress + trailStylesOffset);
		const auto dispatch = [&](const std::array<std::uint32_t, 4>& parameters,
			const std::array<std::uint32_t, 4>& geometry = {})
			{
				native.SetComputeRoot32BitConstants(0, 4, parameters.data(), 0);
				constexpr std::uint32_t maxThreads = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION * sortThreads;
				for (std::uint32_t first = 0; first < parameters[1];)
				{
					const auto threads = std::min(parameters[1] - first, maxThreads);
					auto dispatchGeometry = geometry;
					dispatchGeometry[3] = first;
					native.SetComputeRoot32BitConstants(0, 4, dispatchGeometry.data(), 4);
					native.Dispatch((threads + sortThreads - 1) / sortThreads, 1, 1);
					first += threads;
				}
			};
		const auto orderCommandWrites = [&]()
			{
				D3D12_RESOURCE_BARRIER barrier{};
				barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
				barrier.UAV.pResource = frame.commands.get();
				native.ResourceBarrier(1, &barrier);
			};
		for (std::uint32_t index = 0; index < ranges.size(); ++index)
		{
			const auto& range = ranges[index];
			const auto address = range.buffers->particles.get()->GetGPUVirtualAddress();
			native.SetComputeRootShaderResourceView(2, address);
			native.SetComputeRootShaderResourceView(3, range.buffers->drawData.get()->GetGPUVirtualAddress());
			if (range.count != 0)
				dispatch({ 0, range.count, range.offset, range.material },
					{ static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32), index, 0 });
			if (range.buffers->trails.get())
			{
				const auto trailAddress = range.buffers->trails.get()->GetGPUVirtualAddress();
				native.SetComputeRootShaderResourceView(7, trailAddress);
				dispatch({ 4, m_visibleGpuEmitters[index].get().settings.maxParticles * GPU_TRAIL_POINTS,
					range.trailOffset, range.trailMaterial },
					{ static_cast<std::uint32_t>(trailAddress), static_cast<std::uint32_t>(trailAddress >> 32),
						range.trailStyle, 0 });
			}
		}
		if (capacity > count)
			dispatch({ 3, capacity - count, count, 0 });
		orderCommandWrites();
		for (std::uint32_t span = 2; span <= capacity; span *= 2)
			for (std::uint32_t stride = span / 2; stride != 0; stride /= 2)
			{
				dispatch({ 1, capacity, stride, span });
				orderCommandWrites();
			}
		const std::array<std::uint32_t, 8> countParameters{ 2, capacity };
		native.SetComputeRoot32BitConstants(0, 8, countParameters.data(), 0);
		native.Dispatch(1, 1, 1);
		if (!frame.commands.transition(list, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)
			|| !frame.count.transition(list, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT))
			return false;

		const std::size_t pipeline = format == DXGI_FORMAT_R8G8B8A8_UNORM ? 0 : 1;
		if (!m_sortedPipelines[pipeline].bind(list))
			return false;
		native.SetGraphicsRoot32BitConstants(0, 16, &viewProjection._11, 0);
		native.SetGraphicsRootConstantBufferView(1, uploadAddress);
		native.SetGraphicsRoot32BitConstants(2, 16, camera.data(), 0);
		native.SetGraphicsRootShaderResourceView(5, uploadAddress + materialsOffset);
		native.SetGraphicsRootShaderResourceView(6, emitterBytes.empty() ? uploadAddress : uploadAddress + emittersOffset);
		native.SetGraphicsRootShaderResourceView(7, frameBytes.empty() ? uploadAddress : uploadAddress + framesOffset);
		native.SetGraphicsRoot32BitConstant(8, pipeline == 0 ? 1u : 0u, 0);
		const std::array appearanceConstants{ 0u, m_particleSamplerIndex, white, depth,
			white, white, white, scene };
		native.SetGraphicsRoot32BitConstants(10, static_cast<UINT>(appearanceConstants.size()),
			appearanceConstants.data(), 0);
		native.SetGraphicsRootShaderResourceView(11, trailStyleBytes.empty() ? uploadAddress : uploadAddress + trailStylesOffset);
		native.SetGraphicsRootShaderResourceView(12, trailKeyBytes.empty() ? uploadAddress : uploadAddress + trailKeysOffset);
		native.ExecuteIndirect(m_sortedSignatures[pipeline].Get(), capacity, frame.commands.get(), 0, frame.count.get(), 0);
		m_frameUsesSort[frameIndex] = true;
		m_batches.clear();
		++m_gpuEmitterDrawCount;
		return true;
	}

	bool ParticleRenderer::updateGpuCurves(GpuEmitterState& state, const ParticleGpuEmitterSubmission& emitter, const bool reset)
	{
		const auto& settings = emitter.settings;
		bool repack = reset;
		if (repack)
		{
			state.curveVersions.clear();
			state.birthCurveVersion = 0;
		}
		else
		{
			for (auto& version : state.curveVersions)
			{
				if (version.remainingLifetime <= 0.0)
				{
					if (!version.words.empty())
					{
						version.words.clear();
						version.maximumLifetime = 0.0f;
						repack = true;
					}
					continue;
				}
				// GPU particle ages are floats; account for the maximum rounding loss per update.
				const double rounding = static_cast<double>(version.maximumLifetime)
					* (static_cast<double>(std::numeric_limits<float>::epsilon()) * 0.5);
				const double advance = std::max(0.0, static_cast<double>(emitter.deltaTime) - rounding);
				version.remainingLifetime -= advance;
			}
		}
		state.birthCurveVersion = 0;
		if (emitter.emission.maySpawn(settings) || emitter.motion.distance > 0.0f)
		{
			if (settings.curveVariants.size() >= GPU_CURVE_SETS)
				return false;
			auto& words = m_curveBirthScratch;
			words.assign(GPU_CURVE_SETS * GPU_CURVE_SET_WORDS, 0);
			const auto packSet = [&](const ParticleLifetimeCurves& curves, const std::size_t set)
				{
					std::size_t descriptor = set * GPU_CURVE_SET_WORDS;
					words[descriptor++] = curves.smooth ? 1u : 0u;
					const auto packTrack = [&](const auto& keys)
						{
							if (keys.size() > GPU_CURVE_TRACK_KEYS)
								return false;
							const auto track = descriptor++;
							if (keys.empty())
								return true;
							words[track] = (static_cast<std::uint32_t>(words.size()) << 8)
								| static_cast<std::uint32_t>(keys.size());
							for (const auto& key : keys)
							{
								words.push_back(std::bit_cast<std::uint32_t>(key.time));
								using Value = std::remove_cvref_t<decltype(key.value)>;
								if constexpr (std::is_same_v<Value, float>)
									words.insert(words.end(), { std::bit_cast<std::uint32_t>(key.value), 0, 0, 0 });
								else
								{
									words.push_back(std::bit_cast<std::uint32_t>(key.value.x));
									words.push_back(std::bit_cast<std::uint32_t>(key.value.y));
									words.push_back(std::bit_cast<std::uint32_t>(key.value.z));
									if constexpr (std::is_same_v<Value, Vector4>)
										words.push_back(std::bit_cast<std::uint32_t>(key.value.w));
									else
										words.push_back(0);
								}
							}
							return true;
						};
					return packTrack(curves.color) && packTrack(curves.size) && packTrack(curves.width)
						&& packTrack(curves.height) && packTrack(curves.speed) && packTrack(curves.angularSpeed)
						&& packTrack(curves.acceleration) && packTrack(curves.velocity)
						&& packTrack(curves.gravity) && packTrack(curves.drag);
				};
			if (!packSet(settings.curves, 0))
				return false;
			for (std::size_t i = 0; i < settings.curveVariants.size(); ++i)
				if (!packSet(settings.curveVariants[i], i + 1))
					return false;

			const bool hasKeys = words.size() > GPU_CURVE_SETS * GPU_CURVE_SET_WORDS;
			if (hasKeys)
			{
				auto version = std::find_if(state.curveVersions.begin(), state.curveVersions.end(),
					[&words](const auto& candidate) { return !candidate.words.empty() && candidate.words == words; });
				if (version == state.curveVersions.end())
				{
					version = std::find_if(state.curveVersions.begin(), state.curveVersions.end(),
						[](const auto& candidate) { return candidate.words.empty(); });
					if (version == state.curveVersions.end())
					{
						state.curveVersions.emplace_back();
						version = std::prev(state.curveVersions.end());
					}
					version->words.assign(words.begin(), words.end());
					version->maximumLifetime = 0.0f;
					repack = true;
				}
				state.birthCurveVersion = 1u + static_cast<std::uint32_t>(version - state.curveVersions.begin());
				const float lifetimeBound = std::nextafter(settings.lifetimeMax,
					(std::numeric_limits<float>::infinity)());
				version->remainingLifetime = std::max(version->remainingLifetime, static_cast<double>(lifetimeBound));
				version->maximumLifetime = std::max(version->maximumLifetime, lifetimeBound);
			}
		}
		if (repack)
		{
			auto& packed = state.packedCurves;
			packed.assign(state.curveVersions.size(), 0);
			for (std::size_t i = 0; i < state.curveVersions.size(); ++i)
			{
				auto& version = state.curveVersions[i];
				if (version.words.empty())
					continue;
				constexpr auto maxWords = (std::numeric_limits<std::uint32_t>::max)() / sizeof(std::uint32_t);
				if (packed.size() > maxWords || version.words.size() > maxWords - packed.size())
				{
					LOG_ERROR("[ParticleEffect] GPU lifetime curve input exceeds the shader address range.");
					return false;
				}
				packed[i] = static_cast<std::uint32_t>(packed.size());
				packed.insert(packed.end(), version.words.begin(), version.words.end());
			}
		}
		return true;
	}

	bool ParticleRenderer::updateGpuTrailStyles(GpuEmitterState& state,
		const ParticleGpuEmitterSubmission& emitter, const bool reset)
	{
		if (reset)
			state.trailVersions.clear();
		else
			for (auto& version : state.trailVersions)
			{
				if (!version.inUse)
					continue;
				if (version.remainingLifetime <= 0.0)
				{
					version = {};
					continue;
				}
				const double rounding = static_cast<double>(version.maximumLifetime)
					* (static_cast<double>(std::numeric_limits<float>::epsilon()) * 0.5);
				version.remainingLifetime -= std::max(0.0, static_cast<double>(emitter.deltaTime) - rounding);
			}
		state.birthTrailVersion = 0;
		const auto& appearance = emitter.settings.trailAppearance;
		if (!emitter.settings.trailEnabled || ParticleBandAppearanceData::isDefault(appearance)
			|| (!emitter.emission.maySpawn(emitter.settings) && emitter.motion.distance <= 0.0f))
			return true;
		const auto sameAppearance = [&](const GpuEmitterState::TrailVersion& candidate)
			{
				const auto& other = candidate.appearance;
				return candidate.inUse && appearance.texturePath == other.texturePath
					&& appearance.uvScroll.x == other.uvScroll.x && appearance.uvScroll.y == other.uvScroll.y
					&& appearance.width.size() == other.width.size() && appearance.color.size() == other.color.size()
					&& std::equal(appearance.width.begin(), appearance.width.end(), other.width.begin(),
						[](const auto& a, const auto& b) { return a.time == b.time && a.value == b.value; })
					&& std::equal(appearance.color.begin(), appearance.color.end(), other.color.begin(),
						[](const auto& a, const auto& b)
						{
							return a.time == b.time && a.value.x == b.value.x && a.value.y == b.value.y
								&& a.value.z == b.value.z && a.value.w == b.value.w;
						});
			};
		auto version = std::find_if(state.trailVersions.begin(), state.trailVersions.end(), sameAppearance);
		if (version == state.trailVersions.end())
		{
			version = std::find_if(state.trailVersions.begin(), state.trailVersions.end(),
				[](const auto& candidate) { return !candidate.inUse; });
			if (version == state.trailVersions.end())
			{
				state.trailVersions.emplace_back();
				version = std::prev(state.trailVersions.end());
			}
			version->appearance = appearance;
			version->inUse = true;
		}
		state.birthTrailVersion = 1u + static_cast<std::uint32_t>(version - state.trailVersions.begin());
		const float lifetime = std::nextafter(emitter.settings.lifetimeMax + emitter.settings.trailLifetime,
			(std::numeric_limits<float>::infinity)());
		version->remainingLifetime = std::max(version->remainingLifetime, static_cast<double>(lifetime));
		version->maximumLifetime = std::max(version->maximumLifetime, lifetime);
		return true;
	}

	bool ParticleRenderer::prepareGpuCurves(const std::uint32_t frameIndex)
	{
		auto& upload = m_gpuCurveSettings[frameIndex];
		// Keep a fence-protected copy per frame so edits never overwrite inputs of an in-flight dispatch.
		std::uint64_t bytes = 16; // Valid binding for emitters with no curve data.
		try
		{
			m_curveSnapshots.clear();
			m_curveSnapshotWords.clear();
			for (const auto& batch : m_gpuEmitterBatches)
			{
				auto& state = *m_gpuEmitterStates.at(batch.updates.front().id);
				auto limit = state.particleLimit;
				bool needsClear = state.needsClear;
				for (const auto& emitter : batch.updates)
				{
					if (limit != emitter.settings.maxParticles)
					{
						limit = emitter.settings.maxParticles;
						needsClear = true;
					}
					if (!updateGpuCurves(state, emitter, needsClear || emitter.clear)
						|| !updateGpuTrailStyles(state, emitter, needsClear || emitter.clear))
					{
						LOG_ERROR("[ParticleEffect] GPU lifetime curves exceeded the supported key or set limit.");
						return false;
					}
					needsClear = false;
					const auto baseSize = (state.packedCurves.size()
						+ emitter.settings.emissionRateKeys.size() * GPU_RATE_KEY_WORDS
						+ emitter.settings.bursts.size() * GPU_BURST_WORDS) * sizeof(std::uint32_t);
					const auto poseSize = emitter.emissionPose
						? sizeof(emitter.emissionPose->constants.boneMatrices) : 0;
					const auto size = baseSize + poseSize;
					if (size > (std::numeric_limits<std::uint32_t>::max)())
					{
						LOG_ERROR("[ParticleEffect] GPU particle input exceeds the shader address range.");
						return false;
					}
					const auto firstWord = m_curveSnapshotWords.size();
					m_curveSnapshotWords.insert(m_curveSnapshotWords.end(),
						state.packedCurves.begin(), state.packedCurves.end());
					m_curveSnapshots.push_back({ firstWord, state.packedCurves.size(),
						size == 0 ? 0 : bytes, state.birthCurveVersion, static_cast<std::uint32_t>(baseSize),
						state.birthTrailVersion });
					bytes += (size + 15) & ~std::uint64_t{ 15 };
				}
			}
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to stage GPU lifetime curve versions.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] GPU lifetime curve staging exceeded capacity.");
			return false;
		}
		if (upload.getSize() < bytes && (!upload.finalize()
			|| !upload.initialize(*m_device->get(), *m_fence, std::bit_ceil(bytes))))
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate GPU lifetime curve input.");
			return false;
		}
		std::size_t snapshotIndex = 0;
		for (const auto& batch : m_gpuEmitterBatches)
		for (const auto& emitter : batch.updates)
		{
			const auto& snapshot = m_curveSnapshots[snapshotIndex++];
			const auto packed = std::span(m_curveSnapshotWords).subspan(snapshot.firstWord, snapshot.wordCount);
			auto offset = snapshot.offset;
			if (!packed.empty() && !upload.write(std::as_bytes(std::span(packed)), offset))
				return false;
			offset += packed.size() * sizeof(std::uint32_t);
			std::array<std::uint32_t, 32 * (GPU_RATE_KEY_WORDS + GPU_BURST_WORDS)> emissionWords;
			std::size_t count = 0;
			for (const auto& key : emitter.settings.emissionRateKeys)
			{
				emissionWords[count++] = std::bit_cast<std::uint32_t>(key.time);
				emissionWords[count++] = std::bit_cast<std::uint32_t>(key.value);
			}
			for (const auto& burst : emitter.settings.bursts)
			{
				emissionWords[count++] = std::bit_cast<std::uint32_t>(burst.time);
				emissionWords[count++] = std::bit_cast<std::uint32_t>(burst.repeatInterval);
				emissionWords[count++] = std::bit_cast<std::uint32_t>(burst.probability);
				emissionWords[count++] = burst.repeatCount;
				emissionWords[count++] = burst.randomCount ? burst.countMin : burst.count;
				emissionWords[count++] = burst.randomCount ? burst.countMax : burst.count;
			}
			if (count != 0 && !upload.write(std::as_bytes(std::span(emissionWords).first(count)), offset))
				return false;
			offset += count * sizeof(std::uint32_t);
			if (emitter.emissionPose && !upload.write(
				std::as_bytes(std::span(emitter.emissionPose->constants.boneMatrices)), offset))
				return false;
		}
		return true;
	}

	bool ParticleRenderer::ensureGpuEmitterBuffers(GpuEmitterState& state, const std::uint32_t requestedCapacity,
		const std::uint32_t frameIndex)
	{
		if (requestedCapacity == 0 || requestedCapacity > MAX_GPU_PARTICLES)
		{
			LOG_ERROR("[ParticleEffect] Invalid GPU emitter buffer capacity {}.", requestedCapacity);
			return false;
		}
		if (state.buffers && requestedCapacity <= state.capacity)
			return true;
		if (m_device == nullptr || m_device->get() == nullptr)
		{
			LOG_ERROR("[ParticleEffect] Cannot allocate GPU particle state before device initialization.");
			return false;
		}

		const std::uint32_t capacity = state.capacity == 0 ? requestedCapacity
			: std::max(requestedCapacity, std::min(state.capacity * 2, MAX_GPU_PARTICLES));
		D3D12_RESOURCE_DESC description{};
		description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		description.Width = static_cast<std::uint64_t>(capacity) * sizeof(GpuParticleState);
		description.Height = 1;
		description.DepthOrArraySize = 1;
		description.MipLevels = 1;
		description.SampleDesc = { 1, 0 };
		description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		std::unique_ptr<GpuEmitterBuffers> replacement;
		try
		{
			replacement = std::make_unique<GpuEmitterBuffers>();
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate GPU particle buffer wrappers.");
			return false;
		}
		if (!replacement->particles.initialize(*m_device->get(), { .description = description }))
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate the GPU particle state buffer.");
			return false;
		}
		description.Width = sizeof(D3D12_DRAW_ARGUMENTS) + static_cast<std::uint64_t>(capacity) * sizeof(std::uint32_t);
		if (!replacement->drawData.initialize(*m_device->get(), { .description = description }))
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate the GPU particle indirect draw data buffer.");
			return false;
		}
		description.Width = GPU_SCHEDULER_WORDS * sizeof(std::uint32_t);
		if (!state.scheduler.get() && !state.scheduler.initialize(*m_device->get(), { .description = description }))
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate the GPU emission scheduler.");
			return false;
		}
		if (state.buffers)
		{
			try
			{
				m_frameRetiredGpuBuffers[frameIndex].reserve(m_frameRetiredGpuBuffers[frameIndex].size() + 1);
				m_frameRetiredGpuBuffers[frameIndex].push_back({ std::move(state.buffers), state.lastFenceValue });
			}
			catch (const std::bad_alloc&)
			{
				LOG_ERROR("[ParticleEffect] Failed to retain GPU particle buffers during resize.");
				return false;
			}
			catch (const std::length_error&)
			{
				LOG_ERROR("[ParticleEffect] Retired GPU particle buffer list exceeds capacity.");
				return false;
			}
		}
		state.buffers = std::move(replacement);
		state.capacity = capacity;
		state.needsCompaction = true;
		return true;
	}

	bool ParticleRenderer::ensureGpuTrailBuffer(GpuEmitterState& state)
	{
		auto& trails = state.buffers->trails;
		if (trails.get())
			return true;
		auto description = state.buffers->particles.getDescription();
		description.Width = static_cast<std::uint64_t>(state.capacity) * (GPU_TRAIL_STRIDE + sizeof(std::uint32_t))
			+ 2 * sizeof(std::uint32_t);
		if (!trails.initialize(*m_device->get(), { .description = description }))
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate GPU trail history.");
			return false;
		}
		state.needsTrailClear = true;
		return true;
	}

	bool ParticleRenderer::resolveTexture(const std::filesystem::path& path, const TextureColorSpace colorSpace,
		std::uint32_t& texture, std::uint32_t* const width, std::uint32_t* const height)
	{
		if (path.empty())
			return true;
		const bool srgb = colorSpace == TextureColorSpace::SRGB;
		const auto kind = srgb ? ParticleResourceKind::ColorTexture : ParticleResourceKind::LinearTexture;
		auto& failures = m_failedTextures[srgb ? 0 : 1];
		auto& cache = srgb ? m_textureCache : m_linearTextureCache;
		const auto failed = failures.find(path);
		if (failed != failures.end() && m_frameNumber - failed->second < 120)
		{
			ParticleRenderSubmissionQueue::instance().setResourceFailed(path, kind, true);
			return false;
		}
		const auto cacheEntry = cache.find(path);
		TextureHandle handle = cacheEntry == cache.end() ? TextureHandle{} : cacheEntry->second;
		auto& manager = TextureManager::instance();
		if (!manager.get(handle))
		{
			TextureLoadDesc description;
			description.colorSpace = colorSpace;
			description.generateMips = false;
			handle = manager.load(path, description);
		}
		const Texture* const loaded = manager.get(handle);
		const TextureResourceInfo* const info = loaded ? loaded->getResourceInfo() : nullptr;
		if (info == nullptr || info->srvIndex >= manager.getDescriptorHeap().getCapacity()
			|| info->type != TextureType::Texture2D || info->width == 0 || info->height == 0)
		{
			LOG_ERROR("[ParticleEffect] Particle texture could not be loaded as a 2D texture: {}",
				String::fromWide(path.c_str()).c_str());
			failures[path] = m_frameNumber;
			ParticleRenderSubmissionQueue::instance().setResourceFailed(path, kind, true);
			return false;
		}
		texture = info->srvIndex;
		if (width) *width = info->width;
		if (height) *height = info->height;
		cache[path] = handle;
		failures.erase(path);
		ParticleRenderSubmissionQueue::instance().setResourceFailed(path, kind, false);
		return true;
	}

	bool ParticleRenderer::collectEmissionErrors(const std::uint32_t frameIndex)
	{
		auto& frame = m_emissionAreas[frameIndex];
		if (frame.fenceValue == 0 || !m_fence->isComplete(frame.fenceValue))
			return true;
		try
		{
			std::vector<GpuEmissionValidation> areas(frame.emitters.size());
			if (!areas.empty() && !frame.readback.read(std::as_writable_bytes(std::span(areas))))
			{
				LOG_ERROR("[ParticleEffect] Failed to read GPU emission surface validation.");
				return false;
			}
			std::unordered_set<std::uint64_t> reported;
			for (std::size_t i = 0; i < areas.size(); ++i)
				if ((areas[i].invalidPosition != 0 || !std::isfinite(areas[i].totalArea)
					|| areas[i].totalArea <= 0.0f) && reported.insert(frame.emitters[i]).second)
					LOG_ERROR("[ParticleEffect] Emitter {} has invalid or degenerate emission geometry.", frame.emitters[i]);
			frame.emitters.clear();
			frame.fenceValue = 0;
			return true;
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to inspect GPU emission surface validation.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] GPU emission validation exceeds container capacity.");
			return false;
		}
	}

	bool ParticleRenderer::prepareEmissionMeshes(const std::uint32_t frameIndex)
	{
		auto& frame = m_emissionAreas[frameIndex];
		if (frame.fenceValue != 0 && !m_fence->isComplete(frame.fenceValue))
		{
			LOG_ERROR("[ParticleEffect] Emission area buffer is still in use.");
			return false;
		}
		if (!collectEmissionErrors(frameIndex))
			return false;
		frame.emitters.clear();
		for (auto entry = m_emissionMeshes.begin(); entry != m_emissionMeshes.end();)
		{
			const auto& mesh = *entry;
			if (mesh->source.use_count() == 1
				&& (mesh->lastFenceValue == 0 || m_fence->isComplete(mesh->lastFenceValue)))
			{
				if (!mesh->geometry->finalize() || !m_descriptorHeaps->resourceHeap().release(mesh->srv->cpu.index))
				{
					LOG_ERROR("[ParticleEffect] Failed to release unused emission geometry.");
					return false;
				}
				entry = m_emissionMeshes.erase(entry);
			}
			else
				++entry;
		}
		std::uint32_t maxLeaves = 0;
		std::size_t validationCount = 0;
		try
		{
			m_emissionInputs.clear();
			for (const auto& batch : m_gpuEmitterBatches)
			for (const auto& emitter : batch.updates)
			{
				const auto shape = emitter.settings.shape;
				const bool meshShape = shape == ParticleEmissionShape::MeshSurface
					|| shape == ParticleEmissionShape::MeshVertex
					|| shape == ParticleEmissionShape::SkinnedSurface
					|| shape == ParticleEmissionShape::SkinnedVertex;
				const bool spawning = emitter.emission.maySpawn(emitter.settings) || emitter.motion.distance > 0.0f;
				if (!meshShape || !spawning)
				{
					m_emissionInputs.push_back(nullptr);
					continue;
				}
				const bool skinned = shape == ParticleEmissionShape::SkinnedSurface
					|| shape == ParticleEmissionShape::SkinnedVertex;
				auto* const geometry = resolveEmissionMesh(emitter.emissionModel);
				if (!geometry)
				{
					if (!skinned)
						ParticleRenderSubmissionQueue::instance().setResourceFailed(
							emitter.settings.emissionMeshPath, ParticleResourceKind::EmissionMesh, true);
					return false;
				}
				if (skinned)
				{
					const auto& pose = emitter.emissionPose;
					if (!pose || pose->skeletonGuid != geometry->source->skeletonAssetGuid
						|| pose->jointCount == 0 || pose->jointCount > MAX_SKINNING_BONES
						|| (geometry->hasWeights && geometry->maxBoneIndex >= pose->jointCount)
						|| !std::all_of(pose->constants.boneMatrices.begin(), pose->constants.boneMatrices.end(),
							[](const Matrix& matrix) { return isFinite(matrix); }))
					{
						LOG_ERROR("[ParticleEffect] Invalid skinning palette for the emission model.");
						return false;
					}
				}
				if (shape == ParticleEmissionShape::MeshSurface || shape == ParticleEmissionShape::SkinnedSurface)
				{
					if (geometry->triangleCount == 0)
					{
						if (!skinned && !emitter.settings.emissionMeshPath.empty())
							ParticleRenderSubmissionQueue::instance().setResourceFailed(
								emitter.settings.emissionMeshPath, ParticleResourceKind::EmissionMesh, true);
						LOG_ERROR("[ParticleEffect] Emission model has no triangles.");
						return false;
					}
					maxLeaves = std::max(maxLeaves, std::bit_ceil(geometry->triangleCount));
				}
				else
					maxLeaves = std::max(maxLeaves, 1u);
				if (!skinned && !emitter.settings.emissionMeshPath.empty())
					ParticleRenderSubmissionQueue::instance().setResourceFailed(
						emitter.settings.emissionMeshPath, ParticleResourceKind::EmissionMesh, false);
				++validationCount;
				m_emissionInputs.push_back(geometry);
			}
			frame.emitters.reserve(validationCount);
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to prepare GPU emission models.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] GPU emission model staging exceeds container capacity.");
			return false;
		}
		if (maxLeaves == 0)
			return true;
		if (!frame.uav)
		{
			frame.uav = m_descriptorHeaps->resourceHeap().allocate();
			if (!frame.uav || !frame.uav->gpu)
			{
				if (frame.uav)
				{
					if (!m_descriptorHeaps->resourceHeap().release(frame.uav->cpu.index))
						LOG_ERROR("[ParticleEffect] Failed to release an invalid emission area descriptor.");
					frame.uav.reset();
				}
				LOG_ERROR("[ParticleEffect] Failed to allocate emission area descriptor.");
				return false;
			}
		}
		if (frame.capacity < maxLeaves)
		{
			frame.tree.finalize();
			frame.capacity = 0;
			D3D12_RESOURCE_DESC description{};
			description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			description.Width = static_cast<std::uint64_t>(maxLeaves) * 2 * sizeof(float);
			description.Height = 1;
			description.DepthOrArraySize = description.MipLevels = 1;
			description.SampleDesc.Count = 1;
			description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			if (!frame.tree.initialize(*m_device->get(), { .description = description }))
			{
				LOG_ERROR("[ParticleEffect] Failed to allocate GPU emission area tree.");
				return false;
			}
			D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_TYPELESS;
			view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			view.Buffer.NumElements = maxLeaves * 2;
			view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
			m_device->get()->CreateUnorderedAccessView(frame.tree.get(), nullptr, &view, frame.uav->cpu.native);
			frame.capacity = maxLeaves;
		}
		const auto readbackBytes = static_cast<std::uint64_t>(validationCount) * sizeof(GpuEmissionValidation);
		if (frame.readback.getSize() < readbackBytes
			&& (!frame.readback.finalize() || !frame.readback.initialize(*m_device->get(), *m_fence, readbackBytes)))
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate emission validation readback.");
			return false;
		}
		return true;
	}

	ParticleRenderer::EmissionMesh* ParticleRenderer::resolveEmissionMesh(
		std::shared_ptr<const ModelResource> model)
	{
		if (!model || !m_device || !m_device->get() || !m_fence || !m_descriptorHeaps)
		{
			LOG_ERROR("[ParticleEffect] Emission model or GPU device is unavailable.");
			return nullptr;
		}
		for (const auto& entry : m_emissionMeshes)
			if (entry->source == model)
				return entry.get();

		try
		{
			std::vector<Matrix> nodeTransforms(model->nodes.size(), Matrix::Identity);
			for (std::size_t i = 0; i < model->nodes.size(); ++i)
			{
				const auto& node = model->nodes[i];
				if (node.parentIndex >= 0 && static_cast<std::size_t>(node.parentIndex) >= i)
				{
					LOG_ERROR("[ParticleEffect] Emission model has an invalid node hierarchy.");
					return nullptr;
				}
				nodeTransforms[i] = node.localTransform;
				if (node.parentIndex >= 0)
					nodeTransforms[i] *= nodeTransforms[static_cast<std::size_t>(node.parentIndex)];
				if (!isFinite(nodeTransforms[i]))
				{
					LOG_ERROR("[ParticleEffect] Emission model has a non-finite node transform.");
					return nullptr;
				}
			}
			std::vector<GpuEmissionVertex> vertices;
			std::vector<std::uint32_t> indices;
			std::vector<Matrix> transforms;
			auto result = std::make_unique<EmissionMesh>();
			result->source = std::move(model);
			if (result->source->meshes.size() > MAX_RENDER_VERTICES)
			{
				LOG_ERROR("[ParticleEffect] Emission model exceeds the mesh limit.");
				return nullptr;
			}
			for (std::size_t meshIndex = 0; meshIndex < result->source->meshes.size(); ++meshIndex)
			{
				const auto& mesh = result->source->meshes[meshIndex];
				if (mesh.vertices.size() > MAX_RENDER_VERTICES - vertices.size())
				{
					LOG_ERROR("[ParticleEffect] Emission model exceeds the vertex limit.");
					return nullptr;
				}
				const auto baseVertex = static_cast<std::uint32_t>(vertices.size());
				Matrix transform = Matrix::Identity;
				if (!mesh.verticesInModelSpace)
					for (std::size_t i = 0; i < result->source->nodes.size(); ++i)
						if (std::find(result->source->nodes[i].meshIndices.begin(),
							result->source->nodes[i].meshIndices.end(), meshIndex)
							!= result->source->nodes[i].meshIndices.end())
						{
							transform = nodeTransforms[i];
							break;
						}
				const auto matrixIndex = static_cast<std::uint32_t>(transforms.size());
				transforms.push_back(transform);
				for (const auto& vertex : mesh.vertices)
				{
					const auto& weights = vertex.boneWeights;
					if (!isFinite(vertex.position) || !isFinite(weights)
						|| weights.x < 0.0f || weights.y < 0.0f || weights.z < 0.0f || weights.w < 0.0f
						|| !std::isfinite(weights.x + weights.y + weights.z + weights.w))
					{
						LOG_ERROR("[ParticleEffect] Emission model contains invalid vertex data.");
						return nullptr;
					}
					const std::array<float, 4> components{ weights.x, weights.y, weights.z, weights.w };
					const bool usesWeights = weights.x + weights.y + weights.z + weights.w > 0.00001f;
					std::array<std::uint32_t, 4> bones{};
					for (std::size_t i = 0; i < bones.size(); ++i)
					{
						bones[i] = vertex.boneIndices[i];
						if (usesWeights && components[i] > 0.0f)
						{
							result->hasWeights = true;
							result->maxBoneIndex = std::max(result->maxBoneIndex, bones[i]);
						}
					}
					vertices.push_back({ vertex.position, matrixIndex, bones, weights });
				}
				const auto appendRange = [&](const std::size_t start, const std::size_t count)
					{
						if (count % 3 != 0 || start > mesh.indices.size() || count > mesh.indices.size() - start
							|| count > MAX_RENDER_VERTICES * 3 - indices.size())
							return false;
						for (std::size_t i = start; i < start + count; ++i)
						{
							if (mesh.indices[i] >= mesh.vertices.size())
								return false;
							indices.push_back(baseVertex + mesh.indices[i]);
						}
						return true;
					};
				if (mesh.subMeshes.empty())
				{
					if (!appendRange(0, mesh.indices.size()))
					{
						LOG_ERROR("[ParticleEffect] Emission model contains invalid triangle indices.");
						return nullptr;
					}
				}
				else
					for (const auto& subMesh : mesh.subMeshes)
						if (!appendRange(subMesh.indexStart, subMesh.indexCount))
						{
							LOG_ERROR("[ParticleEffect] Emission model contains an invalid submesh.");
							return nullptr;
						}
			}
			if (vertices.empty())
			{
				LOG_ERROR("[ParticleEffect] Emission model has no vertices.");
				return nullptr;
			}
			const auto vertexBytes = std::as_bytes(std::span<const GpuEmissionVertex>(vertices));
			const auto indexBytes = std::as_bytes(std::span<const std::uint32_t>(indices));
			const auto matrixBytes = std::as_bytes(std::span<const Matrix>(transforms));
			const auto matrixOffset = vertexBytes.size() + indexBytes.size();
			const auto totalBytes = matrixOffset + matrixBytes.size();
			if (totalBytes > (std::numeric_limits<std::uint32_t>::max)())
			{
				LOG_ERROR("[ParticleEffect] Emission model exceeds the GPU address range.");
				return nullptr;
			}
			result->vertexCount = static_cast<std::uint32_t>(vertices.size());
			result->triangleCount = static_cast<std::uint32_t>(indices.size() / 3);
			result->matrixOffset = static_cast<std::uint32_t>(matrixOffset);
			result->geometry = std::make_unique<DX12UploadBuffer>();
			if (!result->geometry->initialize(*m_device->get(), *m_fence, totalBytes)
				|| !result->geometry->write(vertexBytes)
				|| (!indexBytes.empty() && !result->geometry->write(indexBytes, vertexBytes.size()))
				|| !result->geometry->write(matrixBytes, matrixOffset))
			{
				LOG_ERROR("[ParticleEffect] Failed to upload emission model geometry.");
				return nullptr;
			}
			m_emissionMeshes.reserve(m_emissionMeshes.size() + 1);
			result->srv = m_descriptorHeaps->resourceHeap().allocate();
			if (!result->srv || !result->srv->gpu)
			{
				if (result->srv)
					if (!m_descriptorHeaps->resourceHeap().release(result->srv->cpu.index))
						LOG_ERROR("[ParticleEffect] Failed to release an invalid emission geometry descriptor.");
				LOG_ERROR("[ParticleEffect] Failed to allocate emission geometry descriptor.");
				return nullptr;
			}
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_TYPELESS;
			view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Buffer.NumElements = static_cast<UINT>(totalBytes / sizeof(std::uint32_t));
			view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			m_device->get()->CreateShaderResourceView(result->geometry->get(), &view, result->srv->cpu.native);
			m_emissionMeshes.push_back(std::move(result));
			return m_emissionMeshes.back().get();
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate emission model geometry.");
			return nullptr;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] Emission model geometry exceeds container capacity.");
			return nullptr;
		}
	}

	const ParticleRenderer::MeshData* ParticleRenderer::resolveMesh(const std::filesystem::path& path)
	{
		auto& manager = ModelManager::instance();
		const auto cached = m_meshCache.find(path);
		if (cached != m_meshCache.end() && manager.get(cached->second.handle) == cached->second.source)
		{
			ParticleRenderSubmissionQueue::instance().setResourceFailed(path, ParticleResourceKind::Mesh, false);
			return &cached->second;
		}
		const auto failed = m_failedMeshes.find(path);
		if (failed != m_failedMeshes.end() && m_frameNumber - failed->second < 120)
		{
			ParticleRenderSubmissionQueue::instance().setResourceFailed(path, ParticleResourceKind::Mesh, true);
			return nullptr;
		}

		auto extension = path.extension().wstring();
		std::transform(extension.begin(), extension.end(), extension.begin(),
			[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
		const ModelHandle handle = extension == L".model" || extension == L".mdl"
			? manager.load(path) : ModelHandle{};
		const auto model = manager.get(handle);
		const auto fail = [&]()
			{
				LOG_ERROR("[ParticleEffect] Static particle mesh is invalid or unavailable: {}",
					String::fromWide(path.c_str()).c_str());
				m_failedMeshes[path] = m_frameNumber;
				ParticleRenderSubmissionQueue::instance().setResourceFailed(path, ParticleResourceKind::Mesh, true);
				return static_cast<const MeshData*>(nullptr);
			};
		if (!model)
			return fail();

		MeshData result;
		result.handle = handle;
		result.source = model;
		std::vector<Matrix> nodeTransforms(model->nodes.size(), Matrix::Identity);
		for (std::size_t index = 0; index < model->nodes.size(); ++index)
		{
			const auto& node = model->nodes[index];
			if (node.parentIndex >= 0 && static_cast<std::size_t>(node.parentIndex) >= index)
				return fail();
			nodeTransforms[index] = node.localTransform;
			if (node.parentIndex >= 0)
				nodeTransforms[index] *= nodeTransforms[static_cast<std::size_t>(node.parentIndex)];
			if (!isFinite(nodeTransforms[index]))
				return fail();
		}
		for (std::size_t meshIndex = 0; meshIndex < model->meshes.size(); ++meshIndex)
		{
			const auto& mesh = model->meshes[meshIndex];
			Matrix transform = Matrix::Identity;
			if (!mesh.verticesInModelSpace)
				for (std::size_t index = 0; index < model->nodes.size(); ++index)
					if (std::find(model->nodes[index].meshIndices.begin(), model->nodes[index].meshIndices.end(), meshIndex)
						!= model->nodes[index].meshIndices.end())
					{
						transform = nodeTransforms[index];
						break;
					}
			const auto appendRange = [&](const std::size_t start, const std::size_t count)
				{
					if (count == 0 || count % 3 != 0 || start > mesh.indices.size()
						|| count > mesh.indices.size() - start || count > MAX_RENDER_VERTICES - result.vertices.size())
						return false;
					for (std::size_t index = start; index < start + count; ++index)
					{
						if (mesh.indices[index] >= mesh.vertices.size())
							return false;
						const auto& vertex = mesh.vertices[mesh.indices[index]];
						if (vertex.boneWeights != Vector4::Zero || !isFinite(vertex.position)
							|| !std::isfinite(vertex.texCoord.x) || !std::isfinite(vertex.texCoord.y))
							return false;
						const Vector3 position = Vector3::Transform(vertex.position, transform);
						if (!isFinite(position))
							return false;
						result.vertices.push_back({ position, vertex.texCoord });
					}
					return true;
				};
			if (mesh.subMeshes.empty())
			{
				if (!appendRange(0, mesh.indices.size()))
					return fail();
			}
			else
				for (const auto& subMesh : mesh.subMeshes)
					if (!appendRange(subMesh.indexStart, subMesh.indexCount))
						return fail();
		}
		if (result.vertices.empty())
			return fail();
		if (m_device == nullptr || m_device->get() == nullptr || m_fence == nullptr
			|| result.vertices.size() > (std::numeric_limits<std::size_t>::max)() / sizeof(MeshVertex))
			return fail();
		result.vertexBuffer = std::make_unique<DX12UploadBuffer>();
		const auto vertexBytes = std::as_bytes(std::span<const MeshVertex>(result.vertices));
		if (!result.vertexBuffer->initialize(*m_device->get(), *m_fence, vertexBytes.size())
			|| !result.vertexBuffer->write(vertexBytes))
			return fail();
		auto [entry, inserted] = m_meshCache.insert_or_assign(path, std::move(result));
		static_cast<void>(inserted);
		m_failedMeshes.erase(path);
		ParticleRenderSubmissionQueue::instance().setResourceFailed(path, ParticleResourceKind::Mesh, false);
		return &entry->second;
	}

	bool ParticleRenderer::ensureSceneCopy(const std::uint32_t frameIndex, const DX12Resource& source)
	{
		if (frameIndex >= FRAME_COUNT || !m_device || !m_device->get() || !source.get())
		{
			LOG_ERROR("[ParticleEffect] Cannot create a scene copy without a valid device and source.");
			return false;
		}
		const auto& sourceDesc = source.getDescription();
		if (sourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
			|| sourceDesc.DepthOrArraySize != 1 || sourceDesc.MipLevels != 1
			|| sourceDesc.SampleDesc.Count != 1)
		{
			LOG_ERROR("[ParticleEffect] Unsupported scene color resource for refraction.");
			return false;
		}
		auto& copy = m_sceneCopies[frameIndex];
		const auto& existing = copy.getDescription();
		if (copy.get() && existing.Width == sourceDesc.Width && existing.Height == sourceDesc.Height
			&& existing.Format == sourceDesc.Format)
			return true;
		if (!m_sceneCopyViews[frameIndex])
			m_sceneCopyViews[frameIndex] = TextureManager::instance().getDescriptorHeap().allocate();
		if (!m_sceneCopyViews[frameIndex] || !m_sceneCopyViews[frameIndex]->gpu)
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate a scene copy SRV.");
			return false;
		}
		copy.finalize();
		auto description = sourceDesc;
		description.Flags = D3D12_RESOURCE_FLAG_NONE;
		const DX12ResourceConfig config{ .description = description,
			.initialState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		if (!copy.initialize(*m_device->get(), config))
		{
			LOG_ERROR("[ParticleEffect] Failed to allocate a scene copy.");
			return false;
		}
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = description.Format;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		m_device->get()->CreateShaderResourceView(copy.get(), &srv, m_sceneCopyViews[frameIndex]->cpu.native);
		return true;
	}

	bool ParticleRenderer::ensureQuadInstanceCapacity(
		const std::uint32_t frameIndex, const std::size_t instanceCount)
	{
		if (frameIndex >= FRAME_COUNT || instanceCount == 0 || instanceCount > MAX_QUAD_INSTANCES)
		{
			LOG_ERROR("[ParticleEffect] Invalid quad instance buffer size.");
			return false;
		}
		if (instanceCount <= m_quadInstanceCapacities[frameIndex])
			return true;
		if (m_device == nullptr || m_device->get() == nullptr || m_fence == nullptr)
			return false;

		const std::size_t capacity = std::min(MAX_QUAD_INSTANCES,
			std::max(std::size_t{ 1024 }, std::bit_ceil(instanceCount)));
		if (!m_quadInstanceBuffers[frameIndex].finalize())
			return false;
		m_quadInstanceCapacities[frameIndex] = 0;
		if (!m_quadInstanceBuffers[frameIndex].initialize(*m_device->get(), *m_fence, capacity * sizeof(QuadInstance)))
			return false;
		m_quadInstanceCapacities[frameIndex] = capacity;
		return true;
	}

}