#include "Pch.h"
#include "Terrain\Geometry\TerrainMeshBuilder.h"
#include "Terrain\Data\Heightmap.h"
#include <cmath>
#include "Core\Logging\Logger.h"

namespace Engine
{
	bool validateTerrainMeshSettings(const TerrainMeshSettings& settings)
	{
		const auto inRange = [](const float value, const float minimum, const float maximum)
			{
				return std::isfinite(value) && value >= minimum && value <= maximum;
			};
		if (!inRange(settings.sizeX, 0.01f, 100000.0f) || !inRange(settings.sizeZ, 0.01f, 100000.0f)
			|| !inRange(settings.heightScale, 0.0f, 100000.0f)
			|| !inRange(settings.heightOffset, -100000.0f, 100000.0f)
			|| !inRange(settings.uvRepeatX, 0.001f, 10000.0f)
			|| !inRange(settings.uvRepeatZ, 0.001f, 10000.0f))
		{
			LOG_ERROR("[Terrain] Invalid mesh dimensions, height range or UV repeats.");
			return false;
		}
		return true;
	}

	bool buildTerrainGridIndices(const std::uint32_t width, const std::uint32_t height,
		std::vector<std::uint32_t>& destination)
	{
		if (width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION)
		{
			LOG_ERROR("[Terrain] Invalid grid dimensions for terrain indices.");
			return false;
		}
		std::vector<std::uint32_t> indices;
		indices.reserve(static_cast<std::size_t>(width - 1) * (height - 1) * 6);
		for (std::uint32_t z = 0; z + 1 < height; ++z)
			for (std::uint32_t x = 0; x + 1 < width; ++x)
			{
				const auto a = z * width + x;
				const auto b = a + 1;
				const auto c = a + width;
				const auto d = c + 1;
				indices.insert(indices.end(), { a, c, b, b, c, d });
			}
		destination = std::move(indices);
		return true;
	}
}
