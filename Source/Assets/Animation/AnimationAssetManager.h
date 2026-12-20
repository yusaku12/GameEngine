#pragma once

#include <atomic>
#include "Assets\Animation\AnimationClipAsset.h"
#include "Assets\Animation\AnimatorControllerAsset.h"
#include "Assets\Animation\SkeletonAsset.h"
#include "Core\CoreDefines.h"

namespace Engine
{
	/**
	 * @brief Skeleton と AnimationClip のロード、キャッシュ、アンロードを管理するシングルトン。
	 * @thread_safety Thread-safe.
	 */
	class AnimationAssetManager
	{
	public:

		static AnimationAssetManager& instance() noexcept;
		GE_DISABLE_COPY_AND_MOVE(AnimationAssetManager);

		/**
		 * @brief 指定パスの Skeleton をロードする。既にロード済みの場合はキャッシュを返す。
		 * @param path Skeleton アセットのパス
		 * @return SkeletonHandle
		 */
		SkeletonHandle loadSkeleton(const std::filesystem::path& path);

		/**
		 * @brief SkeletonAsset から Skeleton を作成する。既に同じ GUID の Skeleton が存在する場合はキャッシュを返す。
		 * @param asset SkeletonAsset
		 * @param cacheKey キャッシュキー (省略時は GUID を使用)
		 * @return SkeletonHandle
		 */
		SkeletonHandle createSkeleton(SkeletonAsset asset, const std::filesystem::path& cacheKey = {});

		/**
		 * @brief SkeletonHandle に対応する SkeletonAsset を指定パスに保存する。
		 * @param handle SkeletonHandle
		 * @param path 保存先のパス
		 * @return 保存に成功した場合は true
		 */
		bool saveSkeleton(SkeletonHandle handle, const std::filesystem::path& path);

		/**
		 * @brief SkeletonHandle に対応する SkeletonAsset を取得する。
		 * @param handle SkeletonHandle
		 * @return SkeletonAsset への shared_ptr。無効な handle の場合は nullptr。
		 */
		std::shared_ptr<const SkeletonAsset> getSkeleton(SkeletonHandle handle) const noexcept;

		/**
		 * @brief Skeletonの保存Pathを取得する。
		 * @param handle 取得するSkeleton Handle
		 * @return 保存Path。メモリ上のSkeletonは空Pathを返す
		 */
		std::filesystem::path getSkeletonPath(SkeletonHandle handle) const;

		/**
		 * @brief Skeleton の GUID から SkeletonHandle を検索する。
		 * @param guid Skeleton の GUID
		 * @return SkeletonHandle。見つからない場合は無効な handle。
		 */
		SkeletonHandle findSkeletonByGuid(const AssetGUID& guid) const noexcept;

		/**
		 * @brief SkeletonHandle に対応する Skeleton をアンロードする。
		 * @param handle SkeletonHandle
		 */
		void unloadSkeleton(SkeletonHandle handle) noexcept;

		/**
		 * @brief 指定パスの AnimationClip をロードする。既にロード済みの場合はキャッシュを返す。
		 * @param path AnimationClip アセットのパス
		 * @return AnimationClipHandle
		 */
		AnimationClipHandle loadClip(const std::filesystem::path& path);

		/**
		 * @brief 登録済みGUIDを優先し、未登録の場合は従来のパスからClipをロードする。
		 * @param guid ClipのGUID。無効な場合はpathのみを使用する。
		 * @param path 従来の参照パス。
		 * @return ClipHandle。GUID不一致や読み込み失敗時は無効。
		 */
		AnimationClipHandle loadClip(const AssetGUID& guid, const std::filesystem::path& path);

		/**
		 * @brief 登録済みClipの現在のパスを取得し、未登録なら従来のパスを使用する。
		 * @param guid ClipのGUID。
		 * @param fallback 未登録時に使用するパス。
		 * @param path 解決されたパス。参照先がメモリ内のみの場合は空。
		 * @return 台帳の検証に成功した場合はtrue。
		 */
		bool resolveClipPath(const AssetGUID& guid, const std::filesystem::path& fallback,
			std::filesystem::path& path) const;

