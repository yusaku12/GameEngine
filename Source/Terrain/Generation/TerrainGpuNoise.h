#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>
#include "Graphics\DirectX12\Command\Command.h"
#include "Graphics\DirectX12\Command\Fence.h"
#include "Graphics\DirectX12\Diagnostics\GpuProfiler.h"
#include "Graphics\DirectX12\Pipeline\Pipeline.h"
#include "Graphics\DirectX12\Resource\Resource.h"
#include "Terrain\Generation\TerrainNoise.h"

namespace Engine
{
	class Heightmap;
	struct TerrainMeshSettings;
	enum class TerrainGenerationStage;
	struct TerrainGpuMetrics;

	/**
	 * @brief Immutable GPU height samples, published in COMMON after the producing compute fence completes.
	 * @details Each sample stores normalized height and transformed Y. The CPU copy identifies the matching snapshot;
	 * GPU consumers must retain this object until their submitted work completes.
	 */
	struct TerrainGpuHeightData
	{
		std::shared_ptr<DX12Resource> resource;
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		float heightScale = 0;
		float heightOffset = 0;
		std::vector<float> samples;
	};

	/** @brief Noise resources recorded on another compute queue; owner must retain them until its fence completes. */
	struct TerrainGpuNoiseRecording
	{
		std::shared_ptr<DX12Resource> samples;
		DX12UploadBuffer coordinates;
		DX12ReadbackBuffer readback;
	};

	/**
	 * @brief Independent compute queue for seeded noise; no render resources or scene objects are accessed.
	 * @thread_safety generate calls are serialized internally. initialize/shutdown require external
	 * exclusion from all callers, with the terrain worker joined before shutdown.
	 */
	class TerrainGpuNoise final
	{
	public:
		GE_DISABLE_COPY_AND_MOVE(TerrainGpuNoise);
		/** @brief Gets the backend shared by the dedicated terrain worker and explicit CPU-blocking callers. */
		static TerrainGpuNoise& instance();
		/** @brief Creates a compute pipeline/queue on the renderer device; loads precompiled TerrainNoise CSO. */
		bool initialize(ID3D12Device& device);
		/** @brief Drains submitted GPU work before releasing resources; logs and retains resources on failure. */
		bool shutdown();
		/** @brief True after successful initialization; never acquires the worker's execution lock. */
		bool isAvailable() const noexcept { return m_available.load(std::memory_order_acquire); }
		/** @brief True after initialization starts until a successful shutdown, including backend failure. */
		bool isInitialized() const noexcept { return m_initialized.load(std::memory_order_acquire); }
		/**
		 * @brief Dispatches noise and reads normalized heights after an independent compute fence.
		 * @details Blocks only the caller (the terrain worker for component requests); no renderer frames/pumping required.
		 * CPU double-precision axis decomposition preserves large/negative coordinates; shader interpolation
		 * uses float and is not bit-identical to CPU noise. There is no implicit CPU fallback.
		 * @param settings Existing complete CPU noise range, including rectangular 2..1025 grids.
		 * @param destination Replaced only on success; source image or current terrain is not needed.
		 * @param cancelled Optional cancellation flag; submitted GPU work retires before buffers are reused.
		 * @param stage Optional progress sink; set to GpuReadback after submission, before the worker waits.
		 * @param metrics Optional accumulator for completed readbacks.
		 * @param mesh Optional height transform used to prepare samples for GPU mesh generation.
		 * @param gpuDestination Optional GPU samples; replaced only when their transformed heights match CPU results.
		 * @return True on successful readback/assignment; false on logged error or cancellation.
		 */
		bool generate(const TerrainNoiseSettings& settings, Heightmap& destination, const std::atomic<bool>* cancelled = nullptr,
			std::atomic<TerrainGenerationStage>* stage = nullptr, TerrainGpuMetrics* metrics = nullptr,
			const TerrainMeshSettings* mesh = nullptr, std::shared_ptr<const TerrainGpuHeightData>* gpuDestination = nullptr);
		/**
		 * @brief Records noise into a caller-owned compute list and prepares its readback buffer.
		 * @param settings Validated noise recipe.
		 * @param mesh Height transform used by the mesh shader.
		 * @param device Device shared with this backend.
		 * @param fence Fence of the caller's compute queue.
		 * @param commands Caller-owned recording command list.
		 * @param recording Caller-owned resources retained until its submitted fence completes.
		 * @return True when dispatch and the UAV-to-SRV transition were recorded.
		 * @thread_safety Initialization and shutdown require external exclusion from recording and execution.
		 */
		bool record(const TerrainNoiseSettings& settings, const TerrainMeshSettings& mesh, ID3D12Device& device,
			const DX12Fence& fence, DX12CommandList& commands, TerrainGpuNoiseRecording& recording);
		/**
		 * @brief Records a flat height grid and prepares readback for precision validation.
		 * @param width Number of X samples.
		 * @param height Number of Z samples.
		 * @param value Normalized height.
		 * @param mesh Height transform used by the mesh shader.
		 * @param device Device shared with this backend.
		 * @param fence Fence of the caller's compute queue.
		 * @param commands Caller-owned recording command list.
		 * @param recording Caller-owned resources retained until its submitted fence completes.
		 * @return True when dispatch and the UAV-to-SRV transition were recorded.
		 * @thread_safety Initialization and shutdown require external exclusion from recording and execution.
		 */
		bool recordFlat(std::uint32_t width, std::uint32_t height, float value, const TerrainMeshSettings& mesh,
			ID3D12Device& device, const DX12Fence& fence, DX12CommandList& commands, TerrainGpuNoiseRecording& recording);
	private:
		TerrainGpuNoise() = default;
		bool drain();
		Microsoft::WRL::ComPtr<ID3D12Device> m_device;
		DX12CommandQueue m_queue;
		DX12Fence m_fence;
		DX12CommandList m_commands;
		DX12ComputePipeline m_pipeline;
		DX12ComputePipeline m_flatPipeline;
		DX12GpuProfiler m_profiler;
		bool m_profilingAvailable = false;
		std::shared_ptr<DX12Resource> m_output;
		DX12UploadBuffer m_coordinates;
		DX12ReadbackBuffer m_readback;
		std::mutex m_mutex;
		std::atomic<bool> m_initialized{ false };
		std::atomic<bool> m_available{ false };
		bool m_submitted = false;
		std::uint64_t m_pendingFence = 0;
	};
}
