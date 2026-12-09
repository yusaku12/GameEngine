#include "Pch.h"
#include "Assets\Effects\ParticleEffectAssetManager.h"
#include "Assets\Effects\ParticleBandAppearanceSerialization.h"
#include "Components\Effects\ParticleEffectComponent.h"
#include "Core\Containers\String.h"
#include "Core\Logging\Logger.h"
#include "Core\Serialization\FlatBufferReader.h"
#include "Core\Serialization\FlatBufferWriter.h"
#include "Core\Serialization\SerializationVersions.h"
#include "Generated\FlatBuffers\ParticleEffectAsset_generated.h"
#include "Generated\FlatBuffers\ParticleEffectComponent_generated.h"
#include <flatbuffers/flatbuffers.h>

namespace Engine
{
	namespace
	{
		constexpr std::size_t MAX_EMITTER_TRACKS = 128;
		constexpr float MAX_TIMELINE_TIME = 3600.0f;
		constexpr float MAX_NODE_COORDINATE = 1000000.0f;

		std::filesystem::path normalizePath(const std::filesystem::path& path)
		{
			std::error_code error;
			const auto result = path.empty() ? std::filesystem::path{} : std::filesystem::weakly_canonical(path, error);
			if (result.empty() || error)
			{
				LOG_ERROR("[ParticleEffect] Invalid asset path: {}.", error.message());
				return {};
			}
			return result;
		}

		bool samePath(const std::filesystem::path& left, const std::filesystem::path& right) noexcept
		{
			return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
		}

		bool validateSettings(const ParticleEffectSettings& settings)
		{
			ParticleEffectComponent component;
			return component.setSettings(settings);
		}

		bool validateEmitters(const std::span<const ParticleEmitterTrack> emitters)
		{
			if (emitters.size() > MAX_EMITTER_TRACKS)
			{
				LOG_ERROR("[ParticleEffect] Composite emitter count exceeds {}.", MAX_EMITTER_TRACKS);
				return false;
			}
			for (const auto& emitter : emitters)
			{
				if (emitter.name.empty() || emitter.name.size() > 128
					|| emitter.name.find('\0') != std::string::npos
					|| !std::isfinite(emitter.startTime) || !std::isfinite(emitter.endTime)
					|| emitter.startTime < 0.0f || emitter.endTime <= emitter.startTime
					|| emitter.endTime > MAX_TIMELINE_TIME
					|| !std::isfinite(emitter.nodePosition.x) || !std::isfinite(emitter.nodePosition.y)
					|| std::abs(emitter.nodePosition.x) > MAX_NODE_COORDINATE
					|| std::abs(emitter.nodePosition.y) > MAX_NODE_COORDINATE
					|| !validateSettings(emitter.settings))
				{
					LOG_ERROR("[ParticleEffect] Composite emitter track is invalid.");
					return false;
				}
			}
			return true;
		}

		bool readSettings(const flatbuffers::Vector<std::uint8_t>* bytes, ParticleEffectSettings& destination)
		{
			if (bytes == nullptr || bytes->size() < 8)
			{
				LOG_ERROR("[ParticleEffect] Asset settings payload is missing.");
				return false;
			}
			flatbuffers::Verifier verifier(bytes->data(), bytes->size());
			if (!Serialization::VerifyParticleEffectComponentPayloadBuffer(verifier))
			{
				LOG_ERROR("[ParticleEffect] Asset settings payload is invalid.");
				return false;
			}
			const auto* const settings = Serialization::GetParticleEffectComponentPayload(bytes->data());
			if (settings->asset_guid() != nullptr || settings->asset_path() != nullptr)
			{
				LOG_ERROR("[ParticleEffect] Asset settings cannot reference another asset.");
				return false;
			}
			ParticleEffectComponent component;
			if (!component.deserializePayload(Serialization::CURRENT_PARTICLE_EFFECT_COMPONENT_VERSION,
				std::span<const std::uint8_t>(bytes->data(), bytes->size())))
				return false;
			destination = component.settings();
			return true;
		}

