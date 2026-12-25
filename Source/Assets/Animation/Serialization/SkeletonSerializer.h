#pragma once

#include "Assets\Animation\SkeletonAsset.h"

namespace Engine::Serialization
{
	/**
	 * @brief SkeletonAssetのシリアライズを行うクラス
	 */
	class SkeletonSerializer
	{
	public:

		/**
		 * @brief 指定パスからSkeletonAssetを読み込む
		 * @param path 読み込むファイルパス
		 * @param skeleton 読み込んだSkeletonAssetの出力先
		 * @return 読み込みに成功した場合はtrue
		 */
		bool load(const std::filesystem::path& path, SkeletonAsset& skeleton) const;
	};
}
