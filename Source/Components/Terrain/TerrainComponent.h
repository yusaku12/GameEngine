#pragma once

#include <span>

#include <memory>
#include <optional>
#include "Assets\Model\ModelTypes.h"
#include "Core\CoreDefines.h"
#include "Core\GameObject\Component.h"
#include "Core\Serialization\SerializationVersions.h"
#include "Terrain\Data\Heightmap.h"
#include "Terrain\Geometry\TerrainMeshBuilder.h"
#include "Terrain\Generation\TerrainNoise.h"
#include "Terrain\Material\TerrainMaterial.h"
#include "Terrain\Geometry\TerrainSurface.h"
#include "Terrain\Geometry\TerrainChunks.h"
#include "Terrain\Geometry\TerrainLod.h"
#include "Terrain\Editing\TerrainSculpt.h"
#include "Terrain\Generation\TerrainGeneration.h"
#include "Graphics\Renderer\ModelRenderSubmission.h"

namespace Engine
{
	/**
	 * @brief Owns canonical GPU terrain and explicit CPU boundary snapshots, independent of source images.
	 * @details Optional TerrainCollider provides PhysX collision. Surface queries do not require a collider.
	 * Optional vegetation owns immutable scatter snapshots and shares static model assets; plants have no colliders.
	 * @thread_safety Not thread-safe. Use on the game/editor thread without concurrent rendering updates.
	 */
	class TerrainComponent final : public Component
	{
	public:
		/** @brief Creates a flat terrain; GPU resources are allocated on first submission. */
		TerrainComponent();
		~TerrainComponent() override;
		GE_DISABLE_COPY_AND_MOVE(TerrainComponent);

		/**
		 * @brief Atomically rebuilds terrain from validated height samples and mesh settings.
		 * @param heightmap Normalized samples to copy into the component.
		 * @param settings Local dimensions and UV repeats.
		 * @return True on success. Failure preserves the previous terrain and is logged.
		 * @details GPU terrain publishes independently of collision; the collider asynchronously follows
		 * the applied revision and exposes its own revision/status. CPU queries use their latest completed snapshot.
		 */
		bool setTerrain(const Heightmap& heightmap, const TerrainMeshSettings& settings);

		/**
		 * @brief Generates and applies Perlin/FBM heights and mesh settings transactionally.
		 * @param noise Generation recipe to retain for reproducible editing.
		 * @param mesh Local-space dimensions and UV tiling.
		 * @return True on success. Failure preserves the previous geometry and applied recipe.
		 * @details Requires initialized GPU backends. GPU failures do not fall back to CPU generation.
		 */
		bool generateNoise(const TerrainNoiseSettings& noise, const TerrainMeshSettings& mesh);

		/**
		 * @brief Synchronously erodes applied heights and rebuilds all dependent resources transactionally.
		 * @param settings Seeded droplet recipe in grid-cell/normalized-height units.
		 * @return True on success. Failure preserves applied terrain, recipe and pending work.
		 * @details Explicit, cumulative operation; ordinary rebuilds never repeat erosion.
		 */
		bool applyErosion(const TerrainErosionSettings& settings);
		/**
		 * @brief Queues erosion of a snapshot of applied heights, retaining applied mesh/material/chunk/LOD settings.
		 * @param settings Recipe copied at acceptance; repeated requests do not accumulate pending results.
		 * @return True if accepted. Latest accepted request wins; previous terrain stays live until application.
		 * @thread_safety Owner thread only, as with other generation requests.
		 */
		bool requestErosion(const TerrainErosionSettings& settings);
		/** @brief Gets the last applied erosion recipe, or defaults before any erosion. Not a replay flag. */
		const TerrainErosionSettings& getErosionSettings() const noexcept { return m_erosionSettings; }

