#pragma once

#include <ozz/animation/runtime/skeleton.h>
#include <ozz/base/maths/soa_transform.h>
#include "Core\Math\MathTypes.h"

namespace Engine
{
	/**
	 * @brief 足の逆運動学を解くためのターゲットと脚の設定。
	 */
	struct FootIKTarget
	{
		int hip = -1;                           //!< ヒップジョイントのインデックス。-1の場合、ヒップジョイントは無効です。
		int knee = -1;                          //!< 膝ジョイントのインデックス。-1の場合、膝ジョイントは無効です。
		int ankle = -1;                         //!< 足首ジョイントのインデックス。-1の場合、足首ジョイントは無効です。
		Vector3 kneeAxis = -Vector3::UnitX;     //!< 膝の軸ベクトル。膝の回転方向を定義します。
		Vector3 poleAxis = Vector3::UnitZ;      //!< ポール軸ベクトル。膝の方向を制御するために使用されます。
		Vector3 footUp = Vector3::UnitY; 	    //!< 足の上方向ベクトル。足の向きを制御するために使用されます。
		Vector3 footForward = Vector3::UnitZ;   //!< 足の前方向ベクトル。足の向きを制御するために使用されます。
		Vector3 position = Vector3::Zero; 	    //!< 足のターゲット位置。足が到達すべき目標位置を指定します。
		Vector3 normal = Vector3::UnitY;        //!< 足のターゲット法線ベクトル。足が接地する面の法線を指定します。
		float weight = 1.0f;                    //!< 足のIKの影響度を示す重み。0.0fの場合、IKは無効で、1.0fの場合、完全に適用されます。
		float soften = 1.0f;                    //!< 足のIKのソフト化パラメータ。値が大きいほど、足の動きが滑らかになります。
		bool alignFoot = true;                  //!< 足の整列フラグ。trueの場合、足はターゲット法線に整列します。
		std::optional<int> poleJoint;           //!< ポールジョイントのインデックス。オプションで、膝の方向を制御するために使用されます。存在しない場合は、膝の方向は自動的に計算されます。
		std::optional<Vector3> minimumPosition; //!< 足の最小位置。オプションで、足が到達できる最小位置を指定します。存在しない場合は、足の位置は制限されません。
		float minimumWeight = 1.0f;             //!< 足の最小位置の影響度を示す重み。0.0fの場合、最小位置は無効で、1.0fの場合、完全に適用されます。
	};

	/**
	 * @brief 足IKターゲットとスケルトン上の脚チェーンを検証する。
	 * @param skeleton 検証対象のスケルトン。
	 * @param targets 検証する足IKターゲット。
	 * @return すべてのターゲットが有効な場合はtrue。
	 */
	bool validateFootIKTargets(const ozz::animation::Skeleton& skeleton, std::span<const FootIKTarget> targets);

	/**
	 * @brief レスト姿勢から足IKの各軸を求め、ターゲットへ設定する。
	 * @param skeleton 軸の算出に使用するスケルトン。
	 * @param targets 軸を設定する足IKターゲット。
	 * @return すべての軸を設定できた場合はtrue。
	 */
	bool configureFootIKAxesFromRestPose(const ozz::animation::Skeleton& skeleton, std::span<FootIKTarget> targets);

	/**
	 * @brief ポール軸の基準を股関節の親ジョイントへ移す。
	 * @param skeleton 基準座標の変換に使用するスケルトン。
	 * @param targets ポール軸を更新する足IKターゲット。
	 * @return すべてのポール軸を変換できた場合はtrue。
	 */
	bool anchorFootIKPolesToHipParents(const ozz::animation::Skeleton& skeleton, std::span<FootIKTarget> targets);

	/**
	 * @brief 足IKを適用し、ローカル変換とモデル行列を更新する。
	 * @param skeleton 評価対象のスケルトン。
	 * @param targets 適用する足IKターゲット。
	 * @param pelvisOffset ルートジョイントへ加えるオフセット。
	 * @param locals 入出力するローカル変換。
	 * @param models 入出力するモデル行列。
	 * @param modelUp モデル空間の単位上方向。
	 * @return IKを正常に適用できた場合はtrue。
	 */
	bool solveFootIK(const ozz::animation::Skeleton& skeleton, std::span<const FootIKTarget> targets,
		const Vector3& pelvisOffset, std::span<ozz::math::SoaTransform> locals,
		std::span<ozz::math::Float4x4> models, const Vector3& modelUp = Vector3::UnitY);

	/**
	 * @brief 接地ヒットから足首の地面ターゲット位置を算出する。
	 * @param hitPoint 接地面上のヒット位置。
	 * @param normal 接地面の単位法線。
	 * @param footHeight 足首と接地面の距離。
	 * @param maxSlopeDegrees 接地可能な最大傾斜角（度）。
	 * @param target 算出したターゲット位置の格納先。
	 * @return 入力が有効で、傾斜条件を満たす場合はtrue。
	 */
	bool calculateFootIKGroundTarget(const Vector3& hitPoint, const Vector3& normal,
		float footHeight, float maxSlopeDegrees, Vector3& target) noexcept;

	/**
	 * @brief 足首の高さと向きから接地IKの適用率を算出する。
	 * @param ankle 足首の位置。
	 * @param groundTarget 足首の地面ターゲット位置。
	 * @param animatedUp アニメーション姿勢における足の上方向。
	 * @param groundNormal 接地面の単位法線。
	 * @param fadeDistance 適用率が減衰する距離。
	 * @param weight 算出した適用率の格納先。
	 * @return 入力が有効な場合はtrue。
	 */
	bool calculateFootIKContactWeight(const Vector3& ankle, const Vector3& groundTarget,
		const Vector3& animatedUp, const Vector3& groundNormal, float fadeDistance, float& weight) noexcept;
}
