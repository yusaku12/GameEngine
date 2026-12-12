#include "TerrainTopologyTypes.hlsli"

cbuffer Recipe : register(b0)
{
    uint width;
    uint height;
    uint cellsPerChunk;
    uint maxLevel;
    uint lodEnabled;
    uint indexCapacity;
};

ByteAddressBuffer vertices : register(t0);
StructuredBuffer<TerrainChunk> chunks : register(t1);
RWStructuredBuffer<TerrainChunk> outputChunks : register(u0);
RWStructuredBuffer<uint> indices : register(u1);
RWByteAddressBuffer validation : register(u2);

uint axisCount(uint cells, uint step)
{
    return (cells - 3) / step + 2;
}

uint levelSize(uint2 cells, uint level)
{
    if (level == 0)
        return cells.x * cells.y * 6;
    uint2 inner = uint2(axisCount(cells.x, 1u << level), axisCount(cells.y, 1u << level)) - 1;
    return (2 * inner.x * inner.y + 2 * (cells.x + inner.x + cells.y + inner.y)) * 3;
}

uint totalSize(uint2 cells)
{
    uint total = levelSize(cells, 0), previous = total;
    if (lodEnabled == 0 || any(cells <= 2))
        return total;
    for (uint level = 1; level <= maxLevel; ++level)
    {
        uint count = levelSize(cells, level);
        if (count >= previous)
            break;
        total += count;
        previous = count;
    }
    return total;
}

groupshared float3 minima[64];
groupshared float3 maxima[64];
groupshared uint invalidPositions[64];

