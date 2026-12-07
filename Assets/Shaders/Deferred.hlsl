// Compiled by DXC with Shader Model 6.x and HLSL 2021.
#include "ColorOutput.hlsli"
struct SceneLight
{
    float4 positionKind;
    float4 colorRange;
    float4 directionInner;
    float4 parameters;
};

struct AtmosphereSun
{
    float4 directionEnabled;
    float4 radiance;
};

cbuffer LightingConstants : register(b4)
{
    row_major float4x4 shadowViewProjection[3];
    float4 cameraPosition;
    float4 shadowOptions;
    float4 shadowSplits;
    float4 shadowCameraForward;
    float4 shadowTexelWorld;
    float4 shadowDepthScale;
    float4 environment;
    float4 imageBasedLight;
    SceneLight lights[32];
    float4 atmosphereOptions;
    float4 atmosphereRayleigh;
    float4 atmosphereMie;
    float4 atmosphereAbsorption;
    float4 atmosphereArtistic;
    float4 atmospherePlanetCenterFromCamera;
    AtmosphereSun atmosphereSuns[2];
    float4 cloudOptions;
    float4 cloudShape;
    float4 cloudCameraFromAnchor;
    float4 fogOptions;
    float4 fogAppearance;
    float4 fogEmissive;
    float4 fogDistances;
    float4 fogSamples;
    float4 lightShaftOptions;
    float4 lightShaftTint;
    float4 lightShaftScreenPosition;
    uint iblSamplerDescriptorIndex;
    uint materialSamplerDescriptorIndex;
    uint shadowSamplerDescriptorIndex;
    uint shadowTextureDescriptorIndex;
    uint4 iblTextureDescriptorIndices;
};

cbuffer DeferredPassConstants : register(b5)
{
    row_major float4x4 inverseViewProjection;
    float4 viewport;
    float4 renderSize;
    float4 backgroundColor;
    float4 clipAndDebug;
    uint4 deferredTextureDescriptorIndices0;
    uint4 deferredTextureDescriptorIndices1;
};

cbuffer ReflectionPassConstants : register(b6)
{
    uint reflectionMode;
    uint reflectionTextureDescriptorIndex;
    uint lightingOutputDescriptorIndex;
};

#include "CascadedShadow.hlsli"
#include "ImageBasedLighting.hlsli"

struct VertexOutput
{
    float4 position : SV_Position;
};

VertexOutput vsMain(uint vertexID : SV_VertexID)
{
    const float2 corner = float2((vertexID << 1) & 2, vertexID & 2);
    VertexOutput output;
    output.position = float4(corner * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return output;
}

bool reconstructWorldPosition(float2 pixelPosition, float depth, out float3 position)
{
    const float2 uv = (pixelPosition - viewport.xy) / max(viewport.zw, 1.0f);
    const float4 clipPosition = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), depth, 1.0f);
    const float4 worldPosition = mul(clipPosition, inverseViewProjection);
    if (!all(isfinite(worldPosition)) || abs(worldPosition.w) <= 0.00001f)
    {
        position = 0.0f;
        return false;
    }
    position = worldPosition.xyz / worldPosition.w;
    return all(isfinite(position));
}

bool intersectSphere(float3 origin, float3 direction, float radius, out float nearDistance, out float farDistance)
{
    const float projection = dot(origin, direction);
    const float discriminant = projection * projection - (dot(origin, origin) - radius * radius);
    if (!isfinite(discriminant) || discriminant < 0.0f)
    {
        nearDistance = 0.0f;
        farDistance = 0.0f;
        return false;
    }
    const float root = sqrt(discriminant);
    nearDistance = -projection - root;
    farDistance = -projection + root;
    return farDistance >= 0.0f;
}

void atmosphereDensity(float3 position, out float rayleighDensity, out float mieDensity, out float ozoneDensity)
{
    const float altitude = max(length(position) - atmosphereOptions.y, 0.0f);
    rayleighDensity = exp(-min(altitude / atmosphereRayleigh.w, 80.0f));
    mieDensity = exp(-min(altitude / atmosphereMie.w, 80.0f));
    ozoneDensity = saturate(1.0f - abs(altitude - 25.0f) / 15.0f);
}

