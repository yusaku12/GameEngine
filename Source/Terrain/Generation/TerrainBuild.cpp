#include "Pch.h"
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
		class ScopedBuildMetric
		{
		public:
			ScopedBuildMetric(TerrainBuildMetrics* metrics, const TerrainBuildMetric metric) noexcept
				: m_metrics(metrics), m_metric(metric), m_start(std::chrono::steady_clock::now()) {}
			~ScopedBuildMetric()
			{
				if (m_metrics)
					m_metrics->milliseconds[static_cast<std::size_t>(m_metric)] =
						std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_start).count();
			}
		private:
			TerrainBuildMetrics* m_metrics;
			TerrainBuildMetric m_metric;
			std::chrono::steady_clock::time_point m_start;
		};
	}

	const char* terrainBuildMetricName(const TerrainBuildMetric metric) noexcept
	{
		static constexpr std::array names{ "Source", "Erosion", "Mesh", "Material weights",
			"Chunks", "PhysX cooking", "LOD", "Vegetation" };
		const auto index = static_cast<std::size_t>(metric);
		return index < names.size() ? names[index] : "Invalid metric";
	}

	bool cookTerrainChunks(const ModelResource& model, std::vector<std::shared_ptr<const PhysicsMeshAsset>>& assets,
		const std::atomic<bool>* cancelled)
	{
		if (model.meshes.empty())
		{
			LOG_ERROR("[TerrainCollider] Terrain must contain at least one chunk.");
			return false;
		}
		std::vector<std::shared_ptr<const PhysicsMeshAsset>> replacement;
		replacement.reserve(model.meshes.size());
		for (const auto& mesh : model.meshes)
		{
			if (cancelled && cancelled->load(std::memory_order_acquire))
				return false;
			std::vector<Vector3> vertices;
			vertices.reserve(mesh.vertices.size());
			for (const auto& vertex : mesh.vertices)
				vertices.push_back(vertex.position);
			if (mesh.subMeshes.size() != 1 || mesh.subMeshes[0].indexStart != 0
				|| mesh.subMeshes[0].indexCount > mesh.indices.size())
			{
				LOG_ERROR("[TerrainCollider] Expected the full-resolution chunk in submesh zero.");
				return false;
			}
			auto asset = PhysicsMeshAsset::cookTriangle(vertices,
				std::span(mesh.indices).first(mesh.subMeshes[0].indexCount));
			if (!asset)
				return false;
			replacement.push_back(std::move(asset));
		}
		assets = std::move(replacement);
		return true;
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
		if (!validateTerrainMeshSettings(request.mesh) || !validateTerrainMaterial(request.material)
			|| !validateTerrainChunkSettings(request.chunks) || !validateTerrainLodSettings(request.lod)
			|| !validateTerrainNoiseSettings(request.noise) || !validateTerrainErosionSettings(request.erosion)
			|| !validateTerrainVegetation(request.vegetation, request.mesh))
			return false;
		if (request.collisionReuse && (!request.collision || request.source != TerrainBuildSource::Heightmap
			|| request.applyErosion))
		{
			LOG_ERROR("[TerrainBuild] Collision reuse requires an unchanged-settings heightmap edit.");
			return false;
		}
		if (request.sculptStroke && (request.source != TerrainBuildSource::Heightmap || request.applyErosion
			|| !TerrainGpuMesh::instance().isInitialized()
			|| !validateTerrainSculptBrush(request.sculptStroke->brush) || request.sculptStroke->points.empty()))
		{
			LOG_ERROR("[TerrainBuild] GPU sculpt requires an initialized backend and an unmodified heightmap source.");
			return false;
		}
		if (request.skipUnchangedSculpt && !request.sculptStroke)
		{
			LOG_ERROR("[TerrainBuild] Skipping an unchanged stroke requires a GPU sculpt request.");
			return false;
		}
		if (request.sculptPreviousMesh && (!request.sculptStroke || request.cpuModel))
		{
			LOG_ERROR("[TerrainBuild] Partial GPU mesh updates require a sculpt stroke without a CPU model.");
			return false;
		}
		if (request.gpuNoise && (request.source != TerrainBuildSource::Noise || !TerrainGpuNoise::instance().isAvailable()))
		{
			LOG_ERROR("[TerrainBuild] GPU noise requires a Noise request and an initialized available GPU backend.");
			return false;
		}
		switch (request.source)
		{
		case TerrainBuildSource::Heightmap:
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
		std::shared_ptr<const TerrainGpuHeightData> gpuNoise, gpuSculpt;
		const bool useGpuMesh = TerrainGpuMesh::instance().isInitialized();
		const bool chainedGpuNoise = request.source == TerrainBuildSource::Noise && request.gpuNoise
			&& !request.applyErosion && useGpuMesh;
		if (!enter(TerrainGenerationStage::Source))
			return false;
		{
			ScopedBuildMetric timer(metrics, TerrainBuildMetric::Source);
			if (!validateTerrainBuildRequest(request))
				return false;
			switch (request.source)
			{
			case TerrainBuildSource::Noise:
				if (chainedGpuNoise)
					break;
				if (request.gpuNoise
					? (!enter(TerrainGenerationStage::GpuNoise)
						|| !TerrainGpuNoise::instance().generate(request.noise, request.heightmap, cancelled, stage,
							metrics ? &metrics->gpu : nullptr,
							request.applyErosion ? nullptr : &request.mesh, request.applyErosion ? nullptr : &gpuNoise))
					: !generateTerrainNoiseCpu(request.noise, request.heightmap, cancelled))
					return false;
				break;
			case TerrainBuildSource::Flat:
				if (!request.heightmap.createFlat(request.flatWidth, request.flatHeight, request.flatHeightValue))
					return false;
				break;
			case TerrainBuildSource::Image:
				if (!request.heightmap.loadImage(request.image))
					return false;
				break;
			case TerrainBuildSource::Heightmap:
				break;
			}
		}
		TerrainBuildResult prepared;
		std::optional<TerrainGpuMeshUpdate> meshUpdate;
		if (request.sculptStroke)
		{
			std::optional<TerrainSculptBounds> changed;
			if (!TerrainGpuMesh::instance().sculpt(request.heightmap, request.mesh, *request.sculptStroke,
				request.heightmap, gpuSculpt, cancelled, stage, metrics ? &metrics->gpu : nullptr, &changed,
				request.gpuHeights))
				return false;
			if (!changed && request.skipUnchangedSculpt)
			{
				prepared.unchanged = true;
				prepared.applied = std::move(request);
				if (metrics)
					metrics->completed = true;
				result = std::move(prepared);
				return true;
			}
			if (changed && request.collisionReuse)
			{
				request.collisionReuse->minX = changed->minX;
				request.collisionReuse->minZ = changed->minZ;
				request.collisionReuse->maxX = changed->maxX;
				request.collisionReuse->maxZ = changed->maxZ;
			}
			if (changed && request.sculptPreviousMesh)
				meshUpdate = TerrainGpuMeshUpdate{ request.sculptPreviousMesh, *changed };
		}
		if (request.applyErosion)
		{
			if (!enter(TerrainGenerationStage::Erosion))
				return false;
			ScopedBuildMetric timer(metrics, TerrainBuildMetric::Erosion);
			if (!erodeTerrain(request.heightmap, request.erosion, request.heightmap, cancelled))
				return false;
		}
		if (!enter(TerrainGenerationStage::Mesh))
			return false;
		{
			ScopedBuildMetric timer(metrics, TerrainBuildMetric::Mesh);
			if (useGpuMesh)
			{
				if (chainedGpuNoise && !enter(TerrainGenerationStage::GpuNoise))
					return false;
				bool meshBuilt;
				if (chainedGpuNoise)
					meshBuilt = TerrainGpuMesh::instance().generateFromNoise(request.noise, request.mesh, request.material,
						request.heightmap, prepared.model, prepared.gpuMesh, cancelled, stage,
						metrics ? &metrics->gpu : nullptr, request.cpuModel);
				else if (request.source == TerrainBuildSource::Flat && !request.applyErosion
					&& TerrainGpuNoise::instance().isInitialized())
					meshBuilt = TerrainGpuMesh::instance().generateFromFlat(request.heightmap, request.mesh, request.material,
						prepared.model, prepared.gpuMesh, cancelled, stage, metrics ? &metrics->gpu : nullptr, request.cpuModel);
				else
					meshBuilt = TerrainGpuMesh::instance().generate(request.heightmap, request.mesh, request.material,
						prepared.model, prepared.gpuMesh, cancelled, stage, metrics ? &metrics->gpu : nullptr,
						request.applyErosion ? nullptr : (gpuSculpt ? gpuSculpt.get()
							: (gpuNoise ? gpuNoise.get() : request.gpuHeights.get())), request.cpuModel,
						meshUpdate ? &*meshUpdate : nullptr);
				if (!meshBuilt)
					return false;
			}
			else if (!buildTerrainModel(request.heightmap, request.mesh, prepared.model))
				return false;
		}
		if (!useGpuMesh)
		{
			if (!enter(TerrainGenerationStage::Layers))
				return false;
			ScopedBuildMetric timer(metrics, TerrainBuildMetric::Layers);
			if (!applyTerrainLayerWeights(request.heightmap, request.material, prepared.model))
				return false;
		}
		if (!enter(TerrainGenerationStage::Chunks))
			return false;
		{
			ScopedBuildMetric timer(metrics, TerrainBuildMetric::Chunks);
			prepared.lod = std::make_shared<TerrainLodSnapshot>();
			if (prepared.gpuMesh)
			{
				if (!TerrainGpuMesh::instance().generateChunks(prepared.model, *prepared.gpuMesh,
					request.chunks, request.lod, prepared.chunks, *prepared.lod, cancelled,
					metrics ? &metrics->gpu : nullptr, request.cpuModel))
					return false;
			}
			else if (!partitionTerrainModel(prepared.model,
				request.heightmap.width(), request.heightmap.height(), request.chunks, prepared.chunks))
				return false;
		}
		if (!enter(TerrainGenerationStage::Collision))
			return false;
		if (request.collision)
		{
			ScopedBuildMetric timer(metrics, TerrainBuildMetric::Collision);
			if (prepared.gpuMesh || request.collisionReuse
				? !cookTerrainChunks(request.heightmap, request.mesh, request.chunks, prepared.collision, cancelled,
					request.collisionReuse ? &*request.collisionReuse : nullptr)
				: !cookTerrainChunks(prepared.model, prepared.collision, cancelled))
				return false;
		}
		if (!enter(TerrainGenerationStage::Lod))
			return false;
		{
			ScopedBuildMetric timer(metrics, TerrainBuildMetric::Lod);
			if (!prepared.gpuMesh && !buildTerrainLods(prepared.model, prepared.chunks, request.lod, *prepared.lod))
				return false;
		}
		if (!enter(TerrainGenerationStage::Vegetation))
			return false;
		{
			ScopedBuildMetric timer(metrics, TerrainBuildMetric::Vegetation);
			if (request.vegetation.enabled && TerrainGpuMesh::instance().isVegetationAvailable())
			{
				std::array<std::vector<TerrainVegetationCandidate>, TERRAIN_VEGETATION_LAYERS> candidates;
				for (std::size_t index = 0; index < request.vegetation.layers.size(); ++index)
				{
					const auto& layer = request.vegetation.layers[index];
					if (layer.enabled && !TerrainGpuMesh::instance().generateVegetationCandidates(
						request.heightmap, request.mesh, layer, candidates[index], cancelled,
						metrics ? &metrics->gpu : nullptr,
						prepared.gpuMesh ? prepared.gpuMesh->heights : nullptr))
						return false;
				}
				if (!buildTerrainVegetationFromCandidates(
					request.mesh, request.vegetation, candidates, prepared.vegetation, cancelled))
					return false;
			}
			else if (!buildTerrainVegetation(
				request.heightmap, request.mesh, request.vegetation, prepared.vegetation, cancelled))
				return false;
		}
		if (cancelled && cancelled->load(std::memory_order_acquire))
			return false;
		if (metrics)
		{
			metrics->heightBytes = request.heightmap.samples().size_bytes();
			for (const auto& mesh : prepared.model.meshes)
			{
				metrics->modelVertexBytes += mesh.vertices.size() * sizeof(ModelVertex);
				metrics->modelIndexBytes += mesh.indices.size() * sizeof(std::uint32_t);
			}
			if (prepared.gpuMesh && prepared.gpuMesh->resource)
				metrics->generatedGpuMeshBytes = prepared.gpuMesh->resource->getDescription().Width;
			if (prepared.gpuMesh && prepared.gpuMesh->chunkIndexResource)
				metrics->generatedGpuMeshBytes += prepared.gpuMesh->chunkIndexResource->getDescription().Width;
			if (prepared.gpuMesh && prepared.gpuMesh->chunkMetadataResource)
				metrics->generatedGpuMeshBytes += prepared.gpuMesh->chunkMetadataResource->getDescription().Width;
			metrics->completed = true;
		}
		prepared.applied = std::move(request);
		result = std::move(prepared);
		return true;
	}
}