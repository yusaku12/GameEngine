#pragma once

#include <ozz/animation/runtime/sampling_job.h>
#include <ozz/base/maths/simd_math.h>
#include <ozz/base/maths/soa_transform.h>
#include "Assets\Animation\AnimationClipAsset.h"
#include "Assets\Animation\AnimatorControllerAsset.h"
#include "Assets\Animation\SkeletonAsset.h"
#include "Graphics\Renderer\SkinningPaletteSnapshot.h"

namespace Engine
{
	struct FootIKTarget;
	struct LookAtTarget;

	/**
	 * @brief GameObjectごとのController状態とozz評価Bufferを所有する。
	 * @thread_safety スレッドセーフではない。同一Instanceへのアクセスは直列化すること。
	 * 評価をJobSystem workerで実行する場合も、同時アクセスがないよう同期すること。
	 */
	class AnimatorInstance
	{
	public:

		AnimatorInstance() = default;
		~AnimatorInstance() = default;
		GE_DISABLE_COPY_AND_MOVE(AnimatorInstance);

		/**
		 * @brief 互換性を検証して再生Assetを設定し、Bind Poseを評価する。
		 * @param skeleton 再生対象SkeletonAsset。nullptrは不可。
		 * @param clip 再生対象AnimationClipAsset。nullptrは不可。
		 */
		bool setAssets(std::shared_ptr<const SkeletonAsset> skeleton, std::shared_ptr<const AnimationClipAsset> clip);

		/**
		 * @brief Controllerとstate順に解決済みのClipを設定する。
		 * @thread_safety メインスレッドからのみ呼び出すこと。
		 */
		bool setController(std::shared_ptr<const SkeletonAsset> skeleton,
			std::shared_ptr<const AnimatorControllerAsset> controller,
			std::vector<std::shared_ptr<const AnimationClipAsset>> clips);

		/**
		 * @brief イベントだけが変更されたClip snapshotを再生状態を維持して差し替える。
		 * @param clip AnimationAssetManagerから取得した新しいsnapshot。
		 * @thread_safety 評価と並行して呼び出してはならない。
		 */
		void refreshClipEvents(const std::shared_ptr<const AnimationClipAsset>& clip) noexcept;

		/**
		 * @brief Assetと再生状態、評価Bufferを解放する。
		 */
		void clear() noexcept;

		/**
		 * @brief 指定正規化時刻から再生を開始する。
		 * @param normalizedTime 正規化時刻。0.0未満は0.0、1.0超過は1.0として扱う。
		 */
		bool play(float normalizedTime = 0.0f) noexcept;

		/**
		 * @brief 単一Clipの時刻と姿勢を即時更新する。再生/一時停止状態を維持し、Root Motion移動は発生させない。
		 * @param normalizedTime 0から1へ制限する正規化時刻。非有限値は拒否する。
		 * @return 評価・Snapshot発行に成功した場合はtrue。失敗時は時刻と公開姿勢を維持する。
		 * @thread_safety 評価と並行して呼び出してはならない。
		 */
		bool seek(float normalizedTime);

		/**
		 * @brief 単一ClipのInstance固有Wrap Modeを変更する。共有AssetとControllerは変更しない。
		 * @param mode Once / Loop / PingPong。
		 * @return Clipが設定されModeが有効ならtrue。現在姿勢と再生状態は維持する。
		 * @thread_safety 評価と並行して呼び出してはならない。
		 */
		bool setWrapMode(AnimationWrapMode mode) noexcept;

		/** @brief 単一ClipのInstance固有Wrap Modeを取得する。 */
		AnimationWrapMode getWrapMode() const noexcept { return m_wrapMode; }

		/**
		 * @brief 指定stateを即時再生する。
		 * @param stateId 再生するstateのID。
		 * @param normalizedTime 正規化時刻。0.0未満は0.0、1.0超過は1.0として扱う。
		 * @return 再生に成功した場合はtrue、それ以外はfalse。
		 */
		bool play(AnimatorStateID stateId, float normalizedTime = 0.0f) noexcept;

		/**
		 * @brief 指定stateへozz BlendingJobによる遷移を開始する。
		 * @param stateId 遷移先のstateのID。
		 * @param duration 遷移時間(秒)。0.0f以下は即時遷移として扱う。
		 */
		bool crossFade(AnimatorStateID stateId, float duration) noexcept;

