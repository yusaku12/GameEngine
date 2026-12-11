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
};

StructuredBuffer<float2> snapshot : register(t0);
StructuredBuffer<uint> influences : register(t1);
RWStructuredBuffer<float2> samples : register(u0);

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
        value += (flattenTarget - current) * influence;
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
