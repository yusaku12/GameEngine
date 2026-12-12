#pragma once

#include <condition_variable>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <thread>
#include "Assets\Model\ModelTypes.h"
#include "Terrain\Generation\TerrainBuild.h"

namespace Engine
{
	/**
	 * @brief Prepares GPU terrain or a registered CPU model for rendering at a frame barrier.
	 * @details The model handle may be invalid when the GPU terrain argument is present.
	 */
	using TerrainModelPreparer = std::function<bool(ModelHandle, const std::shared_ptr<const TerrainGpuMeshData>&)>;

	/** @brief Gets the UI name of a generation stage. */
	const char* terrainGenerationStageName(TerrainGenerationStage stage) noexcept;
	/** @brief Read-only generation telemetry. Build/apply times are wall milliseconds, not a frame-time guarantee. */
	struct TerrainGenerationStatus
	{
		TerrainGenerationStage stage = TerrainGenerationStage::Idle;
		double buildMilliseconds = 0;
		double applyMilliseconds = 0;
		std::optional<double> renderPreparationMilliseconds;
		std::uint32_t workerThread = 0;
		std::uint32_t applyThread = 0;
		std::optional<TerrainBuildMetrics> buildMetrics;
		/** @brief True while queued, building or awaiting frame-boundary application. */
		bool pending() const noexcept { return stage >= TerrainGenerationStage::Queued && stage <= TerrainGenerationStage::Ready; }
	};

	/**
	 * @brief Shared task lifetime. The worker accesses only request/result and atomic state.
	 * @details Completion callbacks run only from applyCompleted(); cancellation prevents callbacks.
	 */
	class TerrainGenerationTask final
	{
	public:
		/** @brief Cancels without waiting; an in-progress CPU stage may finish, but its output cannot be applied. */
		void cancel() noexcept
		{
			const auto stage = m_stage.load(std::memory_order_acquire);
			if (stage >= TerrainGenerationStage::Queued && stage <= TerrainGenerationStage::Ready)
				m_cancelled.store(true, std::memory_order_release);
		}
		/** @brief Reads progress on the owner thread without waiting for the worker. */
		TerrainGenerationStatus status() const noexcept;
		/**
		 * @brief Gets the immutable result of a height-only task without pumping frame callbacks.
		 * @param wait Whether to wait for worker completion; never waits for owner-thread application.
		 * @return Null before completion, on failure or cancellation, or for other task types.
		 * @thread_safety Owner thread only; snapshot storage remains alive after task application.
		 */
		std::shared_ptr<const TerrainHeightSnapshot> heightSnapshot(bool wait = false) const noexcept;
	private:
		friend class TerrainGenerationQueue;
		void publishReady() noexcept { m_ready.store(true, std::memory_order_release); m_ready.notify_all(); }
		std::optional<TerrainBuildRequest> m_request;
		std::unique_ptr<TerrainBuildResult> m_result;
		std::function<bool(TerrainBuildResult&&, const TerrainModelPreparer&)> m_apply;
		std::atomic<bool> m_cancelled{ false }, m_ready{ false };
		std::atomic<TerrainGenerationStage> m_stage{ TerrainGenerationStage::Queued };
		double m_buildMilliseconds = 0, m_applyMilliseconds = 0;
		std::optional<double> m_renderPreparationMilliseconds;
		std::uint32_t m_workerThread = 0, m_applyThread = 0;
		TerrainBuildMetrics m_buildMetrics;
		std::shared_ptr<const TerrainHeightSnapshot> m_heightSnapshot;
	};

	/**
	 * @brief One dedicated terrain worker shared across components; never executes on a frame/job waiter.
	 * @thread_safety submit/applyCompleted/shutdown must run serially at an owner-thread frame barrier.
	 * Workers never access live components, resource managers, render resources or PhysX actors.
	 * GPU noise and mesh generation use independent compute resources; join before renderer shutdown.
	 */
	class TerrainGenerationQueue final
	{
	public:
		/** @brief Gets the process-wide terrain build queue; worker starts lazily. */
		static TerrainGenerationQueue& instance();
		~TerrainGenerationQueue();
		/**
		 * @brief Queues an independent terrain build; logs and returns null on allocation/thread startup failure.
		 * @param request Validated/resolved input snapshot.
		 * @param apply Owner-thread callback, returning whether transactional application succeeded.
		 * @return Cancellable task. Owner must cancel before any callback capture is destroyed.
		 */
		std::shared_ptr<TerrainGenerationTask> submit(TerrainBuildRequest request,
			std::function<bool(TerrainBuildResult&&)> apply);
		/**
		 * @brief Queues a build whose completion callback can prepare the model before committing it.
		 * @param request Validated/resolved input snapshot.
		 * @param apply Owner-thread callback receiving the frame barrier's model preparer.
		 * @return Cancellable task, or null on logged failure.
		 */
		std::shared_ptr<TerrainGenerationTask> submitPrepared(TerrainBuildRequest request,
			std::function<bool(TerrainBuildResult&&, const TerrainModelPreparer&)> apply);
		/**
		 * @brief Applies at most one live result after game/render/physics work has joined.
		 * @param prepareModel Renderer preparation at the frame barrier; required by GPU terrain application.
		 * @details The preparation callback may perform CPU allocation and upload; it does not wait for worker work.
		 */
		void applyCompleted(const TerrainModelPreparer& prepareModel = {});
		/** @brief Cancels, joins and releases all work before PhysicsSystem shutdown; may be restarted by submit. */
		void shutdown();
	private:
		TerrainGenerationQueue() = default;
		void run();
		std::mutex m_mutex;
		std::condition_variable m_condition;
		std::vector<std::shared_ptr<TerrainGenerationTask>> m_queued;
		std::list<std::shared_ptr<TerrainGenerationTask>> m_tasks;
		std::thread m_worker;
		bool m_stopping = false;
		bool m_applying = false;
	};
}
