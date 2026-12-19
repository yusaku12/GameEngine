#include "Pch.h"
#include <flatbuffers/flatbuffers.h>
#include "Generated\FlatBuffers\ModelRendererComponent_generated.h"
#include "Components\Rendering\ModelRendererComponent.h"
#include "Assets\AssetRegistry.h"
#include "Assets\ManagedAssetImport.h"
#include "Assets\Material\MaterialManager.h"
#include "Assets\Model\ModelManager.h"
#include "Components\Animation\AnimatorComponent.h"
#include "Core\GameObject\ComponentRegistry.h"
#include "Core\GameObject\GameObject.h"
#include "Core\Scene\SceneManager.h"
#include "Core\Serialization\AssetReferencePaths.h"
#include "Core\Serialization\SerializationVersions.h"
#include "Editor\Assets\AssetActions.h"
#include "Core\System\Dialog.h"
#include "Core\Threading\MainThreadDispatcher.h"
#include "Graphics\Renderer\ModelRenderSubmission.h"
#include "Graphics\Texture\TextureManager.h"
#include <imgui.h>
#include "Core\CoreDefines.h"
#include "Core\Logging\Logger.h"
#include "Core\Containers\String.h"
#include "Core\Math\MathTypes.h"
#include "Core\Math\Transform.h"
#include "Core\GameObject\Component.h"
#include "Core\Scene\Scene.h"
#include "Core\Math\MathFunction.h"

namespace Engine
{
	namespace
	{
		const ComponentTypeID modelRendererType = ComponentRegistry::instance().registerType<ModelRendererComponent>(
			"Model Renderer", false, false, true);

		bool matchesRegisteredFile(const AssetGUID& guid, const std::filesystem::path& path)
		{
			std::filesystem::path registered;
			std::error_code error;
			if (!guid.isValid() || path.empty() || !AssetRegistry::instance().resolve(guid, registered)
				|| !std::filesystem::equivalent(path, registered, error) || error)
			{
				LOG_ERROR("[ModelRenderer] Loaded asset does not match the registered file.");
				return false;
			}
			return true;
		}

		bool updateRegisteredHint(const AssetGUID& guid, std::filesystem::path& path)
		{
			std::filesystem::path registered;
			if (!AssetRegistry::instance().find(guid, registered)) return true;
			std::error_code error;
			const bool oldExists = !path.empty() && std::filesystem::exists(path, error);
			if (error)
			{
				LOG_ERROR("[ModelRenderer] Cannot inspect loaded asset path: {}", error.message());
				return false;
			}
			const bool registeredExists = std::filesystem::exists(registered, error);
			if (error)
			{
				LOG_ERROR("[ModelRenderer] Cannot inspect registered asset path: {}", error.message());
				return false;
			}
			if (oldExists && registeredExists && !std::filesystem::equivalent(path, registered, error))
			{
				LOG_ERROR("[ModelRenderer] Loaded asset and registered asset differ; reassign before saving.");
				return false;
			}
			if (error)
			{
				LOG_ERROR("[ModelRenderer] Cannot compare asset paths: {}", error.message());
				return false;
			}
			path = std::move(registered);
			return true;
		}

		struct MaterialTextureDescriptor
		{
			const char* name;
			AssetGUID MaterialTextureReferences::* member;
			std::filesystem::path MaterialTextureReferences::* pathMember;
		};

		constexpr std::array MATERIAL_TEXTURES = {
			MaterialTextureDescriptor{ "Base Color", &MaterialTextureReferences::baseColor, &MaterialTextureReferences::baseColorPath },
			MaterialTextureDescriptor{ "Normal", &MaterialTextureReferences::normal, &MaterialTextureReferences::normalPath },
			MaterialTextureDescriptor{ "Metallic-Roughness", &MaterialTextureReferences::metallicRoughness, &MaterialTextureReferences::metallicRoughnessPath },
			MaterialTextureDescriptor{ "Ambient Occlusion", &MaterialTextureReferences::ambientOcclusion, &MaterialTextureReferences::ambientOcclusionPath },
			MaterialTextureDescriptor{ "Emissive", &MaterialTextureReferences::emissive, &MaterialTextureReferences::emissivePath },
		};

		MaterialParameterValues parameterValues(const MaterialAsset& material) noexcept
		{
			return {
				.baseColor = material.baseColor,
				.metallic = material.metallic,
				.roughness = material.roughness,
				.emissiveIntensity = material.emissiveIntensity,
				.normalScale = material.normalScale,
				.emissiveColor = material.emissiveColor,
				.occlusionStrength = material.occlusionStrength,
				.alphaCutoff = material.alphaCutoff,
			};
		}

		void applyParameterValues(MaterialAsset& material, const MaterialParameterValues& values) noexcept
		{
			material.baseColor = values.baseColor;
			material.metallic = values.metallic;
			material.roughness = values.roughness;
			material.emissiveColor = values.emissiveColor;
			material.emissiveIntensity = values.emissiveIntensity;
			material.normalScale = values.normalScale;
			material.occlusionStrength = values.occlusionStrength;
			material.alphaCutoff = values.alphaCutoff;
		}

		void setPropertyValue(MaterialPropertyBlock& block, const MaterialParameterDescriptor& descriptor,
			const void* value) noexcept
		{
			if (descriptor.type == MaterialParameterType::Float)
				block.setFloat(descriptor.id, *static_cast<const float*>(value));
			else if (descriptor.type == MaterialParameterType::Vector3)
				block.setVector3(descriptor.id, *static_cast<const Vector3*>(value));
			else
				block.setVector4(descriptor.id, *static_cast<const Vector4*>(value));
		}