float3 atmosphereTransmittance(float3 origin, float3 direction)
{
    const float groundRadius = atmosphereOptions.y;
    const float radius = length(origin);
    if (!isfinite(radius) || radius < groundRadius)
        return 0.0f;
    const float3 up = origin / radius;
    const float cosineZenith = dot(up, direction);
    const float horizonCosine = -sqrt(max(1.0f - groundRadius * groundRadius / (radius * radius), 0.0f));
    if (cosineZenith <= horizonCosine)
        return 0.0f;
    const float altitude = max(radius - groundRadius, 0.0f);
    const float rayleighDensity = exp(-min(altitude / atmosphereRayleigh.w, 80.0f));
    const float mieDensity = exp(-min(altitude / atmosphereMie.w, 80.0f));
    const float ozoneDensity = saturate(1.0f - abs(altitude - 25.0f) / 15.0f);
    const float rayleighPath = min(atmosphereRayleigh.w / max(cosineZenith, 0.02f),
        sqrt(6.2831853f * groundRadius * atmosphereRayleigh.w));
    const float miePath = min(atmosphereMie.w / max(cosineZenith, 0.02f),
        sqrt(6.2831853f * groundRadius * atmosphereMie.w));
    const float ozonePath = min(15.0f / max(cosineZenith, 0.02f),
        sqrt(6.2831853f * groundRadius * 15.0f));
    const float3 opticalDepth = atmosphereRayleigh.rgb * (rayleighDensity * rayleighPath)
        + (atmosphereMie.x + atmosphereMie.y).xxx * (mieDensity * miePath)
        + atmosphereAbsorption.rgb * atmosphereAbsorption.w * (ozoneDensity * ozonePath);
    return exp(-min(max(opticalDepth, 0.0f), 80.0f));
}

float3 integrateAtmosphere(float3 origin, float3 viewDirection, float maximumDistance,
    out float3 transmittance)
{
    const float groundRadius = atmosphereOptions.y;
    const float outerRadius = groundRadius + atmosphereOptions.z;
    const float cameraRadius = length(origin);
    if (!isfinite(cameraRadius) || cameraRadius < groundRadius)
    {
        transmittance = 1.0f;
        return 0.0f;
    }
    float outerNear;
    float outerFar;
    if (!intersectSphere(origin, viewDirection, outerRadius, outerNear, outerFar))
    {
        transmittance = 1.0f;
        return 0.0f;
    }

    const float start = max(outerNear, 0.0f);
    float end = min(outerFar, maximumDistance);
    float groundNear;
    float groundFar;
    if (intersectSphere(origin, viewDirection, groundRadius, groundNear, groundFar))
    {
        if (groundNear <= start + 0.0001f && groundFar > start)
            end = start;
        else if (groundNear > start && groundNear < end)
            end = groundNear;
    }
    const float segmentLength = max(end - start, 0.0f);
    if (segmentLength <= 0.0f)
    {
        transmittance = 1.0f;
        return 0.0f;
    }

    float3 accumulatedRayleigh = 0.0f;
    float3 accumulatedMie = 0.0f;
    float opticalRayleigh = 0.0f;
    float opticalMie = 0.0f;
    float opticalOzone = 0.0f;
    const float stepLength = segmentLength / 12.0f;
    const float anisotropy = atmosphereMie.z;
    [loop]
    for (uint index = 0; index < 12; ++index)
    {
        const float3 samplePosition = origin + viewDirection * (start + (index + 0.5f) * stepLength);
        float densityRayleigh;
        float densityMie;
        float densityOzone;
        atmosphereDensity(samplePosition, densityRayleigh, densityMie, densityOzone);
        opticalRayleigh += densityRayleigh * stepLength;
        opticalMie += densityMie * stepLength;
        opticalOzone += densityOzone * stepLength;

        const float3 viewOpticalDepth = atmosphereRayleigh.rgb * opticalRayleigh
            + (atmosphereMie.x + atmosphereMie.y).xxx * opticalMie
            + atmosphereAbsorption.rgb * atmosphereAbsorption.w * opticalOzone;
        const float3 viewTransmittance = exp(-min(max(viewOpticalDepth, 0.0f), 80.0f));
        [unroll]
        for (uint sunIndex = 0; sunIndex < 2; ++sunIndex)
        {
            const AtmosphereSun sun = atmosphereSuns[sunIndex];
            if (sun.directionEnabled.w <= 0.0f)
                continue;
            const float3 sunDirection = normalize(sun.directionEnabled.xyz);
            const float cosineSunAngle = dot(viewDirection, sunDirection);
            const float rayleighPhase = 3.0f / (16.0f * 3.14159265f)
                * (1.0f + cosineSunAngle * cosineSunAngle);
            const float mieDenominator = max(1.0f + anisotropy * anisotropy
                - 2.0f * anisotropy * cosineSunAngle, 0.0001f);
            const float miePhase = (1.0f - anisotropy * anisotropy)
                / (4.0f * 3.14159265f * mieDenominator * sqrt(mieDenominator));
            const float3 sunTransmittance = atmosphereTransmittance(samplePosition, sunDirection);
            const float3 incidentRadiance = sun.radiance.rgb * atmosphereArtistic.w * sunTransmittance;
            accumulatedRayleigh += viewTransmittance * incidentRadiance * atmosphereRayleigh.rgb
                * (densityRayleigh * rayleighPhase * stepLength);
            accumulatedMie += viewTransmittance * incidentRadiance * atmosphereMie.x
                * (densityMie * miePhase * stepLength);
        }
    }
    const float3 opticalDepth = atmosphereRayleigh.rgb * opticalRayleigh
        + (atmosphereMie.x + atmosphereMie.y).xxx * opticalMie
        + atmosphereAbsorption.rgb * atmosphereAbsorption.w * opticalOzone;
    transmittance = exp(-min(max(opticalDepth, 0.0f), 80.0f));
    return min(max(accumulatedRayleigh + accumulatedMie, 0.0f), 65504.0f);
}

