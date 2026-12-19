#include "Pch.h"
#include "Assets\AssetImport.h"
#include "Assets\AssetRegistry.h"
#include "Graphics\Texture\TextureManager.h"
#include "Graphics\Texture\Texture.h"
#include "Graphics\DirectX12\Device\Device.h"
#include "Graphics\DirectX12\Command\Queue.h"
#include "Graphics\DirectX12\Command\Fence.h"
#include "Core\Logging\Logger.h"
#include "Core\Containers\String.h"
#include "Core\CoreDefines.h"
#include <fstream>

namespace Engine
{
	namespace
	{
		constexpr char TEXTURE_IMPORT_SETTINGS_MAGIC[] = "GEITEX01";
		constexpr std::uint32_t TEXTURE_IMPORT_SETTINGS_VERSION = 1;
		constexpr std::uint32_t MAX_TEXTURE_IMPORT_SETTINGS = 1000000;

		template<typename T>
		bool writeValue(std::ofstream& file, const T& value)
		{
			file.write(reinterpret_cast<const char*>(&value), sizeof(value));
			return static_cast<bool>(file);
		}

		template<typename T>
		bool readValue(std::ifstream& file, T& value)
		{
			file.read(reinterpret_cast<char*>(&value), sizeof(value));
			return static_cast<bool>(file);
		}

		bool validImportSettings(const TextureLoadDesc& settings) noexcept
		{
			return settings.colorSpace == TextureColorSpace::Auto
				|| settings.colorSpace == TextureColorSpace::Linear
				|| settings.colorSpace == TextureColorSpace::SRGB;
		}
	}

