#include "Pch.h"
#include "Terrain\Serialization\TerrainMaterialSerialization.h"
#include <flatbuffers/flatbuffers.h>
#include "Generated\FlatBuffers\Model_generated.h"
#include "Assets\Model\Serialization\ModelSerializer.h"
#include "Assets\Material\Serialization\TextureReferencePaths.h"
#include "Core\Logging\Logging.h"
#include "Core\Serialization\FlatBufferReader.h"
#include "Core\Serialization\FlatBufferWriter.h"
#include "Core\Serialization\SerializationVersions.h"
#include "Core\Logging\Logger.h"
#include "Core\Containers\String.h"
#include "Core\Math\MathTypes.h"
#include "Core\Math\Geometry.h"
#include <meshoptimizer.h>

#include <cstring>
#include <type_traits>

namespace Engine::Serialization
{
	namespace
	{
		static_assert(std::is_trivially_copyable_v<Engine::ModelVertex>);
		static_assert(sizeof(Engine::ModelVertex) == 96
			&& offsetof(Engine::ModelVertex, position) == 0 && offsetof(Engine::ModelVertex, normal) == 12
			&& offsetof(Engine::ModelVertex, tangent) == 24 && offsetof(Engine::ModelVertex, bitangent) == 36
			&& offsetof(Engine::ModelVertex, texCoord) == 48 && offsetof(Engine::ModelVertex, color) == 56
			&& offsetof(Engine::ModelVertex, boneIndices) == 72 && offsetof(Engine::ModelVertex, boneWeights) == 80);

		struct EncodedMeshData
		{
			std::vector<std::uint8_t> vertices;
			std::vector<std::uint8_t> indices;
			bool verticesCompressed = false;
			bool indicesCompressed = false;
		};

		Vec2 toFlat(const Vector2& value) { return Vec2(value.x, value.y); }
		Vec3 toFlat(const Vector3& value) { return Vec3(value.x, value.y, value.z); }
		Vec4 toFlat(const Vector4& value) { return Vec4(value.x, value.y, value.z, value.w); }
		AssetGuid toFlat(const AssetGUID& value) { return AssetGuid(value.high, value.low); }

		Vector3 toEngine(const Vec3* value);
		Vector4 toEngine(const Vec4* value);
		AssetGUID toEngine(const AssetGuid* value);
		bool isFinite(const Vector3& value) noexcept;
		bool isFinite(const Vector4& value) noexcept;

		flatbuffers::Offset<MaterialAssetData> createEmbeddedMaterial(flatbuffers::FlatBufferBuilder& builder,
			const Engine::MaterialAsset& material, const std::filesystem::path& sourcePath,
			const std::filesystem::path& destinationPath)
		{
			flatbuffers::Offset<TerrainMaterialData> terrain;
			if (material.terrain)
			{
				auto resolved = *material.terrain;
				if (material.renderState.surfaceType != Engine::MaterialSurfaceType::Opaque
					|| !resolveTerrainMaterialTextures(resolved, sourcePath)
					|| !writeTerrainMaterial(builder, resolved, terrain, destinationPath))
				{
					LOG_ERROR("[ModelSerializer] Invalid embedded terrain material.");
					return {};
				}
			}
			const AssetGuid guid = toFlat(material.guid);
			const AssetGuid shaderGuid = toFlat(material.shaderGuid);
			const AssetGuid baseColorTexture = toFlat(material.textures.baseColor);
			const AssetGuid normalTexture = toFlat(material.textures.normal);
			const AssetGuid metallicRoughnessTexture = toFlat(material.textures.metallicRoughness);
			const AssetGuid ambientOcclusionTexture = toFlat(material.textures.ambientOcclusion);
			const AssetGuid emissiveTexture = toFlat(material.textures.emissive);
			std::array<std::string, 5> texturePaths;
			if (!encodeTexturePaths(material.textures, texturePaths))
				return {};
			const Vec4 baseColor = toFlat(material.baseColor);
			const Vec3 emissiveColor = toFlat(material.emissiveColor);
			const auto renderState = CreateMaterialRenderState(builder,
				static_cast<Engine::Serialization::MaterialSurfaceType>(material.renderState.surfaceType),
				static_cast<Engine::Serialization::MaterialCullMode>(material.renderState.cullMode),
				static_cast<Engine::Serialization::MaterialDepthTest>(material.renderState.depthTest),
				static_cast<Engine::Serialization::MaterialBlendMode>(material.renderState.blendMode),
				material.renderState.depthWrite, material.renderState.renderQueueOffset);
			const auto textures = CreateMaterialTextureReferences(builder, &baseColorTexture, &normalTexture,
				&metallicRoughnessTexture, &ambientOcclusionTexture, &emissiveTexture,
				builder.CreateString(texturePaths[0]), builder.CreateString(texturePaths[1]),
				builder.CreateString(texturePaths[2]), builder.CreateString(texturePaths[3]),
				builder.CreateString(texturePaths[4]));
			return CreateMaterialAssetData(builder, &guid, builder.CreateString(material.name), &shaderGuid,
				renderState, &baseColor, material.metallic, material.roughness, &emissiveColor,
				material.emissiveIntensity, material.normalScale, material.occlusionStrength,
				material.alphaCutoff, textures, material.shaderKeywords & VALID_MATERIAL_KEYWORDS, terrain,
				material.specular);
		}

