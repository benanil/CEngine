// Mobile: shades the sky and clouds once per direction into a small equirect panorama (SkyCommon.hlsl
// SkyPanoramaUV), the sky composite then reads one tap per pixel instead of running the cloud noise
// at full resolution. The sun and moon discs stay per pixel in the composite, they need the sharp edge.
// same cbuffer as SkyCompositeCompute.hlsl, outputSize is the panorama size
cbuffer SkyParams : register(b0, space2)
{
    uint2 outputSize;
    float time;
    float cloudTime;
    float4x4 invViewProj;
    float4 cameraPosition;
    float4 sunDirection;
    float4 fogColorDensity;
    float4 fogParams;
    float4 weather;           // x = cloud coverage, y = fogginess
};

Texture2DArray<float> Noise3DTexture : register(t0, space0);
SamplerState NoiseSampler : register(s0, space0);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputTexture : register(u0, space1);

#include "Sky.hlsl" // ComputeSkyNoBodies

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= outputSize.x || tid.y >= outputSize.y) return;
    float2 uv = (float2(tid.xy) + 0.5f) / float2(outputSize);
    OutputTexture[tid.xy] = ComputeSkyNoBodies(SkyPanoramaDirection(uv));
}
