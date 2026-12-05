#pragma once

#include <array>
#include <cstdint>
#include <memory>

#include "Core\CoreDefines.h"

struct ID3D12Device;

namespace Engine
{
	class DX12CommandList;
	class DX12Resource;

	/**
	 * @brief FidelityFX DoF context operating on matching render-resolution color and depth.
	 * @thread_safety Render thread only. Wait for all GPU work before destroying the context.
	 */
	class DepthOfField
	{
	public:
		static constexpr std::uint32_t MIN_DIMENSION = 16;

		DepthOfField();
		~DepthOfField();
		GE_DISABLE_COPY_AND_MOVE(DepthOfField);

		/**
		 * @brief Creates a standard-depth DoF context.
		 * @param device DX12 device that outlives the context.
		 * @param width Render width, at least MIN_DIMENSION.
		 * @param height Render height, at least MIN_DIMENSION.
		 * @param maxRadius Maximum full-resolution circle-of-confusion radius in pixels.
		 * @return True on success; SDK errors are logged.
		 */
		bool initialize(ID3D12Device& device, std::uint32_t width, std::uint32_t height, float maxRadius);
		/** @brief Destroys the context after the caller has waited for all submitted GPU work. */
		bool finalize();
		/**
		 * @brief Records DoF using distinct RGBA16F color and UAV output textures and R32 depth.
		 * @param commandList Open direct command list.
		 * @param color HDR input texture.
		 * @param depth Standard-Z depth texture.
		 * @param output Distinct UAV-capable HDR output texture.
		 * @param cocScale Signed CoC scale in half-resolution pixels per unit of device depth.
		 * @param cocBias Signed CoC bias in half-resolution pixels.
		 * @return True on success. Rebind the engine descriptor heap after this call.
		 */
		bool dispatch(DX12CommandList& commandList, DX12Resource& color, DX12Resource& depth,
			DX12Resource& output, float cocScale, float cocBias);
		/** @brief Returns whether the SDK context was created successfully. */
		bool isInitialized() const noexcept;
		/** @brief Returns the context's render dimensions. */
		std::array<std::uint32_t, 2> size() const noexcept { return m_size; }
		/** @brief Returns the maximum full-resolution radius supplied at initialization. */
		float maxRadius() const noexcept { return m_maxRadius; }

	private:
		struct Implementation;
		std::unique_ptr<Implementation> m_implementation;
		std::array<std::uint32_t, 2> m_size{};
		float m_maxRadius = 0;
	};
}