		bool readEmbeddedMaterial(const MaterialAssetData* source, Engine::MaterialAsset& material,
			const std::filesystem::path& owner, const bool utf8TexturePaths)
		{
			if (source == nullptr || source->guid() == nullptr)
				return false;
			material = Engine::MaterialAsset{};
			if (!toEngine(source->guid()).isValid())
				return true;
			if (source->name() == nullptr
				|| source->render_state() == nullptr || source->base_color() == nullptr
				|| source->emissive_color() == nullptr || source->textures() == nullptr
				|| !std::isfinite(source->metallic()) || !std::isfinite(source->roughness())
				|| !std::isfinite(source->specular())
				|| !std::isfinite(source->emissive_intensity()) || !std::isfinite(source->normal_scale())
				|| !std::isfinite(source->occlusion_strength()) || !std::isfinite(source->alpha_cutoff()))
				return false;
			const Vector4 baseColor = toEngine(source->base_color());
			const Vector3 emissiveColor = toEngine(source->emissive_color());
			if (!isFinite(baseColor) || !isFinite(emissiveColor))
				return false;
			const MaterialRenderState* renderState = source->render_state();
			if (renderState->surface_type() > Engine::Serialization::MaterialSurfaceType_Transparent
				|| renderState->cull_mode() > Engine::Serialization::MaterialCullMode_Back
				|| renderState->depth_test() > Engine::Serialization::MaterialDepthTest_Always
				|| renderState->blend_mode() > Engine::Serialization::MaterialBlendMode_Additive
				|| (source->keyword_mask() & ~VALID_MATERIAL_KEYWORDS) != 0)
				return false;

			material.guid = toEngine(source->guid());
			if (!material.guid.isValid())
				return false;
			material.name = source->name()->str();
			material.shaderGuid = toEngine(source->shader_guid());
			material.renderState.surfaceType = static_cast<Engine::MaterialSurfaceType>(renderState->surface_type());
			material.renderState.cullMode = static_cast<Engine::MaterialCullMode>(renderState->cull_mode());
			material.renderState.depthTest = static_cast<Engine::MaterialDepthTest>(renderState->depth_test());
			material.renderState.blendMode = static_cast<Engine::MaterialBlendMode>(renderState->blend_mode());
			material.renderState.depthWrite = renderState->depth_write();
			material.renderState.renderQueueOffset = renderState->render_queue_offset();
			material.baseColor = baseColor;
			material.metallic = source->metallic();
			material.roughness = source->roughness();
			material.specular = source->specular();
			material.emissiveColor = emissiveColor;
			material.emissiveIntensity = source->emissive_intensity();
			material.normalScale = source->normal_scale();
			material.occlusionStrength = source->occlusion_strength();
			material.alphaCutoff = source->alpha_cutoff();
			const MaterialTextureReferences* textures = source->textures();
			material.textures.baseColor = toEngine(textures->base_color());
			material.textures.normal = toEngine(textures->normal());
			material.textures.metallicRoughness = toEngine(textures->metallic_roughness());
			material.textures.ambientOcclusion = toEngine(textures->ambient_occlusion());
			material.textures.emissive = toEngine(textures->emissive());
			const std::array<std::string_view, 5> texturePaths = {
				textures->base_color_path() ? textures->base_color_path()->string_view() : std::string_view{},
				textures->normal_path() ? textures->normal_path()->string_view() : std::string_view{},
				textures->metallic_roughness_path() ? textures->metallic_roughness_path()->string_view() : std::string_view{},
				textures->ambient_occlusion_path() ? textures->ambient_occlusion_path()->string_view() : std::string_view{},
				textures->emissive_path() ? textures->emissive_path()->string_view() : std::string_view{},
			};
			if (!decodeTexturePaths(texturePaths, material.textures, utf8TexturePaths)) return false;
			material.shaderKeywords = source->keyword_mask();
			if (source->terrain())
			{
				material.terrain.emplace();
				if (material.renderState.surfaceType != Engine::MaterialSurfaceType::Opaque
					|| !readTerrainMaterial(source->terrain(), *material.terrain, owner))
				{
					LOG_ERROR("[ModelSerializer] Invalid embedded terrain material.");
					return false;
				}
			}
			return true;
		}

		Vector2 toEngine(const Vec2* value) { return value ? Vector2(value->x(), value->y()) : Vector2::Zero; }
		Vector3 toEngine(const Vec3* value) { return value ? Vector3(value->x(), value->y(), value->z()) : Vector3::Zero; }
		Vector4 toEngine(const Vec4* value) { return value ? Vector4(value->x(), value->y(), value->z(), value->w()) : Vector4::Zero; }
		AssetGUID toEngine(const AssetGuid* value) { return value ? AssetGUID{ value->high(), value->low() } : AssetGUID{}; }

		bool isFinite(const Vector2& value) noexcept
		{
			return std::isfinite(value.x) && std::isfinite(value.y);
		}

		bool isFinite(const Vector3& value) noexcept
		{
			return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
		}

		bool isFinite(const Vector4& value) noexcept
		{
			return std::isfinite(value.x) && std::isfinite(value.y)
				&& std::isfinite(value.z) && std::isfinite(value.w);
		}

		bool isValidRotation(const Quaternion& value) noexcept
		{
			const float lengthSquared = value.x * value.x + value.y * value.y
				+ value.z * value.z + value.w * value.w;
			return std::isfinite(lengthSquared) && lengthSquared > std::numeric_limits<float>::epsilon();
		}

		bool isValidKeyTime(const float time, const float previousTime, const float duration) noexcept
		{
			return std::isfinite(time) && time >= 0.0f && time <= duration && time > previousTime;
		}

		flatbuffers::Offset<Bounds> createBounds(flatbuffers::FlatBufferBuilder& builder, const AABB& box, const BoundingSphere& sphere)
		{
			const Vec3 boxCenter = toFlat(Vector3(box.Center));
			const Vec3 boxExtents = toFlat(Vector3(box.Extents));
			const Vec3 sphereCenter = toFlat(Vector3(sphere.Center));
			return CreateBounds(builder, &boxCenter, &boxExtents, &sphereCenter, sphere.Radius);
		}

		flatbuffers::Offset<flatbuffers::Vector<float>> createMatrix(flatbuffers::FlatBufferBuilder& builder, const Matrix& matrix)
		{
			return builder.CreateVector(&matrix._11, 16);
		}

		bool readMatrix(const flatbuffers::Vector<float>* values, Matrix& matrix)
		{
			if (values == nullptr || values->size() != 16)
				return false;
			for (const float value : *values)
				if (!std::isfinite(value))
					return false;
			matrix = Matrix(
				values->Get(0), values->Get(1), values->Get(2), values->Get(3),
				values->Get(4), values->Get(5), values->Get(6), values->Get(7),
				values->Get(8), values->Get(9), values->Get(10), values->Get(11),
				values->Get(12), values->Get(13), values->Get(14), values->Get(15));
			return true;
		}

