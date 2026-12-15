// Diffuse sky light: cosine convolves the sky environment (SkyEnvironmentCompute.hlsl) into a tiny
// equirect of irradiance / pi per normal direction, so albedo * sample is the lambert ambient.
// brute force over one mip of the environment: SKY_IRRADIANCE texels x source texels, a few hundred
// thousand multiply adds, cheaper than spherical harmonics bookkeeping at this size.
#include "../../Include/RenderLimits.h"
#include "../SkyEnvironment.hlsl"

#define SKY_IRRADIANCE_SOURCE_MIP 2u // 32x16 texels of the 128x64 environment
#define SKY_IRRADIANCE_SOURCE_W   (SKY_ENV_WIDTH  >> SKY_IRRADIANCE_SOURCE_MIP)
#define SKY_IRRADIANCE_SOURCE_H   (SKY_ENV_HEIGHT >> SKY_IRRADIANCE_SOURCE_MIP)

#ifdef PROBE_IRRADIANCE
// ReflectionProbeIrradianceCompute.hlsl: one layer of the probe equirect array
cbuffer ProbeIrradianceParams : register(b0, space2)
{
    uint4 probeLayer; // x layer of ProbeEnvironment
};
Texture2DArray<float4> ProbeEnvironment : register(t0, space0);
#define SKY_IRRADIANCE_FETCH(x, y) ProbeEnvironment.Load(int4(x, y, probeLayer.x, SKY_IRRADIANCE_SOURCE_MIP)).rgb
#else
Texture2D<float4> SkyEnvironment : register(t0, space0);
#define SKY_IRRADIANCE_FETCH(x, y) SkyEnvironment.Load(int3(x, y, SKY_IRRADIANCE_SOURCE_MIP)).rgb
#endif
SamplerState      EnvSampler     : register(s0, space0);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputIrradiance : register(u0, space1);

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= SKY_IRRADIANCE_WIDTH || tid.y >= SKY_IRRADIANCE_HEIGHT) return;
    float3 N = SkyEnvDirection((float2(tid.xy) + 0.5f) / float2(SKY_IRRADIANCE_WIDTH, SKY_IRRADIANCE_HEIGHT));

    float3 sum = float3(0.0f, 0.0f, 0.0f);
    float weightSum = 0.0f;
    [loop]
    for (uint y = 0u; y < SKY_IRRADIANCE_SOURCE_H; y++)
    {
        float v = (float(y) + 0.5f) / float(SKY_IRRADIANCE_SOURCE_H);
        float solidAngle = cos((0.5f - v) * SKY_ENV_PI); // equirect texels shrink toward the poles
        for (uint x = 0u; x < SKY_IRRADIANCE_SOURCE_W; x++)
        {
            float2 uv = float2((float(x) + 0.5f) / float(SKY_IRRADIANCE_SOURCE_W), v);
            float cosine = dot(N, SkyEnvDirection(uv));
            if (cosine <= 0.0f) continue;
            float w = cosine * solidAngle;
            sum += SKY_IRRADIANCE_FETCH(x, y) * w;
            weightSum += w;
        }
    }
    // normalized by the cosine weights: a uniform sky of radiance L gives L (irradiance pi L, lambert / pi)
    OutputIrradiance[tid.xy] = float4(sum / max(weightSum, 0.0001f), 1.0f);
}
