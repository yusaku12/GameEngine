#include "Pch.h"
#include "Graphics\DirectX12\Pipeline\Pipeline.h"
#include "Graphics\DirectX12\Command\Command.h"
#include "Graphics\Shader\Shader.h"
#include "Core\Logging\Logger.h"

namespace Engine
{
	namespace
	{
		HRESULT serializeRootSignature(
			const std::span<const D3D12_ROOT_PARAMETER> sourceParameters,
			const std::span<const D3D12_STATIC_SAMPLER_DESC> staticSamplers,
			const D3D12_ROOT_SIGNATURE_FLAGS baseFlags,
			const bool enableDirectResourceHeapIndexing,
			const bool enableDirectSamplerHeapIndexing,
			Microsoft::WRL::ComPtr<ID3DBlob>& serialized,
			Microsoft::WRL::ComPtr<ID3DBlob>& errors)
		{
			std::vector<D3D12_ROOT_PARAMETER1> parameters(sourceParameters.size());
			for (std::size_t index = 0; index < sourceParameters.size(); ++index)
			{
				const D3D12_ROOT_PARAMETER& source = sourceParameters[index];
				D3D12_ROOT_PARAMETER1& destination = parameters[index];
				destination.ParameterType = source.ParameterType;
				destination.ShaderVisibility = source.ShaderVisibility;
				switch (source.ParameterType)
				{
				case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
					destination.Constants = source.Constants;
					break;
				case D3D12_ROOT_PARAMETER_TYPE_CBV:
				case D3D12_ROOT_PARAMETER_TYPE_SRV:
				case D3D12_ROOT_PARAMETER_TYPE_UAV:
					destination.Descriptor = {
						source.Descriptor.ShaderRegister,
						source.Descriptor.RegisterSpace,
						D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE,
					};
					break;
				default:
					LOG_ERROR("[DX12] 未対応の Root Parameter 種別です");
					return E_INVALIDARG;
				}
			}

			D3D12_ROOT_SIGNATURE_FLAGS flags = baseFlags;
			if (enableDirectResourceHeapIndexing)
				flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
					flags | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED);
			if (enableDirectSamplerHeapIndexing)
				flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
					flags | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);