		/**
		 * @brief Float parameterを設定する。型不一致ではfalse。
		 * @param parameterId 設定するparameterのID。
		 * @param value 設定する値。
		 */
		bool setFloat(AnimatorParameterID parameterId, float value) noexcept;

		/** @brief Int型parameterを設定する。型不一致ではfalse。 */
		bool setInt(AnimatorParameterID parameterId, std::int32_t value) noexcept;

		/** @brief Bool型parameterを設定する。型不一致ではfalse。 */
		bool setBool(AnimatorParameterID parameterId, bool value) noexcept;

		/** @brief Trigger parameterを発火状態にする。型不一致ではfalse。 */
		bool setTrigger(AnimatorParameterID parameterId) noexcept;

		/**
		 * @brief Trigger parameterを解除する。型不一致ではfalse。
		 * @param parameterId 解除するparameterのID。
		 */
		bool resetTrigger(AnimatorParameterID parameterId) noexcept;

		/**
		 * @brief Float parameterの現在値を取得する。
		 * @param parameterId 取得するparameterのID。
		 * @param value 取得した値を格納する変数への参照。
		 * @return 取得に成功した場合はtrue、それ以外はfalse。
		 */
		bool getFloat(AnimatorParameterID parameterId, float& value) const noexcept;

		/** @brief Int型parameterの現在値を取得する。型不一致ではfalse。 */
		bool getInt(AnimatorParameterID parameterId, std::int32_t& value) const noexcept;

		/** @brief Bool型またはTrigger型parameterの現在値を取得する。型不一致ではfalse。 */
		bool getBool(AnimatorParameterID parameterId, bool& value) const noexcept;

		/** @brief Pops one animation event ID emitted by the most recent successful update. */
		bool consumeAnimationEvent(std::uint32_t& eventId) noexcept;

		/**
		 * @brief 現在stateのstable IDを返す。
		 */
		AnimatorStateID getCurrentState() const noexcept;

		/**
		 * @brief 遷移進捗を0から1で返す。
		 */
		float getTransitionProgress() const noexcept;

		/**
		 * @brief 現在姿勢を維持して時間更新を停止する。
		 */
		void pause() noexcept { m_playing = false; }

		/** @brief 時刻・PingPongの方向を変更せず再開する。Asset未設定時はfalse。 */
		bool resume() noexcept
		{
			if (m_skeleton == nullptr || (m_clip == nullptr && m_controller == nullptr))
				return false;
			m_playing = true;
			return true;
		}

		/**
		 * @brief 時間を進め、ozz runtimeで新しいPalette Snapshotを生成する。
		 * @details 同一Instanceへの他のアクセスと並行して呼び出してはならない。
		 * 再生方向はdeltaTimeと再生速度の符号で決まり、正規化開始時刻は0.0〜1.0へ制限される。
		 * @param deltaTime 前回updateからの経過時間(秒)。負値は逆再生として扱う。
		 * @param publishSnapshot falseの場合は後段のIKまたはpublishCurrentPoseでSnapshotを公開する。
		 */
		bool update(float deltaTime, bool publishSnapshot = true);

		/**
		 * @brief XYZ移動と回転の抽出を設定する。空の名前は先頭ルートを使用する。
		 * @param axes 抽出対象成分。無効な成分はGameObjectへ移さず姿勢に残す。
		 * @return ボーンと姿勢が有効な場合はtrue。有効化時の姿勢を基準とし、設定変更・seekは移動を発生させない。
		 * @thread_safety 評価と並行して呼び出してはならない。
		 */
		bool configureRootMotion(bool enabled, std::string_view jointName, RootMotionAxes axes = {});

		/**
		 * @brief 最後の正常なupdateが生成したモデル空間の移動差分。スケールは含まない。
		 */
		const Matrix& getRootMotionDelta() const noexcept { return m_rootMotionDelta; }

		/**
		 * @brief 再生速度を設定する。負値は逆再生として扱う。
		 * @param speed 正規化時刻の進行速度。1.0fで実時間と同じ速度、2.0fで2倍速、-1.0fで逆再生。
		 */
		void setSpeed(float speed) noexcept;

