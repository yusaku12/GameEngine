#pragma once

#include "Core\Object\ObjectGUID.h"
#include <memory>
#include <unordered_map>

namespace Engine
{
	class GameObject;
	using ObjectReferenceMap = std::unordered_map<ObjectGUID, GameObject*, ObjectGUIDHash>;

	namespace Detail
	{
		struct GameObjectLifetime
		{
			GameObject* object;
		};
	}

	/**
	 * @brief GameObjectを所有せず、その寿命とシリアライズ用GUIDを保持する参照。
	 * @details GUIDの復元後は対象のSceneまたはPrefabの参照マップでresolveする。
	 * 破棄後に同じGUIDの別インスタンスが生成されても自動では再接続されない。
	 * @thread_safety 対象のGameObjectと同様に外部で直列化すること。
	 */
	class GameObjectReference
	{
	public:
		/** @brief 未割り当ての参照を作成する。 */
		GameObjectReference() = default;

		/**
		 * @brief 有効なGameObjectを割り当てる。nullptrは割り当てを解除する。
		 * @param object 有効なGameObject、またはnullptr。
		 * @return 対象が破棄待ちでなければtrue。
		 */
		bool set(GameObject* object) noexcept;

		/**
		 * @brief 保存されたGUIDを設定し、実行時の参照を解除する。
		 * @param guid 復元するGUID。無効なGUIDは未割り当てを表す。
		 */
		void setGUID(ObjectGUID guid) noexcept;

		/** @brief 保存するGUIDを取得する。破棄後もGUIDは維持される。 */
		ObjectGUID getGUID() const noexcept { return m_guid; }

		/**
		 * @brief 保存されたGUIDを対象マップ内のインスタンスへ再解決する。
		 * @details PrefabのようにGUIDが変わる場合、成功時に新しいGUIDへ更新する。
		 * 未割り当ては成功する。解決失敗時は実行時参照を解除し、元のGUIDを保持する。
		 * @param objects 元GUIDから復元先オブジェクトへの対応。
		 * @return 解決に成功した場合はtrue。
		 */
		bool resolve(const ObjectReferenceMap& objects) noexcept;

		/**
		 * @brief 生存中かつ破棄待ちでない対象を取得する。
		 * @return 対象、または未解決・破棄済みの場合はnullptr。所有権は移らない。
		 */
		GameObject* get() const noexcept;

	private:
		ObjectGUID m_guid{};
		std::weak_ptr<Detail::GameObjectLifetime> m_lifetime;
	};
}
