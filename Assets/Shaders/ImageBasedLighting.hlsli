float3 iblDirection(float3 direction)
{
    float sine;
    float cosine;
    sincos(imageBasedLight.z, sine, cosine);
    return float3(cosine * direction.x - sine * direction.z, direction.y,
        sine * direction.x + cosine * direction.z);
}

float3 evaluateImageBasedLighting(float3 albedo, float metallic, float roughness,
    float3 f0, float3 normal, float3 viewDirection, float occlusion)
{
    SamplerState iblSampler = SamplerDescriptorHeap[iblSamplerDescriptorIndex];
    TextureCube<float4> iblIrradiance = ResourceDescriptorHeap[iblTextureDescriptorIndices.x];
    TextureCube<float4> iblPrefiltered = ResourceDescriptorHeap[iblTextureDescriptorIndices.y];
    Texture2D<float4> iblBrdf = ResourceDescriptorHeap[iblTextureDescriptorIndices.z];
    const float nDotV = saturate(dot(normal, viewDirection));
    const float3 fresnel = f0 + (max((1.0f - roughness).xxx, f0) - f0)
        * pow(1.0f - nDotV, 5.0f);
    const float3 diffuseWeight = (1.0f - fresnel) * (1.0f - metallic);
    const float3 diffuse = iblIrradiance.SampleLevel(iblSampler, iblDirection(normal), 0).rgb
        * albedo * diffuseWeight * occlusion;
    uint width, height, levels;
    iblPrefiltered.GetDimensions(0, width, height, levels);
    const float3 reflection = reflect(-viewDirection, normal);
    const float3 radiance = iblPrefiltered.SampleLevel(iblSampler, iblDirection(reflection),
        roughness * (levels - 1)).rgb;
    const float2 brdf = iblBrdf.SampleLevel(iblSampler, float2(nDotV, roughness), 0).rg;
    const float specularOcclusion = saturate(pow(nDotV + occlusion, exp2(-16.0f * roughness - 1.0f))
        - 1.0f + occlusion);
    return (diffuse + radiance * (f0 * brdf.x + brdf.y) * specularOcclusion) * imageBasedLight.y;
}