		flatbuffers::Offset<ModelMaterialSlot> createMaterialSlot(flatbuffers::FlatBufferBuilder& builder,
			const Engine::ModelMaterialSlot& slot)
		{
			const AssetGuid materialGuid = toFlat(slot.defaultMaterialGuid);
			return CreateModelMaterialSlot(builder, builder.CreateString(slot.name), &materialGuid,
				builder.CreateString(slot.defaultMaterialPath.generic_string()));
		}

		flatbuffers::Offset<ModelVertex> createVertex(flatbuffers::FlatBufferBuilder& builder, const Engine::ModelVertex& vertex)
		{
			const Vec3 position = toFlat(vertex.position);
			const Vec3 normal = toFlat(vertex.normal);
			const Vec3 tangent = toFlat(vertex.tangent);
			const Vec3 bitangent = toFlat(vertex.bitangent);
			const Vec2 texCoord = toFlat(vertex.texCoord);
			const Vec4 color = toFlat(vertex.color);
			const Vec4 weights = toFlat(vertex.boneWeights);
			return CreateModelVertex(builder, &position, &normal, &tangent, &bitangent, &texCoord, &color,
				builder.CreateVector(vertex.boneIndices.data(), vertex.boneIndices.size()), &weights);
		}

		bool encodeVertexData(const std::vector<Engine::ModelVertex>& vertices,
			std::vector<std::uint8_t>& data, bool& compressed)
		{
			if (vertices.size() > (std::numeric_limits<std::uint32_t>::max)() / sizeof(Engine::ModelVertex))
			{
				LOG_ERROR("[ModelSerializer] Mesh vertex data exceeds DirectX 12 buffer limits.");
				return false;
			}
			if (vertices.empty())
				return true;

			const std::size_t rawSize = vertices.size() * sizeof(Engine::ModelVertex);
			const std::size_t bound = meshopt_encodeVertexBufferBound(vertices.size(), sizeof(Engine::ModelVertex));
			if (bound == 0)
			{
				LOG_ERROR("[ModelSerializer] MeshOptimizer returned an invalid vertex encoding bound.");
				return false;
			}
			try
			{
				data.resize(bound);
			}
			catch (const std::bad_alloc&)
			{
				LOG_ERROR("[ModelSerializer] Failed to allocate encoded mesh vertex data.");
				return false;
			}
			catch (const std::length_error&)
			{
				LOG_ERROR("[ModelSerializer] Encoded mesh vertex data exceeds supported capacity.");
				return false;
			}

			const std::size_t encodedSize = meshopt_encodeVertexBuffer(data.data(), data.size(),
				vertices.data(), vertices.size(), sizeof(Engine::ModelVertex));
			if (encodedSize == 0 || encodedSize > data.size())
			{
				LOG_ERROR("[ModelSerializer] MeshOptimizer failed to encode mesh vertices.");
				return false;
			}
			if (encodedSize < rawSize)
			{
				data.resize(encodedSize);
				compressed = true;
				return true;
			}

			try
			{
				data.resize(rawSize);
			}
			catch (const std::bad_alloc&)
			{
				LOG_ERROR("[ModelSerializer] Failed to allocate raw mesh vertex data.");
				return false;
			}
			catch (const std::length_error&)
			{
				LOG_ERROR("[ModelSerializer] Raw mesh vertex data exceeds supported capacity.");
				return false;
			}
			std::memcpy(data.data(), vertices.data(), rawSize);
			compressed = false;
			return true;
		}

		bool encodeIndexData(const std::vector<std::uint32_t>& indices, const std::size_t vertexCount,
			std::vector<std::uint8_t>& data, bool& compressed)
		{
			if (indices.size() > (std::numeric_limits<std::uint32_t>::max)() / sizeof(std::uint32_t))
			{
				LOG_ERROR("[ModelSerializer] Mesh index data exceeds DirectX 12 buffer limits.");
				return false;
			}
			if (indices.empty())
				return true;
			for (const std::uint32_t index : indices)
			{
				if (index >= vertexCount)
				{
					LOG_ERROR("[ModelSerializer] Mesh index is outside the vertex array.");
					return false;
				}
			}

			const std::size_t rawSize = indices.size() * sizeof(std::uint32_t);
			if (indices.size() % 3 != 0)
			{
				try
				{
					data.resize(rawSize);
				}
				catch (const std::bad_alloc&)
				{
					LOG_ERROR("[ModelSerializer] Failed to allocate raw mesh index data.");
					return false;
				}
				catch (const std::length_error&)
				{
					LOG_ERROR("[ModelSerializer] Raw mesh index data exceeds supported capacity.");
					return false;
				}
				std::memcpy(data.data(), indices.data(), rawSize);
				return true;
			}

			const std::size_t bound = meshopt_encodeIndexBufferBound(indices.size(), vertexCount);
			if (bound == 0)
			{
				LOG_ERROR("[ModelSerializer] MeshOptimizer returned an invalid index encoding bound.");
				return false;
			}
			try
			{
				data.resize(bound);
			}
			catch (const std::bad_alloc&)
			{
				LOG_ERROR("[ModelSerializer] Failed to allocate encoded mesh index data.");
				return false;
			}
			catch (const std::length_error&)
			{
				LOG_ERROR("[ModelSerializer] Encoded mesh index data exceeds supported capacity.");
				return false;
			}

			const std::size_t encodedSize = meshopt_encodeIndexBuffer(data.data(), data.size(),
				indices.data(), indices.size());
			if (encodedSize == 0 || encodedSize > data.size())
			{
				LOG_ERROR("[ModelSerializer] MeshOptimizer failed to encode mesh indices.");
				return false;
			}
			if (encodedSize < rawSize)
			{
				data.resize(encodedSize);
				compressed = true;
				return true;
			}

			try
			{
				data.resize(rawSize);
			}
			catch (const std::bad_alloc&)
			{
				LOG_ERROR("[ModelSerializer] Failed to allocate raw mesh index data.");
				return false;
			}
			catch (const std::length_error&)
			{
				LOG_ERROR("[ModelSerializer] Raw mesh index data exceeds supported capacity.");
				return false;
			}
			std::memcpy(data.data(), indices.data(), rawSize);
			compressed = false;
			return true;
		}

