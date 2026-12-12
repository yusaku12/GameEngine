#pragma once

#include <cstdint>

namespace Engine
{
	/**
	 * @brief Seeded hydraulic recipe in grid-cell horizontal units and normalized height units.
	 * @details GPU builds use droplets as rain units, maxLifetime as grid time steps and radius as
	 * the slope stencil radius.
	 */
	struct TerrainErosionSettings
	{
		std::uint32_t seed = 0;
		std::uint32_t droplets = 5000;
		std::uint32_t maxLifetime = 64;
		std::uint32_t radius = 3;
		float inertia = 0.05f;
		float capacity = 4.0f;
		float minSlope = 0.001f;
		float depositRate = 0.3f;
		float erosionRate = 0.3f;
		float evaporation = 0.01f;
		float gravity = 4.0f;
		float initialWater = 1.0f;
		float initialSpeed = 1.0f;

		/** @brief Compares all authoring fields. */
		bool operator==(const TerrainErosionSettings&) const = default;
	};

	/** @brief GPU grid-solver totals; explicit diagnostic readback only, never needed by rendering. */
	struct TerrainGpuErosionBudget
	{
		float eroded = 0, deposited = 0, exported = 0, initialHeight = 0;
		float finalHeight = 0, initialWater = 0, finalWater = 0, lostWater = 0;
	};
	static_assert(sizeof(TerrainGpuErosionBudget) == 32);

	/** @brief Validates finite bounded parameters without allocation; logs invalid recipes. */
	bool validateTerrainErosionSettings(const TerrainErosionSettings& settings);
}
