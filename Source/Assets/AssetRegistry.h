#pragma once

#include <filesystem>
#include <atomic>
#include <functional>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>
#include "Assets\AssetSourceTracker.h"
#include "Assets\Material\MaterialTypes.h"

namespace Engine
{
	/**
	 * @brief Persistent mapping from asset GUIDs to project-relative paths.
	 * @details The registry is stored under Assets and must accompany the referenced files.
	 * @thread_safety Thread-safe within one process. Concurrent registry writes are serialized across processes.
	 */
	class AssetRegistry final
	{
	public:
		/** @brief Creates a registry rooted at the given project directory. */
		explicit AssetRegistry(std::filesystem::path projectRoot);
		/** @brief Returns the registry rooted at the process working directory. */
		static AssetRegistry& instance();
		/**
		 * @brief Registers an existing file inside Assets, or returns its existing GUID.
		 * @param path Path to the file, resolved relative to the process working directory.
		 * @return Stable GUID on success, otherwise an invalid GUID with an error logged.
		 */
		AssetGUID registerPath(const std::filesystem::path& path);
		/**
		 * @brief Registers an existing asset using its persistent GUID.
		 * @details An existing path or GUID must already map to the same pair; conflicts are rejected.
		 * @param path Existing file inside Assets.
		 * @param guid Valid GUID already belonging to the asset.
		 * @return True on success, otherwise false with an error logged.
		 */
		bool registerExistingGuid(const std::filesystem::path& path, const AssetGUID& guid);
		/**
		 * @brief Registers several existing GUID/path pairs in one registry update.
		 * @details All files must be regular, non-link files inside Assets. Files are held
		 * against writes and deletion until the registry update completes. Conflicts reject
		 * the entire batch; already registered identical pairs are accepted.
		 * @param entries GUID/path pairs; paths are resolved relative to the process working directory.
		 * @return True when all pairs are registered, otherwise false with an error logged.
		 */
		bool registerExistingGuids(std::span<const std::pair<AssetGUID, std::filesystem::path>> entries);
		/**
		 * @brief Looks up a registered GUID without testing whether the file still exists.
		 * @param guid Persistent asset GUID.
		 * @param path Receives a project-relative path on success.
		 * @return True when the GUID is registered. Failures are logged.
		 */
		bool resolve(const AssetGUID& guid, std::filesystem::path& path);
		/**
		 * @brief Validates and loads the registry if present.
		 * @return True when the registry is valid or not yet created; errors are logged.
		 */
		bool validate();
		/**
		 * @brief Looks up a GUID without logging when it is absent.
		 * @details Registry I/O and data errors are still logged. Callers must surface a missing GUID.
		 */
		bool find(const AssetGUID& guid, std::filesystem::path& path);
		/**
		 * @brief Copies the currently registered GUID/path pairs without registering new files.
		 * @param entries Receives the complete registry snapshot on success.
		 * @return True when the registry could be loaded; failures are logged.
		 */
		bool snapshot(std::vector<std::pair<AssetGUID, std::filesystem::path>>& entries);
		/**
		 * @brief Moves a registered file inside Assets without overwriting an existing file.
		 * @details Ordinary moves require hard-link support on the same volume. The registry
		 * is replaced before the original link is removed. If registration fails, the new link
		 * is removed only after verifying that it and the source still identify the same file.
		 * Interrupted moves or cleanup failures can leave an additional link.
		 * A case-only rename requires both spellings to resolve to the same file.
		 * @param guid GUID of the file to move.
		 * @param destination New file path, resolved relative to the process working directory.
		 * @return True when the registry refers to the new file.
		 */
		bool move(const AssetGUID& guid, const std::filesystem::path& destination);
		/**
		 * @brief Relinks a GUID to an explicitly selected existing file inside Assets.
		 * @details The old file is not moved or deleted. Existing GUID/path conflicts are rejected.
		 * @param guid Persistent asset identifier whose path is being repaired.
		 * @param path Existing replacement file inside Assets.
		 * @return True when the registry now maps the GUID to the replacement.
		 */
		bool relink(const AssetGUID& guid, const std::filesystem::path& path);
		/**
		 * @brief Commits a validated reimport while holding the registry write lock.
		 * @details The replacement callback runs only if the GUID still maps to expectedPath.
		 * If updating the local source record fails, rollback is called before releasing the lock.
		 * Callbacks must not call back into this registry.
		 * @param guid Managed asset identifier.
		 * @param expectedPath Absolute current destination path.
		 * @param source Canonical linked source path.
		 * @param replace Atomically replaces the destination and retains a backup for rollback.
		 * @param rollback Restores the prior destination after a failed source-record update.
		 * @return True when both the file and source record were committed.
		 */
		bool commitReimport(const AssetGUID& guid, const std::filesystem::path& expectedPath,
			const std::filesystem::path& source, const std::function<bool()>& replace,
			const std::function<bool()>& rollback);
		/**
		 * @brief Records an identical source file for a managed asset in local configuration.
		 * @details The registry is reloaded and locked against concurrent managed moves.
		 * Existing source records are not overwritten.
		 * @param guid Managed asset identifier.
		 * @param source Source file path.
		 * @return True when the local record was created; failures are logged.
		 */
		bool recordSource(const AssetGUID& guid, const std::filesystem::path& source);
		/**
		 * @brief Updates an existing local source record after its source and asset match.
		 * @details Intended for validated editor reimports; the source record is replaced atomically.
		 * @param guid Managed asset identifier.
		 * @param source Source file path.
		 * @return True when the matching source record was updated.
		 */
		bool updateSource(const AssetGUID& guid, const std::filesystem::path& source);
		/**
		 * @brief Checks whether the local source or managed file changed since source registration.
		 * @param guid Managed asset identifier.
		 * @param status Receives the comparison result.
		 * @return True when inspection succeeded; errors are logged.
		 * @thread_safety Thread-safe. Files are read-locked while their digests are computed.
		 */
		bool inspectSource(const AssetGUID& guid, AssetSourceStatus& status);
		/** @brief Returns a revision that changes when this process updates the registry. */
		std::uint64_t revision() const noexcept { return m_revision.load(std::memory_order_acquire); }

	private:
		AssetGUID registerPathImpl(const std::filesystem::path& path, const AssetGUID& existingGuid);
		bool writeSourceRecord(const AssetGUID& guid, const std::filesystem::path& source, bool replaceExisting);
		bool load();
		bool readRegistry();
		bool save(const std::unordered_map<AssetGUID, std::filesystem::path, ObjectGUIDHash>& entries) const;
		std::filesystem::path m_root;
		std::mutex m_mutex;
		bool m_loaded = false;
		bool m_seenRegistry = false;
		bool m_loadFailed = false;
		std::atomic<std::uint64_t> m_revision{ 0 };
		std::unordered_map<AssetGUID, std::filesystem::path, ObjectGUIDHash> m_entries;
	};
}