float3 evaluateAtmosphereSky(float2 pixelPosition)
{
    float3 pointOnRay;
    if (!reconstructWorldPosition(pixelPosition, 0.5f, pointOnRay))
        return backgroundColor.rgb;
    const float3 viewDirection = normalize(pointOnRay - cameraPosition.xyz);
    const float3 planetCenterFromCamera = atmospherePlanetCenterFromCamera.xyz;
    const float3 cameraFromPlanetCenter = -planetCenterFromCamera;
    float3 transmittance;
    float3 radiance = integrateAtmosphere(cameraFromPlanetCenter, viewDirection, 1.0e20f, transmittance);
    const float cosineSunRadius = cos(radians(atmosphereArtistic.z));
    [unroll]
    for (uint sunIndex = 0; sunIndex < 2; ++sunIndex)
    {
        const AtmosphereSun sun = atmosphereSuns[sunIndex];
        if (sun.directionEnabled.w <= 0.0f)
            continue;
        const float cosine = dot(viewDirection, normalize(sun.directionEnabled.xyz));
        const float disk = smoothstep(cosineSunRadius, cos(radians(atmosphereArtistic.z * 0.9f)), cosine);
        radiance += sun.radiance.rgb * atmosphereArtistic.w * atmosphereArtistic.y * disk * transmittance;
    }
    return min(max(radiance, 0.0f), 65504.0f);
}

float cloudHash(float3 cell)
{
    cell = frac(cell * 0.1031f);
    cell += dot(cell, cell.yxz + 33.33f);
    return frac((cell.x + cell.y) * cell.z);
}

float cloudNoise(float3 position)
{
    const float3 cell = floor(position);
    float3 f = frac(position);
    f = f * f * (3.0f - 2.0f * f);
    const float x00 = lerp(cloudHash(cell), cloudHash(cell + float3(1, 0, 0)), f.x);
    const float x10 = lerp(cloudHash(cell + float3(0, 1, 0)), cloudHash(cell + float3(1, 1, 0)), f.x);
    const float x01 = lerp(cloudHash(cell + float3(0, 0, 1)), cloudHash(cell + float3(1, 0, 1)), f.x);
    const float x11 = lerp(cloudHash(cell + float3(0, 1, 1)), cloudHash(cell + float3(1, 1, 1)), f.x);
    return lerp(lerp(x00, x10, f.y), lerp(x01, x11, f.y), f.z);
}

float cloudDensity(float3 position)
{
    const float height = (position.y - cloudOptions.y) / cloudOptions.z;
    if (height <= 0.0f || height >= 1.0f)
        return 0.0f;
    const float3 coordinate = position / cloudShape.z;
    const float noise = cloudNoise(coordinate) * 0.7f + cloudNoise(coordinate * 2.07f + 19.0f) * 0.3f;
    const float profile = smoothstep(0.0f, 0.15f, height) * (1.0f - smoothstep(0.65f, 1.0f, height));
    const float threshold = 1.0f - cloudShape.x;
    return saturate((noise - threshold) * 3.0f) * profile * cloudShape.y;
}

float cloudSunVisibility(float3 position, float3 direction)
{
    if (direction.y <= 0.0f)
        return 0.0f;
    const float distance = min((cloudOptions.y + cloudOptions.z - position.y) / direction.y, 20.0f);
    const float stepLength = max(distance, 0.0f) / 4.0f;
    float opticalDepth = 0.0f;
    [unroll]
    for (uint index = 0; index < 4; ++index)
        opticalDepth += cloudDensity(position + direction * ((index + 0.5f) * stepLength)) * stepLength;
    return exp(-min(opticalDepth, 80.0f));
}