		/**
		 * @brief 現在の再生速度を取得する。
		 */
		float getSpeed() const noexcept { return m_speed; }

		/**
		 * @brief 時間が進行中かを取得する。
		 */
		bool isPlaying() const noexcept { return m_playing; }

		/**
		 * @brief Wrap Mode適用後の正規化時刻を取得する。
		 */
		float getNormalizedTime() const noexcept;

		/**
		 * @brief 現在までの符号付きLoop回数を取得する。
		 */
		std::int64_t getLoopCount() const noexcept
		{
			return m_controller != nullptr && m_currentStateIndex < m_states.size()
				? m_states[m_currentStateIndex].loopCount : m_loopCount;
		}

		/**
		 * @brief 最後に正常評価されたimmutable Palette Snapshotを取得する。
		 */
		std::shared_ptr<const SkinningPaletteSnapshot> getSnapshot() const noexcept { return m_publishedSnapshot; }

		/** @brief 現在設定されているSkeleton Assetを取得する。 */
		std::shared_ptr<const SkeletonAsset> getSkeletonAsset() const noexcept { return m_skeleton; }

		/** @brief 現在のモデル姿勢からPalette Snapshotを発行する。 */
		bool publishCurrentPose() { return publishPose(); }

		/**
		 * @brief 指定ジョイントのワールド位置を取得する。
		 * @param joint ジョイントインデックス。
		 * @param world GameObjectのワールド変換。
		 * @param position 取得した位置の格納先。
		 * @return 位置を取得できた場合はtrue。
		 */
		bool getJointWorldPosition(int joint, const Matrix& world, Vector3& position) const;

		/**
		 * @brief 指定ジョイントのワールド方向を取得する。
		 * @param joint ジョイントインデックス。
		 * @param localDirection ジョイントローカル空間の方向。
		 * @param world GameObjectのワールド変換。
		 * @param direction 正規化した方向の格納先。
		 * @return 方向を取得できた場合はtrue。
		 */
		bool getJointWorldDirection(int joint, const Vector3& localDirection, const Matrix& world,
			Vector3& direction) const;

		/**
		 * @brief 現在の姿勢へ足IKを適用する。
		 * @param targets 適用する足IKターゲット。
		 * @param pelvisOffset 骨盤のオフセット。
		 * @param world GameObjectのワールド変換。
		 * @param publishSnapshot trueの場合は適用後のPalette Snapshotを発行する。
		 * @return IKを適用できた場合はtrue。
		 */
		bool applyFootIK(std::span<const FootIKTarget> targets, const Vector3& pelvisOffset,
			const Matrix& world, bool publishSnapshot = true);

		/**
		 * @brief 現在の姿勢へLookAtを適用する。
		 * @param chain 先端から親へ並べたジョイントインデックス。
		 * @param target 注視位置と向きの設定。
		 * @param world GameObjectのワールド変換。
		 * @param useFootIK trueの場合は足IK適用後の姿勢を入力にする。
		 * @return LookAtを適用できた場合はtrue。
		 */
		bool applyLookAt(std::span<const int> chain, const LookAtTarget& target, const Matrix& world, bool useFootIK);

		/** @brief IK適用後の姿勢からPalette Snapshotを発行する。 */
		bool publishIKPose() { return publishPose(m_ikModelMatrices); }

	private:

		struct RootMotionTrack
		{
			Matrix inverseStart = Matrix::Identity;
			Matrix cycle = Matrix::Identity;
		};

		bool sampleRoot(const AnimationClipAsset& clip, float ratio, Matrix& root);

		bool buildRootTrack(const AnimationClipAsset& clip, RootMotionTrack& track);

		bool calculateRootDelta(const AnimationClipAsset& clip, const RootMotionTrack& track,
			AnimationWrapMode wrapMode, float oldTime, float newTime, double step, Matrix& delta);

		bool publishPose();

		bool publishPose(std::span<const ozz::math::Float4x4> models, bool publishSnapshot = true);

		bool getPoseRemoval(Matrix& removal) const;