	bool TextureManager::initialize(
		DX12Device& device,
		DX12CommandQueue& directQueue,
		DX12Fence& directFence,
		DX12ShaderVisibleDescriptorHeaps& descriptorHeaps)
	{
		if (!finalize())
		{
			LOG_ERROR("[TextureManager] 既存リソースを安全に解放できないため再初期化を中止します");
			return false;
		}

		if (device.get() == nullptr)
		{
			LOG_ERROR("[TextureManager] デバイスが無効です");
			return false;
		}

		m_device = &device;
		m_directQueue = &directQueue;
		m_directFence = &directFence;
		m_descriptorHeaps = &descriptorHeaps;
		if (!loadImportSettings())
			LOG_ERROR("[TextureManager] Per-asset import settings could not be loaded; defaults will be used.");
		if (!descriptorHeaps.resourceHeap().isShaderVisible()
			|| descriptorHeaps.resourceHeap().get() == nullptr
			|| descriptorHeaps.resourceHeap().get()->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
		{
			LOG_ERROR("[TextureManager] Renderer共有CBV/SRV/UAV Heapが無効です");
			return false;
		}

		m_textures.reserve(256);

		if (!createDefaultTextures())
		{
			LOG_ERROR("[TextureManager] デフォルトテクスチャ作成失敗");
			if (!finalize())
				LOG_CRITICAL("[TextureManager] 初期化失敗後のリソース解放に失敗しました");
			return false;
		}

		LOG_INFO("[TextureManager] 初期化完了");
		return true;
	}

	bool TextureManager::finalize()
	{
		if (m_directFence != nullptr)
		{
			const std::uint64_t fenceValue = m_directFence->getLastSignaledValue();
			if (fenceValue != 0 && !m_directFence->isComplete(fenceValue)
				&& !m_directFence->waitOnCpu(fenceValue))
			{
				LOG_ERROR("[TextureManager] GPU完了を確認できないためFinalizeを中止します");
				return false;
			}
		}

		for (TextureEntry& entry : m_textures)
		{
			if (entry.texture)
			{
				const TextureResourceInfo* const info = entry.texture->getResourceInfo();
				const std::uint32_t srvIndex = info != nullptr ? info->srvIndex : TextureHandle::INVALID_INDEX;
				if (!entry.texture->finalize())
					return false;
				if (srvIndex != TextureHandle::INVALID_INDEX
					&& !m_descriptorHeaps->resourceHeap().release(srvIndex))
				{
					LOG_ERROR("[TextureManager] Texture SRV Descriptor を解放できませんでした");
					return false;
				}
			}
		}
		m_textures.clear();
		m_pathToHandle.clear();
		m_device = nullptr;
		m_directQueue = nullptr;
		m_directFence = nullptr;
		m_descriptorHeaps = nullptr;
		m_defaultWhite = TextureHandle::Invalid();
		m_defaultBlack = TextureHandle::Invalid();
		m_defaultNormal = TextureHandle::Invalid();
		m_defaultMetallicRoughness = TextureHandle::Invalid();
		m_defaultError = TextureHandle::Invalid();
		return true;
	}

	TextureHandle TextureManager::load(const std::filesystem::path& path, const TextureLoadDesc& desc)
	{
		if (path.empty())
		{
			LOG_ERROR("[TextureManager] パスが空です");
			return TextureHandle::Invalid();
		}

		// 正規化
		std::error_code error;
		const auto normPath = std::filesystem::weakly_canonical(path, error);
		if (error)
		{
			LOG_ERROR("[TextureManager] パスの正規化に失敗しました: {} ({})", String::fromWide(path.c_str()).c_str(), error.message());
			return TextureHandle::Invalid();
		}
		TextureLoadDesc effectiveDesc = desc;
		{
			const std::scoped_lock lock(m_assetPathMutex);
			const auto registered = m_pathToGuid.find(normPath);
			if (registered != m_pathToGuid.end())
			{
				const auto settings = m_importSettings.find(registered->second);
				if (settings != m_importSettings.end())
					effectiveDesc = settings->second;
			}
		}
		const auto& normPathStr = normPath;

		// キャッシュ確認
		const auto [begin, end] = m_pathToHandle.equal_range(normPathStr);
		for (auto it = begin; it != end;)
		{
			if (it->second.desc != effectiveDesc)
			{
				++it;
				continue;
			}
			if (get(it->second.handle) != nullptr)
			{
				LOG_DEBUG("[TextureManager] キャッシュ: {}", String::fromWide(normPathStr.c_str()).c_str());
				return it->second.handle;
			}
			it = m_pathToHandle.erase(it);
		}

		// 新規ロード
		return loadInternal(normPath, effectiveDesc);
	}

	TextureHandle TextureManager::loadTransient(const std::filesystem::path& path, const TextureLoadDesc& desc)
	{
		if (path.empty())
		{
			LOG_ERROR("[TextureManager] Transient texture path is empty.");
			return TextureHandle::Invalid();
		}
		std::error_code error;
		const auto normalizedPath = std::filesystem::weakly_canonical(path, error);
		if (error)
		{
			LOG_ERROR("[TextureManager] Cannot resolve transient texture path: {} ({})",
				String::fromWide(path.c_str()).c_str(), error.message());
			return TextureHandle::Invalid();
		}
		return loadInternal(normalizedPath, desc, false);
	}

	bool TextureManager::refreshAsset(const AssetGUID& guid)
	{
		const std::filesystem::path assetPath = getAssetPath(guid);
		if (!guid.isValid() || assetPath.empty())
		{
			LOG_ERROR("[TextureManager] Cannot refresh an asset without a registered texture path.");
			return false;
		}
		std::error_code error;
		const std::filesystem::path normalizedPath = std::filesystem::weakly_canonical(assetPath, error);
		if (error)
		{
			LOG_ERROR("[TextureManager] Cannot resolve texture path for refresh: {}", error.message());
			return false;
		}
		struct Replacement
		{
			TextureHandle handle;
			TextureLoadDesc settings;
			std::unique_ptr<Texture> texture;
		};
		std::vector<Replacement> replacements;
		TextureLoadDesc savedSettings;
		const bool hasSavedSettings = getImportSettings(guid, savedSettings);
		const auto [begin, end] = m_pathToHandle.equal_range(normalizedPath);
		try
		{
			for (auto iterator = begin; iterator != end; ++iterator)
			{
				const CachedTexture& cached = iterator->second;
				if (get(cached.handle) == nullptr)
					continue;
				const TextureLoadDesc effectiveSettings = hasSavedSettings ? savedSettings : cached.desc;
				auto texture = std::make_unique<Texture>();
				if (m_device == nullptr || m_directQueue == nullptr || m_directFence == nullptr
					|| m_descriptorHeaps == nullptr
					|| !texture->initialize(*m_device->get(), m_descriptorHeaps->resourceHeap(),
						*m_directQueue, *m_directFence, normalizedPath, effectiveSettings))
				{
					LOG_ERROR("[TextureManager] Failed to stage a cached texture variant for refresh: {}",
						String::fromWide(normalizedPath.c_str()).c_str());
					return false;
				}
				replacements.push_back({ cached.handle, effectiveSettings, std::move(texture) });
			}
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TextureManager] Insufficient memory to refresh cached texture variants.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[TextureManager] Cached texture variant count exceeds supported limits.");
			return false;
		}
		for (Replacement& replacement : replacements)
		{
			if (replacement.handle.index >= m_textures.size()
				|| m_textures[replacement.handle.index].generation != replacement.handle.generation)
			{
				LOG_ERROR("[TextureManager] Cached texture changed while refreshing its asset.");
				return false;
			}
		}
		for (Replacement& replacement : replacements)
		{
			m_textures[replacement.handle.index].texture.swap(replacement.texture);
			for (auto iterator = begin; iterator != end; ++iterator)
				if (iterator->second.handle == replacement.handle)
					iterator->second.desc = replacement.settings;
		}
		return true;
	}

