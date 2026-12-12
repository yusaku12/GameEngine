#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>
#include "Terrain\Data\Heightmap.h"
#include "Terrain\Geometry\TerrainChunks.h"
#include "Terrain\Geometry\TerrainLod.h"
#include "Terrain\Material\TerrainMaterial.h"
#include "Terrain\Geometry\TerrainMeshBuilder.h"
#include "Terrain\Generation\TerrainNoise.h"
#include "Terrain\Generation\TerrainErosion.h"
#include "Terrain\Editing\TerrainSculpt.h"
#include "Terrain\Vegetation\TerrainVegetation.h"

namespace Engine
{
	class TerrainBuildOperation;
	class TerrainBuildExecution;
	class PhysicsMeshAsset;
	struct TerrainGpuMeshData;
	struct TerrainGpuHeightData;

	/** @brief Background request source; all settings are captured when requested. */
	enum class TerrainBuildSource { Heightmap, Noise, Flat, Image };
	/** @brief Stage of a background build. Cancellation is checked between CPU stages and cooked chunks. */
	enum class TerrainGenerationStage
	{
		Idle, Queued, Source, GpuNoise, GpuReadback, Sculpt, Erosion, Mesh, Collision, Vegetation, Ready, Applied, Cancelled, Failed
	};

	/** @brief Worker stages measured in CPU wall time, including any GPU waits performed within them. */
	enum class TerrainBuildMetric : std::size_t
	{
		Source, Mesh, Collision, Vegetation, Count
	};

	/** @brief Logical GPU-to-CPU terrain data transfers, excluding profiling queries. */
	enum class TerrainReadbackKind : std::size_t
	{
		Heights, Vertices, ChunkMetadata, LodIndices, Vegetation, TopologyStatus, Count
	};

	/** @brief Completed readback payloads of one kind. */
	struct TerrainReadbackMetric
	{
		std::uint64_t bytes = 0;
		std::uint32_t count = 0;
	};

	/** @brief Returns the display name for a terrain readback kind. */
	const char* terrainReadbackKindName(TerrainReadbackKind kind) noexcept;

	/** @brief Completed readbacks and optional compute queue timestamps. */
	struct TerrainGpuMetrics
	{
		double milliseconds = 0;                         //!< Readback-related submission waits and CPU copy wall time.
		double submissionWaitMilliseconds = 0;           //!< CPU wall time retiring compute submissions, including those without readback.
		std::uint64_t bytes = 0;                        //!< Completed readback payload bytes.
		std::uint32_t count = 0;                        //!< Completed readback operations.
		std::uint32_t submissionCount = 0;              //!< Completed compute submissions.
		std::uint32_t cpuFenceWaitCount = 0;            //!< Blocking compute fence retirements; zero for normal background builds.
		std::uint32_t completionPollCount = 0;          //!< Worker checks of suspended GPU continuations.
		double completionMilliseconds = 0;             //!< Nonblocking GPU completion latency, not CPU fence waiting.
		double submissionMilliseconds = 0;             //!< CPU wall time in GPU-only queue submission/bookkeeping; may include driver stalls.
		std::array<TerrainReadbackMetric, static_cast<std::size_t>(TerrainReadbackKind::Count)> readbacks{};
		std::optional<double> noiseMilliseconds;        //!< Sum of completed GPU noise timestamps.
		std::optional<double> meshMilliseconds;         //!< Sum of completed GPU mesh timestamps.
		std::optional<double> vegetationMilliseconds;   //!< Sum of completed GPU vegetation timestamps.
		std::optional<double> erosionMilliseconds;      //!< Sum of completed GPU grid erosion timestamps.

		/** @brief Records one completed logical payload and updates its aggregate totals. */
		void recordReadback(TerrainReadbackKind kind, std::uint64_t payloadBytes) noexcept
		{
			auto& item = readbacks[static_cast<std::size_t>(kind)];
			item.bytes += payloadBytes;
			++item.count;
			bytes += payloadBytes;
			++count;
		}
	};

	/** @brief Records a completed terrain payload in optional request-local measurements. */
	void recordTerrainReadback(TerrainReadbackKind kind, std::uint64_t bytes, TerrainGpuMetrics* metrics = nullptr) noexcept;

	/** @brief Per-request measurements, available once the worker has finished. */
	struct TerrainBuildMetrics
	{
		std::array<std::optional<double>, static_cast<std::size_t>(TerrainBuildMetric::Count)> milliseconds{};
		std::array<std::optional<double>, static_cast<std::size_t>(TerrainBuildMetric::Count)> threadCpuMilliseconds{};
		std::uint64_t heightBytes = 0;
		std::uint64_t generatedGpuMeshBytes = 0;
		TerrainGpuMetrics gpu;
		bool completed = false;
	};

	/** @brief Returns the display name for a worker measurement. */
	const char* terrainBuildMetricName(TerrainBuildMetric metric) noexcept;

	/**
	 * @brief Previously cooked collision and the inclusive sample rectangle changed since it was cooked.
	 * @details Assets must correspond to the same grid, mesh transform and chunk settings, and samples
	 * outside the rectangle must be unchanged. Shared border samples affect every adjoining chunk.
	 */
	struct TerrainCollisionReuse
	{
		std::uint32_t minX = 0, minZ = 0, maxX = 0, maxZ = 0;
		std::vector<std::shared_ptr<const PhysicsMeshAsset>> assets;
	};

	/** @brief Immutable CPU boundary snapshot, paired with the mesh settings and applied terrain revision it represents. */
	struct TerrainHeightSnapshot
	{
		Heightmap heightmap;
		TerrainMeshSettings mesh;
		std::uint64_t revision = 0;
	};

