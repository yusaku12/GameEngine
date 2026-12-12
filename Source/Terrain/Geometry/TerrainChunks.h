#pragma once

#include <cstdint>
#include "Core\Math\Geometry.h"

namespace Engine
{
	/** @brief Applied chunk edge length in grid cells, not vertices or world units. */
	struct TerrainChunkSettings
	{
		std::uint32_t cellsPerChunk = 64;
		friend bool operator==(const TerrainChunkSettings&, const TerrainChunkSettings&) = default;
	};

	/** @brief One row-major chunk; mesh positions and bounds remain in whole-terrain local space. */
	struct TerrainChunk
	{
		std::uint32_t column = 0;
		std::uint32_t row = 0;
		std::uint32_t sampleX = 0;
		std::uint32_t sampleZ = 0;
		std::uint32_t cellsX = 0;
		std::uint32_t cellsZ = 0;
		std::uint32_t meshIndex = 0;
		AABB bounds{};
	};

	/** @brief Validates a chunk edge length of 16..1024 cells; logs invalid settings. */
	bool validateTerrainChunkSettings(const TerrainChunkSettings& settings);

}
