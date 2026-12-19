#include "Pch.h"
#include "Assets\ManagedAssetImport.h"
#include "Assets\AssetImport.h"
#include "Assets\AssetRegistry.h"
#include "Assets\Animation\AnimationAssetBuilder.h"
#include "Assets\Animation\AnimationAssetManager.h"
#include "Assets\Animation\Serialization\AnimationClipSerializer.h"
#include "Assets\Animation\Serialization\SkeletonSerializer.h"
#include "Assets\Material\MaterialManager.h"
#include "Assets\Material\Serialization\MaterialSerializer.h"
#include "Assets\Material\Serialization\TextureReferencePaths.h"
#include "Assets\Model\Serialization\ModelSerializer.h"
#include "Core\Containers\String.h"
#include "Core\Logging\Logger.h"
#include "Core\Serialization\FlatBufferReader.h"
#include "Core\Serialization\FlatBufferWriter.h"
#include "Core\Serialization\SerializationVersions.h"
#include "Generated\FlatBuffers\AssetSource_generated.h"
#include "Generated\FlatBuffers\Material_generated.h"
#include "Generated\FlatBuffers\Model_generated.h"
#include "Graphics\Texture\Texture.h"
#include "Graphics\Texture\TextureManager.h"
#include <unordered_set>

namespace Engine
{
	namespace
	{
		bool hasExtension(const std::filesystem::path& path, const wchar_t* first, const wchar_t* second);
		bool noOwnedGuidConflicts(const std::unordered_set<AssetGUID, ObjectGUIDHash>& guids,
			const std::filesystem::path& imported, const std::filesystem::path& owner = {},
			const ModelResource* animationOwner = nullptr);

		bool isInsideAssets(const std::filesystem::path& path)
		{
			std::error_code error;
			const auto assets = std::filesystem::canonical(L"Assets", error);
			if (error) return false;
			const auto source = std::filesystem::canonical(path, error);
			if (error) return false;
			const auto relative = source.lexically_relative(assets);
			return !relative.empty() && *relative.begin() != L"..";
		}

		bool canImportTexture(const AssetGUID& guid, const std::filesystem::path& path,
			const bool allowManagedTextures)
		{
			if (!guid.isValid() && path.empty()) return true;
			std::filesystem::path registered;
			std::error_code error;
			if (!allowManagedTextures || !guid.isValid() || path.empty()
				|| !AssetRegistry::instance().find(guid, registered)
				|| !std::filesystem::equivalent(path, registered, error) || error
				|| !Texture::validateFile(path)
				|| !TextureManager::instance().registerAssetPath(guid, registered))
			{
				LOG_ERROR("[ManagedAssetImport] Texture dependency is missing, invalid, unregistered, or conflicts with a loaded texture.");
				return false;
			}
			return true;
		}

