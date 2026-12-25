#pragma once

#include <filesystem>
#include "Assets\Material\MaterialTypes.h"

struct ImGuiPayload;

namespace Engine::Editor::AssetActions
{
	inline constexpr char ASSET_PATH_PAYLOAD_TYPE[] = "ENGINE_ASSET_PATH";
	/** @brief Draws an asset-path drag source for an existing Assets file. */
	void drawAssetDragSource(const std::filesystem::path& path, const char* label);
	/** @brief Accepts and validates an asset-path payload on the last ImGui item. */
	bool acceptAssetDrop(std::filesystem::path& path);
	/** @brief Decodes a payload inside an already-open ImGui drag target. */
	bool decodeAssetDropPayload(const ImGuiPayload* payload, std::filesystem::path& path);
	/** @brief Returns whether a texture path has an extension accepted by reimportTextureSource. */
	bool supportsTextureReimport(const std::filesystem::path& path);
	/** @brief Returns whether an audio path has an extension accepted by reimportAudioSource. */
	bool supportsAudioReimport(const std::filesystem::path& path);
	/** @brief Reimports a changed, source-linked texture after validating the staged file. */
	bool reimportTextureSource(const AssetGUID& guid);
	/** @brief Reimports a source-linked WAV. The editor reloads the cached clip after success. */
	bool reimportAudioSource(const AssetGUID& guid);
	/**
	 * @brief Draws an editor action for moving a registered asset.
	 * @param guid Asset to move; an invalid GUID disables the action.
	 * @thread_safety Call from the editor UI thread.
	 */
	void drawMoveButton(const AssetGUID& guid);
	/**
	 * @brief Allows an existing asset to be associated with an identical local source file.
	 * @param guid Managed asset identifier; invalid identifiers disable the action.
	 * @thread_safety Call from the editor UI thread.
	 */
	void drawLinkSourceButton(const AssetGUID& guid);
	/**
	 * @brief Displays missing-asset warnings and returns the current path for an inspector.
	 * @param guid Managed GUID, or an invalid GUID for a legacy path.
	 * @param fallback Path stored in the component.
	 * @return Current managed path, or fallback if unregistered.
	 * @thread_safety Call from the editor UI thread.
	 */
	std::filesystem::path displayPath(const AssetGUID& guid, const std::filesystem::path& fallback);
}
