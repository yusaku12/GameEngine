#pragma once

#include <atomic>

#include "Core\CoreDefines.h"
#include "Core\Math\MathTypes.h"
#include "Assets\Effects\ParticleEffectAsset.h"
#include <array>
#include <memory>
#include <span>
#include <unordered_set>
#include <vector>

namespace Engine
{
	struct ModelResource;
	struct SkinningPaletteSnapshot;
	/** @brief Resource usage used to distinguish independently loaded particle assets. */
	enum class ParticleResourceKind
	{
		ColorTexture,
		LinearTexture,
		Mesh,
		EmissionMesh,
		Count
	};

	/** @brief Validated render-space control point for an independent ribbon. */
	struct ParticleRenderRibbonPoint
	{
		Vector3 position = Vector3::Zero;
		Vector4 color = Vector4::One;
		float width = 0.1f;
	};

	/** @brief Independent polyline submitted as a camera-facing ribbon. */
	struct ParticleRenderRibbon
	{
		std::vector<ParticleRenderRibbonPoint> points;
		ParticleBlendMode blendMode = ParticleBlendMode::Alpha;
		ParticleBandAppearance appearance;
		double playbackTime = 0.0;
	};

	/** @brief Playback window for the GPU scheduler; times are in simulation seconds. */
	struct ParticleGpuEmissionWindow
	{
		double delay = 0.0;
		double phase = 0.0;
		double endPhase = 0.0;
		double wraps = 0.0;
		double completeCycleTime = 0.0;
		float activeTime = 0.0f;
		bool initial = false;

		/** @brief Conservatively reports whether this window can schedule births. */
		bool maySpawn(const ParticleEffectSettings& settings) const noexcept
		{
			return initial || (activeTime > 0.0f
				&& (settings.emissionRate > 0.0f || !settings.emissionRateKeys.empty() || !settings.bursts.empty()));
		}
	};

	/** @brief Sampled emitter motion in the current simulation space, clipped to the emission window. */
	struct ParticleGpuEmitterMotion
	{
		Vector3 segmentStartOffset = Vector3::Zero;
		Vector3 segmentDelta = Vector3::Zero;
		Vector3 simulationVelocity = Vector3::Zero;
		float distance = 0.0f;
		bool resetDistance = false;
	};

	/** @brief Frame-local command for a persistent GPU-simulated particle emitter. */
	struct ParticleGpuEmitterSubmission
	{
		std::uint64_t id = 0;
		ParticleEffectSettings settings;
		std::shared_ptr<const ModelResource> emissionModel; //!< Immutable emission model snapshot.
		std::shared_ptr<const SkinningPaletteSnapshot> emissionPose; //!< Pose sampled for this update.
		Matrix worldMatrix = Matrix::Identity;
		float deltaTime = 0.0f;
		double playbackTime = 0.0; //!< Emitter simulation time excluding prewarm.
		ParticleGpuEmissionWindow emission;
		ParticleGpuEmitterMotion motion;
		std::uint32_t spawnSeed = 1;
		bool clear = false;
		bool visible = true; //!< Simulate this update, but draw only if the last update is visible.
		bool composite = false; //!< A resource failure must reject the entire particle pass.
	};

	/** @brief Ordered, nonempty simulation updates for a single persistent GPU emitter. */
	struct ParticleGpuEmitterBatch
	{
		std::vector<ParticleGpuEmitterSubmission> updates; //!< Updates in submission order.
		std::uint32_t peakParticleCount = 0; //!< Largest particle limit among the updates.
	};

	/** @brief Most recently completed GPU measurement for the combined particle pass. */
	struct ParticleGpuStatistics
	{
		std::uint64_t frameId = 0;
		double milliseconds = 0.0;
		std::size_t drawCalls = 0;
		std::size_t ribbons = 0;
	};

	/**
	 * @brief Game updateからRender threadへ一時的なParticle snapshotを渡すQueue。
	 * @thread_safety Thread-safe.
	 */
	class ParticleRenderSubmissionQueue
	{
	public:
		static constexpr std::size_t MAX_RENDER_RIBBONS = 4096;
		static constexpr std::size_t MAX_RENDER_RIBBON_POINTS = 65536;
		static constexpr std::size_t MAX_RENDER_GPU_PARTICLES = 131072;
		static constexpr std::size_t MAX_PENDING_GPU_UPDATES = 4096; //!< Queue-wide update limit.

		static ParticleRenderSubmissionQueue& instance() noexcept;

		/** @brief Publishes whether the renderer supports globally sorted GPU particles. */
		void setGpuSortingSupported(bool supported) noexcept { m_gpuSortingSupported.store(supported); }
		/** @brief Returns the GPU particle sorting capability available to simulation. */
		bool gpuSortingSupported() const noexcept { return m_gpuSortingSupported.load(); }
		/** @brief Records a render-thread particle pass failure for active composite effects. */
		void reportGpuFailure() noexcept { m_gpuFailureEpoch.fetch_add(1, std::memory_order_relaxed); }
		/** @brief Returns the particle pass failure generation. */
		std::uint64_t gpuFailureEpoch() const noexcept { return m_gpuFailureEpoch.load(std::memory_order_relaxed); }
		GE_DISABLE_COPY_AND_MOVE(ParticleRenderSubmissionQueue);

		/** @brief Atomically appends validated independent ribbon snapshots. */
		bool submitRibbons(std::span<const ParticleRenderRibbon> ribbons);
		/**
		 * @brief Queues one GPU emitter update in submission order.
		 * @return False on invalid input, allocation failure or queue budget exhaustion; pending updates are retained.
		 */
		bool submitGpuEmitter(const ParticleGpuEmitterSubmission& emitter);
		/** @brief Discards pending updates and queues removal of persistent state for an emitter. */
		void removeGpuEmitter(std::uint64_t id);
		/** @brief Moves ribbon snapshots and GPU emitter submissions to the render thread. */
		void consume(std::vector<ParticleRenderRibbon>& ribbons,
			std::vector<ParticleGpuEmitterBatch>& gpuEmitters, std::vector<std::uint64_t>& removedGpuEmitters);
		/** @brief Discards queued particles during renderer shutdown. */
		void clear() noexcept;
		/** @brief Publishes the last completed combined particle GPU measurement. */
		void publishGpuStatistics(ParticleGpuStatistics statistics);
		/** @brief Returns the last completed combined particle GPU measurement. */
		ParticleGpuStatistics gpuStatistics();
		/** @brief Tracks resource load failures for editor diagnostics. */
		void setResourceFailed(const std::filesystem::path& path, ParticleResourceKind kind, bool failed);
		/** @brief Returns whether the last load for this resource usage failed. */
		bool resourceFailed(const std::filesystem::path& path, ParticleResourceKind kind);

	private:
		ParticleRenderSubmissionQueue() = default;
		~ParticleRenderSubmissionQueue() = default;

		std::mutex m_mutex;
		std::atomic<bool> m_gpuSortingSupported{ false };
		std::atomic<std::uint64_t> m_gpuFailureEpoch{ 0 };
		std::vector<ParticleRenderRibbon> m_pendingRibbons;
		std::vector<ParticleGpuEmitterBatch> m_pendingGpuEmitters;
		std::size_t m_pendingGpuUpdateCount = 0;
		std::size_t m_pendingGpuParticleCapacity = 0;
		std::vector<std::uint64_t> m_removedGpuEmitters;
		std::array<std::unordered_set<std::filesystem::path>, static_cast<std::size_t>(ParticleResourceKind::Count)>
			m_failedResources;
		ParticleGpuStatistics m_gpuStatistics;
	};
}
