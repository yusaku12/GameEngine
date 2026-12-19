#pragma once

#include <filesystem>
#include <string>
#include <system_error>

namespace Engine::AssetImport
{
	/**
	 * @brief Copies an external file into Assets or returns its existing Assets-relative path.
	 * @param projectRoot Working directory used to resolve asset paths at runtime.
	 * @param source File selected for import.
	 * @param category Destination directory under Assets\Imported (a single path component).
	 * @param result Receives the path relative to projectRoot on success.
	 * @param copied Set when a new file was created by this import.
	 * @param error Receives the filesystem error on failure.
	 * @return True when the file can be referenced by result.
	 * @thread_safety Concurrent imports do not overwrite existing files.
	 */
	inline bool importFile(const std::filesystem::path& projectRoot, const std::filesystem::path& source,
		const std::filesystem::path& category, std::filesystem::path& result, bool& copied, std::error_code& error)
	{
		result.clear();
		copied = false;
		error.clear();
		if (source.empty() || category.empty() || category == L"." || category == L".."
			|| category.has_root_path() || category.has_parent_path())
		{
			error = std::make_error_code(std::errc::invalid_argument);
			return false;
		}

		const auto root = std::filesystem::canonical(projectRoot, error);
		if (error) return false;
		const auto resolvedSource = std::filesystem::canonical(source, error);
		if (error) return false;
		if (!std::filesystem::is_regular_file(resolvedSource, error))
		{
			if (!error) error = std::make_error_code(std::errc::invalid_argument);
			return false;
		}

		const auto assets = root / L"Assets";
		std::filesystem::create_directories(assets, error);
		if (error) return false;
		const auto resolvedAssets = std::filesystem::canonical(assets, error);
		if (error) return false;
		const auto relative = resolvedSource.lexically_relative(resolvedAssets);
		if (!relative.empty() && *relative.begin() != L"..")
		{
			result = std::filesystem::path(L"Assets") / relative;
			return true;
		}

		const auto directory = assets / L"Imported" / category;
		std::filesystem::create_directories(directory, error);
		if (error) return false;
		const auto resolvedDirectory = std::filesystem::canonical(directory, error);
		if (error) return false;
		const auto relativeDirectory = resolvedDirectory.lexically_relative(resolvedAssets);
		if (relativeDirectory.empty() || *relativeDirectory.begin() == L"..")
		{
			error = std::make_error_code(std::errc::permission_denied);
			return false;
		}
		for (unsigned int index = 0; index != 10000; ++index)
		{
			auto name = resolvedSource.filename();
			if (index != 0)
				name = resolvedSource.stem().wstring() + L" (" + std::to_wstring(index) + L")"
					+ resolvedSource.extension().wstring();
			if (std::filesystem::copy_file(resolvedSource, directory / name,
				std::filesystem::copy_options::none, error))
			{
				result = std::filesystem::path(L"Assets") / L"Imported" / category / name;
				copied = true;
				return true;
			}
			if (error != std::errc::file_exists) return false;
			error.clear();
		}
		error = std::make_error_code(std::errc::file_exists);
		return false;
	}
}
