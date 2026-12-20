#include "Pch.h"
#include "Editor\ImGui\EditorUi.h"
#include "Assets\AssetRegistry.h"
#include "Assets\AssetImport.h"
#include "Assets\ManagedAssetImport.h"
#include "Assets\Material\Serialization\MaterialSerializer.h"
#include "Assets\Model\ModelManager.h"
#include "Assets\Model\Serialization\ModelSerializer.h"
#include "Audio\AudioSystem.h"
#include "Components\Animation\AnimatorComponent.h"
#include "Components\Rendering\CameraComponent.h"
#include "Components\Effects\ParticleEffectComponent.h"
#include "Components\Rendering\ModelRendererComponent.h"
#include "Components\Terrain\TerrainComponent.h"
#include "Core\Prefab\Prefab.h"
#include "Core\Prefab\PrefabSerializer.h"
#include "Core\Profiling\FrameProfiler.h"
#include "Core\Scene\SceneManager.h"
#include "Core\System\Dialog.h"
#include "Core\Threading\MainThreadDispatcher.h"
#include "Core\Threading\ThreadDebugStats.h"
#include "Editor\Components\Camera\FreeCameraController.h"
#include "Editor\Assets\AssetActions.h"
#include "Graphics\Camera\CameraManager.h"
#include "Graphics\Debug\DebugPrimitive.h"
#include "Graphics\Shader\ShaderManager.h"
#include "Graphics\Texture\TextureManager.h"
#include "Physics\PhysicsSystem.h"
#include "Physics\PhysicsWorld.h"
#include "Core\System\GameSession.h"
#include "UI\RuntimeUI.h"
#include <imgui.h>
#include <ImGuizmo.h>
#include <charconv>
#include <fstream>
#include <iomanip>
#include <optional>
#include "Core\Logging\Logger.h"
#include "Core\Containers\String.h"
#include "Core\Math\MathTypes.h"
#include "Core\Math\Transform.h"
#include "Core\GameObject\Component.h"
#include "Core\GameObject\ComponentRegistry.h"
#include "Core\GameObject\GameObject.h"
#include "Core\Scene\Scene.h"
#include "Core\Scene\TagManager.h"
#include "Core\Scene\LayerManager.h"
#include "Core\Math\Geometry.h"

namespace Engine
{
	namespace
	{
		/**
		 * @brief 大文字小文字を区別せずに文字列が含まれているかを判定する。
		 * @param text 検索対象の文字列
		 * @param query 検索する文字列
		 * @return 含まれている場合はtrue、含まれていない場合はfalse
		 */
		bool containsCaseInsensitive(const std::string_view text, const std::string_view query)
		{
			if (query.empty())
				return true;
			if (query.size() > text.size())
				return false;

			const auto equalsIgnoreCase = [](const char left, const char right)
				{
					const auto toLower = [](const unsigned char value)
						{
							return value >= 'A' && value <= 'Z' ? static_cast<unsigned char>(value + ('a' - 'A')) : value;
						};
					return toLower(static_cast<unsigned char>(left)) == toLower(static_cast<unsigned char>(right));
				};
			return std::search(text.begin(), text.end(), query.begin(), query.end(), equalsIgnoreCase) != text.end();
		}

		enum class BrowserAssetType
		{
			Image,
			Model,
			Prefab,
			Audio,
			Material,
			Other
		};

