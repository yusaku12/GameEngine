#pragma once

#include <array>
#include <chrono>
#include <filesystem>
#include <future>
#include <string>
#include <unordered_map>
#include <vector>
#include "Assets\AssetSourceTracker.h"
#include "Editor\Scene\SceneDocument.h"
#include "Editor\Assets\AssetDependencies.h"
#include "Editor\StateMachine\StateMachineGraphEditor.h"
#include "Editor\Animation\AnimatorControllerEditor.h"
#include "Core\Object\ObjectGUID.h"
#include "Graphics\Texture\TextureTypes.h"

struct ImVec2;

namespace Engine
{
	class GameObject;
	class Scene;
	class ShaderManager;

	struct AssetBrowserPreviewResult
	{
		std::vector<std::string> lines;
		std::array<float, 4> materialColor{};
		bool hasMaterialColor = false;
	};

	/**
	 * @brief Unity風のEditor DockSpaceと標準Panelを描画するクラス
	 * @thread_safety メインスレッドからのみ使用可能。
	 */
	class EditorUi
	{
	public:

		/**
		 * @brief Editor UIを構築する。
		 */
		EditorUi();
		~EditorUi();

		/**
		 * @brief Editorのメニューバー、DockSpace、標準Panelを描画する
		 * @param shaderManager ShaderManager オブジェクトのポインタ (省略可能)
		 * @param gameTextureId Game Viewに表示するImGui Texture Descriptor。
		 * @param gameWidth Game Viewの物理ピクセル幅。描画後に必要寸法へ更新する。
		 * @param gameHeight Game Viewの物理ピクセル高さ。描画後に必要寸法へ更新する。
		 */
		void draw(ShaderManager* shaderManager, std::uint64_t gameTextureId,
			std::uint32_t& gameWidth, std::uint32_t& gameHeight);

	private:

		void requestPlayTransition(bool start);
		std::vector<ObjectGUID> m_selectionBeforePlay;

		/**
		 * @brief Editorで生成するGameObjectの種類。
		 */
		enum class GameObjectCreateType
		{
			Empty,
			Model,
			Camera,
			Terrain
		};

		/**
		 * @brief Scene ViewのTransform Gizmo操作。
		 */
		enum class GizmoOperation
		{
			Translate,
			Rotate,
			Scale
		};

		/**
		 * @brief Main threadで新規Sceneを作成する。
		 */
		void newScene();

		/**
		 * @brief Windows標準ダイアログからSceneを選択して読み込む。
		 */
		void openScene();

		/**
		 * @brief 現在の保存先へSceneを保存する。
		 */
		void saveScene();

		/**
		 * @brief Windows標準ダイアログから保存先を選択してSceneを保存する。
		 */
		void saveSceneAs();

		/**
		 * @brief 選択中のGameObject階層をPrefabとして保存する。
		 */
		void saveSelectedAsPrefab();

		/**
		 * @brief ファイルからPrefabを読み込み、現在のSceneへ配置する。
		 */
		void instantiatePrefab();

		/**
		 * @brief Editor操作に応じたGameObjectを生成する。
		 * @param scene 生成先Scene。
		 * @param type 生成するGameObjectの種類。
		 * @param parent 親GameObject。Rootへ生成する場合はnullptr。
		 * @return 生成したGameObject。失敗した場合はnullptr。
		 */
		GameObject* createGameObject(Scene& scene, GameObjectCreateType type, GameObject* parent = nullptr);
		GameObject* createFromAssetDrop(Scene& scene, const std::filesystem::path& path, GameObject* parent);

		/**
		 * @brief HierarchyでGameObject生成を予約する。
		 * @param type 生成するGameObjectの種類。
		 * @param parent 親GameObject。Rootへ生成する場合はnullptr。
		 */
		void requestGameObjectCreation(GameObjectCreateType type, GameObject* parent = nullptr) noexcept;

		/**
		 * @brief GameObject生成Menuを描画する。
		 * @param parent 生成先の親GameObject。
		 */
		void drawGameObjectCreationMenu(GameObject* parent);

		/**
		 * @brief Editorのメニューバーを描画する
		 */
		void drawHierarchy();

		/**
		 * @brief 選択中GameObject群のTransform Gizmoを描画する。
		 */
		void drawSelectedObjectGizmo(const ImVec2& imagePosition, const ImVec2& imageSize);
		bool drawTerrainSculpt(const ImVec2& imagePosition, const ImVec2& imageSize,
			std::uint32_t width, std::uint32_t height, bool imageHovered);
		void selectObjectAtViewportPoint(const ImVec2& imagePosition, const ImVec2& imageSize,
			std::uint32_t width, std::uint32_t height);

