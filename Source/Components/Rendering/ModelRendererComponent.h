#pragma once

#include <span>

#include "Assets\Material\MaterialTypes.h"
#include "Assets\Model\ModelTypes.h"
#include "Core\GameObject\Component.h"
#include "Graphics\Material\MaterialPropertyBlock.h"
#include "Graphics\Renderer\ModelRenderSubmission.h"

namespace Engine
{
	struct ModelResource;

	/**
	 * @brief GameObjectへモデル表示情報を付与するComponent。
	 * @details DX12 APIを呼ばず、Render thread向けの描画Snapshotだけを提出する。
	 * @thread_safety Snapshot inputs are prepared on the Game update thread and consumed by JobSystem workers
	 * before the Game update completes. External access must be synchronized.
	 */
	class ModelRendererComponent final : public Component
	{
	public:

		ModelRendererComponent() noexcept;

		/**
		 * @brief 表示するモデルHandleを設定する。
		 * @param model 表示するモデルHandle。
		 */
		void setModel(ModelHandle model) noexcept;

		/**
		 * @brief Sets a model whose persistent ID resolves to the same file.
		 * @param model Loaded model.
		 * @param guid Registered asset identifier.
		 * @return True when the model and registered file match.
		 */
		bool setManagedModel(ModelHandle model, const AssetGUID& guid);

		/**
		 * @brief 表示するモデルHandleを取得する。
		 * @return 表示するモデルHandle。
		 */
		const ModelHandle& getModel() const noexcept { return m_model; }
		/** @brief Returns the managed model ID, or an invalid ID for a path reference. */
		const AssetGUID& getModelAssetGuid() const noexcept { return m_managedModelGuid; }

		/**
		 * @brief 指定Material SlotのOverrideを設定する。
		 * @param slotIndex Model Material SlotのIndex
		 * @param material OverrideするMaterial Handle。無効HandleはOverride解除として扱う
		 * @return Slotが存在する場合はtrue
		 */
		bool setMaterialOverride(std::size_t slotIndex, MaterialHandle material) noexcept;

		/**
		 * @brief Sets a registered material override using its persistent asset ID.
		 * @param slotIndex Model material slot.
		 * @param material Loaded material whose GUID and registered path match.
		 * @return True when the override was set.
		 */
		bool setManagedMaterialOverride(std::size_t slotIndex, MaterialHandle material);

		/**
		 * @brief 指定Material SlotのOverrideを解除する。
		 * @param slotIndex Model Material SlotのIndex
		 */
		void clearMaterialOverride(std::size_t slotIndex) noexcept;

		/**
		 * @brief Material OverrideのSnapshot元配列を取得する。
		 * @return Material OverrideのSnapshot元配列。
		 */
		std::span<const MaterialHandle> getMaterialOverrides() const noexcept { return m_materialOverrides; }
		/** @brief Returns the override's registry ID, or an invalid ID for a path reference. */
		AssetGUID getManagedMaterialOverrideGuid(std::size_t slotIndex) const noexcept
		{
			return slotIndex < m_managedMaterialOverrides.size() ? m_managedMaterialOverrides[slotIndex] : AssetGUID{};
		}

		/**
		 * @brief Renderer単位の一時Parameter Overrideを取得する。
		 * @return Renderer単位の一時Parameter Override。
		 */
		MaterialPropertyBlock& getMaterialPropertyBlock() noexcept { return m_propertyBlock; }
		const MaterialPropertyBlock& getMaterialPropertyBlock() const noexcept { return m_propertyBlock; }

		std::uint32_t getPayloadVersion() const noexcept override;
		bool serializePayload(std::vector<std::uint8_t>& payload) const override;
		bool deserializePayload(std::uint32_t version, std::span<const std::uint8_t> payload) override;
		bool copyConfigurationTo(Component& destination) const override;

		/**
		 * @brief Shadow Passへ登録するかを設定する。
		 * @param castShadows Shadow Passへ登録するかどうか。
		 */
		void setCastShadows(bool castShadows) noexcept { m_castShadows = castShadows; }

		/**
		 * @brief Shadow Passへ登録するかを取得する。
		 * @return Shadow Passへ登録するかどうか。
		 */
		bool getCastShadows() const noexcept { return m_castShadows; }

		/** @brief Sets whether this model receives screen-space reflections. */
		void setReceiveSssr(bool enabled) noexcept { m_receiveSssr = enabled; }
		/** @brief Returns whether this model receives screen-space reflections. */
		bool getReceiveSssr() const noexcept { return m_receiveSssr; }

	protected:

		void onLateUpdate(float deltaTime) override;
		void onImGui() override;

	private:

		friend class GameObjectManager;

		/**
		 * @brief 他Assetのロード待ちMaterial参照。
		 */
		struct PendingMaterialOverride
		{
			std::size_t slotIndex = 0; //!< Model Material SlotのIndex
			AssetGUID materialGuid{};  //!< Material AssetのGUID
		};

		/**
		 * @brief LateUpdateで準備し、GameObjectManagerから提出する。
		 */
		void submitPendingRender();

		ModelHandle m_model;                                             //!< 表示するモデルHandle。
		AssetGUID m_managedModelGuid;                                    //!< 登録済みモデルの永続ID。
		std::vector<MaterialHandle> m_materialOverrides;                 //!< Model Material Slotと同じIndexのOverride。
		std::vector<AssetGUID> m_managedMaterialOverrides;               //!< 台帳で解決するMaterial OverrideのID。
		std::vector<PendingMaterialOverride> m_pendingMaterialOverrides; //!< 他Assetのロード待ちMaterial参照。
		MaterialPropertyBlock m_propertyBlock;                           //!< Draw単位の数値Parameter Override。
		MaterialHandle m_inspectedMaterial;                              //!< Inspectorで表示中の共有Material。
		std::uint32_t m_objectID = 0;                                    //!< 描画用のオブジェクトID。0は無効。
		bool m_castShadows = true;                                       //!< Shadow Passへ登録するかどうか。
		bool m_receiveSssr = false;                                      //!< SSSR reflection receiver.
		std::string m_loadStatus;                                        //!< モデルのロード状態を表示する文字列。
		ModelRenderSubmission m_pendingSubmission;                       //!< Render threadへ提出する準備中Snapshot。
		std::shared_ptr<const ModelResource> m_pendingModelResource;     //!< boundsとmaterial slotsの読み取り元。
		std::vector<MaterialHandle> m_submissionMaterialOverrides;       //!< 提出時に解決するOverrideのSnapshot。
		bool m_submissionPending = false;                                //!< 並列提出待ちかどうか。
	};
} // namespace Engine