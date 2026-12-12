#include "Pch.h"
#include "Components\Physics\Collider\TerrainColliderComponent.h"
#include "Physics\PhysicsSystem.h"
#include "Physics\PhysicsWorld.h"
#include "Components\Terrain\TerrainComponent.h"
#include "Core\GameObject\GameObject.h"
#include "Terrain\Generation\TerrainBuild.h"
#include <imgui.h>
#include "Core\Logging\Logger.h"
#include "Core\Math\MathTypes.h"
#include "Core\Math\Transform.h"

namespace Engine
{
	TerrainColliderComponent::~TerrainColliderComponent()
	{
		cancelSnapshot();
	}

	void TerrainColliderComponent::cancelSnapshot() noexcept
	{
		if (m_snapshot)
			m_snapshot->cancel();
		m_requestedRevision = 0;
	}

	TerrainGenerationStatus TerrainColliderComponent::getSnapshotStatus() const noexcept
	{
		return m_snapshot ? m_snapshot->status() : TerrainGenerationStatus{};
	}

	bool TerrainColliderComponent::queueSnapshot(TerrainBuildRequest request, const std::uint64_t revision)
	{
		request.source = TerrainBuildSource::Heightmap;
		request.collision = true;
		request.collisionSnapshotOnly = true;
		request.sculptStroke.reset();
		request.applyErosion = false;
		auto task = TerrainGenerationQueue::instance().submit(std::move(request),
			[this, revision](TerrainBuildResult&& result)
			{
				const auto* object = getGameObject();
				const auto* terrain = object ? object->getComponent<TerrainComponent>() : nullptr;
				if (!terrain || terrain->m_revision != revision)
				{
					LOG_WARNING("[TerrainCollider] Discarding obsolete collision snapshot revision {}.", revision);
					return false;
				}
				if (!replaceAssets(std::move(result.collision), revision))
					return false;
				return true;
			});
		if (!task)
			return false;
		cancelSnapshot();
		m_requestedRevision = revision;
		m_snapshot = std::move(task);
		return true;
	}