		bool noBundleGuidConflicts(const std::unordered_set<AssetGUID, ObjectGUIDHash>& guids,
			const std::filesystem::path& imported, const std::filesystem::path& excludedDirectory = {})
		{
			const auto matches = [&guids](const Serialization::AssetGuid* guid)
				{
					return guid && guids.contains(AssetGUID{ guid->high(), guid->low() });
				};
			const auto materialMatches = [&matches](const Serialization::MaterialAssetData* material)
				{
					if (!material) return false;
					if (matches(material->guid())) return true;
					if (const auto* textures = material->textures())
						if (matches(textures->base_color()) || matches(textures->normal())
							|| matches(textures->metallic_roughness()) || matches(textures->ambient_occlusion())
							|| matches(textures->emissive()))
							return true;
					if (const auto* terrain = material->terrain())
						if (const auto* layers = terrain->layers())
							for (const auto* layer : *layers)
								if (layer && (matches(layer->base_color_texture()) || matches(layer->normal_texture())
									|| matches(layer->metallic_roughness_texture())))
									return true;
					return false;
				};
			const DWORD attributes = GetFileAttributesW(L"Assets");
			if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
			{
				LOG_ERROR("[ManagedAssetImport] Cannot safely scan the Assets directory.");
				return false;
			}
			std::error_code error;
			std::filesystem::recursive_directory_iterator it(L"Assets", error), end;
			if (error)
			{
				LOG_ERROR("[ManagedAssetImport] Cannot scan GUIDs: {}", error.message());
				return false;
			}
			for (; it != end; it.increment(error))
			{
				if (error) break;
				const auto& path = it->path();
				const DWORD entryAttributes = GetFileAttributesW(path.c_str());
				if (entryAttributes == INVALID_FILE_ATTRIBUTES || (entryAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot safely inspect a linked or unreadable asset.");
					return false;
				}
				if ((entryAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
				{
					if (!excludedDirectory.empty())
					{
						const auto absolute = std::filesystem::absolute(path, error).lexically_normal();
						if (error) break;
						if (_wcsicmp(absolute.c_str(), excludedDirectory.c_str()) == 0)
							it.disable_recursion_pending();
					}
					continue;
				}
				const bool material = hasExtension(path, L".mat", L".material");
				const bool model = hasExtension(path, L".model", L".mdl");
				const bool clip = hasExtension(path, L".anim", L".anim");
				const bool skeleton = hasExtension(path, L".skel", L".skeleton");
				if (!material && !model && !clip && !skeleton) continue;
				if (std::filesystem::equivalent(path, imported, error)) continue;
				if (error) break;
				if (clip)
				{
					AnimationClipAsset asset;
					if (!Serialization::AnimationClipSerializer{}.load(path, asset) || guids.contains(asset.guid))
					{
						LOG_ERROR("[ManagedAssetImport] Cannot inspect animation clip or its GUID conflicts.");
						return false;
					}
					continue;
				}
				if (skeleton)
				{
					SkeletonAsset asset;
					if (!Serialization::SkeletonSerializer{}.load(path, asset) || guids.contains(asset.guid))
					{
						LOG_ERROR("[ManagedAssetImport] Cannot inspect skeleton or its GUID conflicts.");
						return false;
					}
					continue;
				}
				Serialization::FlatBufferReader reader;
				if (!reader.open(path))
				{
					LOG_ERROR("[ManagedAssetImport] Cannot read asset for GUID inspection.");
					return false;
				}
				flatbuffers::Verifier verifier(reader.data(), reader.size());
				bool conflict = false;
				if (material)
				{
					if (!reader.hasIdentifier("MATL") || !Serialization::VerifyMaterialFileBuffer(verifier))
					{
						LOG_ERROR("[ManagedAssetImport] Cannot inspect material for GUID conflicts.");
						return false;
					}
					const auto* file = Serialization::GetMaterialFile(reader.data());
					if (!file->header() || !file->material()
						|| file->header()->schema_version() != Serialization::CURRENT_SCHEMA_VERSION
						|| (file->header()->asset_version() != 4
							&& file->header()->asset_version() != Serialization::CURRENT_MATERIAL_VERSION))
					{
						LOG_ERROR("[ManagedAssetImport] Unsupported material during GUID inspection.");
						return false;
					}
					conflict = materialMatches(file->material());
				}
				else
				{
					if (!reader.hasIdentifier("MODL") || !Serialization::VerifyModelFileBuffer(verifier))
					{
						LOG_ERROR("[ManagedAssetImport] Cannot inspect model for GUID conflicts.");
						return false;
					}
					const auto* file = Serialization::GetModelFile(reader.data());
					if (!file->header() || file->header()->schema_version() != Serialization::CURRENT_SCHEMA_VERSION
						|| file->header()->asset_version() < Serialization::OLDEST_SUPPORTED_MODEL_VERSION
						|| file->header()->asset_version() > Serialization::CURRENT_MODEL_VERSION)
					{
						LOG_ERROR("[ManagedAssetImport] Unsupported model during GUID inspection.");
						return false;
					}
					conflict = matches(file->skeleton_asset_guid());
					if (const auto* clips = file->animation_clip_guids())
						for (const auto* guid : *clips) conflict = conflict || matches(guid);
					if (const auto* slots = file->material_slots())
						for (const auto* slot : *slots)
							if (slot) conflict = conflict || matches(slot->default_material_guid());
					if (const auto* materials = file->embedded_materials())
						for (const auto* embedded : *materials) conflict = conflict || materialMatches(embedded);
				}
				if (conflict)
				{
					LOG_ERROR("[ManagedAssetImport] Imported GUID conflicts with an existing asset.");
					return false;
				}
			}
			if (error)
			{
				LOG_ERROR("[ManagedAssetImport] Cannot finish GUID inspection: {}", error.message());
				return false;
			}
			return true;
		}

		bool canImportMaterial(const MaterialAsset& material, const bool allowManagedTextures)
		{
			if (material.shaderGuid.isValid()) return false;
			constexpr std::array guidMembers = {
				&MaterialTextureReferences::baseColor, &MaterialTextureReferences::normal,
				&MaterialTextureReferences::metallicRoughness, &MaterialTextureReferences::ambientOcclusion,
				&MaterialTextureReferences::emissive,
			};
			for (std::size_t i = 0; i < guidMembers.size(); ++i)
			{
				if (!canImportTexture(material.textures.*guidMembers[i],
					material.textures.*Serialization::MATERIAL_TEXTURE_PATH_MEMBERS[i], allowManagedTextures))
					return false;
			}
			if (material.terrain)
				for (const auto& layer : material.terrain->layers)
					if (!canImportTexture(layer.baseColorTexture, layer.baseColorPath, allowManagedTextures)
						|| !canImportTexture(layer.normalTexture, layer.normalPath, allowManagedTextures)
						|| !canImportTexture(layer.metallicRoughnessTexture, layer.metallicRoughnessPath, allowManagedTextures))
						return false;
			return true;
		}

		bool sameMaterial(const MaterialAsset& a, const MaterialAsset& b)
		{
			const auto& ar = a.renderState;
			const auto& br = b.renderState;
			const auto& at = a.textures;
			const auto& bt = b.textures;
			return a.guid == b.guid && a.name == b.name && a.shaderGuid == b.shaderGuid
				&& ar.surfaceType == br.surfaceType && ar.cullMode == br.cullMode
				&& ar.depthTest == br.depthTest && ar.blendMode == br.blendMode
				&& ar.depthWrite == br.depthWrite && ar.renderQueueOffset == br.renderQueueOffset
				&& a.baseColor == b.baseColor && a.metallic == b.metallic && a.roughness == b.roughness
				&& a.specular == b.specular && a.emissiveColor == b.emissiveColor
				&& a.emissiveIntensity == b.emissiveIntensity && a.normalScale == b.normalScale
				&& a.occlusionStrength == b.occlusionStrength && a.alphaCutoff == b.alphaCutoff
				&& a.shaderKeywords == b.shaderKeywords && a.terrain == b.terrain
				&& at.baseColor == bt.baseColor && at.normal == bt.normal
				&& at.metallicRoughness == bt.metallicRoughness
				&& at.ambientOcclusion == bt.ambientOcclusion && at.emissive == bt.emissive
				&& at.baseColorPath == bt.baseColorPath && at.normalPath == bt.normalPath
				&& at.metallicRoughnessPath == bt.metallicRoughnessPath
				&& at.ambientOcclusionPath == bt.ambientOcclusionPath && at.emissivePath == bt.emissivePath;
		}

		bool canImportAnimations(const ModelResource& model)
		{
			if (!model.skeleton)
			{
				if (model.animations.empty() && !model.skeletonAssetGuid.isValid()
					&& model.animationClipGuids.empty() && model.animationClipPaths.empty()) return true;
				LOG_ERROR("[ManagedAssetImport] Embedded animations require an embedded skeleton.");
				return false;
			}
			const bool externalClips = !model.animationClipGuids.empty() || !model.animationClipPaths.empty();
			if ((externalClips && (!isInsideAssets(model.sourcePath) || !model.skeletonAssetGuid.isValid()
				|| model.animationClipGuids.size() != model.animationClipPaths.size()
				|| model.animations.size() > model.animationClipPaths.size()))
				|| (!externalClips && model.skeletonAssetGuid.isValid()))
			{
				LOG_ERROR("[ManagedAssetImport] Unsupported skeleton or animation clip references.");
				return false;
			}

			AnimationAssetBuilder builder;
			SkeletonAsset skeleton;
			try
			{
				if (!builder.buildSkeleton(*model.skeleton, model.sourcePath, skeleton))
				{
					LOG_ERROR("[ManagedAssetImport] Embedded skeleton cannot be built.");
					return false;
				}
			}
			catch (const std::system_error& error)
			{
				LOG_ERROR("[ManagedAssetImport] Cannot convert skeleton source path: {}", error.what());
				return false;
			}
			if (externalClips) skeleton.guid = model.skeletonAssetGuid;
			const auto& manager = AnimationAssetManager::instance();
			std::filesystem::path registeredSkeleton;
			if (manager.findSkeletonByGuid(skeleton.guid).isValid()
				|| (externalClips && AssetRegistry::instance().find(skeleton.guid, registeredSkeleton)))
			{
				LOG_ERROR("[ManagedAssetImport] Embedded skeleton GUID conflicts with a loaded skeleton.");
				return false;
			}
			std::unordered_set<AssetGUID, ObjectGUIDHash> clipGuids;
			if (externalClips)
			{
				for (std::size_t i = 0; i < model.animationClipGuids.size(); ++i)
				{
					const auto& guid = model.animationClipGuids[i];
					const auto& path = model.animationClipPaths[i];
					std::filesystem::path registered;
					AnimationClipAsset clip;
					if (!guid.isValid() || path.empty() || !clipGuids.insert(guid).second
						|| manager.findClipByGuid(guid).isValid()
						|| !AssetRegistry::instance().find(guid, registered)
						|| !Serialization::AnimationClipSerializer{}.load(registered, clip)
						|| clip.guid != guid || clip.skeletonGuid != skeleton.guid
						|| clip.skeletonSignature != skeleton.signature
						|| clip.animation.num_tracks() != skeleton.skeleton.num_joints())
					{
						LOG_ERROR("[ManagedAssetImport] External animation clip is invalid, unregistered, or conflicts with a loaded clip.");
						return false;
					}
				}
				return true;
			}
			for (const AnimationResource& animation : model.animations)
			{
				AnimationClipAsset clip;
				try
				{
					if (!builder.buildClip(animation, skeleton, model.sourcePath, clip)
						|| !clipGuids.insert(clip.guid).second || manager.findClipByGuid(clip.guid).isValid())
					{
						LOG_ERROR("[ManagedAssetImport] Embedded animation is invalid or its GUID conflicts.");
						return false;
					}
				}
				catch (const std::system_error& error)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot convert animation source path: {}", error.what());
					return false;
				}
			}
			return true;
		}

		bool canImportModel(const ModelResource& model, const bool allowManagedTextures)
		{
			if (!canImportAnimations(model) || model.materialSlots.size() != model.embeddedMaterials.size())
				return false;
			std::unordered_set<AssetGUID, ObjectGUIDHash> guids;
			for (std::size_t i = 0; i < model.materialSlots.size(); ++i)
			{
				const auto& slot = model.materialSlots[i];
				const auto& material = model.embeddedMaterials[i];
				if (!slot.defaultMaterialPath.empty())
				{
					std::filesystem::path registered;
					std::error_code error;
					MaterialAsset referenced;
					if (!allowManagedTextures || !slot.defaultMaterialGuid.isValid()
						|| !AssetRegistry::instance().find(slot.defaultMaterialGuid, registered)
						|| !std::filesystem::equivalent(slot.defaultMaterialPath, registered, error) || error
						|| !Serialization::MaterialSerializer{}.load(registered, referenced)
						|| referenced.guid != slot.defaultMaterialGuid || !canImportMaterial(referenced, true)
						|| (material.guid.isValid() && !sameMaterial(material, referenced))
						|| !noOwnedGuidConflicts({ referenced.guid }, registered, model.sourcePath))
					{
						LOG_ERROR("[ManagedAssetImport] Model material dependency is missing, invalid, or unregistered.");
						return false;
					}
					const auto loaded = MaterialManager::instance().findByGuid(slot.defaultMaterialGuid);
					if (loaded.isValid())
					{
						const auto loadedPath = MaterialManager::instance().getPath(loaded);
						const auto loadedMaterial = MaterialManager::instance().get(loaded);
						error.clear();
						if (loadedPath.empty() || !std::filesystem::equivalent(loadedPath, registered, error) || error
							|| !loadedMaterial || !sameMaterial(*loadedMaterial, referenced))
						{
							LOG_ERROR("[ManagedAssetImport] Model material dependency conflicts with a loaded material.");
							return false;
						}
					}
					continue;
				}
				if (!material.guid.isValid()
					|| slot.defaultMaterialGuid != material.guid || !canImportMaterial(material, allowManagedTextures)
					|| !guids.insert(material.guid).second
					|| MaterialManager::instance().findByGuid(material.guid).isValid())
					return false;
				std::filesystem::path registered;
				if (AssetRegistry::instance().find(material.guid, registered))
					return false;
			}
			return true;
		}

		bool hasExtension(const std::filesystem::path& path, const wchar_t* first, const wchar_t* second)
		{
			const auto extension = path.extension().wstring();
			return _wcsicmp(extension.c_str(), first) == 0 || _wcsicmp(extension.c_str(), second) == 0;
		}

		bool hasTerrainTextureReferences(const Serialization::MaterialAssetData* material)
		{
			if (!material || !material->terrain() || !material->terrain()->layers()) return false;
			const auto hasGuid = [](const Serialization::AssetGuid* guid)
				{ return guid && (guid->high() != 0 || guid->low() != 0); };
			const auto hasPath = [](const flatbuffers::String* path)
				{ return path && path->size() != 0; };
			for (const auto* layer : *material->terrain()->layers())
				if (layer && (hasGuid(layer->base_color_texture()) || hasGuid(layer->normal_texture())
					|| hasGuid(layer->metallic_roughness_texture()) || hasPath(layer->base_color_path())
					|| hasPath(layer->normal_path()) || hasPath(layer->metallic_roughness_path())))
					return true;
			return false;
		}

		bool canInspectExternalTerrain(const std::filesystem::path& path, const bool model)
		{
			Serialization::FlatBufferReader reader;
			if (!reader.open(path) || !reader.hasIdentifier(model ? "MODL" : "MATL")) return false;
			flatbuffers::Verifier verifier(reader.data(), reader.size());
			bool unsupported = false;
			if (model)
			{
				if (!Serialization::VerifyModelFileBuffer(verifier)) return false;
				if (const auto* materials = Serialization::GetModelFile(reader.data())->embedded_materials())
					for (const auto* material : *materials)
						unsupported = unsupported || hasTerrainTextureReferences(material);
			}
			else
			{
				if (!Serialization::VerifyMaterialFileBuffer(verifier)) return false;
				unsupported = hasTerrainTextureReferences(Serialization::GetMaterialFile(reader.data())->material());
			}
			if (unsupported)
				LOG_ERROR("[ManagedAssetImport] External terrain texture dependencies are not supported.");
			return !unsupported;
		}

		bool noOwnedGuidConflicts(const std::unordered_set<AssetGUID, ObjectGUIDHash>& guids,
			const std::filesystem::path& imported, const std::filesystem::path& owner,
			const ModelResource* animationOwner)
		{
			if (guids.empty() && animationOwner == nullptr) return true;
			const DWORD rootAttributes = GetFileAttributesW(L"Assets");
			if (rootAttributes == INVALID_FILE_ATTRIBUTES || (rootAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
			{
				LOG_ERROR("[ManagedAssetImport] Cannot safely scan the Assets directory.");
				return false;
			}
			std::error_code error;
			std::filesystem::recursive_directory_iterator it(L"Assets", error), end;
			if (error)
			{
				LOG_ERROR("[ManagedAssetImport] Cannot scan Assets for GUID conflicts: {}", error.message());
				return false;
			}
			for (; it != end; it.increment(error))
			{
				if (error)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot scan Assets for GUID conflicts: {}", error.message());
					return false;
				}
				const auto& entry = *it;
				const DWORD attributes = GetFileAttributesW(entry.path().c_str());
				if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot safely scan an unreadable or linked asset path: {}",
						String::fromWide(entry.path().c_str()).c_str());
					return false;
				}
				if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
				const bool materialFile = hasExtension(entry.path(), L".mat", L".material");
				const bool modelFile = hasExtension(entry.path(), L".model", L".mdl");
				if (!materialFile && !modelFile) continue;
				if (std::filesystem::equivalent(entry.path(), imported, error)) continue;
				if (error)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot compare asset files: {}", error.message());
					return false;
				}
				if (!owner.empty())
				{
					if (std::filesystem::equivalent(entry.path(), owner, error)) continue;
					if (error)
					{
						LOG_ERROR("[ManagedAssetImport] Cannot compare owning model: {}", error.message());
						return false;
					}
				}
				if (materialFile)
				{
					MaterialAsset material;
					if (!Serialization::MaterialSerializer{}.load(entry.path(), material))
					{
						LOG_ERROR("[ManagedAssetImport] Cannot inspect material for GUID conflicts.");
						return false;
					}
					if (guids.contains(material.guid))
					{
						LOG_ERROR("[ManagedAssetImport] Asset GUID conflicts with an existing material or texture.");
						return false;
					}
				}
				else
				{
					ModelResource model;
					if (!Serialization::ModelSerializer{}.load(entry.path(), model))
					{
						LOG_ERROR("[ManagedAssetImport] Cannot inspect model for GUID conflicts.");
						return false;
					}
					if (animationOwner != nullptr
						&& (model.skeletonAssetGuid == animationOwner->skeletonAssetGuid
							|| std::any_of(model.animationClipGuids.begin(), model.animationClipGuids.end(),
								[animationOwner](const AssetGUID& guid)
								{
									return guid.isValid() && std::find(animationOwner->animationClipGuids.begin(),
										animationOwner->animationClipGuids.end(), guid)
										!= animationOwner->animationClipGuids.end();
								})))
					{
						LOG_ERROR("[ManagedAssetImport] Animation GUID conflicts with an existing model.");
						return false;
					}
					for (std::size_t i = 0; i < model.embeddedMaterials.size(); ++i)
					{
						const MaterialAsset& material = model.embeddedMaterials[i];
						if (material.guid.isValid() && guids.contains(material.guid))
						{
							const auto& slot = model.materialSlots[i];
							if (hasExtension(imported, L".mat", L".material")
								&& slot.defaultMaterialGuid == material.guid && !slot.defaultMaterialPath.empty()
								&& std::filesystem::equivalent(slot.defaultMaterialPath, imported, error) && !error)
							{
								MaterialAsset referenced;
								if (Serialization::MaterialSerializer{}.load(imported, referenced)
									&& sameMaterial(material, referenced))
									continue;
							}
							if (error)
							{
								LOG_ERROR("[ManagedAssetImport] Cannot compare material dependency: {}", error.message());
								return false;
							}
							LOG_ERROR("[ManagedAssetImport] Material GUID conflicts with an embedded model material.");
							return false;
						}
					}
				}
			}
			if (error)
			{
				LOG_ERROR("[ManagedAssetImport] Cannot finish scanning Assets: {}", error.message());
				return false;
			}
			return true;
		}

