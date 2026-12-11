// Half resolution god ray march, the tonemap pass adds the (bilinear upsampled) result.
cbuffer GodRayParams : register(b0, space2)
{
    uint2 outputSize;        // god ray texture size, same aspect as the scene
    float2 sunPos;
    float godRayIntensity;
    float godRaySamples;
    float2 padding0;
};

Texture2D<float> DepthTexture : register(t0, space0);
SamplerState DepthSampler     : register(s0, space0);
#ifdef IS_WEB
// r8unorm is not a core WebGPU storage format (needs texture-formats-tier1), the web texture is RGBA8_UNORM
[[vk::image_format("rgba8")]] RWTexture2D<float> OutputGodRays : register(u0, space1);
#else
[[vk::image_format("r8")]] RWTexture2D<float> OutputGodRays : register(u0, space1);
#endif

float EaseOut(float x)
{
    float r = 1.0f - x;
    return 1.0f - r * r;
}

#include "GodRays.hlsl" // ComputeGodRays(float2 uv)

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= outputSize.x || tid.y >= outputSize.y) return;
    float2 uv = (float2(tid.xy) + 0.5f) / float2(outputSize);
    OutputGodRays[tid.xy] = ComputeGodRays(uv);
}