		/**
		 * @brief Controller parameterの現在値を保持する。
		 */
		struct RuntimeParameter
		{
			AnimatorParameterID id = 0;                                //!< parameterのstable ID。AnimatorControllerAsset内で一意。
			AnimatorParameterType type = AnimatorParameterType::Float; //!< parameterの型。AnimatorControllerAsset内で一意。
			float floatValue = 0.0f;                                   //!< parameterの値。型に応じてfloatValue/intValue/boolValueのいずれかを使用する。
			std::int32_t intValue = 0;                                 //!< parameterの値。型に応じてfloatValue/intValue/boolValueのいずれかを使用する。
			bool boolValue = false;                                    //!< parameterの値。型に応じてfloatValue/intValue/boolValueのいずれかを使用する。
		};

		/**
		 * @brief 再生中のstateのozz runtime評価に必要な情報を保持する。
		 */
		struct RuntimeState
		{
			AnimatorStateID id = 0;                                        //!< stateのstable ID。AnimatorControllerAsset内で一意。
			std::shared_ptr<const AnimationClipAsset> clip;                //!< 再生中のClip。nullptrは未設定状態。
			std::unique_ptr<ozz::animation::SamplingJob::Context> context; //!< ozz runtimeのSamplingJob用Context。ozz runtimeが必要とする中間バッファを保持する。
			std::vector<ozz::math::SoaTransform> localTransforms;          //!< ozz runtimeのSamplingJob用出力バッファ。ozz runtimeが評価したLocal Transformを保持する。
			RootMotionTrack rootMotion;                                    //!< 再生中のClipのRoot Motionを保持する。ClipのWrap Modeに応じてcycleが変化する。
			float speed = 1.0f;                                            //!< 再生速度。負値は逆再生として扱う。
			float time = 0.0f;                                             //!< 再生中のClipの経過時間(秒)。ClipのWrap Modeに応じてClampまたはWrapされる。
			std::int64_t loopCount = 0;                                    //!< 再生中のClipの符号付きLoop回数。ClipのWrap Modeに応じて増減する。
			AnimationWrapMode wrapMode = AnimationWrapMode::Loop;          //!< 再生中のClipのWrap Mode。ClipのWrap Modeに応じてtimeとloopCountが変化する。
		};

		/**
		 * @brief RuntimeTransitionの条件判定に使用する。
		 */
		struct RuntimeCondition
		{
			std::size_t parameterIndex = 0;                             //!< parameterのインデックス。m_parameters[parameterIndex]が条件判定に使用するparameter。
			AnimatorConditionMode mode = AnimatorConditionMode::Equals; //!< 条件判定の方法。AnimatorControllerAsset内で一意。
			float floatThreshold = 0.0f;                                //!< 条件判定の閾値。parameterの型に応じてfloatThreshold/intThresholdのいずれかを使用する。
			std::int32_t intThreshold = 0;                              //!< 条件判定の閾値。parameterの型に応じてfloatThreshold/intThresholdのいずれかを使用する。
		};

		/**
		 * @brief RuntimeState間の遷移を表す。条件判定とBlendingJobの評価に使用する。
		 */
		struct RuntimeTransition
		{
			AnimatorTransitionID id = 0;              //!< transitionのstable ID。AnimatorControllerAsset内で一意。
			std::size_t sourceStateIndex = 0;         //!< 遷移元のstateのインデックス。m_states[sourceStateIndex]が遷移元のstate。
			std::size_t destinationStateIndex = 0;    //!< 遷移先のstateのインデックス。m_states[destinationStateIndex]が遷移先のstate。
			float duration = 0.0f;                    //!< 遷移時間(秒)。0.0f以下は即時遷移として扱う。
			float exitTime = 0.0f;                    //!< 遷移元のstateの正規化時刻。0.0f〜1.0fの範囲で指定する。
			bool hasExitTime = false;                 //!< 遷移元のstateの正規化時刻を使用するかどうか。trueで使用する、falseで使用しない。
			bool anyState = false;                    //!< 遷移元のstateがany stateかどうか。trueでany state、falseで特定のstate。
			std::vector<RuntimeCondition> conditions; //!< 遷移条件のリスト。条件判定に使用する。
		};

		/**
		 * @brief 指定正規化時刻でozz runtimeのモデル行列を評価する。Snapshotは公開しない。
		 * @param ratio 正規化時刻。0.0fでClip開始、1.0fでClip終了。
		 */
		bool samplePose(float ratio);

