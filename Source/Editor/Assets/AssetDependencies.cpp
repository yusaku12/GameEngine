#include "Pch.h"
#include "Editor\Assets\AssetDependencies.h"
#include "Editor\Assets\AssetDependencyReader.h"
#include "Assets\AssetRegistry.h"
#include "Assets\Material\MaterialManager.h"
#include "Assets\Model\ModelManager.h"
#include "Assets\StateMachine\StateMachineAssetManager.h"
#include "Components\Audio\AudioSourceComponent.h"
#include "Components\Rendering\ModelRendererComponent.h"
#include "Components\StateMachine\StateMachineComponent.h"
#include "Components\Terrain\TerrainComponent.h"
#include "Components\UI\RuntimeUIComponents.h"
#include "Core\Containers\String.h"
#include "Core\GameObject\GameObject.h"
#include "Core\Logging\Logger.h"
#include "Core\Scene\Scene.h"
#include "Core\Serialization\FlatBufferReader.h"
#include "Core\Serialization\AssetReferencePaths.h"
#include "Core\Serialization\SerializationVersions.h"
#include "Generated\FlatBuffers\Scene_generated.h"
#include "Generated\FlatBuffers\ModelRendererComponent_generated.h"
#include "Generated\FlatBuffers\Material_generated.h"
#include "Generated\FlatBuffers\Model_generated.h"
#include "Generated\FlatBuffers\AnimatorComponent_generated.h"
#include "Generated\FlatBuffers\AnimatorController_generated.h"
#include "Generated\FlatBuffers\StateMachineAsset_generated.h"
#include "Generated\FlatBuffers\StateMachineComponent_generated.h"
#include "Generated\FlatBuffers\TerrainComponent_generated.h"
#include "Terrain\Material\TerrainMaterial.h"

namespace Engine::Editor
{
	namespace
	{
		void resolveReference(AssetDependency& entry, const std::filesystem::path& projectRoot, AssetRegistry& registry)
		{
			if (entry.status == AssetDependencyStatus::Unresolved) return;
			entry.status = AssetDependencyStatus::Available;
			if (entry.guid.isValid() && !registry.find(entry.guid, entry.path))
				entry.status = AssetDependencyStatus::MissingGuid;
			else
			{
				std::error_code error;
				const auto path = entry.path.is_absolute() ? entry.path : projectRoot / entry.path;
				if (entry.path.empty() || !std::filesystem::is_regular_file(path, error))
					entry.status = AssetDependencyStatus::MissingFile;
			}
		}

		void appendReference(const std::string& source, const std::string& object, const ObjectGUID& objectGuid,
			const char* component, const std::filesystem::path& fallback, const AssetGUID& guid,
			const std::filesystem::path& projectRoot, AssetRegistry& registry, std::vector<AssetDependency>& result)
		{
			if (fallback.empty() && !guid.isValid()) return;
			AssetDependency entry;
			entry.scene = source;
			entry.object = object;
			entry.objectGuid = objectGuid;
			entry.component = component;
			entry.guid = guid;
			entry.path = fallback;
			resolveReference(entry, projectRoot, registry);
			if (entry.status == AssetDependencyStatus::MissingGuid) entry.path = fallback;
			result.push_back(std::move(entry));
		}

		void appendTerrainReference(const std::string& source, const std::string& object,
			const ObjectGUID& objectGuid, const char* component, const std::filesystem::path& path,
			const AssetGUID& guid, std::vector<AssetDependency>& result)
		{
			if (path.empty() && !guid.isValid()) return;
			AssetDependency entry{ source, object, objectGuid, component, path, {} };
			if (path.empty())
			{
				entry.guid = guid;
				entry.status = AssetDependencyStatus::Unresolved;
			}
			result.push_back(std::move(entry));
		}

		void reportIssue(const std::filesystem::path& path, const std::string& message,
			std::vector<AssetDependencyIssue>& issues)
		{
			LOG_ERROR("[Asset References] {}: {}", String::fromWide(path.c_str()).c_str(), message);
			issues.push_back({ path, message });
		}

