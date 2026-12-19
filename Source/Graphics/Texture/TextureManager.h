#pragma once

#include "Assets\Material\MaterialTypes.h"
#include "Graphics\Texture\TextureTypes.h"
#include "Graphics\Texture\Texture.h"
#include "Graphics\DirectX12\Resource\Descriptor.h"

namespace Engine
{
	class DX12Device;
	class DX12CommandQueue;
	class DX12Fence;
	class DX12ShaderVisibleDescriptorHeaps;

	/**
	 * @brief テクスチャの一元管理クラス
	 * @details
	 * - テクスチャのロード・キャッシング
	 * - テクスチャの生存期間管理
	 * - デフォルトテクスチャの提供
	 * - Renderer共有SRV Descriptor Heapからの割り当て
	 * @thread_safety Not thread-safe. Access must be synchronized externally.
	 */
	class TextureManager
	{
	public:

		/**
		 * @brief TextureManager を取得する（シングルトン）
		 * @return TextureManager インスタンスへの参照
		 */
		static TextureManager& instance() noexcept
		{
			static TextureManager instance;
			return instance;
		}

		GE_DISABLE_COPY_AND_MOVE(TextureManager);

		/**
		 * @brief テクスチャマネージャーを初期化する
		 * @param device DirectX 12 デバイス
		 * @param directQueue コマンドキュー
		 * @param directFence Fence（Upload コマンド追跡用）
		 * @param descriptorHeaps Renderer共有Shader Visible Descriptor Heap
		 * @return 初期化に成功した場合は true
		 */
		bool initialize(
			DX12Device& device,
			DX12CommandQueue& directQueue,
			DX12Fence& directFence,
			DX12ShaderVisibleDescriptorHeaps& descriptorHeaps);

		/**
		 * @brief テクスチャマネージャーを終了する
		 * @return 終了処理に成功した場合は true
		 */
		bool finalize();

		/**
		 * @brief テクスチャをロードする
		 * @param path テクスチャファイルのパス
		 * @return 割り当てたテクスチャハンドル。失敗時は無効なハンドル
		 */
		TextureHandle load(const std::filesystem::path& path)
		{
			return load(path, TextureLoadDesc{});
		}

		/**
		 * @brief テクスチャをロードする（カスタム設定）
		 * @param path テクスチャファイルのパス
		 * @param desc ロード設定。同一パスでも異なる設定は別リソースとして保持
		 * @return 割り当てたテクスチャハンドル。失敗時は無効なハンドル
		 */
		TextureHandle load(const std::filesystem::path& path, const TextureLoadDesc& desc);
		/**
		 * @brief Recreates every cached variant of a registered texture path in place.
		 * @details Existing handles remain valid; old GPU resources are retired through Texture's fence checks.
		 * @param guid Registered texture asset identifier.
		 * @return True when all loaded variants were refreshed or no variant was cached.
		 * @thread_safety Call at the editor/render thread barrier.
		 */
		bool refreshAsset(const AssetGUID& guid);
		/** @brief Reads saved per-asset import settings, returning false when no override exists. */
		bool getImportSettings(const AssetGUID& guid, TextureLoadDesc& settings) const;
		/** @brief Saves a versioned per-asset import override to local Library data. */
		bool setImportSettings(const AssetGUID& guid, const TextureLoadDesc& settings);
		/**
		 * @brief Loads an uncached texture for temporary editor previews.
		 * @details The caller must unload the returned handle when it is no longer displayed.
		 * @param path Texture file to load.
		 * @param desc Runtime texture settings.
		 * @return A transient texture handle, or an invalid handle on failure.
		 * @thread_safety Not thread-safe; call on the rendering/editor thread.
		 */
		TextureHandle loadTransient(const std::filesystem::path& path, const TextureLoadDesc& desc = {});

		/**
		 * @brief Texture Asset GUIDとPathを登録する。
		 * @param guid Texture Asset GUID
		 * @param path Texture AssetのPath
		 * @return 登録または同一内容の再登録に成功した場合はtrue
		 * @thread_safety Thread-safe.
		 */
		bool registerAssetPath(const AssetGUID& guid, const std::filesystem::path& path);

