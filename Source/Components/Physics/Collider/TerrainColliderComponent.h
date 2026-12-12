#pragma once

#include <span>

#include "Components\Physics\Collider\ColliderComponent.h"
#include "Terrain\Generation\TerrainGeneration.h"
#include <cstdint>

namespace Engine
{
	class TerrainComponent;

	/**
	 * @brief Optional static PhysX triangle collider generated from a Terrain on the same GameObject.
	 * @details Uses the common collider material, layer and query/event paths. No external .physics asset is required.
	 * Not a trigger or Rigidbody shape. Terrain visibility and collider enablement are independent.
	 * GPU terrain uses asynchronous collision snapshots; queries retain the last committed collision revision.
	 * @thread_safety Main/game thread only, between PhysX simulation steps.
	 */
	class TerrainColliderComponent final : public ColliderComponent
	{
	public:
		~TerrainColliderComponent() override;
		/** @brief Gets the first chunk's immutable geometry, or null before generation; use getChunkAssets for all chunks. */
		const std::shared_ptr<const PhysicsMeshAsset>& getPhysicsAsset() const noexcept
		{
			static const std::shared_ptr<const PhysicsMeshAsset> empty;
			return m_assets.empty() ? empty : m_assets.front();
		}
		/** @brief Gets row-major cooked chunk assets; no ownership of PhysX backend objects is exposed. */
		std::span<const std::shared_ptr<const PhysicsMeshAsset>> getChunkAssets() const noexcept { return m_assets; }
		/** @brief Gets the applied terrain revision represented by the current collision assets; zero before generation. */
		std::uint64_t getSourceRevision() const noexcept { return m_sourceRevision; }
		/** @brief Gets the terrain revision captured by the latest accepted collision snapshot request. */
		std::uint64_t getRequestedRevision() const noexcept { return m_requestedRevision; }
		/** @brief Gets snapshot readback/cooking progress; Applied means collision assets have committed. */
		TerrainGenerationStatus getSnapshotStatus() const noexcept;
		/**
		 * @brief Queues a fresh collision snapshot of the current terrain, also allowing an explicit retry.
		 * @return True if accepted; submission failures are logged and preserve current collision.
		 * @details Old collision stays active until owner-thread frame-barrier application. GPU snapshots
		 * never regenerate render geometry. CPU height samples are released after cooking/application.
		 * @thread_safety Main/game thread only.
		 */
		bool requestSnapshot();

	protected:
		PhysicsShapeGeometry getGeometry(const Vector3& scale) const noexcept override;
		bool supportsTrigger() const noexcept override { return false; }
		void onEnable() override;
		void onDisable() override;
		void onDestroy() override;
		void onPayloadRestored() override;
		void onFixedUpdate(float deltaTime) override;
		void onImGui() override;

	private:
		friend class TerrainComponent;
		bool replaceAssets(std::vector<std::shared_ptr<const PhysicsMeshAsset>> assets, std::uint64_t revision) noexcept;
		bool generateAsset();
		bool queueSnapshot(TerrainBuildRequest request, std::uint64_t revision);
		void cancelSnapshot() noexcept;
		void detachTerrain() noexcept;
		std::vector<std::shared_ptr<const PhysicsMeshAsset>> m_assets;
		std::uint64_t m_sourceRevision = 0;
		std::uint64_t m_requestedRevision = 0;
		std::shared_ptr<TerrainGenerationTask> m_snapshot;
		bool m_active = false;
	};
}