		/**
		 * @brief Queues a background heightmap build using the other applied settings.
		 * @param heightmap Samples copied at request time; caller may change them after return.
		 * @param mesh Dimensions/UVs captured for this request.
		 * @return True if accepted, not necessarily applied. A newer accepted request supersedes this one.
		 * @thread_safety Owner thread only; do not call concurrently with rendering/scene updates.
		 */
		bool requestTerrain(const Heightmap& heightmap, const TerrainMeshSettings& mesh);
		/** @brief Queues GPU noise; an unavailable backend fails explicitly and preserves existing work. */
		bool requestNoise(const TerrainNoiseSettings& noise, const TerrainMeshSettings& mesh);
		/** @brief Queues flat sample generation and terrain preparation; invalid input preserves existing work. */
		bool requestFlat(std::uint32_t width, std::uint32_t height, float value, const TerrainMeshSettings& mesh);
		/** @brief Queues image decode and terrain preparation; image I/O happens on the background worker. */
		bool requestHeightmap(const std::filesystem::path& path, const TerrainMeshSettings& mesh);
		/** @brief Queues rebuild of applied heights with captured mesh/material/chunk/LOD settings. */
		bool requestRebuild(const TerrainMeshSettings& mesh, const TerrainMaterialSettings& material,
			const TerrainChunkSettings& chunks, const TerrainLodSettings& lod);
		/** @brief Cancels pending work without waiting; the previous terrain remains active. */
		void cancelGeneration() noexcept;
		/** @brief Gets owner-thread progress/telemetry; only Applied means the new terrain is live. */
		TerrainGenerationStatus getGenerationStatus() const noexcept;

		/** @brief Gets the last applied noise recipe, or defaults if none was applied. */
		const TerrainNoiseSettings& getNoiseSettings() const noexcept { return m_noiseSettings; }

		/**
		 * @brief Applies four-layer material data and rebuilds automatic vertex weights transactionally.
		 * @param settings Validated layers. Disabled settings restore the standard default material.
		 * @return True on success. Failure preserves geometry and applied material settings.
		 */
		bool setMaterialSettings(const TerrainMaterialSettings& settings);
		/** @brief Gets applied surface settings, independent of unapplied Inspector edits. */
		const TerrainMaterialSettings& getMaterialSettings() const noexcept { return m_materialSettings; }
		/** @brief Gets the generated terrain material handle; invalid when layers are disabled. Do not unload externally. */
		MaterialHandle getMaterial() const noexcept { return m_material; }

		/** @brief Queries the latest completed CPU snapshot; nullopt outside its grid or before the first snapshot. */
		std::optional<TerrainSurface> sampleLocalSurface(float x, float z) const noexcept;
		/**
		 * @brief Gets the highest terrain intersection at world XZ, ignoring input Y.
		 * @param position Finite world coordinates. Uses the full GameObject/parent transform.
		 * @return World position and upward geometric normal, or nullopt if no intersection.
		 * @details Uses the latest completed CPU snapshot and its mesh settings; requests the current revision asynchronously.
		 */
		std::optional<TerrainSurface> sampleWorldSurface(const Vector3& position) const noexcept;

