#pragma once

#include <array>
#include <string>
#include <string_view>
#include "Assets\Material\MaterialAsset.h"
#include "Core\Serialization\AssetReferencePaths.h"

namespace Engine::Serialization
{
	inline constexpr std::array MATERIAL_TEXTURE_PATH_MEMBERS = {
		&Engine::MaterialTextureReferences::baseColorPath,
		&Engine::MaterialTextureReferences::normalPath,
		&Engine::MaterialTextureReferences::metallicRoughnessPath,
		&Engine::MaterialTextureReferences::ambientOcclusionPath,
		&Engine::MaterialTextureReferences::emissivePath,
	};

	/**
	 * @brief Encodes material texture paths as UTF-8 for serialization.
	 * @param references Texture paths to encode.
	 * @param paths Receives the encoded paths in slot order.
	 * @return False if a path cannot be encoded.
	 */
	inline bool encodeTexturePaths(const Engine::MaterialTextureReferences& references,
		std::array<std::string, 5>& paths)
	{
		for (std::size_t i = 0; i < paths.size(); ++i)
			if (!encodeSerializedPath(references.*MATERIAL_TEXTURE_PATH_MEMBERS[i], paths[i]))
				return false;
		return true;
	}

	/**
	 * @brief Decodes serialized material texture paths.
	 * @param paths Paths in slot order.
	 * @param utf8 True for the UTF-8 format; false for the legacy native narrow encoding.
	 * @param references Receives decoded texture paths.
	 * @return False if a path is invalid UTF-8 or contains a null character.
	 */
	inline bool decodeTexturePaths(const std::array<std::string_view, 5>& paths,
		Engine::MaterialTextureReferences& references, const bool utf8)
	{
		for (std::size_t i = 0; i < paths.size(); ++i)
			if (!decodeSerializedPath(paths[i], utf8, references.*MATERIAL_TEXTURE_PATH_MEMBERS[i]))
				return false;
		return true;
	}

	/**
	 * @brief Resolve all material texture hints relative to their owning asset file.
	 * @param references Texture hints to resolve in place.
	 * @param owner Owning asset file, or empty for working-directory-relative input.
	 * @return True when every reference was resolved.
	 */
	inline bool resolveTextureReferences(Engine::MaterialTextureReferences& references,
		const std::filesystem::path& owner)
	{
		for (const auto member : MATERIAL_TEXTURE_PATH_MEMBERS)
			if (!resolveAssetReference(references.*member, owner, references.*member))
				return false;
		return true;
	}

	/**
	 * @brief Rebase all material texture hints for serialization to a destination asset file.
	 * @param references Texture hints to rebase in place.
	 * @param sourceOwner Original owning asset file, or empty for working-directory-relative input.
	 * @param destinationOwner Destination asset file.
	 * @return True when every reference can be represented by a relative path.
	 */
	inline bool relativizeTextureReferences(Engine::MaterialTextureReferences& references,
		const std::filesystem::path& sourceOwner, const std::filesystem::path& destinationOwner)
	{
		for (const auto member : MATERIAL_TEXTURE_PATH_MEMBERS)
			if (!relativizeAssetReference(references.*member, sourceOwner, destinationOwner, references.*member))
				return false;
		return true;
	}
}