	/** @brief Value-only input. Builders never access components, managers, render resources or PhysX actors. */
	struct TerrainBuildRequest
	{
		TerrainBuildSource source = TerrainBuildSource::Heightmap;
		Heightmap heightmap;
		/** @brief Immutable canonical GPU heights for reuse; CPU heightmap may be absent when CPU consumers are disabled. */
		std::shared_ptr<const TerrainGpuHeightData> gpuHeights;
		/** @brief Optional GPU brush stroke applied to the supplied heightmap before building. */
		std::optional<TerrainSculptStroke> sculptStroke;
		/** @brief Previous live GPU grid for an unchanged-settings sculpt update. */
		std::shared_ptr<const TerrainGpuMeshData> sculptPreviousMesh;
		/** @brief Skip a no-op stroke only when all other requested settings already match the live terrain. */
		bool skipUnchangedSculpt = false;
		TerrainNoiseSettings noise;
		TerrainErosionSettings erosion;
		bool applyErosion = false;
		TerrainMeshSettings mesh;
		TerrainMaterialSettings material;
		TerrainChunkSettings chunks;
		TerrainLodSettings lod;
		TerrainVegetationSettings vegetation;
		std::filesystem::path image;
		std::uint32_t flatWidth = 65, flatHeight = 65;
		float flatHeightValue = 0;
		bool collision = false;
		/** @brief Read gpuHeights or supplied CPU heights and cook collision only, without regenerating rendering. */
		bool collisionSnapshotOnly = false;
		/** @brief Reads only the captured GPU height generation, without rebuilding rendering or cooking collision. */
		bool heightSnapshotOnly = false;
		/** @brief Applied revision attached to an explicit height snapshot. */
		std::uint64_t snapshotRevision = 0;
		/** @brief Optional previous collision assets for a heightmap-only edit with unchanged settings. */
		std::optional<TerrainCollisionReuse> collisionReuse;
	};

	/** @brief Prepared result; live resources are replaced separately at a frame barrier. */
	struct TerrainBuildResult
	{
		/** @brief GPU sculpt changed no samples; no other output needs publication. */
		bool unchanged = false;
		/** @brief Whether applied.heightmap contains this generation's CPU heights rather than an unused input. */
		bool cpuHeightsAvailable = true;
		std::shared_ptr<const TerrainHeightSnapshot> heightSnapshot;
		TerrainBuildRequest applied;
		std::vector<std::shared_ptr<const PhysicsMeshAsset>> collision;
		TerrainGpuVegetationPlacement gpuVegetation;
		std::shared_ptr<TerrainGpuMeshData> gpuMesh;
	};

	/** @brief Validates input settings without image I/O, generation or manager registration; logs failures. */
	bool validateTerrainBuildRequest(const TerrainBuildRequest& request);
	/**
	 * @brief Cooks full-resolution chunk triangles directly from a heightmap without a CPU render model.
	 * @param heightmap Applied normalized height samples.
	 * @param mesh Applied terrain dimensions and height transform.
	 * @param chunks Applied chunk settings.
	 * @param assets Replaced only on success.
	 * @param cancelled Optional cancellation flag.
	 * @param reuse Optional prior collision and inclusive changed sample rectangle.
	 * @return False on logged failure or cancellation.
	 * @thread_safety Independent inputs and outputs may be cooked concurrently while PhysX is initialized.
	 */
	bool cookTerrainChunks(const Heightmap& heightmap, const TerrainMeshSettings& mesh,
		const TerrainChunkSettings& chunks, std::vector<std::shared_ptr<const PhysicsMeshAsset>>& assets,
		const std::atomic<bool>* cancelled = nullptr, const TerrainCollisionReuse* reuse = nullptr);
	/**
	 * @brief Prepares terrain and cooked collision, without touching live scene objects or render resources.
	 * @param request Independent input snapshot, including resolved material references.
	 * @param result Receives prepared output on success.
	 * @param cancelled Optional cancellation flag, checked between stages.
	 * @param stage Optional atomic progress stage.
	 * @param metrics Optional worker-only measurements, published by the caller after the build completes.
	 * @return False on logged failure or explicit cancellation; no live terrain is modified.
	 * A successful unchanged sculpt sets result.unchanged instead of rebuilding dependent resources.
	 * @thread_safety Independent requests/results may be built concurrently while PhysX is initialized.
	 * Generation requires initialized GPU backends. CPU height/collision snapshots remain explicit boundaries.
	 * The synchronous wrapper waits for compute completion; the dedicated worker uses resumable completion.
	 */
	bool buildTerrain(TerrainBuildRequest request, TerrainBuildResult& result,
		const std::atomic<bool>* cancelled = nullptr, std::atomic<TerrainGenerationStage>* stage = nullptr,
		TerrainBuildMetrics* metrics = nullptr);
	/**
	 * @brief Builds with resumable GPU completion on the dedicated worker; retains synchronous CPU boundaries.
	 * @details Keep request/result/context alive until done, even after cancellation. A null context preserves synchronous APIs.
	 * @thread_safety Start and resume on the same thread; submitted GPU resources retire before returning.
	 */
	TerrainBuildOperation buildTerrainOperation(TerrainBuildRequest request, TerrainBuildResult& result,
		const std::atomic<bool>* cancelled, std::atomic<TerrainGenerationStage>* stage,
		TerrainBuildMetrics* metrics, TerrainBuildExecution* execution);
}
