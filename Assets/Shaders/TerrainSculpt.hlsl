cbuffer Recipe : register(b0)
{
    uint width;
    uint height;
    uint minX;
    uint minZ;
    uint maxX;
    uint maxZ;
    uint mode;
    float sizeX;
    float sizeZ;
    float heightScale;
    float heightOffset;
    float centerX;
    float centerZ;
    float radius;
    float logStrength;
    float falloff;
    float flattenTarget;
    float firstX;
    float firstZ;
    uint captureFlattenTarget;
};

StructuredBuffer<float2> snapshot : register(t0);
StructuredBuffer<uint> influences : register(t1);
RWStructuredBuffer<float2> samples : register(u0);
StructuredBuffer<float2> original : register(t2);
RWByteAddressBuffer validation : register(u1);

float capturedTarget()
{
    float2 grid = saturate(float2(firstX / sizeX + 0.5f, firstZ / sizeZ + 0.5f)) * float2(width - 1, height - 1);
    uint2 cell = min(uint2(grid), uint2(width - 2, height - 2));
    float2 f = grid - float2(cell);
    uint a = cell.y * width + cell.x;
    float ha = original[a].x, hb = original[a + 1].x;
    float hc = original[a + width].x, hd = original[a + width + 1].x;
    return saturate(f.x + f.y <= 1.0f
        ? ha + (hb - ha) * f.x + (hc - ha) * f.y
        : hd + (hc - hd) * (1.0f - f.x) + (hb - hd) * (1.0f - f.y));
}

[numthreads(8, 8, 1)]
void csPrepare(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    uint index = id.y * width + id.x;
    float value = original[index].x;
    precise float y = heightOffset + value * heightScale;
    samples[index] = float2(value, y);
}

[numthreads(8, 8, 1)]
void csCompare(uint3 id : SV_DispatchThreadID)
{
    uint x = minX + id.x, z = minZ + id.y;
    if (x > maxX || z > maxZ)
        return;
    uint index = z * width + x;
    float2 value = snapshot[index];
    precise float y = heightOffset + value.x * heightScale;
    uint flags = value.x != original[index].x ? 0x80000000u : 0u;
    if (!all(isfinite(value)) || value.x < 0.0f || value.x > 1.0f || value.y != y)
        flags |= 4u;
    if (flags != 0)
    {
        uint previous;
        validation.InterlockedOr(0, flags, previous);
    }
}

[numthreads(8, 8, 1)]
void csMain(uint3 id : SV_DispatchThreadID)
{
    const uint x = minX + id.x;
    const uint z = minZ + id.y;
    if (x > maxX || z > maxZ)
        return;
    const uint index = z * width + x;
    const float influence = asfloat(influences[index]);
    if (influence == 0.0f)
        return;
    const float current = samples[index].x;
    float value = current;
    if (mode == 0 || mode == 1)
    {
        value += mode == 0 ? influence : -influence;
    }
    else if (mode == 2)
        value += ((captureFlattenTarget != 0 ? capturedTarget() : flattenTarget) - current) * influence;
    else
    {
        float average = 0.0f;
        for (int dz = -1; dz <= 1; ++dz)
            for (int dx = -1; dx <= 1; ++dx)
            {
                const uint sx = (uint)clamp((int)x + dx, 0, (int)width - 1);
                const uint sz = (uint)clamp((int)z + dz, 0, (int)height - 1);
                const float weight = (dx == 0 ? 2.0f : 1.0f) * (dz == 0 ? 2.0f : 1.0f);
                average += snapshot[sz * width + sx].x * weight;
            }
        value += (average / 16.0f - current) * influence;
    }
    value = saturate(value);
    precise float y = heightOffset + value * heightScale;
    samples[index] = float2(value, y);
}
