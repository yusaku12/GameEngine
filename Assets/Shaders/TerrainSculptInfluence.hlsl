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

RWStructuredBuffer<uint> influences : register(u0);

[numthreads(8, 8, 1)]
void csMain(uint3 id : SV_DispatchThreadID)
{
    const uint x = minX + id.x;
    const uint z = minZ + id.y;
    if (x > maxX || z > maxZ)
        return;
    precise float px = ((float)x / (width - 1) - 0.5f) * sizeX;
    precise float pz = ((float)z / (height - 1) - 0.5f) * sizeZ;
    const float2 offset = float2(px - centerX, pz - centerZ);
    const float distanceSquared = dot(offset, offset);
    const float radiusSquared = radius * radius;
    const float edge = distanceSquared <= radiusSquared
        ? max(0.0f, 1.0f - sqrt(distanceSquared / radiusSquared)) : 0.0f;
    uint bits = 0;
    if (edge > 0.0f)
    {
        const float logarithm = log2(edge) * (1.0f + falloff * 4.0f) + logStrength;
        if (logarithm >= 0.0f)
            bits = asuint(1.0f);
        else if (logarithm >= -126.0f)
            bits = asuint(exp2(logarithm));
        else if (logarithm >= -150.0f)
            // Construct subnormals as bits; this transcendental shader uses flush-to-zero.
            bits = (uint)round(exp2(logarithm + 149.0f));
    }
    influences[z * width + x] = bits;
}