		/**
		 * @brief 既存Skeletonに適合する外部ファイルのアニメーションをClipとして登録する。
		 * @param path アニメーションを含むFBX等のファイルパス
		 * @param skeleton 適用先SkeletonのHandle
		 * @return 登録されたClipのHandle配列。失敗時は空の配列
		 */
		std::vector<AnimationClipHandle> importClips(const std::filesystem::path& path, SkeletonHandle skeleton);

		/**
		 * @brief AnimationClipAsset から AnimationClip を作成する。既に同じ GUID の AnimationClip が存在する場合はキャッシュを返す。
		 * @param asset AnimationClipAsset
		 * @param cacheKey キャッシュキー (省略時は GUID を使用)
		 * @return AnimationClipHandle
		 */
		AnimationClipHandle createClip(AnimationClipAsset asset, const std::filesystem::path& cacheKey = {});

		/**
		 * @brief AnimationClipHandle に対応する AnimationClipAsset を指定パスに保存する。
		 * @param handle AnimationClipHandle
		 * @param path 保存先のパス
		 * @return 保存に成功した場合は true
		 */
		bool saveClip(AnimationClipHandle handle, const std::filesystem::path& path);

		/**
		 * @brief 保存済みClipのイベントを検証・保存して不変snapshotを更新する。
		 * @param handle 更新するClip。
		 * @param expected 編集開始時のsnapshot。別の更新があれば失敗する。
		 * @param events 新しいイベント。
		 * @return 保存とsnapshot更新に成功した場合はtrue。
		 */
		bool updateClipEvents(AnimationClipHandle handle,
			const std::shared_ptr<const AnimationClipAsset>& expected, std::vector<AnimationEvent> events);

		/** @brief Clipイベントの保存に伴い増加するrevisionを取得する。 */
		std::uint64_t getClipEventsRevision() const noexcept { return m_clipEventsRevision.load(); }

		/**
		 * @brief AnimationClipHandle に対応する AnimationClipAsset を取得する。
		 * @param handle AnimationClipHandle
		 * @return AnimationClipAsset への shared_ptr。無効な handle の場合は nullptr。
		 */
		std::shared_ptr<const AnimationClipAsset> getClip(AnimationClipHandle handle) const noexcept;

		/**
		 * @brief AnimationClipの保存Pathを取得する。
		 * @param handle 取得するAnimationClip Handle
		 * @return 保存Path。メモリ上のClipは空Pathを返す
		 */
		std::filesystem::path getClipPath(AnimationClipHandle handle) const;

		/**
		 * @brief AnimationClip の GUID から AnimationClipHandle を検索する。
		 * @param guid AnimationClip の GUID
		 * @return AnimationClipHandle。見つからない場合は無効な handle。
		 */
		AnimationClipHandle findClipByGuid(const AssetGUID& guid) const noexcept;

		/**
		 * @brief AnimationClipHandle に対応する AnimationClip をアンロードする。
		 * @param handle AnimationClipHandle
		 */
		void unloadClip(AnimationClipHandle handle) noexcept;

		/**
		 * @brief 指定パスのAnimator Controllerをロードする。
		 * @param path Animator Controllerのパス
		 */
		AnimatorControllerHandle loadController(const std::filesystem::path& path);

		/**
		 * @brief Controller assetをimmutable cacheへ登録する。
		 * @param asset Controller asset
		 * @param cacheKey キャッシュキー (省略時は GUID を使用)
		 * @return AnimatorControllerHandle
		 */
		AnimatorControllerHandle createController(AnimatorControllerAsset asset, const std::filesystem::path& cacheKey = {});

		/**
		 * @brief Controller assetを指定パスへ保存する。
		 * @param handle AnimatorControllerHandle
		 * @param path 保存先のパス
		 * @return 保存に成功した場合は true
		 */
		bool saveController(AnimatorControllerHandle handle, const std::filesystem::path& path);

		/**
		 * @brief 保存済みControllerを検証・保存してimmutable cache snapshotを更新する。
		 * @param handle 更新するController Handle
		 * @param asset 編集後のController。GUIDは既存値と一致する必要がある。
		 * @return 保存とsnapshot更新に成功した場合はtrue。
		 */
		bool updateController(AnimatorControllerHandle handle, AnimatorControllerAsset asset);

