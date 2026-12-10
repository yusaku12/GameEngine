#include "TerrainTopologyTypes.hlsli"
#include "HiZVisibility.hlsli"

cbuffer Reset : register(b0)
{
    uint resetCount;
};

cbuffer HiZ : register(b1)
{
    row_major float4x4 viewProjection;
    float4 viewport;
    uint2 depthSize;
    uint mipCount;
    uint hierarchyDescriptorIndex;
};

struct TerrainView
{
    row_major float4x4 world;
    float4 planes[6];
    float3 camera;
    float distance;
    uint chunkCount;
    uint maxLevel;
    uint lodEnabled;
    uint shadow;
    uint canCull;
    uint3 padding;
};

StructuredBuffer<TerrainChunk> chunks : register(t0);
StructuredBuffer<TerrainView> views : register(t1);
RWByteAddressBuffer commands : register(u0);
RWByteAddressBuffer counts : register(u1);

[numthreads(64, 1, 1)]
void csReset(uint3 id : SV_DispatchThreadID)
{
    if (id.x < resetCount)
        counts.Store4(id.x * 16, uint4(0, 0, 0, 0));
}

bool prepareChunk(uint index, out Candidate bounds, out uint2 range)
{
    bounds = (Candidate)0;
    range = 0;
    TerrainView view = views[0];
    if (index >= view.chunkCount)
        return false;
    TerrainChunk chunk = chunks[index];
    precise float3 localCenter = (chunk.minimum + chunk.maximum) * 0.5f;
    precise float3 localExtents = max(chunk.maximum - localCenter, localCenter - chunk.minimum);
    bounds.center = mul(float4(localCenter, 1), view.world).xyz;
    bounds.extents = abs(view.world[0].xyz) * localExtents.x
        + abs(view.world[1].xyz) * localExtents.y + abs(view.world[2].xyz) * localExtents.z;
    float3 rounding = 0.000008f * (abs(view.world[0].xyz) * (abs(localCenter.x) + localExtents.x)
        + abs(view.world[1].xyz) * (abs(localCenter.y) + localExtents.y)
        + abs(view.world[2].xyz) * (abs(localCenter.z) + localExtents.z) + abs(view.world[3].xyz) + 1);
    bounds.canTest = 1;
    if (view.canCull != 0)
        for (uint plane = 0; plane < 6; ++plane)
        {
            float4 equation = view.planes[plane];
            // Cover FP32 plane/transform rounding; ambiguous boundary chunks remain visible.
            float slack = 0.000008f * (dot(abs(equation.xyz), abs(bounds.center) + bounds.extents) + abs(equation.w) + 1);
            if (dot(equation.xyz, bounds.center) + equation.w + dot(abs(equation.xyz), bounds.extents + rounding) < -slack)
                return false;
        }
    precise float3 delta = max(abs(view.camera - bounds.center) - bounds.extents, 0.0f);
    precise float squared = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z;
    precise float threshold = view.distance;
    uint level = 0;
    if (view.shadow == 0 && view.lodEnabled != 0)
        while (level + 1 < chunk.levelCount && level < view.maxLevel && squared >= threshold * threshold)
        {
            ++level;
            threshold *= 2.0f;
        }
    range = chunk.levels[level];
    range.x += chunk.indexOffset;
    bounds.extents += rounding;
    return true;
}

void appendCommand(uint2 range)
{
    uint destination;
    counts.InterlockedAdd(0, 1, destination);
    commands.Store4(destination * 20, uint4(range.y, 1, range.x, 0));
    commands.Store(destination * 20 + 16, 0);
}

[numthreads(64, 1, 1)]
void csMain(uint3 id : SV_DispatchThreadID)
{
    Candidate bounds;
    uint2 range;
    if (prepareChunk(id.x, bounds, range))
        appendCommand(range);
}

[numthreads(64, 1, 1)]
void csOcclusion(uint3 id : SV_DispatchThreadID)
{
    Candidate bounds;
    uint2 range;
    if (!prepareChunk(id.x, bounds, range))
        return;
    Texture2D<float> hierarchy = ResourceDescriptorHeap[hierarchyDescriptorIndex];
    if (isHiZVisible(bounds, hierarchy, viewProjection, viewport, depthSize, mipCount))
        appendCommand(range);
}
