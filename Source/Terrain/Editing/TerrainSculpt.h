#pragma once

#include <cstdint>
#include <vector>
#include "Terrain\Geometry\TerrainMeshBuilder.h"

namespace Engine
{
	enum class TerrainSculptMode : std::uint8_t
	{
		Raise,
		Lower,
		Flatten,
		Smooth
	};

	/** @brief Terrain-local brush controls; falloff 0 is linear and 1 is strongly center-weighted. */
	struct TerrainSculptBrush
	{
		TerrainSculptMode mode = TerrainSculptMode::Raise;
		float radius = 5.0f;
		float strength = 1.0f;
		float falloff = 0.5f;
	};

	/** @brief One local-space stamp center. */
	struct TerrainSculptPoint
	{
		float x = 0;
		float z = 0;
	};

	/** @brief Brush and ordered stamp centers captured for a background GPU stroke. */
	struct TerrainSculptStroke
	{
		TerrainSculptBrush brush;
		float flattenTarget = 0;
		/** @brief Capture the normalized surface at the first stamp on GPU instead of using flattenTarget. */
		bool captureFlattenTarget = false;
		std::vector<TerrainSculptPoint> points;
	};

	/** @brief Inclusive grid-sample bounds of a brush stamp. */
	struct TerrainSculptBounds
	{
		std::uint32_t minX = 0, minZ = 0, maxX = 0, maxZ = 0;
	};

	/**
	 * @brief Validates brush controls and mode-specific strength ranges.
	 * @return True when values are finite and suitable for a sculpt stroke.
	 */
	bool validateTerrainSculptBrush(const TerrainSculptBrush& brush) noexcept;

	/**
	 * @brief Computes conservative inclusive sample bounds for a validated local-space brush stamp.
	 * @param width Number of X samples.
	 * @param height Number of Z samples.
	 * @param mesh Applied terrain dimensions.
	 * @param brush Validated brush controls.
	 * @param centerX Terrain-local center X.
	 * @param centerZ Terrain-local center Z.
	 * @param bounds Replaced only on success.
	 * @return False on logged invalid input; output remains unchanged.
	 * @thread_safety Safe for independent output values.
	 */
	bool terrainSculptBounds(std::uint32_t width, std::uint32_t height, const TerrainMeshSettings& mesh,
		const TerrainSculptBrush& brush, float centerX, float centerZ, TerrainSculptBounds& bounds) noexcept;

}