		bool encodeMeshData(const Engine::MeshResource& mesh, EncodedMeshData& data)
		{
			return encodeVertexData(mesh.vertices, data.vertices, data.verticesCompressed)
				&& encodeIndexData(mesh.indices, mesh.vertices.size(), data.indices, data.indicesCompressed);
		}

		bool createMesh(flatbuffers::FlatBufferBuilder& builder, const Engine::MeshResource& mesh,
			flatbuffers::Offset<Mesh>& result)
		{
			EncodedMeshData encodedData;
			if (!encodeMeshData(mesh, encodedData))
				return false;

			std::vector<flatbuffers::Offset<SubMesh>> subMeshes;
			subMeshes.reserve(mesh.subMeshes.size());
			for (const SubMeshResource& subMesh : mesh.subMeshes)
				subMeshes.push_back(CreateSubMesh(builder, subMesh.indexStart, subMesh.indexCount, subMesh.materialIndex));

			std::vector<flatbuffers::Offset<MeshLod>> lods;
			lods.reserve(mesh.lods.size());
			for (const MeshLodResource& lod : mesh.lods)
			{
				std::vector<flatbuffers::Offset<SubMesh>> lodSubMeshes;
				lodSubMeshes.reserve(lod.subMeshes.size());
				for (const SubMeshResource& subMesh : lod.subMeshes)
					lodSubMeshes.push_back(CreateSubMesh(builder, subMesh.indexStart, subMesh.indexCount,
						subMesh.materialIndex));
				lods.push_back(CreateMeshLod(builder, lod.geometricError, builder.CreateVector(lodSubMeshes)));
			}

			result = CreateMesh(builder, builder.CreateString(mesh.name), 0, 0, builder.CreateVector(subMeshes),
				createBounds(builder, mesh.boundingBox, mesh.boundingSphere), mesh.verticesInModelSpace,
				builder.CreateVector(lods), static_cast<std::uint32_t>(mesh.vertices.size()),
				static_cast<std::uint32_t>(mesh.indices.size()), builder.CreateVector(encodedData.vertices),
				builder.CreateVector(encodedData.indices), encodedData.verticesCompressed,
				encodedData.indicesCompressed);
			return true;
		}

		flatbuffers::Offset<Bone> createBone(flatbuffers::FlatBufferBuilder& builder, const Engine::Bone& bone)
		{
			return CreateBone(builder, bone.index, builder.CreateString(bone.name), bone.parentIndex,
				createMatrix(builder, bone.inverseBindPose), createMatrix(builder, bone.localBindTransform));
		}

		flatbuffers::Offset<Skeleton> createSkeleton(flatbuffers::FlatBufferBuilder& builder, const Engine::SkeletonResource& skeleton)
		{
			std::vector<flatbuffers::Offset<Bone>> bones;
			bones.reserve(skeleton.bones.size());
			for (const Engine::Bone& bone : skeleton.bones)
				bones.push_back(createBone(builder, bone));
			return CreateSkeleton(builder, builder.CreateVector(bones));
		}

		flatbuffers::Offset<ModelNode> createNode(flatbuffers::FlatBufferBuilder& builder, const Engine::ModelNode& node)
		{
			return CreateModelNode(builder, builder.CreateString(node.name), node.parentIndex,
				createMatrix(builder, node.localTransform), builder.CreateVector(node.children), builder.CreateVector(node.meshIndices));
		}

		flatbuffers::Offset<Animation> createAnimation(flatbuffers::FlatBufferBuilder& builder, const Engine::AnimationResource& animation)
		{
			std::vector<flatbuffers::Offset<AnimationChannel>> channels;
			channels.reserve(animation.channels.size());
			for (const Engine::AnimationChannel& channel : animation.channels) {
				std::vector<flatbuffers::Offset<PositionKey>> positions;
				positions.reserve(channel.positions.size());
				for (const AnimationKeyPosition& key : channel.positions) {
					const Vec3 value = toFlat(key.value);
					positions.push_back(CreatePositionKey(builder, &value, key.time));
				}
				std::vector<flatbuffers::Offset<RotationKey>> rotations;
				rotations.reserve(channel.rotations.size());
				for (const AnimationKeyRotation& key : channel.rotations) {
					const Vec4 value = toFlat(Vector4(key.value.x, key.value.y, key.value.z, key.value.w));
					rotations.push_back(CreateRotationKey(builder, &value, key.time));
				}
				std::vector<flatbuffers::Offset<ScaleKey>> scales;
				scales.reserve(channel.scales.size());
				for (const AnimationKeyScale& key : channel.scales) {
					const Vec3 value = toFlat(key.value);
					scales.push_back(CreateScaleKey(builder, &value, key.time));
				}
				channels.push_back(CreateAnimationChannel(builder, builder.CreateString(channel.nodeName),
					builder.CreateVector(positions), builder.CreateVector(rotations), builder.CreateVector(scales)));
			}
			return CreateAnimation(builder, builder.CreateString(animation.name), animation.duration,
				animation.ticksPerSecond, builder.CreateVector(channels));
		}

		bool readBounds(const Bounds* bounds, AABB& box, BoundingSphere& sphere)
		{
			if (bounds == nullptr)
				return false;
			box.Center = toEngine(bounds->box_center());
			box.Extents = toEngine(bounds->box_extents());
			sphere.Center = toEngine(bounds->sphere_center());
			sphere.Radius = bounds->sphere_radius();
			return isFinite(Vector3(box.Center)) && isFinite(Vector3(box.Extents))
				&& isFinite(Vector3(sphere.Center)) && std::isfinite(sphere.Radius)
				&& box.Extents.x >= 0.0f && box.Extents.y >= 0.0f && box.Extents.z >= 0.0f
				&& sphere.Radius >= 0.0f;
		}

