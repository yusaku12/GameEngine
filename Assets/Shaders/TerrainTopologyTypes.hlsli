#ifndef TERRAIN_TOPOLOGY_TYPES
#define TERRAIN_TOPOLOGY_TYPES

struct TerrainChunk
{
    uint2 origin;
    uint2 cells;
    float3 minimum;
    uint indexOffset;
    float3 maximum;
    uint indexCount;
    uint levelCount;
    uint3 padding;
    uint2 levels[5];
};

#endif
