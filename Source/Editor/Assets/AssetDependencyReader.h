#pragma once

#include "Editor\Assets\AssetDependencies.h"
#include <span>
#include <string_view>

namespace Engine
{
	struct TerrainMaterialSettings;
	struct TerrainVegetationSettings;
}

namespace Engine::Editor::Detail
{
	inline constexpr std::uintmax_t MAX_DOCUMENT_BYTES = 256u * 1024u * 1024u;

	/** @brief Validates and appends a supported serialized component reference. */
	bool appendSerializedDependency(std::string_view type, std::uint32_t version,
		std::span<const std::uint8_t> payload, const std::string& source, const std::string& object,
		const ObjectGUID& objectGuid, const std::filesystem::path& projectRoot, AssetRegistry& registry,
		std::vector<AssetDependency>& result);

	/** @brief Captures applied Terrain references without initiating GPU work or asset loading. */
	void captureTerrainDependencies(const std::string& source, const std::string& object,
		const ObjectGUID& objectGuid, const TerrainMaterialSettings& material,
		const TerrainVegetationSettings& vegetation, std::vector<AssetDependency>& result);

	/** @brief Reads Prefab references without creating scene objects. */
	bool readPrefabDependencies(const std::filesystem::path& file, const std::filesystem::path& projectRoot,
		AssetRegistry& registry, std::vector<AssetDependency>& result);
}
