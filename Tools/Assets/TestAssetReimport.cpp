#include "Pch.h"
#include "Assets\AssetRegistry.h"
#include "Core\Logging\Logger.h"
#include "Core\System\ComApartment.h"
#include "Editor\Assets\AssetActions.h"

namespace
{
	namespace fs = std::filesystem;
	using namespace Engine;

	bool testReimport(const fs::path& original, const fs::path& replacement)
	{
		using namespace Editor::AssetActions;
		const auto source = original.filename();
		const auto asset = fs::path(L"Assets") / replacement.filename();
		fs::create_directory(L"Assets");
		fs::copy_file(original, source);
		fs::copy_file(original, asset);

		auto& registry = AssetRegistry::instance();
		const auto guid = registry.registerPath(asset);
		if (!guid.isValid() || !registry.recordSource(guid, fs::absolute(source)))
			return false;

		const auto matchesRecord = [&](const AssetSourceFileState expectedSource)
			{
				AssetSourceStatus status;
				fs::path registered;
				return registry.find(guid, registered) && fs::equivalent(registered, asset)
					&& registry.inspectSource(guid, status) && status.hasRecord
					&& status.source == expectedSource && status.destination == AssetSourceFileState::Unchanged;
			};
		const auto reimport = supportsAudioReimport(asset) ? reimportAudioSource : reimportTextureSource;
		fs::copy_file(replacement, source, fs::copy_options::overwrite_existing);
		if (!matchesRecord(AssetSourceFileState::Changed) || !reimport(guid)
			|| !matchesRecord(AssetSourceFileState::Unchanged))
			return false;

		fs::resize_file(source, 0);
		return !reimport(guid) && matchesRecord(AssetSourceFileState::Changed);
	}
}

// Pass two different valid textures or WAVs of the same format. Never modify the input files.
int wmain(int argc, wchar_t** argv)
{
	if (argc != 3)
		return 1;
	// DirectXTex caches its WIC factory across both validation calls.
	const ComApartment apartment;
	if (FAILED(apartment.result))
		return 2;
	const auto original = fs::absolute(argv[1]);
	const auto replacement = fs::absolute(argv[2]);
	const auto previous = fs::current_path();
	const auto project = fs::temp_directory_path() / (L"GameEngine-Reimport-" + std::to_wstring(GetCurrentProcessId()));
	if (!fs::create_directory(project))
		return 3;
	fs::current_path(project);
	const bool passed = Logger::instance().initialize({ .useFile = false }) && testReimport(original, replacement);
	Logger::instance().finalize();
	fs::current_path(previous);
	fs::remove_all(project);
	return passed ? 0 : 4;
}
