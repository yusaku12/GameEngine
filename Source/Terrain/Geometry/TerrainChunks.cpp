#include "Pch.h"
#include "Terrain\Geometry\TerrainChunks.h"
#include "Core\Logging\Logger.h"

namespace Engine
{
	bool validateTerrainChunkSettings(const TerrainChunkSettings& settings)
	{
		if (settings.cellsPerChunk < 16 || settings.cellsPerChunk > 1024)
		{
			LOG_ERROR("[TerrainChunks] Chunk edge must contain 16..1024 cells.");
			return false;
		}
		return true;
	}
}