		bool collectAssetFiles(const std::filesystem::path& root, std::vector<std::filesystem::path>& files,
			std::vector<AssetDependencyIssue>& issues)
		{
			const auto assets = root / L"Assets";
			std::error_code error;
			const auto assetsStatus = std::filesystem::symlink_status(assets, error);
			const DWORD assetsAttributes = GetFileAttributesW(assets.c_str());
			if (error || assetsAttributes == INVALID_FILE_ATTRIBUTES)
			{
				reportIssue(assets, error ? "Cannot inspect Assets: " + error.message()
					: "Cannot inspect Assets (Windows error " + std::to_string(GetLastError()) + ").", issues);
				return false;
			}
			if (std::filesystem::is_symlink(assetsStatus) || (assetsAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
			{
				reportIssue(assets, "Symbolic link or reparse point was not scanned.", issues);
				return false;
			}
			std::filesystem::recursive_directory_iterator it(assets, std::filesystem::directory_options::none, error), end;
			if (error)
			{
				reportIssue(assets, "Cannot enumerate Assets: " + error.message(), issues);
				return false;
			}
			while (it != end)
			{
				const auto path = it->path();
				const auto status = it->symlink_status(error);
				if (error)
				{
					reportIssue(path, "Cannot inspect entry: " + error.message(), issues);
					it.disable_recursion_pending();
					error.clear();
				}
				else
				{
					const DWORD attributes = GetFileAttributesW(path.c_str());
					if (attributes == INVALID_FILE_ATTRIBUTES)
					{
						reportIssue(path, "Cannot inspect entry (Windows error " + std::to_string(GetLastError()) + ").", issues);
						it.disable_recursion_pending();
					}
					else if (std::filesystem::is_symlink(status) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
					{
						reportIssue(path, "Symbolic link or reparse point was not scanned.", issues);
						it.disable_recursion_pending();
					}
					else if (std::filesystem::is_regular_file(status))
						files.push_back(path);
					else if (!std::filesystem::is_directory(status))
						reportIssue(path, "Unsupported filesystem entry was not scanned.", issues);
				}
				it.increment(error);
				if (error)
				{
					reportIssue(path, "Cannot continue enumerating Assets: " + error.message(), issues);
					break;
				}
			}
			std::sort(files.begin(), files.end());
			return true;
		}

		bool sameComponent(const std::filesystem::path& component, const wchar_t* expected)
		{
			return _wcsicmp(component.c_str(), expected) == 0;
		}

		bool isKnownTemporary(const std::filesystem::path& path)
		{
			auto part = path.begin();
			if (part == path.end() || !sameComponent(*part++, L"Assets") || part == path.end()) return false;
			if (sameComponent(*part, L"AssetRegistry.assetdb.lock"))
				return ++part == path.end();
			if (!sameComponent(*part++, L"Shaders") || part == path.end()) return false;
			if (sameComponent(*part, L".cache")) return ++part != path.end();
			if (!sameComponent(*part++, L"Compiled") || part == path.end()) return false;
			return sameComponent(*part, L".build") && ++part != path.end();
		}

		bool isPendingAssetBundle(const std::filesystem::path& root, const std::filesystem::path& path)
		{
			const auto relative = path.lexically_relative(root);
			auto part = relative.begin();
			if (part == relative.end() || !sameComponent(*part++, L"Assets")
				|| part == relative.end() || !sameComponent(*part++, L"Imported")
				|| part == relative.end()) return false;
			const auto category = *part++;
			if ((!sameComponent(category, L"MaterialBundles") && !sameComponent(category, L"ModelBundles"))
				|| part == relative.end()) return false;
			const auto directory = root / L"Assets" / L"Imported" / category / *part++;
			if (part == relative.end()) return false;
			std::error_code error;
			const bool exists = std::filesystem::exists(directory / L".asset-import-pending", error);
			return exists || static_cast<bool>(error);
		}

		bool validDynamicAssetPath(const std::filesystem::path& path)
		{
			if (path.empty() || path.has_root_path()) return false;
			auto part = path.begin();
			if (part == path.end() || !sameComponent(*part++, L"Assets") || part == path.end()) return false;
			for (; part != path.end(); ++part)
			{
				const auto& component = part->native();
				if (component.empty() || component == L"." || component == L".."
					|| component.back() == L'.' || component.back() == L' ')
					return false;
				for (const wchar_t character : component)
					if (character < 32 || std::wstring_view(L"<>:\"|?*").find(character) != std::wstring_view::npos)
						return false;
			}
			return true;
		}

		void appendDynamicAssetDependencies(const std::filesystem::path& root,
			const std::vector<std::filesystem::path>& files, AssetRegistry& registry,
			std::vector<AssetDependency>& result, std::vector<AssetDependencyIssue>& issues)
		{
			const auto manifest = root / L"Assets" / L"DynamicAssets.txt";
			const auto isManifest = [&](const auto& file)
				{
					const auto& left = file.native();
					const auto& right = manifest.native();
					return CompareStringOrdinal(left.c_str(), static_cast<int>(left.size()),
						right.c_str(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
				};
			const auto found = std::find_if(files.begin(), files.end(), isManifest);
			if (found == files.end())
			{
				const DWORD attributes = GetFileAttributesW(manifest.c_str());
				if (attributes != INVALID_FILE_ATTRIBUTES)
					reportIssue(manifest, "Dynamic asset list is not an ordinary file.", issues);
				else if (const DWORD error = GetLastError(); error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
					reportIssue(manifest, "Cannot inspect dynamic asset list (Windows error "
						+ std::to_string(error) + ").", issues);
				return;
			}
			if (std::find_if(std::next(found), files.end(), isManifest) != files.end())
			{
				reportIssue(manifest, "Multiple dynamic asset lists differ only by letter case.", issues);
				return;
			}

			const HANDLE rawFile = CreateFileW(found->c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
				OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
			if (rawFile == INVALID_HANDLE_VALUE)
			{
				reportIssue(*found, "Cannot lock dynamic asset list (Windows error "
					+ std::to_string(GetLastError()) + ").", issues);
				return;
			}
			const std::unique_ptr<void, decltype(&CloseHandle)> file(rawFile, &CloseHandle);
			BY_HANDLE_FILE_INFORMATION information{};
			if (!GetFileInformationByHandle(file.get(), &information)
				|| (information.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0)
			{
				reportIssue(*found, "Dynamic asset list is not an ordinary readable file.", issues);
				return;
			}
			constexpr std::streamsize MAX_MANIFEST_BYTES = 1024 * 1024;
			std::ifstream stream(*found, std::ios::binary | std::ios::ate);
			const auto size = stream ? stream.tellg() : std::streampos(-1);
			if (size < 0 || size > MAX_MANIFEST_BYTES)
			{
				reportIssue(*found, "Dynamic asset list is unreadable or exceeds 1 MiB.", issues);
				return;
			}
			std::string contents(static_cast<std::size_t>(size), '\0');
			stream.seekg(0, std::ios::beg);
			if (!stream || (!contents.empty() && !stream.read(contents.data(), static_cast<std::streamsize>(contents.size()))))
			{
				reportIssue(*found, "Cannot read dynamic asset list.", issues);
				return;
			}
			if (contents.find('\0') != std::string::npos
				|| (!contents.empty() && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, contents.data(),
					static_cast<int>(contents.size()), nullptr, 0) == 0))
			{
				reportIssue(*found, "Dynamic asset list is not valid UTF-8 text.", issues);
				return;
			}
			std::string_view text(contents);
			if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
			std::size_t lineNumber = 0;
			while (!text.empty())
			{
				++lineNumber;
				const auto end = text.find('\n');
				auto line = text.substr(0, end);
				if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
				if (!line.empty() && line.front() != '#')
				{
					std::filesystem::path path;
					if (!Serialization::decodeSerializedPath(line, true, path))
					{
						reportIssue(*found, "Invalid dynamic asset path on line " + std::to_string(lineNumber) + ".", issues);
					}
					else
					{
						path.make_preferred();
						if (!validDynamicAssetPath(path))
							reportIssue(*found, "Invalid dynamic asset path on line " + std::to_string(lineNumber) + ".", issues);
						else
							appendReference("Dynamic Assets", "Line " + std::to_string(lineNumber), {},
								"Dynamic Asset", path, {}, root, registry, result);
					}
				}
				if (end == std::string_view::npos) break;
				text.remove_prefix(end + 1);
			}
		}

		bool readSceneDependencies(const std::filesystem::path& file, const std::filesystem::path& projectRoot,
			AssetRegistry& registry, std::vector<AssetDependency>& result)
		{
			Serialization::FlatBufferReader reader;
			if (!reader.open(file, Detail::MAX_DOCUMENT_BYTES) || !reader.hasIdentifier("SCNE")) return false;
			flatbuffers::Verifier verifier(reader.data(), reader.size());
			if (!Serialization::VerifySceneFileBuffer(verifier)) return false;
			const auto* scene = Serialization::GetSceneFile(reader.data());
			if (!scene->header() || !scene->guid() || !scene->name()
				|| (scene->guid()->high() == 0 && scene->guid()->low() == 0)
				|| scene->header()->schema_version() != Serialization::CURRENT_SCHEMA_VERSION
				|| scene->header()->asset_version() != Serialization::CURRENT_SCENE_VERSION)
				return false;
			const std::string source = "Scene: " + std::string(String::fromWide(
				file.lexically_relative(projectRoot).c_str()).view());
			if (const auto* objects = scene->objects())
			{
				for (const auto* object : *objects)
				{
					if (!object || !object->name() || !object->guid()) return false;
					const ObjectGUID guid{ object->guid()->high(), object->guid()->low() };
					if (!guid.isValid()) return false;
					if (const auto* components = object->components())
					{
						for (const auto* component : *components)
						{
							if (!component || !component->type()) return false;
							const auto* payload = component->payload();
							const std::span<const std::uint8_t> bytes = payload
								? std::span<const std::uint8_t>(payload->data(), payload->size())
								: std::span<const std::uint8_t>{};
							if (!Detail::appendSerializedDependency(component->type()->string_view(),
								component->payload_version(), bytes, source, object->name()->str(), guid,
								projectRoot, registry, result))
								return false;
						}
					}
				}
			}
			return true;
		}

		template<typename Callback>
		bool forEachTerrainTexture(const Serialization::TerrainMaterialData& terrain,
			const std::string& object, Callback&& callback)
		{
			const auto* layers = terrain.layers();
			if (!layers || layers->size() != TERRAIN_LAYER_COUNT
				|| terrain.layer_count() == 0 || terrain.layer_count() > TERRAIN_LAYER_COUNT)
				return false;
			for (flatbuffers::uoffset_t i = 0; i < layers->size(); ++i)
			{
				const auto* layer = layers->Get(i);
				if (!layer || !layer->color()) return false;
				struct Reference
				{
					const char* name;
					const flatbuffers::String* path;
					const Serialization::AssetGuid* guid;
				};
				const std::array references = {
					Reference{ "Terrain Base Color Texture", layer->base_color_path(), layer->base_color_texture() },
					Reference{ "Terrain Normal Texture", layer->normal_path(), layer->normal_texture() },
					Reference{ "Terrain Metallic-Roughness Texture", layer->metallic_roughness_path(), layer->metallic_roughness_texture() },
				};
				const std::string layerObject = object + " / Layer " + std::to_string(i);
				for (const auto& reference : references)
				{
					std::filesystem::path path;
					if (reference.path && !Serialization::decodeSerializedPath(reference.path->string_view(), false, path))
						return false;
					const AssetGUID guid = reference.guid
						? AssetGUID{ reference.guid->high(), reference.guid->low() } : AssetGUID{};
					if ((!path.empty() && !guid.isValid()) || !callback(layerObject, reference.name, path, guid))
						return false;
				}
			}
			return true;
		}

		bool appendMaterialTextures(const Serialization::MaterialAssetData& material, const bool utf8,
			const std::filesystem::path& file, const std::filesystem::path& root, const std::string& source,
			const std::string& object, AssetRegistry& registry, std::vector<AssetDependency>& result,
			std::vector<AssetDependencyIssue>& issues)
		{
			if (!material.guid()) return false;
			if (material.guid()->high() == 0 && material.guid()->low() == 0) return true;
			const auto* textures = material.textures();
			if (!textures || !material.name()) return false;
			struct TextureReference
			{
				const char* name;
				const flatbuffers::String* path;
				const Serialization::AssetGuid* guid;
			};
			const std::array references = {
				TextureReference{ "Base Color Texture", textures->base_color_path(), textures->base_color() },
				TextureReference{ "Normal Texture", textures->normal_path(), textures->normal() },
				TextureReference{ "Metallic-Roughness Texture", textures->metallic_roughness_path(), textures->metallic_roughness() },
				TextureReference{ "Ambient Occlusion Texture", textures->ambient_occlusion_path(), textures->ambient_occlusion() },
				TextureReference{ "Emissive Texture", textures->emissive_path(), textures->emissive() },
			};
			for (const auto& reference : references)
			{
				std::filesystem::path path;
				if (reference.path && !Serialization::decodeSerializedPath(reference.path->string_view(), utf8, path))
					return false;
				if (path.empty())
				{
					if (reference.guid && (reference.guid->high() != 0 || reference.guid->low() != 0))
						reportIssue(file, object + " / " + reference.name + ": GUID-only texture cannot be resolved from its path hint.", issues);
					continue;
				}
				if (!Serialization::resolveAssetReference(path, file, path)) return false;
				appendReference(source, object, {}, reference.name, path, {}, root, registry, result);
			}
			if (const auto* terrain = material.terrain())
			{
				if (!forEachTerrainTexture(*terrain, object,
					[&](const std::string& layerObject, const char* name,
						const std::filesystem::path& path, const AssetGUID& guid)
					{
						if (path.empty())
						{
							if (guid.isValid())
								reportIssue(file, layerObject + " / " + name
									+ ": GUID-only texture cannot be resolved from its path hint.", issues);
							return true;
						}
						std::filesystem::path resolved;
						if (!Serialization::resolveAssetReference(path, file, resolved)) return false;
						appendReference(source, layerObject, {}, name, resolved, {}, root, registry, result);
						return true;
					}))
					return false;
			}
			return true;
		}

		bool readResourceDependencies(const std::filesystem::path& file, const std::filesystem::path& root,
			const bool isModel, AssetRegistry& registry, std::vector<AssetDependency>& result,
			std::vector<AssetDependencyIssue>& issues)
		{
			Serialization::FlatBufferReader reader;
			if (!reader.open(file, Detail::MAX_DOCUMENT_BYTES)) return false;
			flatbuffers::Verifier verifier(reader.data(), reader.size());
			const std::string source = std::string(isModel ? "Model: " : "Material: ")
				+ std::string(String::fromWide(file.lexically_relative(root).c_str()).view());
			if (!isModel)
			{
				if (!reader.hasIdentifier("MATL") || !Serialization::VerifyMaterialFileBuffer(verifier)) return false;
				const auto* saved = Serialization::GetMaterialFile(reader.data());
				if (!saved->header() || !saved->material() || !saved->material()->guid()
					|| (saved->material()->guid()->high() == 0 && saved->material()->guid()->low() == 0)
					|| saved->header()->schema_version() != Serialization::CURRENT_SCHEMA_VERSION
					|| (saved->header()->asset_version() != 4
						&& saved->header()->asset_version() != Serialization::CURRENT_MATERIAL_VERSION))
					return false;
				return appendMaterialTextures(*saved->material(), saved->header()->asset_version() >= 5,
					file, root, source, "Material", registry, result, issues);
			}
			if (!reader.hasIdentifier("MODL") || !Serialization::VerifyModelFileBuffer(verifier)) return false;
			const auto* saved = Serialization::GetModelFile(reader.data());
			if (!saved->header() || !saved->bounds()
				|| saved->header()->schema_version() != Serialization::CURRENT_SCHEMA_VERSION
				|| saved->header()->asset_version() < Serialization::OLDEST_SUPPORTED_MODEL_VERSION
				|| saved->header()->asset_version() > Serialization::CURRENT_MODEL_VERSION)
				return false;
			if (const auto* materials = saved->embedded_materials())
				for (flatbuffers::uoffset_t i = 0; i < materials->size(); ++i)
				{
					const auto* material = materials->Get(i);
					if (!material || !appendMaterialTextures(*material, saved->header()->asset_version() >= 6,
						file, root, source, "Embedded material " + std::to_string(i), registry, result, issues))
						return false;
				}
			if (const auto* slots = saved->material_slots())
				for (const auto* slot : *slots)
				{
					if (!slot || !slot->name()) return false;
					if (!slot->default_material_path() || slot->default_material_path()->size() == 0) continue;
					std::filesystem::path path;
					if (!Serialization::decodeSerializedPath(slot->default_material_path()->string_view(), false, path)
						|| !Serialization::resolveAssetReference(path, file, path)) return false;
					appendReference(source, slot->name()->str(), {}, "Model Material", path, {}, root, registry, result);
				}
			const auto* paths = saved->animation_clip_paths();
			const auto* guids = saved->animation_clip_guids();
			if (paths)
				for (flatbuffers::uoffset_t i = 0; i < paths->size(); ++i)
				{
					const auto* clip = paths->Get(i);
					if (!clip) return false;
					if (clip->size() == 0) continue;
					std::filesystem::path path;
					if (!Serialization::decodeSerializedPath(clip->string_view(), false, path)
						|| !Serialization::resolveAssetReference(path, file, path)) return false;
					AssetGUID guid;
					if (guids && i < guids->size() && guids->Get(i))
					{
						const auto* savedGuid = guids->Get(i);
						const AssetGUID candidate{ savedGuid->high(), savedGuid->low() };
						std::filesystem::path registered;
						if (candidate.isValid() && registry.find(candidate, registered)) guid = candidate;
					}
					appendReference(source, "Animation", {}, "Animation Clip", path, guid, root, registry, result);
				}
			const auto* animations = saved->animations();
			if (guids)
				for (flatbuffers::uoffset_t i = 0; i < guids->size(); ++i)
				{
					const auto* guid = guids->Get(i);
					if (!guid || (guid->high() == 0 && guid->low() == 0)
						|| (animations && i < animations->size()))
						continue;
					const auto* path = paths && i < paths->size() ? paths->Get(i) : nullptr;
					if (!path || path->size() == 0)
					{
						const AssetGUID candidate{ guid->high(), guid->low() };
						std::filesystem::path registered;
						if (registry.find(candidate, registered))
							appendReference(source, "Animation", {}, "Animation Clip", {}, candidate, root, registry, result);
						else
							reportIssue(file, "GUID-only animation clip without embedded animation cannot be resolved.", issues);
					}
				}
			const auto* skeleton = saved->skeleton_asset_guid();
			if (skeleton && (skeleton->high() != 0 || skeleton->low() != 0) && !saved->skeleton())
				reportIssue(file, "GUID-only skeleton without embedded data cannot be resolved from a path.", issues);
			return true;
		}

		bool readStateMachineDependencies(const std::filesystem::path& file, const std::filesystem::path& root,
			AssetRegistry& registry, std::vector<AssetDependency>& result)
		{
			Serialization::FlatBufferReader reader;
			if (!reader.open(file, Detail::MAX_DOCUMENT_BYTES) || !reader.hasIdentifier("SMAS")) return false;
			flatbuffers::Verifier verifier(reader.data(), reader.size());
			if (!Serialization::VerifyStateMachineAssetFileBuffer(verifier)) return false;
			const auto* saved = Serialization::GetStateMachineAssetFile(reader.data());
			if (!saved->header() || !saved->asset() || !saved->asset()->guid()
				|| !saved->asset()->name() || !saved->asset()->states()
				|| saved->header()->schema_version() != Serialization::CURRENT_SCHEMA_VERSION
				|| saved->header()->asset_version() != Serialization::CURRENT_STATE_MACHINE_ASSET_VERSION)
				return false;
			const std::string source = "State Machine: "
				+ std::string(String::fromWide(file.lexically_relative(root).c_str()).view());
			for (const auto* state : *saved->asset()->states())
			{
				if (!state || !state->name()) return false;
				const auto appendActions = [&](const auto* actions)
					{
						if (!actions) return true;
						for (const auto* action : *actions)
						{
							if (!action || action->type() > Serialization::StateMachineActionType_Custom)
								return false;
							if (action->type() != Serialization::StateMachineActionType_PlayAnimationClip)
								continue;
							if (!action->clip_guid() || !action->animation_clip_path()) return false;
							const AssetGUID guid{ action->clip_guid()->high(), action->clip_guid()->low() };
							std::filesystem::path path;
							if (!guid.isValid() || !Serialization::decodeSerializedPath(
								action->animation_clip_path()->string_view(), true, path) || path.empty())
								return false;
							std::filesystem::path registered;
							appendReference(source, state->name()->str(), {}, "State Machine Animation Clip",
								path, registry.find(guid, registered) ? guid : AssetGUID{}, root, registry, result);
						}
						return true;
					};
				if (!appendActions(state->on_enter()) || !appendActions(state->on_exit())) return false;
			}
			return true;
		}
	}

	namespace Detail
	{
		void captureTerrainDependencies(const std::string& source, const std::string& object,
			const ObjectGUID& objectGuid, const TerrainMaterialSettings& material,
			const TerrainVegetationSettings& vegetation, std::vector<AssetDependency>& result)
		{
			for (std::size_t i = 0; i < material.layers.size(); ++i)
			{
				const auto& layer = material.layers[i];
				const std::string label = object + " / Layer " + std::to_string(i);
				appendTerrainReference(source, label, objectGuid, "Terrain Base Color Texture",
					layer.baseColorPath, layer.baseColorTexture, result);
				appendTerrainReference(source, label, objectGuid, "Terrain Normal Texture",
					layer.normalPath, layer.normalTexture, result);
				appendTerrainReference(source, label, objectGuid, "Terrain Metallic-Roughness Texture",
					layer.metallicRoughnessPath, layer.metallicRoughnessTexture, result);
			}
			for (std::size_t i = 0; i < vegetation.layers.size(); ++i)
				appendTerrainReference(source, object + " / Vegetation " + std::to_string(i),
					objectGuid, "Terrain Vegetation Model", vegetation.layers[i].modelPath, {}, result);
		}

		bool appendSerializedDependency(const std::string_view type, const std::uint32_t version,
			const std::span<const std::uint8_t> payload, const std::string& source, const std::string& object,
			const ObjectGUID& objectGuid, const std::filesystem::path& projectRoot, AssetRegistry& registry,
			std::vector<AssetDependency>& result)
		{
			if (type == "UI Image")
			{
				UIImageSettings settings;
				if (!UIImageComponent::decodeSettings(version, payload, settings)) return false;
				appendReference(source, object, objectGuid, "UI Image", settings.path,
					settings.assetGuid, projectRoot, registry, result);
			}
			else if (type == "Audio Source")
			{
				AudioSourceSettings settings;
				if (!AudioSourceComponent::decodeSettings(version, payload, settings)) return false;
				appendReference(source, object, objectGuid, "Audio Source", settings.path,
					settings.assetGuid, projectRoot, registry, result);
			}
			else if (type == "Model Renderer")
			{
				if ((version != 2 && version != Serialization::CURRENT_MODEL_RENDERER_COMPONENT_VERSION)
					|| payload.size() < sizeof(flatbuffers::uoffset_t) + flatbuffers::kFileIdentifierLength
					|| !Serialization::ModelRendererComponentPayloadBufferHasIdentifier(payload.data()))
					return false;
				flatbuffers::Verifier verifier(payload.data(), payload.size());
				if (!Serialization::VerifyModelRendererComponentPayloadBuffer(verifier)) return false;
				const auto* model = Serialization::GetModelRendererComponentPayload(payload.data());
				if (!model || !model->model_path()) return false;
				std::filesystem::path path;
				if (!Serialization::decodeSerializedPath(model->model_path()->string_view(), version >= 3, path))
					return false;
				AssetGUID guid;
				if (version >= 3 && model->model_asset_guid())
				{
					guid = { model->model_asset_guid()->high(), model->model_asset_guid()->low() };
					if (!guid.isValid()) return false;
				}
				appendReference(source, object, objectGuid, "Model Renderer", path, guid, projectRoot, registry, result);
				if (const auto* defaults = model->default_material_paths())
				{
					for (const auto* savedPath : *defaults)
					{
						if (!savedPath || !Serialization::decodeSerializedPath(savedPath->string_view(), version >= 3, path))
							return false;
						appendReference(source, object, objectGuid, "Model Material", path, {}, projectRoot, registry, result);
					}
				}
				if (const auto* overrides = model->material_overrides())
				{
					for (const auto* entry : *overrides)
					{
						if (!entry || !entry->slot_name() || !entry->material_guid()) return false;
						path.clear();
						if (entry->material_path()
							&& !Serialization::decodeSerializedPath(entry->material_path()->string_view(), version >= 3, path))
							return false;
						AssetGUID materialGuid;
						if (version >= 3 && entry->managed())
						{
							materialGuid = { entry->material_guid()->high(), entry->material_guid()->low() };
							if (!materialGuid.isValid()) return false;
						}
						appendReference(source, object, objectGuid, "Model Material Override", path, materialGuid,
							projectRoot, registry, result);
					}
				}
			}
			else if (type == "State Machine")
			{
				if (version != Serialization::CURRENT_STATE_MACHINE_COMPONENT_VERSION
					|| payload.size() < sizeof(flatbuffers::uoffset_t) + flatbuffers::kFileIdentifierLength
					|| !Serialization::StateMachineComponentPayloadBufferHasIdentifier(payload.data()))
					return false;
				flatbuffers::Verifier verifier(payload.data(), payload.size());
				if (!Serialization::VerifyStateMachineComponentPayloadBuffer(verifier)) return false;
				const auto* saved = Serialization::GetStateMachineComponentPayload(payload.data());
				if (!saved->asset_guid() || !saved->asset_path()) return false;
				const AssetGUID guid{ saved->asset_guid()->high(), saved->asset_guid()->low() };
				std::filesystem::path path;
				if (!Serialization::decodeSerializedPath(saved->asset_path()->string_view(), true, path)
					|| guid.isValid() != !path.empty() || (!guid.isValid() && saved->starting_state() != 0))
					return false;
				appendReference(source, object, objectGuid, "State Machine", path, {}, projectRoot, registry, result);
			}
			else if (type == "Animator")
			{
				const bool hasControllerFields = version == Serialization::CURRENT_ANIMATOR_COMPONENT_VERSION;
				if ((!hasControllerFields && version != Serialization::CURRENT_ANIMATOR_COMPONENT_VERSION - 1)
					|| payload.size() < sizeof(flatbuffers::uoffset_t) + flatbuffers::kFileIdentifierLength
					|| !Serialization::AnimatorComponentPayloadBufferHasIdentifier(payload.data()))
					return false;
				flatbuffers::Verifier verifier(payload.data(), payload.size());
				if (!Serialization::VerifyAnimatorComponentPayloadBuffer(verifier)) return false;
				const auto* saved = Serialization::GetAnimatorComponentPayload(payload.data());
				if (!saved || !saved->skeleton_guid() || !saved->clip_guid()
					|| !saved->skeleton_path() || !saved->clip_path()
					|| (hasControllerFields && !saved->controller_path()))
					return false;
				const AssetGUID skeletonGuid{ saved->skeleton_guid()->high(), saved->skeleton_guid()->low() };
				const AssetGUID clipGuid{ saved->clip_guid()->high(), saved->clip_guid()->low() };
				const AssetGUID controllerGuid = hasControllerFields && saved->controller_guid()
					? AssetGUID{ saved->controller_guid()->high(), saved->controller_guid()->low() } : AssetGUID{};
				std::filesystem::path skeletonPath;
				std::filesystem::path clipPath;
				std::filesystem::path controllerPath;
				if (!Serialization::decodeSerializedPath(saved->skeleton_path()->string_view(), true, skeletonPath)
					|| !Serialization::decodeSerializedPath(saved->clip_path()->string_view(), true, clipPath)
					|| (hasControllerFields
						&& !Serialization::decodeSerializedPath(saved->controller_path()->string_view(), true, controllerPath))
					|| (controllerGuid.isValid() && (clipGuid.isValid() || controllerPath.empty()))
					|| (!controllerGuid.isValid() && !controllerPath.empty()))
					return false;
				if (!skeletonPath.empty())
					appendReference(source, object, objectGuid, "Animator Skeleton", skeletonPath, skeletonGuid,
						projectRoot, registry, result);
				if (!clipPath.empty())
				{
					if (!clipGuid.isValid()) return false;
					appendReference(source, object, objectGuid, "Animator Clip", clipPath, clipGuid,
						projectRoot, registry, result);
				}
				if (controllerGuid.isValid())
					appendReference(source, object, objectGuid, "Animator Controller", controllerPath,
						controllerGuid, projectRoot, registry, result);

				const auto* controllerClips = hasControllerFields ? saved->controller_clips() : nullptr;
				if (controllerGuid.isValid() && controllerClips == nullptr) return false;
				std::unordered_set<AssetGUID, ObjectGUIDHash> clipGuids;
				if (controllerClips)
					for (const auto* reference : *controllerClips)
					{
						if (!reference || !reference->guid()) return false;
						const AssetGUID guid{ reference->guid()->high(), reference->guid()->low() };
						if (!guid.isValid()) return false;
						std::filesystem::path path;
						if (reference->path()
							&& !Serialization::decodeSerializedPath(reference->path()->string_view(), true, path))
							return false;
						if (!path.empty() && clipGuids.emplace(guid).second)
							appendReference(source, object, objectGuid, "Animator Controller Clip", path, guid,
								projectRoot, registry, result);
					}

				if (const auto* configurations = saved->clips())
					for (const auto* configuration : *configurations)
					{
						if (!configuration || !configuration->guid() || !configuration->path())
							return false;
						const AssetGUID guid{ configuration->guid()->high(), configuration->guid()->low() };
						if (!guid.isValid()) return false;
						std::filesystem::path path;
						if (!Serialization::decodeSerializedPath(configuration->path()->string_view(), true, path))
							return false;
						if (!path.empty())
							appendReference(source, object, objectGuid, "Animator Clip Configuration", path, guid,
								projectRoot, registry, result);
					}
			}
			else if (type == "Terrain")
			{
				if (version != Serialization::CURRENT_TERRAIN_COMPONENT_VERSION
					|| payload.size() < sizeof(flatbuffers::uoffset_t) + flatbuffers::kFileIdentifierLength
					|| !Serialization::TerrainComponentPayloadBufferHasIdentifier(payload.data()))
					return false;
				flatbuffers::Verifier verifier(payload.data(), payload.size());
				if (!Serialization::VerifyTerrainComponentPayloadBuffer(verifier)) return false;
				const auto* saved = Serialization::GetTerrainComponentPayload(payload.data());
				if (!saved->material_settings() || !saved->vegetation_settings()
					|| !saved->vegetation_settings()->layers()
					|| saved->vegetation_settings()->layers()->size() != TERRAIN_VEGETATION_LAYERS)
					return false;
				const auto first = result.size();
				if (!forEachTerrainTexture(*saved->material_settings(), object,
					[&](const std::string& layerObject, const char* name,
						const std::filesystem::path& path, const AssetGUID& guid)
					{
						appendTerrainReference(source, layerObject, objectGuid, name, path, guid, result);
						return true;
					}))
					return false;
				flatbuffers::uoffset_t index = 0;
				for (const auto* layer : *saved->vegetation_settings()->layers())
				{
					if (!layer) return false;
					std::filesystem::path path;
					if (layer->model_path() && !Serialization::decodeSerializedPath(
						layer->model_path()->string_view(), false, path)) return false;
					appendTerrainReference(source, object + " / Vegetation " + std::to_string(index++),
						objectGuid, "Terrain Vegetation Model", path, {}, result);
				}
				for (std::size_t i = first; i < result.size(); ++i)
					resolveReference(result[i], projectRoot, registry);
			}
			return true;
		}
	}

	void captureSceneDependencies(const Scene& scene, std::vector<AssetDependency>& result)
	{
		for (const auto& object : scene.getGameObjects())
		{
			if (const auto* image = object->getComponent<UIImageComponent>())
			{
				const auto& settings = image->settings();
				if (!settings.path.empty() || settings.assetGuid.isValid())
					result.push_back({ "Open Scene: " + scene.getName(), object->getName(), object->getGUID(),
						"UI Image", settings.path, settings.assetGuid });
			}
			if (const auto* audio = object->getComponent<AudioSourceComponent>())
			{
				const auto& settings = audio->settings();
				if (!settings.path.empty() || settings.assetGuid.isValid())
					result.push_back({ "Open Scene: " + scene.getName(), object->getName(), object->getGUID(),
						"Audio Source", settings.path, settings.assetGuid });
			}
			if (const auto* renderer = object->getComponent<ModelRendererComponent>())
			{
				const auto modelPath = ModelManager::instance().getPath(renderer->getModel());
				if (!modelPath.empty() || renderer->getModelAssetGuid().isValid())
					result.push_back({ "Open Scene: " + scene.getName(), object->getName(), object->getGUID(),
						"Model Renderer", modelPath, renderer->getModelAssetGuid() });
				const auto model = ModelManager::instance().get(renderer->getModel());
				if (model)
					for (const auto& slot : model->materialSlots)
						if (!slot.defaultMaterialPath.empty())
							result.push_back({ "Open Scene: " + scene.getName(), object->getName(), object->getGUID(),
								"Model Material", slot.defaultMaterialPath, {} });
				const auto overrides = renderer->getMaterialOverrides();
				for (std::size_t index = 0; index < overrides.size(); ++index)
				{
					const auto material = MaterialManager::instance().get(overrides[index]);
					const AssetGUID guid = renderer->getManagedMaterialOverrideGuid(index);
					if (!material && !guid.isValid()) continue;
					const auto path = material ? MaterialManager::instance().getPath(overrides[index]) : std::filesystem::path{};
					if (!path.empty() || guid.isValid())
						result.push_back({ "Open Scene: " + scene.getName(), object->getName(), object->getGUID(),
							"Model Material Override", path, guid });
				}
			}
			if (const auto* stateMachine = object->getComponent<StateMachineComponent>())
			{
				const auto path = StateMachineAssetManager::instance().getPath(stateMachine->getStateMachine());
				if (!path.empty())
					result.push_back({ "Open Scene: " + scene.getName(), object->getName(), object->getGUID(),
						"State Machine", path, {} });
			}
			if (const auto* terrain = object->getComponent<TerrainComponent>())
				Detail::captureTerrainDependencies("Open Scene: " + scene.getName(), object->getName(),
					object->getGUID(), terrain->getMaterialSettings(), terrain->getVegetationSettings(), result);
		}
	}

	namespace
	{
		void appendFileDependencies(const std::filesystem::path& root, const std::filesystem::path& openScenePath,
			const std::vector<std::filesystem::path>& files, AssetRegistry& registry,
			std::vector<AssetDependency>& result, std::vector<AssetDependencyIssue>& issues)
		{
			std::error_code error;
			std::filesystem::path openPath;
			if (!openScenePath.empty())
			{
				openPath = std::filesystem::weakly_canonical(
					openScenePath.is_absolute() ? openScenePath : root / openScenePath, error);
				if (error)
				{
					reportIssue(openScenePath, "Cannot resolve open scene path: " + error.message(), issues);
					openPath.clear();
					error.clear();
				}
			}

			for (const auto& file : files)
			{
				const bool isScene = _wcsicmp(file.extension().c_str(), L".scene") == 0;
				if (!isScene && _wcsicmp(file.extension().c_str(), L".prefab") != 0) continue;
				if (isScene && !openPath.empty())
				{
					const auto canonicalFile = std::filesystem::weakly_canonical(file, error);
					if (error)
					{
						reportIssue(file, "Cannot resolve scene path: " + error.message(), issues);
						error.clear();
					}
					else if (_wcsicmp(canonicalFile.c_str(), openPath.c_str()) == 0)
					{
						const bool same = std::filesystem::equivalent(canonicalFile, openPath, error);
						if (error)
						{
							reportIssue(file, "Cannot compare open scene path: " + error.message(), issues);
							error.clear();
						}
						else if (same)
							continue;
					}
				}
				const auto size = std::filesystem::file_size(file, error);
				if (error || size > Detail::MAX_DOCUMENT_BYTES)
				{
					reportIssue(file, error ? "Cannot inspect file: " + error.message()
						: "File exceeds the 256 MiB scan limit.", issues);
					continue;
				}
				std::vector<AssetDependency> entries;
				const bool success = isScene ? readSceneDependencies(file, root, registry, entries)
					: Detail::readPrefabDependencies(file, root, registry, entries);
				if (!success)
				{
					reportIssue(file, "Invalid, unsupported, or unreadable Scene/Prefab or component payload.", issues);
					continue;
				}
				result.insert(result.end(), std::make_move_iterator(entries.begin()), std::make_move_iterator(entries.end()));
			}
		}

		void appendResourceFileDependencies(const std::filesystem::path& root,
			const std::vector<std::filesystem::path>& files, AssetRegistry& registry,
			std::vector<AssetDependency>& result, std::vector<AssetDependencyIssue>& issues)
		{
			for (const auto& file : files)
			{
				if (isPendingAssetBundle(root, file))
				{
					if (sameComponent(file.filename(), L".asset-import-pending"))
						reportIssue(file, sameComponent(file.parent_path().parent_path().filename(), L"ModelBundles")
							? "Model bundle import is incomplete; retry the original import or inspect retained files."
							: "Material bundle import is incomplete; retry the original import.", issues);
					continue;
				}
				if (isKnownTemporary(file.lexically_relative(root))) continue;
				const auto extension = file.extension().wstring();
				const bool model = _wcsicmp(extension.c_str(), L".model") == 0 || _wcsicmp(extension.c_str(), L".mdl") == 0;
				const bool material = _wcsicmp(extension.c_str(), L".material") == 0 || _wcsicmp(extension.c_str(), L".mat") == 0;
				const bool stateMachine = _wcsicmp(extension.c_str(), L".statemachine") == 0;
				if (!model && !material && !stateMachine) continue;
				std::vector<AssetDependency> entries;
				const bool success = stateMachine ? readStateMachineDependencies(file, root, registry, entries)
					: readResourceDependencies(file, root, model, registry, entries, issues);
				if (!success)
				{
					reportIssue(file, stateMachine
						? "Invalid, unsupported, oversized, or unreadable State Machine dependency data."
						: "Invalid, unsupported, oversized, or unreadable Model/Material dependency data.", issues);
					continue;
				}
				result.insert(result.end(), std::make_move_iterator(entries.begin()), std::make_move_iterator(entries.end()));
			}
		}
	}

	AssetDependencySnapshot scanAssetDependencies(const std::filesystem::path& projectRoot,
		const std::filesystem::path& openScenePath, std::vector<AssetDependency> captured)
	{
		AssetDependencySnapshot snapshot;
		AssetRegistry registry(projectRoot);
		if (!registry.validate())
			reportIssue(projectRoot / L"Assets" / L"AssetRegistry.assetdb",
				"Asset registry is invalid or unreadable.", snapshot.issues);
		for (auto& reference : captured)
		{
			const auto fallback = reference.path;
			resolveReference(reference, projectRoot, registry);
			if (reference.status == AssetDependencyStatus::MissingGuid) reference.path = fallback;
		}
		snapshot.entries = std::move(captured);
		std::error_code error;
		const auto root = std::filesystem::absolute(projectRoot, error).lexically_normal();
		if (error)
			reportIssue(projectRoot, "Cannot resolve project root: " + error.message(), snapshot.issues);
		else
		{
			std::vector<std::filesystem::path> files;
			if (collectAssetFiles(root, files, snapshot.issues))
			{
				appendDynamicAssetDependencies(root, files, registry, snapshot.entries, snapshot.issues);
				appendFileDependencies(root, openScenePath, files, registry, snapshot.entries, snapshot.issues);
				appendResourceFileDependencies(root, files, registry, snapshot.entries, snapshot.issues);
			}
		}
		return snapshot;
	}

	AssetDistributionInventory collectAssetDistributionInventory(const std::filesystem::path& projectRoot)
	{
		AssetDistributionInventory inventory;
		std::error_code error;
		const auto root = std::filesystem::absolute(projectRoot, error).lexically_normal();
		if (error)
		{
			reportIssue(projectRoot, "Cannot resolve project root: " + error.message(), inventory.issues);
			return inventory;
		}
		std::vector<std::filesystem::path> files;
		if (!collectAssetFiles(root, files, inventory.issues)) return inventory;
		std::vector<std::filesystem::path> candidates;
		for (const auto& file : files)
		{
			const auto relative = file.lexically_relative(root);
			if (isPendingAssetBundle(root, file))
			{
				inventory.temporary.push_back(relative);
				if (sameComponent(file.filename(), L".asset-import-pending"))
					reportIssue(file, sameComponent(file.parent_path().parent_path().filename(), L"ModelBundles")
						? "Model bundle import is incomplete; retry the original import or inspect retained files."
						: "Material bundle import is incomplete; retry the original import.", inventory.issues);
			}
			else if (isKnownTemporary(relative)) inventory.temporary.push_back(relative);
			else
			{
				inventory.candidates.push_back(relative);
				candidates.push_back(file);
			}
		}

		AssetRegistry registry(root);
		if (!registry.validate())
			reportIssue(root / L"Assets" / L"AssetRegistry.assetdb", "Asset registry is invalid or unreadable.", inventory.issues);
		std::vector<AssetDependency> references;
		appendDynamicAssetDependencies(root, files, registry, references, inventory.issues);
		appendFileDependencies(root, {}, candidates, registry, references, inventory.issues);
		appendResourceFileDependencies(root, candidates, registry, references, inventory.issues);
		const auto assets = std::filesystem::canonical(root / L"Assets", error);
		if (error)
		{
			reportIssue(root / L"Assets", "Cannot resolve Assets: " + error.message(), inventory.issues);
			return inventory;
		}
		for (const auto& reference : references)
		{
			if (reference.status != AssetDependencyStatus::Available)
			{
				reportIssue(reference.path, reference.scene + " / " + reference.object + " (" + reference.component
					+ (reference.status == AssetDependencyStatus::Unresolved
						? "): GUID-only reference cannot be verified without a path."
						: "): missing asset ID, registry, or file."), inventory.issues);
				continue;
			}
			const auto path = reference.path.is_absolute() ? reference.path : root / reference.path;
			const auto resolved = std::filesystem::canonical(path, error);
			if (error)
			{
				reportIssue(path, "Cannot resolve referenced file: " + error.message(), inventory.issues);
				error.clear();
				continue;
			}
			const auto relative = resolved.lexically_relative(assets);
			if (relative.empty() || *relative.begin() == L"..")
				reportIssue(path, reference.scene + " / " + reference.object + " (" + reference.component
					+ "): reference is outside Assets.", inventory.issues);
			else if (isKnownTemporary(std::filesystem::path(L"Assets") / relative))
				reportIssue(path, reference.scene + " / " + reference.object + " (" + reference.component
					+ "): reference points to a temporary file.", inventory.issues);
			else if (isPendingAssetBundle(root, resolved))
				reportIssue(path, reference.scene + " / " + reference.object + " (" + reference.component
					+ "): reference points to an incomplete asset bundle.", inventory.issues);
		}
		return inventory;
	}
}
