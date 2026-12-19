#include "Pch.h"
#include "Editor\Assets\AssetDependencyReader.h"
#include "Core\Containers\String.h"
#include "Core\Serialization\FlatBufferReader.h"
#include "Core\Serialization\SerializationVersions.h"
#include "Generated\FlatBuffers\Prefab_generated.h"

namespace Engine::Editor::Detail
{
	namespace
	{
		bool readNode(const Serialization::PrefabNodeData& node, const std::string& source,
			const std::filesystem::path& projectRoot, AssetRegistry& registry, std::vector<AssetDependency>& result)
		{
			if (!node.source_guid() || !node.name() || !node.transform()) return false;
			const ObjectGUID guid{ node.source_guid()->high(), node.source_guid()->low() };
			if (!guid.isValid()) return false;
			if (const auto* components = node.components())
			{
				for (const auto* component : *components)
				{
					if (!component || !component->type()) return false;
					const auto* payload = component->payload();
					const std::span<const std::uint8_t> bytes = payload
						? std::span<const std::uint8_t>(payload->data(), payload->size())
						: std::span<const std::uint8_t>{};
					if (!appendSerializedDependency(component->type()->string_view(), component->payload_version(),
						bytes, source, node.name()->str(), guid, projectRoot, registry, result))
						return false;
				}
			}
			if (const auto* children = node.children())
				for (const auto* child : *children)
					if (!child || !readNode(*child, source, projectRoot, registry, result)) return false;
			return true;
		}
	}

	bool readPrefabDependencies(const std::filesystem::path& file, const std::filesystem::path& projectRoot,
		AssetRegistry& registry, std::vector<AssetDependency>& result)
	{
		Serialization::FlatBufferReader reader;
		if (!reader.open(file, MAX_DOCUMENT_BYTES) || !reader.hasIdentifier("PREF")) return false;
		flatbuffers::Verifier verifier(reader.data(), reader.size());
		if (!Serialization::VerifyPrefabFileBuffer(verifier)) return false;
		const auto* prefab = Serialization::GetPrefabFile(reader.data());
		if (!prefab->header() || !prefab->root()
			|| prefab->header()->schema_version() != Serialization::CURRENT_SCHEMA_VERSION
			|| prefab->header()->asset_version() != Serialization::CURRENT_PREFAB_VERSION)
			return false;
		const std::string source = "Prefab: " + std::string(String::fromWide(
			file.lexically_relative(projectRoot).c_str()).view());
		return readNode(*prefab->root(), source, projectRoot, registry, result);
	}
}
