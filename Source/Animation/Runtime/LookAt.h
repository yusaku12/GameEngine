#pragma once

#include <span>
#include "Core\Math\MathTypes.h"

namespace ozz::animation { class Skeleton; }
namespace ozz::math { struct SoaTransform; struct Float4x4; }

namespace Engine
{
	/**
	 * @brief LookAtソルバーが参照するターゲットと向きの設定。
	 */
	struct LookAtTarget
	{
		Vector3 position = Vector3::Zero; //!< ターゲット位置。
		Vector3 forward = Vector3::UnitZ; //!< 先端ジョイントのローカル前方向。
		Vector3 up = Vector3::UnitY;      //!< ターゲットの上方向。
		Vector3 offset = Vector3::Zero;  //!< 先端ジョイント内の注視位置オフセット。
		Vector3 pole = Vector3::UnitY;    //!< チェーンのねじれ方向を決めるポールベクトル。
		float weight = 1.0f;              //!< 全体の適用率。0で無効、1で完全に適用。
		float jointWeight = 0.5f;         //!< 先端以外のジョイントに適用する割合。
	};

	/**
	 * @brief ジョイントチェーンを回転させ、先端をターゲットへ向ける。
	 * @param skeleton 評価対象のスケルトン。
	 * @param chain 先端から親へ並べたジョイントインデックス。
	 * @param target 注視位置と向きの設定。
	 * @param locals 入出力するローカル変換。
	 * @param models 入出力するモデル行列。
	 * @return LookAtを正常に適用できた場合はtrue。
	 */
	bool solveLookAt(const ozz::animation::Skeleton& skeleton, std::span<const int> chain,
		const LookAtTarget& target, std::span<ozz::math::SoaTransform> locals,
		std::span<ozz::math::Float4x4> models);
}