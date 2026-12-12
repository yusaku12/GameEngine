#include "Pch.h"
#include "Terrain\Generation\TerrainNoise.h"
#include "Terrain\Data\Heightmap.h"
#include <cmath>
#include "Core\Logging\Logger.h"

namespace Engine
{
	bool validateTerrainNoiseSettings(const TerrainNoiseSettings& settings)
	{
		const auto inRange = [](const float value, const float minimum, const float maximum)
			{
				return std::isfinite(value) && value >= minimum && value <= maximum;
			};
		if ((settings.mode != TerrainNoiseMode::Perlin && settings.mode != TerrainNoiseMode::FBM)
			|| settings.width < 2 || settings.width > Heightmap::MAX_DIMENSION
			|| settings.height < 2 || settings.height > Heightmap::MAX_DIMENSION
			|| !inRange(settings.frequency, 0.001f, 1024.0f)
			|| !inRange(settings.offsetX, -100000.0f, 100000.0f)
			|| !inRange(settings.offsetZ, -100000.0f, 100000.0f)
			|| settings.octaves < 1 || settings.octaves > 12
			|| !inRange(settings.persistence, 0.0f, 1.0f)
			|| !inRange(settings.lacunarity, 1.0f, 4.0f))
		{
			LOG_ERROR("[TerrainNoise] Invalid mode, grid dimensions, frequency, offsets or FBM parameters.");
			return false;
		}
		return true;
	}
}
