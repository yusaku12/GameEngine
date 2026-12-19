#include "Pch.h"
#include "Assets\AssetSourceTracker.h"
#include "Core\Containers\String.h"
#include "Core\Logging\Logger.h"
#include "Generated\FlatBuffers\AssetSource_generated.h"
#include <bcrypt.h>

#pragma comment(lib, "bcrypt.lib")

namespace Engine::Detail
{
	namespace
	{
		struct FileCloser
		{
			void operator()(void* value) const noexcept { CloseHandle(value); }
		};
		using FileHandle = std::unique_ptr<void, FileCloser>;
		struct AlgorithmCloser
		{
			void operator()(void* value) const noexcept { BCryptCloseAlgorithmProvider(value, 0); }
		};
		using AlgorithmHandle = std::unique_ptr<void, AlgorithmCloser>;
		struct HashCloser
		{
			void operator()(void* value) const noexcept { BCryptDestroyHash(value); }
		};
		using HashHandle = std::unique_ptr<void, HashCloser>;

		FileHandle openReadLocked(const std::filesystem::path& path, DWORD* failure = nullptr)
		{
			HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
				OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
			if (handle == INVALID_HANDLE_VALUE)
			{
				const DWORD code = GetLastError();
				if (failure) *failure = code;
				if (!failure || (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND))
					LOG_ERROR("[AssetSource] Cannot open and lock '{}' (Windows error {}).",
						String::fromWide(path.c_str()).c_str(), code);
				return {};
			}
			FileHandle result(handle);
			FILE_ATTRIBUTE_TAG_INFO info{};
			if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &info, sizeof(info))
				|| (info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
			{
				LOG_ERROR("[AssetSource] Source or destination is not a regular non-link file.");
				return {};
			}
			return result;
		}

		class Sha256 final
		{
		public:
			bool initialize()
			{
				BCRYPT_ALG_HANDLE algorithm = nullptr;
				if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
				{
					LOG_ERROR("[AssetSource] Cannot initialize SHA-256.");
					return false;
				}
				m_algorithm.reset(algorithm);
				BCRYPT_HASH_HANDLE hash = nullptr;
				if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0)
				{
					LOG_ERROR("[AssetSource] Cannot create SHA-256 state.");
					return false;
				}
				m_hash.reset(hash);
				return true;
			}
			bool update(std::uint8_t* bytes, const DWORD size)
			{
				if (BCryptHashData(m_hash.get(), bytes, size, 0) >= 0) return true;
				LOG_ERROR("[AssetSource] SHA-256 update failed.");
				return false;
			}
			bool finish(std::array<std::uint8_t, 32>& digest)
			{
				if (BCryptFinishHash(m_hash.get(), digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0)
					return true;
				LOG_ERROR("[AssetSource] SHA-256 finalization failed.");
				return false;
			}
		private:
			AlgorithmHandle m_algorithm;
			HashHandle m_hash;
		};

		bool compareAndDigest(HANDLE source, HANDLE destination, std::array<std::uint8_t, 32>& digest)
		{
			Sha256 hash;
			if (!hash.initialize()) return false;
			std::array<std::uint8_t, 65536> sourceBytes{}, destinationBytes{};
			for (;;)
			{
				DWORD sourceCount = 0, destinationCount = 0;
				if (!ReadFile(source, sourceBytes.data(), static_cast<DWORD>(sourceBytes.size()), &sourceCount, nullptr)
					|| !ReadFile(destination, destinationBytes.data(), static_cast<DWORD>(destinationBytes.size()),
						&destinationCount, nullptr))
				{
					LOG_ERROR("[AssetSource] Cannot read file for comparison (Windows error {}).", GetLastError());
					return false;
				}
				if (sourceCount != destinationCount
					|| !std::equal(sourceBytes.begin(), sourceBytes.begin() + sourceCount, destinationBytes.begin()))
				{
					LOG_ERROR("[AssetSource] Source does not match the existing asset; no source was recorded.");
					return false;
				}
				if (sourceCount == 0) break;
				if (!hash.update(sourceBytes.data(), sourceCount)) return false;
			}
			return hash.finish(digest);
		}