		/**
		 * @brief Gets the latest completed CPU height snapshot, requesting the current GPU revision asynchronously.
		 * @return Last completed revision, possibly older than rendering; null if no snapshot is ready.
		 * @details Use the snapshot's mesh settings and revision together with its heightmap.
		 * @thread_safety Owner thread only.
		 */
		std::shared_ptr<const TerrainHeightSnapshot> getHeightSnapshot() const noexcept;
		/**
		 * @brief Gets the latest completed CPU heightmap, or null while the first snapshot is pending.
		 * @details Pointer expires when the cached snapshot changes. Prefer getHeightSnapshot() to retain settings/revision.
		 */
		const Heightmap* getHeightmap() const noexcept;
		/** @brief Queues a snapshot of the current applied revision, allowing an explicit retry after failure. */
		bool requestHeightSnapshot() const noexcept;
		/** @brief Gets progress of the latest explicit CPU height snapshot request. */
		TerrainGenerationStatus getHeightSnapshotStatus() const noexcept;
		/** @brief Gets the applied mesh settings. */
		const TerrainMeshSettings& getSettings() const noexcept { return m_settings; }
		/** @brief Gets the applied terrain revision; compare with TerrainColliderComponent::getSourceRevision(). */
		std::uint64_t getRevision() const noexcept { return m_revision; }
		/**
		 * @brief Repartitions the applied terrain transactionally, including active PhysX shapes.
		 * @param settings Chunk edge in cells (16..1024). Generation remains synchronous.
		 * @return True on success; failure logs an error and preserves applied terrain/collision.
		 */
		bool setChunkSettings(const TerrainChunkSettings& settings);
		/** @brief Gets applied chunk dimensions, independent of Inspector drafts. */
		const TerrainChunkSettings& getChunkSettings() const noexcept { return m_chunkSettings; }
		/**
		 * @brief Gets row-major chunks; references expire after successful regeneration.
		 * @details GPU terrain performs a synchronous metadata readback on first request and caches it.
		 * @return Empty before generation or on logged readback failure.
		 * @thread_safety Main/game thread only.
		 */
		std::span<const TerrainChunk> getChunks() const noexcept;
		/**
		 * @brief Applies opt-in distance LOD transactionally; physics and height queries keep full resolution.
		 * @param settings First transition distance and maximum simplification level.
		 * @return True on success; invalid settings are logged and preserve previous resources.
		 */
		bool setLodSettings(const TerrainLodSettings& settings);
		/** @brief Gets applied LOD settings, independent of Inspector drafts. */
		const TerrainLodSettings& getLodSettings() const noexcept { return m_lodSettings; }
		/** @brief Synchronously rebuilds applied terrain and scatter; failure preserves live data and pending work. */
		bool setVegetationSettings(const TerrainVegetationSettings& settings);
		/** @brief Queues applied-height rebuild and scatter, with latest-accepted-wins and applied-only persistence. */
		bool requestVegetation(const TerrainVegetationSettings& settings);
		/** @brief Gets applied recipes, excluding pending requests and Inspector edits. */
		const TerrainVegetationSettings& getVegetationSettings() const noexcept { return m_vegetationSettings; }
		/** @brief Gets/caches a synchronous CPU compatibility snapshot of applied GPU placement; logs failure and preserves the cache. */
		const TerrainVegetationPlacement& getVegetationPlacement() const;
		/** @brief Returns GPU placement generations without CPU readback. Counts remain GPU-resident. */
		const TerrainGpuVegetationPlacement& getGpuVegetationPlacement() const noexcept { return m_gpuVegetationPlacement; }
		/** @brief Enables or disables editor-only viewport sculpting; this mode is not serialized. */
		void setSculptModeEnabled(bool enabled) noexcept;
		/** @brief Returns whether this Terrain accepts editor sculpt strokes. */
		bool isSculptModeEnabled() const noexcept { return m_sculptModeEnabled; }
		/** @brief Returns the current editor-only brush settings. */
		const TerrainSculptBrush& getSculptBrush() const noexcept { return m_sculptBrush; }
		/**
		 * @brief Begins a local-space stroke without requiring CPU heights for GPU terrain.
		 * @details GPU Flatten captures its first source triangle height on GPU.
		 */
		bool beginSculptStroke(float x, float z);
		/** @brief Adds a local-space point to the active stroke, interpolating stamps to avoid gaps. */
		bool continueSculptStroke(float x, float z);
		/** @brief Breaks stroke interpolation when the pointer leaves the terrain. */
		void breakSculptStroke() noexcept;
		/** @brief Queues one transactional GPU stroke/mesh/topology build; GPU no-op detection preserves the live revision. */
		bool finishSculptStroke();
		/** @brief Discards an uncommitted stroke. */
		void cancelSculptStroke() noexcept;
		/** @brief Returns whether a stroke currently owns temporary height samples. */
		bool isSculptStrokeActive() const noexcept { return m_sculptStrokeActive; }
		/**
		 * @brief Gets immutable index ranges matching getModel(), or null before generation or on logged failure.
		 * @details GPU terrain performs a synchronous metadata readback on first request and caches it.
		 * @thread_safety Main/game thread only.
		 */
		const std::shared_ptr<const TerrainLodSnapshot>& getLodSnapshot() const noexcept;
		/**
		 * @brief Gets the compatibility model, constructing it on demand for GPU terrain.
		 * @return Cached model handle, or an invalid handle before generation or on logged failure.
		 * @details This may synchronously regenerate and read back GPU geometry. Do not unload it externally.
		 * @thread_safety Main/game thread only.
		 */
		ModelHandle getModel() const noexcept;
		/** @brief Sets shadow participation. */
		void setCastShadows(bool value) noexcept { m_castShadows = value; }
		/** @brief Gets shadow participation. */
		bool getCastShadows() const noexcept { return m_castShadows; }
		/** @brief Sets whether the terrain surface receives screen-space reflections. */
		void setReceiveSssr(bool value) noexcept { m_receiveSssr = value; }
		/** @brief Gets whether the terrain surface receives screen-space reflections. */
		bool getReceiveSssr() const noexcept { return m_receiveSssr; }

		/** @brief Gets the version of the embedded terrain payload. */
		std::uint32_t getPayloadVersion() const noexcept override
		{
			return Serialization::CURRENT_TERRAIN_COMPONENT_VERSION;
		}
		/**
		 * @brief Saves the currently applied rendering revision and vegetation references without requiring source images.
		 * @details Waits for its CPU height snapshot on the terrain worker, without pumping frame callbacks.
		 * Pending terrain builds are not saved; snapshot failure is logged and saving fails.
		 */
		bool serializePayload(std::vector<std::uint8_t>& payload) const override;
		/** @brief Restores and validates samples and settings before replacing the terrain. */
		bool deserializePayload(std::uint32_t version, std::span<const std::uint8_t> payload) override;
		/** @brief Copies authoring data into independent generated geometry for Play/duplication. */
		bool copyConfigurationTo(Component& destination) const override;

