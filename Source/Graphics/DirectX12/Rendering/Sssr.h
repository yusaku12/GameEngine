#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "Core\CoreDefines.h"
#include "Core\Math\MathTypes.h"
#include "Graphics\DirectX12\Resource\Descriptor.h"
#include "Graphics\DirectX12\Resource\Resource.h"

namespace Engine
{
	class DX12ComputePipeline;
	/**
	 * @brief Current-frame inputs for FidelityFX SSSR.
	 * @details All resources must be in combined pixel/non-pixel shader-read state.
	 * The environment must be a prefiltered cubemap and must already include the desired rotation.
	 */
	struct SssrInputs
	{
		DX12Resource& color;
		DX12Resource& depth;
		DX12Resource& motionVectors;
		DX12Resource& normal;
		DX12Resource& material;
		ID3D12Resource& brdf;
		Matrix inverseViewProjection;
		Matrix projection;
		Matrix inverseProjection;
		Matrix view;
		Matrix inverseView;
		Matrix previousViewProjection;
		float environmentIntensity;
	};

	/**
	 * @brief Owns a FidelityFX SSSR context and its native-resolution output.
	 * @details The device and descriptor heaps must outlive this object.
	 * @thread_safety Not thread-safe. Use on the render thread.
	 */
	class Sssr
	{
	  public:
		/** @brief Minimum dimension for the SDK's seven-level depth hierarchy. */
		static constexpr std::uint32_t MIN_DIMENSION = 128;
		Sssr();
		~Sssr();
		GE_DISABLE_COPY_AND_MOVE(Sssr);

		/** @brief Creates a non-reversed-depth context. The GPU must be idle. */
		bool initialize(ID3D12Device& device, DX12ShaderVisibleDescriptorHeaps& descriptorHeaps,
						DX12DescriptorHeap& rtvHeap,
						std::uint32_t width, std::uint32_t height, ID3D12Resource& environment);
		/** @brief Releases resources after GPU completion. */
		bool finalize();
		/**
		 * @brief Clears the output and records one frame of reflections and denoising.
		 * @details The descriptor heap and pipeline must be rebound after dispatch.
		 */
		bool dispatch(DX12CommandList& commandList, const SssrInputs& inputs);
		/**
		 * @brief Prepares the cubemap with the same world-space rotation as the engine IBL.
		 * @param sourceDescriptorIndex Source cubemap's shared resource-heap descriptor index.
		 * @param rotation World-space rotation in radians.
		 */
		bool prepareEnvironment(DX12CommandList& commandList, const DX12ComputePipeline& pipeline,
								std::uint32_t sourceDescriptorIndex, float rotation);
		/** @brief Returns whether the context and output are ready. */
		bool isInitialized() const noexcept;
		/** @brief Returns the initialized render dimensions. */
		std::array<std::uint32_t, 2> size() const noexcept { return m_size; }
		/** @brief Returns the reflection output SRV while initialized. */
		const std::optional<DX12DescriptorAllocation>& shaderView() const noexcept { return m_shaderView; }
		/** @brief Returns the output texture for GPU readback or additional consumers. */
		DX12Resource& output() noexcept { return m_output; }
		/** @brief Returns the direct-lighting texture for the pre-reflection lighting pass. */
		DX12Resource& directLighting() noexcept { return m_directLighting; }
		/** @brief Returns the direct-lighting UAV. */
		const std::optional<DX12DescriptorAllocation>& directLightingUav() const noexcept { return m_directLightingUav; }

	  private:
		struct Implementation;
		std::unique_ptr<Implementation> m_implementation;
		DX12ShaderVisibleDescriptorHeaps* m_descriptorHeaps = nullptr;
		DX12DescriptorHeap* m_shaderHeap = nullptr;
		DX12DescriptorHeap* m_rtvHeap = nullptr;
		DX12Resource m_output;
		DX12Resource m_directLighting;
		DX12Resource m_environment;
		std::optional<DX12DescriptorAllocation> m_shaderView;
		std::optional<DX12DescriptorAllocation> m_renderTargetView;
		std::optional<DX12DescriptorAllocation> m_directLightingUav;
		std::optional<DX12DescriptorAllocation> m_environmentSampler;
		std::vector<DX12DescriptorAllocation> m_environmentUavs;
		std::array<std::uint32_t, 2> m_size{};
		float m_environmentRotation = 0.0f;
		bool m_environmentPrepared = false;
	};
} // namespace Engine