		bool digestFile(HANDLE file, std::array<std::uint8_t, 32>& digest)
		{
			Sha256 hash;
			if (!hash.initialize()) return false;
			std::array<std::uint8_t, 65536> bytes{};
			for (;;)
			{
				DWORD count = 0;
				if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr))
				{
					LOG_ERROR("[AssetSource] Cannot read file for hashing (Windows error {}).", GetLastError());
					return false;
				}
				if (count == 0) break;
				if (!hash.update(bytes.data(), count)) return false;
			}
			return hash.finish(digest);
		}
	}

	bool digestLockedAssetFile(void* file, std::array<std::uint8_t, 32>& digest)
	{
		if (file == nullptr || file == INVALID_HANDLE_VALUE)
		{
			LOG_ERROR("[AssetSource] Cannot hash an invalid file handle.");
			return false;
		}
		return digestFile(file, digest);
	}

	bool recordAssetSource(const std::filesystem::path& projectRoot, const AssetGUID& guid,
		const std::filesystem::path& destination, const std::filesystem::path& source, const bool replaceExisting)
	{
		if (!guid.isValid() || destination.empty() || source.empty())
		{
			LOG_ERROR("[AssetSource] Invalid source registration request.");
			return false;
		}
		std::error_code error;
		const auto root = std::filesystem::canonical(projectRoot, error);
		if (error)
		{
			LOG_ERROR("[AssetSource] Cannot resolve project root: {}", error.message());
			return false;
		}
		const auto assets = std::filesystem::canonical(root / L"Assets", error);
		if (error)
		{
			LOG_ERROR("[AssetSource] Cannot resolve Assets: {}", error.message());
			return false;
		}
		const auto target = std::filesystem::canonical(destination.is_absolute() ? destination : root / destination, error);
		if (error)
		{
			LOG_ERROR("[AssetSource] Cannot resolve destination: {}", error.message());
			return false;
		}
		const auto relativeTarget = target.lexically_relative(assets);
		if (relativeTarget.empty() || *relativeTarget.begin() == L"..")
		{
			LOG_ERROR("[AssetSource] Destination is outside Assets.");
			return false;
		}
		const auto original = std::filesystem::canonical(source, error);
		if (error)
		{
			LOG_ERROR("[AssetSource] Cannot resolve source: {}", error.message());
			return false;
		}
		const auto originalHandle = openReadLocked(original);
		const auto targetHandle = openReadLocked(target);
		if (!originalHandle || !targetHandle) return false;
		BY_HANDLE_FILE_INFORMATION originalInfo{}, targetInfo{};
		if (!GetFileInformationByHandle(originalHandle.get(), &originalInfo)
			|| !GetFileInformationByHandle(targetHandle.get(), &targetInfo))
		{
			LOG_ERROR("[AssetSource] Cannot inspect file identity (Windows error {}).", GetLastError());
			return false;
		}
		if (originalInfo.dwVolumeSerialNumber == targetInfo.dwVolumeSerialNumber
			&& originalInfo.nFileIndexHigh == targetInfo.nFileIndexHigh
			&& originalInfo.nFileIndexLow == targetInfo.nFileIndexLow)
		{
			LOG_ERROR("[AssetSource] Source and destination refer to the same file.");
			return false;
		}
		std::array<std::uint8_t, 32> sourceDigest{};
		if (!compareAndDigest(originalHandle.get(), targetHandle.get(), sourceDigest))
			return false;

		const auto config = root / L"Config";
		std::filesystem::create_directories(config, error);
		if (error)
		{
			LOG_ERROR("[AssetSource] Cannot create local Config directory: {}", error.message());
			return false;
		}
		const auto canonicalConfig = std::filesystem::canonical(config, error);
		if (error || canonicalConfig != config)
		{
			LOG_ERROR("[AssetSource] Local Config directory is inaccessible or traverses a link.");
			return false;
		}
		const auto directory = config / L"AssetSources";
		std::filesystem::create_directories(directory, error);
		if (error)
		{
			LOG_ERROR("[AssetSource] Cannot create local source directory: {}", error.message());
			return false;
		}
		const auto canonicalDirectory = std::filesystem::canonical(directory, error);
		if (error || canonicalDirectory != directory)
		{
			LOG_ERROR("[AssetSource] Local source directory is inaccessible or traverses a link.");
			return false;
		}
		const auto sourceText = String::fromWide(original.c_str());
		if (sourceText.size() == 0 || sourceText.size() > 65535)
		{
			LOG_ERROR("[AssetSource] Cannot encode source path.");
			return false;
		}
		flatbuffers::FlatBufferBuilder builder;
		const auto record = Serialization::CreateAssetSourceFile(builder, 1, builder.CreateString(sourceText.view()),
			builder.CreateVector(sourceDigest.data(), sourceDigest.size()));
		Serialization::FinishAssetSourceFileBuffer(builder, record);
		const auto name = String::format("{:016x}{:016x}.assetsource", guid.high, guid.low).toWide();
		const auto path = directory / name;
		static std::atomic<std::uint64_t> sequence{ 0 };
		HANDLE raw = INVALID_HANDLE_VALUE;
		for (unsigned int attempt = 0; attempt < 100; ++attempt)
		{
			const auto temporary = directory / (L".source-" + std::to_wstring(GetCurrentProcessId())
				+ L"-" + std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed)) + L".tmp");
			raw = CreateFileW(temporary.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
				FILE_ATTRIBUTE_NORMAL, nullptr);
			if (raw != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS) break;
		}
		if (raw == INVALID_HANDLE_VALUE)
		{
			LOG_ERROR("[AssetSource] Cannot create local temporary record (Windows error {}).", GetLastError());
			return false;
		}
		FileHandle file(raw);
		const auto discard = [&]
			{
				FILE_DISPOSITION_INFO remove{};
				remove.DeleteFile = TRUE;
				if (!SetFileInformationByHandle(raw, FileDispositionInfo, &remove, sizeof(remove)))
					LOG_ERROR("[AssetSource] Temporary record could not be removed (Windows error {}).", GetLastError());
			};
		DWORD written = 0;
		const auto size = static_cast<DWORD>(builder.GetSize());
		if (!WriteFile(raw, builder.GetBufferPointer(), size, &written, nullptr)
			|| written != size || !FlushFileBuffers(raw))
		{
			const DWORD code = GetLastError();
			discard();
			LOG_ERROR("[AssetSource] Cannot write local source record (Windows error {}).", code);
			return false;
		}
		const auto& destinationName = path.native();
		const auto nameBytes = destinationName.size() * sizeof(wchar_t);
		const auto bytes = offsetof(FILE_RENAME_INFO, FileName) + nameBytes;
		std::vector<std::max_align_t> storage((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
		auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
		rename->ReplaceIfExists = replaceExisting ? TRUE : FALSE;
		rename->RootDirectory = nullptr;
		rename->FileNameLength = static_cast<DWORD>(nameBytes);
		std::memcpy(rename->FileName, destinationName.data(), nameBytes);
		if (!SetFileInformationByHandle(raw, FileRenameInfo, rename, static_cast<DWORD>(bytes)))
		{
			const DWORD code = GetLastError();
			discard();
			LOG_ERROR("[AssetSource] Cannot publish local source record (Windows error {}).", code);
			return false;
		}
		return true;
	}

	bool inspectAssetSource(const std::filesystem::path& projectRoot, const AssetGUID& guid,
		const std::filesystem::path& destination, AssetSourceStatus& status)
	{
		status = {};
		if (!guid.isValid() || destination.empty() || destination.is_absolute())
		{
			LOG_ERROR("[AssetSource] Invalid source inspection request.");
			return false;
		}
		std::error_code error;
		const auto root = std::filesystem::canonical(projectRoot, error);
		if (error)
		{
			LOG_ERROR("[AssetSource] Cannot resolve project root: {}", error.message());
			return false;
		}
		const auto assets = std::filesystem::canonical(root / L"Assets", error);
		if (error)
		{
			LOG_ERROR("[AssetSource] Cannot resolve Assets directory: {}", error.message());
			return false;
		}
		const auto target = root / destination;
		const auto parent = std::filesystem::weakly_canonical(target.parent_path(), error);
		if (error)
		{
			LOG_ERROR("[AssetSource] Cannot resolve destination directory: {}", error.message());
			return false;
		}
		const auto relativeParent = parent.lexically_relative(assets);
		if (relativeParent.empty() || *relativeParent.begin() == L"..")
		{
			LOG_ERROR("[AssetSource] Destination is outside Assets.");
			return false;
		}
		const auto config = root / L"Config";
		const auto directory = config / L"AssetSources";
		for (const auto& part : { config, directory })
		{
			const DWORD attributes = GetFileAttributesW(part.c_str());
			if (attributes == INVALID_FILE_ATTRIBUTES)
			{
				const DWORD code = GetLastError();
				if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
				LOG_ERROR("[AssetSource] Cannot inspect local source directory (Windows error {}).", code);
				return false;
			}
			if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
			{
				LOG_ERROR("[AssetSource] Local source directory is not a regular directory.");
				return false;
			}
			const auto resolved = std::filesystem::canonical(part, error);
			if (error || resolved != part)
			{
				LOG_ERROR("[AssetSource] Local source directory is inaccessible or traverses a link.");
				return false;
			}
		}
		const auto name = String::format("{:016x}{:016x}.assetsource", guid.high, guid.low).toWide();
		const auto recordPath = directory / name;
		const DWORD recordAttributes = GetFileAttributesW(recordPath.c_str());
		if (recordAttributes == INVALID_FILE_ATTRIBUTES)
		{
			const DWORD code = GetLastError();
			if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
			LOG_ERROR("[AssetSource] Cannot inspect local source record (Windows error {}).", code);
			return false;
		}
		const auto record = openReadLocked(recordPath);
		if (!record) return false;
		LARGE_INTEGER size{};
		if (!GetFileSizeEx(record.get(), &size) || size.QuadPart < 8 || size.QuadPart > 128 * 1024)
		{
			LOG_ERROR("[AssetSource] Local source record has an invalid size.");
			return false;
		}
		std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
		DWORD count = 0;
		if (!ReadFile(record.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr)
			|| count != bytes.size() || !Serialization::AssetSourceFileBufferHasIdentifier(bytes.data()))
		{
			LOG_ERROR("[AssetSource] Cannot read local source record or its identifier is invalid.");
			return false;
		}
		flatbuffers::Verifier verifier(bytes.data(), bytes.size());
		if (!Serialization::VerifyAssetSourceFileBuffer(verifier))
		{
			LOG_ERROR("[AssetSource] Local source record is invalid.");
			return false;
		}
		const auto* saved = Serialization::GetAssetSourceFile(bytes.data());
		if (saved->version() != 1 || !saved->source() || !saved->digest() || saved->digest()->size() != 32)
		{
			LOG_ERROR("[AssetSource] Local source record version or digest is invalid.");
			return false;
		}
		const auto text = saved->source()->string_view();
		if (text.empty() || text.size() > 65535 || text.find('\0') != std::string_view::npos)
		{
			LOG_ERROR("[AssetSource] Local source record path is invalid.");
			return false;
		}
		const auto decoded = String(text).toWide();
		const std::filesystem::path source(decoded);
		if (decoded.empty() || !source.is_absolute())
		{
			LOG_ERROR("[AssetSource] Local source record path cannot be decoded.");
			return false;
		}
		DWORD sourceError = 0, targetError = 0;
		const auto sourceFile = openReadLocked(source, &sourceError);
		const auto targetFile = openReadLocked(target, &targetError);
		const auto missing = [](const DWORD code)
			{ return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND; };
		if ((!sourceFile && !missing(sourceError)) || (!targetFile && !missing(targetError)))
			return false;
		BY_HANDLE_FILE_INFORMATION targetInfo{};
		if (targetFile && !GetFileInformationByHandle(targetFile.get(), &targetInfo))
		{
			LOG_ERROR("[AssetSource] Cannot inspect destination identity (Windows error {}).", GetLastError());
			return false;
		}
		if (sourceFile && targetFile)
		{
			BY_HANDLE_FILE_INFORMATION sourceInfo{};
			if (!GetFileInformationByHandle(sourceFile.get(), &sourceInfo))
			{
				LOG_ERROR("[AssetSource] Cannot inspect file identity (Windows error {}).", GetLastError());
				return false;
			}
			if (sourceInfo.dwVolumeSerialNumber == targetInfo.dwVolumeSerialNumber
				&& sourceInfo.nFileIndexHigh == targetInfo.nFileIndexHigh
				&& sourceInfo.nFileIndexLow == targetInfo.nFileIndexLow)
			{
				LOG_ERROR("[AssetSource] Source and destination refer to the same file.");
				return false;
			}
		}
		AssetSourceStatus checked;
		checked.hasRecord = true;
		checked.sourcePath = source;
		checked.destinationHasOtherLinks = targetFile && targetInfo.nNumberOfLinks > 1;
		const auto compare = [&](HANDLE file, AssetSourceFileState& state)
			{
				std::array<std::uint8_t, 32> digest{};
				if (!digestFile(file, digest)) return false;
				state = std::equal(digest.begin(), digest.end(), saved->digest()->begin())
					? AssetSourceFileState::Unchanged : AssetSourceFileState::Changed;
				return true;
			};
		if ((sourceFile && !compare(sourceFile.get(), checked.source))
			|| (targetFile && !compare(targetFile.get(), checked.destination)))
			return false;
		status = checked;
		return true;
	}
}