		BrowserAssetType browserAssetType(const std::filesystem::path& path)
		{
			std::wstring extension = path.extension().wstring();
			std::transform(extension.begin(), extension.end(), extension.begin(),
				[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
			if (extension == L".png" || extension == L".jpg" || extension == L".jpeg"
				|| extension == L".bmp" || extension == L".gif" || extension == L".tif"
				|| extension == L".tiff" || extension == L".ico" || extension == L".wdp"
				|| extension == L".jxr" || extension == L".dds" || extension == L".tga")
				return BrowserAssetType::Image;
			if (extension == L".model" || extension == L".mdl" || extension == L".fbx"
				|| extension == L".obj" || extension == L".gltf" || extension == L".glb"
				|| extension == L".dae" || extension == L".3ds" || extension == L".ply"
				|| extension == L".stl" || extension == L".pmx")
				return BrowserAssetType::Model;
			if (extension == L".prefab")
				return BrowserAssetType::Prefab;
			if (extension == L".wav")
				return BrowserAssetType::Audio;
			if (extension == L".mat" || extension == L".material")
				return BrowserAssetType::Material;
			return BrowserAssetType::Other;
		}

		const char* browserAssetTypeName(const BrowserAssetType type)
		{
			switch (type)
			{
			case BrowserAssetType::Image: return "Image";
			case BrowserAssetType::Model: return "Model";
			case BrowserAssetType::Prefab: return "Prefab";
			case BrowserAssetType::Audio: return "Audio";
			case BrowserAssetType::Material: return "Material";
			default: return "Other";
			}
		}

		bool searchableTextAsset(const std::filesystem::path& path)
			{
				std::wstring extension = path.extension().wstring();
				std::transform(extension.begin(), extension.end(), extension.begin(),
					[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
				static constexpr std::array<std::wstring_view, 17> extensions{
					L".txt", L".md", L".json", L".xml", L".yaml", L".yml", L".csv", L".ini",
					L".cfg", L".cpp", L".h", L".hpp", L".inl", L".hlsl", L".glsl", L".shader", L".fx"
				};
				return std::find(extensions.begin(), extensions.end(), extension) != extensions.end();
			}

			bool readSearchableText(const std::filesystem::path& path, const std::uintmax_t size,
				std::string& content)
			{
				content.clear();
				constexpr std::uintmax_t MAX_SEARCHABLE_TEXT_BYTES = 1024u * 1024u;
				if (size > MAX_SEARCHABLE_TEXT_BYTES)
					return true;
				std::ifstream file(path, std::ios::binary);
				content.resize(static_cast<std::size_t>(size));
				if (!file || !file.read(content.data(), static_cast<std::streamsize>(content.size())))
				{
					content.clear();
					return false;
				}
				if (content.find('\0') != std::string::npos)
					content.clear();
				return true;
			}

			bool validBrowserTags(const std::string_view tags) noexcept
			{
				if (tags.empty())
					return true;
				std::size_t count = 0;
				std::size_t begin = 0;
				while (begin < tags.size())
				{
					const std::size_t end = tags.find(',', begin);
					const std::size_t length = (end == std::string_view::npos ? tags.size() : end) - begin;
					if (length == 0 || length > 64 || ++count > 16
						|| (end != std::string_view::npos && end + 1 == tags.size()))
						return false;
					const std::string_view tag = tags.substr(begin, length);
					if (tag.front() == ' ' || tag.back() == ' '
						|| !std::all_of(tag.begin(), tag.end(), [](const unsigned char value)
							{
								return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z')
									|| (value >= '0' && value <= '9') || value == ' ' || value == '-' || value == '_' || value == '.';
							}))
						return false;
					if (end == std::string_view::npos)
						break;
					begin = end + 1;
				}
				return true;
			}

			bool parseHexGuidPart(const std::string_view text, std::uint64_t& value) noexcept
			{
				if (text.size() != 16)
					return false;
				const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
				return error == std::errc{} && end == text.data() + text.size();
			}

			AssetBrowserPreviewResult loadAssetBrowserPreview(const std::filesystem::path& path)
			{
				AssetBrowserPreviewResult preview;
				auto extension = path.extension().wstring();
				std::transform(extension.begin(), extension.end(), extension.begin(),
					[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
				if (extension == L".model" || extension == L".mdl")
				{
					ModelResource model;
					if (!Serialization::ModelSerializer{}.load(path, model))
					{
						preview.lines.emplace_back("Model data could not be loaded; inspect the engine log.");
						return preview;
					}
					std::size_t vertexCount = 0;
					std::size_t indexCount = 0;
					for (const auto& mesh : model.meshes)
					{
						vertexCount += mesh.vertices.size();
						indexCount += mesh.indices.size();
					}
					preview.lines.emplace_back("Meshes: " + std::to_string(model.meshes.size()));
					preview.lines.emplace_back("Vertices: " + std::to_string(vertexCount));
					preview.lines.emplace_back("Triangles: " + std::to_string(indexCount / 3));
					preview.lines.emplace_back("Material slots: " + std::to_string(model.materialSlots.size()));
					preview.lines.emplace_back("Nodes: " + std::to_string(model.nodes.size()));
					preview.lines.emplace_back("Animations: " + std::to_string(model.animations.size()
						+ model.animationClipGuids.size()));
					preview.lines.emplace_back(std::string("Skeleton: ") + (model.skeleton ? "Yes" : "No"));
				}
				else if (extension == L".mat" || extension == L".material")
				{
					MaterialAsset material;
					if (!Serialization::MaterialSerializer{}.load(path, material))
					{
						preview.lines.emplace_back("Material data could not be loaded; inspect the engine log.");
						return preview;
					}
					preview.lines.emplace_back("Name: " + material.name);
					preview.lines.emplace_back("Metallic: " + std::to_string(material.metallic));
					preview.lines.emplace_back("Roughness: " + std::to_string(material.roughness));
					preview.materialColor = { material.baseColor.x, material.baseColor.y,
						material.baseColor.z, material.baseColor.w };
					preview.hasMaterialColor = true;
					preview.lines.emplace_back("Surface: " + std::string(material.renderState.surfaceType
						== MaterialSurfaceType::Transparent ? "Transparent" : "Opaque"));
					preview.lines.emplace_back("Texture references: "
						+ std::to_string(static_cast<std::size_t>(material.textures.baseColor.isValid())
							+ static_cast<std::size_t>(material.textures.normal.isValid())
							+ static_cast<std::size_t>(material.textures.metallicRoughness.isValid())
							+ static_cast<std::size_t>(material.textures.ambientOcclusion.isValid())
							+ static_cast<std::size_t>(material.textures.emissive.isValid())));
				}
				else if (extension == L".prefab")
				{
					Prefab prefab;
					if (!Serialization::PrefabSerializer{}.load(path, prefab))
					{
						preview.lines.emplace_back("Prefab data could not be loaded; inspect the engine log.");
						return preview;
					}
					std::size_t nodeCount = 0;
					std::size_t componentCount = 0;
					const auto visit = [&](const auto& self, const PrefabNode& node, const std::size_t depth) -> void
						{
							++nodeCount;
							componentCount += node.componentTypes.size();
							if (preview.lines.size() < 24)
								preview.lines.emplace_back(std::string(std::min(depth, std::size_t{ 8 }) * 2, ' ')
									+ node.name + " (" + std::to_string(node.componentTypes.size()) + " components)");
							for (const auto& child : node.children)
								self(self, child, depth + 1);
						};
					visit(visit, prefab.getRoot(), 0);
					preview.lines.insert(preview.lines.begin(), "Prefab hierarchy");
					preview.lines.insert(preview.lines.begin() + 1, "Objects: " + std::to_string(nodeCount)
						+ "; components: " + std::to_string(componentCount));
				}
				return preview;
			}

		const char* assetSourceStateName(const AssetSourceFileState state)
		{
			switch (state)
			{
			case AssetSourceFileState::Unchanged: return "Unchanged";
			case AssetSourceFileState::Changed: return "Changed";
			case AssetSourceFileState::Missing: return "Missing";
			}
			return "Unknown";
		}

		bool supportsSafeTextureReimport(const std::filesystem::path& path)
		{
			std::wstring extension = path.extension().wstring();
			std::transform(extension.begin(), extension.end(), extension.begin(),
				[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
			static constexpr std::array<std::wstring_view, 11> supported{
				L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".tif", L".tiff",
				L".ico", L".wdp", L".jxr", L".dds"
			};
			return std::find(supported.begin(), supported.end(), extension) != supported.end();
		}

		bool supportsSafeAudioReimport(const std::filesystem::path& path)
		{
			return _wcsicmp(path.extension().c_str(), L".wav") == 0;
		}

		/**
		 * @brief GameObjectの階層構造を再帰的に検索し、名前が一致するかを判定する。
		 * @param object 検索対象のGameObject
		 * @param query 検索する文字列
		 * @return 一致する場合はtrue、一致しない場合はfalse
		 */
		bool hierarchyMatches(const GameObject& object, const std::string_view query)
		{
			if (containsCaseInsensitive(object.getName(), query))
				return true;
			for (std::size_t index = 0; index < object.getChildCount(); ++index)
			{
				if (hierarchyMatches(*object.getChild(index), query))
					return true;
			}
			return false;
		}

		/**
		 * @brief ThreadDebugTaskの列挙値を文字列に変換する。
		 * @param task ThreadDebugTaskの列挙値
		 * @return 文字列
		 */
		const char* threadDebugTaskName(const ThreadDebugTask task)
		{
			switch (task)
			{
			case ThreadDebugTask::GameUpdate: return "Game Update";
			case ThreadDebugTask::RenderUpdate: return "Render Update";
			case ThreadDebugTask::JobExecution: return "Job Execution";
			default: return "Unknown";
			}
		}

		void drawParticleEmitterGizmo(const GameObject& object, const ParticleEffectSettings& settings)
		{
			auto& debug = DebugPrimitive::instance();
			const Matrix world = object.getWorldMatrix();
			const Color shapeColor(0.25f, 0.8f, 1.0f, 1.0f);
			const Color directionColor(1.0f, 0.75f, 0.2f, 1.0f);
			if (settings.shape == ParticleEmissionShape::Sphere && settings.shapeRadius > 0.0f)
				debug.drawSphere(world, settings.shapeRadius, shapeColor);
			else if (settings.shape == ParticleEmissionShape::Box && settings.boxExtents.x > 0.0f
				&& settings.boxExtents.y > 0.0f && settings.boxExtents.z > 0.0f)
				debug.drawBox(world, settings.boxExtents, shapeColor);

			constexpr int segments = 32;
			constexpr float pi = 3.14159265358979323846f;
			const auto line = [&debug, &world](const Vector3& a, const Vector3& b, const Color& color)
				{
					debug.drawLine(Vector3::Transform(a, world), Vector3::Transform(b, world), color);
				};
			if (settings.shape == ParticleEmissionShape::Box && (settings.boxExtents.x == 0.0f
				|| settings.boxExtents.y == 0.0f || settings.boxExtents.z == 0.0f))
			{
				for (int i = 0; i < 8; ++i)
				{
					const Vector3 p((i & 1 ? 1.0f : -1.0f) * settings.boxExtents.x,
						(i & 2 ? 1.0f : -1.0f) * settings.boxExtents.y,
						(i & 4 ? 1.0f : -1.0f) * settings.boxExtents.z);
					if ((i & 1) == 0) line(p, p + Vector3(2 * settings.boxExtents.x, 0, 0), shapeColor);
					if ((i & 2) == 0) line(p, p + Vector3(0, 2 * settings.boxExtents.y, 0), shapeColor);
					if ((i & 4) == 0) line(p, p + Vector3(0, 0, 2 * settings.boxExtents.z), shapeColor);
				}
			}
			if (settings.shape == ParticleEmissionShape::Disk || settings.shape == ParticleEmissionShape::Cone)
			{
				const float y = settings.shape == ParticleEmissionShape::Cone ? settings.coneHeight : 0.0f;
				for (int i = 0; i < segments; ++i)
				{
					const float a = 2.0f * pi * static_cast<float>(i) / segments;
					const float b = 2.0f * pi * static_cast<float>(i + 1) / segments;
					const Vector3 point(std::cos(a) * settings.shapeRadius, y, std::sin(a) * settings.shapeRadius);
					line(point, Vector3(std::cos(b) * settings.shapeRadius, y,
						std::sin(b) * settings.shapeRadius), shapeColor);
					if (settings.shape == ParticleEmissionShape::Cone && i % (segments / 4) == 0)
						line(Vector3::Zero, point, shapeColor);
				}
			}
			Vector3 axis = settings.direction;
			axis.Normalize();
			const Vector3 helper = std::abs(axis.y) < 0.999f ? Vector3::UnitY : Vector3::UnitX;
			Vector3 tangent = axis.Cross(helper);
			tangent.Normalize();
			const Vector3 bitangent = axis.Cross(tangent);
			const float length = std::max(1.0f, settings.shape == ParticleEmissionShape::Box
				? std::max({ settings.boxExtents.x, settings.boxExtents.y, settings.boxExtents.z })
				: settings.shapeRadius);
			const float angle = settings.spreadAngleDegrees * pi / 180.0f;
			const Vector3 center = axis * (std::cos(angle) * length);
			const float radius = std::sin(angle) * length;
			line(Vector3::Zero, axis * length, directionColor);
			for (int i = 0; i < segments; ++i)
			{
				const float a = 2.0f * pi * static_cast<float>(i) / segments;
				const float b = 2.0f * pi * static_cast<float>(i + 1) / segments;
				const Vector3 start = center + (tangent * std::cos(a) + bitangent * std::sin(a)) * radius;
				const Vector3 end = center + (tangent * std::cos(b) + bitangent * std::sin(b)) * radius;
				line(start, end, directionColor);
				if (i % 8 == 0)
					line(Vector3::Zero, start, directionColor);
			}
		}
	}

	EditorUi::EditorUi()
	{
		Scene* scene = SceneManager::instance().createScene("EditorScene");
		if (scene != nullptr)
		{
			m_observedSceneGuid = scene->getGUID();
			GameObject* camera = createGameObject(*scene, GameObjectCreateType::Camera);
			createGameObject(*scene, GameObjectCreateType::Model);
			if (camera != nullptr)
				selectObject(camera);
		}
	}

	EditorUi::~EditorUi()
	{
		if (m_assetBrowserPreviewTexture.isValid())
			TextureManager::instance().unload(m_assetBrowserPreviewTexture);
	}

	void EditorUi::draw(ShaderManager* shaderManager, const std::uint64_t gameTextureId,
		std::uint32_t& gameWidth, std::uint32_t& gameHeight)
	{
		updateAssetDependencyRefresh();
		updateAssetBrowserTasks();
		if (!m_hasAssetBrowserSnapshot && !m_assetBrowserRefreshPending)
			requestAssetBrowserRefresh();
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		ImGui::SetNextWindowPos(viewport->WorkPos);
		ImGui::SetNextWindowSize(viewport->WorkSize);
		ImGui::SetNextWindowViewport(viewport->ID);
		const ImVec2 viewportEnd(viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y);
		ImGui::GetBackgroundDrawList()->AddRectFilled(
			viewport->Pos, viewportEnd, ImGui::GetColorU32(ImGuiCol_WindowBg));
		constexpr ImGuiWindowFlags rootFlags = ImGuiWindowFlags_NoDocking
			| ImGuiWindowFlags_NoTitleBar
			| ImGuiWindowFlags_NoCollapse
			| ImGuiWindowFlags_NoResize
			| ImGuiWindowFlags_NoMove
			| ImGuiWindowFlags_NoBringToFrontOnFocus
			| ImGuiWindowFlags_NoNavFocus
			| ImGuiWindowFlags_NoBackground;
		ImGui::Begin("##EditorRoot", nullptr, rootFlags);
		const ImGuiID dockspaceId = ImGui::GetID("GameEngineDockSpace");
		ImGui::DockSpace(dockspaceId, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_PassthruCentralNode);
		ImGui::End();

		if (ImGui::BeginMainMenuBar())
		{
			const bool playing = GameSession::instance().isPlaying();
			ImGui::BeginDisabled(playing);
			if (ImGui::BeginMenu("ファイル"))
			{
				if (ImGui::MenuItem("新規シーン"))
					newScene();
				if (ImGui::MenuItem("シーンを開く..."))
					openScene();
				if (ImGui::MenuItem("シーンを保存"))
					saveScene();
				if (!m_sceneDocument.status().empty())
				{
					ImGui::Separator();
					ImGui::TextDisabled("%s", m_sceneDocument.status().c_str());
				}
				if (!m_prefabStatus.empty())
					ImGui::TextDisabled("%s", m_prefabStatus.c_str());
				ImGui::EndMenu();
			}
			ImGui::EndDisabled();
			if (ImGui::BeginMenu("Window"))
			{
				ImGui::MenuItem("Shader Manager", nullptr, &m_showShaderManager);
				ImGui::MenuItem("Thread Debug", nullptr, &m_showThreadDebug);
				ImGui::MenuItem("Performance Profiler", nullptr, &m_showPerformanceProfiler);
				ImGui::MenuItem("Physics Debug", nullptr, &m_showPhysicsDebug);
				ImGui::MenuItem("State Machine", nullptr, &m_showStateMachineGraph);
				ImGui::MenuItem("Animator Controller", nullptr, &m_showAnimatorController);
				ImGui::MenuItem("Asset Browser", nullptr, &m_showAssetBrowser);
				ImGui::MenuItem("Asset References", nullptr, &m_showAssetDependencies);
				ImGui::MenuItem("Asset Distribution", nullptr, &m_showAssetDistribution);
				ImGui::EndMenu();
			}
			ImGui::BeginDisabled(!playing && m_assetBrowserReimportPending);
			if (ImGui::Button(playing ? "Stop" : "Play"))
				requestPlayTransition(!playing);
			ImGui::EndDisabled();
			ImGui::SameLine();
			ImGui::BeginDisabled(!playing);
			const bool paused = GameSession::instance().state() == PlayState::Paused;
			if (ImGui::Button(paused ? "Resume" : "Pause"))
				MainThreadDispatcher::instance().post([paused]
					{
						static_cast<void>(GameSession::instance().setPaused(!paused));
					});
			ImGui::SameLine();
			ImGui::BeginDisabled(!paused);
			if (ImGui::Button("Step"))
				MainThreadDispatcher::instance().post([]
					{
						static_cast<void>(GameSession::instance().step());
					});
			ImGui::EndDisabled();
			ImGui::EndDisabled();
			ImGui::SameLine();
			ImGui::TextUnformatted(paused ? "Paused" : (playing ? "Playing" : "Editing"));
			if (!GameSession::instance().status().empty())
			{
				ImGui::SameLine();
				ImGui::TextUnformatted(GameSession::instance().status().c_str());
			}
			ImGui::SameLine();
			if (!m_hasAssetDependencySnapshot)
			{
				if (ImGui::Button(m_assetDependencyRefreshPending ? "Assets: checking..." : "Assets: check unavailable"))
					m_showAssetDependencies = true;
			}
			else
			{
				const char* suffix = m_assetDependencyRefreshFailed ? " (check failed)"
					: m_assetDependencyRefreshPending ? " (checking)" : "";
				if (ImGui::Button(String::format("Assets: {} missing/unresolved, {} scan issues{}",
					m_missingAssetDependencyCount, m_assetDependencyIssues.size(), suffix).c_str()))
					m_showAssetDependencies = true;
			}
			ImGui::EndMainMenuBar();
		}

		drawHierarchy();
		drawGameView(gameTextureId, gameWidth, gameHeight);
		GameSession::instance().setParticlePreviewSelection(
			m_selectedObjects.size() == 1 ? m_selectedObjectGuid : ObjectGUID{});
		drawInspector();
		drawShaderManager(shaderManager);
		drawThreadDebug();
		drawPerformanceProfiler();
		drawPhysicsDebug();
		drawAssetBrowser();
		drawAssetDependencies();
		drawAssetDistribution();
		ImGui::BeginDisabled(GameSession::instance().isPlaying());
		m_stateMachineGraphEditor.draw(m_showStateMachineGraph);
		m_animatorControllerEditor.draw(m_showAnimatorController);
		ImGui::EndDisabled();
	}

	void EditorUi::requestAssetDependencyRefresh()
	{
		if (m_assetDependencyRefreshPending) return;
		m_assetDependencyRefreshPending = true;
		m_assetDependencyStatus = "Checking; previous results may be stale.";
		MainThreadDispatcher::instance().post([this]
			{
				try
				{
					std::vector<Editor::AssetDependency> captured;
					SceneManager::instance().forEachScene([&captured](const Scene& scene)
						{
							Editor::captureSceneDependencies(scene, captured);
						});
					const Scene* const active = SceneManager::instance().getActiveScene();
					const auto openPath = !GameSession::instance().isPlaying()
						&& active && m_sceneDocument.represents(*active)
						? m_sceneDocument.path() : std::filesystem::path{};
					const auto projectRoot = std::filesystem::current_path();
					m_assetDependencyFuture = std::async(std::launch::async,
						[projectRoot, openPath, captured = std::move(captured)]() mutable
						{
							return Editor::scanAssetDependencies(projectRoot, openPath, std::move(captured));
						});
				}
				catch (const std::bad_alloc&)
				{
					m_assetDependencyStatus = "Refresh failed: insufficient memory.";
					m_assetDependencyRefreshFailed = true;
					m_assetDependencyRefreshPending = false;
					m_nextAssetDependencyRefresh = std::chrono::steady_clock::now() + std::chrono::seconds(15);
					LOG_ERROR("[Asset References] {}", m_assetDependencyStatus);
				}
				catch (const std::length_error&)
				{
					m_assetDependencyStatus = "Refresh failed: too many references.";
					m_assetDependencyRefreshFailed = true;
					m_assetDependencyRefreshPending = false;
					m_nextAssetDependencyRefresh = std::chrono::steady_clock::now() + std::chrono::seconds(15);
					LOG_ERROR("[Asset References] {}", m_assetDependencyStatus);
				}
				catch (const std::system_error& error)
				{
					m_assetDependencyStatus = "Refresh failed: could not start scan.";
					m_assetDependencyRefreshFailed = true;
					m_assetDependencyRefreshPending = false;
					m_nextAssetDependencyRefresh = std::chrono::steady_clock::now() + std::chrono::seconds(15);
					LOG_ERROR("[Asset References] {} {}", m_assetDependencyStatus, error.what());
				}
			});
	}

	void EditorUi::updateAssetDependencyRefresh()
	{
		if (m_assetDependencyFuture.valid()
			&& m_assetDependencyFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		{
			try
			{
				auto snapshot = m_assetDependencyFuture.get();
				const auto missing = static_cast<std::size_t>(std::count_if(
					snapshot.entries.begin(), snapshot.entries.end(),
					[](const auto& entry) { return entry.status != Editor::AssetDependencyStatus::Available; }));
				std::string status = snapshot.issues.empty()
					? "Snapshot updated; changes after capture may not be reflected."
					: "Snapshot incomplete: see scan errors below.";
				m_missingAssetDependencyCount = missing;
				m_assetDependencies = std::move(snapshot.entries);
				m_assetDependencyIssues = std::move(snapshot.issues);
				m_assetDependencyStatus = std::move(status);
				m_hasAssetDependencySnapshot = true;
				m_assetDependencyRefreshFailed = false;
			}
			catch (const std::bad_alloc&)
			{
				m_assetDependencyStatus = "Refresh failed: insufficient memory; previous results may be stale.";
				m_assetDependencyRefreshFailed = true;
				LOG_ERROR("[Asset References] {}", m_assetDependencyStatus);
			}
			catch (const std::length_error&)
			{
				m_assetDependencyStatus = "Refresh failed: too many references; previous results may be stale.";
				m_assetDependencyRefreshFailed = true;
				LOG_ERROR("[Asset References] {}", m_assetDependencyStatus);
			}
			catch (const std::filesystem::filesystem_error& error)
			{
				m_assetDependencyStatus = "Refresh failed: filesystem error; previous results may be stale.";
				m_assetDependencyRefreshFailed = true;
				LOG_ERROR("[Asset References] {} {}", m_assetDependencyStatus, error.what());
			}
			catch (const std::system_error& error)
			{
				m_assetDependencyStatus = "Refresh failed: system error; previous results may be stale.";
				m_assetDependencyRefreshFailed = true;
				LOG_ERROR("[Asset References] {} {}", m_assetDependencyStatus, error.what());
			}
			m_assetDependencyRefreshPending = false;
			m_nextAssetDependencyRefresh = std::chrono::steady_clock::now() + std::chrono::seconds(15);
		}
		if (!m_assetDependencyRefreshPending && std::chrono::steady_clock::now() >= m_nextAssetDependencyRefresh)
			requestAssetDependencyRefresh();
	}

	void EditorUi::drawAssetDependencies()
	{
		if (!m_showAssetDependencies) return;
		if (!ImGui::Begin("Asset References", &m_showAssetDependencies))
		{
			ImGui::End();
			return;
		}
		ImGui::TextWrapped("Known Scene/Prefab references and saved Model/Material texture, material and animation paths under Assets. Automatically checked every 15 seconds after the previous scan.");
		ImGui::BeginDisabled(m_assetDependencyRefreshPending);
		if (ImGui::Button("Refresh"))
			requestAssetDependencyRefresh();
		ImGui::EndDisabled();
		if (!m_assetDependencyStatus.empty())
			ImGui::TextUnformatted(m_assetDependencyStatus.c_str());
		for (const auto& issue : m_assetDependencyIssues)
		{
			const auto path = String::fromWide(issue.path.c_str());
			ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "%s", path.c_str());
			ImGui::TextWrapped("%s", issue.message.c_str());
		}
		for (const auto& entry : m_assetDependencies)
		{
			ImGui::Separator();
			ImGui::Text("%s / %s (%s)", entry.scene.c_str(), entry.object.c_str(), entry.component.c_str());
			if (entry.objectGuid.isValid())
				ImGui::TextDisabled("Object ID: %016llX%016llX",
					static_cast<unsigned long long>(entry.objectGuid.high),
					static_cast<unsigned long long>(entry.objectGuid.low));
			const auto path = String::fromWide(entry.path.c_str());
			ImGui::TextWrapped("%s", path.c_str());
			if (entry.status == Editor::AssetDependencyStatus::MissingGuid)
				ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "Missing asset ID or unavailable registry.");
			else if (entry.status == Editor::AssetDependencyStatus::MissingFile)
				ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "Missing or unreadable file.");
			else if (entry.status == Editor::AssetDependencyStatus::Unresolved)
			{
				ImGui::TextColored(ImVec4(1, 0.7f, 0.3f, 1), "GUID-only reference cannot be verified without a path.");
				ImGui::TextDisabled("Asset ID: %016llX%016llX",
					static_cast<unsigned long long>(entry.guid.high),
					static_cast<unsigned long long>(entry.guid.low));
			}
			if (entry.status != Editor::AssetDependencyStatus::Available && entry.guid.isValid())
			{
				ImGui::PushID(static_cast<int>(entry.guid.high));
				ImGui::PushID(static_cast<int>(entry.guid.low));
				if (ImGui::Button("Relink GUID to existing asset..."))
				{
					static constexpr std::array filters{
						FileDialogFilter{ L"Assets", L"*.*" },
					};
					std::vector<std::filesystem::path> paths;
					const DialogResult result = Dialog::openFile(paths, L"Relink Asset",
						std::filesystem::path(L"Assets"), filters, false,
						static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw));
					if (result == DialogResult::Ok && paths.size() == 1)
					{
						const bool extensionMatches = entry.path.empty()
							|| _wcsicmp(entry.path.extension().c_str(), paths.front().extension().c_str()) == 0;
						if (!extensionMatches)
							m_assetDependencyStatus = "Relink rejected: the replacement extension must match the missing asset.";
						else if (AssetRegistry::instance().relink(entry.guid, paths.front()))
						{
							m_assetDependencyStatus = "Asset reference relinked; refreshing the dependency scan.";
							requestAssetDependencyRefresh();
						}
						else
							m_assetDependencyStatus = "Relink failed; the registry was not changed.";
					}
					else if (result != DialogResult::Cancel)
						m_assetDependencyStatus = "Relink dialog failed; the registry was not changed.";
				}
				ImGui::PopID();
				ImGui::PopID();
			}
		}
		ImGui::End();
	}

	void EditorUi::requestAssetBrowserRefresh()
	{
		if (m_assetBrowserRefreshPending)
			return;
		m_assetBrowserRefreshPending = true;
		m_assetBrowserStatus = "Scanning Assets...";
		try
		{
			const std::filesystem::path projectRoot = std::filesystem::current_path();
			m_assetBrowserFuture = std::async(std::launch::async, [projectRoot]
				{
					AssetBrowserScanResult result;
					const std::filesystem::path assets = projectRoot / L"Assets";
					std::error_code error;
					std::filesystem::recursive_directory_iterator iterator(assets,
						std::filesystem::directory_options::none, error);
					const std::filesystem::recursive_directory_iterator end;
					if (error)
					{
						result.issues.push_back({ assets, "Cannot open Assets directory: " + error.message() });
						return result;
					}

					while (iterator != end)
					{
						const std::filesystem::directory_entry entry = *iterator;
						const auto path = entry.path();
						const auto status = entry.symlink_status(error);
						if (error)
						{
							result.issues.push_back({ path, "Cannot inspect entry: " + error.message() });
							error.clear();
						}
						else if (std::filesystem::is_symlink(status))
						{
							if (entry.is_directory(error))
								iterator.disable_recursion_pending();
							if (error)
							{
								result.issues.push_back({ path, "Cannot inspect reparse point: " + error.message() });
								error.clear();
							}
							else
								result.issues.push_back({ path, "Reparse points are skipped by the asset browser." });
						}
						else if (std::filesystem::is_regular_file(status)
							&& path.filename() != L"AssetRegistry.assetdb"
							&& path.filename() != L"AssetRegistry.assetdb.lock")
						{
							const std::uintmax_t size = entry.file_size(error);
							if (error)
							{
								result.issues.push_back({ path, "Cannot read file size: " + error.message() });
								error.clear();
							}
							else
							{
								AssetBrowserEntry asset{ path.lexically_relative(projectRoot), size };
								if (searchableTextAsset(path)
									&& !readSearchableText(path, size, asset.searchContent))
									result.issues.push_back({ path, "Cannot read text content for search." });
								result.files.push_back(std::move(asset));
							}
						}

						iterator.increment(error);
						if (error)
						{
							result.issues.push_back({ path, "Directory scan stopped: " + error.message() });
							break;
						}
					}
					std::sort(result.files.begin(), result.files.end(),
						[](const auto& left, const auto& right)
						{
							return _wcsicmp(left.path.c_str(), right.path.c_str()) < 0;
						});
					return result;
				});
		}
		catch (const std::bad_alloc&)
		{
			m_assetBrowserRefreshPending = false;
			m_assetBrowserStatus = "Asset scan could not start: insufficient memory.";
			LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
		}
		catch (const std::length_error&)
		{
			m_assetBrowserRefreshPending = false;
			m_assetBrowserStatus = "Asset scan could not start: path or file list is too large.";
			LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
		}
		catch (const std::system_error& error)
		{
			m_assetBrowserRefreshPending = false;
			m_assetBrowserStatus = "Asset scan could not start; see log.";
			LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserStatus, error.what());
		}
	}

	void EditorUi::importExternalAssets()
	{
		static constexpr std::array filters{
			FileDialogFilter{ L"Supported Assets", L"*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff;*.ico;*.wdp;*.jxr;*.dds;*.tga;*.wav;*.model;*.mdl;*.mat;*.material" },
		};
		std::vector<std::filesystem::path> sources;
		const DialogResult result = Dialog::openFile(sources, L"Import Assets", {}, filters, true,
			static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw));
		if (result == DialogResult::Cancel)
			return;
		if (result != DialogResult::Ok || sources.empty())
		{
			m_assetBrowserStatus = "External asset import dialog failed.";
			LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
			return;
		}

		std::size_t importedCount = 0;
		std::size_t failedCount = 0;
		for (const auto& source : sources)
		{
			std::wstring extension = source.extension().wstring();
			std::transform(extension.begin(), extension.end(), extension.begin(),
				[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
			bool succeeded = false;
			try
			{
				if (browserAssetType(source) == BrowserAssetType::Image)
				{
					std::filesystem::path importedPath;
					succeeded = TextureManager::instance().importAssetPath(source, importedPath).isValid();
				}
				else if (extension == L".wav" && AudioSystem::validateWav(source))
				{
					std::filesystem::path importedPath;
					std::error_code error;
					bool copied = false;
					if (AssetImport::importFile(L".", source, L"Audio", importedPath, copied, error))
					{
						const AudioClipHandle clip = AudioSystem::instance().load(importedPath);
						const AssetGUID guid = clip.isValid()
							? AssetRegistry::instance().registerPath(importedPath) : AssetGUID{};
						succeeded = guid.isValid();
						if (succeeded && copied
							&& !AssetRegistry::instance().recordSource(guid, source))
							LOG_ERROR("[Asset Browser] WAV imported, but its source record could not be saved.");
						if (!succeeded)
							LOG_ERROR("[Asset Browser] WAV import failed after copying '{}'; copied file was retained.",
								String::fromWide(importedPath.c_str()).c_str());
					}
					else
						LOG_ERROR("[Asset Browser] WAV copy failed: {}", error.message());
				}
				else if (extension == L".model" || extension == L".mdl")
				{
					std::filesystem::path importedPath;
					succeeded = ManagedAssetImport::model(source, importedPath).isValid();
				}
				else if (extension == L".mat" || extension == L".material")
				{
					std::filesystem::path importedPath;
					succeeded = ManagedAssetImport::material(source, importedPath).isValid();
				}
				else
					LOG_ERROR("[Asset Browser] Unsupported external asset type: {}",
						String::fromWide(source.c_str()).c_str());
			}
			catch (const std::bad_alloc&)
			{
				LOG_ERROR("[Asset Browser] Import failed because memory allocation was unavailable.");
			}
			catch (const std::length_error&)
			{
				LOG_ERROR("[Asset Browser] Import failed because an asset exceeded supported limits.");
			}
			catch (const std::filesystem::filesystem_error& error)
			{
				LOG_ERROR("[Asset Browser] Import failed: {}", error.what());
			}
			catch (const std::system_error& error)
			{
				LOG_ERROR("[Asset Browser] Import failed: {}", error.what());
			}
			if (succeeded)
				++importedCount;
			else
				++failedCount;
		}
		m_assetBrowserStatus = "Imported " + std::to_string(importedCount)
			+ " asset(s); " + std::to_string(failedCount) + " failed.";
		requestAssetBrowserRefresh();
	}

	bool EditorUi::loadAssetBrowserTags()
	{
		const std::filesystem::path path = L"Library\\AssetBrowserTags.txt";
		std::error_code error;
		if (!std::filesystem::exists(path, error))
		{
			if (error)
			{
				LOG_ERROR("[Asset Browser] Cannot inspect local tag metadata: {}", error.message());
				return false;
			}
			m_assetBrowserTags.clear();
			return true;
		}
		std::ifstream file(path);
		std::string line;
		if (!file || !std::getline(file, line) || line != "GE_ASSET_BROWSER_TAGS_V1")
		{
			LOG_ERROR("[Asset Browser] Local tag metadata has an invalid header.");
			return false;
		}
		std::unordered_map<AssetGUID, std::string, ObjectGUIDHash> loaded;
		try
		{
			while (std::getline(file, line))
			{
				const std::size_t separator = line.find('\t');
				AssetGUID guid;
				if (line.size() > 512 || separator != 32
					|| !parseHexGuidPart(std::string_view(line).substr(0, 16), guid.high)
					|| !parseHexGuidPart(std::string_view(line).substr(16, 16), guid.low)
					|| !guid.isValid() || !validBrowserTags(std::string_view(line).substr(separator + 1))
					|| !loaded.emplace(guid, line.substr(separator + 1)).second)
				{
					LOG_ERROR("[Asset Browser] Local tag metadata contains an invalid or duplicate record.");
					return false;
				}
			}
			if (file.bad())
			{
				LOG_ERROR("[Asset Browser] Failed reading local tag metadata.");
				return false;
			}
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[Asset Browser] Insufficient memory to load local tag metadata.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[Asset Browser] Local tag metadata exceeds supported capacity.");
			return false;
		}
		m_assetBrowserTags = std::move(loaded);
		return true;
	}

	bool EditorUi::saveAssetBrowserTags() const
	{
		std::error_code error;
		std::filesystem::create_directories(L"Library", error);
		if (error)
		{
			LOG_ERROR("[Asset Browser] Cannot create local tag directory: {}", error.message());
			return false;
		}
		static std::atomic<std::uint64_t> sequence{ 0 };
		const std::filesystem::path destination = L"Library\\AssetBrowserTags.txt";
		const std::filesystem::path temporary = destination.wstring() + L".tmp-"
			+ std::to_wstring(GetCurrentProcessId()) + L"-"
			+ std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed));
		struct TemporaryCleanup
		{
			std::filesystem::path path;
			~TemporaryCleanup() { if (!path.empty()) DeleteFileW(path.c_str()); }
		} cleanup{ temporary };
		std::vector<std::pair<AssetGUID, std::string>> ordered;
		try
		{
			ordered.reserve(m_assetBrowserTags.size());
			for (const auto& entry : m_assetBrowserTags)
			{
				if (!entry.first.isValid() || !validBrowserTags(entry.second))
				{
					LOG_ERROR("[Asset Browser] Refusing to save invalid asset tags.");
					return false;
				}
				if (!entry.second.empty())
					ordered.push_back(entry);
			}
			std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right)
				{
					return left.first.high != right.first.high
						? left.first.high < right.first.high : left.first.low < right.first.low;
				});
			std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
			if (!file)
			{
				LOG_ERROR("[Asset Browser] Cannot create local tag metadata.");
				return false;
			}
			file << "GE_ASSET_BROWSER_TAGS_V1\n";
			for (const auto& [guid, tags] : ordered)
			{
				file << std::hex << std::setfill('0') << std::setw(16) << guid.high
					<< std::setw(16) << guid.low << std::dec << '\t' << tags << '\n';
				if (!file)
				{
					LOG_ERROR("[Asset Browser] Failed writing local tag metadata.");
					return false;
				}
			}
			file.flush();
			if (!file)
			{
				LOG_ERROR("[Asset Browser] Failed flushing local tag metadata.");
				return false;
			}
			file.close();
			if (!MoveFileExW(temporary.c_str(), destination.c_str(),
				MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			{
				LOG_ERROR("[Asset Browser] Cannot atomically replace local tag metadata (Windows error {}).",
					GetLastError());
				return false;
			}
			cleanup.path.clear();
			return true;
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[Asset Browser] Insufficient memory to save local tag metadata.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[Asset Browser] Local tag metadata exceeds supported capacity.");
			return false;
		}
	}

	void EditorUi::updateAssetBrowserTasks()
	{
		if (m_assetBrowserFuture.valid()
			&& m_assetBrowserFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		{
			try
			{
				AssetBrowserScanResult result = m_assetBrowserFuture.get();
				m_assetBrowserFiles = std::move(result.files);
				m_assetBrowserIssues = std::move(result.issues);
				m_hasAssetBrowserSnapshot = true;
				m_assetBrowserPreviewRequested = false;
				m_assetBrowserPreviewReady = false;
				m_assetBrowserStatus = m_assetBrowserIssues.empty()
					? "Asset list updated."
					: "Asset list is incomplete; review scan issues below.";
				if (!AssetRegistry::instance().snapshot(m_assetBrowserRegistryEntries))
				{
					m_assetBrowserStatus = "Asset list loaded, but the registry could not be read.";
					m_assetBrowserRegistryEntries.clear();
				}
				if (!m_assetBrowserSelectedPath.empty()
					&& std::none_of(m_assetBrowserFiles.begin(), m_assetBrowserFiles.end(),
						[this](const AssetBrowserEntry& entry)
						{
							return entry.path.lexically_normal() == m_assetBrowserSelectedPath.lexically_normal();
						}))
					selectAssetBrowserPath({});
			}
			catch (const std::bad_alloc&)
			{
				m_assetBrowserStatus = "Asset scan failed: insufficient memory; previous results retained.";
				LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
			}
			catch (const std::length_error&)
			{
				m_assetBrowserStatus = "Asset scan failed: path or file list is too large; previous results retained.";
				LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
			}
			catch (const std::filesystem::filesystem_error& error)
			{
				m_assetBrowserStatus = "Asset scan failed: filesystem error; previous results retained.";
				LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserStatus, error.what());
			}
			catch (const std::system_error& error)
			{
				m_assetBrowserStatus = "Asset scan failed: system error; previous results retained.";
				LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserStatus, error.what());
			}
			m_assetBrowserRefreshPending = false;
		}

		if (m_assetBrowserSourceCheckFuture.valid()
			&& m_assetBrowserSourceCheckFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		{
			try
			{
				auto [succeeded, status] = m_assetBrowserSourceCheckFuture.get();
				m_assetBrowserSourceCheckPending = false;
				const auto selected = std::find_if(m_assetBrowserRegistryEntries.begin(),
					m_assetBrowserRegistryEntries.end(), [this](const auto& entry)
					{
						return entry.second.lexically_normal()
							== m_assetBrowserSelectedPath.lexically_normal();
					});
				if (selected != m_assetBrowserRegistryEntries.end()
					&& selected->first == m_assetBrowserSourceCheckGuid)
				{
					m_assetBrowserSourceKnown = succeeded;
					m_assetBrowserSourceStatus = std::move(status);
					if (!succeeded)
						m_assetBrowserStatus = "Import source check failed; see the engine log.";
					else if (!m_assetBrowserSourceStatus.hasRecord)
						m_assetBrowserStatus = "No local import source is recorded for this asset.";
					else
						m_assetBrowserStatus = "Import source check completed.";
				}
			}
			catch (const std::bad_alloc&)
			{
				m_assetBrowserSourceCheckPending = false;
				m_assetBrowserSourceKnown = false;
				m_assetBrowserStatus = "Import source check failed: insufficient memory.";
				LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
			}
			catch (const std::length_error&)
			{
				m_assetBrowserSourceCheckPending = false;
				m_assetBrowserSourceKnown = false;
				m_assetBrowserStatus = "Import source check failed: source data exceeds supported limits.";
				LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
			}
			catch (const std::filesystem::filesystem_error& error)
			{
				m_assetBrowserSourceCheckPending = false;
				m_assetBrowserSourceKnown = false;
				m_assetBrowserStatus = "Import source check failed; see log.";
				LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserStatus, error.what());
			}
			catch (const std::system_error& error)
			{
				m_assetBrowserSourceCheckPending = false;
				m_assetBrowserSourceKnown = false;
				m_assetBrowserStatus = "Import source check failed; see log.";
				LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserStatus, error.what());
			}
		}

		if (m_assetBrowserReimportFuture.valid()
			&& m_assetBrowserReimportFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		{
			try
			{
				const bool succeeded = m_assetBrowserReimportFuture.get();
				m_assetBrowserReimportPending = false;
				if (succeeded && m_assetBrowserReimportAudio)
				{
					std::filesystem::path audioPath;
					const AudioClipHandle reloaded = AssetRegistry::instance().find(
						m_assetBrowserReimportGuid, audioPath)
						? AudioSystem::instance().reload(audioPath) : AudioClipHandle{};
					m_assetBrowserStatus = reloaded.isValid()
						? "WAV reimported and cached clip refreshed."
						: "WAV was reimported, but cache refresh failed; inspect the log and retry.";
				}
				else if (succeeded)
				{
					std::filesystem::path texturePath;
					const bool refreshed = AssetRegistry::instance().find(m_assetBrowserReimportGuid, texturePath)
						&& TextureManager::instance().registerAssetPath(m_assetBrowserReimportGuid, texturePath)
						&& TextureManager::instance().refreshAsset(m_assetBrowserReimportGuid);
					m_assetBrowserStatus = refreshed
						? "Texture reimported and all cached variants refreshed."
						: "Texture was reimported, but cache refresh failed; inspect the log and retry or restart.";
					if (m_assetBrowserPreviewTexture.isValid()
						&& m_assetBrowserSelectedPath.lexically_normal() == texturePath.lexically_normal())
					{
						TextureManager::instance().unload(m_assetBrowserPreviewTexture);
						m_assetBrowserPreviewTexture = TextureHandle::Invalid();
						m_assetBrowserPreviewAttempted = false;
					}
				}
				else
					m_assetBrowserStatus = "Asset reimport failed; inspect the engine log and source status.";
				m_assetBrowserSourceKnown = false;
			}
			catch (const std::bad_alloc&)
			{
				m_assetBrowserReimportPending = false;
				m_assetBrowserStatus = "Asset reimport failed: insufficient memory.";
				LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
			}
			catch (const std::length_error&)
			{
				m_assetBrowserReimportPending = false;
				m_assetBrowserStatus = "Asset reimport failed: source data exceeds supported limits.";
				LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
			}
			catch (const std::filesystem::filesystem_error& error)
			{
				m_assetBrowserReimportPending = false;
				m_assetBrowserStatus = "Asset reimport failed; inspect the engine log.";
				LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserStatus, error.what());
			}
			catch (const std::system_error& error)
			{
				m_assetBrowserReimportPending = false;
				m_assetBrowserStatus = "Asset reimport failed; inspect the engine log.";
				LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserStatus, error.what());
			}
		}

