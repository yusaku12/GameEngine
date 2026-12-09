#pragma once

#include <memory>
#include <span>
#include <vector>
#include "Assets\Effects\ParticleEffectAsset.h"
#include "Assets\Model\ModelTypes.h"
#include "Core\GameObject\Component.h"
#include "Core\Serialization\SerializationVersions.h"
#include "Editor\Effects\ParticleCompositeEditor.h"
#include "Graphics\Effects\ParticleRenderSubmission.h"

namespace Engine
{
	/**
	 * @brief GameObjectに付けるGPUシミュレーション式のParticle Effect。
	 * @details 設定はScene/Prefabに保存し、粒子の再生状態は保存しない。
	 * @thread_safety Main thread only. GPU updates are copied to the rendering queue.
	 */
	class ParticleEffectComponent final : public Component
	{
	public:
		ParticleEffectComponent() = default;
		/** @brief Releases any persistent GPU emitter state. */
		~ParticleEffectComponent() override;

		/** @brief Returns authored settings, including the texture and flipbook configuration. */
		const ParticleEffectSettings& settings() const noexcept { return m_settings; }
		/** @brief Validates and replaces settings. Existing particles retain their sampled values. */
		bool setSettings(const ParticleEffectSettings& settings);
		/** @brief Assigns a shared asset, or clears the reference and retains current settings. */
		bool setAsset(ParticleEffectAssetHandle handle);
		/** @brief Returns the assigned shared asset handle. */
		ParticleEffectAssetHandle asset() const noexcept { return m_asset; }

		/**
		 * @brief Starts from the beginning with the authored seed.
		 * @details Composite playback currently rejects prewarm and mesh-based emission.
		 * @return False if validation or preparation fails. A later GPU failure stops all tracks.
		 */
		bool play();
		/** @brief Stops emission and either clears or retains live particles according to settings. */
		void stop() noexcept;
		/** @brief Stops emission and removes all live particles and trails. */
		void clear() noexcept;
		/** @brief Pauses or resumes simulation without changing playback state. */
		void setPaused(bool paused) noexcept;
		/** @brief Returns whether the effect is emitting. */
		bool isPlaying() const noexcept { return m_emitting; }
		/** @brief Returns whether emission, particles, or fading trails may remain.
		 * @details GPU particle lifetime is estimated conservatively without a readback.
		 */
		bool isAlive() const noexcept
		{
			return m_emitting || m_gpuLiveTimeRemaining > 0.0;
		}
		/** @brief Submits the current particles and trails without advancing simulation. */
		void submitRenderData();
		/** @brief Starts a fresh, editor-only preview. */
		bool startPreview();
		/** @brief Stops the editor preview and clears its transient particles. */
		void stopPreview() noexcept;
		/** @brief Advances and submits an active editor preview. */
		void updatePreview(float deltaTime);
		/** @brief Suspends emitter-motion sampling while an editor preview is not eligible to update. */
		void suspendPreview() noexcept { resetEmitterMotion(); }
		/**
		 * @brief Pauses or resumes an active editor preview.
		 * @param paused Whether to pause the preview.
		 * @return True if the preview state changed successfully.
		 */
		bool setPreviewPaused(bool paused);
		/**
		 * @brief Advances a paused preview by one 1/60-second simulation step.
		 * @return True if the step was performed.
		 */
		bool stepPreview();
		/**
		 * @brief Sets the preview time multiplier in the range [0, 4].
		 * @param speed Time multiplier.
		 * @return True if the multiplier was accepted.
		 */
		bool setPreviewSpeed(float speed);
		/**
		 * @brief Replays an active preview using recorded emitter motion within its recorded time range.
		 * @param seconds Preview simulation time in seconds.
		 * @return True if the seek was accepted.
		 */
		bool seekPreview(float seconds);
		/** @brief Returns the persisted component payload version. */
		std::uint32_t getPayloadVersion() const noexcept override
		{
			return Serialization::CURRENT_PARTICLE_EFFECT_COMPONENT_VERSION;
		}
		/** @brief Serializes authoring settings, excluding runtime particles. */
		bool serializePayload(std::vector<std::uint8_t>& payload) const override;
		/** @brief Validates and restores a versioned particle configuration. */
		bool deserializePayload(std::uint32_t version, std::span<const std::uint8_t> payload) override;
		/** @brief Copies configuration and in-memory asset references without runtime particles. */
		bool copyConfigurationTo(Component& destination) const override;

	protected:
		void onStart() override;
		void onLateUpdate(float deltaTime) override;
		void onImGui() override;
		void onDisable() override;

	private:
		enum class GpuSimulationMode { Frame, Prewarm, Preview, PreviewStationary };

		struct PreviewMotionSample
		{
			double startTime = 0.0;
			float deltaTime = 0.0f;
			Matrix worldMatrix = Matrix::Identity;
			Vector3 motionStart = Vector3::Zero;
			Vector3 motionEnd = Vector3::Zero;
			Vector3 emitterVelocity = Vector3::Zero;
			Matrix motionInverse = Matrix::Identity;
			Vector2 motionSpan = Vector2(0.0f, 1.0f);
			bool motionValid = false;
			bool stationary = false;
		};