		bool validateMeshVertex(const Engine::ModelVertex& vertex) noexcept
		{
			const float totalBoneWeight = vertex.boneWeights.x + vertex.boneWeights.y
				+ vertex.boneWeights.z + vertex.boneWeights.w;
			return isFinite(vertex.position) && isFinite(vertex.normal)
				&& isFinite(vertex.tangent) && isFinite(vertex.bitangent)
				&& isFinite(vertex.texCoord) && isFinite(vertex.color)
				&& isFinite(vertex.boneWeights) && std::isfinite(totalBoneWeight)
				&& vertex.boneWeights.x >= 0.0f && vertex.boneWeights.y >= 0.0f
				&& vertex.boneWeights.z >= 0.0f && vertex.boneWeights.w >= 0.0f
				&& std::all_of(vertex.boneIndices.begin(), vertex.boneIndices.end(),
					[](const std::uint16_t boneIndex) { return boneIndex < MAX_SKINNING_BONES; });
		}

		bool decodeMeshData(const Mesh* source, MeshResource& mesh, const std::uint32_t assetVersion)
		{
			if (assetVersion < 5)
			{
				if (source->vertex_count() != 0 || source->index_count() != 0
					|| source->vertex_data() != nullptr || source->index_data() != nullptr
					|| source->vertex_data_compressed() || source->index_data_compressed())
					return false;
				if (const auto* indices = source->indices())
					mesh.indices.assign(indices->begin(), indices->end());
				if (const auto* vertices = source->vertices())
				{
					mesh.vertices.reserve(vertices->size());
					for (const ModelVertex* sourceVertex : *vertices)
					{
						if (sourceVertex == nullptr || sourceVertex->bone_indices() == nullptr
							|| sourceVertex->bone_indices()->size() != MAX_BONE_INFLUENCES)
							return false;
						Engine::ModelVertex vertex;
						vertex.position = toEngine(sourceVertex->position());
						vertex.normal = toEngine(sourceVertex->normal());
						vertex.tangent = toEngine(sourceVertex->tangent());
						vertex.bitangent = toEngine(sourceVertex->bitangent());
						vertex.texCoord = toEngine(sourceVertex->tex_coord());
						vertex.color = toEngine(sourceVertex->color());
						vertex.boneWeights = toEngine(sourceVertex->bone_weights());
						std::copy(sourceVertex->bone_indices()->begin(), sourceVertex->bone_indices()->end(),
							vertex.boneIndices.begin());
						if (!validateMeshVertex(vertex))
							return false;
						mesh.vertices.push_back(vertex);
					}
				}
			}
			else
			{
				const auto* vertexData = source->vertex_data();
				const auto* indexData = source->index_data();
				const std::size_t vertexCount = source->vertex_count();
				const std::size_t indexCount = source->index_count();
				if (source->vertices() != nullptr || source->indices() != nullptr
					|| (vertexCount != 0 && vertexData == nullptr)
					|| (indexCount != 0 && indexData == nullptr)
					|| vertexCount > (std::numeric_limits<std::uint32_t>::max)() / sizeof(Engine::ModelVertex)
					|| indexCount > (std::numeric_limits<std::uint32_t>::max)() / sizeof(std::uint32_t)
					|| (source->index_data_compressed() && indexCount % 3 != 0))
				{
					LOG_ERROR("[ModelSerializer] Mesh metadata is invalid: {}", mesh.name);
					return false;
				}

				const std::size_t vertexByteCount = vertexCount * sizeof(Engine::ModelVertex);
				const std::size_t indexByteCount = indexCount * sizeof(std::uint32_t);
				const std::size_t vertexPayloadSize = vertexData != nullptr ? vertexData->size() : 0;
				const std::size_t indexPayloadSize = indexData != nullptr ? indexData->size() : 0;
				if ((vertexCount == 0 && (vertexPayloadSize != 0 || source->vertex_data_compressed()))
					|| (indexCount == 0 && (indexPayloadSize != 0 || source->index_data_compressed()))
					|| (vertexCount != 0 && source->vertex_data_compressed() && vertexPayloadSize == 0)
					|| (indexCount != 0 && source->index_data_compressed() && indexPayloadSize == 0)
					|| (!source->vertex_data_compressed() && vertexPayloadSize != vertexByteCount)
					|| (!source->index_data_compressed() && indexPayloadSize != indexByteCount))
				{
					LOG_ERROR("[ModelSerializer] Mesh payload size does not match its metadata: {}", mesh.name);
					return false;
				}

				try
				{
					mesh.vertices.resize(vertexCount);
					mesh.indices.resize(indexCount);
				}
				catch (const std::bad_alloc&)
				{
					LOG_ERROR("[ModelSerializer] Failed to allocate decoded mesh data: {}", mesh.name);
					return false;
				}
				catch (const std::length_error&)
				{
					LOG_ERROR("[ModelSerializer] Decoded mesh data exceeds supported capacity: {}", mesh.name);
					return false;
				}

				if (vertexCount != 0)
				{
					const int result = source->vertex_data_compressed()
						? meshopt_decodeVertexBuffer(mesh.vertices.data(), vertexCount, sizeof(Engine::ModelVertex),
							vertexData->data(), vertexData->size())
						: 0;
					if (result != 0)
					{
						LOG_ERROR("[ModelSerializer] MeshOptimizer failed to decode mesh vertices: {}", mesh.name);
						return false;
					}
					if (!source->vertex_data_compressed())
						std::memcpy(mesh.vertices.data(), vertexData->data(), vertexByteCount);
					if (!std::all_of(mesh.vertices.begin(), mesh.vertices.end(), validateMeshVertex))
					{
						LOG_ERROR("[ModelSerializer] Decoded mesh contains invalid vertex attributes: {}", mesh.name);
						return false;
					}
				}

				if (indexCount != 0)
				{
					const int result = source->index_data_compressed()
						? meshopt_decodeIndexBuffer(mesh.indices.data(), indexCount, sizeof(std::uint32_t),
							indexData->data(), indexData->size())
						: 0;
					if (result != 0)
					{
						LOG_ERROR("[ModelSerializer] MeshOptimizer failed to decode mesh indices: {}", mesh.name);
						return false;
					}
					if (!source->index_data_compressed())
						std::memcpy(mesh.indices.data(), indexData->data(), indexByteCount);
				}
			}

			for (const std::uint32_t index : mesh.indices)
				if (index >= mesh.vertices.size())
					return false;
			return true;
		}