		bool copyAsset(const std::filesystem::path& source, const wchar_t* category,
			std::filesystem::path& path, bool& copied)
		{
			std::error_code error;
			if (AssetImport::importFile(L".", source, category, path, copied, error))
				return true;
			LOG_ERROR("[ManagedAssetImport] Copy failed: {}", error.message());
			return false;
		}

		void reportRetainedCopy(const std::filesystem::path& path, const bool copied)
		{
			if (copied)
				LOG_ERROR("[ManagedAssetImport] Import failed; copied file retained: {}",
					String::fromWide(path.c_str()).c_str());
		}

		struct FileCloser
		{
			void operator()(void* handle) const noexcept { CloseHandle(handle); }
		};
		using LockedFile = std::unique_ptr<void, FileCloser>;
		using Digest = std::array<std::uint8_t, 32>;

		LockedFile lockExternalSource(const std::filesystem::path& path)
		{
			const HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
				OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
			if (raw == INVALID_HANDLE_VALUE)
			{
				LOG_ERROR("[ManagedAssetImport] Cannot lock external source (Windows error: {}).", GetLastError());
				return {};
			}
			return LockedFile(raw);
		}

		constexpr wchar_t PENDING_MARKER[] = L".asset-import-pending";
		constexpr wchar_t BUNDLE_MATERIAL[] = L"material.material";
		// Leaves room for both hash lists and the source path in the 128 KiB marker limit.
		constexpr std::size_t MAX_MODEL_SOURCE_HASH_BYTES = 32000;
		constexpr std::array textureGuidMembers = {
			&MaterialTextureReferences::baseColor, &MaterialTextureReferences::normal,
			&MaterialTextureReferences::metallicRoughness, &MaterialTextureReferences::ambientOcclusion,
			&MaterialTextureReferences::emissive,
		};

