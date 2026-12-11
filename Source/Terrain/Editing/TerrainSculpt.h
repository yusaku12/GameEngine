#pragma once

#include <cstdint>
#include <span>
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

	/**
	 * @brief Applies one bounded brush stamp to normalized height samples.
	 * @param samples Mutable row-major samples from a valid Heightmap.
	 * @param width Number of X samples.
	 * @param height Number of Z samples.
	 * @param mesh Applied terrain dimensions.
	 * @param brush Captured brush settings for the current stroke.
	 * @param centerX Terrain-local brush center X.
	 * @param centerZ Terrain-local brush center Z.
	 * @param flattenTarget Normalized target height captured at stroke start.
	 * @param scratch Reused temporary storage for an immutable brush patch.
	 * @return False on invalid input or allocation failure; no samples are changed on failure.
	 */
	bool applyTerrainSculptStamp(std::span<float> samples, std::uint32_t width, std::uint32_t height,
		const TerrainMeshSettings& mesh, const TerrainSculptBrush& brush, float centerX, float centerZ,
		float flattenTarget, std::vector<float>& scratch, bool& changed) noexcept;
}
