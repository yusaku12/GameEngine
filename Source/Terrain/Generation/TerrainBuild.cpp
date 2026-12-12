#include "Pch.h"
#include "Terrain\Generation\TerrainBuildOperation.h"
#include "Terrain\Generation\TerrainBuild.h"
#include "Physics\PhysicsMeshAsset.h"
#include "Terrain\Generation\TerrainGpuMesh.h"
#include "Terrain\Generation\TerrainGpuNoise.h"
#include "Core\Logging\Logger.h"
#include "Core\Math\MathTypes.h"

namespace Engine
{
	namespace
	{
		std::optional<std::uint64_t> threadCpuTicks() noexcept
		{
			FILETIME creation{}, exit{}, kernel{}, user{};
			if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user))
			{
				LOG_ERROR("[TerrainBuild] Cannot measure worker CPU time (error {}).", GetLastError());
				return std::nullopt;
			}
			const auto ticks = [](const FILETIME& time)
				{
					return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
				};
			return ticks(kernel) + ticks(user);
		}

		class ScopedBuildMetric
		{
		public:
			ScopedBuildMetric(TerrainBuildMetrics* metrics, const TerrainBuildMetric metric) noexcept
				: m_metrics(metrics), m_metric(metric), m_start(std::chrono::steady_clock::now()),
				m_cpuStart(metrics ? threadCpuTicks() : std::nullopt) {}
			~ScopedBuildMetric()
			{
				if (m_metrics)
				{
					const auto cpuEnd = threadCpuTicks();
					m_metrics->milliseconds[static_cast<std::size_t>(m_metric)] =
						std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_start).count();
					if (m_cpuStart && cpuEnd && *cpuEnd >= *m_cpuStart)
						m_metrics->threadCpuMilliseconds[static_cast<std::size_t>(m_metric)] =
							static_cast<double>(*cpuEnd - *m_cpuStart) / 10000.0;
				}
			}
		private:
			TerrainBuildMetrics* m_metrics;
			TerrainBuildMetric m_metric;
			std::chrono::steady_clock::time_point m_start;
			std::optional<std::uint64_t> m_cpuStart;
		};
	}

	void recordTerrainReadback(const TerrainReadbackKind kind, const std::uint64_t bytes, TerrainGpuMetrics* metrics) noexcept
	{
		if (metrics)
			metrics->recordReadback(kind, bytes);
	}

	const char* terrainBuildMetricName(const TerrainBuildMetric metric) noexcept
	{
		static constexpr std::array names{ "Source", "Mesh", "PhysX cooking", "Vegetation" };
		const auto index = static_cast<std::size_t>(metric);
		return index < names.size() ? names[index] : "Invalid metric";
	}

	const char* terrainReadbackKindName(const TerrainReadbackKind kind) noexcept
	{
		static constexpr std::array names{ "Heights", "Vertices", "Chunk metadata", "LOD indices", "Vegetation", "Topology status" };
		const auto index = static_cast<std::size_t>(kind);
		return index < names.size() ? names[index] : "Invalid readback";
	}

	bool cookTerrainChunks(const Heightmap& heightmap, const TerrainMeshSettings& mesh,
		const TerrainChunkSettings& chunks, std::vector<std::shared_ptr<const PhysicsMeshAsset>>& assets,
		const std::atomic<bool>* cancelled, const TerrainCollisionReuse* reuse)
	{
		const auto width = heightmap.width(), height = heightmap.height();
		if (!validateTerrainMeshSettings(mesh) || !validateTerrainChunkSettings(chunks)
			|| width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| heightmap.samples().size() != static_cast<std::size_t>(width) * height)
		{
			LOG_ERROR("[TerrainCollider] Invalid heightmap or terrain settings.");
			return false;
		}
		const auto columns = (width - 2) / chunks.cellsPerChunk + 1;
		const auto rows = (height - 2) / chunks.cellsPerChunk + 1;
		if (reuse && (reuse->minX > reuse->maxX || reuse->minZ > reuse->maxZ
			|| reuse->maxX >= width || reuse->maxZ >= height
			|| reuse->assets.size() != static_cast<std::size_t>(columns) * rows
			|| !std::ranges::all_of(reuse->assets, [](const auto& asset)
				{ return asset && asset->getType() == PhysicsMeshType::Triangle; })))
		{
			LOG_ERROR("[TerrainCollider] Invalid collision reuse region or assets.");
			return false;
		}
		std::vector<std::shared_ptr<const PhysicsMeshAsset>> replacement;
		replacement.reserve(static_cast<std::size_t>(columns) * rows);
		for (std::uint32_t row = 0; row < rows; ++row)
			for (std::uint32_t column = 0; column < columns; ++column)
			{
				if (cancelled && cancelled->load(std::memory_order_acquire))
					return false;
				const auto originX = column * chunks.cellsPerChunk;
				const auto originZ = row * chunks.cellsPerChunk;
				const auto cellsX = std::min(chunks.cellsPerChunk, width - 1 - originX);
				const auto cellsZ = std::min(chunks.cellsPerChunk, height - 1 - originZ);
				if (reuse && (reuse->maxX < originX || reuse->minX > originX + cellsX
					|| reuse->maxZ < originZ || reuse->minZ > originZ + cellsZ))
				{
					replacement.push_back(reuse->assets[static_cast<std::size_t>(row) * columns + column]);
					continue;
				}
				std::vector<Vector3> vertices;
				vertices.reserve(static_cast<std::size_t>(cellsX + 1) * (cellsZ + 1));
				for (std::uint32_t z = originZ; z <= originZ + cellsZ; ++z)
				{
					if (cancelled && cancelled->load(std::memory_order_acquire))
						return false;
					for (std::uint32_t x = originX; x <= originX + cellsX; ++x)
					{
						const float u = static_cast<float>(x) / static_cast<float>(width - 1);
						const float v = static_cast<float>(z) / static_cast<float>(height - 1);
						const float y = mesh.heightOffset
							+ heightmap.samples()[static_cast<std::size_t>(z) * width + x] * mesh.heightScale;
						vertices.emplace_back((u - 0.5f) * mesh.sizeX, y, (v - 0.5f) * mesh.sizeZ);
					}
				}
				std::vector<std::uint32_t> indices;
				if (!buildTerrainGridIndices(cellsX + 1, cellsZ + 1, indices))
					return false;
				auto asset = PhysicsMeshAsset::cookTriangle(vertices, indices);
				if (!asset)
					return false;
				replacement.push_back(std::move(asset));
			}
		assets = std::move(replacement);
		return true;
	}

	bool validateTerrainBuildRequest(const TerrainBuildRequest& request)
	{
		if (request.collisionSnapshotOnly || request.heightSnapshotOnly)
		{
			if (request.collisionSnapshotOnly != request.heightSnapshotOnly
				&& (request.collisionSnapshotOnly ? request.collision : !request.collision)
				&& request.source == TerrainBuildSource::Heightmap
				&& !request.sculptStroke && !request.applyErosion
				&& validateTerrainMeshSettings(request.mesh) && validateTerrainChunkSettings(request.chunks))
				return true;
			LOG_ERROR("[TerrainBuild] Invalid CPU snapshot request.");
			return false;
		}
		if (!TerrainGpuMesh::instance().isInitialized())
		{
			LOG_ERROR("[TerrainBuild] Terrain generation requires an initialized GPU backend.");
			return false;
		}
		if (!validateTerrainMeshSettings(request.mesh) || !validateTerrainMaterial(request.material)
			|| !validateTerrainChunkSettings(request.chunks) || !validateTerrainLodSettings(request.lod)
			|| !validateTerrainNoiseSettings(request.noise) || !validateTerrainErosionSettings(request.erosion)
			|| !validateTerrainVegetation(request.vegetation, request.mesh))
			return false;
		if (request.vegetation.enabled && !TerrainGpuMesh::instance().isVegetationAvailable())
		{
			LOG_ERROR("[TerrainBuild] Terrain vegetation requires available GPU pipelines.");
			return false;
		}
		if (request.collisionReuse && (!request.collision || request.source != TerrainBuildSource::Heightmap
			|| request.applyErosion))
		{
			LOG_ERROR("[TerrainBuild] Collision reuse requires an unchanged-settings heightmap edit.");
			return false;
		}
		if (request.sculptStroke && (request.source != TerrainBuildSource::Heightmap || request.applyErosion
			|| !request.gpuHeights || !validateTerrainSculptBrush(request.sculptStroke->brush)
			|| request.sculptStroke->points.empty()))
		{
			LOG_ERROR("[TerrainBuild] GPU sculpt requires an applied GPU height generation and an unmodified source.");
			return false;
		}
		if (request.skipUnchangedSculpt && !request.sculptStroke)
		{
			LOG_ERROR("[TerrainBuild] Skipping an unchanged stroke requires a GPU sculpt request.");
			return false;
		}
		if (request.sculptPreviousMesh && !request.sculptStroke)
		{
			LOG_ERROR("[TerrainBuild] Partial GPU mesh updates require a sculpt stroke.");
			return false;
		}
		if ((request.source == TerrainBuildSource::Noise || request.source == TerrainBuildSource::Flat)
			&& !TerrainGpuNoise::instance().isAvailable())
		{
			LOG_ERROR("[TerrainBuild] Noise and flat generation require an available GPU height backend.");
			return false;
		}
		switch (request.source)
		{
		case TerrainBuildSource::Heightmap:
			if (request.gpuHeights && request.gpuHeights->width >= 2 && request.gpuHeights->height >= 2
				&& request.gpuHeights->width <= Heightmap::MAX_DIMENSION
				&& request.gpuHeights->height <= Heightmap::MAX_DIMENSION)
				return true;
			if (request.heightmap.width() >= 2 && request.heightmap.width() <= Heightmap::MAX_DIMENSION
				&& request.heightmap.height() >= 2 && request.heightmap.height() <= Heightmap::MAX_DIMENSION
				&& request.heightmap.samples().size() == static_cast<std::size_t>(request.heightmap.width()) * request.heightmap.height())
				return true;
			break;
		case TerrainBuildSource::Noise:
			return true;
		case TerrainBuildSource::Flat:
			if (request.flatWidth >= 2 && request.flatWidth <= Heightmap::MAX_DIMENSION
				&& request.flatHeight >= 2 && request.flatHeight <= Heightmap::MAX_DIMENSION
				&& std::isfinite(request.flatHeightValue) && request.flatHeightValue >= 0 && request.flatHeightValue <= 1)
				return true;
			break;
		case TerrainBuildSource::Image:
			if (!request.image.empty())
				return true;
			break;
		}
		LOG_ERROR("[TerrainBuild] Invalid terrain source, flat grid or image path.");
		return false;
	}

	bool buildTerrain(TerrainBuildRequest request, TerrainBuildResult& result,
		const std::atomic<bool>* cancelled, std::atomic<TerrainGenerationStage>* stage, TerrainBuildMetrics* metrics)
	{
		return buildTerrainOperation(std::move(request), result, cancelled, stage, metrics, nullptr).finishSynchronously();
	}

	TerrainBuildOperation buildTerrainOperation(TerrainBuildRequest request, TerrainBuildResult& result,
		const std::atomic<bool>* cancelled, std::atomic<TerrainGenerationStage>* stage, TerrainBuildMetrics* metrics,
		TerrainBuildExecution* execution)
	{
		if (metrics)
			*metrics = {};
		const auto enter = [&](const TerrainGenerationStage value)
			{
				if (cancelled && cancelled->load(std::memory_order_acquire))
					return false;
				if (stage)
					stage->store(value, std::memory_order_relaxed);
				return true;
			};
		if (!enter(TerrainGenerationStage::Source))
			co_return false;
		TerrainBuildResult prepared;
		{
			ScopedBuildMetric timer(metrics, TerrainBuildMetric::Source);
			if (!validateTerrainBuildRequest(request))
				co_return false;
			if (request.collisionSnapshotOnly || request.heightSnapshotOnly)
			{
				if (request.gpuHeights && !TerrainGpuMesh::instance().readHeightSnapshot(
					*request.gpuHeights, request.heightmap, metrics ? &metrics->gpu : nullptr))
					co_return false;
			}
			else if (request.source == TerrainBuildSource::Flat)
			{
				if (!request.heightmap.createFlat(request.flatWidth, request.flatHeight, request.flatHeightValue))
					co_return false;
			}
			else if (request.source == TerrainBuildSource::Image && !request.heightmap.loadImage(request.image))
				co_return false;
		}
		if (request.heightSnapshotOnly)
		{
			prepared.heightSnapshot = std::make_shared<TerrainHeightSnapshot>(
				std::move(request.heightmap), request.mesh, request.snapshotRevision);
			if (metrics)
			{
				metrics->heightBytes = prepared.heightSnapshot->heightmap.samples().size_bytes();
				metrics->completed = true;
			}
			result = std::move(prepared);
			co_return enter(TerrainGenerationStage::Ready);
		}
		if (request.collisionSnapshotOnly)
		{
			if (!enter(TerrainGenerationStage::Collision))
				co_return false;
			ScopedBuildMetric timer(metrics, TerrainBuildMetric::Collision);
			if (!cookTerrainChunks(request.heightmap, request.mesh, request.chunks, prepared.collision,
				cancelled, request.collisionReuse ? &*request.collisionReuse : nullptr)
				|| !enter(TerrainGenerationStage::Ready))
				co_return false;
			if (metrics)
				metrics->heightBytes = request.heightmap.samples().size_bytes();
		}
		else
		{
			prepared.cpuHeightsAvailable = !request.applyErosion && !request.sculptStroke && !request.gpuHeights
				&& (request.source == TerrainBuildSource::Heightmap || request.source == TerrainBuildSource::Image);
			if (!enter(TerrainGenerationStage::Mesh))
				co_return false;
			{
				ScopedBuildMetric timer(metrics, TerrainBuildMetric::Mesh);
				bool modified = false;
				if (!(co_await TerrainGpuMesh::instance().generateOperation(request, prepared.gpuMesh,
					modified, execution, cancelled, stage, metrics ? &metrics->gpu : nullptr)))
					co_return false;
				if (request.sculptStroke && !modified && request.skipUnchangedSculpt)
				{
					prepared.unchanged = true;
					prepared.gpuMesh.reset();
					request.heightmap = Heightmap{};
					prepared.applied = std::move(request);
					if (metrics)
						metrics->completed = true;
					result = std::move(prepared);
					co_return true;
				}
			}
			if (!enter(TerrainGenerationStage::Vegetation))
				co_return false;
			if (request.vegetation.enabled)
			{
				ScopedBuildMetric timer(metrics, TerrainBuildMetric::Vegetation);
				if (!(co_await TerrainGpuMesh::instance().generateVegetationOperation(prepared.gpuMesh->heights,
					request.mesh, request.vegetation, prepared.gpuVegetation, cancelled, metrics ? &metrics->gpu : nullptr,
					execution)))
					co_return false;
			}
			if (metrics)
			{
				metrics->heightBytes = prepared.cpuHeightsAvailable ? request.heightmap.samples().size_bytes() : 0;
				for (const auto& resource : { prepared.gpuMesh->resource, prepared.gpuMesh->chunkIndexResource })
					if (resource)
						metrics->generatedGpuMeshBytes += resource->getDescription().Width;
				if (prepared.gpuMesh->chunkMetadataResource)
					metrics->generatedGpuMeshBytes += prepared.gpuMesh->chunkMetadataResource->getDescription().Width;
			}
			if (!prepared.cpuHeightsAvailable)
				request.heightmap = Heightmap{};
		}
		if (cancelled && cancelled->load(std::memory_order_acquire))
			co_return false;
		if (metrics)
			metrics->completed = true;
		prepared.applied = std::move(request);
		result = std::move(prepared);
		co_return true;
	}
}