		LockedFile lockImportFile(const std::filesystem::path& path)
		{
			const HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
				FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
			if (raw == INVALID_HANDLE_VALUE)
			{
				LOG_ERROR("[ManagedAssetImport] Cannot lock file (Windows error: {}).", GetLastError());
				return {};
			}
			LockedFile file(raw);
			FILE_ATTRIBUTE_TAG_INFO info{};
			if (!GetFileInformationByHandleEx(raw, FileAttributeTagInfo, &info, sizeof(info))
				|| (info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
			{
				LOG_ERROR("[ManagedAssetImport] Import file is not a regular non-link file.");
				return {};
			}
			return file;
		}

		bool makeImportDirectory(const std::filesystem::path& directory)
		{
			std::error_code error;
			const auto root = std::filesystem::canonical(L".", error);
			if (error) return false;
			const auto absolute = std::filesystem::absolute(directory, error).lexically_normal();
			if (error) return false;
			const auto relative = absolute.lexically_relative(root);
			if (relative.empty() || *relative.begin() == L"..")
			{
				LOG_ERROR("[ManagedAssetImport] Import directory is outside the project.");
				return false;
			}
			auto current = root;
			for (const auto& part : relative)
			{
				current /= part;
				std::filesystem::create_directory(current, error);
				const DWORD attributes = GetFileAttributesW(current.c_str());
				if (error || attributes == INVALID_FILE_ATTRIBUTES
					|| (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0
					|| (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
				{
					LOG_ERROR("[ManagedAssetImport] Import directory is inaccessible or traverses a link.");
					return false;
				}
			}
			return true;
		}

		struct BundleTexture
		{
			AssetGUID guid;
			std::filesystem::path path;
		};

		struct BundleClip
		{
			AssetGUID guid;
			std::filesystem::path path;
		};

		bool bundleTextures(const MaterialAsset& material, std::vector<BundleTexture>& textures)
		{
			textures.clear();
			if (material.terrain || material.shaderGuid.isValid()) return false;
			for (std::size_t i = 0; i < textureGuidMembers.size(); ++i)
			{
				const auto& guid = material.textures.*textureGuidMembers[i];
				const auto& path = material.textures.*Serialization::MATERIAL_TEXTURE_PATH_MEMBERS[i];
				if (!guid.isValid() && path.empty()) continue;
				if (!guid.isValid() || path.empty())
				{
					LOG_ERROR("[ManagedAssetImport] External texture requires both a GUID and a path.");
					return false;
				}
				std::error_code error;
				const auto absolute = std::filesystem::absolute(path, error).lexically_normal();
				if (error) return false;
				const auto canonical = std::filesystem::canonical(absolute, error);
				if (error || _wcsicmp(absolute.c_str(), canonical.c_str()) != 0)
				{
					LOG_ERROR("[ManagedAssetImport] Texture is missing or traverses a link.");
					return false;
				}
				bool duplicate = false;
				for (const auto& texture : textures)
				{
					const bool same = std::filesystem::equivalent(texture.path, canonical, error);
					if (error) return false;
					if (texture.guid == guid || same)
					{
						if (texture.guid != guid || !same)
						{
							LOG_ERROR("[ManagedAssetImport] External texture GUIDs and files conflict.");
							return false;
						}
						duplicate = true;
						break;
					}
				}
				if (!duplicate) textures.push_back({ guid, canonical });
			}
			return true;
		}

		bool readBundleMaterial(const std::filesystem::path& path, MaterialAsset& material)
		{
			Serialization::FlatBufferReader reader;
			if (!reader.open(path) || !reader.hasIdentifier("MATL")) return false;
			flatbuffers::Verifier verifier(reader.data(), reader.size());
			if (!Serialization::VerifyMaterialFileBuffer(verifier)) return false;
			const auto* file = Serialization::GetMaterialFile(reader.data());
			if (!file || !file->material() || file->material()->terrain())
			{
				LOG_ERROR("[ManagedAssetImport] Terrain materials are not supported in external bundles.");
				return false;
			}
			return Serialization::MaterialSerializer{}.load(path, material);
		}

		bool hashBundle(const std::filesystem::path& directory, const MaterialAsset& material,
			std::vector<BundleTexture>& textures, std::vector<std::uint8_t>& hashes,
			std::vector<LockedFile>& locks)
		{
			if (!bundleTextures(material, textures)) return false;
			std::error_code error;
			const auto root = std::filesystem::canonical(directory, error);
			if (error) return false;
			std::vector<std::filesystem::path> paths{ root / BUNDLE_MATERIAL };
			for (const auto& texture : textures)
			{
				if (_wcsicmp(texture.path.parent_path().c_str(), root.c_str()) != 0)
				{
					LOG_ERROR("[ManagedAssetImport] Bundle texture escapes its directory.");
					return false;
				}
				paths.push_back(texture.path);
			}
			hashes.clear();
			locks.clear();
			for (std::size_t i = 0; i < paths.size(); ++i)
			{
				auto file = lockImportFile(paths[i]);
				Digest digest{};
				if (!file || !Detail::digestLockedAssetFile(file.get(), digest)
					|| (i != 0 && !Texture::validateFile(paths[i])))
					return false;
				hashes.insert(hashes.end(), digest.begin(), digest.end());
				locks.push_back(std::move(file));
			}
			return true;
		}

		bool validateBundle(const std::filesystem::path& directory, const std::vector<std::uint8_t>& expected,
			MaterialAsset& material, std::vector<BundleTexture>& textures, std::vector<LockedFile>& locks)
		{
			auto materialLock = lockImportFile(directory / BUNDLE_MATERIAL);
			std::vector<std::uint8_t> actual;
			if (!materialLock || !readBundleMaterial(directory / BUNDLE_MATERIAL, material)
				|| !hashBundle(directory, material, textures, actual, locks) || actual != expected)
			{
				LOG_ERROR("[ManagedAssetImport] Pending bundle is incomplete, invalid, or has been modified.");
				return false;
			}
			locks.push_back(std::move(materialLock));
			return true;
		}

		bool commitBundle(const std::filesystem::path& directory, const std::vector<std::uint8_t>& expected,
			std::filesystem::path& output, AssetGUID& result)
		{
			MaterialAsset material;
			std::vector<BundleTexture> textures;
			std::vector<LockedFile> locks;
			if (!validateBundle(directory, expected, material, textures, locks)) return false;
			std::unordered_set<AssetGUID, ObjectGUIDHash> textureGuids;
			for (const auto& texture : textures) textureGuids.insert(texture.guid);
			textureGuids.insert(material.guid);
			const auto loaded = MaterialManager::instance().findByGuid(material.guid);
			const auto& animations = AnimationAssetManager::instance();
			std::error_code compareError;
			if ((loaded.isValid() && (!std::filesystem::equivalent(MaterialManager::instance().getPath(loaded),
					directory / BUNDLE_MATERIAL, compareError) || compareError))
				|| !TextureManager::instance().getAssetPath(material.guid).empty()
				|| animations.findClipByGuid(material.guid).isValid()
				|| animations.findSkeletonByGuid(material.guid).isValid()
				|| !noBundleGuidConflicts(textureGuids, directory / BUNDLE_MATERIAL))
			{
				LOG_ERROR("[ManagedAssetImport] Pending material conflicts with an existing asset.");
				return false;
			}
			std::vector<std::pair<AssetGUID, std::filesystem::path>> entries;
			entries.emplace_back(material.guid, directory / BUNDLE_MATERIAL);
			for (const auto& texture : textures)
			{
				const auto cached = TextureManager::instance().getAssetPath(texture.guid);
				std::error_code error;
				if ((!cached.empty() && (!std::filesystem::equivalent(cached, texture.path, error) || error))
					|| MaterialManager::instance().findByGuid(texture.guid).isValid()
					|| animations.findClipByGuid(texture.guid).isValid()
					|| animations.findSkeletonByGuid(texture.guid).isValid())
				{
					LOG_ERROR("[ManagedAssetImport] Pending texture conflicts with a loaded texture.");
					return false;
				}
				entries.emplace_back(texture.guid, texture.path);
			}
			if (!AssetRegistry::instance().registerExistingGuids(entries)) return false;
			result = material.guid;
			std::error_code error;
			const auto root = std::filesystem::canonical(L".", error);
			if (error)
			{
				LOG_ERROR("[ManagedAssetImport] Bundle was registered, but the project path cannot be resolved.");
				return false;
			}
			output = (directory / BUNDLE_MATERIAL).lexically_relative(root);
			if (output.empty())
			{
				LOG_ERROR("[ManagedAssetImport] Bundle was registered, but its relative path cannot be resolved.");
				return false;
			}
			if (!std::filesystem::remove(directory / PENDING_MARKER, error) || error)
				LOG_WARNING("[ManagedAssetImport] Bundle was registered, but its recovery marker was retained.");
			return true;
		}

		enum class RecoveryResult { NotFound, Recovered, Failed };

		RecoveryResult findImportedMaterialBundle(const MaterialAsset& source,
			const std::vector<std::uint8_t>& sourceHashes, const std::filesystem::path& destinationRoot,
			std::filesystem::path& output)
		{
			AssetRegistry& registry = AssetRegistry::instance();
			if (!registry.validate()) return RecoveryResult::Failed;
			std::filesystem::path registered;
			if (!registry.find(source.guid, registered)) return RecoveryResult::NotFound;
			std::error_code error;
			const auto file = std::filesystem::canonical(registered, error);
			if (error || _wcsicmp(file.filename().c_str(), BUNDLE_MATERIAL) != 0
				|| _wcsicmp(file.parent_path().parent_path().c_str(), destinationRoot.c_str()) != 0)
			{
				LOG_ERROR("[ManagedAssetImport] Material GUID is registered outside its import bundle.");
				return RecoveryResult::Failed;
			}
			auto materialLock = lockImportFile(file);
			MaterialAsset imported;
			std::vector<BundleTexture> textures;
			std::vector<std::uint8_t> hashes;
			std::vector<LockedFile> locks;
			if (!materialLock || !readBundleMaterial(file, imported)
				|| !hashBundle(file.parent_path(), imported, textures, hashes, locks)
				|| hashes.size() != sourceHashes.size()
				|| !std::equal(sourceHashes.begin() + 32, sourceHashes.end(), hashes.begin() + 32))
			{
				LOG_ERROR("[ManagedAssetImport] Registered bundle differs from the selected source.");
				return RecoveryResult::Failed;
			}
			for (const auto& texture : textures)
			{
				std::filesystem::path registeredTexture;
				if (!registry.find(texture.guid, registeredTexture)
					|| !std::filesystem::equivalent(texture.path, registeredTexture, error) || error)
				{
					LOG_ERROR("[ManagedAssetImport] Registered bundle texture is missing or conflicts.");
					return RecoveryResult::Failed;
				}
			}
			MaterialAsset comparable = source;
			for (std::size_t i = 0; i < textureGuidMembers.size(); ++i)
			{
				const auto& guid = comparable.textures.*textureGuidMembers[i];
				if (!guid.isValid()) continue;
				const auto found = std::find_if(textures.begin(), textures.end(),
					[&guid](const BundleTexture& item) { return item.guid == guid; });
				if (found == textures.end()) return RecoveryResult::Failed;
				comparable.textures.*Serialization::MATERIAL_TEXTURE_PATH_MEMBERS[i] = found->path;
			}
			const auto loaded = MaterialManager::instance().findByGuid(source.guid);
			if (!sameMaterial(comparable, imported)
				|| (loaded.isValid() && (!std::filesystem::equivalent(
					MaterialManager::instance().getPath(loaded), file, error) || error)))
			{
				LOG_ERROR("[ManagedAssetImport] Registered material conflicts with the selected source or cache.");
				return RecoveryResult::Failed;
			}
			output = std::move(registered);
			return RecoveryResult::Recovered;
		}

		RecoveryResult recoverMaterialBundle(const std::filesystem::path& source,
			const std::filesystem::path& stageRoot, const std::filesystem::path& destinationRoot,
			const std::vector<std::uint8_t>& sourceHashes, std::filesystem::path& output, AssetGUID& result)
		{
			for (const auto& root : { stageRoot, destinationRoot })
			{
				std::error_code error;
				std::filesystem::directory_iterator it(root, error), end;
				if (error)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot inspect pending imports: {}", error.message());
					return RecoveryResult::Failed;
				}
				for (; it != end; it.increment(error))
				{
					if (error) break;
					const auto directory = it->path();
					const DWORD attributes = GetFileAttributesW(directory.c_str());
					if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
					{
						LOG_ERROR("[ManagedAssetImport] Unsafe pending import directory.");
						return RecoveryResult::Failed;
					}
					if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
					const auto marker = directory / PENDING_MARKER;
					const DWORD markerAttributes = GetFileAttributesW(marker.c_str());
					if (markerAttributes == INVALID_FILE_ATTRIBUTES)
					{
						const DWORD code = GetLastError();
						if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
						{
							if (root == stageRoot)
								LOG_WARNING("[ManagedAssetImport] Incomplete staging directory retained: {}",
									String::fromWide(directory.c_str()).c_str());
							continue;
						}
						LOG_ERROR("[ManagedAssetImport] Cannot inspect pending marker (Windows error: {}).", code);
						return RecoveryResult::Failed;
					}
					std::vector<std::uint8_t> expected;
					{
						auto markerLock = lockImportFile(marker);
						Serialization::FlatBufferReader reader;
						if (!markerLock || !reader.open(marker, 128 * 1024) || !reader.hasIdentifier("ASRC"))
						{
							LOG_ERROR("[ManagedAssetImport] Cannot read pending import marker.");
							return RecoveryResult::Failed;
						}
						flatbuffers::Verifier verifier(reader.data(), reader.size());
						if (!Serialization::VerifyAssetSourceFileBuffer(verifier))
						{
							LOG_ERROR("[ManagedAssetImport] Invalid pending import marker data.");
							return RecoveryResult::Failed;
						}
						const auto* saved = Serialization::GetAssetSourceFile(reader.data());
						if (!saved || saved->version() != 2 || !saved->source() || !saved->digest()
							|| saved->source()->size() == 0 || saved->source()->size() > 65535
							|| saved->digest()->size() < 128 || saved->digest()->size() > 384
							|| saved->digest()->size() % 64 != 0)
						{
							LOG_ERROR("[ManagedAssetImport] Invalid pending import marker.");
							return RecoveryResult::Failed;
						}
						const auto text = saved->source()->string_view();
						if (text.find('\0') != std::string_view::npos)
						{
							LOG_ERROR("[ManagedAssetImport] Invalid source path in pending import marker.");
							return RecoveryResult::Failed;
						}
						const auto original = String(text).toWide();
						if (original.empty() || !std::filesystem::path(original).is_absolute())
						{
							LOG_ERROR("[ManagedAssetImport] Pending source path cannot be decoded.");
							return RecoveryResult::Failed;
						}
						if (_wcsicmp(original.c_str(), source.c_str()) != 0) continue;
						const auto midpoint = saved->digest()->size() / 2;
						if (sourceHashes.size() != midpoint
							|| !std::equal(sourceHashes.begin(), sourceHashes.end(), saved->digest()->begin()))
						{
							LOG_ERROR("[ManagedAssetImport] Pending import source or dependencies have changed.");
							return RecoveryResult::Failed;
						}
						expected.assign(saved->digest()->begin() + midpoint, saved->digest()->end());
					}
					auto finalDirectory = directory;
					if (root == stageRoot)
					{
						MaterialAsset material;
						std::vector<BundleTexture> textures;
						std::vector<LockedFile> locks;
						if (!validateBundle(directory, expected, material, textures, locks))
							return RecoveryResult::Failed;
						locks.clear();
						finalDirectory = destinationRoot / directory.filename();
						if (!MoveFileExW(directory.c_str(), finalDirectory.c_str(), MOVEFILE_WRITE_THROUGH))
						{
							LOG_ERROR("[ManagedAssetImport] Cannot publish pending bundle (Windows error: {}).", GetLastError());
							return RecoveryResult::Failed;
						}
					}
					return commitBundle(finalDirectory, expected, output, result)
						? RecoveryResult::Recovered : RecoveryResult::Failed;
				}
				if (error)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot enumerate pending imports: {}", error.message());
					return RecoveryResult::Failed;
				}
			}
			return RecoveryResult::NotFound;
		}

		AssetGUID importExternalMaterialBundle(const std::filesystem::path& input, std::filesystem::path& output)
		{
			std::error_code error;
			const auto absolute = std::filesystem::absolute(input, error).lexically_normal();
			if (error) return {};
			const auto source = std::filesystem::canonical(absolute, error);
			if (error || _wcsicmp(absolute.c_str(), source.c_str()) != 0)
			{
				LOG_ERROR("[ManagedAssetImport] Source material is missing or traverses a link.");
				return {};
			}
			const auto root = std::filesystem::canonical(L".", error);
			if (error) return {};
			const auto stageRoot = root / L"Config" / L"AssetImportPending";
			const auto destinationRoot = root / L"Assets" / L"Imported" / L"MaterialBundles";
			if (!makeImportDirectory(stageRoot) || !makeImportDirectory(destinationRoot)) return {};
			auto sourceLock = lockImportFile(source);
			MaterialAsset material;
			std::vector<BundleTexture> textures;
			Digest sourceDigest{};
			if (!sourceLock || !readBundleMaterial(source, material) || !bundleTextures(material, textures)
				|| textures.empty() || !Detail::digestLockedAssetFile(sourceLock.get(), sourceDigest))
			{
				LOG_ERROR("[ManagedAssetImport] External material dependencies are invalid or conflicting.");
				return {};
			}
			std::vector<std::uint8_t> sourceHashes(sourceDigest.begin(), sourceDigest.end());
			std::vector<LockedFile> sourceLocks;
			for (const auto& texture : textures)
			{
				auto file = lockImportFile(texture.path);
				Digest digest{};
				if (!file || !Detail::digestLockedAssetFile(file.get(), digest)
					|| !Texture::validateFile(texture.path))
					return {};
				sourceHashes.insert(sourceHashes.end(), digest.begin(), digest.end());
				sourceLocks.push_back(std::move(file));
			}
			AssetGUID result;
			const auto recovery = recoverMaterialBundle(source, stageRoot, destinationRoot, sourceHashes, output, result);
			if (recovery == RecoveryResult::Recovered) return result;
			if (recovery == RecoveryResult::Failed) return {};
			const auto existing = findImportedMaterialBundle(material, sourceHashes, destinationRoot, output);
			if (existing == RecoveryResult::Recovered) return material.guid;
			if (existing == RecoveryResult::Failed) return {};
			const auto& animations = AnimationAssetManager::instance();
			if (!AssetRegistry::instance().validate() || MaterialManager::instance().findByGuid(material.guid).isValid()
				|| !TextureManager::instance().getAssetPath(material.guid).empty()
				|| animations.findClipByGuid(material.guid).isValid()
				|| animations.findSkeletonByGuid(material.guid).isValid())
			{
				LOG_ERROR("[ManagedAssetImport] External material GUID conflicts with a loaded material.");
				return {};
			}
			std::unordered_set<AssetGUID, ObjectGUIDHash> textureGuids;
			for (const auto& texture : textures) textureGuids.insert(texture.guid);
			textureGuids.insert(material.guid);
			if (!noBundleGuidConflicts(textureGuids, source)) return {};
			std::filesystem::path registered;
			if (AssetRegistry::instance().find(material.guid, registered))
			{
				LOG_ERROR("[ManagedAssetImport] External material GUID is already registered.");
				return {};
			}
			for (const auto& texture : textures)
			{
				if (texture.guid == material.guid || AssetRegistry::instance().find(texture.guid, registered)
					|| !TextureManager::instance().getAssetPath(texture.guid).empty()
					|| MaterialManager::instance().findByGuid(texture.guid).isValid()
					|| animations.findClipByGuid(texture.guid).isValid()
					|| animations.findSkeletonByGuid(texture.guid).isValid())
				{
					LOG_ERROR("[ManagedAssetImport] External texture GUID is already in use.");
					return {};
				}
			}
			std::filesystem::path stage;
			for (unsigned int attempt = 0; attempt < 10; ++attempt)
			{
				const auto id = AssetGUID::generate();
				stage = stageRoot / String::format("{:016x}{:016x}", id.high, id.low).toWide();
				if (std::filesystem::create_directory(stage, error)) break;
				if (error)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot create staging directory: {}", error.message());
					return {};
				}
				stage.clear();
			}
			if (stage.empty())
			{
				LOG_ERROR("[ManagedAssetImport] Cannot allocate a unique staging directory.");
				return {};
			}
			const auto retained = [&stage]
				{
					LOG_ERROR("[ManagedAssetImport] Incomplete staging directory retained: {}",
						String::fromWide(stage.c_str()).c_str());
				};
			std::vector<std::filesystem::path> copiedTextures;
			for (std::size_t i = 0; i < textures.size(); ++i)
			{
				const auto path = stage / (L"texture-" + std::to_wstring(i) + textures[i].path.extension().wstring());
				if (!std::filesystem::copy_file(textures[i].path, path, std::filesystem::copy_options::none, error))
				{
					LOG_ERROR("[ManagedAssetImport] Cannot copy texture dependency: {}", error.message());
					retained();
					return {};
				}
				copiedTextures.push_back(path);
			}
			for (std::size_t i = 0; i < textureGuidMembers.size(); ++i)
			{
				const auto& guid = material.textures.*textureGuidMembers[i];
				if (!guid.isValid()) continue;
				const auto found = std::find_if(textures.begin(), textures.end(),
					[&guid](const BundleTexture& item) { return item.guid == guid; });
				if (found == textures.end())
				{
					retained();
					return {};
				}
				const auto index = static_cast<std::size_t>(found - textures.begin());
				material.textures.*Serialization::MATERIAL_TEXTURE_PATH_MEMBERS[i] = copiedTextures[index];
			}
			if (!Serialization::MaterialSerializer{}.save(stage / BUNDLE_MATERIAL, material))
			{
				retained();
				return {};
			}
			std::vector<std::uint8_t> hashes;
			std::vector<BundleTexture> copied;
			std::vector<LockedFile> stagedLocks;
			if (!hashBundle(stage, material, copied, hashes, stagedLocks))
			{
				retained();
				return {};
			}
			if (sourceHashes.size() != hashes.size()
				|| !std::equal(sourceHashes.begin() + 32, sourceHashes.end(), hashes.begin() + 32))
			{
				LOG_ERROR("[ManagedAssetImport] Copied texture content does not match the source.");
				retained();
				return {};
			}
			const auto text = String::fromWide(source.c_str());
			if (text.size() == 0 || text.size() > 65535)
			{
				retained();
				return {};
			}
			flatbuffers::FlatBufferBuilder builder;
			std::vector<std::uint8_t> markerHashes = sourceHashes;
			markerHashes.insert(markerHashes.end(), hashes.begin(), hashes.end());
			const auto marker = Serialization::CreateAssetSourceFile(builder, 2, builder.CreateString(text.view()),
				builder.CreateVector(markerHashes));
			Serialization::FinishAssetSourceFileBuffer(builder, marker);
			if (!Serialization::FlatBufferWriter{}.saveAtomic(stage / PENDING_MARKER,
				{ builder.GetBufferPointer(), builder.GetSize() }))
			{
				retained();
				return {};
			}
			stagedLocks.clear();
			const auto destination = destinationRoot / stage.filename();
			if (!MoveFileExW(stage.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH))
			{
				LOG_ERROR("[ManagedAssetImport] Cannot publish bundle (Windows error: {}).", GetLastError());
				retained();
				return {};
			}
			if (!commitBundle(destination, hashes, output, result))
			{
				LOG_ERROR("[ManagedAssetImport] Bundle remains pending; retry the same import to recover it.");
				return {};
			}
			return result;
		}

		bool parseBundleGuid(const std::filesystem::path& directory, AssetGUID& guid)
		{
			const auto name = directory.filename().wstring();
			if (name.size() != 32) return false;
			std::uint64_t parts[2]{};
			for (std::size_t i = 0; i < name.size(); ++i)
			{
				const wchar_t ch = name[i];
				const unsigned int value = ch >= L'0' && ch <= L'9' ? ch - L'0'
					: ch >= L'a' && ch <= L'f' ? ch - L'a' + 10
					: ch >= L'A' && ch <= L'F' ? ch - L'A' + 10 : 16;
				if (value >= 16) return false;
				parts[i / 16] = (parts[i / 16] << 4) | value;
			}
			guid = { parts[0], parts[1] };
			return guid.isValid();
		}

		RecoveryResult recoverModelBundle(const std::filesystem::path& source,
			const std::filesystem::path& root, const std::filesystem::path& stageRoot,
			const std::filesystem::path& destinationRoot, const std::vector<std::uint8_t>& sourceHashes,
			const std::vector<AssetGUID>& materialGuids, const std::vector<BundleTexture>& textures,
			const std::vector<BundleClip>& clips, const AssetGUID& skeletonGuid,
			const std::unordered_set<AssetGUID, ObjectGUIDHash>& dependencyGuids,
			std::filesystem::path& output, AssetGUID& result)
		{
			for (const auto& parent : { stageRoot, destinationRoot })
			{
				std::error_code error;
				std::filesystem::directory_iterator it(parent, error), end;
				if (error)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot inspect pending model imports: {}", error.message());
					return RecoveryResult::Failed;
				}
				for (; it != end; it.increment(error))
				{
					if (error) break;
					const auto directory = it->path();
					const DWORD attributes = GetFileAttributesW(directory.c_str());
					if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
					{
						LOG_ERROR("[ManagedAssetImport] Unsafe pending model directory.");
						return RecoveryResult::Failed;
					}
					if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
					const auto marker = directory / PENDING_MARKER;
					const DWORD markerAttributes = GetFileAttributesW(marker.c_str());
					if (markerAttributes == INVALID_FILE_ATTRIBUTES)
					{
						const DWORD code = GetLastError();
						if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND)
						{
							LOG_ERROR("[ManagedAssetImport] Cannot inspect model marker (Windows error: {}).", code);
							return RecoveryResult::Failed;
						}
						if (parent == stageRoot)
							LOG_WARNING("[ManagedAssetImport] Incomplete model staging directory retained: {}",
								String::fromWide(directory.c_str()).c_str());
						continue;
					}
					std::vector<std::uint8_t> expected;
					Digest markerDigest{};
					LockedFile markerLock;
					{
						markerLock = lockImportFile(marker);
						Serialization::FlatBufferReader reader;
						if (!markerLock || !Detail::digestLockedAssetFile(markerLock.get(), markerDigest)
							|| !reader.open(marker, 128 * 1024) || !reader.hasIdentifier("ASRC"))
						{
							LOG_ERROR("[ManagedAssetImport] Cannot read pending model marker.");
							return RecoveryResult::Failed;
						}
						flatbuffers::Verifier verifier(reader.data(), reader.size());
						if (!Serialization::VerifyAssetSourceFileBuffer(verifier))
						{
							LOG_ERROR("[ManagedAssetImport] Invalid pending model marker data.");
							return RecoveryResult::Failed;
						}
						const auto* saved = Serialization::GetAssetSourceFile(reader.data());
						if (!saved->source() || !saved->digest() || saved->source()->size() == 0
							|| saved->source()->size() > 65535
							|| saved->source()->string_view().find('\0') != std::string_view::npos)
						{
							LOG_ERROR("[ManagedAssetImport] Invalid pending model source path.");
							return RecoveryResult::Failed;
						}
						const auto original = String(saved->source()->string_view()).toWide();
						if (original.empty())
						{
							LOG_ERROR("[ManagedAssetImport] Pending model source path cannot be decoded.");
							return RecoveryResult::Failed;
						}
						auto originalPath = std::filesystem::path(original);
						if (saved->version() == 3 && !originalPath.is_absolute())
							originalPath = std::filesystem::absolute(originalPath, error).lexically_normal();
						if (error || !originalPath.is_absolute())
						{
							LOG_ERROR("[ManagedAssetImport] Invalid pending model source path.");
							return RecoveryResult::Failed;
						}
						if (_wcsicmp(originalPath.c_str(), source.c_str()) != 0) continue;
						if (saved->version() != 4 || saved->digest()->size() != sourceHashes.size() * 2
							|| !std::equal(sourceHashes.begin(), sourceHashes.end(), saved->digest()->begin()))
						{
							LOG_ERROR("[ManagedAssetImport] Pending model source changed or uses an older recovery format.");
							return RecoveryResult::Failed;
						}
						const auto midpoint = saved->digest()->size() / 2;
						expected.assign(saved->digest()->begin() + midpoint, saved->digest()->end());
					}
					AssetGUID modelGuid;
					auto owned = dependencyGuids;
					if (!parseBundleGuid(directory, modelGuid) || !owned.insert(modelGuid).second
						|| expected.size() != (1 + materialGuids.size() + textures.size() + clips.size()) * Digest{}.size())
					{
						LOG_ERROR("[ManagedAssetImport] Invalid pending model identity or file count.");
						return RecoveryResult::Failed;
					}
					std::vector<std::filesystem::path> names{ L"model.model" };
					for (std::size_t i = 0; i < materialGuids.size(); ++i)
						names.emplace_back(L"material-" + std::to_wstring(i) + L".material");
					for (std::size_t i = 0; i < textures.size(); ++i)
						names.emplace_back(L"texture-" + std::to_wstring(i) + textures[i].path.extension().wstring());
					for (std::size_t i = 0; i < clips.size(); ++i)
						names.emplace_back(L"clip-" + std::to_wstring(i) + L".anim");
					const auto validate = [&](const std::filesystem::path& location,
						std::vector<LockedFile>& locks)
						{
							std::error_code scanError;
							std::size_t count = 0;
							for (std::filesystem::directory_iterator files(location, scanError), endFiles;
								!scanError && files != endFiles; files.increment(scanError))
							{
								const auto name = files->path().filename();
								if (name != PENDING_MARKER
									&& std::find(names.begin(), names.end(), name) == names.end())
									return false;
								++count;
							}
							if (scanError || count != names.size() + 1) return false;
							for (std::size_t i = 0; i < names.size(); ++i)
							{
								auto file = lockImportFile(location / names[i]);
								Digest digest{};
								if (!file || !Detail::digestLockedAssetFile(file.get(), digest)
									|| !std::equal(digest.begin(), digest.end(), expected.begin() + i * digest.size()))
									return false;
								locks.push_back(std::move(file));
							}
							return true;
						};
					std::vector<LockedFile> locks;
					if (!validate(directory, locks))
					{
						LOG_ERROR("[ManagedAssetImport] Pending model files are incomplete or changed.");
						return RecoveryResult::Failed;
					}
					auto destination = directory;
					if (parent == stageRoot)
					{
						locks.clear();
						markerLock.reset();
						destination = destinationRoot / directory.filename();
						if (!MoveFileExW(directory.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH))
						{
							LOG_ERROR("[ManagedAssetImport] Cannot publish pending model bundle.");
							return RecoveryResult::Failed;
						}
						markerLock = lockImportFile(destination / PENDING_MARKER);
						Digest publishedMarker{};
						if (!markerLock || !Detail::digestLockedAssetFile(markerLock.get(), publishedMarker)
							|| publishedMarker != markerDigest || !validate(destination, locks))
						{
							LOG_ERROR("[ManagedAssetImport] Cannot publish or validate pending model bundle.");
							return RecoveryResult::Failed;
						}
					}
					const auto& animations = AnimationAssetManager::instance();
					std::filesystem::path registeredSkeleton;
					if (skeletonGuid.isValid() && AssetRegistry::instance().find(skeletonGuid, registeredSkeleton))
					{
						LOG_ERROR("[ManagedAssetImport] Pending model skeleton GUID is already registered.");
						return RecoveryResult::Failed;
					}
					for (const auto& guid : owned)
						if (MaterialManager::instance().findByGuid(guid).isValid()
							|| !TextureManager::instance().getAssetPath(guid).empty()
							|| animations.findClipByGuid(guid).isValid()
							|| animations.findSkeletonByGuid(guid).isValid())
						{
							LOG_ERROR("[ManagedAssetImport] Pending model GUID conflicts with a loaded asset.");
							return RecoveryResult::Failed;
						}
					if (!noBundleGuidConflicts(owned, source, destination)) return RecoveryResult::Failed;
					std::vector<std::pair<AssetGUID, std::filesystem::path>> entries;
					entries.emplace_back(modelGuid, destination / names[0]);
					for (std::size_t i = 0; i < materialGuids.size(); ++i)
						entries.emplace_back(materialGuids[i], destination / names[1 + i]);
					for (std::size_t i = 0; i < textures.size(); ++i)
						entries.emplace_back(textures[i].guid, destination / names[1 + materialGuids.size() + i]);
					for (std::size_t i = 0; i < clips.size(); ++i)
						entries.emplace_back(clips[i].guid, destination / names[1 + materialGuids.size() + textures.size() + i]);
					if (!AssetRegistry::instance().registerExistingGuids(entries)) return RecoveryResult::Failed;
					output = (destination / names[0]).lexically_relative(root);
					result = modelGuid;
					markerLock.reset();
					if (!std::filesystem::remove(destination / PENDING_MARKER, error) || error)
						LOG_WARNING("[ManagedAssetImport] Recovered model retains its pending marker.");
					return RecoveryResult::Recovered;
				}
				if (error)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot enumerate pending model imports: {}", error.message());
					return RecoveryResult::Failed;
				}
			}
			return RecoveryResult::NotFound;
		}