		void drawParameterEditor(MaterialPropertyBlock& block)
		{
			MaterialParameterValues values = block.getValues();
			const std::span<const MaterialParameterDescriptor> parameters = MaterialParameterLayout::standard();
			for (std::size_t index = 0; index < parameters.size(); ++index)
			{
				const MaterialParameterDescriptor& parameter = parameters[index];
				const std::uint32_t bit = 1u << static_cast<std::uint32_t>(index);
				bool overridden = (block.getOverrideMask() & bit) != 0;
				ImGui::PushID(static_cast<int>(parameter.id));
				if (ImGui::Checkbox("##Override", &overridden))
				{
					if (overridden)
					{
						const auto* value = reinterpret_cast<const std::byte*>(&values) + parameter.offset;
						setPropertyValue(block, parameter, value);
					}
					else
					{
						block.clear(parameter.id);
					}
				}
				ImGui::SameLine();
				ImGui::BeginDisabled(!overridden);
				auto* value = reinterpret_cast<std::byte*>(&values) + parameter.offset;
				bool changed = false;
				if (parameter.type == MaterialParameterType::Float)
					changed = ImGui::SliderFloat(parameter.name.data(), reinterpret_cast<float*>(value), parameter.minimum, parameter.maximum);
				else if (parameter.type == MaterialParameterType::Vector3)
					changed = ImGui::ColorEdit3(parameter.name.data(), reinterpret_cast<float*>(value));
				else
					changed = ImGui::ColorEdit4(parameter.name.data(), reinterpret_cast<float*>(value));
				if (changed)
					setPropertyValue(block, parameter, value);
				ImGui::EndDisabled();
				ImGui::PopID();
			}
		}

		void requestTextureSelection(const MaterialHandle handle,
			AssetGUID MaterialTextureReferences::* const member,
			std::filesystem::path MaterialTextureReferences::* const pathMember)
		{
			const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
			MainThreadDispatcher::instance().post([handle, member, pathMember, ownerWindow]
				{
					static constexpr std::array filters = {
						FileDialogFilter{ L"Texture Files", L"*.dds;*.png;*.jpg;*.jpeg;*.tga;*.bmp;*.hdr" },
						FileDialogFilter{ L"All Files", L"*.*" },
					};
					std::vector<std::filesystem::path> paths;
					if (Dialog::openFile(paths, L"テクスチャを選択", "Assets/Model/Textures", filters, false, ownerWindow)
						!= DialogResult::Ok || paths.empty())
					{
						return;
					}

					const std::shared_ptr<const MaterialAsset> current = MaterialManager::instance().get(handle);
					if (current == nullptr)
					{
						LOG_ERROR("[MaterialEditor] Texture selection discarded because the material no longer exists.");
						return;
					}
					std::filesystem::path importedPath;
					const AssetGUID textureGuid = TextureManager::instance().importAssetPath(paths.front(), importedPath);
					if (!textureGuid.isValid())
						return;
					MaterialAsset edited = *current;
					edited.textures.*member = textureGuid;
					edited.textures.*pathMember = importedPath;
					if (member == &MaterialTextureReferences::normal)
						edited.shaderKeywords |= toMask(MaterialKeyword::UseNormalMap);
					else if (member == &MaterialTextureReferences::emissive)
						edited.shaderKeywords |= toMask(MaterialKeyword::UseEmissiveMap);
					if (!MaterialManager::instance().update(handle, std::move(edited)))
						LOG_ERROR("[MaterialEditor] Texture assignment failed; imported file was retained: {}",
							String::fromWide(importedPath.c_str()).c_str());
				});
		}

		void requestMaterialSaveAs(const MaterialHandle handle)
		{
			const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
			MainThreadDispatcher::instance().post([handle, ownerWindow]
				{
					static constexpr std::array filters = {
						FileDialogFilter{ L"GameEngine Material", L"*.material;*.mat" },
						FileDialogFilter{ L"All Files", L"*.*" },
					};
					std::filesystem::path path;
					if (Dialog::saveFile(path, L"マテリアルを保存", "Assets/Materials", L"material", filters, ownerWindow)
						== DialogResult::Ok && !MaterialManager::instance().save(handle, path))
					{
						LOG_ERROR("[MaterialEditor] Material Save As failed: {}", path.string());
					}
				});
		}

		void requestModelSaveAs(const ModelHandle handle)
		{
			const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
			MainThreadDispatcher::instance().post([handle, ownerWindow]
				{
					static constexpr std::array filters = {
						FileDialogFilter{ L"GameEngine Model", L"*.model;*.mdl" },
						FileDialogFilter{ L"All Files", L"*.*" },
					};
					std::filesystem::path path;
					if (Dialog::saveFile(path, L"モデルを保存", "Assets/Models", L"model", filters, ownerWindow)
						== DialogResult::Ok && !ModelManager::instance().save(handle, path))
					{
						LOG_ERROR("[ModelEditor] Model Save As failed: {}", path.string());
					}
				});
		}

