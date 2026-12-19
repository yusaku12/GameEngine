#include "Pch.h"
#include "Editor\Assets\AssetActions.h"
#include "Assets\AssetRegistry.h"
#include "Core\Containers\String.h"
#include "Core\Logging\Logger.h"
#include "Core\System\Dialog.h"
#include "Core\System\GameSession.h"
#include "Core\Threading\MainThreadDispatcher.h"
#include "Graphics\Texture\Texture.h"
#include <imgui.h>

namespace Engine::Editor::AssetActions
{
	namespace
	{
		struct WinHandleDeleter
		{
			void operator()(void* value) const noexcept
			{
				if (value != nullptr && value != INVALID_HANDLE_VALUE)
					CloseHandle(value);
			}
		};
		using WinHandle = std::unique_ptr<void, WinHandleDeleter>;

		struct SourceCheckView
		{
			AssetGUID guid;
			AssetSourceStatus status;
			bool succeeded = false;
		};

		SourceCheckView sourceCheck;

		const char* stateText(const AssetSourceFileState state)
		{
			switch (state)
			{
			case AssetSourceFileState::Unchanged: return "unchanged";
			case AssetSourceFileState::Changed: return "changed";
			case AssetSourceFileState::Missing: return "missing";
			}
			return "invalid";
		}

		bool isTextureExtension(const std::filesystem::path& path)
		{
			std::wstring extension = path.extension().wstring();
			std::transform(extension.begin(), extension.end(), extension.begin(),
				[](const wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
			static constexpr std::array<std::wstring_view, 11> supported{
				L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".tif", L".tiff",
				L".ico", L".wdp", L".jxr", L".dds"
			};
			return std::find(supported.begin(), supported.end(), extension) != supported.end();
		}

		std::filesystem::path temporarySibling(const std::filesystem::path& destination,
			const wchar_t* suffix)
		{
			static std::atomic<std::uint64_t> sequence{ 0 };
			return destination.parent_path()
				/ (destination.filename().wstring() + suffix + std::to_wstring(GetCurrentProcessId())
					+ L"-" + std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed)));
		}

		void removeTemporaryFile(const std::filesystem::path& path)
		{
			std::error_code error;
			if (std::filesystem::exists(path, error) && !error && !std::filesystem::remove(path, error))
				LOG_ERROR("[AssetImport] Cannot remove temporary file '{}': {}",
					String::fromWide(path.c_str()).c_str(), error.message());
			else if (error)
				LOG_ERROR("[AssetImport] Cannot inspect temporary file '{}': {}",
					String::fromWide(path.c_str()).c_str(), error.message());
		}

		struct TemporaryFileCleanup
		{
			std::filesystem::path path;
			bool preserve = false;

			~TemporaryFileCleanup()
			{
				if (!preserve)
					removeTemporaryFile(path);
			}
		};
	}

	void drawAssetDragSource(const std::filesystem::path& path, const char* label)
	{
		if (!ImGui::BeginDragDropSource())
			return;
		const String encoded = String::fromWide(path.c_str());
		const std::string payload(encoded.c_str(), encoded.size());
		if (payload.empty() || payload.size() >= 65536)
			LOG_ERROR("[AssetBrowser] Cannot create drag payload for the selected asset path.");
		else
		{
			ImGui::SetDragDropPayload(ASSET_PATH_PAYLOAD_TYPE, payload.c_str(), payload.size() + 1);
			ImGui::TextUnformatted(label != nullptr ? label : payload.c_str());
		}
		ImGui::EndDragDropSource();
	}

	bool acceptAssetDrop(std::filesystem::path& path)
	{
		if (!ImGui::BeginDragDropTarget())
			return false;
		const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(ASSET_PATH_PAYLOAD_TYPE);
		const bool accepted = decodeAssetDropPayload(payload, path);
		ImGui::EndDragDropTarget();
		return accepted;
	}

