#ifndef ENGINE_POST_PROCESS_HLSLI
#define ENGINE_POST_PROCESS_HLSLI

cbuffer PostProcessFrame : register(b0)
{
    float4 sourceViewport;
    float4 targetViewport;
    uint exposureMode;
    uint sourceDescriptorIndex;
    uint secondaryDescriptorIndex;
    uint tertiaryDescriptorIndex;
    uint samplerDescriptorIndex;
    uint pointSamplerDescriptorIndex;
    uint autoExposureDescriptorIndex;
};

float getPostProcessExposure()
{
    return asfloat(exposureMode & 0x7fffffffu);
}

bool shouldApplyToneMapping()
{
    return (exposureMode & 0x80000000u) != 0u;
}

cbuffer PostProcessParameters : register(b1)
{
#ifndef ENGINE_POST_PROCESS_PARAMETER_COUNT
#define ENGINE_POST_PROCESS_PARAMETER_COUNT 11
#endif
    float4 parameters[ENGINE_POST_PROCESS_PARAMETER_COUNT];
};

cbuffer PostProcessAuxiliary : register(b2)
{
    float4 secondaryViewport;
};
struct PostProcessVertex
{
    float4 position : SV_Position;
};

float4 sampleViewport(Texture2D<float4> image, float4 viewport, float2 pixelPosition, float2 sourceOffset)
{
    const float2 uv = (pixelPosition - targetViewport.xy) / targetViewport.zw;
    uint width, height;
    image.GetDimensions(width, height);
    const float2 firstPixel = clamp(ceil(viewport.xy - 0.5f) + 0.5f,
        0.5f, float2(width, height) - 0.5f);
    const float2 lastPixel = min(float2(width, height) - 0.5f,
        // The implicit viewport scissor floors its right/bottom extents.
        max(firstPixel, floor(viewport.xy + viewport.zw) - 0.5f));
    const float2 mappedPosition = all(viewport == targetViewport)
        ? pixelPosition + sourceOffset : viewport.xy + uv * viewport.zw + sourceOffset;
    const float2 samplePosition = clamp(mappedPosition, firstPixel, lastPixel);
    SamplerState sampler = SamplerDescriptorHeap[samplerDescriptorIndex];
    return image.SampleLevel(sampler, samplePosition / float2(width, height), 0);
}

float4 loadInputColor(float2 pixelPosition)
{
    Texture2D<float4> image = ResourceDescriptorHeap[sourceDescriptorIndex];
    if (all(sourceViewport == targetViewport))
        return image.Load(int3(int2(pixelPosition), 0));
    return sampleViewport(image, sourceViewport, pixelPosition, 0);
}

float4 loadInputColorBindless(float2 pixelPosition)
{
    return loadInputColor(pixelPosition);
}

float3 sampleInputOffset(float2 pixelPosition, float2 offset)
{
    Texture2D<float4> image = ResourceDescriptorHeap[sourceDescriptorIndex];
    return sampleViewport(image, sourceViewport, pixelPosition, offset).rgb;
}

float3 sampleInputOffsetBindless(float2 pixelPosition, float2 offset)
{
    return sampleInputOffset(pixelPosition, offset);
}

float4 sampleSecondaryViewport(float4 viewport, float2 pixelPosition, float2 sourceOffset)
{
    Texture2D<float4> image = ResourceDescriptorHeap[secondaryDescriptorIndex];
    return sampleViewport(image, viewport, pixelPosition, sourceOffset);
}

float4 loadSecondaryColor(int3 pixel)
{
    Texture2D<float4> image = ResourceDescriptorHeap[secondaryDescriptorIndex];
    return image.Load(pixel);
}

float4 sampleTertiaryViewport(float4 viewport, float2 pixelPosition, float2 sourceOffset)
{
    Texture2D<float4> image = ResourceDescriptorHeap[tertiaryDescriptorIndex];
    return sampleViewport(image, viewport, pixelPosition, sourceOffset);
}

#endif