		void drawSharedMaterial(const MaterialHandle handle, const AssetGUID& managedGuid)
		{
			MaterialManager& manager = MaterialManager::instance();
			const std::shared_ptr<const MaterialAsset> current = manager.get(handle);
			if (current == nullptr)
				return;

			MaterialAsset edited = *current;
			MaterialParameterValues values = parameterValues(edited);
			bool changed = false;
			ImGui::Text("Shared Material");
			ImGui::TextWrapped("Name: %s", edited.name.c_str());
			for (const MaterialParameterDescriptor& parameter : MaterialParameterLayout::standard())
			{
				auto* value = reinterpret_cast<std::byte*>(&values) + parameter.offset;
				if (parameter.type == MaterialParameterType::Float)
					changed = ImGui::SliderFloat(parameter.name.data(), reinterpret_cast<float*>(value), parameter.minimum, parameter.maximum) || changed;
				else if (parameter.type == MaterialParameterType::Vector3)
					changed = ImGui::ColorEdit3(parameter.name.data(), reinterpret_cast<float*>(value)) || changed;
				else
					changed = ImGui::ColorEdit4(parameter.name.data(), reinterpret_cast<float*>(value)) || changed;
			}
			if (changed)
			{
				applyParameterValues(edited, values);
				manager.update(handle, edited);
			}

			if (ImGui::TreeNodeEx("Textures", ImGuiTreeNodeFlags_DefaultOpen))
			{
				TextureManager& textures = TextureManager::instance();
				for (const MaterialTextureDescriptor& texture : MATERIAL_TEXTURES)
				{
					ImGui::PushID(texture.name);
					const AssetGUID textureGuid = edited.textures.*texture.member;
					std::filesystem::path texturePath = edited.textures.*texture.pathMember;
					if (texturePath.empty())
						texturePath = textures.getAssetPath(textureGuid);
					ImGui::TextUnformatted(texture.name);
					ImGui::SameLine(150.0f);
					ImGui::TextDisabled("%s", texturePath.empty() ? "None" : texturePath.filename().string().c_str());
					ImGui::Button("Drop compatible texture here", ImVec2(-1.0f, 0.0f));
					std::filesystem::path droppedTexturePath;
					if (Editor::AssetActions::acceptAssetDrop(droppedTexturePath))
					{
						std::filesystem::path importedPath;
						const AssetGUID droppedGuid = textures.importAssetPath(droppedTexturePath, importedPath);
						if (!droppedGuid.isValid())
							LOG_ERROR("[MaterialEditor] Dropped texture could not be imported or registered.");
						else
						{
							MaterialAsset withTexture = edited;
							withTexture.textures.*texture.member = droppedGuid;
							withTexture.textures.*texture.pathMember = importedPath;
							if (texture.member == &MaterialTextureReferences::normal)
								withTexture.shaderKeywords |= toMask(MaterialKeyword::UseNormalMap);
							else if (texture.member == &MaterialTextureReferences::emissive)
								withTexture.shaderKeywords |= toMask(MaterialKeyword::UseEmissiveMap);
							if (!manager.update(handle, std::move(withTexture)))
								LOG_ERROR("[MaterialEditor] Dropped texture could not be assigned.");
						}
					}
					if (ImGui::Button("Select..."))
						requestTextureSelection(handle, texture.member, texture.pathMember);
					ImGui::SameLine();
					ImGui::BeginDisabled(!textureGuid.isValid());
					if (ImGui::Button("Clear"))
					{
						MaterialAsset withoutTexture = edited;
						withoutTexture.textures.*texture.member = {};
						(withoutTexture.textures.*texture.pathMember).clear();
						if (texture.member == &MaterialTextureReferences::normal)
							withoutTexture.shaderKeywords &= ~toMask(MaterialKeyword::UseNormalMap);
						else if (texture.member == &MaterialTextureReferences::emissive)
							withoutTexture.shaderKeywords &= ~toMask(MaterialKeyword::UseEmissiveMap);
						manager.update(handle, std::move(withoutTexture));
					}
					ImGui::EndDisabled();
					ImGui::PopID();
				}
				ImGui::TreePop();
			}

			const std::filesystem::path materialPath = manager.getPath(handle);
			if (materialPath.empty())
			{
				ImGui::TextDisabled("Stored in Model. Save the Model to persist changes.");
			}
			else
			{
				if (ImGui::Button("Save") && !manager.save(handle))
					LOG_ERROR("[MaterialEditor] Material Save failed: {}", materialPath.string());
				ImGui::SameLine();
				if (ImGui::Button("Save As..."))
					requestMaterialSaveAs(handle);
			}
			if (managedGuid.isValid())
			{
				ImGui::PushID("ManagedMaterialSource");
				Editor::AssetActions::drawLinkSourceButton(managedGuid);
				ImGui::PopID();
			}
		}
	}

	ModelRendererComponent::ModelRendererComponent() noexcept
		: m_objectID(allocateModelRenderObjectID())
	{
		GE_UNUSED(modelRendererType);
	}

	void ModelRendererComponent::setModel(const ModelHandle model) noexcept
	{
		const std::shared_ptr<const ModelResource> previousModel = ModelManager::instance().get(m_model);
		const std::shared_ptr<const ModelResource> nextModel = ModelManager::instance().get(model);
		std::vector<MaterialHandle> nextOverrides(nextModel ? nextModel->materialSlots.size() : 0);
		std::vector<AssetGUID> nextManaged(nextOverrides.size());

		if (previousModel != nullptr && nextModel != nullptr)
		{
			for (std::size_t nextIndex = 0; nextIndex < nextModel->materialSlots.size(); ++nextIndex)
			{
				const std::string& slotName = nextModel->materialSlots[nextIndex].name;
				const auto previousSlot = std::find_if(previousModel->materialSlots.begin(), previousModel->materialSlots.end(),
					[&slotName](const ModelMaterialSlot& slot) { return slot.name == slotName; });
				if (previousSlot == previousModel->materialSlots.end())
					continue;
				const std::size_t previousIndex = static_cast<std::size_t>(previousSlot - previousModel->materialSlots.begin());
				if (previousIndex < m_materialOverrides.size())
				{
					nextOverrides[nextIndex] = m_materialOverrides[previousIndex];
					if (previousIndex < m_managedMaterialOverrides.size())
						nextManaged[nextIndex] = m_managedMaterialOverrides[previousIndex];
				}
			}
		}

		m_model = model;
		m_managedModelGuid = {};
		m_materialOverrides = std::move(nextOverrides);
		m_managedMaterialOverrides = std::move(nextManaged);
		m_pendingMaterialOverrides.clear();
	}

	bool ModelRendererComponent::setManagedModel(const ModelHandle model, const AssetGUID& guid)
	{
		if (ModelManager::instance().get(model) == nullptr
			|| !matchesRegisteredFile(guid, ModelManager::instance().getPath(model)))
			return false;
		setModel(model);
		m_managedModelGuid = guid;
		return true;
	}

	bool ModelRendererComponent::setMaterialOverride(const std::size_t slotIndex, const MaterialHandle material) noexcept
	{
		const std::shared_ptr<const ModelResource> model = ModelManager::instance().get(m_model);
		if (model == nullptr || slotIndex >= model->materialSlots.size())
			return false;
		if (material.isValid() && MaterialManager::instance().get(material) == nullptr)
			return false;
		if (m_materialOverrides.size() != model->materialSlots.size())
			m_materialOverrides.resize(model->materialSlots.size());
		if (m_managedMaterialOverrides.size() != model->materialSlots.size())
			m_managedMaterialOverrides.resize(model->materialSlots.size());
		m_materialOverrides[slotIndex] = material;
		m_managedMaterialOverrides[slotIndex] = {};
		return true;
	}

	bool ModelRendererComponent::setManagedMaterialOverride(const std::size_t slotIndex, const MaterialHandle material)
	{
		const auto snapshot = MaterialManager::instance().get(material);
		if (snapshot == nullptr || !matchesRegisteredFile(snapshot->guid, MaterialManager::instance().getPath(material))
			|| !setMaterialOverride(slotIndex, material))
			return false;
		m_managedMaterialOverrides[slotIndex] = snapshot->guid;
		return true;
	}