float3 compositeCloud(float3 background, float3 viewDirection, float maximumDistance)
{
    if (cloudOptions.x <= 0.0f || cloudShape.x <= 0.0f || cloudShape.y <= 0.0f)
        return background;
    const float3 origin = cloudCameraFromAnchor.xyz;
    float start = 0.0f;
    float end = min(maximumDistance, cloudOptions.w);
    if (abs(viewDirection.y) < 0.00001f)
    {
        if (origin.y <= cloudOptions.y || origin.y >= cloudOptions.y + cloudOptions.z)
            return background;
    }
    else
    {
        const float a = (cloudOptions.y - origin.y) / viewDirection.y;
        const float b = (cloudOptions.y + cloudOptions.z - origin.y) / viewDirection.y;
        start = max(start, min(a, b));
        end = min(end, max(a, b));
    }
    if (end <= start)
        return background;

    const uint sampleCount = (uint)cloudShape.w;
    const float stepLength = (end - start) / sampleCount;
    float transmittance = 1.0f;
    float3 radiance = 0.0f;
    [loop]
    for (uint index = 0; index < sampleCount; ++index)
    {
        const float3 samplePosition = origin + viewDirection * (start + (index + 0.5f) * stepLength);
        const float density = cloudDensity(samplePosition);
        if (density <= 0.0f)
            continue;
        const float stepTransmittance = exp(-min(density * stepLength, 80.0f));
        float3 incident = 0.15f.xxx;
        [unroll]
        for (uint sunIndex = 0; sunIndex < 2; ++sunIndex)
        {
            const AtmosphereSun sun = atmosphereSuns[sunIndex];
            if (sun.directionEnabled.w <= 0.0f)
                continue;
            const float3 sunDirection = normalize(sun.directionEnabled.xyz);
            const float visibility = cloudSunVisibility(samplePosition, sunDirection);
            const float cosine = dot(viewDirection, sunDirection);
            const float g = 0.6f;
            const float denominator = max(1.0f + g * g - 2.0f * g * cosine, 0.0001f);
            const float phase = (1.0f - g * g) / (4.0f * 3.14159265f * denominator * sqrt(denominator));
            const float3 atmospherePosition = -atmospherePlanetCenterFromCamera.xyz
                + viewDirection * (start + (index + 0.5f) * stepLength)
                    * (cloudCameraFromAnchor.w / atmosphereOptions.w);
            const float3 sunTransmittance = atmosphereOptions.x > 0.0f
                ? atmosphereTransmittance(atmospherePosition, sunDirection) : 1.0f.xxx;
            incident += sun.radiance.rgb * atmosphereArtistic.w * sunTransmittance
                * (visibility * phase + 0.02f * sqrt(visibility));
        }
        radiance += transmittance * (1.0f - stepTransmittance) * incident;
        transmittance *= stepTransmittance;
        if (transmittance < 0.01f)
            break;
    }

    if (atmosphereOptions.x > 0.0f && transmittance < 1.0f)
    {
        float3 atmosphereViewTransmittance;
        const float distanceKm = (start + end) * 0.5f * cloudCameraFromAnchor.w / atmosphereOptions.w;
        const float3 inScattering = integrateAtmosphere(-atmospherePlanetCenterFromCamera.xyz,
            viewDirection, distanceKm, atmosphereViewTransmittance);
        return background * transmittance + radiance * atmosphereViewTransmittance
            + inScattering * (1.0f - transmittance);
    }
    return background * transmittance + radiance;
}

