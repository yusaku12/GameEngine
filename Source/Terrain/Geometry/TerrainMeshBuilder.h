#pragma once

#include <cstdint>
#include <vector>

namespace Engine
{
	/** @brief Local-space terrain dimensions and UV tiling. */
	struct TerrainMeshSettings
	{
		float sizeX = 100.0f;
		float sizeZ = 100.0f;
		float heightScale = 20.0f;
		float heightOffset = 0.0f;
		float uvRepeatX = 1.0f;
		float uvRepeatZ = 1.0f;
		/** @brief Compares all dimension and UV settings. */
		bool operator==(const TerrainMeshSettings&) const = default;
	};

	/**
	 * @brief Validates finite, bounded mesh settings and logs invalid input.
	 * @param settings Local-space dimensions and UV tiling.
	 * @return True for sizes [0.01, 100000], scale [0, 100000], offset [-100000, 100000]
	 * and UV repeats [0.001, 10000].
	 */
	bool validateTerrainMeshSettings(const TerrainMeshSettings& settings);

	/**
	 * @brief Builds row-major +Y-facing grid triangles without reading GPU-generated indices.
	 * @param width Number of X samples, in [2, Heightmap::MAX_DIMENSION].
	 * @param height Number of Z samples, in [2, Heightmap::MAX_DIMENSION].
	 * @param destination Replaced only on success.
	 * @return True on success, false on logged invalid dimensions.
	 * @thread_safety Thread-safe for independent destinations.
	 */
	bool buildTerrainGridIndices(std::uint32_t width, std::uint32_t height,
		std::vector<std::uint32_t>& destination);

}