		struct CompositeEmitter
		{
			std::unique_ptr<ParticleEffectComponent> emitter;
			float startTime = 0.0f;
			float endTime = 0.0f;
			bool started = false;
		};

		std::uint32_t nextRandom() noexcept;
		bool advanceGpuPrewarm(int maxSteps);
		void beginPreviewMotionHistory() noexcept;
		void recordPreviewMotion(const Matrix& worldMatrix, float deltaTime, Vector2 motionSpan,
			bool stationary) noexcept;
		void truncatePreviewMotionHistory(double time) noexcept;
		void invalidatePreviewMotionHistory() noexcept;
		bool sampleEmitterMotion(float elapsed, const Matrix& worldMatrix);
		void resetEmitterMotion() noexcept;
		bool updateGpuSimulation(float deltaTime, const Matrix& worldMatrix,
			GpuSimulationMode mode = GpuSimulationMode::Frame, Vector2 motionSpan = Vector2(0.0f, 1.0f));
		bool submitGpuEmitter(float deltaTime, const Matrix& worldMatrix, bool visible);
		bool submitGpuRenderData(float deltaTime, const Matrix& worldMatrix);
		bool updateGpuPreviewStep(float deltaTime, const Matrix& worldMatrix,
			GpuSimulationMode mode, Vector2 motionSpan = Vector2(0.0f, 1.0f));
		bool failGpuPreview();
		void failGpuPlayback();
		bool synchronizeAsset();
		void stopForCompositeChange() noexcept;
		bool prepareComposite();
		bool updateComposite(float deltaTime, const Matrix& worldMatrix, GpuSimulationMode mode,
			Vector2 motionSpan = Vector2(0.0f, 1.0f));
		bool sampleCompositeMotion(float elapsed, const Matrix& worldMatrix);

		ParticleEffectSettings m_settings;
		ParticleEffectAssetHandle m_asset;
		std::shared_ptr<const ParticleEffectAsset> m_assetSnapshot;
		ParticleCompositeEditor m_compositeEditor;
		std::vector<CompositeEmitter> m_compositeEmitters;
		double m_compositeTime = 0.0;
		bool m_compositeStopped = false;
		bool m_compositeNeedsMotion = false;
		bool m_compositeNeedsLocalMotion = false;
		std::uint64_t m_compositeGpuFailureEpoch = 0;
		bool m_isCompositeEmitter = false;
		ModelHandle m_emissionModelHandle;
		double m_emissionElapsed = 0;
		double m_delayRemaining = 0;
		double m_prewarmRemaining = 0;
		Matrix m_prewarmWorld = Matrix::Identity;
		bool m_prewarmFailed = false;
		Vector3 m_previousEmitterPosition = Vector3::Zero;
		Vector3 m_motionStart = Vector3::Zero;
		Vector3 m_motionEnd = Vector3::Zero;
		Vector3 m_emitterVelocity = Vector3::Zero;
		Matrix m_motionInverse = Matrix::Identity;
		double m_motionElapsed = 0;
		bool m_hasEmitterPosition = false;
		bool m_motionValid = false;
		std::uint64_t m_previewSelectionRevision = 0;
		std::uint32_t m_randomState = 1;
		std::uint64_t m_gpuEmitterId = 0;
		std::uint32_t m_gpuPendingSeed = 1;
		float m_gpuPendingDeltaTime = 0.0f;
		ParticleGpuEmissionWindow m_gpuPendingEmission;
		ParticleGpuEmitterMotion m_gpuPendingMotion;
		bool m_gpuResetDistancePending = false;
		bool m_gpuPrewarmDelay = false;
		double m_gpuLiveTimeRemaining = 0.0;
		double m_gpuPlaybackTime = 0.0;
		bool m_emitting = false;
		bool m_burstPending = false;
		bool m_paused = false;
		bool m_deltaCappedReported = false;
		bool m_previewActive = false;
		bool m_gpuClearPending = false;
		bool m_previewPaused = false;
		float m_previewSpeed = 1.0f;
		float m_previewSeekTime = 0.0f;
		double m_previewElapsed = 0.0;
		double m_previewRemainder = 0.0;
		double m_previewSeekRemaining = 0.0;
		double m_previewHistoryEnd = 0.0;
		std::size_t m_previewSeekSampleIndex = 0;
		Matrix m_previewSeekWorld = Matrix::Identity;
		Matrix m_previewRecordedPrewarmWorld = Matrix::Identity;
		Matrix m_previewRecordedStartWorld = Matrix::Identity;
		std::vector<PreviewMotionSample> m_previewMotionHistory;
		bool m_previewSeeking = false;
		bool m_previewSeekFailed = false;
		bool m_previewHistoryReady = false;
		bool m_previewHistoryValid = false;
		bool m_previewSeekResultValid = false;
		int m_curveEditIndex = 0;
		bool m_applyStatusVisible = false;
		bool m_applySucceeded = false;
		bool m_statusWasDiscard = false;
		bool m_submissionFailed = false;
		bool m_trackSettingsFailed = false;
	};
}
