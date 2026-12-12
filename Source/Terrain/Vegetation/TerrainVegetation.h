#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>
#include "Core\Math\MathTypes.h"

namespace Engine
{
	class DX12Resource;
	struct TerrainMeshSettings;
	inline constexpr std::size_t TERRAIN_VEGETATION_LAYERS = 4;
	inline constexpr std::uint32_t TERRAIN_VEGETATION_MAX_CANDIDATES = 100000;

	/** @brief One seeded static-model scatter recipe, measured in terrain-local units. */
	struct TerrainVegetationLayer
	{
		bool enabled = false;
		std::filesystem::path modelPath;
		std::uint32_t seed = 0;
		float density = 0.01f;
		float minimumSpacing = 1;
		std::uint32_t maxInstances = 5000;
		float minimumHeight = 0, maximumHeight = 1;
		float minimumSlope = 0, maximumSlope = 45;
		float minimumScale = 0.8f, maximumScale = 1.2f;
		float heightOffset = 0;
		bool alignToNormal = false;
		bool castShadows = true;
		/** @brief Compares all applied/draft fields, including model reference. */
		bool operator==(const TerrainVegetationLayer&) const = default;
	};

	/** @brief Opt-in four-layer vegetation. Spacing is enforced independently within each layer. */
	struct TerrainVegetationSettings
	{
		bool enabled = false;
		std::array<TerrainVegetationLayer, TERRAIN_VEGETATION_LAYERS> layers;
		/** @brief Compares complete authoring state. */
		bool operator==(const TerrainVegetationSettings&) const = default;
	};

	/** @brief GPU-evaluated, deterministically ordered surface candidate for one vegetation layer. */
	struct TerrainVegetationCandidate
	{
		float x = 0;
		float z = 0;
		float y = 0;
		float normalX = 0;
		float normalY = 1;
		float normalZ = 0;
		float yaw = 0;
		float scale = 1;
		std::uint32_t valid = 0;
	};
	static_assert(sizeof(TerrainVegetationCandidate) == 36);

	/** @brief Immutable local model transforms; references remain valid across terrain replacement. */
	using TerrainVegetationPlacement = std::array<std::shared_ptr<const std::vector<Matrix>>, TERRAIN_VEGETATION_LAYERS>;

	/** @brief Immutable GPU scatter generation. Count and row-major local matrices remain GPU-resident. */
	struct TerrainGpuVegetationData
	{
		std::shared_ptr<DX12Resource> transforms;
		std::shared_ptr<DX12Resource> count;
		std::uint32_t capacity = 0;
	};

	/** @brief Per-layer GPU placement generations, retained by frame fences when submitted for rendering. */
	using TerrainGpuVegetationPlacement = std::array<std::shared_ptr<const TerrainGpuVegetationData>, TERRAIN_VEGETATION_LAYERS>;

	/**
	 * @brief Validates all recipe fields, including disabled ones; enabled layers require .model/.mdl references.
	 * @param settings Density 0..100 per local XZ area, spacing 0.1..10000, maxInstances 1..25000,
	 * normalized height 0..1, slope 0..90 degrees, scale 0.001..1000, offset -1000..1000.
	 * @param mesh Local dimensions used to enforce the per-layer candidate budget.
	 * @return True for valid settings and candidate counts; logs invalid data.
	 */
	bool validateTerrainVegetation(const TerrainVegetationSettings& settings, const TerrainMeshSettings& mesh);
}
