#pragma once

#include <cstdint>

namespace Engine::Serialization
{
	inline constexpr std::uint32_t CURRENT_CAMERA_COMPONENT_VERSION = 7;
	inline constexpr std::uint32_t CURRENT_POST_PROCESS_OCIO_ASSET_VERSION = 2;
	inline constexpr std::uint32_t CURRENT_POST_PROCESS_PROFILE_VERSION = 6;
	inline constexpr std::uint32_t CURRENT_POST_PROCESS_EFFECT_ASSET_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_PARTICLE_EFFECT_ASSET_VERSION = 17;
	inline constexpr std::uint32_t CURRENT_SCHEMA_VERSION = 1;                             //!< 現在のスキーマバージョン
	inline constexpr std::uint32_t OLDEST_SUPPORTED_MODEL_VERSION = 3;
	inline constexpr std::uint32_t CURRENT_MODEL_VERSION = 5;                              //!< 現在のモデルバージョン
	inline constexpr std::uint32_t CURRENT_SKELETON_VERSION = 1;                           //!< 現在のSkeletonバージョン
	inline constexpr std::uint32_t CURRENT_ANIMATION_CLIP_VERSION = 1;                     //!< 現在のAnimation Clipバージョン
	inline constexpr std::uint32_t CURRENT_ANIMATOR_CONTROLLER_VERSION = 1;                //!< 現在のAnimator Controllerバージョン
	inline constexpr std::uint32_t CURRENT_STATE_MACHINE_ASSET_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_STATE_MACHINE_COMPONENT_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_FOOT_IK_COMPONENT_VERSION = 2;
	inline constexpr std::uint32_t CURRENT_LOOK_AT_COMPONENT_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_AUDIO_COMPONENT_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_RUNTIME_UI_COMPONENT_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_PARTICLE_RIBBON_COMPONENT_VERSION = 2;
	inline constexpr std::uint32_t CURRENT_IMAGE_BASED_LIGHT_COMPONENT_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_POST_PROCESS_VOLUME_COMPONENT_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_SKY_ATMOSPHERE_COMPONENT_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_VOLUMETRIC_CLOUD_COMPONENT_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_VOLUMETRIC_FOG_COMPONENT_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_MATERIAL_VERSION = 4;                           //!< 現在のMaterialバージョン
	inline constexpr std::uint32_t CURRENT_ANIMATOR_COMPONENT_VERSION = 5;                 //!< 現在のAnimator Component payloadバージョン
	inline constexpr std::uint32_t CURRENT_MODEL_RENDERER_COMPONENT_VERSION = 2;           //!< 現在のModel Renderer Component payloadバージョン
	inline constexpr std::uint32_t CURRENT_PHYSICS_COMPONENT_VERSION = 1;                  //!< 現在の物理コンポーネントのペイロードバージョン
	inline constexpr std::uint32_t CURRENT_PHYSICS_MESH_ASSET_VERSION = 1;
	inline constexpr std::uint32_t CURRENT_LIGHT_COMPONENT_VERSION = 4;
	inline constexpr std::uint32_t CURRENT_TERRAIN_COMPONENT_VERSION = 8;
	inline constexpr std::uint32_t CURRENT_PARTICLE_EFFECT_COMPONENT_VERSION = 17;
	inline constexpr std::uint32_t CURRENT_PREFAB_VERSION = 1;                             //!< 現在のPrefabバージョン
	inline constexpr std::uint32_t CURRENT_SCENE_VERSION = 1;                              //!< 現在のSceneバージョン
}