	bool TextureManager::getImportSettings(const AssetGUID& guid, TextureLoadDesc& settings) const
	{
		settings = TextureLoadDesc{};
		if (!guid.isValid())
			return false;
		const std::scoped_lock lock(m_assetPathMutex);
		const auto found = m_importSettings.find(guid);
		if (found == m_importSettings.end())
			return false;
		settings = found->second;
		return true;
	}

	bool TextureManager::setImportSettings(const AssetGUID& guid, const TextureLoadDesc& settings)
	{
		if (!guid.isValid() || !validImportSettings(settings))
		{
			LOG_ERROR("[TextureManager] Invalid per-asset texture import settings.");
			return false;
		}
		const std::scoped_lock lock(m_assetPathMutex);
		try
		{
			auto updated = m_importSettings;
			updated.insert_or_assign(guid, settings);
			if (!saveImportSettings(updated))
				return false;
			m_importSettings = std::move(updated);
			return true;
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TextureManager] Insufficient memory to save per-asset import settings.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[TextureManager] Per-asset import settings reached their capacity.");
			return false;
		}
	}

	bool TextureManager::loadImportSettings()
	{
		m_importSettings.clear();
		const std::filesystem::path path = L"Library\\TextureImportSettings.bin";
		std::error_code error;
		if (!std::filesystem::exists(path, error))
		{
			if (error)
			{
				LOG_ERROR("[TextureManager] Cannot inspect local import settings: {}", error.message());
				return false;
			}
			m_importSettings.clear();
			return true;
		}
		const auto size = std::filesystem::file_size(path, error);
		constexpr std::uintmax_t HEADER_SIZE = sizeof(TEXTURE_IMPORT_SETTINGS_MAGIC) - 1
			+ sizeof(std::uint32_t) * 2;
		constexpr std::uintmax_t RECORD_SIZE = sizeof(std::uint64_t) * 2 + sizeof(std::uint8_t) * 2;
		if (error || size < HEADER_SIZE || (size - HEADER_SIZE) % RECORD_SIZE != 0
			|| (size - HEADER_SIZE) / RECORD_SIZE > MAX_TEXTURE_IMPORT_SETTINGS)
		{
			LOG_ERROR("[TextureManager] Local import settings file has an invalid size.");
			return false;
		}
		std::ifstream file(path, std::ios::binary);
		std::array<char, sizeof(TEXTURE_IMPORT_SETTINGS_MAGIC) - 1> magic{};
		std::uint32_t version = 0;
		std::uint32_t count = 0;
		file.read(magic.data(), static_cast<std::streamsize>(magic.size()));
		if (!file || std::memcmp(magic.data(), TEXTURE_IMPORT_SETTINGS_MAGIC, magic.size()) != 0
			|| !readValue(file, version) || version != TEXTURE_IMPORT_SETTINGS_VERSION
			|| !readValue(file, count)
			|| size != HEADER_SIZE + static_cast<std::uintmax_t>(count) * RECORD_SIZE)
		{
			LOG_ERROR("[TextureManager] Local import settings header or version is invalid.");
			return false;
		}
		std::unordered_map<AssetGUID, TextureLoadDesc, ObjectGUIDHash> loaded;
		try
		{
			loaded.reserve(count);
			for (std::uint32_t index = 0; index < count; ++index)
			{
				AssetGUID guid;
				std::uint8_t colorSpace = 0;
				std::uint8_t flags = 0;
				if (!readValue(file, guid.high) || !readValue(file, guid.low)
					|| !readValue(file, colorSpace) || !readValue(file, flags)
					|| !guid.isValid() || colorSpace > static_cast<std::uint8_t>(TextureColorSpace::SRGB)
					|| (flags & ~std::uint8_t{ 7 }) != 0)
				{
					LOG_ERROR("[TextureManager] Local import settings contain an invalid record.");
					return false;
				}
				TextureLoadDesc settings;
				settings.colorSpace = static_cast<TextureColorSpace>(colorSpace);
				settings.generateMips = (flags & 1u) != 0;
				settings.allowCompression = (flags & 2u) != 0;
				settings.premultipliedAlpha = (flags & 4u) != 0;
				if (!loaded.emplace(guid, settings).second)
				{
					LOG_ERROR("[TextureManager] Local import settings contain a duplicate asset GUID.");
					return false;
				}
			}
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TextureManager] Insufficient memory to load local import settings.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[TextureManager] Local import settings exceed supported capacity.");
			return false;
		}
		m_importSettings = std::move(loaded);
		return true;
	}

	bool TextureManager::saveImportSettings(
		const std::unordered_map<AssetGUID, TextureLoadDesc, ObjectGUIDHash>& settings) const
	{
		if (settings.size() > MAX_TEXTURE_IMPORT_SETTINGS)
		{
			LOG_ERROR("[TextureManager] Per-asset import settings exceed supported capacity.");
			return false;
		}
		std::error_code error;
		std::filesystem::create_directories(L"Library", error);
		if (error)
		{
			LOG_ERROR("[TextureManager] Cannot create local settings directory: {}", error.message());
			return false;
		}
		static std::atomic<std::uint64_t> sequence{ 0 };
		const std::filesystem::path destination = L"Library\\TextureImportSettings.bin";
		const std::filesystem::path temporary = destination.wstring() + L".tmp-"
			+ std::to_wstring(GetCurrentProcessId()) + L"-"
			+ std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed));
		struct TemporaryCleanup
		{
			std::filesystem::path path;
			~TemporaryCleanup() { DeleteFileW(path.c_str()); }
		} cleanup{ temporary };

		std::vector<std::pair<AssetGUID, TextureLoadDesc>> ordered;
		try
		{
			ordered.reserve(settings.size());
			for (const auto& entry : settings)
			{
				if (!entry.first.isValid() || !validImportSettings(entry.second))
				{
					LOG_ERROR("[TextureManager] Refusing to persist invalid import settings.");
					return false;
				}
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
				LOG_ERROR("[TextureManager] Cannot create local import settings file.");
				return false;
			}
			file.write(TEXTURE_IMPORT_SETTINGS_MAGIC, sizeof(TEXTURE_IMPORT_SETTINGS_MAGIC) - 1);
			const auto count = static_cast<std::uint32_t>(ordered.size());
			if (!file || !writeValue(file, TEXTURE_IMPORT_SETTINGS_VERSION) || !writeValue(file, count))
				return false;
			for (const auto& [guid, value] : ordered)
			{
				const auto colorSpace = static_cast<std::uint8_t>(value.colorSpace);
				const std::uint8_t flags = static_cast<std::uint8_t>((value.generateMips ? 1u : 0u)
					| (value.allowCompression ? 2u : 0u) | (value.premultipliedAlpha ? 4u : 0u));
				if (!writeValue(file, guid.high) || !writeValue(file, guid.low)
					|| !writeValue(file, colorSpace) || !writeValue(file, flags))
				{
					LOG_ERROR("[TextureManager] Failed writing local import settings.");
					return false;
				}
			}
			file.flush();
			if (!file)
			{
				LOG_ERROR("[TextureManager] Failed flushing local import settings.");
				return false;
			}
			file.close();
			if (!MoveFileExW(temporary.c_str(), destination.c_str(),
				MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			{
				LOG_ERROR("[TextureManager] Cannot atomically replace local import settings (Windows error {}).",
					GetLastError());
				return false;
			}
			cleanup.path.clear();
			return true;
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TextureManager] Insufficient memory to serialize local import settings.");
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[TextureManager] Local import settings exceed supported capacity.");
			return false;
		}
	}

	bool TextureManager::registerAssetPath(const AssetGUID& guid, const std::filesystem::path& path)
	{
		if (!guid.isValid() || path.empty())
			return false;
		std::error_code error;
		const std::filesystem::path normalizedPath = std::filesystem::weakly_canonical(path, error);
		if (error)
		{
			LOG_ERROR("[TextureManager] Asset path normalization failed: {} ({})", path.string(), error.message());
			return false;
		}

		const std::scoped_lock lock(m_assetPathMutex);
		if (const auto guidEntry = m_guidToPath.find(guid); guidEntry != m_guidToPath.end())
			return guidEntry->second == normalizedPath;
		if (const auto pathEntry = m_pathToGuid.find(normalizedPath); pathEntry != m_pathToGuid.end())
			return pathEntry->second == guid;

		try
		{
			const auto [guidEntry, guidInserted] = m_guidToPath.emplace(guid, normalizedPath);
			if (!guidInserted)
				return guidEntry->second == normalizedPath;

			try
			{
				const auto [pathEntry, pathInserted] = m_pathToGuid.emplace(normalizedPath, guid);
				GE_UNUSED(pathEntry);
				if (!pathInserted)
				{
					m_guidToPath.erase(guidEntry);
					return false;
				}
			}
			catch (const std::bad_alloc&)
			{
				m_guidToPath.erase(guidEntry);
				throw;
			}
			catch (const std::length_error&)
			{
				m_guidToPath.erase(guidEntry);
				throw;
			}
			return true;
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TextureManager] Memory allocation failed while registering texture asset path: {}",
				path.string());
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[TextureManager] Texture asset path registry reached its maximum capacity.");
			return false;
		}
	}

	AssetGUID TextureManager::registerAssetPath(const std::filesystem::path& path)
	{
		if (path.empty())
			return {};
		std::error_code error;
		const std::filesystem::path normalizedPath = std::filesystem::weakly_canonical(path, error);
		if (error)
		{
			LOG_ERROR("[TextureManager] Asset path normalization failed: {} ({})", path.string(), error.message());
			return {};
		}
		const std::scoped_lock lock(m_assetPathMutex);
		if (const auto found = m_pathToGuid.find(normalizedPath); found != m_pathToGuid.end())
			return found->second;

		try
		{
			const AssetGUID guid = AssetGUID::generate();
			const auto [guidEntry, guidInserted] = m_guidToPath.emplace(guid, normalizedPath);
			GE_UNUSED(guidEntry);
			if (!guidInserted)
			{
				LOG_ERROR("[TextureManager] Generated texture asset GUID is already registered.");
				return {};
			}

			try
			{
				const auto [pathEntry, pathInserted] = m_pathToGuid.emplace(normalizedPath, guid);
				GE_UNUSED(pathEntry);
				if (!pathInserted)
				{
					m_guidToPath.erase(guid);
					LOG_ERROR("[TextureManager] Texture asset path became registered during insertion.");
					return {};
				}
			}
			catch (const std::bad_alloc&)
			{
				m_guidToPath.erase(guid);
				throw;
			}
			catch (const std::length_error&)
			{
				m_guidToPath.erase(guid);
				throw;
			}
			return guid;
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TextureManager] Memory allocation failed while registering texture asset path: {}",
				path.string());
			return {};
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[TextureManager] Texture asset path registry reached its maximum capacity.");
			return {};
		}
	}

	AssetGUID TextureManager::importAssetPath(const std::filesystem::path& source, std::filesystem::path& importedPath)
	{
		std::filesystem::path path;
		std::error_code error;
		bool copied = false;
		if (!AssetImport::importFile(L".", source, L"Textures", path, copied, error))
		{
			importedPath.clear();
			LOG_ERROR("[TextureManager] Texture import failed: {}", error.message());
			return {};
		}
		if (!Texture::validateFile(path))
		{
			importedPath.clear();
			if (copied)
				LOG_ERROR("[TextureManager] Invalid copied texture was retained for inspection: {}",
					String::fromWide(path.c_str()).c_str());
			return {};
		}
		const auto normalizedPath = std::filesystem::weakly_canonical(path, error);
		if (error)
		{
			importedPath.clear();
			LOG_ERROR("[TextureManager] Cannot resolve imported texture path: {}", error.message());
			return {};
		}
		AssetGUID guid;
		{
			const std::scoped_lock lock(m_assetPathMutex);
			const auto found = m_pathToGuid.find(normalizedPath);
			if (found != m_pathToGuid.end())
				guid = found->second;
		}
		if (guid.isValid())
		{
			if (!AssetRegistry::instance().registerExistingGuid(path, guid))
				guid = {};
		}
		else
			guid = AssetRegistry::instance().registerPath(path);
		if (!guid.isValid() || !registerAssetPath(guid, path))
		{
			importedPath.clear();
			if (copied)
				LOG_ERROR("[TextureManager] Texture registration failed or conflicted; the copied file was retained: {}",
					String::fromWide(path.c_str()).c_str());
			else
				LOG_ERROR("[TextureManager] Texture registration failed or conflicted: {}", String::fromWide(path.c_str()).c_str());
			return {};
		}
		if (copied && !AssetRegistry::instance().recordSource(guid, source))
			LOG_ERROR("[TextureManager] Texture imported, but its source was not recorded.");
		importedPath = std::move(path);
		return guid;
	}

	std::filesystem::path TextureManager::getAssetPath(const AssetGUID& guid) const
	{
		const std::scoped_lock lock(m_assetPathMutex);
		const auto found = m_guidToPath.find(guid);
		return found == m_guidToPath.end() ? std::filesystem::path{} : found->second;
	}

	TextureHandle TextureManager::load(const AssetGUID& guid, const TextureLoadDesc& desc)
	{
		std::filesystem::path path;
		{
			const std::scoped_lock lock(m_assetPathMutex);
			const auto found = m_guidToPath.find(guid);
			if (found == m_guidToPath.end())
				return TextureHandle::Invalid();
			path = found->second;
		}
		return load(path, desc);
	}

	Texture* TextureManager::get(TextureHandle handle) noexcept
	{
		if (!handle.isValid() || handle.index >= static_cast<uint32_t>(m_textures.size()))
			return nullptr;
		const TextureEntry& entry = m_textures[handle.index];
		return entry.generation == handle.generation && entry.texture != nullptr && entry.texture->isLoaded()
			? entry.texture.get() : nullptr;
	}

	const Texture* TextureManager::get(TextureHandle handle) const noexcept
	{
		if (!handle.isValid() || handle.index >= static_cast<uint32_t>(m_textures.size()))
			return nullptr;
		const TextureEntry& entry = m_textures[handle.index];
		return entry.generation == handle.generation && entry.texture != nullptr && entry.texture->isLoaded()
			? entry.texture.get() : nullptr;
	}

	void TextureManager::unload(TextureHandle handle) noexcept
	{
		if (!handle.isValid() || handle.index >= static_cast<uint32_t>(m_textures.size()))
			return;

		TextureEntry& entry = m_textures[handle.index];
		if (entry.generation != handle.generation || !entry.texture)
			return;
		if (handle == m_defaultWhite || handle == m_defaultBlack || handle == m_defaultNormal
			|| handle == m_defaultMetallicRoughness || handle == m_defaultError)
			return;

		const TextureResourceInfo* const info = entry.texture->getResourceInfo();
		const std::uint32_t srvIndex = info != nullptr ? info->srvIndex : TextureHandle::INVALID_INDEX;
		if (!entry.texture->finalize())
		{
			LOG_ERROR("[TextureManager] GPU完了を確認できないためTextureをUnloadできません");
			return;
		}
		if (srvIndex != TextureHandle::INVALID_INDEX
			&& !m_descriptorHeaps->resourceHeap().release(srvIndex))
			LOG_ERROR("[TextureManager] Texture SRV Descriptor を解放できませんでした");

		for (auto it = m_pathToHandle.begin(); it != m_pathToHandle.end();)
		{
			if (it->second.handle == handle)
				it = m_pathToHandle.erase(it);
			else
				++it;
		}
		entry.texture.reset();
	}

	void TextureManager::clear() noexcept
	{
		if (m_directFence != nullptr)
		{
			const std::uint64_t fenceValue = m_directFence->getLastSignaledValue();
			if (fenceValue != 0 && !m_directFence->isComplete(fenceValue)
				&& !m_directFence->waitOnCpu(fenceValue))
			{
				LOG_ERROR("[TextureManager] GPU完了を確認できないためClearを中止します");
				return;
			}
		}

		for (TextureEntry& entry : m_textures)
		{
			if (!entry.texture)
				continue;

			const TextureResourceInfo* const info = entry.texture->getResourceInfo();
			const std::uint32_t srvIndex = info != nullptr ? info->srvIndex : TextureHandle::INVALID_INDEX;
			if (!entry.texture->finalize())
			{
				LOG_ERROR("[TextureManager] GPU完了を確認できないためClearを中止します");
				return;
			}
			if (srvIndex != TextureHandle::INVALID_INDEX
				&& !m_descriptorHeaps->resourceHeap().release(srvIndex))
			{
				LOG_ERROR("[TextureManager] Texture SRV Descriptor を解放できないためClearを中止します");
				return;
			}
		}
		m_textures.clear();
		m_pathToHandle.clear();
		m_defaultWhite = TextureHandle::Invalid();
		m_defaultBlack = TextureHandle::Invalid();
		m_defaultNormal = TextureHandle::Invalid();
		m_defaultMetallicRoughness = TextureHandle::Invalid();
		m_defaultError = TextureHandle::Invalid();
	}

	bool TextureManager::exists(const std::filesystem::path& path) const noexcept
	{
		if (path.empty())
			return false;
		std::error_code error;
		const auto normalizedPath = std::filesystem::weakly_canonical(path, error);
		if (error)
			return false;
		const auto [begin, end] = m_pathToHandle.equal_range(normalizedPath);
		return std::any_of(begin, end, [this](const auto& entry)
			{
				return get(entry.second.handle) != nullptr;
			});
	}

	uint32_t TextureManager::getLoadedTextureCount() const noexcept
	{
		return static_cast<uint32_t>(std::count_if(m_textures.begin(), m_textures.end(),
			[](const TextureEntry& entry) { return entry.texture != nullptr; }));
	}

	std::uint32_t TextureManager::getSRVIndex(const TextureHandle handle) const noexcept
	{
		const Texture* texture = get(handle);
		const TextureResourceInfo* info = texture != nullptr ? texture->getResourceInfo() : nullptr;
		return info != nullptr ? info->srvIndex : TextureHandle::INVALID_INDEX;
	}

	bool TextureManager::createDefaultTextures()
	{
		const auto create = [this](const std::array<std::uint8_t, 4>& color, TextureHandle& destination)
			{
				if (m_nextGeneration == 0
					|| m_textures.size() >= TextureHandle::INVALID_INDEX)
				{
					LOG_ERROR("[TextureManager] Texture handle space exhausted");
					return false;
				}

				auto texture = std::make_unique<Texture>();
				if (!texture->initializeSolidColor(*m_device->get(), m_descriptorHeaps->resourceHeap(),
					*m_directQueue, *m_directFence, color))
					return false;
				const std::uint32_t generation = m_nextGeneration++;
				destination = TextureHandle{ static_cast<std::uint32_t>(m_textures.size()), generation };
				m_textures.push_back({ std::move(texture), generation });
				return true;
			};

		return create({ 255, 255, 255, 255 }, m_defaultWhite)
			&& create({ 0, 0, 0, 255 }, m_defaultBlack)
			&& create({ 128, 128, 255, 255 }, m_defaultNormal)
			&& create({ 0, 255, 0, 255 }, m_defaultMetallicRoughness)
			&& create({ 255, 0, 255, 255 }, m_defaultError);
	}

	TextureHandle TextureManager::loadInternal(const std::filesystem::path& path, const TextureLoadDesc& desc,
		const bool addToCache)
	{
		if (m_device == nullptr)
		{
			LOG_ERROR("[TextureManager] デバイスが無効です");
			return TextureHandle::Invalid();
		}

		if (m_nextGeneration == 0 || m_textures.size() >= TextureHandle::INVALID_INDEX)
		{
			LOG_ERROR("[TextureManager] Texture handle space exhausted");
			return TextureHandle::Invalid();
		}

		std::uint32_t allocatedSrvIndex = TextureHandle::INVALID_INDEX;
		try
		{
			const auto cachePath = path;
			auto texture = std::make_unique<Texture>();
			if (!texture->initialize(*m_device->get(), m_descriptorHeaps->resourceHeap(),
				*m_directQueue, *m_directFence, path, desc))
			{
				LOG_ERROR("[TextureManager] テクスチャ初期化失敗: {}", String::fromWide(path.c_str()).c_str());
				return TextureHandle::Invalid();
			}
			const TextureResourceInfo* const info = texture->getResourceInfo();
			if (info == nullptr)
			{
				LOG_ERROR("[TextureManager] Initialized texture has no SRV resource information: {}", String::fromWide(path.c_str()).c_str());
				return TextureHandle::Invalid();
			}
			allocatedSrvIndex = info->srvIndex;

			const std::uint32_t generation = m_nextGeneration;
			const TextureHandle handle{ static_cast<std::uint32_t>(m_textures.size()), generation };
			m_textures.reserve(m_textures.size() + 1);
			if (addToCache)
				m_pathToHandle.reserve(m_pathToHandle.size() + 1);
			m_textures.push_back({ std::move(texture), generation });
			try
			{
				if (addToCache)
					m_pathToHandle.emplace(cachePath, CachedTexture{ desc, handle });
			}
			catch (const std::bad_alloc&)
			{
				m_textures.pop_back();
				throw;
			}
			catch (const std::length_error&)
			{
				m_textures.pop_back();
				throw;
			}

			++m_nextGeneration;
			allocatedSrvIndex = TextureHandle::INVALID_INDEX;
			LOG_DEBUG("[TextureManager] テクスチャロード: {} (Handle: {})", String::fromWide(path.filename().c_str()).c_str(), handle.index);
			return handle;
		}
		catch (const std::bad_alloc&)
		{
			if (allocatedSrvIndex != TextureHandle::INVALID_INDEX
				&& !m_descriptorHeaps->resourceHeap().release(allocatedSrvIndex))
				LOG_ERROR("[TextureManager] Failed to release Texture SRV Descriptor after allocation failure.");
			LOG_ERROR("[TextureManager] メモリ確保に失敗したためテクスチャを登録できません: {}", String::fromWide(path.c_str()).c_str());
			return TextureHandle::Invalid();
		}
		catch (const std::length_error&)
		{
			if (allocatedSrvIndex != TextureHandle::INVALID_INDEX
				&& !m_descriptorHeaps->resourceHeap().release(allocatedSrvIndex))
				LOG_ERROR("[TextureManager] Failed to release Texture SRV Descriptor after capacity failure.");
			LOG_ERROR("[TextureManager] テクスチャ管理容量の上限に達しました: {}", String::fromWide(path.c_str()).c_str());
			return TextureHandle::Invalid();
		}
	}
} // namespace Engine