	bool decodeAssetDropPayload(const ImGuiPayload* payload, std::filesystem::path& path)
	{
		path.clear();
		bool accepted = false;
		if (payload != nullptr)
		{
			if (payload->Data == nullptr || payload->DataSize < 2 || payload->DataSize > 65536
				|| static_cast<const char*>(payload->Data)[payload->DataSize - 1] != '\0'
				|| std::memchr(payload->Data, '\0', payload->DataSize - 1) != nullptr)
				LOG_ERROR("[AssetBrowser] Rejected an invalid asset drag payload.");
			else
			{
				const std::string_view text(static_cast<const char*>(payload->Data), payload->DataSize - 1);
				const std::filesystem::path candidate(String(text).toWide());
				const std::filesystem::path normalized = candidate.lexically_normal();
				std::error_code error;
				const auto assetsRoot = std::filesystem::canonical(L"Assets", error);
				if (!error)
				{
					const auto resolved = std::filesystem::canonical(candidate, error);
					if (!error)
					{
						const auto relative = resolved.lexically_relative(assetsRoot);
						if (relative.empty() || *relative.begin() == L"..")
							error = std::make_error_code(std::errc::permission_denied);
					}
				}
				if (candidate.is_absolute() || candidate.empty() || candidate.has_root_name()
					|| normalized.begin() == normalized.end() || *normalized.begin() != L"Assets"
					|| std::any_of(candidate.begin(), candidate.end(),
						[](const auto& part) { return part == L".." || part == L"."; })
					|| error || !std::filesystem::is_regular_file(candidate, error) || error)
					LOG_ERROR("[AssetBrowser] Rejected a dropped path outside the existing Assets files.");
				else
				{
					path = normalized;
					accepted = true;
				}
			}
		}
		return accepted;
	}

