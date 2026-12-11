#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include "Assets\Model\Resource\ModelResource.h"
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
	class PhysicsMeshAsset;
	struct TerrainGpuMeshData;
	struct TerrainGpuHeightData;

	/** @brief Background request source; all settings are captured when requested. */
	enum class TerrainBuildSource { Heightmap, Noise, Flat, Image };
	/** @brief Stage of a background build. Cancellation is checked between CPU stages and cooked chunks. */
	enum class TerrainGenerationStage
	{
		Idle, Queued, Source, GpuNoise, GpuReadback, Erosion, Mesh, Layers, Chunks, Collision, Lod, Vegetation, Ready, Applied, Cancelled, Failed
	};

	/** @brief Worker stages measured in CPU wall time, including any GPU waits performed within them. */
	enum class TerrainBuildMetric : std::size_t
	{
		Source, Erosion, Mesh, Layers, Chunks, Collision, Lod, Vegetation, Count
	};

	/** @brief Completed readbacks and optional compute queue timestamps. */
	struct TerrainGpuMetrics
	{
		double milliseconds = 0;                         //!< CPU readback fence wait and copy wall time.
		std::uint64_t bytes = 0;                        //!< Completed readback payload bytes.
		std::uint32_t count = 0;                        //!< Completed readback operations.
		std::uint64_t meshVerticesProcessed = 0;        //!< Grid vertices evaluated by completed mesh dispatches.
		std::uint64_t sculptHeightUploadBytes = 0;      //!< CPU height bytes uploaded for completed GPU strokes.
		std::optional<double> noiseMilliseconds;        //!< Sum of completed GPU noise timestamps.
		std::optional<double> meshMilliseconds;         //!< Sum of completed GPU mesh timestamps.
		std::optional<double> vegetationMilliseconds;   //!< Sum of completed GPU vegetation timestamps.
	};

	/** @brief Per-request measurements, available once the worker has finished. */
	struct TerrainBuildMetrics
	{
		std::array<std::optional<double>, static_cast<std::size_t>(TerrainBuildMetric::Count)> milliseconds{};
		std::uint64_t heightBytes = 0;
		std::uint64_t modelVertexBytes = 0;
		std::uint64_t modelIndexBytes = 0;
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

	/** @brief Value-only input. Builders never access components, managers, render resources or PhysX actors. */
	struct TerrainBuildRequest
	{
		TerrainBuildSource source = TerrainBuildSource::Heightmap;
		Heightmap heightmap;
		/** @brief Optional GPU copy of this exact heightmap and mesh height transform for reuse. */
		std::shared_ptr<const TerrainGpuHeightData> gpuHeights;
		/** @brief Optional GPU brush stroke applied to the supplied heightmap before building. */
		std::optional<TerrainSculptStroke> sculptStroke;
		/** @brief Previous live GPU grid for an unchanged-settings sculpt update. */
		std::shared_ptr<const TerrainGpuMeshData> sculptPreviousMesh;
		/** @brief Skip a no-op stroke only when all other requested settings already match the live terrain. */
		bool skipUnchangedSculpt = false;
		TerrainNoiseSettings noise;
		bool gpuNoise = false;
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
		/** @brief Optional previous collision assets for a heightmap-only edit with unchanged settings. */
		std::optional<TerrainCollisionReuse> collisionReuse;
		/** @brief Retain the CPU render model for compatibility; GPU-backed components disable this. */
		bool cpuModel = true;
	};

	/** @brief Prepared result; live resources are replaced separately at a frame barrier. */
	struct TerrainBuildResult
	{
		/** @brief GPU sculpt changed no samples; no other output needs publication. */
		bool unchanged = false;
		TerrainBuildRequest applied;
		/** @brief Compatibility model, or bounds only when GPU-backed and cpuModel was disabled. */
		ModelResource model;
		std::vector<TerrainChunk> chunks;
		std::shared_ptr<TerrainLodSnapshot> lod;
		std::vector<std::shared_ptr<const PhysicsMeshAsset>> collision;
		TerrainVegetationPlacement vegetation;
		std::shared_ptr<TerrainGpuMeshData> gpuMesh;
	};

	/** @brief Validates input settings without image I/O, generation or manager registration; logs failures. */
	bool validateTerrainBuildRequest(const TerrainBuildRequest& request);
	/**
	 * @brief Cooks only full-resolution submesh-zero triangles into row-major immutable assets.
	 * @param model Generated chunk model, optionally containing LOD index tails.
	 * @param assets Replaced only on success.
	 * @param cancelled Optional cancellation flag checked between chunks.
	 * @return False on logged failure or explicit cancellation.
	 * @thread_safety Independent model/asset pairs may be cooked concurrently while PhysX is initialized.
	 */
	bool cookTerrainChunks(const ModelResource& model, std::vector<std::shared_ptr<const PhysicsMeshAsset>>& assets,
		const std::atomic<bool>* cancelled = nullptr);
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
	 * GPU noise additionally requires an initialized TerrainGpuNoise backend. When initialized, TerrainGpuMesh
	 * builds the grid on the GPU; before renderer initialization the CPU implementation is used. Only the caller
	 * waits for the compute fences.
	 */
	bool buildTerrain(TerrainBuildRequest request, TerrainBuildResult& result,
		const std::atomic<bool>* cancelled = nullptr, std::atomic<TerrainGenerationStage>* stage = nullptr,
		TerrainBuildMetrics* metrics = nullptr);
}
