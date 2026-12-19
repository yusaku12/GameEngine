#pragma once

#include <filesystem>
#include "Assets\Material\MaterialTypes.h"

namespace Engine
{
	/** @brief Imports supported serialized model and material assets into the project. */
	class ManagedAssetImport final
	{
	public:
		/**
		 * @brief Imports a material and supported texture dependencies.
		 * @details Project-local materials may reference textures already registered with matching
		 * paths. External standard materials with GUID-bearing texture paths are copied as a bundle.
		 * A completed interrupted bundle can be recovered by importing the same unchanged source.
		 * Terrain and shader dependencies are not supported by material bundle import.
		 * Unsupported external terrain texture references are rejected before cache registration.
		 * External sources are held against writes and deletion while importing.
		 * Incomplete staging directories are retained for inspection.
		 * @param source Source .mat or .material file.
		 * @param path Receives the project-relative path on success.
		 * @return The material's persistent GUID, or an invalid GUID on failure.
		 * @thread_safety Call from the editor thread; concurrent asset edits are unsupported.
		 */
		static AssetGUID material(const std::filesystem::path& source, std::filesystem::path& path);

		/**
		 * @brief Imports a serialized model with supported project-local dependencies.
		 * @details Scans project materials and models for embedded GUID conflicts.
		 * Project-local embedded materials may reference registered textures with matching paths.
		 * Project-local models may reference registered materials with matching paths; any embedded
		 * copy must match the referenced material.
		 * External models can import standard material dependencies and GUID-bearing textures together.
		 * All dependency GUIDs must be unused. A prepared interrupted bundle can be recovered
		 * by importing the same unchanged source; older markers and incomplete staging require
		 * manual inspection. Pending bundles remain excluded from distribution.
		 * Embedded skeletons and clips without stored animation GUIDs or external clip paths are validated.
		 * Unsupported external terrain texture references are rejected before cache registration.
		 * External sources are held against writes and deletion while importing.
		 * Failed copies may be retained. Managed Model Renderer references can resolve this ID.
		 * @param source Source .model or .mdl file.
		 * @param path Receives the project-relative path on success.
		 * @return The registry GUID, or an invalid GUID on failure.
		 * @thread_safety Call from the editor thread; concurrent asset edits are unsupported.
		 */
		static AssetGUID model(const std::filesystem::path& source, std::filesystem::path& path);
	};
}