	protected:
		void onLateUpdate(float deltaTime) override;
		void onImGui() override;
		void onDisable() override;
		void onDestroy() override;

	private:
		friend class GameObjectManager;
		friend class TerrainColliderComponent;
		struct DraftSettings
		{
			TerrainMeshSettings mesh;
			TerrainMaterialSettings material;
			TerrainChunkSettings chunks;
			TerrainLodSettings lod;
			TerrainNoiseSettings noise;
			TerrainErosionSettings erosion;
			TerrainVegetationSettings vegetation;
		};
		void submitRenderData();
		void requestHeightmapImport();
		bool rebuild(const Heightmap& heights, const TerrainMeshSettings& mesh, const TerrainMaterialSettings& surface,
			const TerrainChunkSettings& chunks, const TerrainLodSettings& lod, const TerrainVegetationSettings& vegetation);
		TerrainBuildRequest makeBuildRequest() const;
		bool queueBuild(TerrainBuildRequest request);
		bool applyBuild(TerrainBuildResult&& result, const DraftSettings* submittedDrafts = nullptr,
			const TerrainModelPreparer* prepareModel = nullptr);
		void drawMaterialInspector();
		void requestLayerTexture(std::size_t layer, std::size_t texture);
		void drawVegetationInspector();
		void requestVegetationModel(std::size_t layer);
		bool applySculptStamp(float x, float z);
		bool ensureCpuTopology() const noexcept;
		bool ensureCpuHeightSnapshot(bool wait) const noexcept;
		void cancelHeightSnapshot() const noexcept;

		Heightmap m_heightmap;
		TerrainMeshSettings m_settings;
		TerrainMeshSettings m_editSettings;
		TerrainChunkSettings m_chunkSettings;
		TerrainChunkSettings m_editChunkSettings;
		mutable std::vector<TerrainChunk> m_chunks;
		TerrainLodSettings m_lodSettings;
		TerrainLodSettings m_editLodSettings;
		mutable std::shared_ptr<const TerrainLodSnapshot> m_lodSnapshot;
		std::shared_ptr<TerrainGenerationTask> m_generation;
		mutable std::shared_ptr<TerrainGenerationTask> m_heightGeneration;
		mutable std::shared_ptr<const TerrainHeightSnapshot> m_cpuSnapshot;
		mutable std::uint64_t m_heightRequestedRevision = 0;
		TerrainNoiseSettings m_noiseSettings;
		TerrainNoiseSettings m_editNoiseSettings;
		TerrainErosionSettings m_erosionSettings;
		TerrainErosionSettings m_editErosionSettings;
		TerrainMaterialSettings m_materialSettings;
		TerrainMaterialSettings m_editMaterialSettings;
		TerrainVegetationSettings m_vegetationSettings;
		TerrainVegetationSettings m_editVegetationSettings;
		mutable TerrainVegetationPlacement m_vegetationPlacement;
		TerrainGpuVegetationPlacement m_gpuVegetationPlacement;
		std::array<ModelRenderSubmission, TERRAIN_VEGETATION_LAYERS> m_vegetationSubmissions;
		std::shared_ptr<const TerrainGpuMeshData> m_gpuMesh;
		std::shared_ptr<const TerrainGpuHeightData> m_gpuHeights;
		TerrainSculptBrush m_sculptBrush;
		TerrainSculptBrush m_activeSculptBrush;
		std::optional<TerrainSculptStroke> m_gpuSculptStroke;
		Vector2 m_sculptLastPoint = Vector2::Zero;
		float m_sculptDistanceSinceStamp = 0.0f;
		mutable ModelHandle m_model;
		std::uint64_t m_revision = 0;
		MaterialHandle m_material;
		std::uint32_t m_objectID = 0;
		bool m_castShadows = true;
		bool m_receiveSssr = false;
		bool m_generationFailed = false;
		bool m_sculptModeEnabled = false;
		bool m_sculptStrokeActive = false;
		bool m_sculptHasLastPoint = false;
		bool m_sculptStrokeModified = false;
		int m_flatWidth = 65;
		int m_flatHeight = 65;
		float m_flatValue = 0.0f;
		std::string m_status;
	};
}