		bool saveAsset(const std::filesystem::path& path, const ParticleEffectAsset& asset)
		{
			ParticleEffectComponent component;
			std::vector<std::uint8_t> payload;
			if (!asset.guid.isValid() || !validateEmitters(asset.emitters)
				|| !component.setSettings(asset.settings) || !component.serializePayload(payload))
			{
				LOG_ERROR("[ParticleEffect] Cannot serialize invalid asset settings.");
				return false;
			}
			flatbuffers::FlatBufferBuilder builder;
			const Serialization::AssetGuid guid(asset.guid.high, asset.guid.low);
			const auto settings = builder.CreateVector(payload);
			std::vector<flatbuffers::Offset<Serialization::ParticleEmitterTrack>> emitters;
			emitters.reserve(asset.emitters.size());
			for (const auto& emitter : asset.emitters)
			{
				ParticleEffectComponent trackComponent;
				std::vector<std::uint8_t> trackPayload;
				if (!trackComponent.setSettings(emitter.settings) || !trackComponent.serializePayload(trackPayload))
					return false;
				const auto name = builder.CreateString(emitter.name);
				const auto trackSettings = builder.CreateVector(trackPayload);
				emitters.push_back(Serialization::CreateParticleEmitterTrack(builder, name, trackSettings,
					emitter.startTime, emitter.endTime, emitter.nodePosition.x, emitter.nodePosition.y));
			}
			const auto tracks = emitters.empty()
				? flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<Serialization::ParticleEmitterTrack>>>{}
				: builder.CreateVector(emitters);
			const bool hasBandAppearance = !ParticleBandAppearanceData::isDefault(asset.settings.trailAppearance)
				|| std::any_of(asset.emitters.begin(), asset.emitters.end(), [](const auto& emitter)
					{ return !ParticleBandAppearanceData::isDefault(emitter.settings.trailAppearance); });
			const auto version = hasBandAppearance ? Serialization::CURRENT_PARTICLE_EFFECT_ASSET_VERSION
				: (emitters.empty() ? 15u : 16u);
			const auto root = Serialization::CreateParticleEffectAssetFile(builder, version, &guid, settings, tracks);
			Serialization::FinishParticleEffectAssetFileBuffer(builder, root);
			return Serialization::FlatBufferWriter{}.saveAtomic(path,
				std::span<const std::uint8_t>(builder.GetBufferPointer(), builder.GetSize()));
		}

		bool loadAsset(const std::filesystem::path& path, ParticleEffectAsset& destination)
		{
			Serialization::FlatBufferReader reader;
			if (!reader.open(path) || reader.size() < 8)
			{
				LOG_ERROR("[ParticleEffect] Cannot read asset file.");
				return false;
			}
			flatbuffers::Verifier verifier(reader.data(), reader.size());
			if (!Serialization::VerifyParticleEffectAssetFileBuffer(verifier))
			{
				LOG_ERROR("[ParticleEffect] Invalid asset file.");
				return false;
			}
			const auto* const file = Serialization::GetParticleEffectAssetFile(reader.data());
			if ((file->version() != 15 && file->version() != 16
				&& file->version() != Serialization::CURRENT_PARTICLE_EFFECT_ASSET_VERSION)
				|| file->guid() == nullptr || file->settings() == nullptr)
			{
				LOG_ERROR("[ParticleEffect] Asset version or required data is invalid.");
				return false;
			}
			const ObjectGUID guid{ file->guid()->high(), file->guid()->low() };
			ParticleEffectAsset asset;
			asset.guid = guid;
			if (!guid.isValid() || !readSettings(file->settings(), asset.settings))
			{
				LOG_ERROR("[ParticleEffect] Invalid asset identity or settings payload.");
				return false;
			}
			const auto* const tracks = file->emitters();
			if (tracks != nullptr)
			{
				if (file->version() == 15 || tracks->size() > MAX_EMITTER_TRACKS)
				{
					LOG_ERROR("[ParticleEffect] Invalid composite emitter list.");
					return false;
				}
				asset.emitters.reserve(tracks->size());
				for (const auto* track : *tracks)
				{
					if (track == nullptr || track->name() == nullptr)
					{
						LOG_ERROR("[ParticleEffect] Composite emitter name is missing.");
						return false;
					}
					ParticleEmitterTrack emitter;
					emitter.name = track->name()->str();
					emitter.startTime = track->start_time();
					emitter.endTime = track->end_time();
					emitter.nodePosition = Vector2(track->node_x(), track->node_y());
					if (!readSettings(track->settings(), emitter.settings))
						return false;
					asset.emitters.push_back(std::move(emitter));
				}
			}
			if (!validateEmitters(asset.emitters))
				return false;
			if (!asset.emitters.empty())
				asset.settings = asset.emitters.front().settings;
			destination = std::move(asset);
			return true;
		}
	}

