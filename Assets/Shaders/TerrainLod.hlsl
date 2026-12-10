cbuffer View : register(b0)
{
    float3 camera;
    uint count;
};

struct Candidate
{
    float3 center;
    uint levelCount;
    float3 extents;
    float distance;
    uint2 levels[5];
};

StructuredBuffer<Candidate> candidates : register(t0);
RWByteAddressBuffer commands : register(u0);

[numthreads(64, 1, 1)]
void csMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= count)
        return;
    Candidate candidate = candidates[id.x];
    precise float3 delta = max(abs(camera - candidate.center) - candidate.extents, 0.0f);
    precise float squared = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z;
    precise float threshold = candidate.distance;
    uint level = 0;
    while (level + 1 < candidate.levelCount && squared >= threshold * threshold)
    {
        ++level;
        threshold *= 2.0f;
    }
    uint2 range = candidate.levels[level];
    commands.Store4(id.x * 20, uint4(range.y, 1, range.x, 0));
    commands.Store(id.x * 20 + 16, 0);
}