	bool reimportTextureSource(const AssetGUID& guid)
	{
		if (!guid.isValid())
		{
			LOG_ERROR("[AssetImport] Cannot reimport a texture with an invalid asset ID.");
			return false;
		}

		AssetRegistry& registry = AssetRegistry::instance();
		AssetSourceStatus sourceStatus;
		std::filesystem::path destination;
		if (!registry.find(guid, destination) || !registry.inspectSource(guid, sourceStatus)
			|| !sourceStatus.hasRecord || sourceStatus.sourcePath.empty())
		{
			LOG_ERROR("[AssetImport] A registered local source is required for texture reimport.");
			return false;
		}
		if (!isTextureExtension(destination) || !isTextureExtension(sourceStatus.sourcePath)
			|| _wcsicmp(destination.extension().c_str(), sourceStatus.sourcePath.extension().c_str()) != 0)
		{
			LOG_ERROR("[AssetImport] Reimport is limited to matching supported image file extensions.");
			return false;
		}

		std::error_code error;
		const auto canonicalSource = std::filesystem::canonical(sourceStatus.sourcePath, error);
		if (error)
		{
			LOG_ERROR("[AssetImport] Cannot resolve the linked texture source: {}", error.message());
			return false;
		}
		const auto canonicalDestination = std::filesystem::weakly_canonical(destination, error);
		if (error || canonicalDestination.empty())
		{
			LOG_ERROR("[AssetImport] Cannot resolve the managed texture destination: {}", error.message());
			return false;
		}
		const auto canonicalAssets = std::filesystem::canonical(L"Assets", error);
		if (error)
		{
			LOG_ERROR("[AssetImport] Cannot resolve the Assets root: {}", error.message());
			return false;
		}
		const auto relativeDestination = canonicalDestination.lexically_relative(canonicalAssets);
		if (relativeDestination.empty() || *relativeDestination.begin() == L"..")
		{
			LOG_ERROR("[AssetImport] Reimport destination resolves outside Assets.");
			return false;
		}

		WinHandle sourceHandle(CreateFileW(canonicalSource.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
		if (sourceHandle.get() == INVALID_HANDLE_VALUE)
		{
			LOG_ERROR("[AssetImport] Cannot lock the source texture (Windows error {}).", GetLastError());
			return false;
		}
		FILE_ATTRIBUTE_TAG_INFO sourceInfo{};
		if (!GetFileInformationByHandleEx(sourceHandle.get(), FileAttributeTagInfo, &sourceInfo, sizeof(sourceInfo))
			|| (sourceInfo.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
		{
			LOG_ERROR("[AssetImport] The linked source is not a regular non-link file.");
			return false;
		}

		const std::filesystem::path staged = temporarySibling(canonicalDestination, L".reimport-");
		const std::filesystem::path backup = temporarySibling(canonicalDestination, L".backup-");
		TemporaryFileCleanup stagedCleanup{ staged };
		TemporaryFileCleanup backupCleanup{ backup };
		if (!CopyFileW(canonicalSource.c_str(), staged.c_str(), TRUE))
		{
			const DWORD code = GetLastError();
			LOG_ERROR("[AssetImport] Cannot stage the source texture (Windows error {}).", code);
			return false;
		}
		if (!Texture::validateFile(staged))
		{
			LOG_ERROR("[AssetImport] Reimport source is not a valid supported texture.");
			return false;
		}

		bool destinationExists = false;
		HANDLE destinationHandle = CreateFileW(canonicalDestination.c_str(), FILE_READ_ATTRIBUTES,
			FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
			FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
		if (destinationHandle != INVALID_HANDLE_VALUE)
		{
			destinationExists = true;
			BY_HANDLE_FILE_INFORMATION destinationInfo{};
			FILE_ATTRIBUTE_TAG_INFO destinationAttributes{};
			const bool inspected = GetFileInformationByHandle(destinationHandle, &destinationInfo)
				&& GetFileInformationByHandleEx(destinationHandle, FileAttributeTagInfo,
					&destinationAttributes, sizeof(destinationAttributes));
			if (!inspected
				|| (destinationAttributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0
				|| destinationInfo.nNumberOfLinks != 1)
			{
				CloseHandle(destinationHandle);
				LOG_ERROR("[AssetImport] Reimport refused: destination is not an exclusive regular file.");
				return false;
			}
			CloseHandle(destinationHandle);
		}
		else if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND)
		{
			const DWORD code = GetLastError();
			LOG_ERROR("[AssetImport] Cannot inspect the managed texture destination (Windows error {}).", code);
			return false;
		}

		bool replaced = false;
		if (destinationExists)
			replaced = ReplaceFileW(canonicalDestination.c_str(), staged.c_str(), backup.c_str(),
				REPLACEFILE_WRITE_THROUGH, nullptr, nullptr) != FALSE;
		else
			replaced = MoveFileExW(staged.c_str(), canonicalDestination.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE;
		if (!replaced)
		{
			const DWORD code = GetLastError();
			LOG_ERROR("[AssetImport] Cannot atomically replace the managed texture (Windows error {}).", code);
			return false;
		}

		if (!registry.updateSource(guid, canonicalSource))
		{
			bool restored = false;
			if (destinationExists)
				restored = MoveFileExW(backup.c_str(), canonicalDestination.c_str(),
					MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
			else
				restored = DeleteFileW(canonicalDestination.c_str()) != FALSE;
			if (!restored)
			{
				backupCleanup.preserve = true;
				LOG_ERROR("[AssetImport] Source record update failed and the prior texture could not be restored; inspect the asset and backup '{}'.",
					String::fromWide(backup.c_str()).c_str());
			}
			return false;
		}

		LOG_INFO("[AssetImport] Texture reimported with default runtime settings. Restart the application to refresh loaded textures.");
		return true;
	}

	std::filesystem::path displayPath(const AssetGUID& guid, const std::filesystem::path& fallback)
	{
		std::filesystem::path path = fallback;
		if (guid.isValid() && !AssetRegistry::instance().find(guid, path))
		{
			ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "Asset ID is missing from the registry.");
			return fallback;
		}
		std::error_code error;
		if (!path.empty() && !std::filesystem::is_regular_file(path, error))
			ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "Asset file is missing or unreadable.");
		return path;
	}

	void drawMoveButton(const AssetGUID& guid)
	{
		ImGui::BeginDisabled(!guid.isValid() || GameSession::instance().isPlaying());
		if (ImGui::Button("Move / Rename..."))
		{
			const HWND owner = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
			MainThreadDispatcher::instance().post([guid, owner]
				{
					if (GameSession::instance().isPlaying())
					{
						LOG_ERROR("[AssetRegistry] Cannot move an asset while playing.");
						return;
					}
					std::filesystem::path source;
					if (!AssetRegistry::instance().resolve(guid, source)) return;
					std::filesystem::path destination;
					const auto result = Dialog::saveFile(destination, L"Move or Rename Asset", source,
						{}, {}, owner);
					if (result == DialogResult::Cancel) return;
					if (result != DialogResult::Ok)
					{
						LOG_ERROR("[AssetRegistry] Asset destination selection failed.");
						return;
					}
					if (!AssetRegistry::instance().move(guid, destination))
						LOG_ERROR("[AssetRegistry] Asset move failed; see the preceding error.");
				});
		}
		ImGui::EndDisabled();
	}

	void drawLinkSourceButton(const AssetGUID& guid)
	{
		ImGui::BeginDisabled(!guid.isValid() || GameSession::instance().isPlaying());
		if (ImGui::Button("Link matching source..."))
		{
			const HWND owner = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
			MainThreadDispatcher::instance().post([guid, owner]
				{
					if (GameSession::instance().isPlaying())
					{
						LOG_ERROR("[AssetSource] Cannot link a source while playing.");
						return;
					}
					std::vector<std::filesystem::path> paths;
					const auto result = Dialog::openFile(paths, L"Select an identical source file", {}, {}, false, owner);
					if (result == DialogResult::Cancel) return;
					if (result != DialogResult::Ok || paths.size() != 1)
					{
						LOG_ERROR("[AssetSource] Source selection failed.");
						return;
					}
					if (AssetRegistry::instance().recordSource(guid, paths.front()))
					{
						if (sourceCheck.guid == guid) sourceCheck.guid = {};
						LOG_INFO("[AssetSource] Local source recorded.");
					}
					else
						LOG_ERROR("[AssetSource] Source was not recorded; see the preceding error.");
				});
		}
		ImGui::EndDisabled();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("Requires an identical file and no existing source record. Reimport is not yet available.");
		ImGui::BeginDisabled(!guid.isValid() || GameSession::instance().isPlaying());
		if (ImGui::Button("Check source changes"))
		{
			MainThreadDispatcher::instance().post([guid]
				{
					sourceCheck.guid = guid;
					if (GameSession::instance().isPlaying())
					{
						sourceCheck.succeeded = false;
						LOG_ERROR("[AssetSource] Cannot inspect a source while playing.");
						return;
					}
					sourceCheck.succeeded = AssetRegistry::instance().inspectSource(guid, sourceCheck.status);
				});
		}
		ImGui::EndDisabled();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("Hashes both files on the main thread. Large files can pause the editor; results are a snapshot.");
		if (guid.isValid() && sourceCheck.guid == guid)
		{
			if (!sourceCheck.succeeded)
				ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "Source check failed; see log.");
			else if (!sourceCheck.status.hasRecord)
				ImGui::TextDisabled("No local source record.");
			else
			{
				ImGui::Text("Last check - source: %s; asset: %s", stateText(sourceCheck.status.source),
					stateText(sourceCheck.status.destination));
				if (sourceCheck.status.destinationHasOtherLinks)
					ImGui::TextColored(ImVec4(1, 0.7f, 0.3f, 1),
						"Asset has other hard links; replacing it may leave those links unchanged.");
			}
		}
	}
}
