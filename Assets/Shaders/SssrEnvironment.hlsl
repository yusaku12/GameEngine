TextureCube<float4> sourceEnvironment : register(t0);
RWTexture2DArray<float4> rotatedEnvironment : register(u0);
SamplerState environmentSampler : register(s0);

cbuffer RotationConstants : register(b0)
{
    uint width;
    uint height;
    uint mipLevel;
    float rotation;
};

[numthreads(8, 8, 1)]
void csMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height || id.z >= 6)
        return;
    const float2 uv = (float2(id.xy) + 0.5f) / float2(width, height) * 2.0f - 1.0f;
    float3 direction;
    switch (id.z)
    {
        case 0: direction = float3(1.0f, -uv.y, -uv.x); break;
        case 1: direction = float3(-1.0f, -uv.y, uv.x); break;
        case 2: direction = float3(uv.x, 1.0f, uv.y); break;
        case 3: direction = float3(uv.x, -1.0f, -uv.y); break;
        case 4: direction = float3(uv.x, -uv.y, 1.0f); break;
        default: direction = float3(-uv.x, -uv.y, -1.0f); break;
    }
    float sine, cosine;
    sincos(rotation, sine, cosine);
    direction = float3(cosine * direction.x - sine * direction.z, direction.y,
        sine * direction.x + cosine * direction.z);
    rotatedEnvironment[id] = sourceEnvironment.SampleLevel(environmentSampler, direction, mipLevel);
}
