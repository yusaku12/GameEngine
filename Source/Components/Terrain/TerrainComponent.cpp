#include "Pch.h"
#include "Components\Terrain\TerrainComponent.h"
#include "Assets\Material\MaterialManager.h"
#include "Assets\Model\ModelManager.h"
#include "Core\GameObject\ComponentRegistry.h"
#include "Core\GameObject\GameObject.h"
#include "Core\Profiling\FrameProfiler.h"
#include "Core\Scene\SceneManager.h"
#include "Core\Serialization\SerializationVersions.h"
#include "Core\System\Dialog.h"
#include "Core\Threading\MainThreadDispatcher.h"
#include "Editor\Assets\AssetActions.h"
#include "Generated\FlatBuffers\TerrainComponent_generated.h"
#include "Graphics\Renderer\ModelRenderSubmission.h"
#include "Terrain\Serialization\TerrainMaterialSerialization.h"
#include "Terrain\Generation\TerrainGpuMesh.h"
#include <limits>
#include <new>
#include "Graphics\Texture\TextureManager.h"
#include "Components\Physics\Collider\TerrainColliderComponent.h"
#include <imgui.h>
#include "Core\Logging\Logger.h"
#include "Core\Math\MathTypes.h"
#include "Core\Math\Transform.h"
#include "Core\GameObject\Component.h"

namespace Engine
{
	namespace
	{
		const auto terrainType = ComponentRegistry::instance().registerType<TerrainComponent>(
			"Terrain", false, false, true);

