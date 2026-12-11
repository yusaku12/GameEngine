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
		return cookTerrainChunks(terrain->getHeightmap(), terrain->getSettings(), terrain->getChunkSettings(), assets)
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
		if ((m_assets.empty() || m_sourceRevision != terrain->m_revision) && !generateAsset())
			return;
		auto* world = PhysicsSystem::instance().getWorld();
		m_active = world && world->createCollider(*this);
		if (!m_active)
			LOG_ERROR("[TerrainCollider] Cannot activate PhysX terrain collision.");
	}

	void TerrainColliderComponent::onDisable()
	{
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
		if (!getGameObject() || !getGameObject()->hasComponent<TerrainComponent>())
			ImGui::TextDisabled("Add a Terrain component to supply geometry.");
		ColliderComponent::onImGui();
	}
}