	void ModelRendererComponent::clearMaterialOverride(const std::size_t slotIndex) noexcept
	{
		if (slotIndex < m_materialOverrides.size())
			m_materialOverrides[slotIndex] = MaterialHandle::Invalid();
		if (slotIndex < m_managedMaterialOverrides.size())
			m_managedMaterialOverrides[slotIndex] = {};
	}

	std::uint32_t ModelRendererComponent::getPayloadVersion() const noexcept
	{
		return Serialization::CURRENT_MODEL_RENDERER_COMPONENT_VERSION;
	}

	bool ModelRendererComponent::serializePayload(std::vector<std::uint8_t>& payload) const
	{
		flatbuffers::FlatBufferBuilder builder(256);
		std::filesystem::path modelPath = ModelManager::instance().getPath(m_model);
		if (m_managedModelGuid.isValid() && !updateRegisteredHint(m_managedModelGuid, modelPath))
			return false;
		std::string modelExtension = modelPath.extension().string();
		std::transform(modelExtension.begin(), modelExtension.end(), modelExtension.begin(),
			[](const unsigned char character) { return static_cast<char>(std::tolower(character)); });
		if (m_model.isValid() && modelExtension != ".model" && modelExtension != ".mdl")
		{
			LOG_ERROR("[ModelRenderer] Scene保存前にモデルをModel Assetとして保存してください");
			return false;
		}

		std::vector<flatbuffers::Offset<Serialization::ModelMaterialOverride>> overrides;
		std::vector<flatbuffers::Offset<flatbuffers::String>> defaultMaterialPaths;
		const std::shared_ptr<const ModelResource> model = ModelManager::instance().get(m_model);
		if (model != nullptr)
		{
			MaterialManager& materials = MaterialManager::instance();
			overrides.reserve(m_materialOverrides.size());
			defaultMaterialPaths.reserve(model->materialSlots.size());
			for (const ModelMaterialSlot& slot : model->materialSlots)
			{
				std::filesystem::path materialPath = slot.defaultMaterialPath;
				if (materialPath.empty())
					materialPath = materials.getPath(materials.findByGuid(slot.defaultMaterialGuid));
				std::string encodedPath;
				if (!Serialization::encodeSerializedPath(materialPath, encodedPath)) return false;
				defaultMaterialPaths.push_back(builder.CreateString(encodedPath));
			}
			for (std::size_t slotIndex = 0; slotIndex < m_materialOverrides.size(); ++slotIndex)
			{
				const MaterialHandle handle = m_materialOverrides[slotIndex];
				const std::shared_ptr<const MaterialAsset> material = materials.get(handle);
				const AssetGUID managedGuid = getManagedMaterialOverrideGuid(slotIndex);
				if (slotIndex >= model->materialSlots.size())
				{
					if (managedGuid.isValid())
					{
						LOG_ERROR("[ModelRenderer] Managed material override has no model slot.");
						return false;
					}
					continue;
				}
				if (material == nullptr && managedGuid.isValid())
				{
					std::filesystem::path registered;
					AssetRegistry::instance().find(managedGuid, registered);
					std::string encodedPath;
					if (!Serialization::encodeSerializedPath(registered, encodedPath)) return false;
					const Serialization::AssetGuid guid(managedGuid.high, managedGuid.low);
					overrides.push_back(Serialization::CreateModelMaterialOverride(builder,
						builder.CreateString(model->materialSlots[slotIndex].name),
						static_cast<std::uint32_t>(slotIndex), &guid, builder.CreateString(encodedPath), true));
					continue;
				}
				if (material == nullptr)
					continue;
				if (managedGuid.isValid() && managedGuid != material->guid)
				{
					LOG_ERROR("[ModelRenderer] Managed material handle no longer matches its ID.");
					return false;
				}
				const bool managed = managedGuid.isValid();
				std::filesystem::path materialPath = materials.getPath(handle);
				if (managed && !updateRegisteredHint(material->guid, materialPath)) return false;
				const AssetGUID& defaultGuid = model->materialSlots[slotIndex].defaultMaterialGuid;
				const bool isModelDefault = material->guid == defaultGuid;
				const bool isBuiltIn = handle == materials.getDefaultMaterial() || handle == materials.getErrorMaterial();
				if (materialPath.empty() && isModelDefault)
					continue;
				if (materialPath.empty() && !isModelDefault && !isBuiltIn)
				{
					LOG_ERROR("[ModelRenderer] Scene保存前にOverride MaterialをAssetとして保存してください: {}",
						material->name);
					return false;
				}

				const Serialization::AssetGuid guid(material->guid.high, material->guid.low);
				std::string encodedPath;
				if (!Serialization::encodeSerializedPath(materialPath, encodedPath)) return false;
				overrides.push_back(Serialization::CreateModelMaterialOverride(builder,
					builder.CreateString(model->materialSlots[slotIndex].name),
					static_cast<std::uint32_t>(slotIndex), &guid,
					builder.CreateString(encodedPath), managed));
			}
			for (const PendingMaterialOverride& pending : m_pendingMaterialOverrides)
			{
				if (pending.slotIndex >= model->materialSlots.size() || !pending.materialGuid.isValid())
					return false;
				const Serialization::AssetGuid guid(pending.materialGuid.high, pending.materialGuid.low);
				overrides.push_back(Serialization::CreateModelMaterialOverride(builder,
					builder.CreateString(model->materialSlots[pending.slotIndex].name),
					static_cast<std::uint32_t>(pending.slotIndex), &guid, builder.CreateString("")));
			}
		}

		std::string encodedModelPath;
		if (!Serialization::encodeSerializedPath(modelPath, encodedModelPath)) return false;
		const Serialization::AssetGuid modelGuid(m_managedModelGuid.high, m_managedModelGuid.low);
		const auto root = Serialization::CreateModelRendererComponentPayload(builder,
			builder.CreateString(encodedModelPath), builder.CreateVector(overrides),
			builder.CreateVector(defaultMaterialPaths), m_castShadows, m_receiveSssr,
			m_managedModelGuid.isValid() ? &modelGuid : nullptr);
		Serialization::FinishModelRendererComponentPayloadBuffer(builder, root);
		payload.assign(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
		return true;
	}

	bool ModelRendererComponent::deserializePayload(const std::uint32_t version,
		const std::span<const std::uint8_t> payload)
	{
		if ((version != 2 && version != Serialization::CURRENT_MODEL_RENDERER_COMPONENT_VERSION)
			|| payload.size() < sizeof(flatbuffers::uoffset_t) + flatbuffers::kFileIdentifierLength
			|| !Serialization::ModelRendererComponentPayloadBufferHasIdentifier(payload.data()))
			return false;
		flatbuffers::Verifier verifier(payload.data(), payload.size());
		if (!Serialization::VerifyModelRendererComponentPayloadBuffer(verifier))
			return false;
		const Serialization::ModelRendererComponentPayload* source =
			Serialization::GetModelRendererComponentPayload(payload.data());
		if (source == nullptr || source->model_path() == nullptr)
			return false;

		std::filesystem::path modelPath;
		if (!Serialization::decodeSerializedPath(source->model_path()->string_view(), version >= 3, modelPath)) return false;
		AssetGUID modelGuid;
		if (version >= 3 && source->model_asset_guid() != nullptr)
		{
			modelGuid = { source->model_asset_guid()->high(), source->model_asset_guid()->low() };
			if (!modelGuid.isValid())
			{
				LOG_ERROR("[ModelRenderer] Managed model ID is invalid.");
				return false;
			}
			if (!AssetRegistry::instance().resolve(modelGuid, modelPath))
				return false;
		}
		ModelHandle model = ModelHandle::Invalid();
		if (!modelPath.empty())
		{
			model = ModelManager::instance().load(modelPath);
			if (!model.isValid())
			{
				LOG_ERROR("[ModelRenderer] Modelの復元に失敗しました: {}", String::fromWide(modelPath.c_str()).c_str());
				return false;
			}
		}
		if (modelGuid.isValid())
		{
			if (!setManagedModel(model, modelGuid)) return false;
		}
		else
			setModel(model);
		m_castShadows = source->cast_shadows();
		m_receiveSssr = source->receive_sssr();
		m_pendingMaterialOverrides.clear();

		const std::shared_ptr<const ModelResource> modelResource = ModelManager::instance().get(m_model);
		const auto* overrides = source->material_overrides();
		const auto* defaultMaterialPaths = source->default_material_paths();
		if (modelResource == nullptr && ((overrides != nullptr && !overrides->empty())
			|| (defaultMaterialPaths != nullptr && !defaultMaterialPaths->empty())))
			return false;
		if (modelResource != nullptr && defaultMaterialPaths != nullptr
			&& defaultMaterialPaths->size() != modelResource->materialSlots.size())
			return false;

		MaterialManager& materials = MaterialManager::instance();
		if (modelResource != nullptr && defaultMaterialPaths != nullptr)
		{
			const std::size_t count = std::min(modelResource->materialSlots.size(),
				static_cast<std::size_t>(defaultMaterialPaths->size()));
			for (std::size_t slotIndex = 0; slotIndex < count; ++slotIndex)
			{
				const flatbuffers::String* savedPath = defaultMaterialPaths->Get(static_cast<flatbuffers::uoffset_t>(slotIndex));
				const ModelMaterialSlot& slot = modelResource->materialSlots[slotIndex];
				if (savedPath == nullptr || savedPath->size() == 0 || !slot.defaultMaterialGuid.isValid())
					continue;
				std::filesystem::path decodedPath;
				if (!Serialization::decodeSerializedPath(savedPath->string_view(), version >= 3, decodedPath)) return false;
				const MaterialHandle material = materials.load(decodedPath);
				const std::shared_ptr<const MaterialAsset> loaded = materials.get(material);
				if (loaded == nullptr || loaded->guid != slot.defaultMaterialGuid)
				{
					LOG_ERROR("[ModelRenderer] Default Materialの復元に失敗しました: {}", savedPath->str());
					return false;
				}
			}
		}

		if (overrides == nullptr)
			return true;
		std::vector<bool> restoredSlots(modelResource->materialSlots.size(), false);
		for (const Serialization::ModelMaterialOverride* savedOverride : *overrides)
		{
			if (savedOverride == nullptr || savedOverride->slot_name() == nullptr
				|| savedOverride->material_guid() == nullptr)
				return false;
			const std::string slotName = savedOverride->slot_name()->str();
			std::size_t slotIndex = savedOverride->slot_index();
			if (slotIndex >= modelResource->materialSlots.size()
				|| modelResource->materialSlots[slotIndex].name != slotName)
			{
				const auto match = std::find_if(modelResource->materialSlots.begin(), modelResource->materialSlots.end(),
					[&slotName](const ModelMaterialSlot& slot) { return slot.name == slotName; });
				if (match == modelResource->materialSlots.end())
					continue;
				if (std::find_if(std::next(match), modelResource->materialSlots.end(),
					[&slotName](const ModelMaterialSlot& slot) { return slot.name == slotName; })
					!= modelResource->materialSlots.end())
					continue;
				slotIndex = static_cast<std::size_t>(match - modelResource->materialSlots.begin());
			}
			if (restoredSlots[slotIndex])
				return false;
			restoredSlots[slotIndex] = true;

			const AssetGUID materialGuid{ savedOverride->material_guid()->high(), savedOverride->material_guid()->low() };
			MaterialHandle material = MaterialHandle::Invalid();
			const bool managed = version >= 3 && savedOverride->managed();
			std::filesystem::path decodedPath;
			if (savedOverride->material_path()
				&& !Serialization::decodeSerializedPath(savedOverride->material_path()->string_view(), version >= 3, decodedPath))
				return false;
			if (managed)
			{
				std::filesystem::path registered;
				if (!materialGuid.isValid())
				{
					LOG_ERROR("[ModelRenderer] Managed material ID is invalid.");
					return false;
				}
				if (!AssetRegistry::instance().resolve(materialGuid, registered))
					return false;
				material = materials.load(registered);
				const auto loaded = materials.get(material);
				if (loaded == nullptr || loaded->guid != materialGuid
					|| !setManagedMaterialOverride(slotIndex, material))
				{
					LOG_ERROR("[ModelRenderer] Managed Materialの復元に失敗しました.");
					return false;
				}
				continue;
			}
			if (!decodedPath.empty())
			{
				material = materials.load(decodedPath);
				const std::shared_ptr<const MaterialAsset> loaded = materials.get(material);
				if (loaded == nullptr || loaded->guid != materialGuid)
				{
					LOG_ERROR("[ModelRenderer] Override Materialの復元に失敗しました: {}",
						savedOverride->material_path()->str());
					return false;
				}
			}
			else
			{
				material = materials.findByGuid(materialGuid);
			}
			if (material.isValid())
				setMaterialOverride(slotIndex, material);
			else
				m_pendingMaterialOverrides.push_back({ slotIndex, materialGuid });
		}
		return true;
	}

	bool ModelRendererComponent::copyConfigurationTo(Component& destination) const
	{
		auto* target = dynamic_cast<ModelRendererComponent*>(&destination);
		if (target == nullptr)
		{
			LOG_ERROR("[Play] ModelRenderer clone type mismatch.");
			return false;
		}
		target->setModel(m_model);
		target->m_managedModelGuid = m_managedModelGuid;
		target->m_materialOverrides = m_materialOverrides;
		target->m_managedMaterialOverrides = m_managedMaterialOverrides;
		target->m_pendingMaterialOverrides = m_pendingMaterialOverrides;
		target->m_propertyBlock = m_propertyBlock;
		target->m_castShadows = m_castShadows;
		target->m_receiveSssr = m_receiveSssr;
		return true;
	}

	void ModelRendererComponent::onLateUpdate([[maybe_unused]] const float deltaTime)
	{
		m_submissionPending = false;
		m_pendingModelResource.reset();
		m_submissionMaterialOverrides.clear();

		if (!m_model.isValid() || getGameObject() == nullptr)
			return;

		const std::shared_ptr<const ModelResource> model = ModelManager::instance().get(m_model);
		if (model == nullptr)
			return;

		for (auto pending = m_pendingMaterialOverrides.begin(); pending != m_pendingMaterialOverrides.end();)
		{
			const MaterialHandle material = MaterialManager::instance().findByGuid(pending->materialGuid);
			if (material.isValid() && setMaterialOverride(pending->slotIndex, material))
				pending = m_pendingMaterialOverrides.erase(pending);
			else
				++pending;
		}

		const Matrix worldMatrix = getGameObject()->getWorldMatrix();
		const AnimatorComponent* const animator = getGameObject()->getComponent<AnimatorComponent>();
		auto skinningPalette = animator != nullptr && animator->isEnabled()
			? animator->getSkinningSnapshot() : nullptr;
		if (skinningPalette != nullptr && skinningPalette->skeletonGuid != model->skeletonAssetGuid)
			skinningPalette.reset();

		m_pendingModelResource = model;
		m_submissionMaterialOverrides = m_materialOverrides;
		m_pendingSubmission.model = m_model;
		m_pendingSubmission.materials.clear();
		m_pendingSubmission.materialProperties = m_propertyBlock;
		m_pendingSubmission.skinningPalette = std::move(skinningPalette);
		m_pendingSubmission.worldMatrix = worldMatrix;
		m_pendingSubmission.objectID = m_objectID;
		m_pendingSubmission.layer = getGameObject()->getLayer();
		m_pendingSubmission.castShadows = m_castShadows;
		m_pendingSubmission.receiveSssr = m_receiveSssr;
		m_submissionPending = true;
	}

	void ModelRendererComponent::submitPendingRender()
	{
		if (!m_submissionPending || m_pendingModelResource == nullptr)
			return;

		const ModelResource& model = *m_pendingModelResource;
		MaterialManager& materialManager = MaterialManager::instance();
		m_pendingSubmission.materials.resize(model.materialSlots.size());
		for (std::size_t slotIndex = 0; slotIndex < model.materialSlots.size(); ++slotIndex)
		{
			if (slotIndex < m_submissionMaterialOverrides.size()
				&& materialManager.get(m_submissionMaterialOverrides[slotIndex]) != nullptr)
			{
				m_pendingSubmission.materials[slotIndex] = m_submissionMaterialOverrides[slotIndex];
			}
			else
			{
				m_pendingSubmission.materials[slotIndex] = materialManager.findByGuid(
					model.materialSlots[slotIndex].defaultMaterialGuid);
			}
			if (materialManager.get(m_pendingSubmission.materials[slotIndex]) == nullptr)
				m_pendingSubmission.materials[slotIndex] = materialManager.getDefaultMaterial();
		}

		model.boundingBox.Transform(m_pendingSubmission.worldBounds, m_pendingSubmission.worldMatrix);
		ModelRenderSubmissionQueue::instance().submit(std::move(m_pendingSubmission));
		m_submissionMaterialOverrides.clear();
		m_pendingModelResource.reset();
		m_submissionPending = false;
	}

	void ModelRendererComponent::onImGui()
	{
		const std::shared_ptr<const ModelResource> model = ModelManager::instance().get(m_model);
		if (model != nullptr && !model->sourcePath.empty())
			ImGui::TextWrapped("Model: %s", model->sourcePath.string().c_str());
		else
			ImGui::TextDisabled("Model: None");

		ImGui::Button("Drop .model / .mdl asset here", ImVec2(-1.0f, 0.0f));
		std::filesystem::path droppedModelPath;
		if (Editor::AssetActions::acceptAssetDrop(droppedModelPath))
		{
			std::wstring extension = droppedModelPath.extension().wstring();
			std::transform(extension.begin(), extension.end(), extension.begin(),
				[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
			if (extension != L".model" && extension != L".mdl")
				m_loadStatus = "Only serialized .model and .mdl assets can be assigned here.";
			else
			{
				const ModelHandle droppedModel = ModelManager::instance().load(droppedModelPath);
				const AssetGUID droppedGuid = droppedModel.isValid()
					? AssetRegistry::instance().registerPath(droppedModelPath) : AssetGUID{};
				if (!droppedGuid.isValid() || !setManagedModel(droppedModel, droppedGuid))
					m_loadStatus = "Dropped model could not be loaded or registered; see the engine log.";
				else
					m_loadStatus = "Model assigned from Asset Browser.";
			}
		}

		if (m_managedModelGuid.isValid())
		{
			ImGui::PushID("ManagedModelSource");
			Editor::AssetActions::drawLinkSourceButton(m_managedModelGuid);
			ImGui::PopID();
		}

		if (ImGui::Button("Open Model..."))
		{
			const GameObject* const gameObject = getGameObject();
			if (gameObject != nullptr)
			{
				const ObjectGUID objectGuid = gameObject->getGUID();
				const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
				MainThreadDispatcher::instance().post([objectGuid, ownerWindow]
					{
						SceneManager& sceneManager = SceneManager::instance();
						GameObject* object = nullptr;
						if (Scene* scene = sceneManager.getActiveScene())
							object = scene->find(objectGuid);
						if (object == nullptr)
							object = sceneManager.getPersistentScene()->find(objectGuid);
						ModelRendererComponent* component = object != nullptr
							? object->getComponent<ModelRendererComponent>() : nullptr;
						if (component == nullptr)
							return;

						static constexpr std::array filters = {
							FileDialogFilter{ L"Model Files", L"*.model;*.mdl;*.fbx;*.obj;*.gltf;*.glb;*.dae;*.3ds;*.ply;*.stl;*.pmx" },
							FileDialogFilter{ L"GameEngine Model", L"*.model;*.mdl" },
							FileDialogFilter{ L"FBX", L"*.fbx" },
							FileDialogFilter{ L"glTF", L"*.gltf;*.glb" },
							FileDialogFilter{ L"All Files", L"*.*" },
						};
						std::filesystem::path initialPath = "Assets/Models";
						if (const std::shared_ptr<const ModelResource> current = ModelManager::instance().get(component->getModel());
							current != nullptr && !current->sourcePath.empty())
						{
							initialPath = current->sourcePath;
						}

						std::vector<std::filesystem::path> paths;
						const DialogResult result = Dialog::openFile(
							paths, L"モデルを開く", initialPath, filters, false, ownerWindow);
						if (result == DialogResult::Cancel)
							return;
						if (result != DialogResult::Ok || paths.empty())
						{
							component->m_loadStatus = "Model dialog failed.";
							return;
						}

						const ModelHandle handle = ModelManager::instance().load(paths.front());
						if (!handle.isValid())
						{
							component->m_loadStatus = "Model load failed: " + paths.front().string();
							return;
						}
						component->setModel(handle);
						component->m_loadStatus = "Loaded: " + paths.front().string();
					});
			}
		}

		ImGui::SameLine();
		if (ImGui::Button("Import Model..."))
		{
			const GameObject* const gameObject = getGameObject();
			if (gameObject != nullptr)
			{
				const ObjectGUID objectGuid = gameObject->getGUID();
				const ModelHandle previousModel = m_model;
				const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
				MainThreadDispatcher::instance().post([objectGuid, previousModel, ownerWindow]
					{
						SceneManager& scenes = SceneManager::instance();
						GameObject* object = nullptr;
						if (Scene* scene = scenes.getActiveScene())
							object = scene->find(objectGuid);
						if (object == nullptr)
							object = scenes.getPersistentScene()->find(objectGuid);
						auto* component = object != nullptr ? object->getComponent<ModelRendererComponent>() : nullptr;
						if (component == nullptr || component->getModel() != previousModel)
						{
							LOG_ERROR("[ModelEditor] Model import cancelled because the target changed.");
							return;
						}
						static constexpr std::array filters = {
							FileDialogFilter{ L"GameEngine Model", L"*.model;*.mdl" },
						};
						std::vector<std::filesystem::path> paths;
						const auto result = Dialog::openFile(paths, L"Import Model", L"Assets\\Models",
							filters, false, ownerWindow);
						if (result == DialogResult::Cancel) return;
						if (result != DialogResult::Ok || paths.size() != 1)
						{
							component->m_loadStatus = "Model import dialog failed.";
							return;
						}
						std::filesystem::path imported;
						const AssetGUID guid = ManagedAssetImport::model(paths.front(), imported);
						if (!guid.isValid())
						{
							component->m_loadStatus = "Model import failed; see log.";
							return;
						}
						const ModelHandle handle = ModelManager::instance().load(imported);
						if (!handle.isValid())
						{
							LOG_ERROR("[ModelEditor] Imported model could not be loaded; file retained.");
							component->m_loadStatus = "Imported model load failed; see log.";
							return;
						}
						if (!component->setManagedModel(handle, guid))
						{
							component->m_loadStatus = "Imported model registration mismatch; see log.";
							return;
						}
						component->m_loadStatus = "Model imported. Move operation is not yet available.";
					});
			}
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Self-contained .model/.mdl only; external dependencies are not supported.");
		ImGui::SameLine();
		ImGui::BeginDisabled(model == nullptr);
		if (ImGui::Button("Save Model"))
		{
			std::string extension = ModelManager::instance().getPath(m_model).extension().string();
			std::transform(extension.begin(), extension.end(), extension.begin(),
				[](const unsigned char character) { return static_cast<char>(std::tolower(character)); });
			if (extension != ".model" && extension != ".mdl")
				requestModelSaveAs(m_model);
			else if (!ModelManager::instance().save(m_model))
				LOG_ERROR("[ModelEditor] Model Save failed");
		}
		ImGui::SameLine();
		if (ImGui::Button("Save Model As..."))
			requestModelSaveAs(m_model);
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (ImGui::Button("Clear"))
		{
			setModel(ModelHandle::Invalid());
			m_loadStatus = "Model cleared.";
		}
		ImGui::Checkbox("Cast Shadows", &m_castShadows);
		ImGui::Checkbox("Receive SSSR", &m_receiveSssr);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Receives screen-space reflections on opaque and alpha-tested surfaces.");

		if (model != nullptr && ImGui::CollapsingHeader("Material Slots", ImGuiTreeNodeFlags_DefaultOpen))
		{
			MaterialManager& materials = MaterialManager::instance();
			const std::vector<MaterialHandle> availableMaterials = materials.getAllHandles();
			for (std::size_t slotIndex = 0; slotIndex < model->materialSlots.size(); ++slotIndex)
			{
				const ModelMaterialSlot& slot = model->materialSlots[slotIndex];
				const MaterialHandle overrideMaterial = slotIndex < m_materialOverrides.size()
					? m_materialOverrides[slotIndex] : MaterialHandle::Invalid();
				MaterialHandle resolvedMaterial = materials.get(overrideMaterial) != nullptr
					? overrideMaterial : materials.findByGuid(slot.defaultMaterialGuid);
				if (materials.get(resolvedMaterial) == nullptr)
					resolvedMaterial = materials.getDefaultMaterial();
				const std::shared_ptr<const MaterialAsset> resolved = materials.get(resolvedMaterial);
				const std::shared_ptr<const MaterialAsset> overridden = materials.get(overrideMaterial);

				ImGui::PushID(static_cast<int>(slotIndex));
				ImGui::TextUnformatted(slot.name.c_str());
				const std::string preview = overridden != nullptr
					? overridden->name : std::string("Model Default: ") + (resolved != nullptr ? resolved->name : "None");
				if (ImGui::BeginCombo("Material", preview.c_str()))
				{
					if (ImGui::Selectable("Use Model Default", overridden == nullptr))
						clearMaterialOverride(slotIndex);
					for (const MaterialHandle handle : availableMaterials)
					{
						const std::shared_ptr<const MaterialAsset> material = materials.get(handle);
						if (material != nullptr && ImGui::Selectable(material->name.c_str(), handle == overrideMaterial))
							setMaterialOverride(slotIndex, handle);
					}
					ImGui::EndCombo();
				}
				ImGui::Button("Drop .mat/.material here", ImVec2(-1.0f, 0.0f));
				std::filesystem::path droppedMaterialPath;
				if (Editor::AssetActions::acceptAssetDrop(droppedMaterialPath))
				{
					std::wstring extension = droppedMaterialPath.extension().wstring();
					std::transform(extension.begin(), extension.end(), extension.begin(),
						[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
					if (extension != L".mat" && extension != L".material")
						m_loadStatus = "Only .mat and .material assets can be assigned to a material slot.";
					else
					{
						const MaterialHandle droppedMaterial = materials.load(droppedMaterialPath);
						const AssetGUID droppedGuid = droppedMaterial.isValid()
							? AssetRegistry::instance().registerPath(droppedMaterialPath) : AssetGUID{};
						if (!droppedGuid.isValid()
							|| !setManagedMaterialOverride(slotIndex, droppedMaterial))
							m_loadStatus = "Dropped material could not be loaded or registered; see the engine log.";
						else
						{
							m_inspectedMaterial = droppedMaterial;
							m_loadStatus = "Material assigned from Asset Browser.";
						}
					}
				}
				if (ImGui::Button("Open Material"))
					m_inspectedMaterial = resolvedMaterial;
				ImGui::SameLine();
				if (ImGui::Button("Import Material..."))
				{
					const GameObject* const gameObject = getGameObject();
					if (gameObject != nullptr)
					{
						const ObjectGUID objectGuid = gameObject->getGUID();
						const ModelHandle previousModel = m_model;
						const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
						MainThreadDispatcher::instance().post([objectGuid, previousModel, slotIndex, ownerWindow]
							{
								SceneManager& scenes = SceneManager::instance();
								GameObject* object = nullptr;
								if (Scene* scene = scenes.getActiveScene())
									object = scene->find(objectGuid);
								if (object == nullptr)
									object = scenes.getPersistentScene()->find(objectGuid);
								auto* component = object != nullptr ? object->getComponent<ModelRendererComponent>() : nullptr;
								if (component == nullptr || component->getModel() != previousModel)
								{
									LOG_ERROR("[MaterialEditor] Material import cancelled because the target changed.");
									return;
								}
								static constexpr std::array filters = {
									FileDialogFilter{ L"GameEngine Material", L"*.mat;*.material" },
								};
								std::vector<std::filesystem::path> paths;
								const auto result = Dialog::openFile(paths, L"Import Material", L"Assets\\Materials",
									filters, false, ownerWindow);
								if (result == DialogResult::Cancel) return;
								if (result != DialogResult::Ok || paths.size() != 1)
								{
									LOG_ERROR("[MaterialEditor] Material import dialog failed.");
									return;
								}
								std::filesystem::path imported;
								if (!ManagedAssetImport::material(paths.front(), imported).isValid())
									return;
								const MaterialHandle handle = MaterialManager::instance().load(imported);
								if (!handle.isValid() || !component->setManagedMaterialOverride(slotIndex, handle))
								{
									LOG_ERROR("[MaterialEditor] Imported material could not be assigned; file retained.");
									return;
								}
								component->m_inspectedMaterial = handle;
							});
					}
				}
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("Standalone .mat/.material without external dependencies only.");
				const MaterialHandle modelMaterial = overridden != nullptr ? overrideMaterial : resolvedMaterial;
				const std::shared_ptr<const MaterialAsset> modelMaterialAsset = materials.get(modelMaterial);
				if (modelMaterialAsset != nullptr
					&& (!materials.getPath(modelMaterial).empty() || overridden != nullptr))
				{
					if (ImGui::Button("Make Model Default"))
					{
						const MaterialHandle embedded = ModelManager::instance().setMaterialSlotMaterial(
							m_model, slotIndex, *modelMaterialAsset);
						if (embedded.isValid())
						{
							clearMaterialOverride(slotIndex);
							m_inspectedMaterial = embedded;
						}
						else
						{
							LOG_ERROR("[ModelRenderer] MaterialをModelへ取り込めませんでした: {}",
								modelMaterialAsset->name);
						}
					}
				}
				ImGui::Separator();
				ImGui::PopID();
			}
		}

		if (const std::shared_ptr<const MaterialAsset> inspected = MaterialManager::instance().get(m_inspectedMaterial);
			inspected != nullptr && ImGui::CollapsingHeader("Material Inspector", ImGuiTreeNodeFlags_DefaultOpen))
		{
			AssetGUID managedGuid;
			for (std::size_t i = 0; i < m_materialOverrides.size(); ++i)
			{
				if (m_materialOverrides[i] == m_inspectedMaterial && getManagedMaterialOverrideGuid(i).isValid())
				{
					managedGuid = getManagedMaterialOverrideGuid(i);
					break;
				}
			}
			drawSharedMaterial(m_inspectedMaterial, managedGuid);
		}

		if (ImGui::CollapsingHeader("Material Property Block", ImGuiTreeNodeFlags_DefaultOpen))
		{
			drawParameterEditor(m_propertyBlock);
			if (!m_propertyBlock.empty() && ImGui::Button("Clear Overrides"))
				m_propertyBlock.clear();
		}
		if (!m_loadStatus.empty())
			ImGui::TextWrapped("%s", m_loadStatus.c_str());
	}
} // namespace Engine