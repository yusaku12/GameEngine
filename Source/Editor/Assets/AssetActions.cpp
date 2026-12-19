#include "Pch.h"
#include "Editor\Assets\AssetActions.h"
#include "Assets\AssetRegistry.h"
#include "Core\Logging\Logger.h"
#include "Core\System\Dialog.h"
#include "Core\System\GameSession.h"
#include "Core\Threading\MainThreadDispatcher.h"
#include <imgui.h>

namespace Engine::Editor::AssetActions
{
	namespace
	{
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
