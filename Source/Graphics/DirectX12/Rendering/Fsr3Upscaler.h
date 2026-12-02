#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

#include "Core\CoreDefines.h"
#include "Core\Math\Geometry.h"
#include "Graphics\DirectX12\Resource\Descriptor.h"
#include "Graphics\DirectX12\Resource\Resource.h"
#include "Graphics\PostProcess\PostProcessTargetPool.h"

namespace Engine
{
	class DX12CommandList;

	enum class Fsr3QualityMode : std::uint8_t
	{
		Quality,
		Balanced,
		Performance,
		UltraPerformance,
	};

	/**
	 * @brief FidelityFX SDK FSR 3.1 upscaler for DirectX 12.
	 * @thread_safety Render thread only. The device and descriptor heap must outlive this object.
	 */
	class Fsr3Upscaler
	{
	public:
		Fsr3Upscaler();
		~Fsr3Upscaler();
		GE_DISABLE_COPY_AND_MOVE(Fsr3Upscaler);

		/**
		 * @brief Loads the SDK runtime, creates an FSR 3 context, and creates the display-resolution HDR output.
		 * @param device DirectX 12 device.
		 * @param srvHeap Descriptor heap used for the output image.
		 * @param displayWidth Display image width.
		 * @param displayHeight Display image height.
		 * @param qualityMode FSR quality preset.
		 * @return True when the runtime, context, and output image are ready.
		 */
		bool initialize(ID3D12Device& device, DX12DescriptorHeap& srvHeap,
			std::uint32_t displayWidth, std::uint32_t displayHeight, Fsr3QualityMode qualityMode);
		/** @brief Recreates size-dependent resources and context after the previous GPU work has completed. */
		bool resize(std::uint32_t displayWidth, std::uint32_t displayHeight, Fsr3QualityMode qualityMode);
		/** @brief Destroys the context and releases resources after the previous GPU work has completed. */
		bool finalize();

		/** @brief Records one FSR 3 dispatch and returns an HDR image ready for pixel-shader sampling. */
		bool dispatch(DX12CommandList& commandList, DX12Resource& color, DX12Resource& depth,
			DX12Resource& motionVectors, const Vector2& jitterOffset, float frameTimeDeltaSeconds,
			float cameraNear, float cameraFar, float cameraFovAngleVertical, bool reset);
		/** @brief Display-resolution HDR output image. */
		const PostProcessImage& output() const noexcept { return m_outputImage; }
		/** @brief Render resolution selected by the SDK for the active quality mode. */
		std::array<std::uint32_t, 2> renderSize() const noexcept { return m_renderSize; }
		/** @brief Display resolution of the active context. */
		std::array<std::uint32_t, 2> displaySize() const noexcept { return m_displaySize; }
		/** @brief Jitter phase count selected by the SDK for the active render/display ratio. */
		std::uint32_t jitterPhaseCount() const noexcept;
		/** @brief Returns true while a valid context is active. */
		bool isInitialized() const noexcept;

	private:
		struct Implementation;
		bool createContext(Fsr3QualityMode qualityMode);
		bool createOutput();
		void releaseOutput();

		std::unique_ptr<Implementation> m_implementation;
		ID3D12Device* m_device = nullptr;
		DX12DescriptorHeap* m_srvHeap = nullptr;
		DX12Resource m_outputResource;
		std::optional<DX12DescriptorAllocation> m_outputSrv;
		std::optional<DX12DescriptorAllocation> m_outputUav;
		PostProcessImage m_outputImage;
		std::array<std::uint32_t, 2> m_displaySize{};
		std::array<std::uint32_t, 2> m_renderSize{};
		Fsr3QualityMode m_qualityMode = Fsr3QualityMode::Quality;
	};
}
