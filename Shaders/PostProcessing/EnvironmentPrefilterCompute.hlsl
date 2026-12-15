// GGX prefilter of an equirect environment (the sky, or one reflection probe) for the split sum
// specular: mip m holds the radiance a GGX lobe of perceptual roughness m / (SKY_ENV_MIP_COUNT - 1)
// collects around each direction (N = V = R, Karis). Source is the same environment unfiltered at
// mip 0 with plain 2x2 box mips below it: each Hammersley importance sample reads the source mip
// whose texels cover about the solid angle the sample stands for (filtered importance sampling),
// so 64 samples stay smooth. Working on directions fixes the equirect pole stretch the box mips had.
// one thread per texel of the whole destination chain, mip 0 is a copy (roughness 0 is a mirror)
#include "../../Include/RenderLimits.h"
#include "../SkyEnvironment.hlsl"

#if SKY_ENV_MIP_COUNT != 5
    #error "EnvironmentPrefilterCompute.hlsl writes exactly 5 mips (OutputMip0..4), update it with SKY_ENV_MIP_COUNT"
#endif

#define PREFILTER_SAMPLES 64u

Texture2D<float4> Source        : register(t0, space0);
SamplerState      SourceSampler : register(s0, space0); // trilinear, u repeats, v clamps
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip0 : register(u0, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip1 : register(u1, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip2 : register(u2, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip3 : register(u3, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip4 : register(u4, space1);

// texels before mip m in the flattened chain, every mip halves both axes
uint MipOffset(uint mip)
{
    uint offset = 0u;
    for (uint m = 0u; m < mip; m++) offset += (SKY_ENV_WIDTH >> m) * (SKY_ENV_HEIGHT >> m);
    return offset;
}

float RadicalInverseVdC(uint bits)
{
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10f; // / 2^32
}

float2 Hammersley(uint i, uint count)
{
    return float2(float(i) / float(count), RadicalInverseVdC(i));
}

// half vector around N distributed like GGX of alpha a
float3 ImportanceSampleGGX(float2 xi, float a, float3 N)
{
    float phi = 2.0f * SKY_ENV_PI * xi.x;
    float cosTheta = sqrt((1.0f - xi.y) / (1.0f + (a * a - 1.0f) * xi.y));
    float sinTheta = sqrt(1.0f - cosTheta * cosTheta);
    float3 h = float3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
    float3 up = abs(N.y) < 0.999f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
    float3 tangentX = normalize(cross(up, N));
    float3 tangentY = cross(N, tangentX);
    return tangentX * h.x + tangentY * h.y + N * h.z;
}

float3 Prefilter(float3 N, float perceptualRoughness)
{
    float a = perceptualRoughness * perceptualRoughness;
    float a2 = a * a;
    // average solid angle of a source mip 0 texel, an equirect covers 4 pi
    float texelSolidAngle = 4.0f * SKY_ENV_PI / float(SKY_ENV_WIDTH * SKY_ENV_HEIGHT);
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    float weight = 0.0f;
    [loop]
    for (uint i = 0u; i < PREFILTER_SAMPLES; i++)
    {
        float3 H = ImportanceSampleGGX(Hammersley(i, PREFILTER_SAMPLES), a, N);
        float NoH = saturate(dot(N, H));
        float3 L = 2.0f * NoH * H - N;
        float NoL = dot(N, L);
        if (NoL <= 0.0f) continue;
        // with V = N the pdf of L is D / 4, the sample stands for 1 / (count * pdf) steradians
        float d = NoH * NoH * (a2 - 1.0f) + 1.0f;
        float D = a2 / (SKY_ENV_PI * d * d);
        float sampleSolidAngle = 1.0f / (float(PREFILTER_SAMPLES) * D * 0.25f + 0.0001f);
        float lod = clamp(0.5f * log2(sampleSolidAngle / texelSolidAngle) + 1.0f, 0.0f, float(SKY_ENV_MIP_COUNT - 1u));
        sum += Source.SampleLevel(SourceSampler, SkyEnvUV(L), lod).rgb * NoL;
        weight += NoL;
    }
    return sum / max(weight, 0.0001f);
}

void WriteMip(uint mip, uint2 p, float3 value)
{
    float4 v = float4(value, 1.0f);
    if (mip == 0u) OutputMip0[p] = v;
    if (mip == 1u) OutputMip1[p] = v;
    if (mip == 2u) OutputMip2[p] = v;
    if (mip == 3u) OutputMip3[p] = v;
    if (mip == 4u) OutputMip4[p] = v;
}

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint index = tid.x;
    uint mip = 0u;
    [unroll]
    for (uint m = 1u; m < SKY_ENV_MIP_COUNT; m++)
        if (index >= MipOffset(m)) mip = m;
    if (index >= MipOffset(SKY_ENV_MIP_COUNT)) return;

    uint width = SKY_ENV_WIDTH >> mip;
    uint local = index - MipOffset(mip);
    uint2 p = uint2(local % width, local / width);
    if (mip == 0u)
    {
        WriteMip(0u, p, Source.Load(int3(p, 0)).rgb); // roughness 0 reflects the source as it is
        return;
    }
    float2 uv = (float2(p) + 0.5f) / float2(width, SKY_ENV_HEIGHT >> mip);
    float roughness = float(mip) / float(SKY_ENV_MIP_COUNT - 1u);
    WriteMip(mip, p, Prefilter(SkyEnvDirection(uv), roughness));
}