		/**
		 * @brief RendererのGame Textureを表示する。
		 * @param textureId ImGuiで参照するTexture Descriptor。
		 * @param width Texture幅。
		 * @param height Texture高さ。
		 */
		void drawGameView(std::uint64_t textureId, std::uint32_t& width, std::uint32_t& height);

		/**
		 * @brief Hierarchy内のGameObjectノードを再帰的に描画する
		 */
		void drawGameObjectNode(GameObject& object);

		/**
		 * @brief Inspectorで操作するGameObjectを選択する
		 * @param object 選択するGameObject。選択解除時はnullptr
		 */
		void selectObject(GameObject* object);

		/**
		 * @brief Hierarchyの複数選択状態を切り替える。
		 * @param object 選択状態を切り替えるGameObject。
		 */
		void toggleObjectSelection(GameObject& object);

		/**
		 * @brief 複数選択されたGameObjectのうち、選択済み祖先を持たないものを取得する。
		 * @return 選択階層のルートGameObject。
		 */
		std::vector<GameObject*> getSelectedRoots() const;

		/**
		 * @brief 選択中のGameObject階層を複製する。
		 */
		void duplicateSelectedObjects();

		/**
		 * @brief EditorのDockSpaceを描画する
		 */
		void drawInspector();

		/**
		 * @brief Shader Debug Window / Hot Reload 管理パネルを描画する
		 * @param shaderManager ShaderManager オブジェクトのポインタ
		 */
		void drawShaderManager(ShaderManager* shaderManager);

		/**
		 * @brief Thread Debugパネルを描画する
		 */
		void drawThreadDebug();
		/** @brief CPU/GPUのFrame時間と履歴グラフを描画する */
		void drawPerformanceProfiler();
		/** @brief 物理デバッグ／プロファイラーパネルを描画する */
		void drawPhysicsDebug();
		/** @brief 開いているSceneのUI画像・WAV参照と欠損を表示する。 */
		void drawAssetDependencies();
		void requestAssetDependencyRefresh();
		void updateAssetDependencyRefresh();
		/** @brief 配布候補と既知の一時ファイルを表示する。 */
		void drawAssetDistribution();
		/** @brief Assets配下のファイルを検索・プレビュー・ドラッグできるブラウザー。 */
		void drawAssetBrowser();
		void requestAssetBrowserRefresh();
		void importExternalAssets();
		bool loadAssetBrowserTags();
		bool saveAssetBrowserTags() const;
		void updateAssetBrowserTasks();
		void selectAssetBrowserPath(const std::filesystem::path& path);

		struct AssetBrowserEntry
		{
			std::filesystem::path path;
			std::uintmax_t size = 0;
			std::string searchContent;
		};
		struct AssetBrowserScanResult
		{
			std::vector<AssetBrowserEntry> files;
			std::vector<Editor::AssetDependencyIssue> issues;
		};

