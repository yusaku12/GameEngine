struct Candidate
{
    float x;
    float z;
    float y;
    float normalX;
    float normalY;
    float normalZ;
    float yaw;
    float scale;
    uint valid;
};

struct Sample
{
    float height;
    float y;
};

cbuffer Recipe : register(b0)
{
    uint width;
    uint height;
    uint candidateCount;
    uint seed;
    float sizeX;
    float sizeZ;
    float heightScale;
    float heightOffset;
    float minimumHeight;
    float maximumHeight;
    float minimumSlope;
    float maximumSlope;
    float minimumScale;
    float maximumScale;
    uint padding0;
    uint padding1;
    float minimumSpacing;
    float rootOffset;
    uint maxInstances;
    uint alignToNormal;
    uint bucketCount;
};

StructuredBuffer<Sample> heights : register(t0);
RWStructuredBuffer<Candidate> candidates : register(u0);
RWStructuredBuffer<uint> heads : register(u1);
RWStructuredBuffer<uint> links : register(u2);
RWStructuredBuffer<uint> selected : register(u3);
RWStructuredBuffer<uint> blocks : register(u4);
struct Transform
{
    row_major float4x4 matrix;
};
RWStructuredBuffer<Transform> transforms : register(u5);
RWStructuredBuffer<uint> instanceCount : register(u6);

static const uint EMPTY = 0xffffffff;
groupshared uint prefix[64];

uint hashValue(uint value)
{
    value ^= value >> 16;
    value *= 0x7feb352d;
    value ^= value >> 15;
    value *= 0x846ca68b;
    value ^= value >> 16;
    return value;
}

float randomUnit(uint index, uint stream)
{
    const uint value = hashValue(seed ^ hashValue(index + 0x9e3779b9 * (stream + 1)));
    return ((float)value + 0.5f) * (1.0f / 4294967296.0f);
}

float gridPosition(uint index, uint count, float size)
{
    return ((float)index / (float)(count - 1) - 0.5f) * size;
}

float3 vertex(uint x, uint z)
{
    const float sample = heights[z * width + x].height;
    return float3(gridPosition(x, width, sizeX), heightOffset + sample * heightScale,
        gridPosition(z, height, sizeZ));
}

float3 surfaceNormal(float3 a, float3 b, float3 c)
{
    return normalize(cross(b - a, c - a));
}

[numthreads(64, 1, 1)]
void csMain(uint3 id : SV_DispatchThreadID)
{
    const uint index = id.x;
    if (index >= candidateCount)
        return;

    Candidate candidate = (Candidate)0;
    const float x = (randomUnit(index, 0) - 0.5f) * sizeX;
    const float z = (randomUnit(index, 1) - 0.5f) * sizeZ;
    const float yaw = randomUnit(index, 2) * 6.28318530717958647692f;
    const float scale = lerp(minimumScale, maximumScale, randomUnit(index, 3));
    const float gridX = clamp((x / sizeX + 0.5f) * (width - 1), 0.0f, (float)(width - 1));
    const float gridZ = clamp((z / sizeZ + 0.5f) * (height - 1), 0.0f, (float)(height - 1));
    const uint cellX = min((uint)gridX, width - 2);
    const uint cellZ = min((uint)gridZ, height - 2);
    const float3 a = vertex(cellX, cellZ);
    const float3 b = vertex(cellX + 1, cellZ);
    const float3 c = vertex(cellX, cellZ + 1);
    const float3 d = vertex(cellX + 1, cellZ + 1);
    const float u = saturate((x - a.x) / (b.x - a.x));
    const float v = saturate((z - a.z) / (c.z - a.z));
    const bool firstTriangle = u + v <= 1.0f;
    const float y = firstTriangle
        ? a.y + u * (b.y - a.y) + v * (c.y - a.y)
        : d.y + (1.0f - u) * (c.y - d.y) + (1.0f - v) * (b.y - d.y);
    const float normalizedA = heights[cellZ * width + cellX].height;
    const float normalizedB = heights[cellZ * width + cellX + 1].height;
    const float normalizedC = heights[(cellZ + 1) * width + cellX].height;
    const float normalizedD = heights[(cellZ + 1) * width + cellX + 1].height;
    const float normalizedY = firstTriangle
        ? normalizedA + u * (normalizedB - normalizedA) + v * (normalizedC - normalizedA)
        : normalizedD + (1.0f - u) * (normalizedC - normalizedD)
            + (1.0f - v) * (normalizedB - normalizedD);
    const float3 normal = firstTriangle
        ? surfaceNormal(a, c, b) : surfaceNormal(b, c, d);
    const float slope = acos(clamp(normal.y, -1.0f, 1.0f)) * (180.0f / 3.14159265358979323846f);
    if (normalizedY >= minimumHeight && normalizedY <= maximumHeight
        && slope >= minimumSlope && slope <= maximumSlope)
    {
        candidate.x = x;
        candidate.z = z;
        candidate.y = y;
        candidate.normalX = normal.x;
        candidate.normalY = normal.y;
        candidate.normalZ = normal.z;
        candidate.yaw = yaw;
        candidate.scale = scale;
        candidate.valid = 1;
    }
    candidates[index] = candidate;
}

