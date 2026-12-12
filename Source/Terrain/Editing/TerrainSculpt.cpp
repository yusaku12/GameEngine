#include "Pch.h"
#include "Terrain\Editing\TerrainSculpt.h"
#include "Terrain\Data\Heightmap.h"
#include "Core\Logging\Logger.h"
#include <cmath>

namespace Engine
{
	namespace
	{
		std::uint32_t gridCoordinate(const double position, const std::uint32_t count,
			const float size, const bool roundUp) noexcept
		{
			const double coordinate = std::clamp((position / size + 0.5) * (count - 1),
				0.0, static_cast<double>(count - 1));
			return static_cast<std::uint32_t>(roundUp ? std::ceil(coordinate) : std::floor(coordinate));
		}
	}

	bool validateTerrainSculptBrush(const TerrainSculptBrush& brush) noexcept
	{
		if (!std::isfinite(brush.radius) || brush.radius < 0.01f || brush.radius > 100000.0f
			|| !std::isfinite(brush.falloff) || brush.falloff < 0.0f || brush.falloff > 1.0f
			|| !std::isfinite(brush.strength) || brush.strength < 0.0f)
		{
			LOG_ERROR("[TerrainSculpt] Brush radius, strength or falloff is invalid.");
			return false;
		}
		switch (brush.mode)
		{
		case TerrainSculptMode::Raise:
		case TerrainSculptMode::Lower:
			if (brush.strength > 1000.0f)
			{
				LOG_ERROR("[TerrainSculpt] Raise/lower strength must be in [0, 1000] local height units per stamp.");
				return false;
			}
			return true;
		case TerrainSculptMode::Flatten:
		case TerrainSculptMode::Smooth:
			if (brush.strength > 1.0f)
			{
				LOG_ERROR("[TerrainSculpt] Flatten/smooth strength must be in [0, 1].");
				return false;
			}
			return true;
		default:
			LOG_ERROR("[TerrainSculpt] Unknown brush mode.");
			return false;
		}
	}

	bool terrainSculptBounds(const std::uint32_t width, const std::uint32_t height,
		const TerrainMeshSettings& mesh, const TerrainSculptBrush& brush,
		const float centerX, const float centerZ, TerrainSculptBounds& bounds) noexcept
	{
		if (!validateTerrainSculptBrush(brush) || !validateTerrainMeshSettings(mesh)
			|| width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| !std::isfinite(centerX) || !std::isfinite(centerZ)
			|| centerX < -mesh.sizeX * 0.5f || centerX > mesh.sizeX * 0.5f
			|| centerZ < -mesh.sizeZ * 0.5f || centerZ > mesh.sizeZ * 0.5f)
		{
			LOG_ERROR("[TerrainSculpt] Invalid grid, mesh or brush center.");
			return false;
		}
		const double minWorldX = std::max(-static_cast<double>(mesh.sizeX) * 0.5,
			static_cast<double>(centerX) - brush.radius);
		const double maxWorldX = std::min(static_cast<double>(mesh.sizeX) * 0.5,
			static_cast<double>(centerX) + brush.radius);
		const double minWorldZ = std::max(-static_cast<double>(mesh.sizeZ) * 0.5,
			static_cast<double>(centerZ) - brush.radius);
		const double maxWorldZ = std::min(static_cast<double>(mesh.sizeZ) * 0.5,
			static_cast<double>(centerZ) + brush.radius);
		bounds = { gridCoordinate(minWorldX, width, mesh.sizeX, false),
			gridCoordinate(minWorldZ, height, mesh.sizeZ, false),
			gridCoordinate(maxWorldX, width, mesh.sizeX, true),
			gridCoordinate(maxWorldZ, height, mesh.sizeZ, true) };
		return true;
	}
}
