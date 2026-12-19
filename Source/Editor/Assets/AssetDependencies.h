#pragma once

#include <filesystem>
#include <string>
#include <vector>
#include "Assets\Material\MaterialTypes.h"

namespace Engine
{
	class AssetRegistry;
	class Scene;

	namespace Editor
	{
		/** @brief Result of checking a reference; Unresolved denotes a GUID that cannot be verified from a path. */
		enum class AssetDependencyStatus { Available, MissingGuid, MissingFile, Unresolved };

		/** @brief A known asset reference in a scene, prefab, model, or material. */
		struct AssetDependency
		{
			std::string scene;
			std::string object;
			ObjectGUID objectGuid;
			std::string component;
			std::filesystem::path path;
			AssetGUID guid;
			AssetDependencyStatus status = AssetDependencyStatus::Available;
		};

		/**
		 * @brief Captures supported UI, audio, model, material, State Machine and Terrain references.
		 * @param scene Scene to inspect.
		 * @param result Destination for captured references.
		 * @thread_safety Call at a frame barrier when the scene is not being modified.
		 */
		void captureSceneDependencies(const Scene& scene, std::vector<AssetDependency>& result);

		/** @brief A file or directory that could not be completely analyzed. */
		struct AssetDependencyIssue
		{
			std::filesystem::path path;
			std::string message;
		};

		/** @brief Snapshot of checked references and files that could not be analyzed. */
		struct AssetDependencySnapshot
		{
			std::vector<AssetDependency> entries;
			std::vector<AssetDependencyIssue> issues;
		};

		/**
		 * @brief Resolves captured references and scans known saved Scene/Prefab and Model/Material paths.
		 * @details Uses a fresh registry snapshot and performs no access to live scenes or audio.
		 * Model and Material checks inspect references, not the complete validity of their contents.
		 * An optional Assets\DynamicAssets.txt lists dynamic paths to check; unlisted paths are not discovered.
		 * @param projectRoot Project root containing Assets.
		 * @param openScenePath Saved scene to exclude, or empty.
		 * @param captured References captured at a frame barrier.
		 * @return Checked references and scan errors.
		 * @thread_safety Thread-safe for independent inputs; files may change during scanning.
		 */
		AssetDependencySnapshot scanAssetDependencies(const std::filesystem::path& projectRoot,
			const std::filesystem::path& openScenePath, std::vector<AssetDependency> captured);

		/** @brief Conservative inventory of existing files under Assets. */
		struct AssetDistributionInventory
		{
			std::vector<std::filesystem::path> candidates;
			std::vector<std::filesystem::path> temporary;
			std::vector<AssetDependencyIssue> issues;
		};

		/**
		 * @brief Lists Assets files, separates known engine temporary files, and checks known references.
		 * @details Includes unused files and does not guarantee a complete distribution. Executables,
		 * DLLs, external paths, unlisted dynamic references and other dependency types are not covered.
		 * Paths in the lists are relative to projectRoot. Reparse points and scan errors are reported.
		 * @param projectRoot Project root containing Assets.
		 * @return Inventory and issues; an empty issues list does not certify completeness.
		 * @thread_safety Call when project files are not being modified.
		 */
		AssetDistributionInventory collectAssetDistributionInventory(const std::filesystem::path& projectRoot);
	}
}