	ParticleEffectAssetManager& ParticleEffectAssetManager::instance() noexcept
	{
		static ParticleEffectAssetManager manager;
		return manager;
	}

	ParticleEffectAssetManager::Entry* ParticleEffectAssetManager::findEntry(const ParticleEffectAssetHandle handle) noexcept
	{
		if (!handle.isValid() || handle.index >= m_entries.size())
			return nullptr;
		auto& entry = m_entries[handle.index];
		return entry.asset && entry.generation == handle.generation ? &entry : nullptr;
	}

	const ParticleEffectAssetManager::Entry* ParticleEffectAssetManager::findEntry(const ParticleEffectAssetHandle handle) const noexcept
	{
		if (!handle.isValid() || handle.index >= m_entries.size())
			return nullptr;
		const auto& entry = m_entries[handle.index];
		return entry.asset && entry.generation == handle.generation ? &entry : nullptr;
	}

	ParticleEffectAssetHandle ParticleEffectAssetManager::add(ParticleEffectAsset asset, std::filesystem::path path)
	{
		if (m_nextGeneration == 0 || m_entries.size() >= UINT32_MAX)
		{
			LOG_ERROR("[ParticleEffect] Asset registry capacity exhausted.");
			return {};
		}
		const auto index = static_cast<std::uint32_t>(m_entries.size());
		const bool dirty = path.empty();
		m_entries.push_back({ std::make_shared<const ParticleEffectAsset>(std::move(asset)),
			std::move(path), m_nextGeneration++, dirty });
		return { index, m_entries.back().generation };
	}

	ParticleEffectAssetHandle ParticleEffectAssetManager::create(const ParticleEffectSettings& settings)
	{
		if (!validateSettings(settings))
			return {};
		ParticleEffectAsset asset{ ObjectGUID::generate(), settings };
		const std::scoped_lock lock(m_mutex);
		for (const auto& entry : m_entries)
			if (entry.asset && entry.asset->guid == asset.guid)
			{
				LOG_ERROR("[ParticleEffect] Generated a duplicate asset GUID.");
				return {};
			}
		return add(std::move(asset), {});
	}

	ParticleEffectAssetHandle ParticleEffectAssetManager::load(const std::filesystem::path& path, const ObjectGUID expectedGuid)
	{
		const auto normalized = normalizePath(path);
		if (normalized.empty())
			return {};
		const std::scoped_lock lock(m_mutex);
		for (std::size_t index = 0; index < m_entries.size(); ++index)
		{
			const auto& entry = m_entries[index];
			if (entry.asset && !entry.path.empty() && samePath(entry.path, normalized))
			{
				if (expectedGuid.isValid() && entry.asset->guid != expectedGuid)
				{
					LOG_ERROR("[ParticleEffect] Asset GUID does not match the saved reference.");
					return {};
				}
				return { static_cast<std::uint32_t>(index), entry.generation };
			}
		}
		ParticleEffectAsset asset;
		if (!loadAsset(normalized, asset))
			return {};
		if (expectedGuid.isValid() && expectedGuid != asset.guid)
		{
			LOG_ERROR("[ParticleEffect] Asset GUID does not match the saved reference.");
			return {};
		}
		for (const auto& entry : m_entries)
			if (entry.asset && entry.asset->guid == asset.guid)
			{
				LOG_ERROR("[ParticleEffect] Asset GUID is already registered from another path.");
				return {};
			}
		return add(std::move(asset), normalized);
	}

	bool ParticleEffectAssetManager::update(const ParticleEffectAssetHandle handle, const ParticleEffectSettings& settings)
	{
		if (!validateSettings(settings))
			return false;
		const std::scoped_lock lock(m_mutex);
		auto* const entry = findEntry(handle);
		if (entry == nullptr)
		{
			LOG_ERROR("[ParticleEffect] Cannot update a stale asset handle.");
			return false;
		}
		auto updated = *entry->asset;
		updated.settings = settings;
		if (!updated.emitters.empty())
			updated.emitters.front().settings = settings;
		entry->asset = std::make_shared<const ParticleEffectAsset>(std::move(updated));
		entry->dirty = true;
		return true;
	}