		/**
		 * @brief 世代が一致するController snapshotを取得する。
		 * @param handle AnimatorControllerHandle
		 * @return AnimatorControllerAsset への shared_ptr。無効な handle の場合は nullptr。
		 */
		std::shared_ptr<const AnimatorControllerAsset> getController(AnimatorControllerHandle handle) const noexcept;

		/**
		 * @brief Animator Controllerの保存Pathを取得する。
		 * @param handle 取得するController Handle
		 * @return 保存Path。メモリ上のControllerは空Pathを返す
		 */
		std::filesystem::path getControllerPath(AnimatorControllerHandle handle) const;

		/**
		 * @brief GUIDからController handleを検索する。
		 * @param guid AnimatorController の GUID
		 * @return AnimatorControllerHandle。見つからない場合は無効な handle。
		 */
		AnimatorControllerHandle findControllerByGuid(const AssetGUID& guid) const noexcept;

		/**
		 * @brief Controllerをcacheから除外する。
		 * @param handle AnimatorControllerHandle
		 */
		void unloadController(AnimatorControllerHandle handle) noexcept;

		/**
		 * @brief Skeleton と AnimationClip のキャッシュをすべてクリアする。
		 */
		void clear() noexcept;

	private:

		/**
		 * @brief Skeleton と AnimationClip のキャッシュエントリ。
		 * @tparam Asset SkeletonAsset または AnimationClipAsset
		 */
		template<class Asset>
		struct Entry
		{
			std::shared_ptr<const Asset> resource; //!< キャッシュされた SkeletonAsset または AnimationClipAsset への shared_ptr
			std::filesystem::path path;            //!< キャッシュされたアセットのパス
			std::uint32_t generation = 0;          //!< キャッシュの世代番号。アンロード時にインクリメントされる。
		};

		AnimationAssetManager() = default;
		~AnimationAssetManager() = default;

		/**
		 * @brief パスを正規化する。大文字小文字の違いを無視するために小文字に変換する。
		 * @param path 正規化するパス
		 * @return 正規化されたパス
		 */
		static std::filesystem::path normalizePath(const std::filesystem::path& path);

		mutable std::mutex m_mutex;                                                                //!< キャッシュの保護用 Mutex
		std::atomic<std::uint64_t> m_clipEventsRevision{ 0 };
		std::vector<Entry<SkeletonAsset>> m_skeletons;                                             //!< キャッシュされた SkeletonAsset のリスト
		std::vector<Entry<AnimationClipAsset>> m_clips;                                            //!< キャッシュされた AnimationClipAsset のリスト
		std::vector<Entry<AnimatorControllerAsset>> m_controllers;                                 //!< キャッシュされた AnimatorControllerAsset のリスト
		std::unordered_map<std::filesystem::path, SkeletonHandle> m_skeletonPaths;                 //!< パスから SkeletonHandle へのマッピング
		std::unordered_map<std::filesystem::path, AnimationClipHandle> m_clipPaths;                //!< パスから AnimationClipHandle へのマッピング
		std::unordered_map<std::filesystem::path, AnimatorControllerHandle> m_controllerPaths;     //!< パスから AnimatorControllerHandle へのマッピング
		std::unordered_map<AssetGUID, SkeletonHandle, ObjectGUIDHash> m_skeletonGuids;             //!< GUID から SkeletonHandle へのマッピング
		std::unordered_map<AssetGUID, AnimationClipHandle, ObjectGUIDHash> m_clipGuids;            //!< GUID から AnimationClipHandle へのマッピング
		std::unordered_map<AssetGUID, AnimatorControllerHandle, ObjectGUIDHash> m_controllerGuids; //!< GUID から AnimatorControllerHandle へのマッピング
		std::uint32_t m_nextSkeletonGeneration = 1;                                                //!< SkeletonHandle の世代番号の次の値
		std::uint32_t m_nextClipGeneration = 1;                                                    //!< AnimationClipHandle の世代番号の次の値
		std::uint32_t m_nextControllerGeneration = 1;                                              //!< AnimatorControllerHandle の世代番号の次の値
	};
}
