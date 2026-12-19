#include "Pch.h"
#include "Assets\AssetRegistry.h"
#include "Assets\AssetSourceTracker.h"
#include "Core\Containers\String.h"
#include "Core\Logging\Logger.h"
#include "Core\Serialization\FlatBufferReader.h"
#include "Core\Serialization\FlatBufferWriter.h"
#include "Generated\FlatBuffers\AssetRegistry_generated.h"
#include <cstddef>
#include <cstring>
#include <limits>
#include <set>
#include <tuple>

namespace Engine
{
	namespace
	{
		constexpr std::uint32_t REGISTRY_VERSION = 1;
		constexpr std::uintmax_t MAX_REGISTRY_BYTES = 16u * 1024u * 1024u;
		constexpr wchar_t REGISTRY_NAME[] = L"AssetRegistry.assetdb";
		constexpr wchar_t LOCK_NAME[] = L"AssetRegistry.assetdb.lock";

		bool validRelativePath(const std::filesystem::path& path)
		{
			if (path.empty() || path.has_root_path()) return false;
			auto part = path.begin();
			if (part == path.end() || *part != L"Assets") return false;
			++part;
			if (part == path.end()) return false;
			for (; part != path.end(); ++part)
				if (*part == L"." || *part == L".." || part->empty()) return false;
			return true;
		}

		bool samePath(const std::filesystem::path& left, const std::filesystem::path& right)
		{
			const auto& a = left.native();
			const auto& b = right.native();
			return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()),
				b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
		}