[numthreads(64, 1, 1)]
void csChunks(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint columns = (width - 2) / cellsPerChunk + 1;
    uint2 coordinate = uint2(group.x % columns, group.x / columns);
    TerrainChunk chunk = (TerrainChunk)0;
    chunk.origin = coordinate * cellsPerChunk;
    chunk.cells = min(cellsPerChunk, uint2(width - 1, height - 1) - chunk.origin);
    uint lastX = (width - 2) % cellsPerChunk + 1;
    uint rowSize = (columns - 1) * totalSize(uint2(cellsPerChunk, cellsPerChunk))
        + totalSize(uint2(lastX, cellsPerChunk));
    chunk.indexOffset = coordinate.y * rowSize
        + coordinate.x * totalSize(uint2(cellsPerChunk, chunk.cells.y));
    chunk.levelCount = 1;
    chunk.levels[0] = uint2(0, levelSize(chunk.cells, 0));
    chunk.indexCount = chunk.levels[0].y;
    if (lodEnabled != 0 && all(chunk.cells > 2))
        for (uint level = 1; level <= maxLevel; ++level)
        {
            uint count = levelSize(chunk.cells, level);
            if (count >= chunk.levels[level - 1].y)
                break;
            chunk.levels[level] = uint2(chunk.indexCount, count);
            chunk.indexCount += count;
            ++chunk.levelCount;
        }
    float3 minimum = asfloat(0x7f7fffff), maximum = -asfloat(0x7f7fffff);
    uint count = (chunk.cells.x + 1) * (chunk.cells.y + 1);
    uint invalid = 0;
    for (uint i = lane; i < count; i += 64)
    {
        uint2 sample = chunk.origin + uint2(i % (chunk.cells.x + 1), i / (chunk.cells.x + 1));
        uint3 positionBits = vertices.Load3((sample.y * width + sample.x) * 96);
        float3 position = asfloat(positionBits);
        invalid |= any((positionBits & 0x7f800000) == 0x7f800000) ? 1 : 0;
        minimum = min(minimum, position);
        maximum = max(maximum, position);
    }
    minima[lane] = minimum;
    maxima[lane] = maximum;
    invalidPositions[lane] = invalid;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 32; stride != 0; stride /= 2)
    {
        if (lane < stride)
        {
            minima[lane] = min(minima[lane], minima[lane + stride]);
            maxima[lane] = max(maxima[lane], maxima[lane + stride]);
            invalidPositions[lane] |= invalidPositions[lane + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (lane == 0)
    {
        chunk.minimum = minima[0];
        chunk.maximum = maxima[0];
        if (invalidPositions[0] != 0 || !all(isfinite(chunk.minimum)) || !all(isfinite(chunk.maximum))
            || any(chunk.minimum > chunk.maximum))
        {
            uint previous;
            validation.InterlockedOr(0, 1, previous);
            chunk.minimum = 1.0;
            chunk.maximum = -1.0;
        }
        outputChunks[group.x] = chunk;
    }
}

uint globalIndex(TerrainChunk chunk, uint2 local)
{
    return (chunk.origin.y + local.y) * width + chunk.origin.x + local.x;
}

void storeTriangle(TerrainChunk chunk, uint address, uint2 a, uint2 b, uint2 c)
{
    int2 ab = int2(b) - int2(a), ac = int2(c) - int2(a);
    bool reverse = ab.y * ac.x - ab.x * ac.y < 0;
    indices[address] = globalIndex(chunk, a);
    indices[address + 1] = globalIndex(chunk, reverse ? c : b);
    indices[address + 2] = globalIndex(chunk, reverse ? b : c);
}

uint innerSample(uint index, uint cells, uint step)
{
    return min(1 + index * step, cells - 1);
}

uint2 stripVertex(uint side, uint coordinate, uint2 cells, bool inner)
{
    if (side < 2)
        return uint2(coordinate, side == 0 ? (inner ? 1 : 0) : cells.y - (inner ? 1 : 0));
    return uint2(side == 2 ? (inner ? 1 : 0) : cells.x - (inner ? 1 : 0), coordinate);
}

[numthreads(64, 1, 1)]
void csIndices(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    TerrainChunk chunk = chunks[group.x];
    uint columns = (width - 2) / cellsPerChunk + 1;
    uint rows = (height - 2) / cellsPerChunk + 1;
    uint2 coordinate = uint2(group.x % columns, group.x / columns);
    uint2 expectedOrigin = coordinate * cellsPerChunk;
    uint2 expectedCells = min(cellsPerChunk, uint2(width - 1, height - 1) - expectedOrigin);
    uint lastX = (width - 2) % cellsPerChunk + 1;
    uint rowSize = (columns - 1) * totalSize(uint2(cellsPerChunk, cellsPerChunk))
        + totalSize(uint2(lastX, cellsPerChunk));
    uint expectedOffset = coordinate.y * rowSize + coordinate.x * totalSize(uint2(cellsPerChunk, expectedCells.y));
    bool valid = all(chunk.origin == expectedOrigin) && all(chunk.cells == expectedCells)
        && all(isfinite(chunk.minimum)) && all(isfinite(chunk.maximum)) && all(chunk.minimum <= chunk.maximum)
        && chunk.indexOffset == expectedOffset && chunk.indexCount == totalSize(expectedCells)
        && chunk.indexOffset <= indexCapacity && chunk.indexCount <= indexCapacity - chunk.indexOffset
        && chunk.levelCount >= 1 && chunk.levelCount <= 5
        && (group.x + 1 != columns * rows || chunk.indexOffset + chunk.indexCount == indexCapacity);
    uint end = 0;
    if (valid)
    {
        for (uint level = 0; level < chunk.levelCount; ++level)
        {
            uint2 range = chunk.levels[level];
            uint expected = levelSize(expectedCells, level);
            if (range.x != end || range.y != expected || range.y == 0
                || range.x > chunk.indexCount || range.y > chunk.indexCount - range.x)
            {
                valid = false;
                break;
            }
            end += range.y;
        }
        valid = valid && end == chunk.indexCount;
    }
    if (!valid)
    {
        if (lane == 0)
        {
            uint previous;
            validation.InterlockedOr(0, 2, previous);
        }
        return;
    }
    uint address = chunk.indexOffset;
    for (uint cell = lane; cell < chunk.cells.x * chunk.cells.y; cell += 64)
    {
        uint2 a = uint2(cell % chunk.cells.x, cell / chunk.cells.x);
        storeTriangle(chunk, address + cell * 6, a, a + uint2(0, 1), a + uint2(1, 0));
        storeTriangle(chunk, address + cell * 6 + 3, a + uint2(1, 0), a + uint2(0, 1), a + 1);
    }
    for (uint level = 1; level < chunk.levelCount; ++level)
    {
        uint step = 1u << level;
        uint2 inner = uint2(axisCount(chunk.cells.x, step), axisCount(chunk.cells.y, step));
        uint2 quads = inner - 1;
        address = chunk.indexOffset + chunk.levels[level].x;
        for (uint cell = lane; cell < quads.x * quads.y; cell += 64)
        {
            uint2 p = uint2(cell % quads.x, cell / quads.x);
            uint2 a = uint2(innerSample(p.x, chunk.cells.x, step), innerSample(p.y, chunk.cells.y, step));
            uint2 d = uint2(innerSample(p.x + 1, chunk.cells.x, step), innerSample(p.y + 1, chunk.cells.y, step));
            storeTriangle(chunk, address + cell * 6, a, uint2(a.x, d.y), uint2(d.x, a.y));
            storeTriangle(chunk, address + cell * 6 + 3, uint2(d.x, a.y), uint2(a.x, d.y), d);
        }
        // The narrow border merge is serial; the interior and full-resolution cells run on all lanes.
        if (lane == 0)
        {
            address += quads.x * quads.y * 6;
            for (uint side = 0; side < 4; ++side)
            {
                uint length = side < 2 ? chunk.cells.x : chunk.cells.y;
                uint innerCount = side < 2 ? inner.x : inner.y;
                uint outer = 0, inside = 0;
                while (outer < length || inside + 1 < innerCount)
                {
                    uint next = innerSample(inside + 1, length, step);
                    bool advance = outer < length && (inside + 1 == innerCount
                        || (outer + 1) * (length - 2) <= (next - 1) * length);
                    storeTriangle(chunk, address, stripVertex(side, outer, chunk.cells, false),
                        stripVertex(side, innerSample(inside, length, step), chunk.cells, true),
                        stripVertex(side, advance ? outer + 1 : next, chunk.cells, !advance));
                    address += 3;
                    if (advance)
                        ++outer;
                    else
                        ++inside;
                }
            }
        }
    }
}