		bool m_showShaderManager = false;                                         //!< シェーダーマネージャーパネルの表示フラグ
		bool m_showThreadDebug = false;                                           //!< スレッドデバッグパネルの表示フラグ
		bool m_showPerformanceProfiler = true;                                    //!< CPU/GPUプロファイラーパネルの表示フラグ
		bool m_showPhysicsDebug = false;                                          //!< 物理デバッグパネルの表示フラグ
		bool m_showStateMachineGraph = false;
		bool m_showAnimatorController = false;
		bool m_showAssetDependencies = false;
		bool m_assetDependencyRefreshPending = false;
		bool m_hasAssetDependencySnapshot = false;
		bool m_assetDependencyRefreshFailed = false;
		std::size_t m_missingAssetDependencyCount = 0;
		std::chrono::steady_clock::time_point m_nextAssetDependencyRefresh{};
		std::future<Editor::AssetDependencySnapshot> m_assetDependencyFuture;
		std::vector<Editor::AssetDependency> m_assetDependencies;
		std::vector<Editor::AssetDependencyIssue> m_assetDependencyIssues;
		std::string m_assetDependencyStatus;
		bool m_showAssetBrowser = true;
		bool m_assetBrowserRefreshPending = false;
		bool m_hasAssetBrowserSnapshot = false;
		bool m_assetBrowserSourceCheckPending = false;
		bool m_assetBrowserSourceKnown = false;
		bool m_assetBrowserReimportPending = false;
		bool m_assetBrowserReimportAudio = false;
		bool m_assetBrowserPreviewRequested = false;
		bool m_assetBrowserPreviewReady = false;
		bool m_assetBrowserTagsLoaded = false;
		AssetGUID m_assetBrowserSourceCheckGuid;
		AssetGUID m_assetBrowserReimportGuid;
		bool m_assetBrowserPreviewAttempted = false;
		std::future<AssetBrowserScanResult> m_assetBrowserFuture;
		std::future<std::pair<bool, AssetSourceStatus>> m_assetBrowserSourceCheckFuture;
		std::future<bool> m_assetBrowserReimportFuture;
		std::future<std::pair<std::filesystem::path, AssetBrowserPreviewResult>> m_assetBrowserPreviewFuture;
		std::vector<AssetBrowserEntry> m_assetBrowserFiles;
		std::vector<Editor::AssetDependencyIssue> m_assetBrowserIssues;
		std::vector<std::pair<AssetGUID, std::filesystem::path>> m_assetBrowserRegistryEntries;
		std::filesystem::path m_assetBrowserSelectedPath;
		AssetBrowserPreviewResult m_assetBrowserPreview;
		std::unordered_map<AssetGUID, std::string, ObjectGUIDHash> m_assetBrowserTags;
		std::array<char, 256> m_assetBrowserTagInput{};
		std::array<char, 256> m_assetBrowserSearch{};
		int m_assetBrowserTypeFilter = 0;
		AssetSourceStatus m_assetBrowserSourceStatus;
		TextureHandle m_assetBrowserPreviewTexture;
		AssetGUID m_assetBrowserTextureSettingsGuid;
		AssetGUID m_assetBrowserTagGuid;
		TextureLoadDesc m_assetBrowserTextureSettings;
		std::string m_assetBrowserStatus;
		bool m_showAssetDistribution = false;
		bool m_assetDistributionRefreshPending = false;
		bool m_hasAssetDistributionSnapshot = false;
		Editor::AssetDistributionInventory m_assetDistribution;
		std::string m_assetDistributionStatus;
		StateMachineGraphEditor m_stateMachineGraphEditor;
		AnimatorControllerEditor m_animatorControllerEditor;
		ObjectGUID m_observedSceneGuid{};                                        //!< Editor状態を紐付けたSceneのGUID
		ObjectGUID m_selectedObjectGuid{};                                       //!< Inspectorで選択中のGameObject GUID
		ObjectGUID m_sculptStrokeObjectGuid{};                                   //!< GUID of the Terrain owning the active viewport stroke.
		ObjectGUID m_hierarchyCreateParentGuid{};                                //!< 作成するGameObjectの親GUID
		GameObject* m_selectedObject = nullptr;                                   //!< Inspectorで選択中のGameObject
		std::vector<GameObject*> m_selectedObjects;                               //!< Hierarchyで選択中のGameObject
		std::vector<ObjectGUID> m_selectedObjectGuids;                           //!< Hierarchyで選択中のGameObject GUID
		GameObject* m_hierarchyCreateParent = nullptr;                            //!< 作成するGameObjectの親。nullptrならRoot
		std::array<char, 128> m_hierarchySearch{};                                //!< Hierarchyの検索文字列
		std::array<char, 128> m_objectName{};                                     //!< Inspectorで編集中のGameObject名
		Editor::SceneDocument m_sceneDocument;                                    //!< 編集中Sceneのファイル状態
		std::string m_prefabStatus;                                               //!< 直近のPrefab保存結果
		std::string m_hierarchyStatus;                                            //!< Hierarchy操作の結果
		std::string m_physicsRaycastResult;                                       //!< 直近の物理レイキャスト結果
		GameObjectCreateType m_hierarchyCreateType = GameObjectCreateType::Empty; //!< 生成予定のGameObject種別
		GizmoOperation m_gizmoOperation = GizmoOperation::Translate;              //!< Transform Gizmo操作
		float m_gridSnapStep = 1.0f;                                              //!< 移動スナップ間隔
		bool m_hierarchyCreateRequested = false;                                  //!< GameObject作成要求
		bool m_hierarchyDuplicateRequested = false;                               //!< GameObject複製要求
		bool m_hierarchyDeleteRequested = false;                                  //!< GameObject削除要求
		bool m_gridSnapEnabled = false;                                           //!< Transform Gizmoのスナップ有効状態
	};
} // namespace Engine
