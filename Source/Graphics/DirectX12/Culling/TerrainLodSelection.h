#pragma once

#include "Graphics\DirectX12\Pipeline\Pipeline.h"
#include "Graphics\DirectX12\Resource\Resource.h"
#include "Terrain\Geometry\TerrainLod.h"

namespace Engine
{
	struct RenderItem;

	/**
	 * @brief Frame-local GPU terrain LOD selection before depth, shadow and color recording.
	 * @details Shadow cascades retain level zero. Color and depth use identical view inputs.
	 * @thread_safety Render-thread mutation; execute is safe on distinct command lists after record.
	 * Reuse and destruction require completion of the frame fence and recording jobs.
	 */
	class DX12TerrainLodSelection
	{
	public:
		/** @brief Retires used inputs before releasing the indirect output. */
		~DX12TerrainLodSelection() { finalize(); }
		/**
		 * @brief Records GPU selection for sorted items; rejects unfinished frame-slot reuse.
		 * @param commands Recording direct command list before depth/shadow/color draws.
		 * @param device Resource and pipeline device.
		 * @param fence Frame-completion fence, stable across reuse of this instance.
		 * @param items Sorted draw items retaining immutable LOD snapshots for this frame.
		 * @param camera Finite world-space view position.
		 * @return True on success, false on logged invalid input or resource failure.
		 */
		bool record(DX12CommandList& commands, ID3D12Device& device, const DX12Fence& fence,
			std::span<const RenderItem> items, const Vector3& camera);
		/** @brief Executes a terrain draw, returning false only for non-terrain items. */
		bool execute(ID3D12GraphicsCommandList& commands, std::size_t itemIndex) const noexcept;
		/** @brief Marks upload inputs as used by the submitted frame fence. */
		bool markSubmitted(std::uint64_t fence);
		/** @brief Waits for used upload inputs and releases frame resources. */
		bool finalize();
		/** @brief Returns a draw-command index or UINT32_MAX for a non-terrain item. */
		std::uint32_t commandIndex(std::size_t itemIndex) const noexcept;
		/** @brief Non-owning argument buffer, readable as SRV and indirect arguments after record. */
		ID3D12Resource* arguments() const noexcept { return m_output.get(); }
		/** @brief Validates completed indirect index ranges without selecting a level on CPU. */
		bool matches(std::uint32_t command, std::uint32_t start, std::uint32_t count) const noexcept;
	private:
		struct Candidate
		{
			Vector3 center;
			std::uint32_t levelCount;
			Vector3 extents;
			float distance;
			std::array<TerrainLodRange, 5> levels;
		};
		static_assert(sizeof(Candidate) == 72);
		DX12ComputePipeline m_pipeline;
		Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_signature;
		DX12UploadBuffer m_input;
		DX12Resource m_output;
		std::vector<Candidate> m_candidates;
		std::vector<std::uint32_t> m_itemIndices;
		const DX12Fence* m_fence = nullptr;
		std::uint64_t m_pending = 0;
		std::uint32_t m_capacity = 0;
		bool m_recorded = false;
	};
}
