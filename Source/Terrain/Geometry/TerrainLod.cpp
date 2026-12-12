#include "Pch.h"
#include "Terrain\Geometry\TerrainLod.h"
#include <cmath>
#include "Core\Logging\Logger.h"
#include "Core\Math\MathTypes.h"
#include "Core\Math\Geometry.h"

namespace Engine
{
	bool validateTerrainLodSettings(const TerrainLodSettings& settings)
	{
		if (settings.maxLevel < 1 || settings.maxLevel > 4 || !std::isfinite(settings.distance)
			|| settings.distance < 0.1f || settings.distance > 1000000.0f)
		{
			LOG_ERROR("[TerrainLod] Expected levels 1..4 and a finite distance in 0.1..1000000.");
			return false;
		}
		return true;
	}

	std::uint32_t selectTerrainLod(const TerrainLodSettings& settings, const AABB& bounds,
		const Vector3& camera, const std::uint32_t levelCount) noexcept
	{
		if (!settings.enabled || levelCount <= 1)
			return 0;
		const auto offset = camera - Vector3(bounds.Center);
		const auto delta = Vector3::Max(Vector3(std::abs(offset.x), std::abs(offset.y), std::abs(offset.z))
			- Vector3(bounds.Extents), Vector3::Zero);
		const double squared = static_cast<double>(delta.x) * delta.x + static_cast<double>(delta.y) * delta.y
			+ static_cast<double>(delta.z) * delta.z;
		std::uint32_t level = 0;
		double threshold = settings.distance;
		while (level + 1 < levelCount && level < settings.maxLevel && squared >= threshold * threshold)
		{
			++level;
			threshold *= 2;
		}
		return level;
	}
}