	bool ParticleEffectAssetManager::updateEmitters(const ParticleEffectAssetHandle handle,
		const std::span<const ParticleEmitterTrack> emitters)
	{
		try
		{
			if (!validateEmitters(emitters))
				return false;
			const std::scoped_lock lock(m_mutex);
			auto* const entry = findEntry(handle);
			if (entry == nullptr)
			{
				LOG_ERROR("[ParticleEffect] Cannot update a stale asset handle.");
				return false;
			}
			auto updated = *entry->asset;
			updated.emitters.assign(emitters.begin(), emitters.end());
			if (!updated.emitters.empty())
				updated.settings = updated.emitters.front().settings;
			entry->asset = std::make_shared<const ParticleEffectAsset>(std::move(updated));
			entry->dirty = true;
			return true;
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[ParticleEffect] Composite asset update allocation failed.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[ParticleEffect] Composite asset update exceeds capacity.");
			return false;
		}
	}

	bool ParticleEffectAssetManager::save(const ParticleEffectAssetHandle handle, const std::filesystem::path& path)
	{
		auto target = path.empty() ? std::filesystem::path{} : normalizePath(path);
		if (!path.empty() && target.empty())
			return false;
		const std::scoped_lock lock(m_mutex);
		auto* const entry = findEntry(handle);
		if (entry == nullptr)
		{
			LOG_ERROR("[ParticleEffect] Cannot save a stale asset handle.");
			return false;
		}
		if (path.empty())
			target = entry->path;
		if (target.empty())
		{
			LOG_ERROR("[ParticleEffect] Save As is required for an unsaved asset.");
			return false;
		}
		if (!entry->path.empty() && !samePath(entry->path, target))
		{
			LOG_ERROR("[ParticleEffect] Create a unique asset before saving to a different path.");
			return false;
		}
		for (const auto& other : m_entries)
			if (&other != entry && other.asset && !other.path.empty() && samePath(other.path, target))
			{
				LOG_ERROR("[ParticleEffect] Asset save path is already registered.");
				return false;
			}
		if (!saveAsset(target, *entry->asset))
			return false;
		entry->path = std::move(target);
		entry->dirty = false;
		return true;
	}

	bool ParticleEffectAssetManager::reload(const ParticleEffectAssetHandle handle)
	{
		const std::scoped_lock lock(m_mutex);
		auto* const entry = findEntry(handle);
		if (entry == nullptr || entry->path.empty())
		{
			LOG_ERROR("[ParticleEffect] Cannot reload a stale or unsaved asset.");
			return false;
		}
		ParticleEffectAsset loaded;
		if (!loadAsset(entry->path, loaded))
			return false;
		if (loaded.guid != entry->asset->guid)
		{
			LOG_ERROR("[ParticleEffect] Reload would replace the asset identity.");
			return false;
		}
		entry->asset = std::make_shared<const ParticleEffectAsset>(std::move(loaded));
		entry->dirty = false;
		return true;
	}

	std::shared_ptr<const ParticleEffectAsset> ParticleEffectAssetManager::get(const ParticleEffectAssetHandle handle) const
	{
		const std::scoped_lock lock(m_mutex);
		const auto* const entry = findEntry(handle);
		return entry ? entry->asset : nullptr;
	}

	std::filesystem::path ParticleEffectAssetManager::getPath(const ParticleEffectAssetHandle handle) const
	{
		const std::scoped_lock lock(m_mutex);
		const auto* const entry = findEntry(handle);
		return entry ? entry->path : std::filesystem::path{};
	}

	bool ParticleEffectAssetManager::isDirty(const ParticleEffectAssetHandle handle) const
	{
		const std::scoped_lock lock(m_mutex);
		const auto* const entry = findEntry(handle);
		return entry && entry->dirty;
	}

	std::vector<ParticleEffectAssetHandle> ParticleEffectAssetManager::getAllHandles() const
	{
		const std::scoped_lock lock(m_mutex);
		std::vector<ParticleEffectAssetHandle> handles;
		for (std::size_t index = 0; index < m_entries.size(); ++index)
			if (m_entries[index].asset)
				handles.push_back({ static_cast<std::uint32_t>(index), m_entries[index].generation });
		return handles;
	}

	void ParticleEffectAssetManager::clear()
	{
		const std::scoped_lock lock(m_mutex);
		m_entries.clear();
	}
}