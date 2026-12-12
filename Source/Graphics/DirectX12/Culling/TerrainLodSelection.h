#pragma once

#include "Graphics\DirectX12\Pipeline\Pipeline.h"
#include "Graphics\DirectX12\Resource\Resource.h"
#include "Core\Math\Geometry.h"

namespace Engine
{
	struct RenderItem;
	struct TerrainGpuMeshData;
	struct GpuOcclusionHierarchy;

	/**
	 * @brief Compacts GPU-visible terrain chunks into one indirect batch per terrain/pass.
	 * @details Frustum/LOD run on immutable GPU topology. Shadows retain level zero.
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
		 * @param items Sorted whole-terrain items retaining immutable GPU topology for this frame.
		 * @param camera Finite world-space view position.
		 * @param cameraFrustum Optional camera clip planes; null disables camera frustum culling.
		 * @param shadowFrusta Optional independent cascade clip planes, with caster depth planes disabled.
		 * @return True on success, false on logged invalid input or resource failure.
		 */
		bool record(DX12CommandList& commands, ID3D12Device& device, const DX12Fence& fence,
			std::span<const RenderItem> items, const Vector3& camera,
			const CameraFrustum* cameraFrustum = nullptr, std::span<const CameraFrustum> shadowFrusta = {});
		/**
		 * @brief Rebuilds only color commands using the same-frame Hi-Z after depth/shadows.
		 * @param commands Recording query command list with the shared descriptor heaps bound.
		 * @param hierarchy Readable Hi-Z snapshot generated on this command list.
		 * @param viewProjection Current view matrix used by the depth prepass.
		 * @param viewport Camera viewport within the depth target.
		 * @return True on success, false on logged invalid state or resource failure.
		 */
		bool recordOcclusion(DX12CommandList& commands, const GpuOcclusionHierarchy& hierarchy,
			const Matrix& viewProjection, const D3D12_VIEWPORT& viewport);
		/** @brief Executes a terrain draw, returning false only for non-terrain items. */
		bool execute(ID3D12GraphicsCommandList& commands, std::size_t itemIndex) const noexcept;
		/** @brief Marks upload inputs as used by the submitted frame fence. */
		bool markSubmitted(std::uint64_t fence);
		/** @brief Waits for used upload inputs and releases frame resources. */
		bool finalize();
		/** @brief One compact indirect stream and its GPU counter; zero maximum denotes a non-terrain item. */
		struct DrawRange
		{
			std::uint64_t argumentOffset = 0;
			std::uint64_t countOffset = 0;
			std::uint32_t maximum = 0;
		};
		/** @brief Returns the GPU stream range for an item without reading its visible count. */
		DrawRange drawRange(std::size_t itemIndex) const noexcept;
		/** @brief Non-owning compact argument buffer in INDIRECT_ARGUMENT state after record. */
		ID3D12Resource* arguments() const noexcept { return m_output.get(); }
		/** @brief Non-owning GPU counter buffer; count offsets are given by drawRange. */
		ID3D12Resource* counts() const noexcept { return m_counts.get(); }
	private:
		struct View
		{
			Matrix world;
			std::array<Vector4, 6> planes;
			Vector3 camera;
			float distance;
			std::uint32_t chunkCount, maxLevel, lodEnabled, shadow;
			std::uint32_t canCull;
			std::array<std::uint32_t, 3> padding{};
		};
		struct Batch
		{
			const TerrainGpuMeshData* terrain;
			DrawRange range;
			bool color;
		};
		static_assert(sizeof(View) == 208 && offsetof(View, camera) == 160);
		bool initialize(ID3D12Device& device);
		void bindBatch(ID3D12GraphicsCommandList& commands, std::size_t batch) const;
		DX12ComputePipeline m_pipeline;
		DX12ComputePipeline m_resetPipeline;
		DX12ComputePipeline m_occlusionPipeline;
		Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_signature;
		DX12UploadBuffer m_input;
		DX12Resource m_output;
		DX12Resource m_counts;
		std::vector<View> m_views;
		std::vector<Batch> m_batches;
		std::vector<std::uint32_t> m_itemIndices;
		const DX12Fence* m_fence = nullptr;
		std::uint64_t m_pending = 0;
		bool m_recorded = false;
		bool m_occlusionRecorded = false;
	};
}
