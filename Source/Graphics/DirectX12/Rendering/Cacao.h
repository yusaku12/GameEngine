#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

#include "Core\CoreDefines.h"
#include "Core\Math\MathTypes.h"
#include "Graphics\DirectX12\Resource\Resource.h"
#include "Graphics\DirectX12\Resource\Descriptor.h"

namespace Engine
{
	/** @brief CACAO sampling quality, from fewest samples to adaptive highest quality. */
	enum class CacaoQuality
	{
		Lowest,
		Low,
		Medium,
		High,
		Highest,
	};

	/** @brief View-space ambient occlusion controls. */
	struct CacaoSettings
	{
		CacaoQuality quality = CacaoQuality::Highest;
		float radius = 1.2f;
		float strength = 1.0f;
		/** @brief Validates quality and numeric ranges, logging an error on invalid settings. */
		bool validate() const;
	};

	/**
	 * @brief FidelityFX CACAO context and native-render-resolution visibility texture.
	 * @thread_safety Not thread-safe. Use on the render thread after joining game updates.
	 * The device and descriptor heap must outlive this object; wait for GPU completion before destruction.
	 */
	class Cacao
	{
	  public:
		/** @brief Minimum input size required by CACAO's four-level deinterleaved depth mip chain. */
		static constexpr std::uint32_t MIN_DIMENSION = 16;

		Cacao();
		~Cacao();
		GE_DISABLE_COPY_AND_MOVE(Cacao);

		/**
		 * @brief Creates a perspective, non-reversed-depth CACAO context.
		 * @warning The GPU must be idle before initialization or finalization.
		 */
		bool initialize(ID3D12Device& device, DX12ShaderVisibleDescriptorHeaps& descriptorHeaps,
			std::uint32_t width, std::uint32_t height);
		/** @brief Releases the context and descriptors after the caller has waited for GPU completion. */
		bool finalize();
		/**
		 * @brief Records AO from depth, reconstructing geometric normals at the same resolution.
		 * @details Restores external resource states; the caller must rebind its descriptor heap and pipeline.
		 * @param projection Projection used to produce depth, including current temporal jitter.
		 */
		bool dispatch(DX12CommandList& commandList, DX12Resource& depth, const Matrix& projection,
					  const CacaoSettings& settings);
		/** @brief Returns whether the SDK context and output resource are ready. */
		bool isInitialized() const noexcept;
		/** @brief Returns the dimensions used to create the context. */
		std::array<std::uint32_t, 2> size() const noexcept { return m_size; }
		/** @brief Returns the output SRV, valid only while initialized. */
		const std::optional<DX12DescriptorAllocation>& shaderView() const noexcept { return m_shaderView; }
		/** @brief Returns the visibility texture for GPU readback or additional consumers. */
		const DX12Resource& output() const noexcept { return m_output; }

	  private:
		struct Implementation;
		std::unique_ptr<Implementation> m_implementation;
		DX12DescriptorHeap* m_heap = nullptr;
		DX12Resource m_output;
		std::optional<DX12DescriptorAllocation> m_shaderView;
		std::array<std::uint32_t, 2> m_size{};
	};
} // namespace Engine