			D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootSignatureDescription{};
			rootSignatureDescription.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
			rootSignatureDescription.Desc_1_1 = {
				static_cast<UINT>(parameters.size()),
				parameters.data(),
				static_cast<UINT>(staticSamplers.size()),
				staticSamplers.data(),
				flags,
			};
			return D3D12SerializeVersionedRootSignature(
				&rootSignatureDescription, &serialized, &errors);
		}
	}

	void DX12GraphicsPipeline::swap(DX12GraphicsPipeline& other) noexcept
	{
		m_rootSignature.Swap(other.m_rootSignature);
		m_pipelineState.Swap(other.m_pipelineState);
	}

	bool DX12GraphicsPipeline::initialize(ID3D12Device& device, const DX12GraphicsPipelineConfig& config)
	{
		if (m_pipelineState != nullptr || m_rootSignature != nullptr)
		{
			LOG_ERROR("[DX12] 初期化済みの Graphics Pipeline を再初期化しようとしました");
			return false;
		}

		constexpr std::size_t maxElementCount = (std::numeric_limits<UINT>::max)();
		if (config.rootParameters.size() > maxElementCount
			|| config.staticSamplers.size() > maxElementCount
			|| config.inputLayout.size() > maxElementCount)
		{
			LOG_ERROR("[DX12] Graphics Pipeline 設定の要素数がDirectX 12の上限を超えています");
			return false;
		}

		if (config.renderTargetFormats.size() > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)
		{
			LOG_ERROR("[DX12] Graphics Pipeline の Render Target 数がDirectX 12の上限を超えています");
			return false;
		}
		for (const DXGI_FORMAT format : config.renderTargetFormats)
		{
			if (format == DXGI_FORMAT_UNKNOWN)
			{
				LOG_ERROR("[DX12] Graphics Pipeline の MRT Format に UNKNOWN は指定できません");
				return false;
			}
		}
		const bool requiresPixelShader = !config.renderTargetFormats.empty()
			|| config.renderTargetFormat != DXGI_FORMAT_UNKNOWN;
		if (config.vertexShader == nullptr || !config.vertexShader->isCompiled()
			|| (requiresPixelShader && config.pixelShader == nullptr)
			|| (config.pixelShader != nullptr && !config.pixelShader->isCompiled()))
		{
			LOG_ERROR("[DX12] Graphics Pipeline にコンパイル済みの Vertex Shader と有効な Pixel Shader 設定が必要です");
			return false;
		}

		Microsoft::WRL::ComPtr<ID3DBlob> serializedRootSignature;
		Microsoft::WRL::ComPtr<ID3DBlob> rootSignatureErrors;
		HRESULT result = serializeRootSignature(
			config.rootParameters,
			config.staticSamplers,
			D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT,
			config.enableDirectResourceHeapIndexing,
			config.enableDirectSamplerHeapIndexing,
			serializedRootSignature,
			rootSignatureErrors);
		if (FAILED(result))
		{
			if (rootSignatureErrors != nullptr)
			{
				const std::string errorMessage(
					static_cast<const char*>(rootSignatureErrors->GetBufferPointer()),
					rootSignatureErrors->GetBufferSize());
				LOG_ERROR("[DX12] Root Signature のシリアライズに失敗しました: {}", errorMessage);
			}
			else
			{
				LOG_ERROR("[DX12] Root Signature のシリアライズに失敗しました (HRESULT: 0x{:08X})", static_cast<unsigned long>(result));
			}
			return false;
		}

		result = device.CreateRootSignature(
			0,
			serializedRootSignature->GetBufferPointer(),
			serializedRootSignature->GetBufferSize(),
			IID_PPV_ARGS(&m_rootSignature));
		if (FAILED(result))
		{
			LOG_ERROR("[DX12] Root Signature の作成に失敗しました (HRESULT: 0x{:08X})", static_cast<unsigned long>(result));
			finalize();
			return false;
		}

		D3D12_GRAPHICS_PIPELINE_STATE_DESC description{};
		description.pRootSignature = m_rootSignature.Get();
		description.VS = config.vertexShader->getBytecode();
		description.PS = config.pixelShader != nullptr ? config.pixelShader->getBytecode() : D3D12_SHADER_BYTECODE{};
		description.BlendState.AlphaToCoverageEnable = FALSE;
		description.BlendState.IndependentBlendEnable = FALSE;
		const D3D12_RENDER_TARGET_BLEND_DESC renderTargetBlend{
			.BlendEnable = config.enableAlphaBlend || config.enableAdditiveBlend,
			.LogicOpEnable = FALSE,
			.SrcBlend = (config.enableAlphaBlend || config.enableAdditiveBlend) ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_ONE,
			.DestBlend = config.enableAdditiveBlend ? D3D12_BLEND_ONE
				: (config.enableAlphaBlend ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ZERO),
			.BlendOp = D3D12_BLEND_OP_ADD,
			.SrcBlendAlpha = config.enableAdditiveBlend ? D3D12_BLEND_ZERO : D3D12_BLEND_ONE,
			.DestBlendAlpha = config.enableAdditiveBlend ? D3D12_BLEND_ONE : D3D12_BLEND_ZERO,
			.BlendOpAlpha = D3D12_BLEND_OP_ADD,
			.LogicOp = D3D12_LOGIC_OP_NOOP,
			.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL,
		};
		for (D3D12_RENDER_TARGET_BLEND_DESC& target : description.BlendState.RenderTarget)
			target = config.overrideBlend ? config.blendOverride : renderTargetBlend;

		description.SampleMask = UINT_MAX;
		description.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		description.RasterizerState.CullMode = config.cullMode;
		description.RasterizerState.FrontCounterClockwise = FALSE;
		description.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
		description.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
		description.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
		description.RasterizerState.DepthClipEnable = TRUE;
		description.RasterizerState.MultisampleEnable = FALSE;
		description.RasterizerState.AntialiasedLineEnable = FALSE;
		description.RasterizerState.ForcedSampleCount = 0;
		description.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
		description.DepthStencilState.DepthEnable = config.depthStencilFormat != DXGI_FORMAT_UNKNOWN;
		description.DepthStencilState.DepthWriteMask = config.enableDepthWrite
			? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
		description.DepthStencilState.DepthFunc = config.depthComparison;
		description.DepthStencilState.StencilEnable = FALSE;
		description.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
		description.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
		description.DepthStencilState.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
		description.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
		description.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
		description.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		description.DepthStencilState.BackFace = description.DepthStencilState.FrontFace;
		description.InputLayout = { config.inputLayout.data(), static_cast<UINT>(config.inputLayout.size()) };
		description.PrimitiveTopologyType = config.primitiveTopology;
		description.NumRenderTargets = static_cast<UINT>(config.renderTargetFormats.size());
		if (!config.renderTargetFormats.empty())
		{
			std::copy(config.renderTargetFormats.begin(), config.renderTargetFormats.end(),
				description.RTVFormats);
		}
		else if (config.renderTargetFormat != DXGI_FORMAT_UNKNOWN)
		{
			description.NumRenderTargets = 1;
			description.RTVFormats[0] = config.renderTargetFormat;
		}
		description.DSVFormat = config.depthStencilFormat;
		description.SampleDesc = { 1, 0 };

		result = device.CreateGraphicsPipelineState(&description, IID_PPV_ARGS(&m_pipelineState));
		if (FAILED(result))
		{
			LOG_ERROR("[DX12] Graphics PSO の作成に失敗しました (HRESULT: 0x{:08X})", static_cast<unsigned long>(result));
			finalize();
			return false;
		}

		return true;
	}

	void DX12GraphicsPipeline::finalize()
	{
		m_pipelineState.Reset();
		m_rootSignature.Reset();
	}

	bool DX12GraphicsPipeline::bind(DX12CommandList& commandList) const
	{
		ID3D12GraphicsCommandList* const nativeCommandList = commandList.getForRecording();
		if (nativeCommandList == nullptr || m_rootSignature == nullptr || m_pipelineState == nullptr)
		{
			LOG_ERROR("[DX12] 初期化済み Pipeline を記録中 Command List へ bind する必要があります");
			return false;
		}

		nativeCommandList->SetGraphicsRootSignature(m_rootSignature.Get());
		nativeCommandList->SetPipelineState(m_pipelineState.Get());
		return true;
	}

	bool DX12ComputePipeline::initialize(ID3D12Device& device, const DX12Shader& shader,
		const std::span<const D3D12_ROOT_PARAMETER> parameters,
		const std::span<const D3D12_STATIC_SAMPLER_DESC> staticSamplers,
		const bool enableDirectResourceHeapIndexing,
		const bool enableDirectSamplerHeapIndexing)
	{
		if (m_rootSignature != nullptr || m_pipelineState != nullptr || !shader.isCompiled()
			|| parameters.size() > (std::numeric_limits<UINT>::max)()
			|| staticSamplers.size() > (std::numeric_limits<UINT>::max)())
		{
			LOG_ERROR("[DX12] Invalid compute pipeline initialization.");
			return false;
		}
		Microsoft::WRL::ComPtr<ID3DBlob> serialized;
		Microsoft::WRL::ComPtr<ID3DBlob> errors;
		HRESULT result = serializeRootSignature(
			parameters, staticSamplers, D3D12_ROOT_SIGNATURE_FLAG_NONE,
			enableDirectResourceHeapIndexing, enableDirectSamplerHeapIndexing, serialized, errors);
		if (FAILED(result))
		{
			if (errors != nullptr)
				LOG_ERROR("[DX12] Compute root signature serialization failed: {}",
					std::string_view(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()));
			else
				LOG_ERROR("[DX12] Compute root signature serialization failed (HRESULT: 0x{:08X}).",
					static_cast<unsigned long>(result));
			return false;
		}
		Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
		result = device.CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
			IID_PPV_ARGS(&root));
		if (FAILED(result))
		{
			LOG_ERROR("[DX12] Compute root signature creation failed (HRESULT: 0x{:08X}).",
				static_cast<unsigned long>(result));
			return false;
		}
		D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDescription{};
		pipelineDescription.pRootSignature = root.Get();
		pipelineDescription.CS = shader.getBytecode();
		Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
		result = device.CreateComputePipelineState(&pipelineDescription, IID_PPV_ARGS(&pipeline));
		if (FAILED(result))
		{
			LOG_ERROR("[DX12] Compute pipeline creation failed (HRESULT: 0x{:08X}).",
				static_cast<unsigned long>(result));
			return false;
		}
		m_rootSignature = std::move(root);
		m_pipelineState = std::move(pipeline);
		return true;
	}

	void DX12ComputePipeline::finalize()
	{
		m_pipelineState.Reset();
		m_rootSignature.Reset();
	}

	bool DX12ComputePipeline::bind(DX12CommandList& commandList) const
	{
		ID3D12GraphicsCommandList* const native = commandList.getForRecording();
		if (native == nullptr || m_rootSignature == nullptr || m_pipelineState == nullptr)
		{
			LOG_ERROR("[DX12] Compute pipeline must be initialized and bound to a recording Command List.");
			return false;
		}
		native->SetComputeRootSignature(m_rootSignature.Get());
		native->SetPipelineState(m_pipelineState.Get());
		return true;
	}

	void DX12ComputePipeline::swap(DX12ComputePipeline& other) noexcept
	{
		m_rootSignature.Swap(other.m_rootSignature);
		m_pipelineState.Swap(other.m_pipelineState);
	}
} // namespace Engine