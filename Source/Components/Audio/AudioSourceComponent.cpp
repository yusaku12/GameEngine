#include "Pch.h"
#include "Assets\AssetImport.h"
#include "Assets\AssetRegistry.h"
#include "Components\Audio\AudioSourceComponent.h"
#include "Core\GameObject\ComponentRegistry.h"
#include "Core\GameObject\GameObject.h"
#include "Core\Scene\SceneManager.h"
#include "Core\System\Dialog.h"
#include "Core\System\GameSession.h"
#include "Core\Threading\MainThreadDispatcher.h"
#include "Editor\Assets\AssetActions.h"
#include "Generated\FlatBuffers\AudioComponent_generated.h"
#include <imgui.h>
#include "Core\Logging\Logger.h"
#include "Core\Containers\String.h"
#include "Core\GameObject\Component.h"
#include "Core\Scene\Scene.h"

namespace Engine
{
	namespace
	{
		const auto sourceType = ComponentRegistry::instance().registerType<AudioSourceComponent>("Audio Source", false, false, true);
		const auto listenerType = ComponentRegistry::instance().registerType<AudioListenerComponent>("Audio Listener", false, false, false);
		bool validSourceSettings(const AudioSourceSettings& value)
		{
			const auto& path = value.path.native();
			if (path.size() > 32767 || path.find(L'\0') != std::wstring::npos
				|| (!path.empty() && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
					path.data(), static_cast<int>(path.size()), nullptr, 0, nullptr, nullptr) == 0)
				|| !std::isfinite(value.volume) || value.volume < 0 || value.volume > 4
				|| !std::isfinite(value.pitch) || value.pitch < 0.25f || value.pitch > 4
				|| !std::isfinite(value.minDistance) || !std::isfinite(value.maxDistance)
				|| value.minDistance <= 0 || value.maxDistance <= value.minDistance || value.maxDistance > 100000)
			{
				LOG_ERROR("[Audio] Invalid playback configuration.");
				return false;
			}
			return true;
		}
		const Serialization::AudioComponentPayload* readAudio(const std::uint32_t version,
			const std::span<const std::uint8_t> payload)
		{
			flatbuffers::Verifier verifier(payload.data(), payload.size());
			if (version < 1 || version > Serialization::CURRENT_AUDIO_COMPONENT_VERSION || payload.size() < 8
				|| !Serialization::VerifyAudioComponentPayloadBuffer(verifier))
			{
				LOG_ERROR("[Audio] Invalid component payload.");
				return nullptr;
			}
			return Serialization::GetAudioComponentPayload(payload.data());
		}