		if (m_assetBrowserPreviewFuture.valid()
			&& m_assetBrowserPreviewFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		{
			try
			{
				auto [path, preview] = m_assetBrowserPreviewFuture.get();
				if (path.lexically_normal() == m_assetBrowserSelectedPath.lexically_normal())
				{
					m_assetBrowserPreview = std::move(preview);
					m_assetBrowserPreviewReady = true;
				}
			}
			catch (const std::bad_alloc&)
			{
				m_assetBrowserPreviewReady = true;
				m_assetBrowserPreview.lines = { "Asset preview failed: insufficient memory." };
				LOG_ERROR("[Asset Browser] {}", m_assetBrowserPreview.lines.front());
			}
			catch (const std::length_error&)
			{
				m_assetBrowserPreviewReady = true;
				m_assetBrowserPreview.lines = { "Asset preview failed: data exceeds supported limits." };
				LOG_ERROR("[Asset Browser] {}", m_assetBrowserPreview.lines.front());
			}
			catch (const std::filesystem::filesystem_error& error)
			{
				m_assetBrowserPreviewReady = true;
				m_assetBrowserPreview.lines = { "Asset preview failed; inspect the engine log." };
				LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserPreview.lines.front(), error.what());
			}
			catch (const std::system_error& error)
			{
				m_assetBrowserPreviewReady = true;
				m_assetBrowserPreview.lines = { "Asset preview failed; inspect the engine log." };
				LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserPreview.lines.front(), error.what());
			}
		}
		if (!m_assetBrowserPreviewFuture.valid() && !m_assetBrowserPreviewRequested
			&& !m_assetBrowserSelectedPath.empty())
		{
			const BrowserAssetType type = browserAssetType(m_assetBrowserSelectedPath);
			const auto extension = m_assetBrowserSelectedPath.extension().wstring();
			if (type == BrowserAssetType::Prefab || type == BrowserAssetType::Material
				|| (type == BrowserAssetType::Model && (extension == L".model" || extension == L".mdl")))
			{
				m_assetBrowserPreviewRequested = true;
				if (type == BrowserAssetType::Prefab)
				{
					try
					{
						m_assetBrowserPreview = loadAssetBrowserPreview(m_assetBrowserSelectedPath);
						m_assetBrowserPreviewReady = true;
					}
					catch (const std::bad_alloc&)
					{
						m_assetBrowserPreviewReady = true;
						m_assetBrowserPreview.lines = { "Prefab preview failed: insufficient memory." };
						LOG_ERROR("[Asset Browser] {}", m_assetBrowserPreview.lines.front());
					}
				}
				else
				{
					try
					{
						const auto path = m_assetBrowserSelectedPath;
						m_assetBrowserPreviewFuture = std::async(std::launch::async, [path]
							{
								return std::pair{ path, loadAssetBrowserPreview(path) };
							});
					}
					catch (const std::bad_alloc&)
					{
						m_assetBrowserPreviewReady = true;
						m_assetBrowserPreview.lines = { "Asset preview could not start: insufficient memory." };
						LOG_ERROR("[Asset Browser] {}", m_assetBrowserPreview.lines.front());
					}
					catch (const std::system_error& error)
					{
						m_assetBrowserPreviewReady = true;
						m_assetBrowserPreview.lines = { "Asset preview could not start; see log." };
						LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserPreview.lines.front(), error.what());
					}
				}
			}
		}
	}

	void EditorUi::selectAssetBrowserPath(const std::filesystem::path& path)
	{
		if (m_assetBrowserSelectedPath == path)
			return;
		AudioSystem::instance().stopPreview();
		if (m_assetBrowserPreviewTexture.isValid())
			TextureManager::instance().unload(m_assetBrowserPreviewTexture);
		m_assetBrowserPreviewTexture = TextureHandle::Invalid();
		m_assetBrowserPreviewAttempted = false;
		m_assetBrowserPreviewRequested = false;
		m_assetBrowserPreviewReady = false;
		m_assetBrowserPreview = {};
		m_assetBrowserTextureSettingsGuid = {};
		m_assetBrowserTagGuid = {};
		m_assetBrowserTextureSettings = TextureLoadDesc{};
		m_assetBrowserSourceKnown = false;
		m_assetBrowserSourceStatus = {};
		m_assetBrowserSelectedPath = path;
	}

	void EditorUi::drawAssetBrowser()
	{
		if (!m_showAssetBrowser)
			return;
		if (!m_assetBrowserTagsLoaded)
		{
			m_assetBrowserTagsLoaded = true;
			if (!loadAssetBrowserTags())
				m_assetBrowserStatus = "Local asset tags could not be loaded; saving tags will replace the invalid metadata file.";
		}
		if (!ImGui::Begin("Asset Browser", &m_showAssetBrowser))
		{
			ImGui::End();
			return;
		}

		ImGui::BeginDisabled(m_assetBrowserRefreshPending);
		if (ImGui::Button("Refresh"))
			requestAssetBrowserRefresh();
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (ImGui::Button("Import External..."))
			importExternalAssets();
		ImGui::SameLine();
		ImGui::SetNextItemWidth(210.0f);
		ImGui::InputTextWithHint("##AssetSearch", "Search names, metadata, or text content",
			m_assetBrowserSearch.data(),
			m_assetBrowserSearch.size());
		ImGui::SameLine();
		static constexpr const char* typeOptions[] = {
			"All types", "Images", "Models", "Prefabs", "Audio", "Materials", "Other"
		};
		ImGui::SetNextItemWidth(115.0f);
		ImGui::Combo("##AssetType", &m_assetBrowserTypeFilter, typeOptions,
			static_cast<int>(std::size(typeOptions)));
		if (!m_assetBrowserStatus.empty())
			ImGui::TextWrapped("%s", m_assetBrowserStatus.c_str());

		for (const auto& issue : m_assetBrowserIssues)
		{
			const auto path = String::fromWide(issue.path.c_str());
			ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "%s", path.c_str());
			ImGui::TextWrapped("%s", issue.message.c_str());
		}

		const float listWidth = std::max(220.0f, ImGui::GetContentRegionAvail().x * 0.4f);
		if (ImGui::BeginChild("AssetBrowserList", ImVec2(listWidth, 0.0f), true))
		{
			const std::string_view query(m_assetBrowserSearch.data());
			for (const AssetBrowserEntry& entry : m_assetBrowserFiles)
			{
				const BrowserAssetType type = browserAssetType(entry.path);
				if (m_assetBrowserTypeFilter != 0 && static_cast<int>(type) + 1 != m_assetBrowserTypeFilter)
					continue;
				const std::string pathText(String::fromWide(entry.path.c_str()).view());
				std::string searchMetadata = pathText + " " + entry.path.extension().string()
					+ " " + browserAssetTypeName(type) + " " + std::to_string(entry.size);
				const auto registered = std::find_if(m_assetBrowserRegistryEntries.begin(),
					m_assetBrowserRegistryEntries.end(), [&entry](const auto& registeredAsset)
					{
						return registeredAsset.second.lexically_normal() == entry.path.lexically_normal();
					});
				if (registered != m_assetBrowserRegistryEntries.end())
				{
					searchMetadata += " " + std::to_string(registered->first.high)
						+ std::to_string(registered->first.low);
					const auto tags = m_assetBrowserTags.find(registered->first);
					if (tags != m_assetBrowserTags.end())
						searchMetadata += " " + tags->second;
				}
				if (!containsCaseInsensitive(searchMetadata, query)
					&& !containsCaseInsensitive(entry.searchContent, query))
					continue;

				ImGui::PushID(pathText.c_str());
				const std::string filename(String::fromWide(entry.path.filename().c_str()).view());
				if (ImGui::Selectable(filename.c_str(),
					entry.path.lexically_normal() == m_assetBrowserSelectedPath.lexically_normal()))
					selectAssetBrowserPath(entry.path);
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", pathText.c_str());
				Editor::AssetActions::drawAssetDragSource(entry.path, filename.c_str());
				ImGui::PopID();
			}
			if (m_hasAssetBrowserSnapshot && m_assetBrowserFiles.empty())
				ImGui::TextDisabled("No files found under Assets.");
		}
		ImGui::EndChild();
		ImGui::SameLine();
		if (ImGui::BeginChild("AssetBrowserDetails", ImVec2(0.0f, 0.0f), true))
		{
			if (m_assetBrowserSelectedPath.empty())
				ImGui::TextDisabled("Select an asset to inspect it.");
			else
			{
				const AssetBrowserEntry* selected = nullptr;
				for (const AssetBrowserEntry& entry : m_assetBrowserFiles)
					if (entry.path.lexically_normal() == m_assetBrowserSelectedPath.lexically_normal())
					{
						selected = &entry;
						break;
					}
				if (selected == nullptr)
					ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "Selected asset is no longer available.");
				else
				{
					const auto pathText = String::fromWide(selected->path.c_str());
					ImGui::TextWrapped("%s", pathText.c_str());
					ImGui::Text("Type: %s", browserAssetTypeName(browserAssetType(selected->path)));
					ImGui::Text("Size: %llu bytes", static_cast<unsigned long long>(selected->size));
					ImGui::Separator();
					ImGui::TextUnformatted("Preview");
					if (browserAssetType(selected->path) == BrowserAssetType::Image)
					{
						if (!m_assetBrowserPreviewAttempted)
						{
							m_assetBrowserPreviewAttempted = true;
							TextureLoadDesc previewSettings;
							const auto registered = std::find_if(m_assetBrowserRegistryEntries.begin(),
								m_assetBrowserRegistryEntries.end(), [&selected](const auto& entry)
								{
									return entry.second.lexically_normal()
										== selected->path.lexically_normal();
								});
							if (registered != m_assetBrowserRegistryEntries.end())
								TextureManager::instance().getImportSettings(registered->first, previewSettings);
							m_assetBrowserPreviewTexture = TextureManager::instance().loadTransient(
								selected->path, previewSettings);
						}
						const Texture* texture = TextureManager::instance().get(m_assetBrowserPreviewTexture);
						if (texture != nullptr)
						{
							const float width = static_cast<float>(texture->getWidth());
							const float height = static_cast<float>(texture->getHeight());
							const ImVec2 available = ImGui::GetContentRegionAvail();
							const std::uint32_t srvIndex =
								TextureManager::instance().getSRVIndex(m_assetBrowserPreviewTexture);
							const auto gpuHandle = TextureManager::instance().getDescriptorHeap().gpuHandle(srvIndex);
							if (gpuHandle.has_value() && width > 0.0f && height > 0.0f)
							{
								const float scale = std::min({ 1.0f, available.x / width, 240.0f / height });
								ImGui::Image(static_cast<ImTextureID>(gpuHandle->native.ptr),
									ImVec2(width * scale, height * scale));
								ImGui::Text("%u x %u", texture->getWidth(), texture->getHeight());
							}
							else
								ImGui::TextDisabled("Image preview descriptor is unavailable.");
						}
						else
							ImGui::TextDisabled("Image preview is unavailable; see the engine log.");
					}
					else if (browserAssetType(selected->path) == BrowserAssetType::Audio)
					{
						if (AudioSystem::instance().isPreviewPlaying())
						{
							if (ImGui::Button("Stop Audio Preview"))
								AudioSystem::instance().stopPreview();
						}
						else if (ImGui::Button("Play Audio Preview")
							&& !AudioSystem::instance().playPreview(selected->path))
							m_assetBrowserStatus = "Audio preview failed; inspect the engine log.";
					}
					else if (browserAssetType(selected->path) == BrowserAssetType::Model
						|| browserAssetType(selected->path) == BrowserAssetType::Prefab
						|| browserAssetType(selected->path) == BrowserAssetType::Material)
					{
						if (m_assetBrowserPreviewReady)
						{
							if (m_assetBrowserPreview.hasMaterialColor)
							{
								const auto& color = m_assetBrowserPreview.materialColor;
								ImGui::ColorButton("##MaterialPreview",
									ImVec4(color[0], color[1], color[2], color[3]),
									ImGuiColorEditFlags_NoTooltip, ImVec2(96.0f, 48.0f));
								ImGui::SameLine();
								ImGui::TextUnformatted("Base color");
							}
							for (const auto& line : m_assetBrowserPreview.lines)
								ImGui::TextWrapped("%s", line.c_str());
						}
						else if (m_assetBrowserPreviewRequested)
							ImGui::TextDisabled("Loading asset preview...");
						else if (browserAssetType(selected->path) == BrowserAssetType::Model)
							ImGui::TextDisabled("Import this source file to preview its managed model data.");
						else
							ImGui::TextDisabled("Asset preview is unavailable.");
					}
					else
						ImGui::TextDisabled("This file type has no visual preview. Drag it to a compatible editor target.");

					auto registered = std::find_if(m_assetBrowserRegistryEntries.begin(),
						m_assetBrowserRegistryEntries.end(), [&selected](const auto& entry)
						{
							return entry.second.lexically_normal() == selected->path.lexically_normal();
						});
					AssetGUID guid = registered != m_assetBrowserRegistryEntries.end()
						? registered->first : AssetGUID{};
					ImGui::Separator();
					ImGui::TextUnformatted("Asset identity");
					if (guid.isValid())
					{
						ImGui::Text("GUID: %016llX%016llX",
							static_cast<unsigned long long>(guid.high),
							static_cast<unsigned long long>(guid.low));
						if (m_assetBrowserTagGuid != guid)
						{
							m_assetBrowserTagInput.fill('\0');
							const auto tags = m_assetBrowserTags.find(guid);
							if (tags != m_assetBrowserTags.end())
								std::copy_n(tags->second.data(),
									std::min(tags->second.size(), m_assetBrowserTagInput.size() - 1),
									m_assetBrowserTagInput.data());
							m_assetBrowserTagGuid = guid;
						}
						ImGui::SetNextItemWidth(-1.0f);
						ImGui::InputTextWithHint("##AssetTags", "Tags (comma-separated)",
							m_assetBrowserTagInput.data(), m_assetBrowserTagInput.size());
						if (ImGui::Button("Save Tags"))
						{
							const std::string tags(m_assetBrowserTagInput.data());
							if (!validBrowserTags(tags))
								m_assetBrowserStatus = "Tags must be up to 16 comma-separated labels using letters, numbers, spaces, '.', '_' or '-'.";
							else
							{
								const auto previous = m_assetBrowserTags.find(guid);
								const std::optional<std::string> previousTags = previous == m_assetBrowserTags.end()
									? std::nullopt : std::optional<std::string>(previous->second);
								try
								{
									if (tags.empty())
										m_assetBrowserTags.erase(guid);
									else
										m_assetBrowserTags.insert_or_assign(guid, tags);
									if (saveAssetBrowserTags())
										m_assetBrowserStatus = "Asset tags saved locally.";
									else
									{
										if (previousTags)
											m_assetBrowserTags.insert_or_assign(guid, *previousTags);
										else
											m_assetBrowserTags.erase(guid);
										m_assetBrowserStatus = "Asset tags were not saved; see the engine log.";
									}
								}
								catch (const std::bad_alloc&)
								{
									m_assetBrowserStatus = "Asset tags could not be saved: insufficient memory.";
									LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
								}
								catch (const std::length_error&)
								{
									m_assetBrowserStatus = "Asset tags could not be saved: metadata capacity exceeded.";
									LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
								}
							}
						}
						Editor::AssetActions::drawMoveButton(guid);
						ImGui::SameLine();
						Editor::AssetActions::drawLinkSourceButton(guid);
					}
					else
					{
						ImGui::TextDisabled("Not registered in the asset registry.");
						if (ImGui::Button("Register Asset"))
						{
							guid = AssetRegistry::instance().registerPath(selected->path);
							if (guid.isValid())
							{
								m_assetBrowserStatus = "Asset registered.";
								AssetRegistry::instance().snapshot(m_assetBrowserRegistryEntries);
							}
							else
								m_assetBrowserStatus = "Asset registration failed; see the engine log.";
						}
					}

					ImGui::Separator();
					ImGui::TextUnformatted("Import settings");
					const BrowserAssetType selectedType = browserAssetType(selected->path);
					if (selectedType == BrowserAssetType::Image || selectedType == BrowserAssetType::Audio)
					{
						if (selectedType == BrowserAssetType::Image)
						{
							ImGui::TextWrapped("Versioned per-asset settings are stored locally under Library and applied when this GUID is loaded.");
							if (guid.isValid())
							{
								if (m_assetBrowserTextureSettingsGuid != guid)
								{
									TextureManager::instance().getImportSettings(guid, m_assetBrowserTextureSettings);
									m_assetBrowserTextureSettingsGuid = guid;
								}
								int colorSpace = static_cast<int>(m_assetBrowserTextureSettings.colorSpace);
								if (ImGui::Combo("Color Space", &colorSpace, "Auto\0Linear\0sRGB\0"))
									m_assetBrowserTextureSettings.colorSpace = static_cast<TextureColorSpace>(colorSpace);
								ImGui::Checkbox("Generate Mipmaps", &m_assetBrowserTextureSettings.generateMips);
								ImGui::Checkbox("Allow Compression", &m_assetBrowserTextureSettings.allowCompression);
								ImGui::Checkbox("Premultiplied Alpha", &m_assetBrowserTextureSettings.premultipliedAlpha);
								if (ImGui::Button("Save and Apply Import Settings"))
								{
									if (TextureManager::instance().registerAssetPath(guid, selected->path)
										&& TextureManager::instance().setImportSettings(
											guid, m_assetBrowserTextureSettings)
										&& TextureManager::instance().refreshAsset(guid))
									{
										m_assetBrowserStatus = "Import settings saved and cached textures refreshed.";
										if (m_assetBrowserPreviewTexture.isValid())
										{
											TextureManager::instance().unload(m_assetBrowserPreviewTexture);
											m_assetBrowserPreviewTexture = TextureHandle::Invalid();
											m_assetBrowserPreviewAttempted = false;
										}
									}
									else
										m_assetBrowserStatus = "Import settings saved or applied incompletely; inspect the engine log.";
								}
							}
							else
								ImGui::TextDisabled("Register this asset before saving per-asset settings.");
						}
						else
							ImGui::TextWrapped("WAV preview and playback accept validated mono/stereo PCM or float data.");
						ImGui::BeginDisabled(!guid.isValid() || m_assetBrowserSourceCheckPending
							|| m_assetBrowserReimportPending);
						if (ImGui::Button("Check import source"))
						{
							m_assetBrowserSourceCheckPending = true;
							m_assetBrowserSourceCheckGuid = guid;
							try
							{
								m_assetBrowserSourceCheckFuture = std::async(std::launch::async, [guid]
									{
										AssetSourceStatus status;
										const bool succeeded = AssetRegistry::instance().inspectSource(guid, status);
										return std::pair<bool, AssetSourceStatus>{ succeeded, std::move(status) };
									});
							}
							catch (const std::bad_alloc&)
							{
								m_assetBrowserSourceCheckPending = false;
								m_assetBrowserStatus = "Import source check could not start: insufficient memory.";
								LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
							}
							catch (const std::system_error& error)
							{
								m_assetBrowserSourceCheckPending = false;
								m_assetBrowserStatus = "Import source check could not start; see log.";
								LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserStatus, error.what());
							}
						}
						ImGui::EndDisabled();
						if (m_assetBrowserSourceCheckPending)
						{
							ImGui::SameLine();
							ImGui::TextDisabled("Checking...");
						}
						if (m_assetBrowserSourceKnown && m_assetBrowserSourceStatus.hasRecord)
						{
							const auto sourceText = String::fromWide(m_assetBrowserSourceStatus.sourcePath.c_str());
							ImGui::TextWrapped("Source: %s", sourceText.c_str());
							ImGui::Text("Source: %s; asset: %s",
								assetSourceStateName(m_assetBrowserSourceStatus.source),
								assetSourceStateName(m_assetBrowserSourceStatus.destination));
							if (m_assetBrowserSourceStatus.destinationHasOtherLinks)
								ImGui::TextColored(ImVec4(1, 0.7f, 0.3f, 1),
									"Reimport is disabled because the asset has additional hard links.");
							const bool canReimport = guid.isValid()
								&& (selectedType == BrowserAssetType::Image
									? supportsSafeTextureReimport(selected->path)
									: supportsSafeAudioReimport(selected->path))
								&& !GameSession::instance().isPlaying()
								&& !m_assetBrowserSourceStatus.destinationHasOtherLinks
								&& m_assetBrowserSourceStatus.source != AssetSourceFileState::Missing;
							ImGui::BeginDisabled(!canReimport || m_assetBrowserReimportPending);
							if (ImGui::Button("Reimport source..."))
								ImGui::OpenPopup("ConfirmAssetReimport");
							ImGui::EndDisabled();
							if (!canReimport && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
								ImGui::SetTooltip("Requires an available source and an idle editor.");
							if (ImGui::BeginPopupModal("ConfirmAssetReimport", nullptr,
								ImGuiWindowFlags_AlwaysAutoResize))
							{
								ImGui::TextWrapped(selectedType == BrowserAssetType::Audio
									? "Replace this managed WAV from the linked source after format validation. The GUID is retained and cached audio is refreshed."
									: "Replace this managed image from the linked source after validation. The GUID is retained and cached texture variants are refreshed immediately.");
								if (ImGui::Button("Reimport", ImVec2(120.0f, 0.0f)))
								{
									m_assetBrowserReimportPending = true;
									m_assetBrowserReimportGuid = guid;
									m_assetBrowserReimportAudio = selectedType == BrowserAssetType::Audio;
									try
									{
										m_assetBrowserReimportFuture = std::async(std::launch::async,
											[guid, isAudio = m_assetBrowserReimportAudio]
											{
												return isAudio ? Editor::AssetActions::reimportAudioSource(guid)
													: Editor::AssetActions::reimportTextureSource(guid);
											});
									}
									catch (const std::bad_alloc&)
									{
										m_assetBrowserReimportPending = false;
										m_assetBrowserStatus = "Asset reimport could not start: insufficient memory.";
										LOG_ERROR("[Asset Browser] {}", m_assetBrowserStatus);
									}
									catch (const std::system_error& error)
									{
										m_assetBrowserReimportPending = false;
										m_assetBrowserStatus = "Asset reimport could not start; see log.";
										LOG_ERROR("[Asset Browser] {} {}", m_assetBrowserStatus, error.what());
									}
									ImGui::CloseCurrentPopup();
								}
								ImGui::SameLine();
								if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f)))
									ImGui::CloseCurrentPopup();
								ImGui::EndPopup();
							}
						}
						else if (m_assetBrowserSourceKnown)
							ImGui::TextDisabled("No matching local source is recorded.");
					}
					else
						ImGui::TextDisabled("No safe reimport settings are available for this file type.");
				}
			}
		}
		ImGui::EndChild();
		ImGui::End();
	}

	void EditorUi::drawAssetDistribution()
	{
		if (!m_showAssetDistribution) return;
		if (!ImGui::Begin("Asset Distribution", &m_showAssetDistribution))
		{
			ImGui::End();
			return;
		}
		ImGui::TextWrapped("Conservative Assets inventory; unused or sensitive files may be included. Review before sharing.");
		ImGui::TextWrapped("Checks known Scene/Prefab and Model/Material paths. Executables, DLLs and dynamic references are not covered. Refresh after changes. This is not a complete package.");
		ImGui::BeginDisabled(m_assetDistributionRefreshPending);
		if (ImGui::Button("Refresh"))
		{
			m_assetDistributionRefreshPending = true;
			MainThreadDispatcher::instance().post([this]
				{
					struct ResetPending
					{
						bool& pending;
						~ResetPending() { pending = false; }
					} reset{ m_assetDistributionRefreshPending };
					try
					{
						auto inventory = Editor::collectAssetDistributionInventory(L".");
						m_assetDistribution = std::move(inventory);
						m_hasAssetDistributionSnapshot = true;
						m_assetDistributionStatus = m_assetDistribution.issues.empty()
							? "Inventory updated; completeness is not guaranteed."
							: "Inventory incomplete: review the issues below.";
					}
					catch (const std::bad_alloc&)
					{
						m_assetDistributionStatus = "Refresh failed: insufficient memory; previous inventory retained.";
						LOG_ERROR("[Asset Distribution] {}", m_assetDistributionStatus);
					}
					catch (const std::length_error&)
					{
						m_assetDistributionStatus = "Refresh failed: too many files; previous inventory retained.";
						LOG_ERROR("[Asset Distribution] {}", m_assetDistributionStatus);
					}
					catch (const std::filesystem::filesystem_error& error)
					{
						m_assetDistributionStatus = "Refresh failed: filesystem error; previous inventory retained.";
						LOG_ERROR("[Asset Distribution] {} {}", m_assetDistributionStatus, error.what());
					}
				});
		}
		ImGui::EndDisabled();
		if (!m_assetDistributionStatus.empty())
			ImGui::TextUnformatted(m_assetDistributionStatus.c_str());
		if (m_hasAssetDistributionSnapshot)
		{
			for (const auto& issue : m_assetDistribution.issues)
			{
				const auto path = String::fromWide(issue.path.c_str());
				ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "%s", path.c_str());
				ImGui::TextWrapped("%s", issue.message.c_str());
			}
			ImGui::BeginDisabled(m_assetDistribution.candidates.empty() || m_assetDistributionRefreshPending);
			if (ImGui::Button("Copy candidate paths"))
			{
				try
				{
					std::string paths;
					for (const auto& path : m_assetDistribution.candidates)
					{
						paths += String::fromWide(path.c_str()).view();
						paths += "\r\n";
					}
					ImGui::SetClipboardText(paths.c_str());
				}
				catch (const std::bad_alloc&)
				{
					m_assetDistributionStatus = "Copy failed: insufficient memory.";
					LOG_ERROR("[Asset Distribution] {}", m_assetDistributionStatus);
				}
				catch (const std::length_error&)
				{
					m_assetDistributionStatus = "Copy failed: path list is too large.";
					LOG_ERROR("[Asset Distribution] {}", m_assetDistributionStatus);
				}
			}
			ImGui::EndDisabled();
			const auto showFiles = [](const char* title, const std::vector<std::filesystem::path>& files)
				{
					ImGui::Text("%s: %zu", title, files.size());
					// ImGui reserves INT_MAX for an unknown item count.
					const auto maxDisplayed = static_cast<std::size_t>((std::numeric_limits<int>::max)() - 1);
					if (files.size() > maxDisplayed)
						ImGui::TextUnformatted("Display is truncated; the count above includes all files.");
					if (ImGui::BeginChild(title, ImVec2(0, 180), true))
					{
						ImGuiListClipper clipper;
						clipper.Begin(static_cast<int>((std::min)(files.size(), maxDisplayed)));
						while (clipper.Step())
							for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index)
							{
								const auto path = String::fromWide(files[static_cast<std::size_t>(index)].c_str());
								ImGui::TextUnformatted(path.c_str());
							}
					}
					ImGui::EndChild();
				};
			showFiles("Candidate files", m_assetDistribution.candidates);
			showFiles("Known temporary files", m_assetDistribution.temporary);
		}
		ImGui::End();
	}

	void EditorUi::drawGameView(const std::uint64_t textureId, std::uint32_t& width, std::uint32_t& height)
	{
		RuntimeUI::instance().setSurface(Vector2::Zero, Vector2::One, false);
		if (!ImGui::Begin("Game"))
		{
			static_cast<void>(drawTerrainSculpt({}, {}, 0, 0, false));
			RuntimeUI::instance().setSurface(Vector2::Zero, Vector2::One, false);
			GameSession::instance().setGameViewFocused(false);
			ImGui::End();
			return;
		}

		GameSession::instance().setGameViewFocused(
			ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput);
		if (!GameSession::instance().isPlaying())
		{
			ImGui::Checkbox("Grid Snap", &m_gridSnapEnabled);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Move uses the configured step; rotation snaps to 15 degrees and scale to 0.1.");
			ImGui::SameLine();
			ImGui::SetNextItemWidth(100.0f);
			ImGui::DragFloat("Move Step", &m_gridSnapStep, 0.05f, 0.01f, 100.0f, "%.2f");
		}

		const ImVec2 availableSize = ImGui::GetContentRegionAvail();
		if (textureId != 0 && width != 0 && height != 0 && availableSize.x > 0.0f && availableSize.y > 0.0f)
		{
			const ImVec2 cursorPosition = ImGui::GetCursorScreenPos();
			const ImVec2 framebufferScale = ImGui::GetIO().DisplayFramebufferScale;
			const std::uint32_t displayedWidth = width;
			const std::uint32_t displayedHeight = height;
			width = static_cast<std::uint32_t>(std::clamp(
				std::lround(availableSize.x * framebufferScale.x), 1l, 16384l));
			height = static_cast<std::uint32_t>(std::clamp(
				std::lround(availableSize.y * framebufferScale.y), 1l, 16384l));
			ImGui::Image(static_cast<ImTextureID>(textureId), availableSize);
			const bool imageHovered = ImGui::IsItemHovered();
			RuntimeUI::instance().setSurface(Vector2(cursorPosition.x, cursorPosition.y),
				Vector2(availableSize.x, availableSize.y),
				ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput);
			if (!GameSession::instance().isPlaying())
			{
				const bool sculptMode = drawTerrainSculpt(cursorPosition, availableSize, width, height,
					imageHovered);
				if (!sculptMode)
				{
					drawSelectedObjectGizmo(cursorPosition, availableSize);
					if (imageHovered && !ImGui::GetIO().WantTextInput
						&& !ImGui::IsMouseDown(ImGuiMouseButton_Right)
						&& ImGui::IsMouseClicked(ImGuiMouseButton_Left)
						&& !ImGuizmo::IsOver() && !ImGuizmo::IsUsing())
						selectObjectAtViewportPoint(cursorPosition, availableSize, displayedWidth, displayedHeight);
				}
			}
			else
			{
				static_cast<void>(drawTerrainSculpt({}, {}, 0, 0, false));
			}
		}
		else
			static_cast<void>(drawTerrainSculpt({}, {}, 0, 0, false));

		ImGui::End();
	}

	void EditorUi::selectObjectAtViewportPoint(const ImVec2& imagePosition, const ImVec2& imageSize,
		const std::uint32_t width, const std::uint32_t height)
	{
		Scene* const scene = SceneManager::instance().getActiveScene();
		CameraComponent* const camera = CameraManager::instance().getActiveCamera();
		if (scene == nullptr || camera == nullptr)
			return;

		const ImVec2 mouse = ImGui::GetIO().MousePos;
		const float x = (mouse.x - imagePosition.x) / imageSize.x;
		const float y = (mouse.y - imagePosition.y) / imageSize.y;
		const CameraViewport& viewport = camera->getViewport();
		if (x < viewport.x || y < viewport.y || x >= viewport.x + viewport.width
			|| y >= viewport.y + viewport.height)
			return;

		const Vector2 pixel(x * static_cast<float>(width), y * static_cast<float>(height));
		const Vector3 nearPoint = camera->screenToWorldPoint(Vector3(pixel.x, pixel.y, 0.0f));
		const Vector3 farPoint = camera->screenToWorldPoint(Vector3(pixel.x, pixel.y, 1.0f));
		Vector3 direction = farPoint - nearPoint;
		const float maxDistance = direction.Length();
		if (!std::isfinite(maxDistance) || maxDistance <= 0.0f)
		{
			LOG_WARNING("[Editor] Cannot select an object: the camera ray is invalid.");
			return;
		}
		direction /= maxDistance;
		float closestDistance = maxDistance;
		GameObject* closestObject = nullptr;
		bool terrainSnapshotPending = false;
		bool terrainSnapshotFailed = false;

		for (const auto& entry : scene->getGameObjects())
		{
			GameObject& object = *entry;
			if (object.isDestroyRequested() || !object.isActiveInHierarchy() || object.getLayer() >= 32
				|| (camera->getCullingMask() & (1u << object.getLayer())) == 0)
				continue;

			const auto localRay = [&](const Matrix& world, Ray& ray, float& scale)
				{
					const float determinant = world.Determinant();
					if (!std::isfinite(determinant) || determinant == 0.0f)
						return false;
					const Matrix inverse = world.Invert();
					ray.position = Vector3::Transform(nearPoint, inverse);
					ray.direction = Vector3::TransformNormal(direction, inverse);
					scale = ray.direction.Length();
					if (!std::isfinite(ray.position.x) || !std::isfinite(ray.position.y)
						|| !std::isfinite(ray.position.z) || !std::isfinite(scale) || scale <= 0.0f)
						return false;
					ray.direction /= scale;
					return true;
				};

			if (const auto* terrain = object.getComponent<TerrainComponent>();
				terrain != nullptr && terrain->isEnabled() && terrain->getRevision() != 0)
			{
				Ray ray;
				float scale = 0.0f;
				if (localRay(object.getWorldMatrix(), ray, scale))
				{
					const auto snapshot = terrain->getHeightSnapshot();
					if (!snapshot || snapshot->revision != terrain->getRevision())
					{
						if (terrain->getHeightSnapshotStatus().pending())
							terrainSnapshotPending = true;
						else
							terrainSnapshotFailed = true;
					}
					else if (const auto hit = raycastTerrainSurface(snapshot->heightmap, snapshot->mesh,
						ray.position, ray.direction, closestDistance * scale))
					{
						const float distance = (hit->position - ray.position).Dot(ray.direction) / scale;
						if (distance >= 0.0f && distance < closestDistance)
						{
							closestDistance = distance;
							closestObject = &object;
						}
					}
				}
			}

			const auto* renderer = object.getComponent<ModelRendererComponent>();
			if (renderer == nullptr || !renderer->isEnabled() || !renderer->getModel().isValid())
				continue;
			const auto model = ModelManager::instance().get(renderer->getModel());
			if (!model)
				continue;
			const auto* animator = object.getComponent<AnimatorComponent>();
			auto palette = animator != nullptr && animator->isEnabled() ? animator->getSkinningSnapshot() : nullptr;
			if (palette && palette->skeletonGuid != model->skeletonAssetGuid)
				palette.reset();

			for (std::size_t meshIndex = 0; meshIndex < model->meshes.size(); ++meshIndex)
			{
				const MeshResource& mesh = model->meshes[meshIndex];
				Matrix nodeTransform = Matrix::Identity;
				if (!mesh.verticesInModelSpace)
				{
					for (std::size_t nodeIndex = 0; nodeIndex < model->nodes.size(); ++nodeIndex)
					{
						const auto& node = model->nodes[nodeIndex];
						if (std::find(node.meshIndices.begin(), node.meshIndices.end(), meshIndex) == node.meshIndices.end())
							continue;
						nodeTransform = node.localTransform;
						std::size_t current = nodeIndex;
						while (model->nodes[current].parentIndex >= 0
							&& static_cast<std::size_t>(model->nodes[current].parentIndex) < current)
						{
							current = static_cast<std::size_t>(model->nodes[current].parentIndex);
							nodeTransform *= model->nodes[current].localTransform;
						}
						break;
					}
				}

				Ray ray;
				float scale = 0.0f;
				if (!localRay(nodeTransform * object.getWorldMatrix(), ray, scale))
					continue;
				float boundsDistance = 0.0f;
				if (!palette && !ray.Intersects(mesh.boundingBox, boundsDistance))
					continue;
				const auto vertexPosition = [&palette](const ModelVertex& vertex)
					{
						const auto& weights = vertex.boneWeights;
						const float total = weights.x + weights.y + weights.z + weights.w;
						if (!palette || total <= 0.00001f)
							return vertex.position;
						const std::array values{ weights.x, weights.y, weights.z, weights.w };
						Vector3 result = Vector3::Zero;
						for (std::size_t i = 0; i < values.size(); ++i)
						{
							const auto index = std::min<std::size_t>(vertex.boneIndices[i], MAX_SKINNING_BONES - 1);
							result += Vector3::Transform(vertex.position, palette->constants.boneMatrices[index])
								* (values[i] / total);
						}
						return result;
					};
				const auto testRange = [&](const std::size_t start, const std::size_t count)
					{
						if (start > mesh.indices.size() || count > mesh.indices.size() - start)
							return;
						for (std::size_t index = start; index + 2 < start + count; index += 3)
						{
							const auto a = mesh.indices[index];
							const auto b = mesh.indices[index + 1];
							const auto c = mesh.indices[index + 2];
							if (a >= mesh.vertices.size() || b >= mesh.vertices.size() || c >= mesh.vertices.size())
								continue;
							float distance = 0.0f;
							if (ray.Intersects(vertexPosition(mesh.vertices[a]), vertexPosition(mesh.vertices[b]),
								vertexPosition(mesh.vertices[c]), distance) && distance / scale < closestDistance)
							{
								closestDistance = distance / scale;
								closestObject = &object;
							}
						}
					};
				if (mesh.subMeshes.empty())
					testRange(0, mesh.indices.size());
				else
					for (const auto& subMesh : mesh.subMeshes)
						testRange(subMesh.indexStart, subMesh.indexCount);
			}
		}

		if (terrainSnapshotFailed)
		{
			m_hierarchyStatus = "Terrain picking data failed; use Refresh CPU Height Snapshot in the Terrain Inspector.";
			return;
		}
		if (terrainSnapshotPending)
		{
			m_hierarchyStatus = "Terrain picking data is pending; click again after the snapshot is ready.";
			return;
		}
		m_hierarchyStatus.clear();
		if (ImGui::GetIO().KeyCtrl && closestObject != nullptr)
			toggleObjectSelection(*closestObject);
		else if (!ImGui::GetIO().KeyCtrl
			&& (m_selectedObjects.size() != 1 || m_selectedObject != closestObject))
			selectObject(closestObject);
	}

	bool EditorUi::drawTerrainSculpt(const ImVec2& imagePosition, const ImVec2& imageSize,
		const std::uint32_t width, const std::uint32_t height, const bool imageHovered)
	{
		const auto cancelActiveStroke = [this]
			{
				if (!m_sculptStrokeObjectGuid.isValid())
					return;
				if (Scene* const scene = SceneManager::instance().getActiveScene())
					if (GameObject* const object = scene->find(m_sculptStrokeObjectGuid))
						if (TerrainComponent* const terrain = object->getComponent<TerrainComponent>())
							terrain->cancelSculptStroke();
				m_sculptStrokeObjectGuid = {};
			};
		if (GameSession::instance().isPlaying() || width == 0 || height == 0
			|| imageSize.x <= 0.0f || imageSize.y <= 0.0f)
		{
			cancelActiveStroke();
			return false;
		}

		GameObject* targetObject = nullptr;
		TerrainComponent* targetTerrain = nullptr;
		bool strokeActive = false;
		if (m_sculptStrokeObjectGuid.isValid())
		{
			Scene* const scene = SceneManager::instance().getActiveScene();
			targetObject = scene ? scene->find(m_sculptStrokeObjectGuid) : nullptr;
			targetTerrain = targetObject ? targetObject->getComponent<TerrainComponent>() : nullptr;
			if (targetObject == nullptr || targetTerrain == nullptr || !targetTerrain->isEnabled()
				|| !targetTerrain->isSculptModeEnabled() || !targetTerrain->isSculptStrokeActive())
			{
				cancelActiveStroke();
				targetObject = nullptr;
				targetTerrain = nullptr;
			}
			else
			{
				strokeActive = true;
			}
		}

		if (targetTerrain == nullptr && m_selectedObject != nullptr && m_selectedObjects.size() == 1)
		{
			TerrainComponent* const selectedTerrain = m_selectedObject->getComponent<TerrainComponent>();
			if (selectedTerrain != nullptr && selectedTerrain->isEnabled() && selectedTerrain->isSculptModeEnabled())
			{
				targetObject = m_selectedObject;
				targetTerrain = selectedTerrain;
			}
		}
		if (targetTerrain == nullptr)
			return false;

		CameraComponent* const camera = CameraManager::instance().getActiveCamera();
		if (camera == nullptr)
		{
			if (strokeActive)
				cancelActiveStroke();
			return targetTerrain->isSculptModeEnabled();
		}

		const auto raycast = [&](const ImVec2& mousePosition) -> std::optional<TerrainSurface>
			{
				const float pixelX = (mousePosition.x - imagePosition.x) / imageSize.x * static_cast<float>(width);
				const float pixelY = (mousePosition.y - imagePosition.y) / imageSize.y * static_cast<float>(height);
				if (!std::isfinite(pixelX) || !std::isfinite(pixelY)
					|| pixelX < 0.0f || pixelY < 0.0f || pixelX > width || pixelY > height)
					return std::nullopt;
				const Matrix world = targetObject->getWorldMatrix();
				const float determinant = world.Determinant();
				if (!std::isfinite(determinant) || determinant == 0.0f
					|| world._14 != 0.0f || world._24 != 0.0f || world._34 != 0.0f || world._44 != 1.0f)
					return std::nullopt;
				const Matrix inverse = world.Invert();
				const std::array<float, 16> inverseValues{
					inverse._11, inverse._12, inverse._13, inverse._14,
					inverse._21, inverse._22, inverse._23, inverse._24,
					inverse._31, inverse._32, inverse._33, inverse._34,
					inverse._41, inverse._42, inverse._43, inverse._44
				};
				if (!std::ranges::all_of(inverseValues, [](const float value) { return std::isfinite(value); }))
					return std::nullopt;
				const Ray worldRay = camera->screenPointToRay(Vector2(pixelX, pixelY));
				const Vector3 localOrigin = Vector3::Transform(worldRay.position, inverse);
				const Vector3 localDirection = Vector3::TransformNormal(worldRay.direction, inverse);
				const auto snapshot = targetTerrain->getHeightSnapshot();
				if (!snapshot || snapshot->revision != targetTerrain->getRevision())
					return std::nullopt;
				return raycastTerrainSurface(snapshot->heightmap, snapshot->mesh,
					localOrigin, localDirection, camera->getFarClipPlane());
			};
		const ImVec2 mousePosition = ImGui::GetIO().MousePos;
		std::optional<TerrainSurface> hit;
		if (imageHovered)
			hit = raycast(mousePosition);

		if (strokeActive)
		{
			if (ImGui::IsKeyPressed(ImGuiKey_Escape))
			{
				targetTerrain->cancelSculptStroke();
				m_sculptStrokeObjectGuid = {};
				strokeActive = false;
			}
			else if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
			{
				static_cast<void>(targetTerrain->finishSculptStroke());
				m_sculptStrokeObjectGuid = {};
				strokeActive = false;
			}
			else if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
			{
				if (hit)
					static_cast<void>(targetTerrain->continueSculptStroke(hit->position.x, hit->position.z));
				else
					targetTerrain->breakSculptStroke();
			}
			else
			{
				cancelActiveStroke();
				strokeActive = false;
			}
		}
		else if (imageHovered && !ImGui::GetIO().WantTextInput
			&& ImGui::IsMouseClicked(ImGuiMouseButton_Left) && hit
			&& targetTerrain->beginSculptStroke(hit->position.x, hit->position.z))
		{
			m_sculptStrokeObjectGuid = targetObject->getGUID();
			strokeActive = true;
		}

		if (imageHovered && hit)
		{
			const Matrix world = targetObject->getWorldMatrix();
			ImDrawList* const drawList = ImGui::GetWindowDrawList();
			const TerrainSculptBrush& brush = targetTerrain->getSculptBrush();
			const ImU32 color = brush.mode == TerrainSculptMode::Lower
				? IM_COL32(255, 130, 90, 230) : IM_COL32(100, 220, 255, 230);
			constexpr int segments = 48;
			constexpr float pi = 3.14159265358979323846f;
			ImVec2 previousPoint{};
			bool hasPreviousPoint = false;
			for (int index = 0; index <= segments; ++index)
			{
				const float angle = 2.0f * pi * static_cast<float>(index) / segments;
				const float x = hit->position.x + std::cos(angle) * brush.radius;
				const float z = hit->position.z + std::sin(angle) * brush.radius;
				const auto surface = targetTerrain->sampleLocalSurface(x, z);
				if (!surface)
				{
					hasPreviousPoint = false;
					continue;
				}
				const Vector3 worldPoint = Vector3::Transform(surface->position, world);
				const Vector3 screenPoint = camera->worldToScreenPoint(worldPoint);
				if (!std::isfinite(screenPoint.x) || !std::isfinite(screenPoint.y) || !std::isfinite(screenPoint.z)
					|| screenPoint.x < 0.0f || screenPoint.x > static_cast<float>(width)
					|| screenPoint.y < 0.0f || screenPoint.y > static_cast<float>(height)
					|| screenPoint.z < 0.0f || screenPoint.z > 1.0f)
				{
					hasPreviousPoint = false;
					continue;
				}
				const ImVec2 point(imagePosition.x + screenPoint.x / static_cast<float>(width) * imageSize.x,
					imagePosition.y + screenPoint.y / static_cast<float>(height) * imageSize.y);
				if (hasPreviousPoint)
					drawList->AddLine(previousPoint, point, color, 2.0f);
				previousPoint = point;
				hasPreviousPoint = true;
			}
		}
		return targetTerrain->isSculptModeEnabled() || strokeActive;
	}

	void EditorUi::drawSelectedObjectGizmo(const ImVec2& imagePosition, const ImVec2& imageSize)
	{
		const bool acceptsShortcuts = !ImGui::GetIO().WantTextInput
			&& !ImGui::IsMouseDown(ImGuiMouseButton_Right)
			&& !ImGuizmo::IsUsing();
		if (acceptsShortcuts)
		{
			if (ImGui::IsKeyPressed(ImGuiKey_W))
				m_gizmoOperation = GizmoOperation::Translate;
			else if (ImGui::IsKeyPressed(ImGuiKey_E))
				m_gizmoOperation = GizmoOperation::Rotate;
			else if (ImGui::IsKeyPressed(ImGuiKey_R))
				m_gizmoOperation = GizmoOperation::Scale;
		}

		const std::vector<GameObject*> selectedRoots = getSelectedRoots();
		for (const GameObject* const selectedObject : selectedRoots)
		{
			if (const auto* effect = selectedObject->getComponent<ParticleEffectComponent>();
				effect != nullptr && effect->isEnabled())
				drawParticleEmitterGizmo(*selectedObject, effect->settings());
			const ModelRendererComponent* const modelRenderer = selectedObject->getComponent<ModelRendererComponent>();
			if (modelRenderer != nullptr && modelRenderer->getModel().isValid())
			{
				const std::shared_ptr<const ModelResource> model = ModelManager::instance().get(modelRenderer->getModel());
				if (model != nullptr)
				{
					AABB worldBounds;
					model->boundingBox.Transform(worldBounds, selectedObject->getWorldMatrix());
					DebugPrimitive::instance().drawBox(Matrix::CreateTranslation(worldBounds.Center), worldBounds.Extents);
				}
			}
		}

		CameraComponent* const camera = CameraManager::instance().getActiveCamera();
		if (camera == nullptr || selectedRoots.empty() || m_selectedObject == nullptr)
			return;

		ImGuizmo::OPERATION operation = ImGuizmo::TRANSLATE;
		if (m_gizmoOperation == GizmoOperation::Rotate)
			operation = ImGuizmo::ROTATE;
		else if (m_gizmoOperation == GizmoOperation::Scale)
			operation = ImGuizmo::SCALE;

		Vector3 pivotPosition = Vector3::Zero;
		for (const GameObject* const selectedObject : selectedRoots)
			pivotPosition += selectedObject->getWorldPosition();
		pivotPosition /= static_cast<float>(selectedRoots.size());
		Matrix worldMatrix = Matrix::CreateFromQuaternion(m_selectedObject->getWorldRotation())
			* Matrix::CreateTranslation(pivotPosition);
		const Matrix& viewMatrix = camera->getViewMatrix();
		const Matrix& projectionMatrix = camera->getProjectionMatrix();
		ImGuizmo::SetDrawlist(ImGui::GetWindowDrawList());
		ImGuizmo::SetRect(imagePosition.x, imagePosition.y, imageSize.x, imageSize.y);
		ImGuizmo::SetOrthographic(camera->getProjectionMode() == CameraProjectionMode::Orthographic);

		const ImGuizmo::MODE mode = m_gizmoOperation == GizmoOperation::Scale
			? ImGuizmo::LOCAL : ImGuizmo::WORLD;
		Vector3 snapValues(m_gridSnapStep, m_gridSnapStep, m_gridSnapStep);
		if (m_gizmoOperation == GizmoOperation::Rotate)
			snapValues = Vector3(15.0f, 15.0f, 15.0f);
		else if (m_gizmoOperation == GizmoOperation::Scale)
			snapValues = Vector3(0.1f, 0.1f, 0.1f);
		const float* const snap = m_gridSnapEnabled ? &snapValues.x : nullptr;
		if (ImGuizmo::Manipulate(&viewMatrix._11, &projectionMatrix._11, operation, mode, &worldMatrix._11,
			nullptr, snap))
		{
			const auto hasFiniteMatrix = [](const Matrix& matrix)
				{
					const std::array<float, 16> values{
						matrix._11, matrix._12, matrix._13, matrix._14,
						matrix._21, matrix._22, matrix._23, matrix._24,
						matrix._31, matrix._32, matrix._33, matrix._34,
						matrix._41, matrix._42, matrix._43, matrix._44
					};
					return std::ranges::all_of(values, [](const float value) { return std::isfinite(value); });
				};

			const auto hasFiniteInverse = [&hasFiniteMatrix](const Matrix& matrix)
				{
					const float determinant = matrix.Determinant();
					if (!std::isfinite(determinant) || determinant == 0.0f)
						return false;

					return hasFiniteMatrix(matrix.Invert());
				};

			const Matrix pivotMatrix = Matrix::CreateFromQuaternion(m_selectedObject->getWorldRotation())
				* Matrix::CreateTranslation(pivotPosition);
			if (!hasFiniteInverse(pivotMatrix))
			{
				LOG_WARNING("[Editor] Cannot apply transform gizmo because its pivot matrix is invalid.");
				return;
			}

			for (const GameObject* const selectedObject : selectedRoots)
			{
				const GameObject* const parent = selectedObject->getParent();
				if (parent != nullptr && !hasFiniteInverse(parent->getWorldMatrix()))
				{
					LOG_WARNING("[Editor] Cannot apply transform gizmo because a selected object's parent matrix is singular.");
					return;
				}
			}

			if (!hasFiniteMatrix(worldMatrix))
			{
				LOG_WARNING("[Editor] Cannot apply transform gizmo because its output matrix contains invalid values.");
				return;
			}

			const Matrix worldToPivot = pivotMatrix.Invert();
			std::vector<Transform> manipulatedTransforms;
			try
			{
				manipulatedTransforms.reserve(selectedRoots.size());
			}
			catch (const std::bad_alloc&)
			{
				LOG_ERROR("[Editor] Failed to allocate manipulated transforms for the selected objects.");
				return;
			}
			catch (const std::length_error&)
			{
				LOG_ERROR("[Editor] Selected object transform collection exceeds its maximum capacity.");
				return;
			}
			for (GameObject* const selectedObject : selectedRoots)
			{
				const Matrix targetWorld = selectedObject->getWorldMatrix() * worldToPivot * worldMatrix;
				const GameObject* const parent = selectedObject->getParent();
				const Matrix localMatrix = parent == nullptr
					? targetWorld : targetWorld * parent->getWorldMatrix().Invert();
				if (!hasFiniteMatrix(localMatrix))
				{
					LOG_WARNING("[Editor] Cannot apply transform gizmo because a resulting local matrix is invalid.");
					return;
				}

				Transform manipulatedTransform;
				if (!Transform::tryFromMatrix(localMatrix, manipulatedTransform))
				{
					LOG_WARNING("[Editor] Cannot apply transform gizmo because a resulting local matrix cannot be represented as TRS.");
					return;
				}

				const Vector3& position = manipulatedTransform.getPosition();
				const Vector3& scale = manipulatedTransform.getScale();
				const Quaternion& rotation = manipulatedTransform.getRotation();
				if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)
					|| !std::isfinite(scale.x) || !std::isfinite(scale.y) || !std::isfinite(scale.z)
					|| !std::isfinite(rotation.x) || !std::isfinite(rotation.y)
					|| !std::isfinite(rotation.z) || !std::isfinite(rotation.w))
				{
					LOG_WARNING("[Editor] Cannot apply transform gizmo because decomposition produced invalid values.");
					return;
				}
				manipulatedTransforms.push_back(manipulatedTransform);
			}

			for (std::size_t index = 0; index < selectedRoots.size(); ++index)
			{
				GameObject* const selectedObject = selectedRoots[index];
				Transform* const localTransform = selectedObject->getTransform();
				localTransform->setPosition(manipulatedTransforms[index].getPosition());
				localTransform->setRotation(manipulatedTransforms[index].getRotation());
				localTransform->setScale(manipulatedTransforms[index].getScale());
			}
		}
	}

	void EditorUi::requestPlayTransition(const bool start)
	{
		MainThreadDispatcher::instance().post([this, start]
			{
				if (start)
				{
					if (m_assetBrowserReimportPending)
					{
						m_assetBrowserStatus = "Play Mode is unavailable while an asset reimport is in progress.";
						return;
					}
					m_selectionBeforePlay = m_selectedObjectGuids;
					if (!GameSession::instance().play())
						return;
				}
				else if (!GameSession::instance().stop())
					return;

				selectObject(nullptr);
				m_hierarchyCreateParent = nullptr;
				m_hierarchyCreateParentGuid = {};
				m_hierarchyCreateRequested = false;
				m_hierarchyDuplicateRequested = false;
				m_hierarchyDeleteRequested = false;
				if (Scene* scene = SceneManager::instance().getActiveScene())
				{
					m_observedSceneGuid = scene->getGUID();
					for (const ObjectGUID guid : m_selectionBeforePlay)
					{
						if (GameObject* object = scene->find(guid))
							toggleObjectSelection(*object);
					}
				}
				if (!start)
					m_selectionBeforePlay.clear();
			});
	}

	void EditorUi::newScene()
	{
		MainThreadDispatcher::instance().post([this]
			{
				if (Scene* scene = SceneManager::instance().getActiveScene())
				{
					selectObject(nullptr);
					m_hierarchyCreateParent = nullptr;
					m_hierarchyCreateParentGuid = {};
					m_hierarchyCreateRequested = false;
					m_hierarchyDuplicateRequested = false;
					m_hierarchyDeleteRequested = false;
					m_hierarchyStatus.clear();
					scene->clear();
					m_sceneDocument.reset();
				}
			});
	}

	void EditorUi::openScene()
	{
		const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
		MainThreadDispatcher::instance().post([this, ownerWindow]
			{
				static constexpr std::array filters = {
					FileDialogFilter{ L"GameEngine Scene", L"*.scene" },
					FileDialogFilter{ L"All Files", L"*.*" }
				};
				const std::filesystem::path initialPath = m_sceneDocument.hasPath()
					? m_sceneDocument.path() : std::filesystem::path("Assets/Scenes");
				std::vector<std::filesystem::path> paths;
				if (Dialog::openFile(paths, L"シーンを開く", initialPath, filters, false, ownerWindow) != DialogResult::Ok)
					return;

				Scene* scene = SceneManager::instance().getActiveScene();
				if (scene == nullptr || paths.empty())
					return;

				if (m_sceneDocument.load(*scene, paths.front()))
				{
					selectObject(nullptr);
					m_hierarchyCreateParent = nullptr;
					m_hierarchyCreateParentGuid = {};
					m_hierarchyCreateRequested = false;
					m_hierarchyDuplicateRequested = false;
					m_hierarchyDeleteRequested = false;
					m_hierarchyStatus.clear();
				}
			});
	}

	void EditorUi::saveScene()
	{
		if (!m_sceneDocument.hasPath())
		{
			saveSceneAs();
			return;
		}

		MainThreadDispatcher::instance().post([this]
			{
				if (const Scene* scene = SceneManager::instance().getActiveScene())
					static_cast<void>(m_sceneDocument.save(*scene));
			});
	}

	void EditorUi::saveSceneAs()
	{
		const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
		MainThreadDispatcher::instance().post([this, ownerWindow]
			{
				static constexpr std::array filters = {
					FileDialogFilter{ L"GameEngine Scene", L"*.scene" },
					FileDialogFilter{ L"All Files", L"*.*" }
				};
				Scene* scene = SceneManager::instance().getActiveScene();
				if (scene == nullptr)
					return;

				const std::filesystem::path initialPath = m_sceneDocument.hasPath()
					? m_sceneDocument.path()
					: std::filesystem::path("Assets/Scenes") / (scene->getName() + ".scene");
				std::error_code error;
				std::filesystem::create_directories(initialPath.parent_path(), error);

				std::filesystem::path path;
				if (Dialog::saveFile(path, L"シーンを保存", initialPath, L"scene", filters, ownerWindow) == DialogResult::Ok)
					static_cast<void>(m_sceneDocument.saveAs(*scene, path));
			});
	}

	void EditorUi::saveSelectedAsPrefab()
	{
		if (m_selectedObject == nullptr)
			return;

		const ObjectGUID selectedGuid = m_selectedObject->getGUID();
		const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
		MainThreadDispatcher::instance().post([this, selectedGuid, ownerWindow]
			{
				Scene* scene = SceneManager::instance().getActiveScene();
				GameObject* selectedObject = scene == nullptr ? nullptr : scene->find(selectedGuid);
				if (selectedObject == nullptr)
				{
					m_prefabStatus = "Prefab save failed: object no longer exists.";
					return;
				}

				const std::filesystem::path initialPath = std::filesystem::path("Assets/Prefabs")
					/ (selectedObject->getName() + ".prefab");
				std::error_code error;
				std::filesystem::create_directories(initialPath.parent_path(), error);
				if (error)
				{
					m_prefabStatus = "Prefab save failed: " + error.message();
					return;
				}

				static constexpr std::array filters = {
					FileDialogFilter{ L"GameEngine Prefab", L"*.prefab" },
					FileDialogFilter{ L"All Files", L"*.*" }
				};
				std::filesystem::path path;
				if (Dialog::saveFile(path, L"Prefabとして保存", initialPath, L"prefab", filters, ownerWindow) != DialogResult::Ok)
					return;

				Prefab prefab;
				if (!prefab.capture(*selectedObject) || !Serialization::PrefabSerializer{}.save(path, prefab))
				{
					m_prefabStatus = "Prefab save failed: " + path.string();
					return;
				}
				m_prefabStatus = "Prefab saved: " + path.string();
			});
	}

	void EditorUi::instantiatePrefab()
	{
		const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
		MainThreadDispatcher::instance().post([this, ownerWindow]
			{
				static constexpr std::array filters = {
					FileDialogFilter{ L"GameEngine Prefab", L"*.prefab" },
					FileDialogFilter{ L"All Files", L"*.*" }
				};
				std::vector<std::filesystem::path> paths;
				if (Dialog::openFile(paths, L"Prefabを配置", "Assets/Prefabs", filters, false, ownerWindow) != DialogResult::Ok)
					return;

				Scene* scene = SceneManager::instance().getActiveScene();
				if (scene == nullptr || paths.empty())
				{
					m_prefabStatus = "Prefab load failed: no active scene.";
					return;
				}

				Prefab prefab;
				if (!Serialization::PrefabSerializer{}.load(paths.front(), prefab))
				{
					m_prefabStatus = "Prefab load failed: " + paths.front().string();
					return;
				}

				GameObject* root = prefab.instantiate(*scene);
				if (root == nullptr)
				{
					m_prefabStatus = "Prefab instantiate failed: " + paths.front().string();
					return;
				}

				selectObject(root);
				m_prefabStatus = "Prefab instantiated: " + paths.front().string();
			});
	}

	GameObject* EditorUi::createGameObject(
		Scene& scene,
		const GameObjectCreateType type,
		GameObject* const parent)
	{
		const char* name = "GameObject";
		switch (type)
		{
		case GameObjectCreateType::Model:
			name = "Model";
			break;
		case GameObjectCreateType::Camera:
			name = "Main Camera";
			break;
		case GameObjectCreateType::Terrain:
			name = "Terrain";
			break;
		default:
			break;
		}

		GameObject* const object = scene.createGameObject(name);
		if (object == nullptr)
			return nullptr;
		if (parent != nullptr && !object->setParent(parent, false))
		{
			scene.destroyGameObject(object);
			return nullptr;
		}

		switch (type)
		{
		case GameObjectCreateType::Model:
			object->addComponent<ModelRendererComponent>();
			break;
		case GameObjectCreateType::Terrain:
			object->addComponent<TerrainComponent>();
			break;
		case GameObjectCreateType::Camera:
			object->getTransform()->setPosition(Vector3(-0.087f, 1.768f, 4.772f));
			object->getTransform()->setEulerAngles(0.181f, 3.121f, 0.0f);
			object->addComponent<CameraComponent>();
			object->addComponent<FreeCameraController>();
			break;
		default:
			break;
		}
		return object;
	}

	GameObject* EditorUi::createFromAssetDrop(Scene& scene, const std::filesystem::path& path,
		GameObject* const parent)
	{
		if (GameSession::instance().isPlaying())
		{
			m_hierarchyStatus = "Cannot place assets while playing.";
			return nullptr;
		}

		std::wstring extension = path.extension().wstring();
		std::transform(extension.begin(), extension.end(), extension.begin(),
			[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
		if (extension == L".prefab")
		{
			Prefab prefab;
			if (!Serialization::PrefabSerializer{}.load(path, prefab))
			{
				m_hierarchyStatus = "Prefab placement failed: file could not be loaded.";
				return nullptr;
			}
			GameObject* const placed = prefab.instantiate(scene);
			if (placed == nullptr)
			{
				m_hierarchyStatus = "Prefab placement failed: object hierarchy could not be created.";
				return nullptr;
			}
			if (parent != nullptr && !placed->setParent(parent))
			{
				scene.destroyGameObject(placed);
				m_hierarchyStatus = "Prefab placement failed: root could not be parented.";
				return nullptr;
			}
			m_hierarchyStatus = "Prefab placed.";
			return placed;
		}
		if (extension != L".model" && extension != L".mdl")
		{
			m_hierarchyStatus = "Only .model, .mdl, and .prefab assets can be placed from the browser.";
			return nullptr;
		}

		const ModelHandle model = ModelManager::instance().load(path);
		if (!model.isValid())
		{
			m_hierarchyStatus = "Model placement failed: model could not be loaded.";
			return nullptr;
		}
		const AssetGUID guid = AssetRegistry::instance().registerPath(path);
		if (!guid.isValid())
		{
			m_hierarchyStatus = "Model placement failed: asset could not be registered.";
			return nullptr;
		}
		GameObject* const placed = createGameObject(scene, GameObjectCreateType::Model, parent);
		if (placed == nullptr)
		{
			m_hierarchyStatus = "Model placement failed: GameObject could not be created.";
			return nullptr;
		}
		const auto name = String::fromWide(path.stem().c_str());
		placed->setName(std::string(name.view()));
		ModelRendererComponent* const renderer = placed->getComponent<ModelRendererComponent>();
		if (renderer == nullptr || !renderer->setManagedModel(model, guid))
		{
			scene.destroyGameObject(placed);
			m_hierarchyStatus = "Model placement failed: managed model reference could not be assigned.";
			return nullptr;
		}
		m_hierarchyStatus = "Model placed.";
		return placed;
	}

	void EditorUi::requestGameObjectCreation(
		const GameObjectCreateType type,
		GameObject* const parent) noexcept
	{
		m_hierarchyCreateType = type;
		m_hierarchyCreateParent = parent;
		m_hierarchyCreateParentGuid = parent == nullptr ? ObjectGUID{} : parent->getGUID();
		m_hierarchyCreateRequested = true;
	}

	void EditorUi::drawGameObjectCreationMenu(GameObject* const parent)
	{
		if (ImGui::MenuItem("Create Empty"))
			requestGameObjectCreation(GameObjectCreateType::Empty, parent);
		if (ImGui::MenuItem("Create Terrain"))
			requestGameObjectCreation(GameObjectCreateType::Terrain, parent);
	}

	void EditorUi::drawHierarchy()
	{
		Scene* const scene = SceneManager::instance().getActiveScene();
		const ObjectGUID sceneGuid = scene == nullptr ? ObjectGUID{} : scene->getGUID();
		if (sceneGuid != m_observedSceneGuid)
		{
			selectObject(nullptr);
			m_hierarchyCreateParent = nullptr;
			m_hierarchyCreateRequested = false;
			m_hierarchyDuplicateRequested = false;
			m_hierarchyDeleteRequested = false;
			m_hierarchyCreateType = GameObjectCreateType::Empty;
			m_selectedObjectGuid = {};
			m_selectedObjectGuids.clear();
			m_hierarchyCreateParentGuid = {};
			m_observedSceneGuid = sceneGuid;
		}
		else if (scene != nullptr)
		{
			for (std::size_t index = 0; index < m_selectedObjectGuids.size();)
			{
				GameObject* const selected = scene->find(m_selectedObjectGuids[index]);
				if (selected == nullptr)
				{
					m_selectedObjectGuids.erase(m_selectedObjectGuids.begin() + static_cast<std::ptrdiff_t>(index));
					m_selectedObjects.erase(m_selectedObjects.begin() + static_cast<std::ptrdiff_t>(index));
					continue;
				}
				m_selectedObjects[index] = selected;
				++index;
			}

			m_selectedObject = m_selectedObjectGuid.isValid() ? scene->find(m_selectedObjectGuid) : nullptr;
			if (m_selectedObject == nullptr)
			{
				m_selectedObject = m_selectedObjects.empty() ? nullptr : m_selectedObjects.back();
				m_selectedObjectGuid = m_selectedObjectGuids.empty() ? ObjectGUID{} : m_selectedObjectGuids.back();
				m_objectName.fill('\0');
				if (m_selectedObject != nullptr)
					std::snprintf(m_objectName.data(), m_objectName.size(), "%s", m_selectedObject->getName().c_str());
			}
			if (m_hierarchyCreateParentGuid.isValid())
			{
				m_hierarchyCreateParent = scene->find(m_hierarchyCreateParentGuid);
				if (m_hierarchyCreateParent == nullptr)
				{
					m_hierarchyCreateParentGuid = {};
					m_hierarchyCreateRequested = false;
					m_hierarchyStatus = "Could not create object: its parent is no longer in the active scene.";
				}
			}
		}

		if (!ImGui::Begin("Hierarchy"))
		{
			ImGui::End();
			return;
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Create GameObject");
		if (ImGui::BeginPopup("CreateGameObjectPopup"))
		{
			drawGameObjectCreationMenu(nullptr);
			ImGui::EndPopup();
		}
		ImGui::SameLine();
		ImGui::SetNextItemWidth(-1.0f);
		ImGui::InputTextWithHint("##HierarchySearch", "Search", m_hierarchySearch.data(), m_hierarchySearch.size());
		if (GameSession::instance().isPlaying())
			ImGui::TextDisabled("Play Mode: runtime object changes are discarded on Stop.");
		ImGui::TextDisabled("Ctrl-click: multi-select | Ctrl+D: duplicate | Delete: delete");
		if (!m_hierarchyStatus.empty())
			ImGui::TextDisabled("%s", m_hierarchyStatus.c_str());
		ImGui::Separator();
		if (scene != nullptr)
		{
			ImGui::Selectable(scene->getName().c_str());
			if (ImGui::BeginDragDropTarget())
			{
				if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("HIERARCHY_GAME_OBJECT"))
				{
					if (payload->Data == nullptr || payload->DataSize != sizeof(ObjectGUID))
					{
						m_hierarchyStatus = "Could not move object: invalid drag payload.";
					}
					else
					{
						ObjectGUID droppedGUID;
						std::memcpy(&droppedGUID, payload->Data, sizeof(droppedGUID));
						GameObject* const droppedObject = scene->find(droppedGUID);
						if (droppedObject == nullptr)
							m_hierarchyStatus = "Could not move object: it is no longer in the active scene.";
						else if (!droppedObject->setParent(nullptr))
							m_hierarchyStatus = "Could not move object to the scene root.";
						else
							m_hierarchyStatus.clear();
					}
				}
				else if (const ImGuiPayload* assetPayload = ImGui::AcceptDragDropPayload(
					Editor::AssetActions::ASSET_PATH_PAYLOAD_TYPE))
				{
					std::filesystem::path assetPath;
					if (Editor::AssetActions::decodeAssetDropPayload(assetPayload, assetPath))
						selectObject(createFromAssetDrop(*scene, assetPath, nullptr));
				}
				ImGui::EndDragDropTarget();
			}

			const std::string_view query(m_hierarchySearch.data());
			for (const auto& object : scene->getGameObjects())
			{
				if (object->getParent() == nullptr && hierarchyMatches(*object, query))
					drawGameObjectNode(*object);
			}

			if (ImGui::BeginPopupContextWindow("HierarchyContext", ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems))
			{
				drawGameObjectCreationMenu(nullptr);
				if (ImGui::MenuItem("Instantiate Prefab..."))
					instantiatePrefab();
				ImGui::EndPopup();
			}

			if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)
				&& !ImGui::GetIO().WantTextInput)
			{
				if (ImGui::IsKeyPressed(ImGuiKey_Delete) && !m_selectedObjects.empty())
					m_hierarchyDeleteRequested = true;
				if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_D)
					&& !m_selectedObjects.empty())
					m_hierarchyDuplicateRequested = true;
			}

			if (m_hierarchyCreateRequested)
			{
				GameObject* const object = createGameObject(
					*scene, m_hierarchyCreateType, m_hierarchyCreateParent);
				selectObject(object);
				m_hierarchyCreateRequested = false;
				m_hierarchyCreateParent = nullptr;
				m_hierarchyCreateParentGuid = {};
				m_hierarchyCreateType = GameObjectCreateType::Empty;
			}
			if (m_hierarchyDuplicateRequested)
			{
				duplicateSelectedObjects();
				m_hierarchyDuplicateRequested = false;
			}
			if (m_hierarchyDeleteRequested)
			{
				for (GameObject* const selectedRoot : getSelectedRoots())
					scene->destroyGameObject(selectedRoot);
				selectObject(nullptr);
				m_hierarchyDeleteRequested = false;
			}
		}
		ImGui::End();
	}

	void EditorUi::drawGameObjectNode(GameObject& object)
	{
		ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
		if (std::find(m_selectedObjects.begin(), m_selectedObjects.end(), &object) != m_selectedObjects.end())
			flags |= ImGuiTreeNodeFlags_Selected;
		if (object.getChildCount() == 0)
			flags |= ImGuiTreeNodeFlags_Leaf;

		ImGui::PushID(&object);
		const bool open = ImGui::TreeNodeEx(object.getName().c_str(), flags);
		if (ImGui::IsItemClicked())
		{
			if (ImGui::GetIO().KeyCtrl)
				toggleObjectSelection(object);
			else if (m_selectedObjects.size() != 1 || m_selectedObjects.front() != &object)
				selectObject(&object);
		}
		if (ImGui::BeginDragDropSource())
		{
			const ObjectGUID payloadGUID = object.getGUID();
			ImGui::SetDragDropPayload("HIERARCHY_GAME_OBJECT", &payloadGUID, sizeof(payloadGUID));
			ImGui::TextUnformatted(object.getName().c_str());
			ImGui::EndDragDropSource();
		}
		if (ImGui::BeginDragDropTarget())
		{
			if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("HIERARCHY_GAME_OBJECT"))
			{
				if (payload->Data == nullptr || payload->DataSize != sizeof(ObjectGUID))
				{
					m_hierarchyStatus = "Could not change object parent: invalid drag payload.";
				}
				else
				{
					ObjectGUID droppedGUID;
					std::memcpy(&droppedGUID, payload->Data, sizeof(droppedGUID));
					Scene* const scene = SceneManager::instance().getActiveScene();
					GameObject* const droppedObject = scene == nullptr ? nullptr : scene->find(droppedGUID);
					if (droppedObject == nullptr)
						m_hierarchyStatus = "Could not change object parent: it is no longer in the active scene.";
					else if (!droppedObject->setParent(&object))
						m_hierarchyStatus = "Could not change object parent.";
					else
						m_hierarchyStatus.clear();
				}
			}
			else if (const ImGuiPayload* assetPayload = ImGui::AcceptDragDropPayload(
				Editor::AssetActions::ASSET_PATH_PAYLOAD_TYPE))
			{
				std::filesystem::path assetPath;
				Scene* const scene = SceneManager::instance().getActiveScene();
				if (scene != nullptr && Editor::AssetActions::decodeAssetDropPayload(assetPayload, assetPath))
					selectObject(createFromAssetDrop(*scene, assetPath, &object));
			}
			ImGui::EndDragDropTarget();
		}
		if (ImGui::BeginPopupContextItem())
		{
			if (ImGui::BeginMenu("Create Child"))
			{
				drawGameObjectCreationMenu(&object);
				ImGui::EndMenu();
			}
			if (ImGui::MenuItem("Delete"))
			{
				if (std::find(m_selectedObjects.begin(), m_selectedObjects.end(), &object) == m_selectedObjects.end())
					selectObject(&object);
				m_hierarchyDeleteRequested = true;
			}
			if (ImGui::MenuItem("Duplicate"))
			{
				if (std::find(m_selectedObjects.begin(), m_selectedObjects.end(), &object) == m_selectedObjects.end())
					selectObject(&object);
				m_hierarchyDuplicateRequested = true;
			}
			const bool canSavePrefab = !GameSession::instance().isPlaying();
			if (ImGui::MenuItem("Save as Prefab...", nullptr, false, canSavePrefab))
			{
				selectObject(&object);
				saveSelectedAsPrefab();
			}
			if (!canSavePrefab && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
				ImGui::SetTooltip("Prefab files cannot be saved from Play Mode.");
			ImGui::EndPopup();
		}
		if (open)
		{
			for (std::size_t index = 0; index < object.getChildCount(); ++index)
			{
				GameObject* child = object.getChild(index);
				if (hierarchyMatches(*child, m_hierarchySearch.data()))
					drawGameObjectNode(*child);
			}
			ImGui::TreePop();
		}
		ImGui::PopID();
	}

	void EditorUi::selectObject(GameObject* object)
	{
		m_selectedObject = object;
		m_selectedObjectGuid = object == nullptr ? ObjectGUID{} : object->getGUID();
		m_selectedObjects.clear();
		m_selectedObjectGuids.clear();
		if (object != nullptr)
		{
			m_selectedObjects.push_back(object);
			m_selectedObjectGuids.push_back(m_selectedObjectGuid);
		}
		m_objectName.fill('\0');
		if (object != nullptr)
			std::snprintf(m_objectName.data(), m_objectName.size(), "%s", object->getName().c_str());
	}

	void EditorUi::toggleObjectSelection(GameObject& object)
	{
		const auto selected = std::find(m_selectedObjects.begin(), m_selectedObjects.end(), &object);
		if (selected == m_selectedObjects.end())
		{
			m_selectedObjects.push_back(&object);
			m_selectedObjectGuids.push_back(object.getGUID());
			m_selectedObject = &object;
			m_selectedObjectGuid = object.getGUID();
		}
		else
		{
			const std::size_t index = static_cast<std::size_t>(selected - m_selectedObjects.begin());
			m_selectedObjects.erase(selected);
			m_selectedObjectGuids.erase(m_selectedObjectGuids.begin() + static_cast<std::ptrdiff_t>(index));
			m_selectedObject = m_selectedObjects.empty() ? nullptr : m_selectedObjects.back();
			m_selectedObjectGuid = m_selectedObjectGuids.empty() ? ObjectGUID{} : m_selectedObjectGuids.back();
		}

		m_objectName.fill('\0');
		if (m_selectedObject != nullptr)
			std::snprintf(m_objectName.data(), m_objectName.size(), "%s", m_selectedObject->getName().c_str());
	}

	std::vector<GameObject*> EditorUi::getSelectedRoots() const
	{
		std::vector<GameObject*> roots;
		roots.reserve(m_selectedObjects.size());
		for (GameObject* const object : m_selectedObjects)
		{
			if (object == nullptr)
				continue;

			bool hasSelectedAncestor = false;
			for (const GameObject* parent = object->getParent(); parent != nullptr; parent = parent->getParent())
			{
				if (std::find(m_selectedObjects.begin(), m_selectedObjects.end(), parent) != m_selectedObjects.end())
				{
					hasSelectedAncestor = true;
					break;
				}
			}
			if (!hasSelectedAncestor)
				roots.push_back(object);
		}
		return roots;
	}

	void EditorUi::duplicateSelectedObjects()
	{
		Scene* const scene = SceneManager::instance().getActiveScene();
		const std::vector<GameObject*> selectedRoots = getSelectedRoots();
		if (scene == nullptr)
		{
			m_hierarchyStatus = "Duplicate failed: no active scene.";
			return;
		}
		if (selectedRoots.empty())
			return;

		std::vector<Prefab> prefabs(selectedRoots.size());
		for (std::size_t index = 0; index < selectedRoots.size(); ++index)
		{
			if (!prefabs[index].capture(*selectedRoots[index]))
			{
				m_hierarchyStatus = "Duplicate failed: could not capture " + selectedRoots[index]->getName() + ".";
				return;
			}
		}

		std::vector<GameObject*> duplicates;
		duplicates.reserve(prefabs.size());
		bool instantiationFailed = false;
		for (const Prefab& prefab : prefabs)
		{
			GameObject* const duplicate = prefab.instantiate(*scene);
			if (duplicate == nullptr)
			{
				m_hierarchyStatus = "Duplicate partially failed: a selected object could not be instantiated.";
				instantiationFailed = true;
				break;
			}

			duplicate->getTransform()->translate(Vector3(m_gridSnapStep, 0.0f, 0.0f));
			duplicates.push_back(duplicate);
		}

		if (duplicates.empty())
			return;

		m_selectedObjects = std::move(duplicates);
		m_selectedObjectGuids.clear();
		m_selectedObjectGuids.reserve(m_selectedObjects.size());
		for (const GameObject* const duplicate : m_selectedObjects)
			m_selectedObjectGuids.push_back(duplicate->getGUID());
		m_selectedObject = m_selectedObjects.back();
		m_selectedObjectGuid = m_selectedObjectGuids.back();
		m_objectName.fill('\0');
		std::snprintf(m_objectName.data(), m_objectName.size(), "%s", m_selectedObject->getName().c_str());
		if (!instantiationFailed)
			m_hierarchyStatus = "Duplicated " + std::to_string(m_selectedObjects.size()) + " object(s).";
	}

	void EditorUi::drawInspector()
	{
		if (!ImGui::Begin("Inspector"))
		{
			ImGui::End();
			return;
		}
		if (GameSession::instance().isPlaying())
			ImGui::TextDisabled("Play Mode: runtime object changes are discarded on Stop.");
		if (m_selectedObjects.size() > 1)
		{
			ImGui::Text("%zu objects selected", m_selectedObjects.size());
			ImGui::TextDisabled("Use the Game view gizmo to transform the selection together.");
			ImGui::End();
			return;
		}
		if (m_selectedObject == nullptr)
		{
			ImGui::TextDisabled("Select a GameObject to inspect it.");
			ImGui::End();
			return;
		}

		bool active = m_selectedObject->isActiveSelf();
		if (ImGui::Checkbox("##Active", &active))
			m_selectedObject->setActive(active);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(-1.0f);
		if (ImGui::InputText("##Name", m_objectName.data(), m_objectName.size()))
			m_selectedObject->setName(m_objectName.data());

		if (ImGui::BeginTable("GameObjectSettings", 2, ImGuiTableFlags_SizingStretchProp))
		{
			ImGui::TableNextColumn();
			int tag = static_cast<int>(m_selectedObject->getTag());
			if (ImGui::InputInt("Tag", &tag) && tag >= 0)
				m_selectedObject->setTag(static_cast<TagID>(tag));
			ImGui::TableNextColumn();
			int layer = static_cast<int>(m_selectedObject->getLayer());
			if (ImGui::InputInt("Layer", &layer) && layer >= 0 && layer < 32)
				m_selectedObject->setLayer(static_cast<LayerID>(layer));
			ImGui::EndTable();
		}

		ImGui::Separator();
		bool removalFailed = false;
		m_selectedObject->forEachComponent([this, &removalFailed](Component& component, const std::type_index& type)
			{
				const ComponentTypeInfo* typeInfo = ComponentRegistry::instance().get(type);
				if (typeInfo == nullptr)
					return;

				ImGui::PushID(&component);
				if (!typeInfo->required)
				{
					bool enabled = component.isEnabled();
					if (ImGui::Checkbox("##Enabled", &enabled))
						component.setEnabled(enabled);
					ImGui::SameLine();
				}
				bool keepComponent = true;
				const bool expanded = ImGui::CollapsingHeader(typeInfo->name.c_str(),
					typeInfo->required ? nullptr : &keepComponent, ImGuiTreeNodeFlags_DefaultOpen);
				if (ImGui::BeginPopupContextItem("ComponentMenu"))
				{
					if (ImGui::MenuItem("Remove Component", nullptr, false, !typeInfo->required))
						keepComponent = false;
					if (typeInfo->required && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
						ImGui::SetTooltip("This component is required and cannot be removed.");
					ImGui::EndPopup();
				}
				if (!keepComponent)
				{
					if (!m_selectedObject->removeComponent(component))
					{
						LOG_ERROR("[Editor] Failed to remove component: {}", typeInfo->name);
						removalFailed = true;
					}
				}
				else if (expanded)
					component.drawImGui();
				ImGui::PopID();
			});
		if (removalFailed)
			ImGui::TextDisabled("Cannot remove component; see the engine log.");

		ImGui::Separator();
		if (ImGui::Button("Add Component", ImVec2(-1.0f, 0.0f)))
			ImGui::OpenPopup("AddComponentPopup");
		if (ImGui::BeginPopup("AddComponentPopup"))
		{
			std::vector<ComponentTypeInfo> types;
			if (!ComponentRegistry::instance().getRegisteredTypes(types))
				ImGui::TextDisabled("Cannot list components; see the engine log.");
			for (const ComponentTypeInfo& type : types)
			{
				if (type.required || type.factory == nullptr)
					continue;
				const std::string_view reason = type.getEditorAdditionBlockReason(*m_selectedObject);
				ImGui::PushID(static_cast<int>(type.id));
				if (ImGui::MenuItem(type.name.c_str(), nullptr, false, reason.empty()))
				{
					if (m_selectedObject->addComponent(type.name) == nullptr)
						LOG_ERROR("[Editor] Failed to add component: {}", type.name);
					ImGui::PopID();
					break;
				}
				if (!reason.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
					ImGui::SetTooltip("%.*s", static_cast<int>(reason.size()), reason.data());
				ImGui::PopID();
			}
			ImGui::EndPopup();
		}
		ImGui::End();
	}

	void EditorUi::drawShaderManager(ShaderManager* shaderManager)
	{
		if (!m_showShaderManager)
			return;

		if (!ImGui::Begin("Shader Manager", &m_showShaderManager))
		{
			ImGui::End();
			return;
		}

		if (shaderManager == nullptr)
		{
			ImGui::TextUnformatted("ShaderManager is not available.");
			ImGui::End();
			return;
		}

		const char* modeString = "Unknown";
		switch (shaderManager->getMode())
		{
		case ShaderMode::Runtime: modeString = "Runtime (.cso load only)"; break;
		case ShaderMode::Editor: modeString = "Editor (Hot Reload Active)"; break;
		case ShaderMode::Development: modeString = "Development (Hot Reload Active)"; break;
		}
		ImGui::Text("Mode: %s", modeString);
		ImGui::Separator();

		if (ImGui::Button("Reload All CSO"))
		{
			shaderManager->reloadAll();
		}
		ImGui::SameLine();
		if (ImGui::Button("Recompile All HLSL"))
		{
			shaderManager->recompileAll();
		}

		ImGui::Separator();
		const std::vector<ShaderID> ids = shaderManager->getAllShaderIDs();
		if (ids.empty())
		{
			ImGui::TextUnformatted("No shaders registered.");
		}
		else if (ImGui::BeginTable("ShaderTable", 7, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
		{
			ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 30.0f);
			ImGui::TableSetupColumn("Entry / Stage", ImGuiTableColumnFlags_WidthFixed, 100.0f);
			ImGui::TableSetupColumn("Profile", ImGuiTableColumnFlags_WidthFixed, 60.0f);
			ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 100.0f);
			ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableSetupColumn("CSO Path", ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed, 80.0f);
			ImGui::TableHeadersRow();

			for (const ShaderID id : ids)
			{
				const ShaderDetails details = shaderManager->getShaderDetails(id);
				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				ImGui::Text("%u", id);

				ImGui::TableSetColumnIndex(1);
				ImGui::Text("%s (%s)", details.compileDesc.entryPoint.c_str(), shaderStagePrefix(details.compileDesc.stage));

				ImGui::TableSetColumnIndex(2);
				ImGui::Text("%s", shaderTargetProfile(details.compileDesc.stage, details.compileDesc.shaderModel).c_str());

				ImGui::TableSetColumnIndex(3);
				switch (details.status)
				{
				case ShaderStatus::Loaded:
					ImGui::TextColored(ImVec4(0.2f, 0.9f, 0.3f, 1.0f), "[OK] Loaded");
					break;
				case ShaderStatus::Compiling:
					ImGui::TextColored(ImVec4(0.9f, 0.8f, 0.2f, 1.0f), "[...] Compiling");
					break;
				case ShaderStatus::Reloading:
					ImGui::TextColored(ImVec4(0.9f, 0.8f, 0.2f, 1.0f), "[...] Reloading");
					break;
				case ShaderStatus::CompileFailed:
					ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "[ERR] Compile Failed");
					break;
				case ShaderStatus::ReloadFailed:
					ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "[ERR] Reload Failed");
					break;
				default:
					ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "Unloaded");
					break;
				}

				ImGui::TableSetColumnIndex(4);
				ImGui::Text("%s", details.compileDesc.sourcePath.filename().string().c_str());

				ImGui::TableSetColumnIndex(5);
				ImGui::Text("%s", details.compileDesc.outputPath.filename().string().c_str());

				ImGui::TableSetColumnIndex(6);
				ImGui::PushID(id);
				if (ImGui::Button("Reload"))
				{
					shaderManager->recompileShader(id);
				}
				ImGui::PopID();
			}
			ImGui::EndTable();
		}

		ImGui::End();
	}

	void EditorUi::drawThreadDebug()
	{
		if (!m_showThreadDebug)
			return;

		if (!ImGui::Begin("Thread Debug", &m_showThreadDebug))
		{
			ImGui::End();
			return;
		}

		const ThreadDebugSnapshot snapshot = ThreadDebugStats::instance().capture();
		ImGui::Text("Worker Threads: %u / Hardware Threads: %u", snapshot.workerCount, snapshot.hardwareThreadCount);
		ImGui::Separator();

		if (ImGui::BeginTable("ThreadDebugTable", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
		{
			ImGui::TableSetupColumn("Task", ImGuiTableColumnFlags_WidthFixed, 110.0f);
			ImGui::TableSetupColumn("Running", ImGuiTableColumnFlags_WidthFixed, 70.0f);
			ImGui::TableSetupColumn("Runs", ImGuiTableColumnFlags_WidthFixed, 70.0f);
			ImGui::TableSetupColumn("Last Thread", ImGuiTableColumnFlags_WidthFixed, 90.0f);
			ImGui::TableSetupColumn("Last ms", ImGuiTableColumnFlags_WidthFixed, 80.0f);
			ImGui::TableSetupColumn("Avg ms", ImGuiTableColumnFlags_WidthFixed, 80.0f);
			ImGui::TableHeadersRow();

			for (uint32_t taskValue = 0; taskValue < static_cast<uint32_t>(ThreadDebugTask::Count); ++taskValue)
			{
				const ThreadDebugTask task = static_cast<ThreadDebugTask>(taskValue);
				const ThreadDebugTaskSnapshot& taskSnapshot = snapshot.tasks[taskValue];
				const double lastMilliseconds = static_cast<double>(taskSnapshot.lastDurationMicroseconds) / 1000.0;
				const double averageMilliseconds = taskSnapshot.totalRuns == 0
					? 0.0
					: static_cast<double>(taskSnapshot.totalDurationMicroseconds) / static_cast<double>(taskSnapshot.totalRuns) / 1000.0;

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextUnformatted(threadDebugTaskName(task));
				ImGui::TableSetColumnIndex(1);
				if (taskSnapshot.activeCount > 0)
					ImGui::TextColored(ImVec4(0.2f, 0.9f, 0.3f, 1.0f), "%u", taskSnapshot.activeCount);
				else
					ImGui::TextUnformatted("0");
				ImGui::TableSetColumnIndex(2);
				ImGui::Text("%llu", static_cast<unsigned long long>(taskSnapshot.totalRuns));
				ImGui::TableSetColumnIndex(3);
				ImGui::Text("%u", taskSnapshot.lastThreadId);
				ImGui::TableSetColumnIndex(4);
				ImGui::Text("%.3f", lastMilliseconds);
				ImGui::TableSetColumnIndex(5);
				ImGui::Text("%.3f", averageMilliseconds);
			}

			ImGui::EndTable();
		}

		ImGui::End();
	}

	void EditorUi::drawPerformanceProfiler()
	{
		if (!m_showPerformanceProfiler)
			return;

		if (!ImGui::Begin("Performance Profiler", &m_showPerformanceProfiler))
		{
			ImGui::End();
			return;
		}

		const FrameProfilerSnapshot snapshot = FrameProfiler::instance().capture();
		if (snapshot.sampleCount == 0)
		{
			ImGui::TextUnformatted("Waiting for the first completed frame...");
			ImGui::End();
			return;
		}

		const FrameProfileSample& latest = snapshot.samples[snapshot.sampleCount - 1];
		const FrameProfileSample* latestGpu = nullptr;
		std::array<float, FrameProfilerSnapshot::HISTORY_SIZE> frameGraph{};
		std::array<float, FrameProfilerSnapshot::HISTORY_SIZE> gpuGraph{};
		float graphMaximum = 33.333f;
		for (std::size_t index = 0; index < snapshot.sampleCount; ++index)
		{
			const FrameProfileSample& sample = snapshot.samples[index];
			frameGraph[index] = static_cast<float>(sample.frameWallMilliseconds);
			graphMaximum = std::max(graphMaximum, frameGraph[index]);
			if (sample.hasGpuMeasurement)
			{
				gpuGraph[index] = static_cast<float>(sample.gpuMilliseconds);
				graphMaximum = std::max(graphMaximum, gpuGraph[index]);
				latestGpu = &sample;
			}
		}
		graphMaximum *= 1.1f;

		ImGui::Text("Latest completed Frame %llu | %.2f ms | %.1f FPS",
			static_cast<unsigned long long>(latest.frameId),
			latest.frameWallMilliseconds,
			latest.frameWallMilliseconds > 0.0 ? 1000.0 / latest.frameWallMilliseconds : 0.0);
		ImGui::Text("60 FPS budget: 16.67 ms | GPU results are delayed until their frame slot completes.");
		ImGui::PlotLines("Frame wall (ms)", frameGraph.data(), static_cast<int>(snapshot.sampleCount),
			0, nullptr, 0.0f, graphMaximum, ImVec2(-1.0f, 72.0f));
		ImGui::PlotLines("GPU frame (ms)", gpuGraph.data(), static_cast<int>(snapshot.sampleCount),
			0, nullptr, 0.0f, graphMaximum, ImVec2(-1.0f, 72.0f));
		ImGui::TextDisabled("CPU rows are wall-clock durations: Physics is included in Game Update; render details in Render Update.");
		ImGui::TextDisabled("Submit + Present can include VSync. GPU time measures Direct Queue work, not CPU waits.");
		ImGui::TextDisabled("GPU results arrive after the frame slot completes.");

		if (!ImGui::BeginTable("PerformanceProfilerMetrics", 4,
			ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
		{
			ImGui::End();
			return;
		}

		ImGui::TableSetupColumn("Metric");
		ImGui::TableSetupColumn("Latest (ms)");
		ImGui::TableSetupColumn("Average (ms)");
		ImGui::TableSetupColumn("Peak (ms)");
		ImGui::TableHeadersRow();

		const auto addMetricRow = [&](const char* const name, const auto& getValue, const bool gpuMetric)
			{
				double total = 0.0;
				double peak = 0.0;
				std::size_t count = 0;
				for (std::size_t index = 0; index < snapshot.sampleCount; ++index)
				{
					const FrameProfileSample& sample = snapshot.samples[index];
					if (gpuMetric && !sample.hasGpuMeasurement)
						continue;
					const double value = getValue(sample);
					total += value;
					peak = std::max(peak, value);
					++count;
				}

				const double latestValue = gpuMetric
					? latestGpu != nullptr ? getValue(*latestGpu) : 0.0
					: getValue(latest);
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextUnformatted(name);
				ImGui::TableSetColumnIndex(1);
				if (gpuMetric && latestGpu == nullptr)
					ImGui::TextUnformatted("Waiting...");
				else
					ImGui::Text("%.3f", latestValue);
				ImGui::TableSetColumnIndex(2);
				if (count != 0)
					ImGui::Text("%.3f", total / static_cast<double>(count));
				else
					ImGui::TextUnformatted("--");
				ImGui::TableSetColumnIndex(3);
				if (count != 0)
					ImGui::Text("%.3f", peak);
				else
					ImGui::TextUnformatted("--");
			};

		addMetricRow("Frame wall", [](const FrameProfileSample& sample)
			{ return sample.frameWallMilliseconds; }, false);
		addMetricRow("GPU frame", [](const FrameProfileSample& sample)
			{ return sample.gpuMilliseconds; }, true);

		constexpr std::array METRIC_NAMES = {
			"Game Update",
			"Physics (included in Game Update)",
			"Render Update",
			"Build Render Queue",
			"Prepare Draws",
			"Record Commands",
			"Submit + Present",
			"Render Fence Wait",
		};
		for (std::size_t metricIndex = 0; metricIndex < METRIC_NAMES.size(); ++metricIndex)
		{
			addMetricRow(METRIC_NAMES[metricIndex],
				[metricIndex](const FrameProfileSample& sample)
				{
					return sample.cpuMilliseconds[metricIndex];
				},
				false);
		}

		ImGui::EndTable();
		ImGui::End();
	}

	void EditorUi::drawPhysicsDebug()
	{
		if (!m_showPhysicsDebug)
			return;

		if (!ImGui::Begin("Physics Debug", &m_showPhysicsDebug))
		{
			ImGui::End();
			return;
		}

		PhysicsSystem& physicsSystem = PhysicsSystem::instance();
		const bool paused = physicsSystem.isPaused();
		if (ImGui::Button(paused ? "Resume Physics" : "Pause Physics"))
			physicsSystem.setPaused(!paused);
		ImGui::SameLine();
		ImGui::BeginDisabled(!paused);
		if (ImGui::Button("Step Physics"))
			physicsSystem.requestSingleStep();
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(!physicsSystem.isInitialized());
		if (ImGui::Button("Reset Physics") && !physicsSystem.reset())
			m_physicsRaycastResult = "Physics reset failed; see the engine log.";
		ImGui::EndDisabled();

		PhysicsDebugSettings settings = physicsSystem.getDebugSettings();
		bool settingsChanged = ImGui::Checkbox("Enable Debug Draw", &settings.enabled);
		ImGui::BeginDisabled(!settings.enabled);
		settingsChanged |= ImGui::Checkbox("Draw Colliders", &settings.drawColliders);
		settingsChanged |= ImGui::Checkbox("Draw Contacts", &settings.drawContacts);
		settingsChanged |= ImGui::Checkbox("Draw AABB", &settings.drawAabbs);
		settingsChanged |= ImGui::Checkbox("Draw Velocity", &settings.drawVelocities);
		settingsChanged |= ImGui::Checkbox("Draw Center Of Mass", &settings.drawCenterOfMass);
		settingsChanged |= ImGui::Checkbox("Draw Raycasts", &settings.drawRaycasts);
		ImGui::EndDisabled();
		if (settingsChanged)
			physicsSystem.setDebugSettings(settings);

		const PhysicsProfilerSnapshot profiler = physicsSystem.getProfilerSnapshot();
		ImGui::SeparatorText("Profiler");
		ImGui::Text("Fixed Delta Time: %.4f ms", profiler.fixedDeltaTime * 1000.0f);
		ImGui::Text("Simulation Step: %.3f ms", profiler.lastStepMilliseconds);
		ImGui::Text("Average Step: %.3f ms", profiler.averageStepMilliseconds);
		ImGui::Text("Total Steps: %llu", static_cast<unsigned long long>(profiler.totalSteps));

		if (physicsSystem.isInitialized())
		{
			ImGui::SeparatorText("Scene");
			ImGui::Text("Active Bodies: %u", profiler.activeBodies);
			ImGui::Text("Active Actors: %u", profiler.activeActors);
			ImGui::Text("Dynamic Bodies: %u", profiler.dynamicBodies);
			ImGui::Text("Static Bodies: %u", profiler.staticBodies);
			ImGui::Text("Active Shapes: %u", profiler.activeShapes);
			ImGui::Text("Active Joints: %u", profiler.activeJoints);
			ImGui::Text("Active Contacts: %u", profiler.activeContacts);

			ImGui::SeparatorText("Raycast Test");
			CameraComponent* const camera = CameraManager::instance().getActiveCamera();
			ImGui::BeginDisabled(camera == nullptr);
			if (ImGui::Button("Raycast From Active Camera"))
			{
				const std::optional<RaycastHit> hit = physicsSystem.getWorld()->raycast(
					camera->getPosition(), camera->getForward(), 1000.0f);
				if (!hit.has_value())
				{
					m_physicsRaycastResult = "No collider was hit.";
				}
				else
				{
					Scene* const activeScene = SceneManager::instance().getActiveScene();
					GameObject* const hitObject = activeScene != nullptr
						? activeScene->find(hit->gameObject)
						: nullptr;
					const std::string objectName = hitObject != nullptr
						? hitObject->getName()
						: "Unknown";
					m_physicsRaycastResult =
						"Hit GameObject: " + objectName
						+ " | GUID: " + std::to_string(hit->gameObject.high)
						+ ":" + std::to_string(hit->gameObject.low)
						+ " | Point: (" + std::to_string(hit->point.x)
						+ ", " + std::to_string(hit->point.y)
						+ ", " + std::to_string(hit->point.z)
						+ ") | Normal: (" + std::to_string(hit->normal.x)
						+ ", " + std::to_string(hit->normal.y)
						+ ", " + std::to_string(hit->normal.z)
						+ ") | Distance: " + std::to_string(hit->distance);

					if (hitObject != nullptr)
						selectObject(hitObject);
				}
			}
			ImGui::EndDisabled();
			if (camera == nullptr)
				ImGui::TextDisabled("No active Camera is available.");
			if (!m_physicsRaycastResult.empty())
				ImGui::TextWrapped("%s", m_physicsRaycastResult.c_str());
		}
		else
		{
			ImGui::TextDisabled("Physics World is not initialized.");
		}

		ImGui::End();
	}
} // namespace Engine