float3 applyVolumetricFog(float3 background, float3 viewDirection, float maximumDistance)
{
    if (fogOptions.x <= 0.0f || fogOptions.y <= 0.0f || fogOptions.w <= 0.0f)
        return background;

    const float startDistance = max(fogDistances.x, 0.0f);
    const float endDistance = min(maximumDistance, fogDistances.z);
    if (endDistance <= startDistance)
        return background;

    const uint sampleCount = clamp((uint)round(fogSamples.x), 4u, 64u);
    const float stepLength = (endDistance - startDistance) / sampleCount;
    const float anisotropy = fogAppearance.w;
    float transmittance = 1.0f;
    float3 inScattering = 0.0f;
    [loop]
    for (uint sampleIndex = 0; sampleIndex < sampleCount; ++sampleIndex)
    {
        const float distance = startDistance + (sampleIndex + 0.5f) * stepLength;
        const float nearFade = fogDistances.y > 0.0f
            ? saturate((distance - startDistance) / fogDistances.y) : 1.0f;
        const float heightDensity = exp(clamp(
            -(cameraPosition.y + viewDirection.y * distance - fogDistances.w) * fogOptions.z,
            -80.0f, 40.0f));
        const float extinction = min(fogOptions.y * fogOptions.w * heightDensity * nearFade, 1.0e20f);
        const float stepTransmittance = exp(-min(extinction * stepLength, 80.0f));
        const float sampleOpacity = 1.0f - stepTransmittance;
        if (sampleOpacity <= 0.0f)
            continue;

        const float3 samplePosition = cameraPosition.xyz + viewDirection * distance;
        float3 incidentRadiance = environment.rgb;
        [loop]
        for (uint lightIndex = 0; lightIndex < min((uint)environment.w, 32u); ++lightIndex)
        {
            const SceneLight light = lights[lightIndex];
            const float scatteringIntensity = light.parameters.z;
            if (scatteringIntensity <= 0.0f)
                continue;

            float3 directionToLight = -light.directionInner.xyz;
            float attenuation = 1.0f;
            if (light.positionKind.w != 0.0f)
            {
                const float3 lightOffset = light.positionKind.xyz - samplePosition;
                const float lightDistance = length(lightOffset);
                if (light.colorRange.w <= 0.0f || lightDistance >= light.colorRange.w)
                    continue;
                directionToLight = lightOffset / max(lightDistance, 0.0001f);
                const float rangeFade = saturate(1.0f - pow(lightDistance / light.colorRange.w, 4.0f));
                attenuation = rangeFade * rangeFade / max(lightDistance * lightDistance, 1.0f);
                if (light.positionKind.w == 2.0f)
                {
                    const float cone = dot(-directionToLight, light.directionInner.xyz);
                    attenuation *= smoothstep(light.parameters.x, light.directionInner.w, cone);
                }
            }

            const float phaseDenominator = max(1.0f + anisotropy * anisotropy
                - 2.0f * anisotropy * dot(viewDirection, directionToLight), 0.0001f);
            const float phase = (1.0f - anisotropy * anisotropy)
                / (4.0f * 3.14159265f * phaseDenominator * sqrt(phaseDenominator));
            const float visibility = light.parameters.y != 0.0f
                ? shadowVisibility(samplePosition, directionToLight) : 1.0f;
            incidentRadiance += light.colorRange.rgb * attenuation * scatteringIntensity
                * (phase * 12.5663706f) * visibility;
        }

        const float3 sourceRadiance = fogEmissive.rgb + fogAppearance.rgb * incidentRadiance;
        inScattering += transmittance * sampleOpacity * sourceRadiance;
        transmittance *= stepTransmittance;
        if (transmittance <= 1.0f - fogEmissive.w)
            break;
    }

    const float opacity = min(1.0f - transmittance, fogEmissive.w);
    const float radianceScale = (1.0f - transmittance) > 0.00001f
        ? opacity / (1.0f - transmittance) : 0.0f;
    return min(max(background * (1.0f - opacity) + inScattering * radianceScale, 0.0f), 65504.0f);
}

