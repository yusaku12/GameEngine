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
};

StructuredBuffer<Sample> heights : register(t0);
RWStructuredBuffer<Candidate> candidates : register(u0);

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
    const float gridX = saturate((x / sizeX + 0.5f) * (width - 1));
    const float gridZ = saturate((z / sizeZ + 0.5f) * (height - 1));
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
