#include "Pch.h"
#include <flatbuffers/flatbuffers.h>
#include "Generated\FlatBuffers\Skeleton_generated.h"
#include "Assets\Animation\AnimationAssetBuilder.h"
#include "Assets\Animation\Serialization\OzzArchiveUtils.h"
#include "Assets\Animation\Serialization\SkeletonSerializer.h"
#include "Core\Logging\Logging.h"
#include "Core\Serialization\FlatBufferReader.h"
#include "Core\Serialization\SerializationVersions.h"
#include "Core\Math\MathTypes.h"

namespace Engine::Serialization
{
	namespace
	{
		bool readMatrix(const flatbuffers::Vector<float>* source, Matrix& matrix)
		{
			if (source == nullptr || source->size() != 16)
				return false;
			for (const float value : *source)
				if (!std::isfinite(value))
					return false;
			matrix = Matrix(source->Get(0), source->Get(1), source->Get(2), source->Get(3),
				source->Get(4), source->Get(5), source->Get(6), source->Get(7),
				source->Get(8), source->Get(9), source->Get(10), source->Get(11),
				source->Get(12), source->Get(13), source->Get(14), source->Get(15));
			return true;
		}

		bool hasConsistentHierarchy(const std::vector<std::string>& jointNames,
			const std::vector<std::int32_t>& parentIndices, const std::vector<std::string>& hierarchyPaths)
		{
			for (std::size_t index = 0; index < jointNames.size(); ++index)
			{
				const std::int32_t parentIndex = parentIndices[index];
				if (jointNames[index].empty() || hierarchyPaths[index].empty()
					|| parentIndex < -1 || parentIndex >= static_cast<std::int32_t>(index))
					return false;
				const std::string expectedPath = parentIndex < 0
					? jointNames[index]
					: hierarchyPaths[static_cast<std::size_t>(parentIndex)] + "/" + jointNames[index];
				if (hierarchyPaths[index] != expectedPath)
					return false;
			}
			return true;
		}
	}

	bool SkeletonSerializer::load(const std::filesystem::path& path, SkeletonAsset& skeleton) const
	{
		FlatBufferReader reader;
		if (!reader.open(path) || !reader.hasIdentifier("SKEL"))
			return false;
		flatbuffers::Verifier verifier(reader.data(), reader.size());
		if (!VerifySkeletonFileBuffer(verifier))
			return false;
		const SkeletonFile* file = GetSkeletonFile(reader.data());
		const SkeletonAssetData* source = file ? file->skeleton() : nullptr;
		if (file == nullptr || file->header() == nullptr || source == nullptr || source->guid() == nullptr
			|| source->name() == nullptr || source->joints() == nullptr || source->ozz_archive() == nullptr
			|| source->joints()->size() == 0 || source->joints()->size() > MAX_SKINNING_BONES
			|| file->header()->schema_version() != CURRENT_SCHEMA_VERSION
			|| file->header()->asset_version() != CURRENT_SKELETON_VERSION)
			return false;

		const auto* blob = source->ozz_archive();
		const std::span archive(blob->data(), blob->size());
		if (calculateArchiveChecksum(archive) != source->archive_checksum())
			return false;

		SkeletonAsset loaded;
		loaded.guid = { source->guid()->high(), source->guid()->low() };
		loaded.name = source->name()->str();
		loaded.signature = { source->signature_high(), source->signature_low() };
		loaded.sourcePath = source->source_path() ? source->source_path()->str() : "";
		if (!loaded.guid.isValid() || !loaded.signature.isValid() || !loadOzzArchive(archive, loaded.skeleton)
			|| loaded.skeleton.num_joints() != static_cast<int>(source->joints()->size()))
			return false;

		loaded.jointNames.reserve(source->joints()->size());
		loaded.parentIndices.reserve(source->joints()->size());
		loaded.hierarchyPaths.reserve(source->joints()->size());
		loaded.inverseBindPoses.reserve(source->joints()->size());
		loaded.localBindTransforms.reserve(source->joints()->size());
		for (std::uint32_t index = 0; index < source->joints()->size(); ++index)
		{
			const SkeletonJoint* joint = source->joints()->Get(index);
			Matrix inverseBind;
			Matrix localBind;
			if (joint == nullptr || joint->name() == nullptr || joint->hierarchy_path() == nullptr
				|| joint->name()->size() == 0 || joint->hierarchy_path()->size() == 0
				|| !readMatrix(joint->inverse_bind_pose(), inverseBind)
				|| !readMatrix(joint->local_bind_transform(), localBind)
				|| joint->parent_index() >= static_cast<std::int32_t>(index) || joint->parent_index() < -1)
				return false;
			loaded.jointNames.push_back(joint->name()->str());
			loaded.parentIndices.push_back(joint->parent_index());
			loaded.hierarchyPaths.push_back(joint->hierarchy_path()->str());
			loaded.inverseBindPoses.push_back(inverseBind);
			loaded.localBindTransforms.push_back(localBind);
			if (!loaded.jointLookup.emplace(loaded.jointNames.back(), index).second)
				return false;
		}
		if (!hasConsistentHierarchy(loaded.jointNames, loaded.parentIndices, loaded.hierarchyPaths)
			|| AnimationAssetBuilder::calculateSignature(loaded.hierarchyPaths, loaded.parentIndices) != loaded.signature)
			return false;
		skeleton = std::move(loaded);
		return true;
	}
}