	bool TerrainColliderComponent::requestSnapshot()
	{
		const auto* object = getGameObject();
		const auto* terrain = object ? object->getComponent<TerrainComponent>() : nullptr;
		if (!terrain)
		{
			LOG_ERROR("[TerrainCollider] A Terrain component is required for a collision snapshot.");
			return false;
		}
		try
		{
			TerrainBuildRequest request;
			request.gpuHeights = terrain->m_gpuHeights;
			if (!request.gpuHeights)
				request.heightmap = terrain->m_heightmap;
			request.mesh = terrain->m_settings;
			request.chunks = terrain->m_chunkSettings;
			return queueSnapshot(std::move(request), terrain->m_revision);
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TerrainCollider] Cannot allocate the collision snapshot request.");
			return false;
		}
	}

	bool TerrainColliderComponent::replaceAssets(std::vector<std::shared_ptr<const PhysicsMeshAsset>> assets,
		const std::uint64_t revision) noexcept
	{
		if (assets.empty() || !std::ranges::all_of(assets, [](const auto& asset)
			{ return asset && asset->getType() == PhysicsMeshType::Triangle; }))
		{
			LOG_ERROR("[TerrainCollider] Expected cooked terrain chunk triangles.");
			return false;
		}
		auto previous = std::exchange(m_assets, std::move(assets));
		if (m_active)
		{
			auto* world = PhysicsSystem::instance().getWorld();
			if (!world || !world->updateCollider(*this) || !world->createCollider(*this))
			{
				m_assets = std::move(previous);
				LOG_ERROR("[TerrainCollider] Physics replacement failed; previous terrain is preserved.");
				return false;
			}
		}
		m_sourceRevision = revision;
		return true;
	}

	bool TerrainColliderComponent::generateAsset()
	{
		auto* object = getGameObject();
		const auto* terrain = object ? object->getComponent<TerrainComponent>() : nullptr;
		if (!terrain)
		{
			LOG_ERROR("[TerrainCollider] A Terrain component is required on the same GameObject.");
			return false;
		}
		std::vector<std::shared_ptr<const PhysicsMeshAsset>> assets;
		return cookTerrainChunks(terrain->m_heightmap, terrain->getSettings(), terrain->getChunkSettings(), assets)
			&& replaceAssets(std::move(assets), terrain->m_revision);
	}

	PhysicsShapeGeometry TerrainColliderComponent::getGeometry(const Vector3& scale) const noexcept
	{
		const auto* object = getGameObject();
		Transform represented;
		if (!object || !Transform::tryFromMatrix(object->getWorldMatrix(), represented)
			|| scale.x <= 0 || scale.y <= 0 || scale.z <= 0)
		{
			LOG_ERROR("[TerrainCollider] PhysX terrain requires a non-sheared transform with positive scale.");
			return { PhysicsShapeType::TriangleMesh, Vector3::Zero, getPhysicsAsset() };
		}
		return { PhysicsShapeType::TriangleMesh, scale, getPhysicsAsset() };
	}

	void TerrainColliderComponent::onEnable()
	{
		if (!getGameObject() || !getGameObject()->hasComponent<TerrainComponent>())
		{
			detachTerrain();
			LOG_ERROR("[TerrainCollider] A Terrain component is required on the same GameObject.");
			return;
		}
		// Deserialize/clone may add the collider before restoring the Terrain; defer cooking until activation.
		const auto* terrain = getGameObject()->getComponent<TerrainComponent>();
		if (m_assets.empty() || m_sourceRevision != terrain->m_revision)
		{
			if (terrain->m_gpuHeights)
			{
				if ((!m_snapshot || m_requestedRevision != terrain->m_revision) && !requestSnapshot())
					return;
				if (m_assets.empty())
					return;
			}
			else if (!generateAsset())
				return;
		}
		auto* world = PhysicsSystem::instance().getWorld();
		m_active = world && world->createCollider(*this);
		if (!m_active)
			LOG_ERROR("[TerrainCollider] Cannot activate PhysX terrain collision.");
	}

	void TerrainColliderComponent::onDisable()
	{
		cancelSnapshot();
		if (auto* world = PhysicsSystem::instance().getWorld())
			world->destroyCollider(*this);
		m_active = false;
	}

	void TerrainColliderComponent::onDestroy()
	{
		onDisable();
	}

	void TerrainColliderComponent::onPayloadRestored()
	{
		// Registration belongs to onEnable, not asset restoration (inactive prefab/clone safety).
	}

	void TerrainColliderComponent::onFixedUpdate(float)
	{
		if (!m_active && getGameObject()->hasComponent<TerrainComponent>())
			onEnable();
	}

	void TerrainColliderComponent::detachTerrain() noexcept
	{
		onDisable();
		m_assets.clear();
		m_sourceRevision = 0;
	}

	void TerrainColliderComponent::onImGui()
	{
		ImGui::TextWrapped("Static triangles from the Terrain on this GameObject. "
			"Rebuilt automatically; no external .physics asset. Positive scale only; no Rigidbody or trigger.");
		ImGui::Text("Cooked Chunk Shapes: %zu", m_assets.size());
		ImGui::Text("Collision revision: %llu  Requested revision: %llu",
			static_cast<unsigned long long>(m_sourceRevision), static_cast<unsigned long long>(m_requestedRevision));
		const auto status = getSnapshotStatus();
		ImGui::Text("Snapshot: %s", terrainGenerationStageName(status.stage));
		if (status.buildMetrics)
			ImGui::Text("Snapshot readback: %llu bytes, %u payloads",
				static_cast<unsigned long long>(status.buildMetrics->gpu.bytes), status.buildMetrics->gpu.count);
		if (status.stage == TerrainGenerationStage::Failed)
			ImGui::TextWrapped("Collision snapshot failed. Previous collision preserved; see log and retry.");
		if (ImGui::Button("Refresh Collision Snapshot"))
			requestSnapshot();
		if (!getGameObject() || !getGameObject()->hasComponent<TerrainComponent>())
			ImGui::TextDisabled("Add a Terrain component to supply geometry.");
		ColliderComponent::onImGui();
	}
}