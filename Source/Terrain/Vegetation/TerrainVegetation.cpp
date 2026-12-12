#include "Pch.h"
#include "Terrain\Vegetation\TerrainVegetation.h"
#include "Terrain\Geometry\TerrainMeshBuilder.h"
#include <cmath>
#include "Core\Logging\Logger.h"

namespace Engine
{
	bool validateTerrainVegetation(const TerrainVegetationSettings& settings, const TerrainMeshSettings& mesh)
	{
		if (!validateTerrainMeshSettings(mesh))
			return false;
		const auto range = [](const float value, const float minimum, const float maximum)
			{
				return std::isfinite(value) && value >= minimum && value <= maximum;
			};
		for (const auto& layer : settings.layers)
		{
			auto extension = layer.modelPath.extension().wstring();
			std::transform(extension.begin(), extension.end(), extension.begin(), [](const wchar_t value) { return std::towlower(value); });
			if (!range(layer.density, 0, 100) || !range(layer.minimumSpacing, 0.1f, 10000)
				|| layer.maxInstances < 1 || layer.maxInstances > 25000
				|| !range(layer.minimumHeight, 0, 1) || !range(layer.maximumHeight, layer.minimumHeight, 1)
				|| !range(layer.minimumSlope, 0, 90) || !range(layer.maximumSlope, layer.minimumSlope, 90)
				|| !range(layer.minimumScale, 0.001f, 1000) || !range(layer.maximumScale, layer.minimumScale, 1000)
				|| !range(layer.heightOffset, -1000, 1000)
				|| (settings.enabled && layer.enabled && extension != L".model" && extension != L".mdl"))
			{
				LOG_ERROR("[TerrainVegetation] Invalid layer bounds, density, spacing, count or static model asset path.");
				return false;
			}
			if (settings.enabled && layer.enabled
				&& std::ceil(static_cast<double>(mesh.sizeX) * mesh.sizeZ * layer.density) > TERRAIN_VEGETATION_MAX_CANDIDATES)
			{
				LOG_ERROR("[TerrainVegetation] Candidate budget exceeds {} per layer; reduce density or terrain size.",
					TERRAIN_VEGETATION_MAX_CANDIDATES);
				return false;
			}
		}
		return true;
	}
}
