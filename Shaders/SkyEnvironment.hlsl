// Sky image based lighting shared by the sky environment passes and the forward shaders.
// SkyEnvironment: plain equirect sky radiance (azimuth on u, elevation on v, +y up) with
// SKY_ENV_MIP_COUNT box filtered mips, the roughness picks the mip. SkyIrradiance: the same
// mapping, cosine convolved, sampled with the normal for the diffuse ambient.
// no cbuffer or resource dependencies, the caller passes the textures.
#ifndef SKY_ENVIRONMENT_HLSL
#define SKY_ENVIRONMENT_HLSL

#include "../Include/RenderLimits.h"

#define SKY_ENV_PI 3.14159265f

// mobile builds leave the sky image based lighting out entirely: no environment or probe taps, the
// ambient is the flat uAmbientFill of the forward and vertex lighting params
#ifdef IS_MOBILE
    #define SKY_IBL 0
#else
    #define SKY_IBL 1
#endif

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

// what the sky and the probes look up for one surface point, computed once per pixel.
// the specular and the diffuse use different directions, so two equirect uvs are needed
struct SkyLookup
{
    float3 specularDir; // the reflection leans toward the normal as the lobe widens (Lagarde's dominant direction)
    float  lod;         // GGX prefiltered mip m holds roughness m / (SKY_ENV_MIP_COUNT - 1)
    float2 normalUV;    // irradiance uv of the normal, shared by the sky and every probe
};

SkyLookup MakeSkyLookup(float3 N, float3 V, float perceptualRoughness)
{
    SkyLookup l;
    float3 R = reflect(-V, N);
    float smoothness = 1.0f - perceptualRoughness;
    l.specularDir = normalize(lerp(N, R, smoothness * (sqrt(smoothness) + perceptualRoughness)));
    l.lod = perceptualRoughness * float(SKY_ENV_MIP_COUNT - 1u);
    l.normalUV = SkyEnvUV(N);
    return l;
}

// sampler: linear mips, u repeats around the azimuth, v clamps at the poles
float3 SampleSkySpecular(Texture2D<float4> env, SamplerState envSampler, SkyLookup l)
{
    return env.SampleLevel(envSampler, SkyEnvUV(l.specularDir), l.lod).rgb;
}

float3 SampleSkyIrradiance(Texture2D<float4> irradiance, SamplerState envSampler, float2 normalUV)
{
    return irradiance.SampleLevel(envSampler, normalUV, 0.0f).rgb;
}

#endif