		/**
		 * @brief PathへGUIDを割り当てて登録する。同じPathには同じGUIDを返す。
		 * @param path Texture AssetのPath
		 * @return 登録したGUID。失敗時は無効GUID
		 * @thread_safety Thread-safe.
		 */
		AssetGUID registerAssetPath(const std::filesystem::path& path);

		/**
		 * @brief Imports a texture file into Assets and registers its persistent GUID.
		 * @details Existing Assets files are not copied. Invalid copies are retained for inspection.
		 * Material path hints and runtime caches do not yet follow moves. Conflicting runtime
		 * GUIDs are rejected. Failures can leave a registry entry or copied file.
		 * @param source Existing texture file.
		 * @param importedPath Receives the project-relative path on success.
		 * @return Persistent GUID on success, otherwise an invalid GUID with an error logged.
		 * @thread_safety Thread-safe for independent calls.
		 */
		AssetGUID importAssetPath(const std::filesystem::path& source, std::filesystem::path& importedPath);

		/**
		 * @brief GUIDに対応するTexture Asset Pathを取得する。
		 * @param guid Texture Asset GUID
		 */
		std::filesystem::path getAssetPath(const AssetGUID& guid) const;

		/**
		 * @brief GUIDに対応するTexture Assetをロードする。
		 * @param guid Texture Asset GUID
		 * @param desc ロード設定
		 * @return Texture Handle。未登録または失敗時は無効Handle
		 * @thread_safety GUID解決はThread-safe。Textureのロードは外部同期が必要。
		 */
		TextureHandle load(const AssetGUID& guid, const TextureLoadDesc& desc = {});

		/**
		 * @brief テクスチャを取得する
		 * @param handle テクスチャハンドル
		 * @return テクスチャへのポインタ。無効なハンドル時は nullptr
		 */
		Texture* get(TextureHandle handle) noexcept;

		/**
		 * @brief テクスチャを取得する（const）
		 * @param handle テクスチャハンドル
		 * @return テクスチャへのポインタ。無効なハンドル時は nullptr
		 */
		const Texture* get(TextureHandle handle) const noexcept;

		/**
		 * @brief テクスチャをアンロードする
		 * @param handle テクスチャハンドル
		 */
		void unload(TextureHandle handle) noexcept;

		/**
		 * @brief 全テクスチャをクリアする
		 * @warning フレーム中途でのクリアは避けること（GPU リソース使用中の場合あり）
		 */
		void clear() noexcept;

		/**
		 * @brief パスが既にロード済みか確認する
		 * @param path テクスチャファイルのパス
		 * @return ロード済みの場合は true
		 */
		bool exists(const std::filesystem::path& path) const noexcept;

		/**
		 * @brief TextureHandleに対応するBindless用SRV indexを取得する.
		 * @param handle テクスチャハンドル
		 * @return SRV index. 無効なハンドルの場合は UINT32_MAX
		 */
		std::uint32_t getSRVIndex(TextureHandle handle) const noexcept;

		/**
		 * @brief ロード済みテクスチャ数を取得する
		 * @return テクスチャ数
		 */
		uint32_t getLoadedTextureCount() const noexcept;

		/**
		 * @brief 白いデフォルトテクスチャを取得する
		 * @details ロード失敗時や初期化時に使用するフォールバック
		 * @return テクスチャハンドル
		 */
		TextureHandle getWhiteTexture() const noexcept { return m_defaultWhite; }

		/**
		 * @brief 黒いデフォルトテクスチャを取得する
		 * @return テクスチャハンドル
		 */
		TextureHandle getBlackTexture() const noexcept { return m_defaultBlack; }

		/**
		 * @brief 法線マップ用デフォルトテクスチャを取得する（青紫色）
		 * @return テクスチャハンドル
		 */
		TextureHandle getNormalTexture() const noexcept { return m_defaultNormal; }

		/**
		 * @brief Metallic 0、Roughness 1の既定Textureを取得する。
		 */
		TextureHandle getMetallicRoughnessTexture() const noexcept { return m_defaultMetallicRoughness; }