		struct PathLess
		{
			bool operator()(const std::filesystem::path& left, const std::filesystem::path& right) const
			{
				const auto& a = left.native();
				const auto& b = right.native();
				return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()),
					b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN;
			}
		};

		struct FileHandleDeleter
		{
			void operator()(void* handle) const noexcept { CloseHandle(handle); }
		};
		using FileHandle = std::unique_ptr<void, FileHandleDeleter>;

		FileHandle acquireWriteLock(const std::filesystem::path& assets)
		{
			HANDLE handle = CreateFileW((assets / LOCK_NAME).c_str(), GENERIC_READ | GENERIC_WRITE, 0,
				nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
			if (handle == INVALID_HANDLE_VALUE)
			{
				LOG_ERROR("[AssetRegistry] Cannot acquire registry write lock (Windows error: {}).", GetLastError());
				return {};
			}
			return FileHandle(handle);
		}

		bool markForDeletion(HANDLE handle)
		{
			FILE_DISPOSITION_INFO disposition{};
			disposition.DeleteFile = TRUE;
			return SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition)) != FALSE;
		}

		bool renameOpenFile(HANDLE handle, const std::filesystem::path& destination)
		{
			const auto& name = destination.native();
			const size_t nameBytes = name.size() * sizeof(wchar_t);
			const size_t infoBytes = offsetof(FILE_RENAME_INFO, FileName) + nameBytes + sizeof(wchar_t);
			if (infoBytes > std::numeric_limits<DWORD>::max())
			{
				LOG_ERROR("[AssetRegistry] Rename destination is too long.");
				return false;
			}
			std::vector<std::uint64_t> storage((infoBytes + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
			auto* const info = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
			info->ReplaceIfExists = FALSE;
			info->RootDirectory = nullptr;
			info->FileNameLength = static_cast<DWORD>(nameBytes);
			// Windows may inspect the terminating null when resolving the absolute path.
			std::memcpy(info->FileName, name.c_str(), nameBytes + sizeof(wchar_t));
			if (SetFileInformationByHandle(handle, FileRenameInfo, info, static_cast<DWORD>(infoBytes)))
				return true;
			LOG_ERROR("[AssetRegistry] Cannot rename asset (Windows error: {}).", GetLastError());
			return false;
		}

		struct UncommittedLinkGuard
		{
			bool committed = false;
			~UncommittedLinkGuard()
			{
				if (!committed)
					LOG_ERROR("[AssetRegistry] Move did not commit. The destination link remains; inspect it before removing it.");
			}
		};

		bool removeUncommittedLink(FileHandle& original, const std::filesystem::path& source,
			const std::filesystem::path& target)
		{
			FileHandle witness(CreateFileW(source.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
				nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
			if (witness.get() == INVALID_HANDLE_VALUE)
			{
				witness.release();
				LOG_ERROR("[AssetRegistry] Cannot verify the move source for cleanup (Windows error: {}).", GetLastError());
				return false;
			}
			BY_HANDLE_FILE_INFORMATION originalInfo{}, witnessInfo{};
			if (!GetFileInformationByHandle(original.get(), &originalInfo)
				|| !GetFileInformationByHandle(witness.get(), &witnessInfo)
				|| (originalInfo.nFileIndexHigh == 0 && originalInfo.nFileIndexLow == 0)
				|| originalInfo.dwVolumeSerialNumber != witnessInfo.dwVolumeSerialNumber
				|| originalInfo.nFileIndexHigh != witnessInfo.nFileIndexHigh
				|| originalInfo.nFileIndexLow != witnessInfo.nFileIndexLow
				|| (witnessInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
			{
				LOG_ERROR("[AssetRegistry] Move source changed before cleanup.");
				return false;
			}

			// Keep the file identity alive while reopening the new link with delete access.
			original.reset();
			FileHandle destination(CreateFileW(target.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
				nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
			if (destination.get() == INVALID_HANDLE_VALUE)
			{
				destination.release();
				LOG_ERROR("[AssetRegistry] Cannot open the uncommitted link for cleanup (Windows error: {}).", GetLastError());
				return false;
			}
			FileHandle currentSource(CreateFileW(source.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
				nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
			if (currentSource.get() == INVALID_HANDLE_VALUE)
			{
				currentSource.release();
				LOG_ERROR("[AssetRegistry] Cannot verify the original link for cleanup (Windows error: {}).", GetLastError());
				return false;
			}
			BY_HANDLE_FILE_INFORMATION targetInfo{}, sourceInfo{};
			if (!GetFileInformationByHandle(destination.get(), &targetInfo)
				|| !GetFileInformationByHandle(currentSource.get(), &sourceInfo)
				|| (targetInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0
				|| (sourceInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0
				|| targetInfo.nNumberOfLinks < 2
				|| targetInfo.dwVolumeSerialNumber != originalInfo.dwVolumeSerialNumber
				|| targetInfo.nFileIndexHigh != originalInfo.nFileIndexHigh
				|| targetInfo.nFileIndexLow != originalInfo.nFileIndexLow
				|| sourceInfo.dwVolumeSerialNumber != originalInfo.dwVolumeSerialNumber
				|| sourceInfo.nFileIndexHigh != originalInfo.nFileIndexHigh
				|| sourceInfo.nFileIndexLow != originalInfo.nFileIndexLow)
			{
				LOG_ERROR("[AssetRegistry] Uncommitted link or original source changed; cleanup was refused.");
				return false;
			}
			if (!markForDeletion(destination.get()))
			{
				LOG_ERROR("[AssetRegistry] Cannot remove the uncommitted link (Windows error: {}).", GetLastError());
				return false;
			}
			return true;
		}
	}

	AssetRegistry::AssetRegistry(std::filesystem::path projectRoot) : m_root(std::move(projectRoot)) {}

	AssetRegistry& AssetRegistry::instance()
	{
		static AssetRegistry registry(L".");
		return registry;
	}

	bool AssetRegistry::load()
	{
		if (m_loaded) return true;
		if (m_loadFailed) return false;
		if (readRegistry())
		{
			m_revision.fetch_add(1, std::memory_order_release);
			return true;
		}
		m_loadFailed = true;
		return false;
	}

	bool AssetRegistry::readRegistry()
	{
		std::error_code error;
		const auto registryPath = m_root / L"Assets" / REGISTRY_NAME;
		const bool exists = std::filesystem::exists(registryPath, error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot inspect registry: {}", error.message());
			return false;
		}
		if (!exists)
		{
			if (m_seenRegistry)
			{
				LOG_ERROR("[AssetRegistry] Previously loaded registry is missing.");
				return false;
			}
			m_loaded = true;
			return true;
		}
		const auto size = std::filesystem::file_size(registryPath, error);
		if (error || size > MAX_REGISTRY_BYTES)
		{
			LOG_ERROR("[AssetRegistry] Registry is unreadable or exceeds the size limit.");
			return false;
		}
		Serialization::FlatBufferReader reader;
		if (!reader.open(registryPath) || !reader.hasIdentifier("AREG")) return false;
		flatbuffers::Verifier verifier(reader.data(), reader.size());
		if (!Serialization::VerifyAssetRegistryFileBuffer(verifier))
		{
			LOG_ERROR("[AssetRegistry] Invalid registry data.");
			return false;
		}
		const auto* file = Serialization::GetAssetRegistryFile(reader.data());
		if (file->version() != REGISTRY_VERSION || !file->assets())
		{
			LOG_ERROR("[AssetRegistry] Unsupported registry version or missing entries.");
			return false;
		}
		std::unordered_map<AssetGUID, std::filesystem::path, ObjectGUIDHash> entries;
		std::set<std::filesystem::path, PathLess> paths;
		for (const auto* asset : *file->assets())
		{
			if (!asset || !asset->guid() || !asset->path())
			{
				LOG_ERROR("[AssetRegistry] Registry contains an incomplete entry.");
				return false;
			}
			const AssetGUID guid{ asset->guid()->high(), asset->guid()->low() };
			const std::string_view text = asset->path()->string_view();
			if (!guid.isValid() || text.empty() || text.size() > 65535
				|| text.find('\0') != std::string_view::npos
				|| MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
					static_cast<int>(text.size()), nullptr, 0) == 0)
			{
				LOG_ERROR("[AssetRegistry] Registry contains an invalid GUID or path.");
				return false;
			}
			std::filesystem::path path(String(text).toWide());
			path.make_preferred();
			if (!validRelativePath(path)
				|| samePath(path, std::filesystem::path(L"Assets") / REGISTRY_NAME)
				|| samePath(path, std::filesystem::path(L"Assets") / LOCK_NAME))
			{
				LOG_ERROR("[AssetRegistry] Registry contains a path outside Assets.");
				return false;
			}
			if (!paths.insert(path).second)
			{
				LOG_ERROR("[AssetRegistry] Registry contains duplicate asset paths.");
				return false;
			}
			if (!entries.emplace(guid, path).second)
			{
				LOG_ERROR("[AssetRegistry] Registry contains duplicate GUIDs.");
				return false;
			}
		}
		m_entries = std::move(entries);
		m_seenRegistry = true;
		m_loaded = true;
		return true;
	}

	bool AssetRegistry::save(const std::unordered_map<AssetGUID, std::filesystem::path, ObjectGUIDHash>& entries) const
	{
		flatbuffers::FlatBufferBuilder builder;
		std::vector<flatbuffers::Offset<Serialization::RegisteredAsset>> assets;
		assets.reserve(entries.size());
		for (const auto& [guid, path] : entries)
		{
			const Serialization::AssetGuid savedGuid(guid.high, guid.low);
			const auto text = String::fromWide(path.c_str());
			if (text.size() == 0 || text.size() > 65535)
			{
				LOG_ERROR("[AssetRegistry] Cannot encode asset path.");
				return false;
			}
			assets.push_back(Serialization::CreateRegisteredAsset(builder, &savedGuid, builder.CreateString(text.view())));
		}
		const auto root = Serialization::CreateAssetRegistryFile(builder, REGISTRY_VERSION, builder.CreateVector(assets));
		Serialization::FinishAssetRegistryFileBuffer(builder, root);
		if (builder.GetSize() > MAX_REGISTRY_BYTES)
		{
			LOG_ERROR("[AssetRegistry] Registry exceeds the size limit.");
			return false;
		}
		return Serialization::FlatBufferWriter{}.saveAtomic(m_root / L"Assets" / REGISTRY_NAME,
			std::span<const std::uint8_t>(builder.GetBufferPointer(), builder.GetSize()));
	}

	AssetGUID AssetRegistry::registerPath(const std::filesystem::path& path)
	{
		return registerPathImpl(path, {});
	}

	bool AssetRegistry::registerExistingGuid(const std::filesystem::path& path, const AssetGUID& guid)
	{
		if (!guid.isValid())
		{
			LOG_ERROR("[AssetRegistry] Cannot register an invalid existing GUID.");
			return false;
		}
		return registerPathImpl(path, guid) == guid;
	}

	bool AssetRegistry::registerExistingGuids(
		const std::span<const std::pair<AssetGUID, std::filesystem::path>> entries)
	{
		if (entries.empty())
		{
			LOG_ERROR("[AssetRegistry] Cannot register an empty batch.");
			return false;
		}
		const std::scoped_lock lock(m_mutex);
		std::error_code error;
		const auto assets = std::filesystem::canonical(m_root / L"Assets", error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot resolve Assets directory: {}", error.message());
			return false;
		}
		const auto writeLock = acquireWriteLock(assets);
		if (!writeLock) return false;
		m_loaded = false;
		m_loadFailed = false;
		if (!load()) return false;

		auto updated = m_entries;
		std::set<std::filesystem::path, PathLess> batchPaths;
		std::unordered_set<AssetGUID, ObjectGUIDHash> batchGuids;
		std::set<std::tuple<DWORD, DWORD, DWORD>> fileIdentities;
		std::vector<FileHandle> handles;
		handles.reserve(entries.size());
		bool changed = false;
		for (const auto& [guid, path] : entries)
		{
			if (!guid.isValid() || path.empty() || !batchGuids.insert(guid).second)
			{
				LOG_ERROR("[AssetRegistry] Batch contains an invalid or duplicate GUID.");
				return false;
			}
			const auto absolute = std::filesystem::absolute(path, error).lexically_normal();
			if (error)
			{
				LOG_ERROR("[AssetRegistry] Cannot resolve batch path: {}", error.message());
				return false;
			}
			const auto source = std::filesystem::canonical(absolute, error);
			if (error || !samePath(absolute, source))
			{
				LOG_ERROR("[AssetRegistry] Batch file is missing or traverses a link.");
				return false;
			}
			const auto relative = source.lexically_relative(assets);
			const auto stored = (std::filesystem::path(L"Assets") / relative).lexically_normal();
			if (relative.empty() || *relative.begin() == L".." || !validRelativePath(stored)
				|| samePath(stored, std::filesystem::path(L"Assets") / REGISTRY_NAME)
				|| samePath(stored, std::filesystem::path(L"Assets") / LOCK_NAME)
				|| !batchPaths.insert(stored).second)
			{
				LOG_ERROR("[AssetRegistry] Batch contains an invalid or duplicate asset path.");
				return false;
			}
			const HANDLE raw = CreateFileW(source.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
				OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
			if (raw == INVALID_HANDLE_VALUE)
			{
				LOG_ERROR("[AssetRegistry] Cannot lock batch file (Windows error: {}).", GetLastError());
				return false;
			}
			FileHandle file(raw);
			BY_HANDLE_FILE_INFORMATION info{};
			if (!GetFileInformationByHandle(raw, &info)
				|| (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0
				|| !fileIdentities.emplace(info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow).second)
			{
				LOG_ERROR("[AssetRegistry] Batch contains an invalid file or duplicate hard link.");
				return false;
			}
			handles.push_back(std::move(file));
			if (const auto existing = updated.find(guid); existing != updated.end())
			{
				if (!samePath(existing->second, stored))
				{
					LOG_ERROR("[AssetRegistry] Batch GUID is already registered to another path.");
					return false;
				}
				continue;
			}
			for (const auto& [existingGuid, existingPath] : updated)
			{
				GE_UNUSED(existingGuid);
				if (samePath(existingPath, stored))
				{
					LOG_ERROR("[AssetRegistry] Batch path is already registered to another GUID.");
					return false;
				}
			}
			updated.emplace(guid, stored);
			changed = true;
		}
		if (!changed) return true;
		if (!save(updated)) return false;
		m_entries = std::move(updated);
		m_seenRegistry = true;
		m_revision.fetch_add(1, std::memory_order_release);
		return true;
	}

	AssetGUID AssetRegistry::registerPathImpl(const std::filesystem::path& path, const AssetGUID& existingGuid)
	{
		const std::scoped_lock lock(m_mutex);
		std::error_code error;
		const auto assets = std::filesystem::canonical(m_root / L"Assets", error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot resolve Assets directory: {}", error.message());
			return {};
		}
		const auto writeLock = acquireWriteLock(assets);
		if (!writeLock) return {};
		m_loaded = false;
		m_loadFailed = false;
		if (!load()) return {};
		const auto source = std::filesystem::canonical(path, error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot resolve asset file: {}", error.message());
			return {};
		}
		if (!std::filesystem::is_regular_file(source, error))
		{
			LOG_ERROR("[AssetRegistry] Asset is not a readable regular file.");
			return {};
		}
		const auto relative = source.lexically_relative(assets);
		if (relative.empty() || *relative.begin() == L"..")
		{
			LOG_ERROR("[AssetRegistry] Cannot register a file outside Assets.");
			return {};
		}
		const auto stored = std::filesystem::path(L"Assets") / relative;
		if (!validRelativePath(stored) || samePath(stored, std::filesystem::path(L"Assets") / REGISTRY_NAME)
			|| samePath(stored, std::filesystem::path(L"Assets") / LOCK_NAME))
		{
			LOG_ERROR("[AssetRegistry] Invalid asset path.");
			return {};
		}
		for (const auto& [guid, existing] : m_entries)
		{
			if (samePath(stored, existing))
			{
				if (existingGuid.isValid() && guid != existingGuid)
				{
					LOG_ERROR("[AssetRegistry] Asset path is already registered with a different GUID.");
					return {};
				}
				return guid;
			}
		}
		const AssetGUID guid = existingGuid.isValid() ? existingGuid : AssetGUID::generate();
		auto updated = m_entries;
		if (!updated.emplace(guid, stored).second)
		{
			LOG_ERROR("[AssetRegistry] Asset GUID is already registered to another path.");
			return {};
		}
		if (!save(updated)) return {};
		m_entries = std::move(updated);
		m_seenRegistry = true;
		m_revision.fetch_add(1, std::memory_order_release);
		return guid;
	}

	bool AssetRegistry::resolve(const AssetGUID& guid, std::filesystem::path& path)
	{
		if (!guid.isValid())
		{
			path.clear();
			LOG_ERROR("[AssetRegistry] Cannot resolve an invalid asset GUID.");
			return false;
		}
		if (!find(guid, path))
		{
			LOG_ERROR("[AssetRegistry] Asset GUID {:016x}{:016x} could not be resolved.", guid.high, guid.low);
			return false;
		}
		return true;
	}

	bool AssetRegistry::validate()
	{
		const std::scoped_lock lock(m_mutex);
		return load();
	}

	bool AssetRegistry::find(const AssetGUID& guid, std::filesystem::path& path)
	{
		const std::scoped_lock lock(m_mutex);
		path.clear();
		if (!guid.isValid() || !load()) return false;
		const auto found = m_entries.find(guid);
		if (found == m_entries.end()) return false;
		path = found->second;
		return true;
	}

	bool AssetRegistry::snapshot(std::vector<std::pair<AssetGUID, std::filesystem::path>>& entries)
	{
		const std::scoped_lock lock(m_mutex);
		entries.clear();
		if (!load()) return false;
		entries.reserve(m_entries.size());
		for (const auto& entry : m_entries)
			entries.push_back(entry);
		return true;
	}

	bool AssetRegistry::recordSource(const AssetGUID& guid, const std::filesystem::path& source)
	{
		return writeSourceRecord(guid, source, false);
	}

	bool AssetRegistry::updateSource(const AssetGUID& guid, const std::filesystem::path& source)
	{
		AssetSourceStatus status;
		if (!inspectSource(guid, status) || !status.hasRecord || status.sourcePath.empty())
		{
			LOG_ERROR("[AssetRegistry] Cannot update a missing local source record.");
			return false;
		}
		std::error_code error;
		const auto recordedSource = std::filesystem::canonical(status.sourcePath, error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot resolve the recorded source path: {}", error.message());
			return false;
		}
		const auto requestedSource = std::filesystem::canonical(source, error);
		if (error || recordedSource != requestedSource)
		{
			LOG_ERROR("[AssetRegistry] Refusing to replace a different recorded source.");
			return false;
		}
		return writeSourceRecord(guid, source, true);
	}

	bool AssetRegistry::writeSourceRecord(const AssetGUID& guid, const std::filesystem::path& source,
		const bool replaceExisting)
	{
		const std::scoped_lock lock(m_mutex);
		if (!guid.isValid() || source.empty())
		{
			LOG_ERROR("[AssetRegistry] Invalid source registration request.");
			return false;
		}
		std::error_code error;
		const auto assets = std::filesystem::canonical(m_root / L"Assets", error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot resolve Assets directory: {}", error.message());
			return false;
		}
		const auto writeLock = acquireWriteLock(assets);
		if (!writeLock) return false;
		m_loaded = false;
		m_loadFailed = false;
		if (!load()) return false;
		const auto found = m_entries.find(guid);
		if (found == m_entries.end())
		{
			LOG_ERROR("[AssetRegistry] Cannot record a source for an unregistered GUID.");
			return false;
		}
		return Detail::recordAssetSource(m_root, guid, found->second, source, replaceExisting);
	}

	bool AssetRegistry::inspectSource(const AssetGUID& guid, AssetSourceStatus& status)
	{
		status = {};
		const std::scoped_lock lock(m_mutex);
		if (!guid.isValid())
		{
			LOG_ERROR("[AssetRegistry] Cannot inspect an invalid GUID.");
			return false;
		}
		std::error_code error;
		const auto assets = std::filesystem::canonical(m_root / L"Assets", error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot resolve Assets directory: {}", error.message());
			return false;
		}
		const auto writeLock = acquireWriteLock(assets);
		if (!writeLock) return false;
		m_loaded = false;
		m_loadFailed = false;
		if (!load()) return false;
		const auto found = m_entries.find(guid);
		if (found == m_entries.end())
		{
			LOG_ERROR("[AssetRegistry] Cannot inspect a source for an unregistered GUID.");
			return false;
		}
		return Detail::inspectAssetSource(m_root, guid, found->second, status);
	}

	bool AssetRegistry::move(const AssetGUID& guid, const std::filesystem::path& destination)
	{
		const std::scoped_lock lock(m_mutex);
		if (!guid.isValid() || destination.empty() || destination.filename().empty())
		{
			LOG_ERROR("[AssetRegistry] Invalid asset move request.");
			return false;
		}
		std::error_code error;
		const auto assets = std::filesystem::canonical(m_root / L"Assets", error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot resolve Assets directory: {}", error.message());
			return false;
		}
		const auto writeLock = acquireWriteLock(assets);
		if (!writeLock) return false;
		m_loaded = false;
		m_loadFailed = false;
		if (!load()) return false;
		const auto found = m_entries.find(guid);
		if (found == m_entries.end())
		{
			LOG_ERROR("[AssetRegistry] Cannot move an unregistered GUID.");
			return false;
		}
		const auto destinationParent = destination.parent_path().empty()
			? std::filesystem::path(L".") : destination.parent_path();
		const auto parent = std::filesystem::canonical(destinationParent, error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot resolve destination directory: {}", error.message());
			return false;
		}
		const auto relativeParent = parent.lexically_relative(assets);
		if (relativeParent.empty() || *relativeParent.begin() == L"..")
		{
			LOG_ERROR("[AssetRegistry] Move destination must be inside Assets.");
			return false;
		}
		const auto newPath = (std::filesystem::path(L"Assets") / relativeParent / destination.filename()).lexically_normal();
		if (!validRelativePath(newPath) || samePath(newPath, std::filesystem::path(L"Assets") / REGISTRY_NAME)
			|| samePath(newPath, std::filesystem::path(L"Assets") / LOCK_NAME))
		{
			LOG_ERROR("[AssetRegistry] Invalid asset move destination.");
			return false;
		}
		const bool caseOnly = samePath(found->second, newPath);
		if (caseOnly)
		{
			if (found->second == newPath)
			{
				const auto source = m_root / found->second;
				if (std::filesystem::is_regular_file(source, error)) return true;
				LOG_ERROR("[AssetRegistry] Move source is missing or unreadable.");
				return false;
			}
		}
		for (const auto& entry : m_entries)
			if (entry.first != guid && samePath(entry.second, newPath))
			{
				LOG_ERROR("[AssetRegistry] Move destination belongs to another asset.");
				return false;
			}
		const auto source = assets / found->second.lexically_relative(L"Assets");
		const auto resolvedSource = std::filesystem::canonical(source, error);
		if (error || !samePath(source, resolvedSource))
		{
			LOG_ERROR("[AssetRegistry] Move source is missing or traverses a link.");
			return false;
		}
		HANDLE rawSource = CreateFileW(source.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		if (rawSource == INVALID_HANDLE_VALUE)
		{
			LOG_ERROR("[AssetRegistry] Cannot open move source (Windows error: {}).", GetLastError());
			return false;
		}
		FileHandle sourceHandle(rawSource);
		auto updated = m_entries;
		updated.at(guid) = newPath;
		if (caseOnly)
		{
			const auto target = parent / destination.filename();
			HANDLE rawTarget = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
				nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
			if (rawTarget == INVALID_HANDLE_VALUE)
			{
				LOG_ERROR("[AssetRegistry] Case-only rename requires the destination to resolve to the source file.");
				return false;
			}
			FileHandle targetHandle(rawTarget);
			BY_HANDLE_FILE_INFORMATION sourceInfo{}, targetInfo{};
			if (!GetFileInformationByHandle(sourceHandle.get(), &sourceInfo)
				|| !GetFileInformationByHandle(targetHandle.get(), &targetInfo)
				|| sourceInfo.dwVolumeSerialNumber != targetInfo.dwVolumeSerialNumber
				|| sourceInfo.nFileIndexHigh != targetInfo.nFileIndexHigh
				|| sourceInfo.nFileIndexLow != targetInfo.nFileIndexLow)
			{
				LOG_ERROR("[AssetRegistry] Case-only destination is not the source file.");
				return false;
			}
			targetHandle.reset();
			const bool renameFile = source.filename() != target.filename();
			if (renameFile && !renameOpenFile(sourceHandle.get(), target)) return false;
			if (!save(updated))
			{
				if (renameFile && !renameOpenFile(sourceHandle.get(), source))
					LOG_ERROR("[AssetRegistry] Failed to restore the original filename casing.");
				return false;
			}
			m_entries = std::move(updated);
			m_revision.fetch_add(1, std::memory_order_release);
			return true;
		}
		const auto target = parent / destination.filename();
		if (!CreateHardLinkW(target.c_str(), source.c_str(), nullptr))
		{
			LOG_ERROR("[AssetRegistry] Cannot create destination link without overwriting (Windows error: {}).", GetLastError());
			return false;
		}
		UncommittedLinkGuard uncommitted;
		if (!save(updated))
		{
			if (removeUncommittedLink(sourceHandle, source, target))
				uncommitted.committed = true;
			return false;
		}
		uncommitted.committed = true;
		m_entries = std::move(updated);
		m_revision.fetch_add(1, std::memory_order_release);
		if (!markForDeletion(sourceHandle.get()))
			LOG_WARNING("[AssetRegistry] Move committed, but the original file could not be removed (Windows error: {}).", GetLastError());
		return true;
	}

	bool AssetRegistry::relink(const AssetGUID& guid, const std::filesystem::path& path)
	{
		const std::scoped_lock lock(m_mutex);
		if (!guid.isValid() || path.empty() || path.filename().empty())
		{
			LOG_ERROR("[AssetRegistry] Invalid asset relink request.");
			return false;
		}
		std::error_code error;
		const auto assets = std::filesystem::canonical(m_root / L"Assets", error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot resolve Assets directory: {}", error.message());
			return false;
		}
		const auto writeLock = acquireWriteLock(assets);
		if (!writeLock) return false;
		m_loaded = false;
		m_loadFailed = false;
		if (!load()) return false;
		const auto candidate = (path.is_absolute() ? path : m_root / path).lexically_normal();
		const auto resolved = std::filesystem::canonical(candidate, error);
		if (error || !samePath(candidate, resolved)
			|| !std::filesystem::is_regular_file(resolved, error) || error)
		{
			LOG_ERROR("[AssetRegistry] Relink target must be an existing regular file without links.");
			return false;
		}
		const auto relative = resolved.lexically_relative(assets);
		if (relative.empty() || *relative.begin() == L"..")
		{
			LOG_ERROR("[AssetRegistry] Relink target must be inside Assets.");
			return false;
		}
		const auto newPath = (std::filesystem::path(L"Assets") / relative).lexically_normal();
		if (!validRelativePath(newPath) || samePath(newPath, std::filesystem::path(L"Assets") / REGISTRY_NAME)
			|| samePath(newPath, std::filesystem::path(L"Assets") / LOCK_NAME))
		{
			LOG_ERROR("[AssetRegistry] Invalid asset relink target.");
			return false;
		}
		for (const auto& entry : m_entries)
			if (entry.first != guid && samePath(entry.second, newPath))
			{
				LOG_ERROR("[AssetRegistry] Relink target already belongs to another GUID.");
				return false;
			}
		HANDLE rawFile = CreateFileW(resolved.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		if (rawFile == INVALID_HANDLE_VALUE)
		{
			LOG_ERROR("[AssetRegistry] Cannot lock relink target (Windows error: {}).", GetLastError());
			return false;
		}
		FileHandle fileHandle(rawFile);
		BY_HANDLE_FILE_INFORMATION fileInfo{};
		if (!GetFileInformationByHandle(fileHandle.get(), &fileInfo)
			|| (fileInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
		{
			LOG_ERROR("[AssetRegistry] Relink target is not a readable regular file.");
			return false;
		}
		auto updated = m_entries;
		updated.insert_or_assign(guid, newPath);
		if (!save(updated))
			return false;
		m_entries = std::move(updated);
		m_revision.fetch_add(1, std::memory_order_release);
		return true;
	}

	bool AssetRegistry::commitReimport(const AssetGUID& guid, const std::filesystem::path& expectedPath,
		const std::filesystem::path& source, const std::function<bool()>& replace,
		const std::function<bool()>& rollback)
	{
		const std::scoped_lock lock(m_mutex);
		if (!guid.isValid() || expectedPath.empty() || source.empty() || !replace || !rollback)
		{
			LOG_ERROR("[AssetRegistry] Invalid reimport transaction.");
			return false;
		}
		std::error_code error;
		const auto assets = std::filesystem::canonical(m_root / L"Assets", error);
		if (error)
		{
			LOG_ERROR("[AssetRegistry] Cannot resolve Assets directory: {}", error.message());
			return false;
		}
		const auto writeLock = acquireWriteLock(assets);
		if (!writeLock) return false;
		m_loaded = false;
		m_loadFailed = false;
		if (!load()) return false;
		const auto found = m_entries.find(guid);
		if (found == m_entries.end())
		{
			LOG_ERROR("[AssetRegistry] Cannot reimport an unregistered GUID.");
			return false;
		}
		const auto registeredPath = std::filesystem::weakly_canonical(m_root / found->second, error);
		if (error || !samePath(registeredPath, expectedPath))
		{
			LOG_ERROR("[AssetRegistry] Reimport destination changed before commit.");
			return false;
		}
		AssetSourceStatus sourceStatus;
		if (!Detail::inspectAssetSource(m_root, guid, found->second, sourceStatus)
			|| !sourceStatus.hasRecord || !samePath(sourceStatus.sourcePath, source))
		{
			LOG_ERROR("[AssetRegistry] Reimport source record changed before commit.");
			return false;
		}
		if (!replace())
			return false;
		if (!Detail::recordAssetSource(m_root, guid, found->second, source, true))
		{
			if (!rollback())
				LOG_ERROR("[AssetRegistry] Reimport rollback failed after source-record update failure.");
			return false;
		}
		return true;
	}
}
