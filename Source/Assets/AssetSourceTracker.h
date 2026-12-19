#pragma once

#include "Assets\Material\MaterialTypes.h"
#include <array>
#include <filesystem>

namespace Engine
{
	/** @brief Result of comparing a file with its recorded import digest. */
	enum class AssetSourceFileState { Unchanged, Changed, Missing };

	/** @brief Snapshot of the local source and managed file compared with their import digest. */
	struct AssetSourceStatus
	{
		bool hasRecord = false;
		std::filesystem::path sourcePath;
		AssetSourceFileState source = AssetSourceFileState::Missing;
		AssetSourceFileState destination = AssetSourceFileState::Missing;
		/** @brief True when the inspected destination has multiple filesystem hard links. */
		bool destinationHasOtherLinks = false;
	};
}

namespace Engine::Detail
{
	/**
	 * @brief Computes SHA-256 from the current position of an already locked file handle.
	 * @param file A readable Windows file handle held against writes and deletion.
	 * @param digest Receives the digest on success.
	 * @return True on success; errors are logged.
	 */
	bool digestLockedAssetFile(void* file, std::array<std::uint8_t, 32>& digest);

	/**
	 * @brief Records a local reimport source after verifying it matches the managed asset.
	 * @details Existing records are never overwritten. The source and destination are locked
	 * against writes and deletion while their contents are compared and the record is written.
	 * @param projectRoot Project root containing Assets and the local Config directory.
	 * @param guid Managed asset identifier.
	 * @param destination Existing managed asset path.
	 * @param source Source file path.
	 * @return True only when a new record was successfully written.
	 * @thread_safety Caller must hold the registry write lock. Records are never overwritten.
	 */
	bool recordAssetSource(const std::filesystem::path& projectRoot, const AssetGUID& guid,
		const std::filesystem::path& destination, const std::filesystem::path& source, bool replaceExisting = false);

	/**
	 * @brief Compares the recorded digest with the source and managed file without changing either.
	 * @param projectRoot Project root containing Assets and Config.
	 * @param guid Managed asset identifier.
	 * @param destination Project-relative managed asset path.
	 * @param status Receives the result, including whether a source record exists.
	 * @return True when the record and available files were checked; errors are logged.
	 * @thread_safety Caller must hold the registry write lock.
	 */
	bool inspectAssetSource(const std::filesystem::path& projectRoot, const AssetGUID& guid,
		const std::filesystem::path& destination, AssetSourceStatus& status);
}