float3 evaluateLighting(float3 position, float3 albedo, float3 normal, float4 material,
    float3 emission, uint lightMask, float screenOcclusion, int2 pixel, bool receiveReflection)
{
    SamplerState iblSampler = SamplerDescriptorHeap[iblSamplerDescriptorIndex];
    Texture2D<float4> reflectionTexture = ResourceDescriptorHeap[reflectionTextureDescriptorIndex];
    TextureCube<float4> iblPrefiltered = ResourceDescriptorHeap[iblTextureDescriptorIndices.y];
    Texture2D<float4> iblBrdf = ResourceDescriptorHeap[iblTextureDescriptorIndices.z];
    const float metallic = saturate(material.x);
    const float roughness = saturate(material.y);
    const float occlusion = saturate(material.z) * screenOcclusion;
    const float specularValue = saturate(material.w);
    const float3 viewOffset = cameraPosition.xyz - position;
    const float3 viewDirection = viewOffset / max(length(viewOffset), 0.0001f);
    const float dielectricF0 = 0.08f * specularValue;
    const float3 f0 = lerp(dielectricF0.xxx, albedo, metallic);
    const float roughnessSquared = pow(max(roughness, 0.04f), 4.0f);
    float3 color = 0.0f;
    if (reflectionMode != 1u)
    {
        color = imageBasedLight.x > 0.0f
            ? evaluateImageBasedLighting(albedo, metallic, roughness, f0, normal, viewDirection, occlusion)
            : albedo * environment.rgb * occlusion;
        if (receiveReflection && roughness * roughness < 0.2f)
        {
            const float nDotV = saturate(dot(normal, viewDirection));
            const float2 brdf = iblBrdf.SampleLevel(iblSampler, float2(nDotV, roughness), 0).rg;
            const float specularOcclusion = saturate(pow(nDotV + occlusion, exp2(-16.0f * roughness - 1.0f))
                - 1.0f + occlusion);
            float3 radiance = reflectionTexture.Load(int3(pixel, 0)).rgb;
            if (imageBasedLight.x > 0.0f)
            {
                uint width, height, levels;
                iblPrefiltered.GetDimensions(0, width, height, levels);
                const float3 direction = reflect(-viewDirection, normal);
                radiance -= iblPrefiltered.SampleLevel(iblSampler, iblDirection(direction),
                    roughness * (levels - 1)).rgb * imageBasedLight.y;
            }
            color += radiance * (f0 * brdf.x + brdf.y) * specularOcclusion;
        }
    }

    while (lightMask != 0u)
    {
        const uint index = firstbitlow(lightMask);
        lightMask &= lightMask - 1u;
        const SceneLight light = lights[index];
        float3 direction = -light.directionInner.xyz;
        float attenuation = 1.0f;
        if (light.positionKind.w != 0.0f)
        {
            const float3 offset = light.positionKind.xyz - position;
            const float distance = length(offset);
            if (light.colorRange.w <= 0.0f || distance >= light.colorRange.w)
                continue;
            direction = offset / max(distance, 0.0001f);
            const float fade = saturate(1.0f - pow(distance / light.colorRange.w, 4.0f));
            attenuation = fade * fade / max(distance * distance, 1.0f);
            if (light.positionKind.w == 2.0f)
                attenuation *= smoothstep(light.parameters.x, light.directionInner.w,
                    dot(-direction, light.directionInner.xyz));
        }

        const float nDotL = saturate(dot(normal, direction));
        if (nDotL <= 0.0f)
            continue;
        const float nDotV = max(saturate(dot(normal, viewDirection)), 0.001f);
        const float3 halfOffset = direction + viewDirection;
        const float3 halfVector = halfOffset / max(length(halfOffset), 0.0001f);
        const float nDotH = saturate(dot(normal, halfVector));
        const float denominator = nDotH * nDotH * (roughnessSquared - 1.0f) + 1.0f;
        const float distribution = roughnessSquared
            / max(3.14159265f * denominator * denominator, 0.00001f);
        const float k = pow(roughness + 1.0f, 2.0f) / 8.0f;
        const float geometry = nDotV / (nDotV * (1.0f - k) + k)
            * nDotL / max(nDotL * (1.0f - k) + k, 0.0001f);
        const float3 fresnel = f0 + (1.0f - f0)
            * pow(1.0f - saturate(dot(viewDirection, halfVector)), 5.0f);
        const float3 specular = distribution * geometry * fresnel
            / max(4.0f * nDotV * nDotL, 0.001f);
        const float3 diffuse = (1.0f - fresnel) * (1.0f - metallic) * albedo / 3.14159265f;
        const float visibility = light.parameters.y != 0.0f
            ? shadowVisibility(position, normal) : 1.0f;
        color += (diffuse + specular) * light.colorRange.rgb * nDotL * attenuation * visibility;
    }

    return color + emission;
}