		bool readMesh(const Mesh* source, MeshResource& mesh, const std::uint32_t assetVersion)
		{
			if (source == nullptr || source->name() == nullptr || !readBounds(source->bounds(), mesh.boundingBox, mesh.boundingSphere))
				return false;
			mesh.name = source->name()->str();
			mesh.verticesInModelSpace = source->vertices_in_model_space();
			if (!decodeMeshData(source, mesh, assetVersion))
				return false;
			if (const auto* subMeshes = source->sub_meshes()) {
				mesh.subMeshes.reserve(subMeshes->size());
				for (const SubMesh* subMesh : *subMeshes) {
					if (subMesh == nullptr)
						return false;
					mesh.subMeshes.push_back({ subMesh->index_start(), subMesh->index_count(), subMesh->material_index() });
				}
			}
			if (const auto* lods = source->lods())
			{
				mesh.lods.reserve(lods->size());
				for (const MeshLod* sourceLod : *lods)
				{
					if (sourceLod == nullptr || sourceLod->sub_meshes() == nullptr)
						return false;
					MeshLodResource& lod = mesh.lods.emplace_back();
					lod.geometricError = sourceLod->geometric_error();
					lod.subMeshes.reserve(sourceLod->sub_meshes()->size());
					for (const SubMesh* subMesh : *sourceLod->sub_meshes())
					{
						if (subMesh == nullptr)
							return false;
						lod.subMeshes.push_back({ subMesh->index_start(), subMesh->index_count(),
							subMesh->material_index() });
					}
				}
			}
			return true;
		}

		bool readSkeleton(const Skeleton* source, SkeletonResource& skeleton)
		{
			if (source == nullptr || source->bones() == nullptr || source->bones()->size() == 0
				|| source->bones()->size() > MAX_SKINNING_BONES)
				return false;
			skeleton.bones.reserve(source->bones()->size());
			for (std::size_t index = 0; index < source->bones()->size(); ++index) {
				const Bone* sourceBone = source->bones()->Get(static_cast<flatbuffers::uoffset_t>(index));
				if (sourceBone == nullptr || sourceBone->name() == nullptr
					|| sourceBone->index() != index || sourceBone->name()->size() == 0
					|| sourceBone->parent_index() < -1
					|| sourceBone->parent_index() >= static_cast<std::int32_t>(index))
					return false;
				Engine::Bone bone;
				bone.index = sourceBone->index();
				bone.name = sourceBone->name()->str();
				bone.parentIndex = sourceBone->parent_index();
				if (!readMatrix(sourceBone->inverse_bind_pose(), bone.inverseBindPose) ||
					!readMatrix(sourceBone->local_bind_transform(), bone.localBindTransform))
					return false;
				if (!skeleton.boneMap.emplace(bone.name, bone.index).second)
					return false;
				skeleton.bones.push_back(std::move(bone));
			}
			return true;
		}

		bool readNode(const ::Engine::Serialization::ModelNode* source, ::Engine::ModelNode& node)
		{
			if (source == nullptr || source->name() == nullptr || !readMatrix(source->local_transform(), node.localTransform))
				return false;
			node.name = source->name()->str();
			node.parentIndex = source->parent_index();
			if (const auto* children = source->children())
				node.children.assign(children->begin(), children->end());
			if (const auto* meshIndices = source->mesh_indices())
				node.meshIndices.assign(meshIndices->begin(), meshIndices->end());
			return true;
		}

		bool validateNodeHierarchy(const std::vector<Engine::ModelNode>& nodes, const std::size_t meshCount)
		{
			if (nodes.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
				return false;

			std::vector<std::uint8_t> childOccurrences(nodes.size(), 0);
			for (std::size_t index = 0; index < nodes.size(); ++index)
			{
				const Engine::ModelNode& node = nodes[index];
				if (node.parentIndex < -1 || node.parentIndex >= static_cast<std::int32_t>(index))
					return false;

				for (const std::uint32_t child : node.children)
				{
					if (child <= index || child >= nodes.size()
						|| nodes[child].parentIndex != static_cast<std::int32_t>(index)
						|| childOccurrences[child] != 0)
						return false;
					childOccurrences[child] = 1;
				}

				for (const std::uint32_t meshIndex : node.meshIndices)
					if (meshIndex >= meshCount)
						return false;
			}

			for (std::size_t index = 0; index < nodes.size(); ++index)
				if ((nodes[index].parentIndex == -1) != (childOccurrences[index] == 0))
					return false;

			return true;
		}

		bool readAnimation(const Animation* source, AnimationResource& animation)
		{
			if (source == nullptr || source->name() == nullptr)
				return false;
			animation.name = source->name()->str();
			animation.duration = source->duration();
			animation.ticksPerSecond = source->ticks_per_second();
			if (!std::isfinite(animation.duration) || animation.duration <= 0.0f
				|| !std::isfinite(animation.ticksPerSecond) || animation.ticksPerSecond <= 0.0f)
				return false;
			if (const auto* channels = source->channels()) {
				animation.channels.reserve(channels->size());
				for (const AnimationChannel* sourceChannel : *channels) {
					if (sourceChannel == nullptr || sourceChannel->node_name() == nullptr
						|| sourceChannel->node_name()->size() == 0)
						return false;
					Engine::AnimationChannel channel;
					channel.nodeName = sourceChannel->node_name()->str();
					if (const auto* positions = sourceChannel->positions()) {
						float previousTime = -1.0f;
						for (const PositionKey* sourceKey : *positions) {
							if (sourceKey == nullptr)
								return false;
							const Vector3 value = toEngine(sourceKey->value());
							const float time = sourceKey->time();
							if (!isFinite(value) || !isValidKeyTime(time, previousTime, animation.duration))
								return false;
							channel.positions.push_back({ value, time });
							previousTime = time;
						}
					}
					if (const auto* rotations = sourceChannel->rotations()) {
						float previousTime = -1.0f;
						for (const RotationKey* sourceKey : *rotations) {
							if (sourceKey == nullptr)
								return false;
							const Vector4 value = toEngine(sourceKey->value());
							const Quaternion rotation(value.x, value.y, value.z, value.w);
							const float time = sourceKey->time();
							if (!isFinite(value) || !isValidRotation(rotation)
								|| !isValidKeyTime(time, previousTime, animation.duration))
								return false;
							channel.rotations.push_back({ rotation, time });
							previousTime = time;
						}
					}
					if (const auto* scales = sourceChannel->scales()) {
						float previousTime = -1.0f;
						for (const ScaleKey* sourceKey : *scales) {
							if (sourceKey == nullptr)
								return false;
							const Vector3 value = toEngine(sourceKey->value());
							const float time = sourceKey->time();
							if (!isFinite(value) || !isValidKeyTime(time, previousTime, animation.duration))
								return false;
							channel.scales.push_back({ value, time });
							previousTime = time;
						}
					}
					animation.channels.push_back(std::move(channel));
				}
			}
			return true;
		}
	}

