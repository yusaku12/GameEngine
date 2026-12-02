#pragma once

#include <memory>

#include "Core\CoreDefines.h"
#include "Graphics\DirectX12\Resource\Resource.h"

namespace Engine
{
	/**
	 * @brief FidelityFX SPD context for FP32 maximum-depth mip generation.
	 * @details Input depth must be finite and in [0,1]. Mip zero is preserved.
	 * @thread_safety Render-thread only. The device must outlive this object.
	 * Wait for GPU completion before context reuse across frame slots or destruction.
	 */
	class Spd
	{
	public:
		Spd();
		~Spd();
		GE_DISABLE_COPY_AND_MOVE(Spd);

		/** @brief Creates a full-precision maximum-filter context without allocating image resources. */
		bool initialize(ID3D12Device& device);
		/** @brief Releases the context after the caller has waited for GPU completion. */
		bool finalize();
		/**
		 * @brief Checks whether SPD can generate the complete R32_FLOAT mip chain.
		 * @details Requires power-of-two dimensions, a largest dimension in [64,4096],
		 * one slice, no multisampling, and unordered access.
		 */
		static bool supports(const D3D12_RESOURCE_DESC& description) noexcept;
		/**
		 * @brief Generates all lower mips using maximum reduction, restoring the resource state.
		 * @details The caller must rebind its descriptor heap, root signature and pipeline afterward.
		 * Failed recording must be discarded rather than submitted.
		 */
		bool dispatch(DX12CommandList& commandList, DX12Resource& hierarchy);
		/** @brief Returns whether the SDK context is ready. */
		bool isInitialized() const noexcept;

	private:
		struct Implementation;
		std::unique_ptr<Implementation> m_implementation;
	};
}