uint bucket(int2 cell)
{
    return hashValue(asuint(cell.x) ^ hashValue(asuint(cell.y))) & (bucketCount - 1);
}

int2 candidateCell(Candidate candidate)
{
    return (int2)floor(float2(candidate.x, candidate.z) / minimumSpacing);
}

[numthreads(64, 1, 1)]
void csClear(uint3 id : SV_DispatchThreadID)
{
    if (id.x < bucketCount)
        heads[id.x] = EMPTY;
}

[numthreads(64, 1, 1)]
void csHash(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= candidateCount || candidates[id.x].valid == 0)
        return;
    uint previous;
    InterlockedExchange(heads[bucket(candidateCell(candidates[id.x]))], id.x, previous);
    links[id.x] = previous;
}

[numthreads(64, 1, 1)]
void csSelect(uint3 id : SV_DispatchThreadID)
{
    const uint index = id.x;
    if (index >= candidateCount)
        return;
    selected[index] = 0;
    const Candidate candidate = candidates[index];
    if (candidate.valid == 0)
        return;
    const int2 cell = candidateCell(candidate);
    // Earlier valid candidates exclude neighbors even if themselves excluded. No acceptance dependency remains.
    for (int z = -1; z <= 1; ++z)
        for (int x = -1; x <= 1; ++x)
        {
            const int2 neighbor = cell + int2(x, z);
            for (uint other = heads[bucket(neighbor)]; other != EMPTY; other = links[other])
            {
                if (other >= index)
                    continue;
                const Candidate preceding = candidates[other];
                if (any(candidateCell(preceding) != neighbor))
                    continue;
                const float2 delta = float2(candidate.x - preceding.x, candidate.z - preceding.z);
                if (dot(delta, delta) < minimumSpacing * minimumSpacing)
                    return;
            }
        }
    selected[index] = 1;
}

void scanGroup(uint index, uint threadIndex)
{
    prefix[threadIndex] = index < candidateCount ? selected[index] : 0;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 1; stride < 64; stride *= 2)
    {
        const uint preceding = threadIndex >= stride ? prefix[threadIndex - stride] : 0;
        GroupMemoryBarrierWithGroupSync();
        prefix[threadIndex] += preceding;
        GroupMemoryBarrierWithGroupSync();
    }
}

[numthreads(64, 1, 1)]
void csCount(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint threadIndex : SV_GroupIndex)
{
    scanGroup(id.x, threadIndex);
    if (threadIndex == 63)
        blocks[group.x] = prefix[63];
}

[numthreads(1, 1, 1)]
void csScan()
{
    uint total = 0;
    for (uint group = 0; group < (candidateCount + 63) / 64; ++group)
    {
        const uint count = blocks[group];
        blocks[group] = total;
        total += count;
    }
    instanceCount[0] = min(total, maxInstances);
}

[numthreads(64, 1, 1)]
void csEmit(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint threadIndex : SV_GroupIndex)
{
    scanGroup(id.x, threadIndex);
    if (id.x >= candidateCount || selected[id.x] == 0)
        return;
    const uint index = blocks[group.x] + prefix[threadIndex] - 1;
    if (index >= maxInstances)
        return;
    const Candidate candidate = candidates[id.x];
    const float3 up = alignToNormal != 0
        ? float3(candidate.normalX, candidate.normalY, candidate.normalZ) : float3(0, 1, 0);
    float3 right = cross(float3(0, 0, 1), up);
    if (dot(right, right) < 1e-8f)
        right = cross(float3(1, 0, 0), up);
    right = normalize(right);
    const float3 forward = cross(right, up);
    const float3 rotatedRight = right * cos(candidate.yaw) + forward * sin(candidate.yaw);
    const float3 rotatedForward = cross(rotatedRight, up);
    const float3 root = float3(candidate.x, candidate.y, candidate.z) + up * rootOffset;
    Transform transform;
    transform.matrix = float4x4(float4(rotatedRight * candidate.scale, 0),
        float4(up * candidate.scale, 0), float4(rotatedForward * candidate.scale, 0), float4(root, 1));
    transforms[index] = transform;
}