	bool ModelSerializer::save(const std::filesystem::path& path, const ModelResource& model) const
	{
		flatbuffers::FlatBufferBuilder builder(1024);
		const auto header = CreateFileHeader(builder, CURRENT_SCHEMA_VERSION, CURRENT_MODEL_VERSION, 0);
		std::vector<flatbuffers::Offset<Mesh>> meshes;
		meshes.reserve(model.meshes.size());
		for (const MeshResource& mesh : model.meshes)
		{
			flatbuffers::Offset<Mesh> serializedMesh;
			if (!createMesh(builder, mesh, serializedMesh))
				return false;
			meshes.push_back(serializedMesh);
		}
		bool hasCompleteMaterialBundle = model.materialSlots.size() >= model.materials.size()
			&& model.embeddedMaterials.size() == model.materialSlots.size();
		for (std::size_t index = 0; hasCompleteMaterialBundle && index < model.materialSlots.size(); ++index)
			hasCompleteMaterialBundle = model.embeddedMaterials[index].guid.isValid()
			|| !model.materialSlots[index].defaultMaterialPath.empty();
		if (!hasCompleteMaterialBundle)
		{
			LOG_ERROR("[ModelSerializer] Model material slots must be resolved before saving.");
			return false;
		}
		std::vector<flatbuffers::Offset<ModelMaterialSlot>> materialSlots;
		materialSlots.reserve(model.materialSlots.size());
		for (const Engine::ModelMaterialSlot& slot : model.materialSlots)
		{
			Engine::ModelMaterialSlot relativeSlot = slot;
			if (!relativizeAssetReference(slot.defaultMaterialPath, model.sourcePath, path,
				relativeSlot.defaultMaterialPath))
				return false;
			materialSlots.push_back(createMaterialSlot(builder, relativeSlot));
		}
		std::vector<flatbuffers::Offset<Animation>> animations;
		animations.reserve(model.animations.size());
		for (const AnimationResource& animation : model.animations)
			animations.push_back(createAnimation(builder, animation));
		std::vector<flatbuffers::Offset<ModelNode>> nodes;
		nodes.reserve(model.nodes.size());
		for (const ::Engine::ModelNode& node : model.nodes)
			nodes.push_back(createNode(builder, node));

		const AssetGuid skeletonAssetGuid = toFlat(model.skeletonAssetGuid);
		std::vector<AssetGuid> animationClipGuids;
		animationClipGuids.reserve(model.animationClipGuids.size());
		for (const AssetGUID& guid : model.animationClipGuids)
			animationClipGuids.push_back(toFlat(guid));
		std::vector<flatbuffers::Offset<flatbuffers::String>> animationClipPaths;
		animationClipPaths.reserve(model.animationClipPaths.size());
		for (const std::filesystem::path& clipPath : model.animationClipPaths)
		{
			std::filesystem::path relative;
			if (!relativizeAssetReference(clipPath, model.sourcePath, path, relative))
				return false;
			animationClipPaths.push_back(builder.CreateString(relative.generic_string()));
		}
		std::vector<flatbuffers::Offset<MaterialAssetData>> embeddedMaterials;
		embeddedMaterials.reserve(model.embeddedMaterials.size());
		for (const Engine::MaterialAsset& material : model.embeddedMaterials)
		{
			Engine::MaterialAsset relativeMaterial = material;
			if (!relativizeTextureReferences(relativeMaterial.textures, model.sourcePath, path))
				return false;
			const auto embedded = createEmbeddedMaterial(builder, relativeMaterial, model.sourcePath, path);
			if (embedded.IsNull())
				return false;
			embeddedMaterials.push_back(embedded);
		}

		const auto root = CreateModelFile(builder, header, builder.CreateVector(meshes),
			model.skeleton ? createSkeleton(builder, *model.skeleton) : 0, builder.CreateVector(animations),
			builder.CreateVector(nodes), createBounds(builder, model.boundingBox, model.boundingSphere),
			builder.CreateString(path.filename().generic_string()), builder.CreateVector(materialSlots),
			&skeletonAssetGuid, builder.CreateVectorOfStructs(animationClipGuids),
			builder.CreateVector(animationClipPaths), builder.CreateVector(embeddedMaterials));
		FinishModelFileBuffer(builder, root);
		return FlatBufferWriter{}.saveAtomic(path, std::span<const std::uint8_t>(builder.GetBufferPointer(), builder.GetSize()));
	}

