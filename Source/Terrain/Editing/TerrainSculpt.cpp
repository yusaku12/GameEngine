#include "Pch.h"
#include "Terrain\Editing\TerrainSculpt.h"
#include "Terrain\Data\Heightmap.h"
#include "Core\Logging\Logger.h"
#include <cmath>
#include <new>

namespace Engine
{
	namespace
	{
		float gridPosition(const std::uint32_t index, const std::uint32_t count, const float size) noexcept
		{
			return (static_cast<float>(index) / static_cast<float>(count - 1) - 0.5f) * size;
		}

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

	bool applyTerrainSculptStamp(const std::span<float> samples, const std::uint32_t width,
		const std::uint32_t height, const TerrainMeshSettings& mesh, const TerrainSculptBrush& brush,
		const float centerX, const float centerZ, const float flattenTarget, std::vector<float>& scratch,
		bool& changed) noexcept
	{
		changed = false;
		if (!validateTerrainSculptBrush(brush) || !validateTerrainMeshSettings(mesh)
			|| width < 2 || height < 2 || width > Heightmap::MAX_DIMENSION || height > Heightmap::MAX_DIMENSION
			|| samples.size() != static_cast<std::size_t>(width) * height
			|| !std::isfinite(centerX) || !std::isfinite(centerZ)
			|| !std::isfinite(flattenTarget) || flattenTarget < 0.0f || flattenTarget > 1.0f
			|| centerX < -mesh.sizeX * 0.5f || centerX > mesh.sizeX * 0.5f
			|| centerZ < -mesh.sizeZ * 0.5f || centerZ > mesh.sizeZ * 0.5f)
		{
			LOG_ERROR("[TerrainSculpt] Invalid heightmap, mesh, brush center or flatten target.");
			return false;
		}
		if ((brush.mode == TerrainSculptMode::Raise || brush.mode == TerrainSculptMode::Lower)
			&& mesh.heightScale <= 0.0f)
		{
			LOG_ERROR("[TerrainSculpt] Raise/lower requires a positive terrain height scale.");
			return false;
		}
		if (brush.strength == 0.0f)
			return true;

		TerrainSculptBounds bounds;
		if (!terrainSculptBounds(width, height, mesh, brush, centerX, centerZ, bounds))
			return false;
		const auto minX = bounds.minX, maxX = bounds.maxX, minZ = bounds.minZ, maxZ = bounds.maxZ;
		const auto patchMinX = minX > 0 ? minX - 1 : 0;
		const auto patchMaxX = std::min(width - 1, maxX + 1);
		const auto patchMinZ = minZ > 0 ? minZ - 1 : 0;
		const auto patchMaxZ = std::min(height - 1, maxZ + 1);
		const std::size_t patchWidth = patchMaxX - patchMinX + 1;
		const std::size_t patchHeight = patchMaxZ - patchMinZ + 1;
		try
		{
			scratch.resize(patchWidth * patchHeight);
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[TerrainSculpt] Cannot allocate the temporary brush patch.");
			return false;
		}

		for (std::size_t z = 0; z < patchHeight; ++z)
			std::copy_n(samples.begin() + static_cast<std::ptrdiff_t>((patchMinZ + z) * width + patchMinX),
				patchWidth, scratch.begin() + static_cast<std::ptrdiff_t>(z * patchWidth));
		if (!std::ranges::all_of(scratch, [](const float value)
			{ return std::isfinite(value) && value >= 0.0f && value <= 1.0f; }))
		{
			LOG_ERROR("[TerrainSculpt] Heightmap contains invalid samples.");
			return false;
		}

		const auto sourceAt = [&](const std::uint32_t x, const std::uint32_t z)
			{
				const auto clampedX = std::clamp(x, patchMinX, patchMaxX);
				const auto clampedZ = std::clamp(z, patchMinZ, patchMaxZ);
				return scratch[static_cast<std::size_t>(clampedZ - patchMinZ) * patchWidth + clampedX - patchMinX];
			};
		const double radiusSquared = static_cast<double>(brush.radius) * brush.radius;
		const double falloffExponent = 1.0 + static_cast<double>(brush.falloff) * 4.0;
		const double normalizedStrength = brush.mode == TerrainSculptMode::Raise
			|| brush.mode == TerrainSculptMode::Lower
			? static_cast<double>(brush.strength) / mesh.heightScale
			: brush.strength;
		for (std::uint32_t z = minZ; z <= maxZ; ++z)
			for (std::uint32_t x = minX; x <= maxX; ++x)
			{
				const double deltaX = static_cast<double>(gridPosition(x, width, mesh.sizeX)) - centerX;
				const double deltaZ = static_cast<double>(gridPosition(z, height, mesh.sizeZ)) - centerZ;
				const double distanceSquared = deltaX * deltaX + deltaZ * deltaZ;
				if (distanceSquared > radiusSquared)
					continue;
				const double edge = std::max(0.0, 1.0 - std::sqrt(distanceSquared / radiusSquared));
				const double influence = std::pow(edge, falloffExponent);
				const std::size_t index = static_cast<std::size_t>(z) * width + x;
				const double current = scratch[static_cast<std::size_t>(z - patchMinZ) * patchWidth + x - patchMinX];
				double replacement = current;
				switch (brush.mode)
				{
				case TerrainSculptMode::Raise:
					replacement += normalizedStrength * influence;
					break;
				case TerrainSculptMode::Lower:
					replacement -= normalizedStrength * influence;
					break;
				case TerrainSculptMode::Flatten:
					replacement += (flattenTarget - current) * normalizedStrength * influence;
					break;
				case TerrainSculptMode::Smooth:
				{
					double average = 0.0;
					for (int offsetZ = -1; offsetZ <= 1; ++offsetZ)
						for (int offsetX = -1; offsetX <= 1; ++offsetX)
						{
							const auto sampleX = static_cast<std::uint32_t>(std::clamp(
								static_cast<int>(x) + offsetX, 0, static_cast<int>(width) - 1));
							const auto sampleZ = static_cast<std::uint32_t>(std::clamp(
								static_cast<int>(z) + offsetZ, 0, static_cast<int>(height) - 1));
							const double weight = (offsetX == 0 ? 2.0 : 1.0) * (offsetZ == 0 ? 2.0 : 1.0);
							average += sourceAt(sampleX, sampleZ) * weight;
						}
					average /= 16.0;
					replacement += (average - current) * normalizedStrength * influence;
					break;
				}
				default:
					return false;
				}
				const float value = static_cast<float>(std::clamp(replacement, 0.0, 1.0));
				if (samples[index] != value)
				{
					samples[index] = value;
					changed = true;
				}
			}
		return true;
	}
}