		/**
		 * @brief エラー用デフォルトテクスチャを取得する（マゼンタ色）
		 * @return テクスチャハンドル
		 */
		TextureHandle getErrorTexture() const noexcept { return m_defaultError; }

		/**
		 * @brief SRV ディスクリプタヒープを取得する
		 * @return Descriptor Heap への参照
		 */
		DX12DescriptorHeap& getDescriptorHeap() noexcept { return m_descriptorHeaps->resourceHeap(); }

		/**
		 * @brief SRV ディスクリプタヒープを取得する（const）
		 * @return Descriptor Heap への参照
		 */
		const DX12DescriptorHeap& getDescriptorHeap() const noexcept { return m_descriptorHeaps->resourceHeap(); }

		/** @brief Renderer共有のResource/Sampler Heap管理を取得する。 */
		DX12ShaderVisibleDescriptorHeaps& getShaderVisibleDescriptorHeaps() noexcept
		{
			return *m_descriptorHeaps;
		}

	private:

		TextureManager() = default;
		~TextureManager() = default;

		/**
		 * @brief デフォルトテクスチャを作成する
		 * @return 成功時は true
		 */
		bool createDefaultTextures();
		bool loadImportSettings();
		bool saveImportSettings(const std::unordered_map<AssetGUID, TextureLoadDesc, ObjectGUIDHash>& settings) const;

		/**
		 * @brief テクスチャを実際にロードする（キャッシュ処理なし）
		 * @param path 正規化されたファイルパス
		 * @param desc ロード設定
		 * @return 成功時はハンドル、失敗時は無効なハンドル
		 */
		TextureHandle loadInternal(const std::filesystem::path& path, const TextureLoadDesc& desc,
			bool addToCache = true);

		// リソース
		DX12Device* m_device = nullptr;            //!< DirectX 12 デバイス（非所有）
		DX12CommandQueue* m_directQueue = nullptr; //!< コマンドキュー（非所有）
		DX12Fence* m_directFence = nullptr;        //!< Fence（非所有）
		DX12ShaderVisibleDescriptorHeaps* m_descriptorHeaps = nullptr; //!< Renderer共有Descriptor Heap管理（非所有）

		/*
		* @brief Texture スロット情報
		*/
		struct TextureEntry
		{
			std::unique_ptr<Texture> texture;  //!< GPU Texture resource
			std::uint32_t generation = 0;      //!< Handle generation
		};

		std::vector<TextureEntry> m_textures; //!< Texture slots
		uint32_t m_nextGeneration = 1;        //!< 次に割り当てる世代番号。0は無効

		/*
		* @brief キャッシュ済みテクスチャ情報
		*/
		struct CachedTexture
		{
			TextureLoadDesc desc; //!< ロード設定
			TextureHandle handle; //!< 世代付きTexture Handle
		};

		std::unordered_multimap<std::filesystem::path, CachedTexture> m_pathToHandle;      //!< パス → ハンドルインデックスのマッピング
		std::unordered_map<AssetGUID, std::filesystem::path, ObjectGUIDHash> m_guidToPath; //!< GUIDからAsset Pathへの対応
		std::unordered_map<std::filesystem::path, AssetGUID> m_pathToGuid;                 //!< Asset PathからGUIDへの対応
		std::unordered_map<AssetGUID, TextureLoadDesc, ObjectGUIDHash> m_importSettings;
		mutable std::mutex m_assetPathMutex;                                               //!< GUIDとPathの対応を保護するMutex

		// デフォルトテクスチャ
		TextureHandle m_defaultWhite;             //!< White (1.0, 1.0, 1.0, 1.0)
		TextureHandle m_defaultBlack;             //!< Black (0.0, 0.0, 0.0, 1.0)
		TextureHandle m_defaultNormal;            //!< Normal (0.5, 0.5, 1.0, 1.0) - 青紫
		TextureHandle m_defaultMetallicRoughness; //!< Metallic 0、Roughness 1
		TextureHandle m_defaultError;             //!< Error (1.0, 0.0, 1.0, 1.0) - マゼンタ
	};
} // namespace Engine