		bool isTerrainTexturePath(const std::filesystem::path& path)
		{
			std::wstring extension = path.extension().wstring();
			std::transform(extension.begin(), extension.end(), extension.begin(),
				[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
			static constexpr std::array<std::wstring_view, 8> extensions{
				L".png", L".jpg", L".jpeg", L".tga", L".bmp", L".tif", L".tiff", L".dds"
			};
			return std::find(extensions.begin(), extensions.end(), extension) != extensions.end();
		}

		bool isTerrainModelPath(const std::filesystem::path& path)
		{
			std::wstring extension = path.extension().wstring();
			std::transform(extension.begin(), extension.end(), extension.begin(),
				[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
			return extension == L".model" || extension == L".mdl";
		}

		struct PendingTerrainResources
		{
			MaterialHandle material;
			~PendingTerrainResources()
			{
				if (material.isValid())
					MaterialManager::instance().unload(material);
			}
		};
	}

	TerrainComponent::TerrainComponent()
		: m_objectID(allocateModelRenderObjectID())
	{
		m_heightmap.createFlat(65, 65);
	}

	TerrainComponent::~TerrainComponent()
	{
		cancelGeneration();
		cancelHeightSnapshot();
		if (m_model.isValid())
			ModelManager::instance().unload(m_model);
		if (m_material.isValid())
			MaterialManager::instance().unload(m_material);
	}

	void TerrainComponent::cancelHeightSnapshot() const noexcept
	{
		if (m_heightGeneration)
			m_heightGeneration->cancel();
	}

	TerrainGenerationStatus TerrainComponent::getHeightSnapshotStatus() const noexcept
	{
		return m_heightGeneration ? m_heightGeneration->status() : TerrainGenerationStatus{};
	}

	bool TerrainComponent::requestHeightSnapshot() const noexcept
	{
		try
		{
			if (!m_gpuHeights)
			{
				m_cpuSnapshot = std::make_shared<TerrainHeightSnapshot>(m_heightmap, m_settings, m_revision);
				return true;
			}
			TerrainBuildRequest request;
			request.gpuHeights = m_gpuHeights;
			request.mesh = m_settings;
			request.heightSnapshotOnly = true;
			request.snapshotRevision = m_revision;
			const auto revision = m_revision;
			auto task = TerrainGenerationQueue::instance().submit(std::move(request),
				[this, revision](TerrainBuildResult&& result)
				{
					if (m_revision != revision || !result.heightSnapshot)
					{
						LOG_WARNING("[Terrain] Discarding obsolete CPU height snapshot revision {}.", revision);
						return false;
					}
					m_cpuSnapshot = std::move(result.heightSnapshot);
					return true;
				});
			if (!task)
				return false;
			cancelHeightSnapshot();
			m_heightGeneration = std::move(task);
			m_heightRequestedRevision = revision;
			LOG_INFO("[Terrain] CPU height snapshot queued for revision {}.", revision);
			return true;
		}
		catch (const std::exception& exception)
		{
			LOG_ERROR("[Terrain] Cannot queue CPU height snapshot: {}.", exception.what());
			return false;
		}
	}

	bool TerrainComponent::ensureCpuHeightSnapshot(const bool wait) const noexcept
	{
		if (m_cpuSnapshot && m_cpuSnapshot->revision == m_revision)
			return true;
		if (!m_heightGeneration || m_heightRequestedRevision != m_revision
			|| m_heightGeneration->status().stage == TerrainGenerationStage::Cancelled)
			if (!requestHeightSnapshot())
				return false;
		if (!m_gpuHeights)
			return m_cpuSnapshot && m_cpuSnapshot->revision == m_revision;
		const auto snapshot = m_heightGeneration->heightSnapshot(wait);
		if (snapshot && snapshot->revision == m_revision)
			m_cpuSnapshot = snapshot;
		if (wait && (!m_cpuSnapshot || m_cpuSnapshot->revision != m_revision))
			LOG_ERROR("[Terrain] CPU height snapshot failed for revision {}.", m_revision);
		return m_cpuSnapshot && m_cpuSnapshot->revision == m_revision;
	}

	std::shared_ptr<const TerrainHeightSnapshot> TerrainComponent::getHeightSnapshot() const noexcept
	{
		ensureCpuHeightSnapshot(false);
		return m_cpuSnapshot;
	}

	const Heightmap* TerrainComponent::getHeightmap() const noexcept
	{
		const auto snapshot = getHeightSnapshot();
		return snapshot ? &snapshot->heightmap : nullptr;
	}

	ModelHandle TerrainComponent::getModel() const noexcept
	{
		if (m_model.isValid() || !m_gpuMesh)
			return m_model;
		try
		{
			if (!ensureCpuHeightSnapshot(true))
				return {};
			ModelResource model;
			std::shared_ptr<TerrainGpuMeshData> gpu;
			std::vector<TerrainChunk> chunks;
			TerrainLodSnapshot lod;
			auto& backend = TerrainGpuMesh::instance();
			if (!backend.generate(m_cpuSnapshot->heightmap, m_settings, m_materialSettings, model, gpu)
				|| !gpu
				|| !backend.generateChunks(model, *gpu, m_chunkSettings, m_lodSettings, chunks, lod))
			{
				LOG_ERROR("[Terrain] Cannot generate the requested compatibility model.");
				return {};
			}
			m_model = ModelManager::instance().create(std::move(model));
			if (!m_model.isValid())
				LOG_ERROR("[Terrain] Cannot register the requested compatibility model.");
			return m_model;
		}
		catch (const std::exception& exception)
		{
			LOG_ERROR("[Terrain] Cannot generate the requested compatibility model: {}.", exception.what());
			return {};
		}
	}

	bool TerrainComponent::ensureCpuTopology() const noexcept
	{
		if (!m_gpuMesh || m_lodSnapshot)
			return true;
		try
		{
			std::vector<TerrainChunk> chunks;
			auto lod = std::make_shared<TerrainLodSnapshot>();
			if (!TerrainGpuMesh::instance().readChunkMetadata(*m_gpuMesh, m_chunkSettings, chunks, *lod))
			{
				LOG_ERROR("[Terrain] Cannot read the requested compatibility topology.");
				return false;
			}
			m_chunks = std::move(chunks);
			m_lodSnapshot = std::move(lod);
			return true;
		}
		catch (const std::exception& exception)
		{
			LOG_ERROR("[Terrain] Cannot create the requested compatibility topology: {}.", exception.what());
			return false;
		}
	}

	std::span<const TerrainChunk> TerrainComponent::getChunks() const noexcept
	{
		return ensureCpuTopology() ? std::span<const TerrainChunk>(m_chunks) : std::span<const TerrainChunk>{};
	}

	const std::shared_ptr<const TerrainLodSnapshot>& TerrainComponent::getLodSnapshot() const noexcept
	{
		ensureCpuTopology();
		return m_lodSnapshot;
	}

	bool TerrainComponent::setTerrain(const Heightmap& heightmap, const TerrainMeshSettings& settings)
	{
		return rebuild(heightmap, settings, m_materialSettings, m_chunkSettings, m_lodSettings, m_vegetationSettings);
	}

	bool TerrainComponent::setMaterialSettings(const TerrainMaterialSettings& settings)
	{
		return rebuild(m_heightmap, m_settings, settings, m_chunkSettings, m_lodSettings, m_vegetationSettings);
	}

	bool TerrainComponent::setChunkSettings(const TerrainChunkSettings& settings)
	{
		return rebuild(m_heightmap, m_settings, m_materialSettings, settings, m_lodSettings, m_vegetationSettings);
	}

	bool TerrainComponent::setLodSettings(const TerrainLodSettings& settings)
	{
		return rebuild(m_heightmap, m_settings, m_materialSettings, m_chunkSettings, settings, m_vegetationSettings);
	}

	bool TerrainComponent::setVegetationSettings(const TerrainVegetationSettings& settings)
	{
		return rebuild(m_heightmap, m_settings, m_materialSettings, m_chunkSettings, m_lodSettings, settings);
	}

	const TerrainVegetationPlacement& TerrainComponent::getVegetationPlacement() const
	{
		bool requiresSnapshot = false;
		for (std::size_t index = 0; index < m_gpuVegetationPlacement.size(); ++index)
			requiresSnapshot = requiresSnapshot || (m_gpuVegetationPlacement[index] && !m_vegetationPlacement[index]);
		if (requiresSnapshot && !TerrainGpuMesh::instance().readVegetationSnapshot(m_gpuVegetationPlacement, m_vegetationPlacement))
			LOG_ERROR("[TerrainVegetation] Cannot obtain explicit CPU placement snapshot; cache unchanged.");
		return m_vegetationPlacement;
	}

	bool TerrainComponent::requestVegetation(const TerrainVegetationSettings& settings)
	{
		auto request = makeBuildRequest();
		request.heightmap = m_heightmap;
		request.gpuHeights = m_gpuHeights;
		request.vegetation = settings;
		return queueBuild(std::move(request));
	}

	bool TerrainComponent::rebuild(const Heightmap& heightmap, const TerrainMeshSettings& settings,
		const TerrainMaterialSettings& surface, const TerrainChunkSettings& chunkSettings, const TerrainLodSettings& lodSettings,
		const TerrainVegetationSettings& vegetation)
	{
		cancelSculptStroke();
		auto request = makeBuildRequest();
		request.heightmap = heightmap;
		if (&heightmap == &m_heightmap)
			request.gpuHeights = m_gpuHeights;
		request.mesh = settings;
		request.material = surface;
		request.chunks = chunkSettings;
		request.lod = lodSettings;
		request.vegetation = vegetation;
		if (!resolveTerrainMaterialTextures(request.material))
			return false;
		TerrainBuildResult result;
		if (!buildTerrain(std::move(request), result) || !applyBuild(std::move(result)))
			return false;
		cancelGeneration();
		return true;
	}

	TerrainBuildRequest TerrainComponent::makeBuildRequest() const
	{
		TerrainBuildRequest request;
		request.mesh = m_settings;
		request.material = m_materialSettings;
		request.chunks = m_chunkSettings;
		request.lod = m_lodSettings;
		request.noise = m_noiseSettings;
		request.erosion = m_erosionSettings;
		request.vegetation = m_vegetationSettings;
		request.collision = getGameObject() && getGameObject()->hasComponent<TerrainColliderComponent>();
		return request;
	}

	bool TerrainComponent::requestTerrain(const Heightmap& heightmap, const TerrainMeshSettings& mesh)
	{
		auto request = makeBuildRequest();
		request.heightmap = heightmap;
		request.mesh = mesh;
		return queueBuild(std::move(request));
	}

	bool TerrainComponent::requestNoise(const TerrainNoiseSettings& noise, const TerrainMeshSettings& mesh)
	{
		auto request = makeBuildRequest();
		request.source = TerrainBuildSource::Noise;
		request.noise = noise;
		request.mesh = mesh;
		return queueBuild(std::move(request));
	}

	bool TerrainComponent::requestFlat(const std::uint32_t width, const std::uint32_t height, const float value,
		const TerrainMeshSettings& mesh)
	{
		auto request = makeBuildRequest();
		request.source = TerrainBuildSource::Flat;
		request.flatWidth = width;
		request.flatHeight = height;
		request.flatHeightValue = value;
		request.mesh = mesh;
		return queueBuild(std::move(request));
	}

	bool TerrainComponent::requestHeightmap(const std::filesystem::path& path, const TerrainMeshSettings& mesh)
	{
		auto request = makeBuildRequest();
		request.source = TerrainBuildSource::Image;
		request.image = path;
		request.mesh = mesh;
		return queueBuild(std::move(request));
	}

	bool TerrainComponent::requestRebuild(const TerrainMeshSettings& mesh, const TerrainMaterialSettings& material,
		const TerrainChunkSettings& chunks, const TerrainLodSettings& lod)
	{
		auto request = makeBuildRequest();
		request.heightmap = m_heightmap;
		request.gpuHeights = m_gpuHeights;
		request.mesh = mesh;
		request.material = material;
		request.chunks = chunks;
		request.lod = lod;
		return queueBuild(std::move(request));
	}

	bool TerrainComponent::queueBuild(TerrainBuildRequest request)
	{
		cancelSculptStroke();
		if (!validateTerrainBuildRequest(request) || !resolveTerrainMaterialTextures(request.material))
			return false;
		const DraftSettings drafts{ m_editSettings, m_editMaterialSettings, m_editChunkSettings, m_editLodSettings,
			m_editNoiseSettings, m_editErosionSettings, m_editVegetationSettings };
		auto task = TerrainGenerationQueue::instance().submitPrepared(std::move(request),
			[this, drafts](TerrainBuildResult&& result, const TerrainModelPreparer& prepareModel)
			{
				std::string success = "Background terrain applied.";
				std::string failure = "Background apply failed; previous terrain preserved. See log.";
				const bool applied = applyBuild(std::move(result), &drafts, &prepareModel);
				m_status = applied ? std::move(success) : std::move(failure);
				return applied;
			});
		if (!task)
			return false;
		cancelGeneration();
		m_generation = std::move(task);
		m_status = "Background terrain queued; previous terrain remains active.";
		return true;
	}

	void TerrainComponent::cancelGeneration() noexcept
	{
		if (m_generation && m_generation->status().pending())
			m_generation->cancel();
	}

	TerrainGenerationStatus TerrainComponent::getGenerationStatus() const noexcept
	{
		return m_generation ? m_generation->status() : TerrainGenerationStatus{};
	}

	bool TerrainComponent::applyErosion(const TerrainErosionSettings& settings)
	{
		cancelSculptStroke();
		auto request = makeBuildRequest();
		request.heightmap = m_heightmap;
		request.gpuHeights = m_gpuHeights;
		request.applyErosion = true;
		request.erosion = settings;
		if (!resolveTerrainMaterialTextures(request.material))
			return false;
		TerrainBuildResult result;
		if (!buildTerrain(std::move(request), result) || !applyBuild(std::move(result)))
			return false;
		cancelGeneration();
		return true;
	}

	bool TerrainComponent::requestErosion(const TerrainErosionSettings& settings)
	{
		auto request = makeBuildRequest();
		request.heightmap = m_heightmap;
		request.gpuHeights = m_gpuHeights;
		request.applyErosion = true;
		request.erosion = settings;
		return queueBuild(std::move(request));
	}

	void TerrainComponent::setSculptModeEnabled(const bool enabled) noexcept
	{
		if (!enabled)
			cancelSculptStroke();
		m_sculptModeEnabled = enabled;
	}

	bool TerrainComponent::beginSculptStroke(const float x, const float z)
	{
		if (!m_sculptModeEnabled || !isEnabled() || getGenerationStatus().pending())
			return false;
		if (!validateTerrainSculptBrush(m_sculptBrush) || m_settings.heightScale <= 0.0f)
		{
			LOG_ERROR("[TerrainSculpt] Sculpting requires a valid brush and positive terrain height scale.");
			return false;
		}
		if (!TerrainGpuMesh::instance().isInitialized() || !m_gpuHeights)
		{
			LOG_ERROR("[TerrainSculpt] GPU sculpt requires an applied GPU terrain generation.");
			return false;
		}
		TerrainSculptBounds bounds;
		if (!terrainSculptBounds(m_gpuHeights->width, m_gpuHeights->height, m_settings, m_sculptBrush, x, z, bounds))
			return false;
		m_gpuSculptStroke.emplace();
		m_activeSculptBrush = m_sculptBrush;
		m_gpuSculptStroke->brush = m_activeSculptBrush;
		m_gpuSculptStroke->captureFlattenTarget = m_activeSculptBrush.mode == TerrainSculptMode::Flatten;
		m_sculptStrokeActive = true;
		m_sculptHasLastPoint = true;
		m_sculptStrokeModified = false;
		m_sculptDistanceSinceStamp = 0.0f;
		m_sculptLastPoint = Vector2(x, z);
		if (!applySculptStamp(x, z))
		{
			cancelSculptStroke();
			return false;
		}
		return true;
	}

	bool TerrainComponent::continueSculptStroke(const float x, const float z)
	{
		if (!m_sculptStrokeActive || !std::isfinite(x) || !std::isfinite(z))
			return false;
		if (x < -m_settings.sizeX * 0.5f || x > m_settings.sizeX * 0.5f
			|| z < -m_settings.sizeZ * 0.5f || z > m_settings.sizeZ * 0.5f)
		{
			breakSculptStroke();
			return false;
		}
		const Vector2 point(x, z);
		if (!m_sculptHasLastPoint)
		{
			m_sculptLastPoint = point;
			m_sculptHasLastPoint = true;
			m_sculptDistanceSinceStamp = 0.0f;
			return applySculptStamp(x, z);
		}
		const Vector2 segment = point - m_sculptLastPoint;
		const float distance = segment.Length();
		if (!std::isfinite(distance))
		{
			LOG_ERROR("[TerrainSculpt] Stroke distance is not finite.");
			cancelSculptStroke();
			return false;
		}
		const float spacing = std::max(m_activeSculptBrush.radius * 0.25f, 0.01f);
		if (distance > spacing * 8192.0f)
		{
			LOG_WARNING("[TerrainSculpt] Pointer moved too far in one frame; stroke interpolation was restarted.");
			m_sculptLastPoint = point;
			m_sculptDistanceSinceStamp = 0.0f;
			return applySculptStamp(x, z);
		}
		if (distance > 0.0f)
		{
			float travelled = 0.0f;
			float remaining = distance;
			while (m_sculptDistanceSinceStamp + remaining >= spacing)
			{
				const float step = spacing - m_sculptDistanceSinceStamp;
				travelled += step;
				const Vector2 stampPoint = m_sculptLastPoint + segment * (travelled / distance);
				if (!applySculptStamp(stampPoint.x, stampPoint.y))
				{
					cancelSculptStroke();
					return false;
				}
				remaining -= step;
				m_sculptDistanceSinceStamp = 0.0f;
			}
			m_sculptDistanceSinceStamp += remaining;
		}
		m_sculptLastPoint = point;
		return true;
	}

	void TerrainComponent::breakSculptStroke() noexcept
	{
		m_sculptHasLastPoint = false;
		m_sculptDistanceSinceStamp = 0.0f;
	}

	bool TerrainComponent::finishSculptStroke()
	{
		if (!m_sculptStrokeActive)
			return false;
		if (m_sculptHasLastPoint && m_sculptDistanceSinceStamp > 0.0f
			&& !applySculptStamp(m_sculptLastPoint.x, m_sculptLastPoint.y))
		{
			cancelSculptStroke();
			return false;
		}
		m_sculptStrokeActive = false;
		m_sculptHasLastPoint = false;
		if (!m_sculptStrokeModified)
		{
			m_gpuSculptStroke.reset();
			return true;
		}
		TerrainCollisionReuse reuse;
		const auto width = m_gpuHeights->width;
		const auto height = m_gpuHeights->height;
		reuse.minX = width;
		reuse.minZ = height;
		for (const auto& point : m_gpuSculptStroke->points)
		{
			TerrainSculptBounds bounds;
			if (!terrainSculptBounds(width, height, m_settings,
				m_activeSculptBrush, point.x, point.z, bounds))
			{
				cancelSculptStroke();
				return false;
			}
			reuse.minX = std::min(reuse.minX, bounds.minX);
			reuse.minZ = std::min(reuse.minZ, bounds.minZ);
			reuse.maxX = std::max(reuse.maxX, bounds.maxX);
			reuse.maxZ = std::max(reuse.maxZ, bounds.maxZ);
		}
		if (reuse.minX == width)
		{
			m_gpuSculptStroke.reset();
			return true;
		}
		bool queued = false;
		try
		{
			auto request = makeBuildRequest();
			request.sculptStroke = std::move(m_gpuSculptStroke);
			request.skipUnchangedSculpt = true;
			request.sculptPreviousMesh = m_gpuMesh;
			request.gpuHeights = m_gpuHeights;
			if (auto* object = getGameObject())
				if (const auto* collider = object->getComponent<TerrainColliderComponent>();
					collider && collider->m_sourceRevision == m_revision && !collider->m_assets.empty())
				{
					reuse.assets = collider->m_assets;
					request.collisionReuse = std::move(reuse);
				}
			queued = queueBuild(std::move(request));
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TerrainSculpt] Cannot allocate the terrain rebuild request.");
		}
		if (!queued)
		{
			m_status = "Sculpt stroke failed; previous terrain preserved. See log.";
			return false;
		}
		m_status = "Sculpt stroke queued; previous terrain remains active until applied.";
		return true;
	}

	void TerrainComponent::cancelSculptStroke() noexcept
	{
		m_sculptStrokeActive = false;
		m_sculptHasLastPoint = false;
		m_sculptStrokeModified = false;
		m_sculptDistanceSinceStamp = 0.0f;
		m_gpuSculptStroke.reset();
	}

	bool TerrainComponent::applySculptStamp(const float x, const float z)
	{
		if (!m_gpuSculptStroke || !m_gpuHeights)
		{
			LOG_ERROR("[TerrainSculpt] Cannot stamp without an active GPU stroke and applied heights.");
			return false;
		}
		TerrainSculptBounds bounds;
		if (!terrainSculptBounds(m_gpuHeights->width, m_gpuHeights->height, m_settings,
			m_activeSculptBrush, x, z, bounds))
			return false;
		if (m_activeSculptBrush.strength == 0)
			return true;
		try
		{
			m_gpuSculptStroke->points.push_back({ x, z });
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TerrainSculpt] Cannot allocate the GPU stroke.");
			return false;
		}
		m_sculptStrokeModified = true;
		return true;
	}

	bool TerrainComponent::applyBuild(TerrainBuildResult&& result, const DraftSettings* submittedDrafts,
		const TerrainModelPreparer* prepareModel)
	{
		if (result.unchanged)
			return true;
		auto& request = result.applied;
		auto* collider = getGameObject() ? getGameObject()->getComponent<TerrainColliderComponent>() : nullptr;
		if (request.collision != (collider != nullptr))
		{
			LOG_ERROR("[Terrain] Collider presence changed during generation; request generation again.");
			return false;
		}
		const bool updateMesh = !submittedDrafts || m_editSettings == submittedDrafts->mesh;
		const bool updateMaterial = !submittedDrafts || m_editMaterialSettings == submittedDrafts->material;
		const bool updateChunks = !submittedDrafts || m_editChunkSettings == submittedDrafts->chunks;
		const bool updateLod = !submittedDrafts || m_editLodSettings == submittedDrafts->lod;
		const bool updateNoise = !submittedDrafts || m_editNoiseSettings == submittedDrafts->noise;
		const bool updateErosion = !submittedDrafts || m_editErosionSettings == submittedDrafts->erosion;
		const bool updateVegetation = !submittedDrafts || m_editVegetationSettings == submittedDrafts->vegetation;
		if (!result.gpuMesh || !result.gpuMesh->heights)
		{
			LOG_ERROR("[Terrain] Terrain application requires a completed GPU generation.");
			return false;
		}
		const auto width = result.gpuMesh->gridWidth;
		if (width < 2)
		{
			LOG_ERROR("[Terrain] Invalid terrain width during application.");
			return false;
		}
		const auto height = result.gpuMesh->vertexCount / width;
		const auto columns = (width - 2) / request.chunks.cellsPerChunk + 1;
		const auto rows = (height - 2) / request.chunks.cellsPerChunk + 1;
		if (!result.gpuMesh->chunkIndexResource || !result.gpuMesh->chunkIndexResource->get()
			|| result.gpuMesh->chunkCount != columns * rows)
		{
			LOG_ERROR("[Terrain] GPU chunk topology does not match the chunk metadata.");
			return false;
		}
		if (m_revision == (std::numeric_limits<std::uint64_t>::max)())
		{
			LOG_ERROR("[Terrain] Terrain generation revision exhausted.");
			return false;
		}
		const auto revision = m_revision + 1;
		std::shared_ptr<const TerrainHeightSnapshot> cpuSnapshot;
		if (result.cpuHeightsAvailable)
			cpuSnapshot = std::make_shared<TerrainHeightSnapshot>(request.heightmap, request.mesh, revision);
		std::array<ModelRenderSubmission, TERRAIN_VEGETATION_LAYERS> vegetationSubmissions;
		for (std::size_t index = 0; index < vegetationSubmissions.size(); ++index)
		{
			const auto& layer = request.vegetation.layers[index];
			if (!request.vegetation.enabled || !layer.enabled)
				continue;
			auto& submission = vegetationSubmissions[index];
			submission.model = ModelManager::instance().load(layer.modelPath);
			submission.modelSnapshot = ModelManager::instance().get(submission.model);
			if (!submission.modelSnapshot || submission.modelSnapshot->skeleton || submission.modelSnapshot->skeletonAssetGuid.isValid())
			{
				LOG_ERROR("[TerrainVegetation] Cannot load static model: {}", layer.modelPath.string());
				return false;
			}
			submission.gpuVegetation = result.gpuVegetation[index];
			if (submission.gpuVegetation)
			{
				const auto& bounds = submission.modelSnapshot->boundingBox;
				const float padding = (Vector3(bounds.Center).Length() + Vector3(bounds.Extents).Length())
					* layer.maximumScale + std::abs(layer.heightOffset);
				if (!std::isfinite(padding))
				{
					LOG_ERROR("[TerrainVegetation] Model bounds cannot produce finite GPU vegetation culling bounds.");
					return false;
				}
				const float low = std::min(request.mesh.heightOffset, request.mesh.heightOffset + request.mesh.heightScale);
				const float high = std::max(request.mesh.heightOffset, request.mesh.heightOffset + request.mesh.heightScale);
				submission.worldBounds.Center = { 0, (low + high) * 0.5f, 0 };
				submission.worldBounds.Extents = { request.mesh.sizeX * 0.5f + padding,
					(high - low) * 0.5f + padding, request.mesh.sizeZ * 0.5f + padding };
			}
			auto snapshots = std::make_shared<std::vector<std::shared_ptr<const MaterialAsset>>>();
			for (const auto& slot : submission.modelSnapshot->materialSlots)
			{
				const auto handle = MaterialManager::instance().findByGuid(slot.defaultMaterialGuid);
				auto snapshot = MaterialManager::instance().get(handle);
				if (!snapshot)
				{
					LOG_ERROR("[TerrainVegetation] Model material slot cannot be resolved: {}", slot.name);
					return false;
				}
				submission.materials.push_back(handle);
				snapshots->push_back(std::move(snapshot));
			}
			if (submission.materials.empty())
			{
				const auto handle = MaterialManager::instance().getDefaultMaterial();
				submission.materials.push_back(handle);
				snapshots->push_back(MaterialManager::instance().get(handle));
			}
			if (submission.gpuVegetation && std::ranges::any_of(*snapshots, [](const auto& material)
				{ return !material || material->renderState.surfaceType == MaterialSurfaceType::Transparent; }))
			{
				LOG_ERROR("[TerrainVegetation] GPU vegetation supports only Opaque/AlphaTest materials; previous terrain preserved.");
				return false;
			}
			submission.materialSnapshots = std::move(snapshots);
			submission.objectID = m_objectID;
			submission.castShadows = layer.castShadows;
		}
		TerrainVegetationSettings editVegetation;
		if (updateVegetation)
			editVegetation = request.vegetation;
		TerrainMaterialSettings editMaterialSettings;
		if (updateMaterial)
			editMaterialSettings = request.material;
		MaterialAsset material;
		if (request.material.enabled)
		{
			material.name = "Terrain Layers";
			material.terrain = request.material;
		}
		PendingTerrainResources pending;
		if (request.material.enabled)
		{
			pending.material = MaterialManager::instance().create(std::move(material));
			if (!pending.material.isValid())
			{
				LOG_ERROR("[Terrain] Cannot register generated terrain material.");
				return false;
			}
		}
		if (prepareModel)
		{
			if (!*prepareModel)
			{
				LOG_ERROR("[Terrain] A renderer preparation callback is required for GPU-backed background builds.");
				return false;
			}
			if (!(*prepareModel)(ModelHandle{}, result.gpuMesh))
			{
				LOG_ERROR("[Terrain] Renderer model preparation failed; previous terrain is preserved.");
				return false;
			}
		}
		const ModelHandle previous = m_model;
		const MaterialHandle previousMaterial = m_material;
		if (collider)
		{
			TerrainBuildRequest snapshot;
			snapshot.gpuHeights = result.gpuMesh->heights;
			snapshot.mesh = request.mesh;
			snapshot.chunks = request.chunks;
			snapshot.collisionReuse = std::move(request.collisionReuse);
			if (!collider->queueSnapshot(std::move(snapshot), revision))
			{
				LOG_ERROR("[Terrain] Cannot queue collision snapshot; previous terrain is preserved.");
				return false;
			}
		}
		cancelHeightSnapshot();
		m_heightGeneration.reset();
		if (cpuSnapshot)
		{
			m_heightmap = std::move(request.heightmap);
			m_cpuSnapshot = std::move(cpuSnapshot);
		}
		else
			m_heightmap = Heightmap{};
		m_settings = request.mesh;
		m_chunkSettings = request.chunks;
		m_chunks.clear();
		m_lodSettings = request.lod;
		m_lodSnapshot.reset();
		m_model = {};
		m_material = std::exchange(pending.material, MaterialHandle{});
		m_materialSettings = std::move(request.material);
		m_vegetationSettings = std::move(request.vegetation);
		m_vegetationPlacement = {};
		m_gpuVegetationPlacement = std::move(result.gpuVegetation);
		m_vegetationSubmissions = std::move(vegetationSubmissions);
		m_gpuHeights = result.gpuMesh->heights;
		m_gpuMesh = std::move(result.gpuMesh);
		m_revision = revision;
		if (updateVegetation)
			m_editVegetationSettings = std::move(editVegetation);
		if (updateMesh)
			m_editSettings = request.mesh;
		if (updateChunks)
			m_editChunkSettings = request.chunks;
		if (updateLod)
			m_editLodSettings = request.lod;
		if (updateMaterial)
			m_editMaterialSettings = std::move(editMaterialSettings);
		if (request.source == TerrainBuildSource::Noise)
		{
			m_noiseSettings = request.noise;
			if (updateNoise)
				m_editNoiseSettings = request.noise;
		}
		if (request.applyErosion)
		{
			m_erosionSettings = request.erosion;
			if (updateErosion)
				m_editErosionSettings = request.erosion;
		}
		m_generationFailed = false;
		if (previous.isValid())
			ModelManager::instance().unload(previous);
		if (previousMaterial.isValid())
			MaterialManager::instance().unload(previousMaterial);
		return true;
	}

	std::optional<TerrainSurface> TerrainComponent::sampleLocalSurface(const float x, const float z) const noexcept
	{
		const auto snapshot = getHeightSnapshot();
		return snapshot ? sampleTerrainSurface(snapshot->heightmap, snapshot->mesh, x, z) : std::nullopt;
	}

	std::optional<TerrainSurface> TerrainComponent::sampleWorldSurface(const Vector3& position) const noexcept
	{
		const auto snapshot = getHeightSnapshot();
		return snapshot ? sampleTerrainSurfaceWorld(snapshot->heightmap, snapshot->mesh,
			getGameObject() ? getGameObject()->getWorldMatrix() : Matrix::Identity, position) : std::nullopt;
	}

	void TerrainComponent::onDestroy()
	{
		cancelGeneration();
		cancelHeightSnapshot();
		cancelSculptStroke();
		if (auto* object = getGameObject())
			if (auto* collider = object->getComponent<TerrainColliderComponent>())
				collider->detachTerrain();
	}

	void TerrainComponent::onDisable()
	{
		cancelGeneration();
		cancelHeightSnapshot();
		cancelSculptStroke();
	}

	bool TerrainComponent::serializePayload(std::vector<std::uint8_t>& payload) const
	{
		if (!ensureCpuHeightSnapshot(true))
			return false;
		const auto& heightmap = m_cpuSnapshot->heightmap;
		flatbuffers::FlatBufferBuilder builder;
		const auto samples = heightmap.samples();
		const auto noise = Serialization::CreateTerrainNoiseSettings(builder,
			static_cast<std::uint8_t>(m_noiseSettings.mode), m_noiseSettings.seed,
			m_noiseSettings.width, m_noiseSettings.height, m_noiseSettings.frequency,
			m_noiseSettings.offsetX, m_noiseSettings.offsetZ, m_noiseSettings.octaves,
			m_noiseSettings.persistence, m_noiseSettings.lacunarity);
		flatbuffers::Offset<Serialization::TerrainMaterialData> surface;
		if (!Serialization::writeTerrainMaterial(builder, m_materialSettings, surface))
			return false;
		const auto lod = Serialization::CreateTerrainLodSettings(builder,
			m_lodSettings.enabled, m_lodSettings.maxLevel, m_lodSettings.distance);
		const auto erosion = Serialization::CreateTerrainErosionSettings(builder, m_erosionSettings.seed,
			m_erosionSettings.droplets, m_erosionSettings.maxLifetime, m_erosionSettings.radius,
			m_erosionSettings.inertia, m_erosionSettings.capacity, m_erosionSettings.minSlope,
			m_erosionSettings.depositRate, m_erosionSettings.erosionRate, m_erosionSettings.evaporation,
			m_erosionSettings.gravity, m_erosionSettings.initialWater, m_erosionSettings.initialSpeed);
		std::vector<flatbuffers::Offset<Serialization::TerrainVegetationLayer>> vegetationLayers;
		for (const auto& layer : m_vegetationSettings.layers)
			vegetationLayers.push_back(Serialization::CreateTerrainVegetationLayer(builder, layer.enabled,
				builder.CreateString(layer.modelPath.generic_string()), layer.seed, layer.density, layer.minimumSpacing,
				layer.maxInstances, layer.minimumHeight, layer.maximumHeight, layer.minimumSlope, layer.maximumSlope,
				layer.minimumScale, layer.maximumScale, layer.heightOffset, layer.alignToNormal, layer.castShadows));
		const auto vegetation = Serialization::CreateTerrainVegetationSettings(builder, m_vegetationSettings.enabled,
			builder.CreateVector(vegetationLayers));
		const auto root = Serialization::CreateTerrainComponentPayload(builder,
			heightmap.width(), heightmap.height(), builder.CreateVector(samples.data(), samples.size()),
			m_settings.sizeX, m_settings.sizeZ, m_settings.heightScale, m_settings.heightOffset,
			m_settings.uvRepeatX, m_settings.uvRepeatZ, m_castShadows, noise, surface,
			m_chunkSettings.cellsPerChunk, lod, erosion, vegetation, m_receiveSssr);
		Serialization::FinishTerrainComponentPayloadBuffer(builder, root);
		payload.assign(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
		return true;
	}

	bool TerrainComponent::deserializePayload(const std::uint32_t version,
		const std::span<const std::uint8_t> payload)
	{
		flatbuffers::Verifier verifier(payload.data(), payload.size());
		if (version != Serialization::CURRENT_TERRAIN_COMPONENT_VERSION || payload.size() < 8
			|| !Serialization::VerifyTerrainComponentPayloadBuffer(verifier))
		{
			LOG_ERROR("[Terrain] Invalid terrain payload or version.");
			return false;
		}
		const auto* source = Serialization::GetTerrainComponentPayload(payload.data());
		const auto* samples = source->samples();
		TerrainNoiseSettings noise;
		if (const auto* saved = source->noise_settings())
		{
			noise = { static_cast<TerrainNoiseMode>(saved->mode()), saved->seed(), saved->width(), saved->height(),
				saved->frequency(), saved->offset_x(), saved->offset_z(), saved->octaves(),
				saved->persistence(), saved->lacunarity() };
		}
		else
		{
			LOG_ERROR("[Terrain] Payload is missing noise authoring settings.");
			return false;
		}
		if (!validateTerrainNoiseSettings(noise))
			return false;
		TerrainMaterialSettings surface;
		if (!source->material_settings()
			|| !Serialization::readTerrainMaterial(source->material_settings(), surface))
		{
			LOG_ERROR("[Terrain] Payload is missing material settings.");
			return false;
		}
		TerrainLodSettings lod;
		const auto* savedLod = source->lod_settings();
		if (!savedLod)
		{
			LOG_ERROR("[Terrain] Payload is missing LOD settings.");
			return false;
		}
		lod = { savedLod->enabled(), savedLod->max_level(), savedLod->distance() };
		TerrainErosionSettings erosion;
		const auto* savedErosion = source->erosion_settings();
		if (!savedErosion)
		{
			LOG_ERROR("[Terrain] Payload is missing erosion settings.");
			return false;
		}
		erosion = { savedErosion->seed(), savedErosion->droplets(), savedErosion->max_lifetime(), savedErosion->radius(),
			savedErosion->inertia(), savedErosion->capacity(), savedErosion->min_slope(), savedErosion->deposit_rate(),
			savedErosion->erosion_rate(), savedErosion->evaporation(), savedErosion->gravity(), savedErosion->initial_water(),
			savedErosion->initial_speed() };
		if (!validateTerrainErosionSettings(erosion))
			return false;
		TerrainVegetationSettings vegetation;
		const auto* savedVegetation = source->vegetation_settings();
		if (!savedVegetation || !savedVegetation->layers()
			|| savedVegetation->layers()->size() != TERRAIN_VEGETATION_LAYERS)
		{
			LOG_ERROR("[TerrainVegetation] Payload must contain exactly four vegetation layers.");
			return false;
		}
		vegetation.enabled = savedVegetation->enabled();
		for (std::size_t index = 0; index < vegetation.layers.size(); ++index)
		{
			const auto* item = savedVegetation->layers()->Get(static_cast<flatbuffers::uoffset_t>(index));
			if (!item)
			{
				LOG_ERROR("[TerrainVegetation] Missing serialized vegetation layer.");
				return false;
			}
			auto& layer = vegetation.layers[index];
			layer.enabled = item->enabled();
			if (item->model_path())
				layer.modelPath = std::filesystem::path(item->model_path()->str());
			layer.seed = item->seed();
			layer.density = item->density();
			layer.minimumSpacing = item->minimum_spacing();
			layer.maxInstances = item->max_instances();
			layer.minimumHeight = item->minimum_height();
			layer.maximumHeight = item->maximum_height();
			layer.minimumSlope = item->minimum_slope();
			layer.maximumSlope = item->maximum_slope();
			layer.minimumScale = item->minimum_scale();
			layer.maximumScale = item->maximum_scale();
			layer.heightOffset = item->height_offset();
			layer.alignToNormal = item->align_to_normal();
			layer.castShadows = item->cast_shadows();
		}
		Heightmap heightmap;
		if (!heightmap.assign(source->width(), source->height(), { samples->data(), samples->size() })
			|| !rebuild(heightmap, { source->size_x(), source->size_z(), source->height_scale(),
				source->height_offset(), source->uv_repeat_x(), source->uv_repeat_z() }, surface,
				{ source->chunk_cells() }, lod, vegetation))
			return false;
		m_castShadows = source->cast_shadows();
		m_receiveSssr = source->receive_sssr();
		m_noiseSettings = noise;
		m_editNoiseSettings = noise;
		m_erosionSettings = erosion;
		m_editErosionSettings = erosion;
		return true;
	}

	bool TerrainComponent::generateNoise(const TerrainNoiseSettings& noise, const TerrainMeshSettings& mesh)
	{
		if (!validateTerrainNoiseSettings(noise) || !validateTerrainMeshSettings(mesh))
			return false;
		cancelSculptStroke();
		auto request = makeBuildRequest();
		request.source = TerrainBuildSource::Noise;
		request.noise = noise;
		request.mesh = mesh;
		if (!resolveTerrainMaterialTextures(request.material))
			return false;
		TerrainBuildResult result;
		if (!buildTerrain(std::move(request), result) || !applyBuild(std::move(result)))
			return false;
		cancelGeneration();
		return true;
	}

	bool TerrainComponent::copyConfigurationTo(Component& destination) const
	{
		auto* target = dynamic_cast<TerrainComponent*>(&destination);
		if (target == nullptr)
		{
			LOG_ERROR("[Terrain] Clone type mismatch.");
			return false;
		}
		if (!ensureCpuHeightSnapshot(true)
			|| !target->rebuild(m_cpuSnapshot->heightmap, m_settings, m_materialSettings,
				m_chunkSettings, m_lodSettings, m_vegetationSettings))
			return false;
		target->m_castShadows = m_castShadows;
		target->m_receiveSssr = m_receiveSssr;
		target->m_noiseSettings = m_noiseSettings;
		target->m_editNoiseSettings = m_noiseSettings;
		target->m_erosionSettings = m_erosionSettings;
		target->m_editErosionSettings = m_erosionSettings;
		return true;
	}

	void TerrainComponent::onLateUpdate([[maybe_unused]] const float deltaTime)
	{
		submitRenderData();
	}

	void TerrainComponent::submitRenderData()
	{
		if (getGameObject() == nullptr)
			return;
		if (!m_gpuMesh)
		{
			if (getGenerationStatus().pending())
				return;
			if (m_generationFailed)
				return;
			if (!setTerrain(m_heightmap, m_settings))
			{
				m_generationFailed = true;
				m_status = "Terrain generation failed. Apply settings to retry.";
				return;
			}
		}
		ModelRenderSubmission submission;
		submission.terrainGpuMesh = m_gpuMesh;
		submission.materials.push_back(m_materialSettings.enabled
			? m_material : MaterialManager::instance().getDefaultMaterial());
		if (m_materialSettings.enabled)
		{
			submission.materialSnapshot = MaterialManager::instance().get(m_material);
			if (submission.materialSnapshot == nullptr)
			{
				LOG_ERROR("[Terrain] Generated material was unloaded externally.");
				return;
			}
		}
		submission.worldMatrix = getGameObject()->getWorldMatrix();
		submission.terrainGpuMesh->localBounds.Transform(submission.worldBounds, submission.worldMatrix);
		submission.objectID = m_objectID;
		submission.layer = getGameObject()->getLayer();
		submission.castShadows = m_castShadows;
		submission.receiveSssr = m_receiveSssr;
		ModelRenderSubmissionQueue::instance().submit(std::move(submission));
		for (const auto& vegetation : m_vegetationSubmissions)
		{
			if (!vegetation.gpuVegetation)
				continue;
			auto instances = vegetation;
			instances.worldMatrix = getGameObject()->getWorldMatrix();
			vegetation.worldBounds.Transform(instances.worldBounds, instances.worldMatrix);
			instances.layer = getGameObject()->getLayer();
			ModelRenderSubmissionQueue::instance().submit(std::move(instances));
		}
	}

	void TerrainComponent::requestHeightmapImport()
	{
		const GameObject* object = getGameObject();
		if (object == nullptr)
			return;
		const ObjectGUID objectGuid = object->getGUID();
		const auto componentID = m_objectID;
		const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
		MainThreadDispatcher::instance().post([objectGuid, componentID, ownerWindow]
			{
				static constexpr std::array filters = {
					FileDialogFilter{ L"Heightmap Images", L"*.png;*.tif;*.tiff;*.bmp" },
				};
				std::vector<std::filesystem::path> paths;
				const DialogResult result = Dialog::openFile(paths, L"Import Heightmap",
					std::filesystem::path(L"Assets"), filters, false, ownerWindow);

				SceneManager& manager = SceneManager::instance();
				GameObject* target = manager.getActiveScene() != nullptr
					? manager.getActiveScene()->find(objectGuid) : nullptr;
				if (target == nullptr)
					target = manager.getPersistentScene()->find(objectGuid);
				auto* terrain = target != nullptr ? target->getComponent<TerrainComponent>() : nullptr;
				if (terrain == nullptr || terrain->m_objectID != componentID || result == DialogResult::Cancel)
					return;
				if (result != DialogResult::Ok || paths.empty())
				{
					terrain->m_status = "Heightmap dialog failed.";
					LOG_ERROR("[Terrain] Heightmap file dialog failed.");
					return;
				}
				if (!terrain->requestHeightmap(paths.front(), terrain->m_editSettings))
				{
					terrain->m_status = "Heightmap import failed; previous terrain preserved. See log.";
					return;
				}
			});
	}

	void TerrainComponent::requestLayerTexture(const std::size_t layer, const std::size_t texture)
	{
		const GameObject* object = getGameObject();
		if (object == nullptr)
			return;
		const ObjectGUID objectGuid = object->getGUID();
		const auto componentID = m_objectID;
		const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
		MainThreadDispatcher::instance().post([objectGuid, componentID, ownerWindow, layer, texture]
			{
				static constexpr std::array filters = {
					FileDialogFilter{ L"Terrain Textures", L"*.png;*.jpg;*.jpeg;*.tga;*.bmp;*.tif;*.tiff;*.dds" },
				};
				std::vector<std::filesystem::path> paths;
				const DialogResult result = Dialog::openFile(paths, L"Select Terrain Layer Texture",
					std::filesystem::path(L"Assets"), filters, false, ownerWindow);
				SceneManager& manager = SceneManager::instance();
				GameObject* target = manager.getActiveScene() != nullptr
					? manager.getActiveScene()->find(objectGuid) : nullptr;
				if (target == nullptr)
					target = manager.getPersistentScene()->find(objectGuid);
				auto* terrain = target != nullptr ? target->getComponent<TerrainComponent>() : nullptr;
				if (terrain == nullptr || terrain->m_objectID != componentID || result == DialogResult::Cancel)
					return;
				if (result != DialogResult::Ok || paths.empty())
				{
					LOG_ERROR("[Terrain] Layer texture file dialog failed.");
					terrain->m_status = "Texture dialog failed. See log.";
					return;
				}
				const AssetGUID guid = TextureManager::instance().registerAssetPath(paths.front());
				if (!guid.isValid())
				{
					LOG_ERROR("[Terrain] Cannot register selected layer texture.");
					terrain->m_status = "Texture registration failed. See log.";
					return;
				}
				auto& settings = terrain->m_editMaterialSettings.layers[layer];
				const std::array references = {
					std::pair{ &settings.baseColorTexture, &settings.baseColorPath },
					std::pair{ &settings.normalTexture, &settings.normalPath },
					std::pair{ &settings.metallicRoughnessTexture, &settings.metallicRoughnessPath },
				};
				*references[texture].first = guid;
				*references[texture].second = TextureManager::instance().getAssetPath(guid);
				terrain->m_status = "Texture selected. Apply Terrain Material to update the surface.";
			});
	}

	void TerrainComponent::requestVegetationModel(const std::size_t layer)
	{
		const auto* object = getGameObject();
		if (!object || layer >= TERRAIN_VEGETATION_LAYERS)
			return;
		const auto guid = object->getGUID();
		const auto componentID = m_objectID;
		const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
		MainThreadDispatcher::instance().post([guid, componentID, ownerWindow, layer]
			{
				static constexpr std::array filters{ FileDialogFilter{ L"Static Model Asset", L"*.model;*.mdl" } };
				std::vector<std::filesystem::path> paths;
				const auto result = Dialog::openFile(paths, L"Select Vegetation Model", std::filesystem::path(L"Assets"),
					filters, false, ownerWindow);
				auto& manager = SceneManager::instance();
				auto* target = manager.getActiveScene() ? manager.getActiveScene()->find(guid) : nullptr;
				if (!target)
					target = manager.getPersistentScene()->find(guid);
				auto* terrain = target ? target->getComponent<TerrainComponent>() : nullptr;
				if (!terrain || terrain->m_objectID != componentID || result == DialogResult::Cancel)
					return;
				if (result != DialogResult::Ok || paths.empty())
				{
					LOG_ERROR("[TerrainVegetation] Model selection dialog failed.");
					terrain->m_status = "Vegetation model dialog failed. See log.";
					return;
				}
				terrain->m_editVegetationSettings.layers[layer].modelPath = paths.front();
				terrain->m_status = "Model selected. Apply Vegetation to scatter.";
			});
	}

	void TerrainComponent::drawVegetationInspector()
	{
		if (!ImGui::CollapsingHeader("Terrain Vegetation"))
			return;
		ImGui::Checkbox("Enable Vegetation", &m_editVegetationSettings.enabled);
		ImGui::TextWrapped("Static .model/.mdl assets only; +Y up, origin at root. Local-space density/spacing, "
			"normalized height and slope in degrees. Up to 100000 candidates / 25000 instances per layer. "
			"Spacing is per layer. No plant collision or wind. Terrain changes automatically re-scatter applied recipes.");
		for (std::size_t index = 0; index < TERRAIN_VEGETATION_LAYERS; ++index)
		{
			ImGui::PushID(static_cast<int>(index));
			const std::string label = "Vegetation Layer " + std::to_string(index);
			if (ImGui::TreeNode(label.c_str()))
			{
				auto& layer = m_editVegetationSettings.layers[index];
				ImGui::Checkbox("Enabled", &layer.enabled);
				ImGui::TextWrapped("Model: %s", layer.modelPath.empty() ? "(none)" : layer.modelPath.string().c_str());
				ImGui::Button("Drop .model/.mdl here", ImVec2(-1.0f, 0.0f));
				std::filesystem::path droppedModelPath;
				if (Editor::AssetActions::acceptAssetDrop(droppedModelPath))
				{
					if (!isTerrainModelPath(droppedModelPath))
						m_status = "Only serialized .model and .mdl assets can be used for vegetation.";
					else
					{
						layer.modelPath = std::move(droppedModelPath);
						m_status = "Vegetation model selected. Apply Vegetation to scatter.";
					}
				}
				if (ImGui::Button("Select Model..."))
					requestVegetationModel(index);
				ImGui::InputScalar("Vegetation Seed", ImGuiDataType_U32, &layer.seed);
				ImGui::DragFloat("Density / Local Area", &layer.density, 0.001f, 0, 100, "%.4f");
				ImGui::DragFloat("Minimum Spacing", &layer.minimumSpacing, 0.1f, 0.1f, 10000);
				ImGui::InputScalar("Maximum Instances (1..25000)", ImGuiDataType_U32, &layer.maxInstances);
				ImGui::SliderFloat("Minimum Height", &layer.minimumHeight, 0, 1);
				ImGui::SliderFloat("Maximum Height", &layer.maximumHeight, 0, 1);
				ImGui::SliderFloat("Minimum Slope", &layer.minimumSlope, 0, 90);
				ImGui::SliderFloat("Maximum Slope", &layer.maximumSlope, 0, 90);
				ImGui::DragFloat("Minimum Scale", &layer.minimumScale, 0.01f, 0.001f, 1000);
				ImGui::DragFloat("Maximum Scale", &layer.maximumScale, 0.01f, 0.001f, 1000);
				ImGui::DragFloat("Root Offset", &layer.heightOffset, 0.01f, -1000, 1000);
				ImGui::Checkbox("Align To Surface Normal", &layer.alignToNormal);
				ImGui::Checkbox("Vegetation Cast Shadows", &layer.castShadows);
				const auto& placement = m_vegetationPlacement[index];
				if (m_gpuVegetationPlacement[index])
				{
					ImGui::TextUnformatted("Applied Instances: GPU-resident count (no readback)");
					ImGui::Text("GPU Instance Capacity: %u", m_gpuVegetationPlacement[index]->capacity);
				}
				else
					ImGui::Text("Applied Instances: %zu", placement ? placement->size() : 0);
				ImGui::TreePop();
			}
			ImGui::PopID();
		}
		if (ImGui::Button("Apply Vegetation"))
			m_status = requestVegetation(m_editVegetationSettings)
			? "Vegetation scatter queued." : "Vegetation request failed; previous terrain preserved. See log.";
		ImGui::SameLine();
		if (ImGui::Button("Reset Vegetation Draft"))
			m_editVegetationSettings = TerrainVegetationSettings{};
	}

	void TerrainComponent::drawMaterialInspector()
	{
		if (!ImGui::CollapsingHeader("Terrain Material Layers"))
			return;
		ImGui::Checkbox("Enable Layered Material", &m_editMaterialSettings.enabled);
		int count = static_cast<int>(m_editMaterialSettings.layerCount);
		if (ImGui::SliderInt("Layer Count", &count, 1, static_cast<int>(TERRAIN_LAYER_COUNT)))
			m_editMaterialSettings.layerCount = static_cast<std::uint32_t>(count);
		ImGui::TextWrapped("Height = normalized heightmap sample. Slope = local-space degrees. "
			"Higher layers overlay lower ones. Layer 0 fills gaps. Blend weights follow mesh resolution.");
		static constexpr std::array names = { "Soil / Base", "Grass", "Rock", "Snow" };
		static constexpr std::array textureNames = { "BaseColor...", "Normal...", "Metallic-Roughness..." };
		for (std::size_t index = 0; index < m_editMaterialSettings.layerCount; ++index)
		{
			ImGui::PushID(static_cast<int>(index));
			if (ImGui::TreeNode(names[index]))
			{
				auto& layer = m_editMaterialSettings.layers[index];
				ImGui::ColorEdit3("Color (linear)", &layer.color.x, ImGuiColorEditFlags_Float);
				ImGui::SliderFloat("Metallic", &layer.metallic, 0, 1);
				ImGui::SliderFloat("Roughness", &layer.roughness, 0, 1);
				ImGui::SliderFloat("Normal Scale", &layer.normalScale, 0, 2);
				ImGui::DragFloat("Layer UV Repeat", &layer.uvRepeat, 0.05f, 0.001f, 10000);
				if (index != 0)
				{
					ImGui::SliderFloat("Minimum Height", &layer.minimumHeight, 0, 1);
					ImGui::SliderFloat("Maximum Height", &layer.maximumHeight, 0, 1);
					ImGui::SliderFloat("Height Blend Width", &layer.heightBlend, 0, 1);
					ImGui::SliderFloat("Minimum Slope", &layer.minimumSlope, 0, 90);
					ImGui::SliderFloat("Maximum Slope", &layer.maximumSlope, 0, 90);
					ImGui::SliderFloat("Slope Blend Width", &layer.slopeBlend, 0, 90);
					ImGui::SliderFloat("Coverage Strength", &layer.strength, 0, 1);
				}
				const std::array references = {
					std::pair{ &layer.baseColorTexture, &layer.baseColorPath },
					std::pair{ &layer.normalTexture, &layer.normalPath },
					std::pair{ &layer.metallicRoughnessTexture, &layer.metallicRoughnessPath },
				};
				for (std::size_t texture = 0; texture < references.size(); ++texture)
				{
					ImGui::PushID(static_cast<int>(texture));
					ImGui::Button("Drop texture asset here");
					std::filesystem::path droppedTexturePath;
					if (Editor::AssetActions::acceptAssetDrop(droppedTexturePath))
					{
						if (!isTerrainTexturePath(droppedTexturePath))
							m_status = "Only supported image assets can be assigned to terrain layers.";
						else
						{
							const AssetGUID guid = TextureManager::instance().registerAssetPath(droppedTexturePath);
							if (!guid.isValid())
								m_status = "Dropped terrain texture could not be registered; see the engine log.";
							else
							{
								*references[texture].first = guid;
								*references[texture].second = TextureManager::instance().getAssetPath(guid);
								m_status = "Terrain texture selected. Apply Terrain Material to update the surface.";
							}
						}
					}
					if (ImGui::Button(textureNames[texture]))
						requestLayerTexture(index, texture);
					ImGui::SameLine();
					if (ImGui::SmallButton("Clear"))
					{
						*references[texture].first = {};
						references[texture].second->clear();
					}
					ImGui::TextWrapped("%s", references[texture].second->empty()
						? (references[texture].first->isValid() ? "GUID reference" : "Built-in default")
						: references[texture].second->string().c_str());
					ImGui::PopID();
				}
				ImGui::TreePop();
			}
			ImGui::PopID();
		}
		if (ImGui::Button("Reset Layer Draft"))
			m_editMaterialSettings = TerrainMaterialSettings{};
		ImGui::SameLine();
		if (ImGui::Button("Apply Terrain Material"))
			m_status = requestRebuild(m_settings, m_editMaterialSettings, m_chunkSettings, m_lodSettings)
			? "Terrain material queued." : "Material request failed; previous terrain preserved. See log.";
	}

	void TerrainComponent::onImGui()
	{
		const auto gridWidth = m_gpuHeights ? m_gpuHeights->width : m_heightmap.width();
		const auto gridHeight = m_gpuHeights ? m_gpuHeights->height : m_heightmap.height();
		ImGui::Text("Heightmap: %u x %u", gridWidth, gridHeight);
		ImGui::Text("Vertices: %zu  Triangles: %zu", static_cast<std::size_t>(gridWidth) * gridHeight,
			static_cast<std::size_t>(gridWidth - 1) * (gridHeight - 1) * 2);
		ImGui::Text("Terrain revision: %llu  CPU snapshot revision: %llu",
			static_cast<unsigned long long>(m_revision),
			static_cast<unsigned long long>(m_cpuSnapshot ? m_cpuSnapshot->revision : 0));
		ImGui::Text("CPU height snapshot: %s", terrainGenerationStageName(getHeightSnapshotStatus().stage));
		if (ImGui::Button("Refresh CPU Height Snapshot"))
			requestHeightSnapshot();
		ImGui::TextWrapped("Local XZ grid centered at the origin. +Y is up. Add TerrainCollider for PhysX collision.");
		if (ImGui::TreeNode("Sculpt"))
		{
			if (ImGui::Checkbox("Enable Sculpt Mode", &m_sculptModeEnabled) && !m_sculptModeEnabled)
				cancelSculptStroke();
			ImGui::TextWrapped("Select this Terrain and drag the left mouse button over it in the Game view. "
				"Press Escape to discard a stroke. Each completed stroke is rebuilt once in the background.");
			const bool brushLocked = m_sculptStrokeActive || getGenerationStatus().pending();
			ImGui::BeginDisabled(brushLocked);
			int sculptMode = static_cast<int>(m_sculptBrush.mode);
			if (ImGui::Combo("Brush", &sculptMode, "Raise\0Lower\0Flatten\0Smooth\0"))
				m_sculptBrush.mode = static_cast<TerrainSculptMode>(sculptMode);
			ImGui::DragFloat("Brush Radius (local)", &m_sculptBrush.radius, 0.1f, 0.01f, 100000.0f);
			if (m_sculptBrush.mode == TerrainSculptMode::Raise || m_sculptBrush.mode == TerrainSculptMode::Lower)
				ImGui::DragFloat("Strength (height/stamp)", &m_sculptBrush.strength, 0.1f, 0.0f, 1000.0f);
			else
				ImGui::SliderFloat("Strength", &m_sculptBrush.strength, 0.0f, 1.0f);
			ImGui::SliderFloat("Falloff", &m_sculptBrush.falloff, 0.0f, 1.0f);
			ImGui::EndDisabled();
			ImGui::TextWrapped("Radius and height strength use Terrain-local units. Flatten captures the height under "
				"the first brush point. Smooth uses a 3x3 Gaussian neighborhood. Falloff 0 is linear; 1 concentrates "
				"the effect near the brush center. Sculpting requires positive Height Scale.");
			if (m_sculptStrokeActive)
				ImGui::TextDisabled("Sculpt stroke in progress...");
			ImGui::TreePop();
		}
		ImGui::DragFloat("Size X", &m_editSettings.sizeX, 0.1f, 0.01f, 100000.0f);
		ImGui::DragFloat("Size Z", &m_editSettings.sizeZ, 0.1f, 0.01f, 100000.0f);
		ImGui::DragFloat("Height Scale", &m_editSettings.heightScale, 0.1f, 0.0f, 100000.0f);
		ImGui::DragFloat("Height Offset", &m_editSettings.heightOffset, 0.1f, -100000.0f, 100000.0f);
		ImGui::DragFloat("UV Repeat X", &m_editSettings.uvRepeatX, 0.1f, 0.001f, 10000.0f);
		ImGui::DragFloat("UV Repeat Z", &m_editSettings.uvRepeatZ, 0.1f, 0.001f, 10000.0f);
		ImGui::Checkbox("Cast Shadows", &m_castShadows);
		ImGui::Checkbox("Receive SSSR", &m_receiveSssr);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Receives screen-space reflections on the terrain surface, not vegetation.");
		ImGui::InputScalar("Chunk Cells (16..1024)", ImGuiDataType_U32, &m_editChunkSettings.cellsPerChunk);
		ImGui::Text("Applied Chunks: %zu", m_gpuMesh ? static_cast<std::size_t>(m_gpuMesh->chunkCount) : m_chunks.size());
		ImGui::TextWrapped("Chunk edges share height, normal, UV and layer data. All chunks remain resident.");
		if (ImGui::Button("Apply Chunk Settings"))
			m_status = requestRebuild(m_settings, m_materialSettings, m_editChunkSettings, m_lodSettings)
			? "Terrain chunks queued." : "Chunk request failed; previous terrain preserved. See log.";
		ImGui::Checkbox("Enable Terrain LOD", &m_editLodSettings.enabled);
		ImGui::InputScalar("Maximum LOD (1..4)", ImGuiDataType_U32, &m_editLodSettings.maxLevel);
		ImGui::DragFloat("LOD Distance", &m_editLodSettings.distance, 1, 0.1f, 1000000);
		ImGui::TextWrapped("Distance to chunk bounds; thresholds double each level. "
			"Borders stay full resolution. Physics is unchanged. Chunk frustum culling is per view.");
		if (ImGui::Button("Apply LOD Settings"))
			m_status = requestRebuild(m_settings, m_materialSettings, m_chunkSettings, m_editLodSettings)
			? "Terrain LOD queued." : "LOD request failed; previous terrain preserved. See log.";
		if (ImGui::Button("Apply / Rebuild"))
			m_status = requestRebuild(m_editSettings, m_materialSettings, m_chunkSettings, m_lodSettings)
			? "Terrain rebuild queued." : "Rebuild request failed; previous terrain preserved. See log.";
		ImGui::SameLine();
		if (ImGui::Button("Import Heightmap..."))
			requestHeightmapImport();
		ImGui::Separator();
		ImGui::InputInt("Flat Samples X", &m_flatWidth);
		ImGui::InputInt("Flat Samples Z", &m_flatHeight);
		ImGui::SliderFloat("Flat Height", &m_flatValue, 0.0f, 1.0f);
		ImGui::TextDisabled("2..%u samples per axis. Replaces current heights.", Heightmap::MAX_DIMENSION);
		if (ImGui::Button("Create Flat"))
		{
			const bool valid = m_flatWidth >= 2 && m_flatHeight >= 2;
			if (!valid)
				LOG_ERROR("[Terrain] Flat grid dimensions must be at least 2.");
			m_status = valid && requestFlat(static_cast<std::uint32_t>(m_flatWidth),
				static_cast<std::uint32_t>(m_flatHeight), m_flatValue, m_editSettings)
				? "Flat terrain queued." : "Flat request failed; previous terrain preserved. See log.";
		}
		ImGui::Separator();
		drawMaterialInspector();
		ImGui::Separator();
		drawVegetationInspector();
		ImGui::Separator();
		ImGui::TextUnformatted("Procedural Heightmap");
		int mode = static_cast<int>(m_editNoiseSettings.mode);
		if (ImGui::Combo("Noise Mode", &mode, "Perlin\0FBM\0"))
			m_editNoiseSettings.mode = static_cast<TerrainNoiseMode>(mode);
		ImGui::InputScalar("Seed", ImGuiDataType_U32, &m_editNoiseSettings.seed);
		ImGui::InputScalar("Noise Samples X", ImGuiDataType_U32, &m_editNoiseSettings.width);
		ImGui::InputScalar("Noise Samples Z", ImGuiDataType_U32, &m_editNoiseSettings.height);
		ImGui::DragFloat("Frequency", &m_editNoiseSettings.frequency, 0.05f, 0.001f, 1024.0f);
		ImGui::DragFloat("Noise Offset X", &m_editNoiseSettings.offsetX, 0.05f, -100000.0f, 100000.0f);
		ImGui::DragFloat("Noise Offset Z", &m_editNoiseSettings.offsetZ, 0.05f, -100000.0f, 100000.0f);
		ImGui::BeginDisabled(m_editNoiseSettings.mode == TerrainNoiseMode::Perlin);
		ImGui::InputScalar("Octaves (1..12)", ImGuiDataType_U32, &m_editNoiseSettings.octaves);
		ImGui::SliderFloat("Persistence", &m_editNoiseSettings.persistence, 0.0f, 1.0f);
		ImGui::SliderFloat("Lacunarity", &m_editNoiseSettings.lacunarity, 1.0f, 4.0f);
		ImGui::EndDisabled();
		ImGui::TextWrapped("Generate replaces heights and applies mesh settings above. "
			"Frequency spans each grid axis; offsets are noise-space coordinates.");
		if (ImGui::Button("Generate Noise"))
			m_status = requestNoise(m_editNoiseSettings, m_editSettings)
			? "Noise generation queued." : "Noise request failed; previous terrain preserved. See log.";
		ImGui::TextWrapped("Noise requires an initialized GPU backend. "
			"Saved samples, CPU surface queries and PhysX use explicit snapshots of the GPU result.");
		ImGui::Separator();
		if (ImGui::TreeNode("Hydraulic Erosion"))
		{
			ImGui::InputScalar("Erosion Seed", ImGuiDataType_U32, &m_editErosionSettings.seed);
			ImGui::InputScalar("Rain Droplets (1..1000000)", ImGuiDataType_U32, &m_editErosionSettings.droplets);
			ImGui::InputScalar("Time Steps (1..256)", ImGuiDataType_U32, &m_editErosionSettings.maxLifetime);
			ImGui::InputScalar("Slope Radius (1..8)", ImGuiDataType_U32, &m_editErosionSettings.radius);
			ImGui::SliderFloat("Inertia", &m_editErosionSettings.inertia, 0, 1);
			ImGui::DragFloat("Sediment Capacity", &m_editErosionSettings.capacity, 0.1f, 0.01f, 100);
			ImGui::DragFloat("Minimum Slope", &m_editErosionSettings.minSlope, 0.0001f, 0.00001f, 1, "%.5f");
			ImGui::SliderFloat("Deposition Rate", &m_editErosionSettings.depositRate, 0, 1);
			ImGui::SliderFloat("Erosion Rate", &m_editErosionSettings.erosionRate, 0, 1);
			ImGui::SliderFloat("Evaporation", &m_editErosionSettings.evaporation, 0, 1);
			ImGui::DragFloat("Erosion Gravity", &m_editErosionSettings.gravity, 0.1f, 0, 100);
			ImGui::DragFloat("Initial Water", &m_editErosionSettings.initialWater, 0.1f, 0.01f, 10);
			ImGui::DragFloat("Initial Speed", &m_editErosionSettings.initialSpeed, 0.1f, 0, 10);
			ImGui::TextWrapped("Erodes applied heights using applied mesh settings. Grid-cell/normalized-height units; "
				"mesh scaling does not change erosion. GPU erosion uses seeded rain and parallel grid flow. "
				"Open edges export sediment. Repeated applications are cumulative; "
				"Rebuild does not repeat erosion. Pending requests replace, not combine with, earlier requests.");
			if (ImGui::Button("Apply Hydraulic Erosion"))
				m_status = requestErosion(m_editErosionSettings)
				? "Hydraulic erosion queued." : "Erosion request failed; previous terrain preserved. See log.";
			ImGui::SameLine();
			if (ImGui::Button("Reset Erosion Draft"))
				m_editErosionSettings = TerrainErosionSettings{};
			ImGui::TreePop();
		}
		const auto generation = getGenerationStatus();
		ImGui::Text("Background: %s", terrainGenerationStageName(generation.stage));
		if (generation.pending())
		{
			ImGui::TextWrapped("Current terrain stays active. New requests replace older work; unapplied edits are not saved.");
			if (ImGui::Button("Cancel Terrain Generation"))
			{
				cancelGeneration();
				m_status = "Background generation cancelled; previous terrain preserved.";
			}
		}
		if (generation.buildMilliseconds > 0)
			ImGui::Text("Build: %.2f ms  Apply: %.2f ms", generation.buildMilliseconds, generation.applyMilliseconds);
		if (generation.renderPreparationMilliseconds)
			ImGui::Text("Render model preparation (CPU): %.2f ms", *generation.renderPreparationMilliseconds);
		if (generation.buildMetrics && ImGui::TreeNode("Terrain build metrics"))
		{
			const auto& metrics = *generation.buildMetrics;
			ImGui::TextUnformatted("Worker stage wall / thread CPU time:");
			for (std::size_t index = 0; index < metrics.milliseconds.size(); ++index)
			{
				if (metrics.milliseconds[index])
				{
					const auto* name = terrainBuildMetricName(static_cast<TerrainBuildMetric>(index));
					if (metrics.threadCpuMilliseconds[index])
						ImGui::Text("%s: %.2f / %.2f ms", name, *metrics.milliseconds[index],
							*metrics.threadCpuMilliseconds[index]);
					else
						ImGui::Text("%s: %.2f / unavailable", name, *metrics.milliseconds[index]);
				}
			}
			ImGui::Text("Compute submission wait: %.2f ms, %u submissions",
				metrics.gpu.submissionWaitMilliseconds, metrics.gpu.submissionCount);
			ImGui::Text("CPU fence waits: %u; nonblocking GPU completion: %.2f ms",
				metrics.gpu.cpuFenceWaitCount, metrics.gpu.completionMilliseconds);
			ImGui::Text("Suspended GPU completion checks: %u", metrics.gpu.completionPollCount);
			ImGui::Text("CPU queue submission: %.2f ms (includes driver/validation overhead)", metrics.gpu.submissionMilliseconds);
			ImGui::Text("Readback wait and copy: %.2f ms, %llu bytes, %u payloads",
				metrics.gpu.milliseconds, static_cast<unsigned long long>(metrics.gpu.bytes), metrics.gpu.count);
			for (std::size_t index = 0; index < metrics.gpu.readbacks.size(); ++index)
			{
				const auto& readback = metrics.gpu.readbacks[index];
				ImGui::Text("  %s: %llu bytes, %u payloads",
					terrainReadbackKindName(static_cast<TerrainReadbackKind>(index)),
					static_cast<unsigned long long>(readback.bytes), readback.count);
			}
			if (metrics.gpu.noiseMilliseconds)
				ImGui::Text("GPU noise dispatch: %.3f ms", *metrics.gpu.noiseMilliseconds);
			if (metrics.gpu.meshMilliseconds)
				ImGui::Text("GPU mesh dispatch: %.3f ms", *metrics.gpu.meshMilliseconds);
			if (metrics.gpu.vegetationMilliseconds)
				ImGui::Text("GPU vegetation dispatch: %.3f ms", *metrics.gpu.vegetationMilliseconds);
			if (metrics.gpu.erosionMilliseconds)
				ImGui::Text("GPU grid erosion dispatch: %.3f ms", *metrics.gpu.erosionMilliseconds);
			if (ImGui::Button("Log Terrain Metrics"))
			{
				if (!Logger::instance().isEnabled(LogLevel::INFO))
					m_status = "Terrain metrics were not logged: INFO logging is disabled.";
				else
				{
					LOG_INFO("[TerrainMetrics] stage={} applied_grid={}x{} build_ms={:.3f} apply_ms={:.3f} "
						"compute_submission_wait_ms={:.3f} compute_submissions={} "
						"readback_wait_copy_ms={:.3f} readback_bytes={} readback_payloads={}",
						terrainGenerationStageName(generation.stage), gridWidth, gridHeight,
						generation.buildMilliseconds, generation.applyMilliseconds, metrics.gpu.submissionWaitMilliseconds,
						metrics.gpu.submissionCount,
						metrics.gpu.milliseconds, metrics.gpu.bytes, metrics.gpu.count);
					LOG_INFO("[TerrainMetrics] cpu_compute_fence_waits={} nonblocking_completion_ms={:.3f} completion_polls={}",
						metrics.gpu.cpuFenceWaitCount, metrics.gpu.completionMilliseconds, metrics.gpu.completionPollCount);
					LOG_INFO("[TerrainMetrics] cpu_queue_submission_ms={:.3f}", metrics.gpu.submissionMilliseconds);
					for (std::size_t index = 0; index < metrics.milliseconds.size(); ++index)
						if (metrics.milliseconds[index])
						{
							const auto* name = terrainBuildMetricName(static_cast<TerrainBuildMetric>(index));
							if (metrics.threadCpuMilliseconds[index])
								LOG_INFO("[TerrainMetrics] stage_name={} wall_ms={:.3f} thread_cpu_ms={:.3f}",
									name, *metrics.milliseconds[index], *metrics.threadCpuMilliseconds[index]);
							else
								LOG_INFO("[TerrainMetrics] stage_name={} wall_ms={:.3f} thread_cpu_ms=unavailable",
									name, *metrics.milliseconds[index]);
						}
					for (std::size_t index = 0; index < metrics.gpu.readbacks.size(); ++index)
					{
						const auto& readback = metrics.gpu.readbacks[index];
						LOG_INFO("[TerrainMetrics] readback={} bytes={} payloads={}",
							terrainReadbackKindName(static_cast<TerrainReadbackKind>(index)), readback.bytes, readback.count);
					}
					if (metrics.gpu.noiseMilliseconds)
						LOG_INFO("[TerrainMetrics] gpu_noise_ms={:.3f}", *metrics.gpu.noiseMilliseconds);
					if (metrics.gpu.meshMilliseconds)
						LOG_INFO("[TerrainMetrics] gpu_mesh_ms={:.3f}", *metrics.gpu.meshMilliseconds);
					if (metrics.gpu.vegetationMilliseconds)
						LOG_INFO("[TerrainMetrics] gpu_vegetation_ms={:.3f}", *metrics.gpu.vegetationMilliseconds);
					if (metrics.gpu.erosionMilliseconds)
						LOG_INFO("[TerrainMetrics] gpu_erosion_ms={:.3f}", *metrics.gpu.erosionMilliseconds);
					const auto frames = FrameProfiler::instance().capture();
					if (frames.sampleCount)
					{
						const auto& frame = frames.samples[frames.sampleCount - 1];
						LOG_INFO("[TerrainMetrics] frame_id={} frame_wall_ms={:.3f} render_fence_wait_ms={:.3f} "
							"render_queue_ms={:.3f} draw_preparation_ms={:.3f} command_recording_ms={:.3f}",
							frame.frameId, frame.frameWallMilliseconds,
							frame.cpuMilliseconds[static_cast<std::size_t>(FrameProfileMetric::RenderFenceWait)],
							frame.cpuMilliseconds[static_cast<std::size_t>(FrameProfileMetric::RenderQueue)],
							frame.cpuMilliseconds[static_cast<std::size_t>(FrameProfileMetric::DrawPreparation)],
							frame.cpuMilliseconds[static_cast<std::size_t>(FrameProfileMetric::CommandRecording)]);
						bool gpuAvailable = false;
						for (std::size_t index = frames.sampleCount; index > 0; --index)
							if (frames.samples[index - 1].hasGpuMeasurement)
							{
								const auto& gpuFrame = frames.samples[index - 1];
								LOG_INFO("[TerrainMetrics] gpu_frame_id={} gpu_frame_ms={:.3f}",
									gpuFrame.frameId, gpuFrame.gpuMilliseconds);
								gpuAvailable = true;
								break;
							}
						if (!gpuAvailable)
							LOG_WARNING("[TerrainMetrics] No completed GPU frame measurement is available.");
					}
					else
						LOG_WARNING("[TerrainMetrics] No completed frame measurement is available.");
					Logger::instance().flush();
					m_status = "Terrain metrics logged; frame measurements cover the whole frame.";
				}
			}
			if (metrics.completed)
			{
				ImGui::Text("Height samples: %llu bytes", static_cast<unsigned long long>(metrics.heightBytes));
				if (metrics.generatedGpuMeshBytes != 0)
					ImGui::Text("Generated GPU mesh buffer: %llu bytes",
						static_cast<unsigned long long>(metrics.generatedGpuMeshBytes));
			}
			ImGui::TextUnformatted("Wait and readback are included in wall times; CPU time excludes waits.");
			ImGui::TreePop();
		}
		if (generation.stage == TerrainGenerationStage::Failed)
			ImGui::TextWrapped("Background generation/apply failed. Previous terrain preserved; see log and retry.");
		else if (!m_status.empty())
			ImGui::TextWrapped("%s", m_status.c_str());
	}
}