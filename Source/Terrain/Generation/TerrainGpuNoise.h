#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>
#include "Graphics\DirectX12\Command\Command.h"
#include "Graphics\DirectX12\Command\Fence.h"
#include "Graphics\DirectX12\Pipeline\Pipeline.h"
#include "Graphics\DirectX12\Resource\Resource.h"
#include "Terrain\Generation\TerrainNoise.h"

namespace Engine
{
	struct TerrainMeshSettings;

	/**
	 * @brief Immutable GPU height samples, published in COMMON after the producing compute fence completes.
	 * @details Each sample stores normalized height and Y transformed with this object's heightScale/heightOffset.
	 * CPU samples are optional and empty for canonical GPU builds. Consumers retain this object until submission completes.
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
	};

	/**
	 * @brief Shared noise/flat pipelines recorded on the terrain caller's compute queue.
	 * @thread_safety Recording calls are serialized internally. initialize/shutdown require external
	 * exclusion from all callers, with the terrain worker joined and its GPU work retired before shutdown.
	 */
	class TerrainGpuNoise final
	{
	public:
		GE_DISABLE_COPY_AND_MOVE(TerrainGpuNoise);
		/** @brief Gets the recording backend shared by terrain builds. */
		static TerrainGpuNoise& instance();
		/** @brief Creates noise/flat compute pipelines on the renderer device; loads precompiled TerrainNoise CSOs. */
		bool initialize(ID3D12Device& device);
		/** @brief Releases pipelines after callers have retired their submitted GPU work. */
		bool shutdown();
		/** @brief True after successful initialization; never acquires the worker's execution lock. */
		bool isAvailable() const noexcept { return m_available.load(std::memory_order_acquire); }
		/**
		 * @brief Records GPU-only noise into a caller-owned compute list.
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
		 * @brief Records a GPU-only flat height grid.
		 * @param width Number of X samples.
		 * @param height Number of Z samples.
		 * @param value Normalized height.
		 * @param mesh Height transform used by the mesh shader.
		 * @param device Device shared with this backend.
		 * @param commands Caller-owned recording command list.
		 * @param recording Caller-owned resources retained until its submitted fence completes.
		 * @return True when dispatch and the UAV-to-SRV transition were recorded.
		 * @thread_safety Initialization and shutdown require external exclusion from recording and execution.
		 */
		bool recordFlat(std::uint32_t width, std::uint32_t height, float value, const TerrainMeshSettings& mesh,
			ID3D12Device& device, DX12CommandList& commands, TerrainGpuNoiseRecording& recording);
	private:
		TerrainGpuNoise() = default;
		Microsoft::WRL::ComPtr<ID3D12Device> m_device;
		DX12ComputePipeline m_pipeline;
		DX12ComputePipeline m_flatPipeline;
		std::mutex m_mutex;
		std::atomic<bool> m_available{ false };
	};
}