		AssetGUID importExternalModelBundle(ModelResource model, const std::filesystem::path& source,
			std::filesystem::path& output)
		{
			const bool externalClips = !model.animationClipPaths.empty() || !model.animationClipGuids.empty();
			if ((!externalClips && !canImportAnimations(model))
				|| (externalClips && (!model.skeleton || !model.skeletonAssetGuid.isValid()
					|| model.animationClipGuids.size() != model.animationClipPaths.size()
					|| model.animations.size() > model.animationClipGuids.size()))
				|| model.materialSlots.size() != model.embeddedMaterials.size())
			{
				LOG_ERROR("[ManagedAssetImport] External model bundle has unsupported animation or material references.");
				return {};
			}
			struct MaterialDependency
			{
				MaterialAsset material;
				std::filesystem::path source;
			};
			std::vector<MaterialDependency> materials;
			std::vector<BundleTexture> textures;
			std::vector<LockedFile> sourceLocks;
			std::unordered_set<AssetGUID, ObjectGUIDHash> owned;
			std::unordered_set<AssetGUID, ObjectGUIDHash> referencedGuids;
			for (std::size_t index = 0; index < model.materialSlots.size(); ++index)
			{
				const auto& slot = model.materialSlots[index];
				const auto& embedded = model.embeddedMaterials[index];
				const MaterialAsset* material = &embedded;
				if (!slot.defaultMaterialPath.empty())
				{
					std::error_code canonicalError;
					const auto absolute = std::filesystem::absolute(slot.defaultMaterialPath, canonicalError).lexically_normal();
					if (canonicalError)
					{
						LOG_ERROR("[ManagedAssetImport] Cannot resolve material dependency: {}", canonicalError.message());
						return {};
					}
					const auto canonical = std::filesystem::canonical(absolute, canonicalError);
					if (canonicalError || _wcsicmp(absolute.c_str(), canonical.c_str()) != 0)
					{
						LOG_ERROR("[ManagedAssetImport] Material dependency is missing or traverses a link.");
						return {};
					}
					auto file = lockImportFile(canonical);
					MaterialAsset referenced;
					if (!file || !readBundleMaterial(canonical, referenced)
						|| referenced.guid != slot.defaultMaterialGuid
						|| (embedded.guid.isValid() && !sameMaterial(embedded, referenced)))
					{
						LOG_ERROR("[ManagedAssetImport] External model material is invalid or differs from its embedded copy.");
						return {};
					}
					auto found = std::find_if(materials.begin(), materials.end(),
						[&referenced](const MaterialDependency& item) { return item.material.guid == referenced.guid; });
					if (found == materials.end())
					{
						materials.push_back({ std::move(referenced), canonical });
						found = std::prev(materials.end());
						sourceLocks.push_back(std::move(file));
					}
					else
					{
						std::error_code error;
						if (!std::filesystem::equivalent(found->source, slot.defaultMaterialPath, error) || error
							|| !sameMaterial(found->material, referenced))
						{
							LOG_ERROR("[ManagedAssetImport] Model material GUID refers to different files.");
							return {};
						}
					}
					material = &found->material;
				}
				else if (!embedded.guid.isValid() || embedded.guid != slot.defaultMaterialGuid)
				{
					LOG_ERROR("[ManagedAssetImport] Model has an invalid embedded material.");
					return {};
				}
				if (material->terrain || material->shaderGuid.isValid())
				{
					LOG_ERROR("[ManagedAssetImport] Terrain or shader dependencies are not supported in model bundles.");
					return {};
				}
				const bool inserted = owned.insert(material->guid).second;
				if ((slot.defaultMaterialPath.empty() && !inserted)
					|| (!slot.defaultMaterialPath.empty() && !inserted && !referencedGuids.contains(material->guid)))
				{
					LOG_ERROR("[ManagedAssetImport] Embedded and referenced material GUIDs conflict.");
					return {};
				}
				if (!slot.defaultMaterialPath.empty()) referencedGuids.insert(material->guid);
				std::vector<BundleTexture> foundTextures;
				if (!bundleTextures(*material, foundTextures)) return {};
				for (const auto& texture : foundTextures)
				{
					bool found = false;
					for (const auto& existing : textures)
					{
						std::error_code error;
						const bool same = std::filesystem::equivalent(texture.path, existing.path, error);
						if (error || ((texture.guid == existing.guid || same)
							&& (texture.guid != existing.guid || !same)))
						{
							LOG_ERROR("[ManagedAssetImport] Model texture dependencies conflict.");
							return {};
						}
						found = found || same;
					}
					if (!found) textures.push_back(texture);
				}
			}
			if (textures.empty() && materials.empty() && !externalClips)
			{
				LOG_ERROR("[ManagedAssetImport] Model has no supported external dependencies.");
				return {};
			}
			const auto& animations = AnimationAssetManager::instance();
			if (!AssetRegistry::instance().validate()) return {};
			for (const auto& texture : textures)
				if (!owned.insert(texture.guid).second)
				{
					LOG_ERROR("[ManagedAssetImport] Texture GUID conflicts with a material.");
					return {};
				}
			std::vector<BundleClip> clips;
			std::vector<Digest> clipHashes;
			if (externalClips)
			{
				AnimationAssetBuilder builder;
				SkeletonAsset skeleton;
				try
				{
					if (!builder.buildSkeleton(*model.skeleton, model.sourcePath, skeleton))
					{
						LOG_ERROR("[ManagedAssetImport] Embedded skeleton cannot be built.");
						return {};
					}
				}
				catch (const std::system_error& error)
				{
					LOG_ERROR("[ManagedAssetImport] Cannot convert skeleton source path: {}", error.what());
					return {};
				}
				if (!owned.insert(model.skeletonAssetGuid).second)
				{
					LOG_ERROR("[ManagedAssetImport] Skeleton GUID conflicts with another dependency.");
					return {};
				}
				for (std::size_t i = 0; i < model.animationClipGuids.size(); ++i)
				{
					const auto& guid = model.animationClipGuids[i];
					const auto& path = model.animationClipPaths[i];
					std::error_code clipError;
					if (!guid.isValid() || !owned.insert(guid).second || path.empty()
						|| !hasExtension(path, L".anim", L".anim"))
					{
						LOG_ERROR("[ManagedAssetImport] Invalid or duplicate external animation clip reference.");
						return {};
					}
					const auto absolute = std::filesystem::absolute(path, clipError).lexically_normal();
					if (clipError)
					{
						LOG_ERROR("[ManagedAssetImport] Cannot resolve animation clip path: {}", clipError.message());
						return {};
					}
					const auto canonical = std::filesystem::canonical(absolute, clipError);
					if (clipError || _wcsicmp(absolute.c_str(), canonical.c_str()) != 0)
					{
						LOG_ERROR("[ManagedAssetImport] Animation clip is missing or traverses a link.");
						return {};
					}
					auto file = lockImportFile(canonical);
					AnimationClipAsset clip;
					Digest digest{};
					if (!file || !Serialization::AnimationClipSerializer{}.load(canonical, clip)
						|| clip.guid != guid || clip.skeletonGuid != model.skeletonAssetGuid
						|| clip.skeletonSignature != skeleton.signature
						|| clip.animation.num_tracks() != skeleton.skeleton.num_joints()
						|| !Detail::digestLockedAssetFile(file.get(), digest))
					{
						LOG_ERROR("[ManagedAssetImport] Animation clip is invalid or incompatible with the model skeleton.");
						return {};
					}
					clips.push_back({ guid, canonical });
					clipHashes.push_back(digest);
					sourceLocks.push_back(std::move(file));
				}
			}
			std::error_code error;
			const auto absoluteSource = std::filesystem::absolute(source, error).lexically_normal();
			if (error) return {};
			const auto canonicalSource = std::filesystem::canonical(absoluteSource, error);
			if (error || _wcsicmp(absoluteSource.c_str(), canonicalSource.c_str()) != 0)
			{
				LOG_ERROR("[ManagedAssetImport] Model source is missing or traverses a link.");
				return {};
			}
			const auto root = std::filesystem::canonical(L".", error);
			if (error) return {};
			const auto stageRoot = root / L"Config" / L"ModelImportPending";
			const auto destinationRoot = root / L"Assets" / L"Imported" / L"ModelBundles";
			if (!makeImportDirectory(stageRoot) || !makeImportDirectory(destinationRoot)) return {};
			std::vector<std::uint8_t> sourceHashes;
			const auto hashSource = [&](const std::filesystem::path& path)
				{
					auto file = lockImportFile(path);
					Digest digest{};
					if (!file || !Detail::digestLockedAssetFile(file.get(), digest)) return false;
					sourceHashes.insert(sourceHashes.end(), digest.begin(), digest.end());
					sourceLocks.push_back(std::move(file));
					return true;
				};
			if (!hashSource(canonicalSource)) return {};
			std::vector<AssetGUID> materialGuids;
			for (const auto& material : materials)
			{
				materialGuids.push_back(material.material.guid);
				if (!hashSource(material.source)) return {};
			}
			std::vector<Digest> textureHashes;
			for (const auto& texture : textures)
			{
				auto file = lockImportFile(texture.path);
				Digest digest{};
				if (!file || !Texture::validateFile(texture.path)
					|| !Detail::digestLockedAssetFile(file.get(), digest))
					return {};
				textureHashes.push_back(digest);
				sourceHashes.insert(sourceHashes.end(), digest.begin(), digest.end());
				sourceLocks.push_back(std::move(file));
			}
			for (const auto& digest : clipHashes)
				sourceHashes.insert(sourceHashes.end(), digest.begin(), digest.end());
			if (sourceHashes.size() > MAX_MODEL_SOURCE_HASH_BYTES)
			{
				LOG_ERROR("[ManagedAssetImport] Model has too many dependencies for recovery.");
				return {};
			}
			AssetGUID recovered;
			const auto recovery = recoverModelBundle(canonicalSource, root, stageRoot, destinationRoot,
				sourceHashes, materialGuids, textures, clips,
				externalClips ? model.skeletonAssetGuid : AssetGUID{}, owned, output, recovered);
			if (recovery == RecoveryResult::Recovered) return recovered;
			if (recovery == RecoveryResult::Failed) return {};
			const auto modelGuid = AssetGUID::generate();
			if (!modelGuid.isValid() || !owned.insert(modelGuid).second)
			{
				LOG_ERROR("[ManagedAssetImport] Generated model GUID conflicts with a dependency.");
				return {};
			}
			for (const auto& guid : owned)
			{
				std::filesystem::path registered;
				if (AssetRegistry::instance().find(guid, registered)
					|| MaterialManager::instance().findByGuid(guid).isValid()
					|| !TextureManager::instance().getAssetPath(guid).empty()
					|| animations.findClipByGuid(guid).isValid() || animations.findSkeletonByGuid(guid).isValid())
				{
					LOG_ERROR("[ManagedAssetImport] Model dependency GUID is already in use.");
					return {};
				}
			}
			if (!noBundleGuidConflicts(owned, source)) return {};
			const auto stage = stageRoot / String::format("{:016x}{:016x}", modelGuid.high, modelGuid.low).toWide();
			if (!std::filesystem::create_directory(stage, error))
			{
				LOG_ERROR("[ManagedAssetImport] Cannot create model staging directory: {}", error.message());
				return {};
			}
			const auto fail = [&stage]()
				{
					LOG_ERROR("[ManagedAssetImport] Incomplete model bundle retained: {}",
						String::fromWide(stage.c_str()).c_str());
					return AssetGUID{};
				};
			std::vector<std::filesystem::path> texturePaths;
			for (std::size_t i = 0; i < textures.size(); ++i)
			{
				const auto path = stage / (L"texture-" + std::to_wstring(i) + textures[i].path.extension().wstring());
				if (!std::filesystem::copy_file(textures[i].path, path, std::filesystem::copy_options::none, error))
				{
					LOG_ERROR("[ManagedAssetImport] Cannot copy model texture dependency: {}", error.message());
					return fail();
				}
				auto file = lockImportFile(path);
				Digest digest{};
				if (!file || !Detail::digestLockedAssetFile(file.get(), digest) || digest != textureHashes[i])
				{
					LOG_ERROR("[ManagedAssetImport] Copied model texture failed verification.");
					return fail();
				}
				texturePaths.push_back(path);
			}
			std::vector<std::filesystem::path> clipPaths;
			for (std::size_t i = 0; i < clips.size(); ++i)
			{
				const auto path = stage / (L"clip-" + std::to_wstring(i) + L".anim");
				if (!std::filesystem::copy_file(clips[i].path, path, std::filesystem::copy_options::none, error))
				{
					LOG_ERROR("[ManagedAssetImport] Cannot copy animation clip dependency: {}", error.message());
					return fail();
				}
				auto file = lockImportFile(path);
				Digest digest{};
				if (!file || !Detail::digestLockedAssetFile(file.get(), digest) || digest != clipHashes[i])
				{
					LOG_ERROR("[ManagedAssetImport] Copied animation clip failed verification.");
					return fail();
				}
				clipPaths.push_back(path);
			}
			if (externalClips) model.animationClipPaths = clipPaths;
			const auto rewriteTextures = [&](MaterialAsset& material)
				{
					for (std::size_t i = 0; i < textureGuidMembers.size(); ++i)
					{
						const auto guid = material.textures.*textureGuidMembers[i];
						if (!guid.isValid()) continue;
						const auto found = std::find_if(textures.begin(), textures.end(),
							[guid](const BundleTexture& item) { return item.guid == guid; });
						if (found == textures.end()) return false;
						material.textures.*Serialization::MATERIAL_TEXTURE_PATH_MEMBERS[i]
							= texturePaths[static_cast<std::size_t>(found - textures.begin())];
					}
					return true;
				};
			std::vector<std::filesystem::path> materialPaths;
			for (std::size_t i = 0; i < materials.size(); ++i)
			{
				auto& material = materials[i].material;
				const auto path = stage / (L"material-" + std::to_wstring(i) + L".material");
				if (!rewriteTextures(material) || !Serialization::MaterialSerializer{}.save(path, material))
					return fail();
				materialPaths.push_back(path);
			}
			for (std::size_t i = 0; i < model.materialSlots.size(); ++i)
			{
				auto& slot = model.materialSlots[i];
				auto& embedded = model.embeddedMaterials[i];
				if (slot.defaultMaterialPath.empty())
				{
					if (!rewriteTextures(embedded)) return fail();
				}
				else
				{
					const auto found = std::find_if(materials.begin(), materials.end(),
						[&slot](const MaterialDependency& item) { return item.material.guid == slot.defaultMaterialGuid; });
					if (found == materials.end()) return fail();
					const auto materialIndex = static_cast<std::size_t>(found - materials.begin());
					slot.defaultMaterialPath = materialPaths[materialIndex];
					if (embedded.guid.isValid()) embedded = found->material;
				}
			}
			const auto modelPath = stage / L"model.model";
			if (!Serialization::ModelSerializer{}.save(modelPath, model)) return fail();
			std::vector<std::filesystem::path> bundlePaths{ modelPath };
			bundlePaths.insert(bundlePaths.end(), materialPaths.begin(), materialPaths.end());
			bundlePaths.insert(bundlePaths.end(), texturePaths.begin(), texturePaths.end());
			bundlePaths.insert(bundlePaths.end(), clipPaths.begin(), clipPaths.end());
			std::vector<Digest> bundleHashes;
			for (const auto& path : bundlePaths)
			{
				auto file = lockImportFile(path);
				Digest digest{};
				if (!file || !Detail::digestLockedAssetFile(file.get(), digest)) return fail();
				bundleHashes.push_back(digest);
			}
			const auto sourceText = String::fromWide(canonicalSource.c_str());
			if (sourceText.size() == 0 || sourceText.size() > 65535) return fail();
			flatbuffers::FlatBufferBuilder builder;
			std::vector<std::uint8_t> markerData = sourceHashes;
			for (const auto& digest : bundleHashes)
				markerData.insert(markerData.end(), digest.begin(), digest.end());
			Serialization::FinishAssetSourceFileBuffer(builder, Serialization::CreateAssetSourceFile(
				builder, 4, builder.CreateString(sourceText.view()), builder.CreateVector(markerData)));
			if (!Serialization::FlatBufferWriter{}.saveAtomic(stage / PENDING_MARKER,
				{ builder.GetBufferPointer(), builder.GetSize() })) return fail();
			const auto destination = destinationRoot / stage.filename();
			if (!MoveFileExW(stage.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH))
			{
				LOG_ERROR("[ManagedAssetImport] Cannot publish model bundle (Windows error: {}).", GetLastError());
				return fail();
			}
			std::vector<LockedFile> bundleLocks;
			for (std::size_t i = 0; i < bundlePaths.size(); ++i)
			{
				auto file = lockImportFile(destination / bundlePaths[i].filename());
				Digest digest{};
				if (!file || !Detail::digestLockedAssetFile(file.get(), digest) || digest != bundleHashes[i])
				{
					LOG_ERROR("[ManagedAssetImport] Published model bundle changed; it remains pending.");
					return {};
				}
				bundleLocks.push_back(std::move(file));
			}
			std::vector<std::pair<AssetGUID, std::filesystem::path>> entries;
			entries.emplace_back(modelGuid, destination / modelPath.filename());
			for (std::size_t i = 0; i < materials.size(); ++i)
				entries.emplace_back(materials[i].material.guid, destination / materialPaths[i].filename());
			for (std::size_t i = 0; i < textures.size(); ++i)
				entries.emplace_back(textures[i].guid, destination / texturePaths[i].filename());
			for (std::size_t i = 0; i < clips.size(); ++i)
				entries.emplace_back(clips[i].guid, destination / clipPaths[i].filename());
			if (!AssetRegistry::instance().registerExistingGuids(entries))
			{
				LOG_ERROR("[ManagedAssetImport] Model bundle remains pending and requires inspection: {}",
					String::fromWide(destination.c_str()).c_str());
				return {};
			}
			output = (destination / modelPath.filename()).lexically_relative(root);
			if (!std::filesystem::remove(destination / PENDING_MARKER, error) || error)
				LOG_WARNING("[ManagedAssetImport] Registered model bundle retains its pending marker.");
			return modelGuid;
		}
	}

	AssetGUID ManagedAssetImport::material(const std::filesystem::path& source, std::filesystem::path& output)
	{
		const auto sourcePath = source;
		output.clear();
		MaterialAsset before;
		const bool allowManagedTextures = isInsideAssets(sourcePath);
		if (!hasExtension(sourcePath, L".mat", L".material"))
		{
			LOG_ERROR("[ManagedAssetImport] Unsupported material extension.");
			return {};
		}
		LockedFile sourceLock;
		if (!allowManagedTextures)
		{
			sourceLock = lockExternalSource(sourcePath);
			if (!sourceLock || !canInspectExternalTerrain(sourcePath, false))
			{
				LOG_ERROR("[ManagedAssetImport] Cannot inspect external material dependencies.");
				return {};
			}
		}
		if (!Serialization::MaterialSerializer{}.load(sourcePath, before))
		{
			LOG_ERROR("[ManagedAssetImport] Material has unsupported or invalid dependencies.");
			return {};
		}
		if (!allowManagedTextures && !before.terrain
			&& std::any_of(Serialization::MATERIAL_TEXTURE_PATH_MEMBERS.begin(),
				Serialization::MATERIAL_TEXTURE_PATH_MEMBERS.end(),
				[&before](const auto member) { return !(before.textures.*member).empty(); }))
			return importExternalMaterialBundle(sourcePath, output);
		if (!canImportMaterial(before, allowManagedTextures))
		{
			LOG_ERROR("[ManagedAssetImport] Material has unsupported or invalid dependencies.");
			return {};
		}
		std::filesystem::path registered;
		std::error_code error;
		if (AssetRegistry::instance().find(before.guid, registered)
			&& (!std::filesystem::equivalent(sourcePath, registered, error) || error))
		{
			LOG_ERROR("[ManagedAssetImport] Material GUID is already registered to another file.");
			return {};
		}
		const MaterialHandle existing = MaterialManager::instance().findByGuid(before.guid);
		if (existing.isValid())
		{
			const auto existingPath = MaterialManager::instance().getPath(existing);
			error.clear();
			if (existingPath.empty() || !std::filesystem::equivalent(sourcePath, existingPath, error) || error)
			{
				LOG_ERROR("[ManagedAssetImport] Material GUID is already loaded from another source.");
				return {};
			}
		}
		std::filesystem::path path;
		bool copied = false;
		if (!copyAsset(sourcePath, L"Materials", path, copied))
			return {};
		if (copied && allowManagedTextures)
		{
			LOG_ERROR("[ManagedAssetImport] Material source changed location during import.");
			reportRetainedCopy(path, copied);
			return {};
		}
		MaterialAsset after;
		if (!Serialization::MaterialSerializer{}.load(path, after) || after.guid != before.guid
			|| !canImportMaterial(after, allowManagedTextures) || !noOwnedGuidConflicts({ after.guid }, path)
			|| !AssetRegistry::instance().registerExistingGuid(path, after.guid))
		{
			reportRetainedCopy(path, copied);
			return {};
		}
		if (copied && !AssetRegistry::instance().recordSource(after.guid, sourcePath))
			LOG_ERROR("[ManagedAssetImport] Material imported, but its source was not recorded.");
		output = std::move(path);
		return after.guid;
	}

	AssetGUID ManagedAssetImport::model(const std::filesystem::path& source, std::filesystem::path& output)
	{
		const auto sourcePath = source;
		output.clear();
		ModelResource before;
		const bool allowManagedTextures = isInsideAssets(sourcePath);
		if (!hasExtension(sourcePath, L".model", L".mdl"))
		{
			LOG_ERROR("[ManagedAssetImport] Unsupported model extension.");
			return {};
		}
		LockedFile sourceLock;
		if (!allowManagedTextures)
		{
			sourceLock = lockExternalSource(sourcePath);
			if (!sourceLock || !canInspectExternalTerrain(sourcePath, true))
			{
				LOG_ERROR("[ManagedAssetImport] Cannot inspect external model dependencies.");
				return {};
			}
		}
		if (!Serialization::ModelSerializer{}.load(sourcePath, before))
		{
			LOG_ERROR("[ManagedAssetImport] Model could not be loaded.");
			return {};
		}
		if (!allowManagedTextures && (!before.animationClipPaths.empty() || !before.animationClipGuids.empty()
			|| std::any_of(before.materialSlots.begin(), before.materialSlots.end(),
			[](const ModelMaterialSlot& slot) { return !slot.defaultMaterialPath.empty(); })
			|| std::any_of(before.embeddedMaterials.begin(), before.embeddedMaterials.end(), [](const MaterialAsset& material)
				{
					return std::any_of(Serialization::MATERIAL_TEXTURE_PATH_MEMBERS.begin(),
						Serialization::MATERIAL_TEXTURE_PATH_MEMBERS.end(),
						[&material](const auto member) { return !(material.textures.*member).empty(); });
				})))
			return importExternalModelBundle(std::move(before), sourcePath, output);
		if (!canImportModel(before, allowManagedTextures))
		{
			LOG_ERROR("[ManagedAssetImport] Model has unsupported dependencies or conflicting embedded materials.");
			return {};
		}
		std::filesystem::path path;
		bool copied = false;
		if (!copyAsset(sourcePath, L"Models", path, copied))
			return {};
		if (copied && allowManagedTextures)
		{
			LOG_ERROR("[ManagedAssetImport] Model source changed location during import.");
			reportRetainedCopy(path, copied);
			return {};
		}
		ModelResource after;
		if (!Serialization::ModelSerializer{}.load(path, after) || !canImportModel(after, allowManagedTextures))
		{
			reportRetainedCopy(path, copied);
			return {};
		}
		std::unordered_set<AssetGUID, ObjectGUIDHash> embeddedGuids;
		for (std::size_t i = 0; i < after.embeddedMaterials.size(); ++i)
			if (after.materialSlots[i].defaultMaterialPath.empty() && after.embeddedMaterials[i].guid.isValid())
				embeddedGuids.insert(after.embeddedMaterials[i].guid);
		if (!noOwnedGuidConflicts(embeddedGuids, path, {},
			after.animationClipPaths.empty() ? nullptr : &after))
		{
			reportRetainedCopy(path, copied);
			return {};
		}
		const AssetGUID guid = AssetRegistry::instance().registerPath(path);
		if (!guid.isValid())
		{
			reportRetainedCopy(path, copied);
			return {};
		}
		if (copied && !AssetRegistry::instance().recordSource(guid, sourcePath))
			LOG_ERROR("[ManagedAssetImport] Model imported, but its source was not recorded.");
		output = std::move(path);
		return guid;
	}
}