		/**
		 * @brief 現在のController姿勢のモデル行列を評価する。Snapshotは公開しない。
		 */
		bool sampleControllerPose();

		/**
		 * @brief 指定stateのClipをozz runtimeで評価する。
		 * @param state 評価するstate。
		 */
		bool sampleState(RuntimeState& state);

		/**
		 * @brief 遷移先stateへのブレンドを開始する。
		 * @param destinationStateIndex 遷移先stateのインデックス。
		 * @param duration 遷移時間（秒）。0以下の場合は即時遷移する。
		 */
		bool beginTransition(std::size_t destinationStateIndex, float duration) noexcept;

		/**
		 * @brief 遷移条件をすべて満たしているか判定する。
		 * @param transition 判定する遷移。
		 * @return すべての条件を満たす場合はtrue。
		 */
		bool conditionsPass(const RuntimeTransition& transition) const noexcept;

		/**
		 * @brief 遷移成立時に使用したTrigger parameterを解除する。
		 * @param transition 成立した遷移。
		 */
		void consumeTriggers(const RuntimeTransition& transition) noexcept;

		/**
		 * @brief 再生時間を進め、Wrap Modeに応じて時刻とLoop回数を更新する。
		 * @param state 更新するstate。
		 * @param deltaTime 経過時間（秒）。
		 */
		void advanceState(RuntimeState& state, float deltaTime) noexcept;

		/**
		 * @brief stable IDからstateのインデックスを検索する。
		 * @param stateId 検索するstate ID。
		 * @return 見つかったインデックス。未発見の場合はstate数を返す。
		 */
		std::size_t findState(AnimatorStateID stateId) const noexcept;

		/**
		 * @brief stable IDからparameterのインデックスを検索する。
		 * @param parameterId 検索するparameter ID。
		 * @return 見つかったインデックス。未発見の場合はparameter数を返す。
		 */
		std::size_t findParameter(AnimatorParameterID parameterId) const noexcept;

		/**
		 * @brief state内時刻を0から1の正規化時刻へ変換する。
		 * @param state 時刻を変換するstate。
		 * @return Wrap Mode適用後の正規化時刻。
		 */
		float normalizedTime(const RuntimeState& state) const noexcept;

		/**
		 * @brief 次の空きSnapshotを取得する。Ring Bufferが全て使用中の場合はnullptrを返す。
		 */
		SkinningPaletteSnapshot* acquireSnapshot() noexcept;

