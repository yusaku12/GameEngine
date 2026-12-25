#pragma once

#include <span>

#include "Core\CoreDefines.h"
#include "Graphics\Renderer\RenderItem.h"

namespace Engine
{
	/**
	 * @brief 可視RenderItemを保持し、描画状態と透明深度で並べ替えるQueue。
	 * @thread_safety Not thread-safe. Render thread only.
	 */
	class RenderQueue
	{
	public:

		/**
		 * @brief Queueを空にする。
		 */
		void clear() noexcept;

		/**
		 * @brief 再allocationを抑えるための容量を予約する。
		 * @param capacity 予約する容量
		 */
		void reserve(std::size_t capacity);

		/**
		 * @brief Itemを可視判定してQueueへ追加する。
		 * @param item 追加する描画Item
		 * @param frustum Cullingに使う視錐台。nullptrの場合はCullingしない
		 * @return Itemが可視で追加された場合はtrue
		 */
		bool submit(const RenderItem& item, const CameraFrustum* frustum = nullptr);

		/**
		 * @brief Opaqueは状態順、Transparentは背面から前面へ並べ替える。
		 */
		void sort();

		/**
		 * @brief 指定位置から連続する互換性のある非透明描画の数を取得する。
		 * @param first 先頭ItemのIndex。範囲外の場合は0。
		 * @return 同一DrawへまとめられるItem数。SkinningとParameter Overrideはまとめない。
		 */
		std::size_t getInstanceBatchSize(std::size_t first) const noexcept;

		/**
		 * @brief Queue内のItemを取得する。
		 * @return Queue内のItem
		 */
		std::span<const RenderItem> getItems() const noexcept { return m_items; }

	private:

		std::vector<RenderItem> m_items; //!< 描画Itemの配列
	};
} // namespace Engine