// Auto exposure, step 1: AMD FFX SPD builds a log2-luminance pyramid of the HDR scene in one dispatch.
// Each texel carries (log2(lum) * weight, weight), reduction is a plain average so the final
// average log luminance is x / y. The source already contains the sky (SkyCompositeCompute.hlsl),
// weight is 1 for every real texel and 0 for texels past the image edge.
cbuffer SpdLumaParams : register(b0, space2)
{
    float2 invInputSize;   // 1 / full-res source dimensions
    uint2  mip0Size;       // mip 0 dimensions (half of the source)
    uint   mips;           // pyramid levels to produce (<=8, SDL_GPU RW storage texture limit)
    uint   numWorkGroups;
    float  maxLuminance;   // clamps fireflies / sun disc so they do not dominate the average
    float  padding0;
};

Texture2D<float4> SourceTexture : register(t0, space0);
SamplerState SourceSampler : register(s0, space0);

[[vk::image_format("rg32f")]] RWTexture2D<float2> Mip0 : register(u0, space1);
[[vk::image_format("rg32f")]] RWTexture2D<float2> Mip1 : register(u1, space1);
[[vk::image_format("rg32f")]] RWTexture2D<float2> Mip2 : register(u2, space1);
[[vk::image_format("rg32f")]] RWTexture2D<float2> Mip3 : register(u3, space1);
[[vk::image_format("rg32f")]] RWTexture2D<float2> Mip4 : register(u4, space1);
// Mip5 is the cross-workgroup sync point, see BloomDownsampleSPDCompute.hlsl
[[vk::image_format("rg32f")]] globallycoherent RWTexture2D<float2> Mip5 : register(u5, space1);
[[vk::image_format("rg32f")]] RWTexture2D<float2> Mip6 : register(u6, space1);
[[vk::image_format("rg32f")]] RWTexture2D<float2> Mip7 : register(u7, space1);

globallycoherent RWStructuredBuffer<uint> SpdCounterBuffer : register(u8, space1);

bool SpdMipInBounds(int2 pix, uint mip)
{
    uint2 sz = max(mip0Size >> mip, uint2(1u, 1u));
    return (uint(pix.x) < sz.x) && (uint(pix.y) < sz.y);
}

#define A_GPU
#define A_HLSL
#define SPD_LINEAR_SAMPLER

#include "../Vendor/FFX_SPD/ffx_a.h"

groupshared AU1 spdCounter;
groupshared AF2 spdIntermediate[16][16];

AF4 SpdLoadSourceImage(ASU2 p, AU1 slice)
{
    // texels past the real mip 0 area (dispatch rounds up to 64px tiles) must not count
    if (any(uint2(p) >= mip0Size * 2u))
        return AF4(0.0f, 0.0f, 0.0f, 0.0f);

    AF2 uv = (AF2(p) + AF2(1.0f, 1.0f)) * invInputSize;
    float3 color = SourceTexture.SampleLevel(SourceSampler, uv, 0.0f).rgb;
    float lum = dot(max(color, 0.0f), float3(0.2126f, 0.7152f, 0.0722f));
    lum = clamp(lum, 1e-4f, maxLuminance);
    return AF4(log2(lum), 1.0f, 0.0f, 0.0f);
}

AF4 SpdLoad(ASU2 p, AU1 slice) {
    return AF4(Mip5[p], 0.0f, 0.0f);
}

void SpdStore(ASU2 pix, AF4 value, AU1 mip, AU1 slice)
{
    if (!SpdMipInBounds(pix, mip)) return;
    switch (mip)
    {
        case 0: Mip0[pix] = value.xy; break;
        case 1: Mip1[pix] = value.xy; break;
        case 2: Mip2[pix] = value.xy; break;
        case 3: Mip3[pix] = value.xy; break;
        case 4: Mip4[pix] = value.xy; break;
        case 5: Mip5[pix] = value.xy; break;
        case 6: Mip6[pix] = value.xy; break;
        case 7: Mip7[pix] = value.xy; break;
    }
}

void SpdIncreaseAtomicCounter(AU1 slice) {
    InterlockedAdd(SpdCounterBuffer[0], 1, spdCounter);
}

AU1 SpdGetAtomicCounter() {
    return spdCounter;
}

void SpdResetAtomicCounter(AU1 slice) {
    SpdCounterBuffer[0] = 0;
}

AF4 SpdLoadIntermediate(AU1 x, AU1 y) {
    return AF4(spdIntermediate[x][y], 0.0f, 0.0f);
}

void SpdStoreIntermediate(AU1 x, AU1 y, AF4 value) {
    spdIntermediate[x][y] = value.xy;
}

AF4 SpdReduce4(AF4 v0, AF4 v1, AF4 v2, AF4 v3) {
    return (v0 + v1 + v2 + v3) * 0.25f;
}

#include "../Vendor/FFX_SPD/ffx_spd.h"

[numthreads(256, 1, 1)]
void main(uint3 WorkGroupId : SV_GroupID, uint LocalThreadIndex : SV_GroupIndex)
{
    SpdDownsample(
        AU2(WorkGroupId.xy),
        AU1(LocalThreadIndex),
        AU1(mips),
        AU1(numWorkGroups),
        AU1(0));
}
