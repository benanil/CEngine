// Sky image based lighting shared by the sky environment passes and the forward shaders.
// SkyEnvironment: plain equirect sky radiance (azimuth on u, elevation on v, +y up) with
// SKY_ENV_MIP_COUNT box filtered mips, the roughness picks the mip. SkyIrradiance: the same
// mapping, cosine convolved, sampled with the normal for the diffuse ambient.
// no cbuffer or resource dependencies, the caller passes the textures.
#ifndef SKY_ENVIRONMENT_HLSL
#define SKY_ENVIRONMENT_HLSL

#include "../Include/RenderLimits.h"

#define SKY_ENV_PI 3.14159265f

float2 SkyEnvUV(float3 dir)
{
    float u = atan2(dir.x, dir.z) * (0.5f / SKY_ENV_PI) + 0.5f;
    float v = 0.5f - asin(clamp(dir.y, -1.0f, 1.0f)) * (1.0f / SKY_ENV_PI);
    return float2(u, v);
}

float3 SkyEnvDirection(float2 uv)
{
    float az = (uv.x - 0.5f) * (2.0f * SKY_ENV_PI);
    float el = (0.5f - uv.y) * SKY_ENV_PI;
    float c = cos(el);
    return float3(c * sin(az), sin(el), c * cos(az));
}

// specular: the reflection leans toward the normal as the lobe widens (Lagarde's dominant direction),
// the mip widens with it. sampler: linear mips, u repeats around the azimuth, v clamps at the poles
float3 SampleSkySpecular(Texture2D<float4> env, SamplerState envSampler, float3 N, float3 V, float perceptualRoughness)
{
    float3 R = reflect(-V, N);
    float smoothness = 1.0f - perceptualRoughness;
    float3 dir = normalize(lerp(N, R, smoothness * (sqrt(smoothness) + perceptualRoughness)));
    float lod = sqrt(perceptualRoughness) * float(SKY_ENV_MIP_COUNT - 1u);
    return env.SampleLevel(envSampler, SkyEnvUV(dir), lod).rgb;
}

float3 SampleSkyIrradiance(Texture2D<float4> irradiance, SamplerState envSampler, float3 N)
{
    return irradiance.SampleLevel(envSampler, SkyEnvUV(N), 0.0f).rgb;
}

#endif