	bool ModelSerializer::load(const std::filesystem::path& path, ModelResource& destination) const
	{
		FlatBufferReader reader;
		if (!reader.open(path))
			return false;
		if (!reader.hasIdentifier("MODL")) {
			LOG_ERROR("FlatBuffers model has an invalid file identifier: {}", path.string());
			return false;
		}
		flatbuffers::Verifier verifier(reader.data(), reader.size());
		if (!VerifyModelFileBuffer(verifier)) {
			LOG_ERROR("FlatBuffers model verification failed: {}", path.string());
			return false;
		}
		const ModelFile* source = GetModelFile(reader.data());
		if (source == nullptr || source->header() == nullptr
			|| source->header()->schema_version() != CURRENT_SCHEMA_VERSION
			|| source->header()->asset_version() < OLDEST_SUPPORTED_MODEL_VERSION
			|| source->header()->asset_version() > CURRENT_MODEL_VERSION ||
			source->bounds() == nullptr) {
			LOG_ERROR("Unsupported or invalid model version: {}", path.string());
			return false;
		}
		ModelResource model;
		if (!readBounds(source->bounds(), model.boundingBox, model.boundingSphere))
			return false;
		model.sourcePath = source->source_path() ? std::filesystem::path(source->source_path()->str()) : std::filesystem::path{};
		if (source->skeleton_asset_guid() != nullptr)
			model.skeletonAssetGuid = toEngine(source->skeleton_asset_guid());
		if (const auto* clipGuids = source->animation_clip_guids())
			for (const AssetGuid* guid : *clipGuids)
				model.animationClipGuids.push_back(toEngine(guid));
		if (const auto* clipPaths = source->animation_clip_paths())
		{
			model.animationClipPaths.reserve(clipPaths->size());
			for (const flatbuffers::String* clipPath : *clipPaths)
			{
				if (clipPath == nullptr)
					return false;
				model.animationClipPaths.emplace_back(clipPath->str());
			}
		}
		if (const auto* meshes = source->meshes()) {
			model.meshes.reserve(meshes->size());
			for (const Mesh* mesh : *meshes) {
				model.meshes.emplace_back();
				if (!readMesh(mesh, model.meshes.back(), source->header()->asset_version()))
					return false;
			}
		}
		if (const auto* materialSlots = source->material_slots()) {
			model.materialSlots.reserve(materialSlots->size());
			for (const ModelMaterialSlot* sourceSlot : *materialSlots) {
				if (sourceSlot == nullptr || sourceSlot->name() == nullptr)
					return false;
				model.materialSlots.push_back({ sourceSlot->name()->str(), toEngine(sourceSlot->default_material_guid()),
					sourceSlot->default_material_path() != nullptr
						? std::filesystem::path(sourceSlot->default_material_path()->str()) : std::filesystem::path{} });
			}
		}
		if (const auto* embeddedMaterials = source->embedded_materials())
		{
			model.embeddedMaterials.reserve(embeddedMaterials->size());
			for (const MaterialAssetData* embeddedMaterial : *embeddedMaterials)
			{
				model.embeddedMaterials.emplace_back();
				if (!readEmbeddedMaterial(embeddedMaterial, model.embeddedMaterials.back(), path,
					source->header()->asset_version() >= 6))
					return false;
			}
		}
		if (source->skeleton() != nullptr) {
			model.skeleton.emplace();
			if (!readSkeleton(source->skeleton(), *model.skeleton))
				return false;
		}
		if (const auto* animations = source->animations()) {
			model.animations.reserve(animations->size());
			for (const Animation* animation : *animations) {
				model.animations.emplace_back();
				if (!readAnimation(animation, model.animations.back()))
					return false;
			}
		}
		if (const auto* nodes = source->nodes()) {
			model.nodes.reserve(nodes->size());
			for (const ::Engine::Serialization::ModelNode* node : *nodes) {
				model.nodes.emplace_back();
				if (!readNode(node, model.nodes.back()))
					return false;
			}
		}
		for (const MeshResource& mesh : model.meshes) {
			for (const SubMeshResource& subMesh : mesh.subMeshes) {
				const std::size_t materialCount = model.materialSlots.size();
				const std::size_t indexStart = subMesh.indexStart;
				if (subMesh.materialIndex >= materialCount || indexStart > mesh.indices.size()
					|| subMesh.indexCount > mesh.indices.size() - indexStart
					|| subMesh.indexCount % 3 != 0)
					return false;
			}
			if (!mesh.lods.empty() && mesh.subMeshes.empty())
				return false;
			float previousGeometricError = 0.0f;
			std::size_t previousLodIndexCount = 0;
			for (const SubMeshResource& subMesh : mesh.subMeshes)
				previousLodIndexCount += subMesh.indexCount;
			for (const MeshLodResource& lod : mesh.lods)
			{
				if (!std::isfinite(lod.geometricError) || lod.geometricError < previousGeometricError
					|| lod.subMeshes.size() != mesh.subMeshes.size())
					return false;
				std::size_t lodIndexCount = 0;
				for (std::size_t index = 0; index < lod.subMeshes.size(); ++index)
				{
					const SubMeshResource& baseSubMesh = mesh.subMeshes[index];
					const SubMeshResource& lodSubMesh = lod.subMeshes[index];
					const std::size_t indexStart = lodSubMesh.indexStart;
					if (lodSubMesh.materialIndex != baseSubMesh.materialIndex || lodSubMesh.indexCount == 0
						|| lodSubMesh.indexCount % 3 != 0 || indexStart > mesh.indices.size()
						|| lodSubMesh.indexCount > mesh.indices.size() - indexStart
						|| lodSubMesh.indexCount > (std::numeric_limits<std::size_t>::max)() - lodIndexCount)
						return false;
					lodIndexCount += lodSubMesh.indexCount;
				}
				if (lodIndexCount >= previousLodIndexCount)
					return false;
				previousGeometricError = lod.geometricError;
				previousLodIndexCount = lodIndexCount;
			}
		}
		if (model.embeddedMaterials.size() != model.materialSlots.size()
			|| (!model.animationClipPaths.empty() && model.animationClipPaths.size() != model.animationClipGuids.size()))
			return false;
		if (!validateNodeHierarchy(model.nodes, model.meshes.size()))
			return false;
		for (const MeshResource& mesh : model.meshes)
		{
			if (model.skeleton.has_value())
			{
				for (const Engine::ModelVertex& vertex : mesh.vertices)
					for (const std::uint16_t boneIndex : vertex.boneIndices)
						if (boneIndex >= model.skeleton->bones.size())
							return false;
			}
		}
		for (Engine::MaterialAsset& material : model.embeddedMaterials)
			if (!resolveTextureReferences(material.textures, path))
				return false;
		for (Engine::ModelMaterialSlot& slot : model.materialSlots)
			if (!resolveAssetReference(slot.defaultMaterialPath, path, slot.defaultMaterialPath))
				return false;
		for (std::filesystem::path& clipPath : model.animationClipPaths)
			if (!resolveAssetReference(clipPath, path, clipPath))
				return false;
		if (!resolveAssetReference(path, {}, model.sourcePath))
			return false;
		destination = std::move(model);
		return true;
	}
}