		std::shared_ptr<const SkeletonAsset> m_skeleton;                             //!< 再生対象SkeletonAsset。nullptrは未設定状態。
		std::shared_ptr<const AnimationClipAsset> m_clip;                            //!< 再生対象AnimationClipAsset。nullptrは未設定状態。
		std::shared_ptr<const AnimatorControllerAsset> m_controller;                 //!< 再生対象AnimatorControllerAsset。nullptrは未設定状態。
		std::vector<RuntimeState> m_states;                                          //!< 再生中のstateのozz runtime評価に必要な情報を保持する。
		std::vector<RuntimeParameter> m_parameters;                                  //!< 再生中のparameterのozz runtime評価に必要な情報を保持する。
		std::vector<RuntimeTransition> m_transitions;                                //!< 再生中のstate間の遷移を表す。条件判定とBlendingJobの評価に使用する。
		std::vector<std::uint32_t> m_animationEvents;
		std::size_t m_animationEventCursor = 0;
		std::vector<ozz::math::SoaTransform> m_blendedTransforms;                    //!< ozz runtimeのBlendingJob用出力バッファ。ozz runtimeが評価したBlended Transformを保持する。
		std::size_t m_currentStateIndex = 0;                                         //!< 再生中のstateのインデックス。m_states[m_currentStateIndex]が現在再生中のstate。
		std::size_t m_destinationStateIndex = 0;                                     //!< 遷移先のstateのインデックス。m_states[m_destinationStateIndex]が遷移先のstate。
		float m_transitionTime = 0.0f;                                               //!< 遷移開始からの経過時間(秒)。ClipのWrap Modeに応じてClampまたはWrapされる。
		float m_transitionDuration = 0.0f;                                           //!< 遷移時間(秒)。0.0f以下は即時遷移として扱う。
		bool m_transitioning = false;                                                //!< 遷移中かどうか。trueで遷移中、falseで遷移中ではない。
		std::unique_ptr<ozz::animation::SamplingJob::Context> m_samplingContext;     //!< ozz runtimeのSamplingJob用Context。ozz runtimeが必要とする中間バッファを保持する。
		std::vector<ozz::math::SoaTransform> m_localTransforms;                      //!< ozz runtimeのSamplingJob用出力バッファ。ozz runtimeが評価したLocal Transformを保持する。
		std::vector<ozz::math::Float4x4> m_modelMatrices;                            //!< ozz runtimeのSamplingJob用出力バッファ。ozz runtimeが評価したModel Matrixを保持する。
		std::vector<ozz::math::SoaTransform> m_ikLocalTransforms;                    //!< ozz runtimeのSamplingJob用出力バッファ。ozz runtimeが評価したLocal Transformを保持する。
		std::vector<ozz::math::Float4x4> m_ikModelMatrices;                          //!< ozz runtimeのSamplingJob用出力バッファ。ozz runtimeが評価したModel Matrixを保持する。
		std::vector<ozz::math::SoaTransform> m_lookAtLocalTransforms;                //!< ozz runtimeのSamplingJob用出力バッファ。ozz runtimeが評価したLocal Transformを保持する。
		std::vector<ozz::math::Float4x4> m_lookAtModelMatrices;                      //!< ozz runtimeのSamplingJob用出力バッファ。ozz runtimeが評価したModel Matrixを保持する。
		std::vector<Matrix> m_bindPoseCorrections;                                   //!< Import時の逆バインド行列とOzzレスト姿勢の差分補正。
		std::array<std::shared_ptr<SkinningPaletteSnapshot>, 3> m_snapshotRing;      //!< Ring Bufferとして保持するPalette Snapshot。Game threadが評価中のSnapshotとRender threadが参照中のSnapshotを分離する。
		std::shared_ptr<const SkinningPaletteSnapshot> m_publishedSnapshot;          //!< Render threadが参照中のPalette Snapshot。Game threadはこのSnapshotを更新しない。
		std::size_t m_nextSnapshot = 0;                                              //!< Ring Bufferの次に使用するSnapshotのインデックス。Game threadが評価中のSnapshotを指す。
		float m_time = 0.0f;                                                         //!< 再生中のClip内の現在時刻(秒)。ClipのWrap Modeに応じてClampまたはWrapされる。
		float m_speed = 1.0f;                                                        //!< 再生速度。1.0fで実時間と同じ速度、2.0fで2倍速、-1.0fで逆再生。
		AnimationWrapMode m_wrapMode = AnimationWrapMode::Loop;                      //!< 再生中のClipのWrap Mode。ClipのWrap Modeに応じてtimeとloopCountが変化する。
		std::int64_t m_loopCount = 0;                                                //!< 再生中のClipのLoop回数。ClipのWrap Modeに応じて符号付きで増減する。
		bool m_playing = false;                                                      //!< 再生中かどうか。trueで再生中、falseで停止中。
		bool m_rootMotionEnabled = false;                                            //!< Root Motionの有効化。trueで有効、falseで無効。
		RootMotionAxes m_rootMotionAxes;                                             //!< Root Motionの抽出対象成分。無効な成分はGameObjectへ移さず姿勢に残す。
		std::string m_rootMotionJointName;                                           //!< Root Motionの抽出対象ボーン名。空文字列は先頭ルートを使用する。
		std::size_t m_rootMotionJoint = 0;                                           //!< Root Motionの抽出対象ボーンのインデックス。
		Matrix m_rootReference = Matrix::Identity;                                   //!< Root Motionの参照姿勢。
		Matrix m_inverseRootReference = Matrix::Identity;                            //!< Root Motionの逆参照姿勢。
		Matrix m_rootMotionDelta = Matrix::Identity;                                 //!< Root Motionのデルタ変換。
		RootMotionTrack m_rootTrack;                                                 //!< Root Motionのトラック情報。
		std::unique_ptr<ozz::animation::SamplingJob::Context> m_rootSamplingContext; //!< Root Motionのozz runtime SamplingJob用Context。ozz runtimeが必要とする中間バッファを保持する。
	};
}