float4 evaluateDeferredLighting(float2 pixelPosition, uint lightMask)
{
    const int2 pixel = int2(pixelPosition);
    Texture2D<float4> albedoTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices0.x];
    Texture2D<float4> normalTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices0.y];
    Texture2D<float4> materialTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices0.z];
    Texture2D<float4> emissionTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices0.w];
    Texture2D<float> depthTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices1.x];
    Texture2D<float> cacaoTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices1.y];
    const float depth = depthTexture.Load(int3(pixel, 0));
    if (!isfinite(depth) || depth < 0.0f || depth >= 1.0f)
    {
        if (reflectionMode == 1u)
            return 0.0f;
        if (renderSize.z <= 0.0f)
            return backgroundColor;

        float3 sky = backgroundColor.rgb;
        if (imageBasedLight.x > 0.0f && imageBasedLight.w > 0.0f)
        {
            SamplerState iblSampler = SamplerDescriptorHeap[iblSamplerDescriptorIndex];
            TextureCube<float4> iblEnvironment = ResourceDescriptorHeap[iblTextureDescriptorIndices.w];
            float3 nearPoint;
            float3 skyPoint;
            if (reconstructWorldPosition(pixelPosition, 0.0f, nearPoint)
                && reconstructWorldPosition(pixelPosition, 0.5f, skyPoint))
                sky = iblEnvironment.SampleLevel(iblSampler,
                    iblDirection(normalize(skyPoint - nearPoint)), 0).rgb * imageBasedLight.y;
        }
        else if (atmosphereOptions.x > 0.0f)
            sky = evaluateAtmosphereSky(pixelPosition);
        float3 pointOnRay;
        if (reconstructWorldPosition(pixelPosition, 0.5f, pointOnRay))
        {
            const float3 viewDirection = normalize(pointOnRay - cameraPosition.xyz);
            if (cloudOptions.x > 0.0f)
                sky = compositeCloud(sky, viewDirection, cloudOptions.w);
            sky = applyVolumetricFog(sky, viewDirection, fogDistances.z);
        }
        return float4(clamp(sky, 0.0f, 65504.0f), backgroundColor.a);
    }

    float3 position;
    if (!reconstructWorldPosition(pixelPosition, depth, position))
        return backgroundColor;
    const float4 packedNormal = normalTexture.Load(int3(pixel, 0));
    const float normalLength = length(packedNormal.xyz);
    if (!all(isfinite(position)) || !all(isfinite(packedNormal.xyz)) || normalLength <= 0.0001f)
        return backgroundColor;
    const float3 normal = packedNormal.xyz / normalLength;
    const float4 albedo = albedoTexture.Load(int3(pixel, 0));
    const float4 material = materialTexture.Load(int3(pixel, 0));
    const float3 emission = emissionTexture.Load(int3(pixel, 0)).rgb;
    const float screenOcclusion = renderSize.w > 0.0f ? saturate(cacaoTexture.Load(int3(pixel, 0))) : 1.0f;
    float3 result = evaluateLighting(position, albedo.rgb, normal, material, emission, lightMask, screenOcclusion,
        pixel, reflectionMode == 2u && packedNormal.w > 0.5f);
    if (reflectionMode == 1u)
        return float4(clamp(result, 0.0f, 65504.0f), albedo.a);
    if (atmosphereOptions.x > 0.0f)
    {
        const float3 worldOffset = position - cameraPosition.xyz;
        const float distanceKm = length(worldOffset) / max(atmosphereOptions.w, 0.0001f)
            * atmosphereArtistic.x;
        const float3 viewDirection = normalize(worldOffset);
        const float3 cameraFromPlanetCenter = -atmospherePlanetCenterFromCamera.xyz;
        const float3 rayOrigin = cameraFromPlanetCenter;
        float3 transmittance;
        const float3 inScattering = integrateAtmosphere(rayOrigin, viewDirection, distanceKm, transmittance);
        result = result * transmittance + inScattering;
    }
    const float3 offset = position - cameraPosition.xyz;
    const float distance = length(offset);
    if (renderSize.z > 0.0f && cloudOptions.x > 0.0f && distance > 0.0001f)
    {
        result = compositeCloud(result, offset / distance, distance / cloudCameraFromAnchor.w);
    }
    if (distance > 0.0001f)
        result = applyVolumetricFog(result, offset / distance, distance);
    return float4(clamp(result, 0.0f, 65504.0f), albedo.a);
}

groupshared float3 tileMinimum[64];
groupshared float3 tileMaximum[64];
groupshared uint tileLightMask;

bool isDeferredPixel(uint2 pixel)
{
    const float2 pixelPosition = float2(pixel) + 0.5f;
    // Match the rasterizer's 8-bit subpixel snapping and viewport clipping.
    const float2 rasterOrigin = round(viewport.xy * 256.0f) / 256.0f;
    return all(pixel < (uint2)renderSize.xy) && all(pixelPosition >= rasterOrigin)
        && all(pixel < (uint2)floor(viewport.xy + viewport.zw));
}

[numthreads(8, 8, 1)]
void csLighting(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    Texture2D<float> depthTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices1.x];
    RWTexture2D<float4> lightingOutput = ResourceDescriptorHeap[lightingOutputDescriptorIndex];
    const bool activePixel = isDeferredPixel(id.xy);
    const uint lightCount = min((uint)environment.w, 32u);
    uint lightMask = lightCount == 32u ? 0xffffffffu : (1u << lightCount) - 1u;
    if (lightCount >= 16u)
    {
        // All lanes, including pixels outside the viewport, must reach every group barrier.
        float3 position = 0.0f;
        bool surface = false;
        if (activePixel)
        {
            const float depth = depthTexture.Load(int3(id.xy, 0));
            surface = isfinite(depth) && depth >= 0.0f && depth < 1.0f
                && reconstructWorldPosition(float2(id.xy) + 0.5f, depth, position);
        }
        tileMinimum[lane] = surface ? position : 3.402823466e+38f;
        tileMaximum[lane] = surface ? position : -3.402823466e+38f;
        if (lane == 0u)
            tileLightMask = 0u;
        GroupMemoryBarrierWithGroupSync();

        [unroll]
        for (uint stride = 32u; stride > 0u; stride >>= 1u)
        {
            if (lane < stride)
            {
                tileMinimum[lane] = min(tileMinimum[lane], tileMinimum[lane + stride]);
                tileMaximum[lane] = max(tileMaximum[lane], tileMaximum[lane + stride]);
            }
            GroupMemoryBarrierWithGroupSync();
        }

        if (lane < lightCount && all(tileMinimum[0] <= tileMaximum[0]))
        {
            const SceneLight light = lights[lane];
            bool intersects = true;
            if (light.positionKind.w != 0.0f && all(isfinite(light.positionKind.xyz))
                && isfinite(light.colorRange.w))
            {
                const float3 extent = max(abs(tileMinimum[0]), abs(tileMaximum[0]));
                // Expand the range conservatively to account for world-space rounding.
                const float3 tolerance = max(max(extent, abs(light.positionKind.xyz)) * 0.000001f, 0.00001f);
                const float3 radius = max(light.colorRange.w, 0.0f) + tolerance;
                intersects = all(light.positionKind.xyz >= tileMinimum[0] - radius)
                    && all(light.positionKind.xyz <= tileMaximum[0] + radius);
            }
            if (intersects)
                InterlockedOr(tileLightMask, 1u << lane);
        }
        GroupMemoryBarrierWithGroupSync();
        lightMask = tileLightMask;
    }

    if (!activePixel)
        return;
    lightingOutput[id.xy] = evaluateDeferredLighting(float2(id.xy) + 0.5f, lightMask);
}

