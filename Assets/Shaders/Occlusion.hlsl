#include "HiZVisibility.hlsli"

cbuffer CullConstants : register(b0)
{
    row_major float4x4 viewProjection;
    float4 viewport;
    uint2 depthSize;
    uint mipCount;
    uint batchOffset;
    uint hierarchyDescriptorIndex;
};

struct Batch
{
    uint first;
    uint instanceCount;
    uint indexCount;
    uint indexStart;
    int baseVertex;
};

StructuredBuffer<Candidate> candidates : register(t1);
ByteAddressBuffer instances : register(t2);
StructuredBuffer<Batch> batches : register(t3);
RWByteAddressBuffer visibleInstances : register(u0);
RWByteAddressBuffer commands : register(u1);
static const uint INSTANCE_STRIDE = 208;

groupshared uint visibleCount;
groupshared uint prefix[64];

[numthreads(64, 1, 1)]
void csMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    Texture2D<float> hierarchy = ResourceDescriptorHeap[hierarchyDescriptorIndex];
    const uint batchIndex = batchOffset + group.x;
    const Batch batch = batches[batchIndex];
    if (lane == 0)
        visibleCount = 0;
    GroupMemoryBarrierWithGroupSync();

    for (uint first = 0; first < batch.instanceCount; first += 64)
    {
        const uint instance = first + lane;
        const uint sourceIndex = batch.first + instance;
        bool visible = false;
        if (instance < batch.instanceCount)
            visible = isHiZVisible(candidates[sourceIndex], hierarchy, viewProjection, viewport, depthSize, mipCount);
        prefix[lane] = visible ? 1 : 0;
        GroupMemoryBarrierWithGroupSync();
        // Stable inclusive scan, independent of wave size and lane scheduling.
        for (uint offset = 1; offset < 64; offset *= 2)
        {
            const uint addend = lane >= offset ? prefix[lane - offset] : 0;
            GroupMemoryBarrierWithGroupSync();
            prefix[lane] += addend;
            GroupMemoryBarrierWithGroupSync();
        }
        if (visible)
        {
            const uint destination = visibleCount + prefix[lane] - 1;
            const uint sourceAddress = sourceIndex * INSTANCE_STRIDE;
            const uint destinationAddress = (batch.first + destination) * INSTANCE_STRIDE;
            for (uint offset = 0; offset < INSTANCE_STRIDE; offset += 16)
                visibleInstances.Store4(destinationAddress + offset, instances.Load4(sourceAddress + offset));
        }
        GroupMemoryBarrierWithGroupSync();
        if (lane == 0)
            visibleCount += prefix[63];
        GroupMemoryBarrierWithGroupSync();
    }
    GroupMemoryBarrierWithGroupSync();

    if (lane == 0)
    {
        const uint address = batchIndex * 24;
        commands.Store4(address, uint4(batch.indexCount, visibleCount, batch.indexStart, asuint(batch.baseVertex)));
        commands.Store2(address + 16, uint2(0, visibleCount != 0 ? 1 : 0));
    }
}
