#include "Pch.h"
#include "Terrain\Generation\TerrainErosion.h"
#include <cmath>
#include "Core\Logging\Logger.h"

namespace Engine
{
	bool validateTerrainErosionSettings(const TerrainErosionSettings& settings)
	{
		const auto inRange = [](const float value, const float minimum, const float maximum)
			{
				return std::isfinite(value) && value >= minimum && value <= maximum;
			};
		if (settings.droplets < 1 || settings.droplets > 1000000
			|| settings.maxLifetime < 1 || settings.maxLifetime > 256 || settings.radius < 1 || settings.radius > 8
			|| !inRange(settings.inertia, 0, 1) || !inRange(settings.capacity, 0.01f, 100)
			|| !inRange(settings.minSlope, 0.00001f, 1) || !inRange(settings.depositRate, 0, 1)
			|| !inRange(settings.erosionRate, 0, 1) || !inRange(settings.evaporation, 0, 1)
			|| !inRange(settings.gravity, 0, 100) || !inRange(settings.initialWater, 0.01f, 10)
			|| !inRange(settings.initialSpeed, 0, 10))
		{
			LOG_ERROR("[TerrainErosion] Invalid droplet count, lifetime, radius or finite bounded water/sediment parameters.");
			return false;
		}
		return true;
	}
}