float4 psDebug(VertexOutput input) : SV_Target0
{
    Texture2D<float4> albedoTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices0.x];
    Texture2D<float4> normalTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices0.y];
    Texture2D<float4> materialTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices0.z];
    Texture2D<float4> emissionTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices0.w];
    Texture2D<float> depthTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices1.x];
    Texture2D<float> cacaoTexture = ResourceDescriptorHeap[deferredTextureDescriptorIndices1.y];
    const int2 pixel = int2(input.position.xy);
    const uint debugView = (uint)clipAndDebug.z;
    if (debugView == 10u)
    {
        const float depth = depthTexture.Load(int3(pixel, 0));
        const float visibility = renderSize.w > 0.0f && depth < 1.0f
            ? saturate(cacaoTexture.Load(int3(pixel, 0))) : 1.0f;
        return float4(encodeSrgb(visibility.xxx), 1.0f);
    }
    if (debugView == 1u)
    {
        const float4 albedo = albedoTexture.Load(int3(pixel, 0));
        return float4(encodeSrgb(albedo.rgb), albedo.a);
    }
    if (debugView == 2u)
    {
        const float depth = depthTexture.Load(int3(pixel, 0));
        const float3 normal = normalTexture.Load(int3(pixel, 0)).xyz;
        if (depth >= 1.0f || !all(isfinite(normal)) || dot(normal, normal) <= 0.0001f)
            return float4(0.0f, 0.0f, 0.0f, 1.0f);
        return float4(encodeSrgb(normalize(normal) * 0.5f + 0.5f), 1.0f);
    }
    if (debugView >= 3u && debugView <= 5u)
    {
        const float4 material = materialTexture.Load(int3(pixel, 0));
        const float channel = debugView == 3u ? material.x : debugView == 4u ? material.y : material.z;
        return float4(encodeSrgb(channel.xxx), 1.0f);
    }
    if (debugView == 6u)
        return float4(encodeSrgb(emissionTexture.Load(int3(pixel, 0)).rgb), 1.0f);
    if (debugView == 7u)
    {
        const float depth = depthTexture.Load(int3(pixel, 0));
        const float nearClip = max(clipAndDebug.x, 0.0001f);
        const float farClip = max(clipAndDebug.y, nearClip + 0.0001f);
        const float linearDepth = nearClip * farClip / max(farClip - depth * (farClip - nearClip), 0.0001f);
        const float visibleDepth = saturate(linearDepth / farClip);
        return float4(encodeSrgb(visibleDepth.xxx), 1.0f);
    }
    if (debugView == 9u)
    {
        const float specular = materialTexture.Load(int3(pixel, 0)).w;
        return float4(encodeSrgb(specular.xxx), 1.0f);
    }
    if (debugView == 8u)
    {
        if (shadowOptions.x == 0.0f)
            return float4(1.0f, 1.0f, 1.0f, 1.0f);
        const float2 uv = (input.position.xy - viewport.xy) / max(viewport.zw, 1.0f);
        Texture2DArray<float> shadowTexture = ResourceDescriptorHeap[shadowTextureDescriptorIndex];
        uint width, height, layers;
        shadowTexture.GetDimensions(width, height, layers);
        if (width == 0u || height == 0u || layers == 0u || !all(isfinite(uv)))
            return float4(1.0f, 1.0f, 1.0f, 1.0f);
        const uint2 shadowPixel = min(uint2(saturate(uv) * float2(width, height)),
            uint2(width - 1u, height - 1u));
        const uint cascade = min((uint)max(clipAndDebug.w, 0.0f), layers - 1u);
        const float shadowDepth = shadowTexture.Load(int4(shadowPixel, cascade, 0));
        return float4(encodeSrgb(shadowDepth.xxx), 1.0f);
    }
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
}