		void importAudio(const ObjectGUID objectGuid, const std::filesystem::path& source)
		{
			SceneManager& scenes = SceneManager::instance();
			GameObject* target = nullptr;
			if (Scene* scene = scenes.getActiveScene())
				target = scene->find(objectGuid);
			if (target == nullptr)
				target = scenes.getPersistentScene()->find(objectGuid);
			auto* component = target != nullptr ? target->getComponent<AudioSourceComponent>() : nullptr;
			if (component == nullptr)
			{
				LOG_WARNING("[Audio] WAV selection discarded because the target component no longer exists.");
				return;
			}
			auto settings = component->settings();
			std::error_code error;
			const auto size = std::filesystem::file_size(source, error);
			if (error || size < 12 || size > AudioSystem::MAX_WAV_BYTES)
			{
				LOG_ERROR("[Audio] WAV is unreadable or exceeds the 512 MiB limit.");
				return;
			}
			bool copied = false;
			if (!AssetImport::importFile(L".", source, L"Audio", settings.path, copied, error))
			{
				LOG_ERROR("[Audio] WAV import failed: {}", error.message());
				return;
			}
			const AudioClipHandle clip = AudioSystem::instance().load(settings.path);
			if (clip.isValid())
				settings.assetGuid = AssetRegistry::instance().registerPath(settings.path);
			if (!clip.isValid() || !settings.assetGuid.isValid())
			{
				if (copied)
				{
					std::filesystem::remove(settings.path, error);
					if (error) LOG_ERROR("[Audio] Cannot remove unregistered WAV: {}", error.message());
				}
				LOG_ERROR("[Audio] WAV could not be imported; the current setting was retained.");
				return;
			}
			if (copied && !AssetRegistry::instance().recordSource(settings.assetGuid, source))
				LOG_ERROR("[Audio] WAV was imported, but its local reimport source could not be recorded.");
			if (component->setClip(clip))
				component->setSettings(settings);
		}
	}

	AudioSourceComponent::~AudioSourceComponent() { stop(); }
	bool AudioSourceComponent::setSettings(const AudioSourceSettings& value)
	{
		auto adjusted = value;
		if (adjusted.path != m_settings.path && adjusted.assetGuid == m_settings.assetGuid)
			adjusted.assetGuid = {};
		return assignSettings(adjusted);
	}
	bool AudioSourceComponent::assignSettings(const AudioSourceSettings& value)
	{
		if (!validSourceSettings(value)) return false;
		if (value.path != m_settings.path || value.assetGuid != m_settings.assetGuid
			|| value.loop != m_settings.loop || value.spatial != m_settings.spatial)
			stop();
		if (value.path != m_settings.path || value.assetGuid != m_settings.assetGuid)
			m_clip = {};
		m_settings = value;
		return true;
	}
	bool AudioSourceComponent::setClip(const AudioClipHandle clip)
	{
		const auto path = AudioSystem::instance().path(clip);
		if (path.empty())
		{
			LOG_ERROR("[Audio] Cannot assign an invalid clip handle.");
			return false;
		}
		stop();
		m_settings.path = path;
		m_settings.assetGuid = {};
		m_clip = clip;
		return true;
	}
	bool AudioSourceComponent::play()
	{
		if (!GameSession::instance().isPlaying() || !isEnabled()
			|| !getGameObject() || !getGameObject()->isActiveInHierarchy())
		{
			LOG_ERROR("[Audio] Playback requires an enabled source in a running game session.");
			return false;
		}
		if (m_settings.assetGuid.isValid())
		{
			std::filesystem::path path;
			if (!AssetRegistry::instance().resolve(m_settings.assetGuid, path))
				return false;
			m_clip = AudioSystem::instance().load(path);
		}
		else if (!AudioSystem::instance().isClipValid(m_clip))
			m_clip = AudioSystem::instance().load(m_settings.path);
		return m_clip.isValid() && AudioSystem::instance().play(*this);
	}
	void AudioSourceComponent::pause(const bool paused) noexcept { AudioSystem::instance().pause(*this, paused); }
	void AudioSourceComponent::stop() noexcept { AudioSystem::instance().stop(*this); }
	bool AudioSourceComponent::isPlaying() const noexcept { return AudioSystem::instance().isPlaying(*this); }
	void AudioSourceComponent::onEnable() { if (m_settings.playOnAwake && (!m_settings.path.empty() || m_settings.assetGuid.isValid())) play(); }
	void AudioSourceComponent::onDisable() { stop(); }
	void AudioSourceComponent::onDestroy() { stop(); }

	bool AudioSourceComponent::serializePayload(std::vector<std::uint8_t>& payload) const
	{
		flatbuffers::FlatBufferBuilder builder;
		const auto path = String::fromWide(m_settings.path.c_str());
		const Serialization::AssetGuid guid(m_settings.assetGuid.high, m_settings.assetGuid.low);
		const auto root = Serialization::CreateAudioComponentPayload(builder, builder.CreateString(path.view()),
			m_settings.volume, m_settings.pitch, m_settings.loop, m_settings.playOnAwake, m_settings.spatial,
			m_settings.minDistance, m_settings.maxDistance, false, m_settings.assetGuid.isValid() ? &guid : nullptr);
		Serialization::FinishAudioComponentPayloadBuffer(builder, root);
		payload.assign(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
		return true;
	}
	bool AudioSourceComponent::deserializePayload(const std::uint32_t version, const std::span<const std::uint8_t> payload)
	{
		AudioSourceSettings value;
		return decodeSettings(version, payload, value) && assignSettings(value);
	}

	bool AudioSourceComponent::decodeSettings(const std::uint32_t version,
		const std::span<const std::uint8_t> payload, AudioSourceSettings& destination)
	{
		const auto* data = readAudio(version, payload);
		if (!data) return false;
		if (data->listener())
		{
			LOG_ERROR("[Audio] Listener payload cannot be restored as a source.");
			return false;
		}
		AudioSourceSettings value;
		if (data->path())
		{
			const auto path = data->path()->string_view();
			if (path.size() > 65535 || path.find('\0') != std::string_view::npos
				|| (!path.empty() && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
					path.data(), static_cast<int>(path.size()), nullptr, 0) == 0))
			{
				LOG_ERROR("[Audio] WAV path is not valid UTF-8.");
				return false;
			}
			value.path = String(path).toWide();
		}
		value.volume = data->volume();
		value.pitch = data->pitch();
		value.loop = data->loop();
		value.playOnAwake = data->play_on_awake();
		value.spatial = data->spatial();
		value.minDistance = data->min_distance();
		value.maxDistance = data->max_distance();
		if (version >= 2 && data->asset_guid())
		{
			value.assetGuid = { data->asset_guid()->high(), data->asset_guid()->low() };
			if (!value.assetGuid.isValid())
			{
				LOG_ERROR("[Audio] Invalid managed WAV GUID.");
				return false;
			}
		}
		if (!validSourceSettings(value)) return false;
		destination = std::move(value);
		return true;
	}
	bool AudioSourceComponent::copyConfigurationTo(Component& destination) const
	{
		auto* target = dynamic_cast<AudioSourceComponent*>(&destination);
		if (!target)
		{
			LOG_ERROR("[Audio] Source clone type mismatch.");
			return false;
		}
		target->stop();
		target->m_settings = m_settings;
		target->m_clip = m_clip;
		return true;
	}
	void AudioSourceComponent::onImGui()
	{
		AudioSourceSettings value = m_settings;
		const auto displayPath = Editor::AssetActions::displayPath(value.assetGuid, value.path);
		const auto path = String::fromWide(displayPath.c_str());
		std::array<char, 2048> buffer{};
		std::copy_n(path.data(), std::min(path.size(), buffer.size() - 1), buffer.data());
		bool changed = ImGui::InputText("WAV Path", buffer.data(), buffer.size());
		if (changed)
		{
			value.path = String(buffer.data()).toWide();
			value.assetGuid = {};
		}
		std::filesystem::path droppedAudioPath;
		if (Editor::AssetActions::acceptAssetDrop(droppedAudioPath))
		{
			if (_wcsicmp(droppedAudioPath.extension().c_str(), L".wav") != 0)
				LOG_ERROR("[Audio] Only WAV assets can be assigned by drag and drop.");
			else
			{
				const AssetGUID guid = AssetRegistry::instance().registerPath(droppedAudioPath);
				if (guid.isValid())
				{
					value.path = droppedAudioPath;
					value.assetGuid = guid;
					changed = true;
				}
				else
					LOG_ERROR("[Audio] Dropped WAV could not be registered.");
			}
		}
		const GameObject* const object = getGameObject();
		ImGui::BeginDisabled(object == nullptr);
		if (ImGui::Button("Browse...") && object != nullptr)
		{
			const ObjectGUID objectGuid = object->getGUID();
			const std::filesystem::path initialPath = displayPath.empty() ? std::filesystem::path(L"Assets") : displayPath;
			const HWND ownerWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
			MainThreadDispatcher::instance().post([objectGuid, initialPath, ownerWindow]
				{
					static constexpr std::array filters = {
						FileDialogFilter{ L"WAV Audio", L"*.wav" },
					};
					std::vector<std::filesystem::path> paths;
					const DialogResult result = Dialog::openFile(
						paths, L"Select WAV Audio", initialPath, filters, false, ownerWindow);
					if (result == DialogResult::Cancel)
						return;
					if (result != DialogResult::Ok || paths.size() != 1)
					{
						LOG_ERROR("[Audio] WAV file selection failed.");
						return;
					}

					importAudio(objectGuid, paths.front());
				});
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(object == nullptr || value.path.empty() || value.assetGuid.isValid());
		if (ImGui::Button("Import current") && object != nullptr)
		{
			const ObjectGUID objectGuid = object->getGUID();
			const auto source = value.path;
			MainThreadDispatcher::instance().post([objectGuid, source] { importAudio(objectGuid, source); });
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(value.path.empty() && !value.assetGuid.isValid());
		if (ImGui::Button("Clear"))
		{
			value.path.clear();
			value.assetGuid = {};
			changed = true;
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		Editor::AssetActions::drawMoveButton(value.assetGuid);
		ImGui::SameLine();
		Editor::AssetActions::drawLinkSourceButton(value.assetGuid);
		changed |= ImGui::SliderFloat("Volume", &value.volume, 0, 4);
		changed |= ImGui::SliderFloat("Pitch", &value.pitch, 0.25f, 4);
		changed |= ImGui::Checkbox("Loop", &value.loop);
		changed |= ImGui::Checkbox("Play On Awake", &value.playOnAwake);
		changed |= ImGui::Checkbox("3D Spatial", &value.spatial);
		if (value.spatial)
		{
			changed |= ImGui::DragFloat("Min Distance", &value.minDistance, 0.1f, 0.01f, value.maxDistance - 0.01f);
			changed |= ImGui::DragFloat("Max Distance", &value.maxDistance, 0.1f, value.minDistance + 0.01f, 100000);
		}
		if (changed) setSettings(value);
	}
	bool AudioListenerComponent::serializePayload(std::vector<std::uint8_t>& payload) const
	{
		flatbuffers::FlatBufferBuilder builder;
		Serialization::AudioComponentPayloadBuilder root(builder);
		root.add_listener(true);
		Serialization::FinishAudioComponentPayloadBuffer(builder, root.Finish());
		payload.assign(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
		return true;
	}
	bool AudioListenerComponent::deserializePayload(const std::uint32_t version, const std::span<const std::uint8_t> payload)
	{
		const auto* data = readAudio(version, payload);
		if (data && data->listener()) return true;
		if (data) LOG_ERROR("[Audio] Expected listener payload.");
		return false;
	}
}