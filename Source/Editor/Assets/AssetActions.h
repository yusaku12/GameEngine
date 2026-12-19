#pragma once

#include <filesystem>
#include "Assets\Material\MaterialTypes.h"

namespace Engine::Editor::AssetActions
{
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
