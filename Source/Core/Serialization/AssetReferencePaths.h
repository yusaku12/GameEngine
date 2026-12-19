#pragma once

#include <filesystem>
#include <cwchar>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include "Core\Containers\String.h"
#include "Core\Logging\Logging.h"

namespace Engine::Serialization
{
	/**
	 * @brief Encode a filesystem path as UTF-8 for serialization.
	 * @param path Path to encode.
	 * @param encoded Receives the UTF-8 bytes.
	 * @return False when the path contains a null character or cannot be encoded.
	 */
	inline bool encodeSerializedPath(const std::filesystem::path& path, std::string& encoded)
	{
		const std::wstring text = path.generic_wstring();
		if (text.find(L'\0') != std::wstring::npos)
		{
			LOG_ERROR("Asset path contains a null character.");
			return false;
		}
		const String utf8 = String::fromWide(text.c_str());
		if (!text.empty() && utf8.size() == 0) return false;
		encoded = std::string(utf8.view());
		return true;
	}

	/**
	 * @brief Decode a serialized asset path using UTF-8 or the legacy native narrow encoding.
	 * @param text Serialized bytes.
	 * @param utf8 True for UTF-8; false for the legacy encoding.
	 * @param path Receives the decoded path.
	 * @return False when the input is invalid or cannot be decoded.
	 */
	inline bool decodeSerializedPath(const std::string_view text, const bool utf8, std::filesystem::path& path)
	{
		if (text.find('\0') != std::string_view::npos
			|| text.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
		{
			LOG_ERROR("Asset path contains a null character or is too long.");
			return false;
		}
		if (!utf8)
		{
			try { path = std::filesystem::path(std::string(text)); }
			catch (const std::system_error& error)
			{
				LOG_ERROR("Legacy asset path conversion failed: {}", error.what());
				return false;
			}
			return true;
		}
		const std::wstring decoded = String(text).toWide();
		if (!text.empty() && decoded.empty()) return false;
		path = decoded;
		return true;
	}

	/**
	 * @brief Resolve a reference relative to its owning asset, or the working directory if no owner is given.
	 * @param reference Absolute or owner-relative reference. Empty references remain empty.
	 * @param owner Path of the owning asset file.
	 * @param resolved Receives the absolute, lexically normalized path on success.
	 * @return False if the path is ambiguous or cannot be resolved.
	 */
	inline bool resolveAssetReference(const std::filesystem::path& reference,
		const std::filesystem::path& owner, std::filesystem::path& resolved)
	{
		if (reference.empty())
		{
			resolved.clear();
			return true;
		}
		if ((!reference.is_absolute() && reference.has_root_path())
			|| (!owner.empty() && !owner.is_absolute() && owner.has_root_path()))
		{
			LOG_ERROR("Ambiguous asset reference: {}", reference.string());
			return false;
		}
		std::error_code error;
		const std::filesystem::path candidate = reference.is_absolute() || owner.empty()
			? reference : owner.parent_path() / reference;
		const std::filesystem::path absolute = std::filesystem::absolute(candidate, error);
		if (error)
		{
			LOG_ERROR("Cannot resolve asset reference: {} ({})", candidate.string(), error.message());
			return false;
		}
		resolved = absolute.lexically_normal();
		return true;
	}

	/**
	 * @brief Convert an asset reference to a path relative to the destination asset file.
	 * @param reference Absolute or source-owner-relative reference.
	 * @param sourceOwner Original owning asset file; empty means working-directory-relative input.
	 * @param destinationOwner Destination asset file.
	 * @param relative Receives the destination-relative reference on success.
	 * @return False if a relative reference cannot be represented (including different volumes).
	 */
	inline bool relativizeAssetReference(const std::filesystem::path& reference,
		const std::filesystem::path& sourceOwner, const std::filesystem::path& destinationOwner,
		std::filesystem::path& relative)
	{
		if (reference.empty())
		{
			relative.clear();
			return true;
		}
		std::filesystem::path absoluteReference;
		std::filesystem::path absoluteOwner;
		if (destinationOwner.empty()
			|| !resolveAssetReference(reference, sourceOwner, absoluteReference)
			|| !resolveAssetReference(destinationOwner, {}, absoluteOwner))
		{
			LOG_ERROR("Cannot make asset reference relative to destination: {}", destinationOwner.string());
			return false;
		}
		if (_wcsicmp(absoluteReference.root_name().c_str(), absoluteOwner.root_name().c_str()) == 0)
			absoluteReference = absoluteOwner.root_path() / absoluteReference.relative_path();
		const std::filesystem::path result = absoluteReference.lexically_relative(absoluteOwner.parent_path());
		if (result.empty() || result.has_root_path())
		{
			LOG_ERROR("Asset reference cannot be stored as a relative path: {} -> {}",
				absoluteReference.string(), absoluteOwner.string());
			return false;
		}
		relative = result;
		return true;
	}
}
