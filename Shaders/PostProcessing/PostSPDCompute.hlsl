// One AMD FidelityFX Single Pass Downsampler (SPD) dispatch that reads the full res HDR scene once
// and feeds three effects:
//   bloom          7 rgba16f mips (Mip0..Mip6), threshold/knee/clamp folded into the source load
//   auto exposure  per workgroup sum of log2 luminance -> LumPartial[group], AutoExposureAdaptCompute
//                  sums those next frame (exposure adapts over seconds, one frame of latency is free)
//   depth of field half res color + signed CoC (DofHalf) and the per 8x8 half res tile max |CoC|
//                  (DofTileMax), the inputs of DOFGatherCompute. A workgroup covers 32x32 half res
//                  texels = exactly 4x4 tiles, so the tile max is an LDS atomic max, no extra pass.
// Luminance and DOF don't ride as SPD channels (bloom already fills all four and the 8 RW texture
// slots), they piggyback on SPD's access pattern instead: every thread loads one 2x2 source quad with
// four SpdLoadSourceImageH calls and then stores that quad's mip 0 texel with SpdStoreH (see
// SpdReduceLoadSourceImageH / SpdDownsampleMips_0_1*H in ffx_spd.h). Per thread static accumulators
// collect the quad during the loads and get flushed in the mip 0 store.
#include "DOFCommon.hlsl"

#define BLOOM_EPSILON AH1(0.0005)

cbuffer PostSpdParams : register(b0, space2)
{
    float2 invInputSize;   // 1 / full-res source dimensions
    uint2  mip0Size;       // bloom_width, bloom_height (mip 0 dimensions, also the DOF half res size)
    uint   mips;           // bloom levels to produce (<=7, slot 7 is the DOF target)
    uint   numWorkGroups;  // dispatchX * dispatchY (single slice, so no z factor)
    float  threshold;
    float  knee;
    float  clampValue;
    uint   dispatchX;      // workgroups per row, LumPartial index
    uint   dofEnabled;
    float  dofMaxRadius;   // half res pixels
    uint2  dofTiles;       // tile grid size, DofTileMax row stride
    uint2  padding0;
};

Texture2D<float4> SourceTexture : register(t0, space0);
Texture2D<float>  DepthTexture  : register(t1, space0);
SamplerState SourceSampler : register(s0, space0);
SamplerState DepthSampler  : register(s1, space0);
StructuredBuffer<float> ExposureBuffer : register(t2, space0); // [2] coc scale, [3] coc bias, see DOFCommon.hlsl

[[vk::image_format("rgba16f")]] RWTexture2D<float4> Mip0  : register(u0,  space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> Mip1  : register(u1,  space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> Mip2  : register(u2,  space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> Mip3  : register(u3,  space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> Mip4  : register(u4,  space1);
// Mip5 is the cross-workgroup sync point: SPD's last surviving workgroup re-reads every texel
// written here by all other workgroups, so it must be globally coherent.
[[vk::image_format("rgba16f")]] globallycoherent RWTexture2D<float4> Mip5  : register(u5,  space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> Mip6  : register(u6,  space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> DofHalf : register(u7, space1); // rgb color, a signed CoC

globallycoherent RWStructuredBuffer<uint> SpdCounterBuffer : register(u8, space1);
RWStructuredBuffer<float> LumPartial : register(u9, space1);
RWStructuredBuffer<float> DofTileMax : register(u10, space1); // max |CoC| per 8x8 half res tile
#ifdef IS_WEB
// read_write is core WebGPU only for r32 storage textures, so Mip5 stays write only and the texels SPD's
// last workgroup re-reads are mirrored here as packed halves (x = rg, y = ba). SPD caps mip 5 at 64x64,
// so the C side binds a 64 * 64 * 8 byte buffer as the 4th read-write storage buffer.
#define SPD_MIP5_BUFFER_WIDTH 64u
globallycoherent RWStructuredBuffer<uint2> Mip5Buffer : register(u11, space1);
#endif

bool SpdMipInBounds(int2 pix, uint mip) {
    uint2 sz = max(mip0Size >> mip, uint2(1u, 1u));
    return (uint(pix.x) < sz.x) && (uint(pix.y) < sz.y);
}

#define A_GPU
#define A_HLSL
// Must be defined before ffx_a.h is included: that's where AH1/AH2/AH4 (min16float* aliases)
// get typedef'd, gated on A_HALF already being set.
#define A_HALF
// We only ever call the packed (H-suffixed) entry point below; this makes ffx_spd.h stub out
// the non-packed AF4 hook functions instead of requiring real ones from us.
#define SPD_PACKED_ONLY

#ifdef IS_WEB
    // WebGPU core has no f16 and no subgroups: ffx_a.h A_HALF spells float16_t directly, alias it to 32-bit
    // (the vendor header stays untouched), and SPD takes its groupshared (non wave) reduction path
    #define float16_t  float
    #define float16_t2 float2
    #define float16_t3 float3
    #define float16_t4 float4
    #define SPD_NO_WAVE_OPERATIONS
#endif

#include "../Vendor/FFX_SPD/ffx_a.h"

// per thread (static globals are thread private), see the header comment
static float  s_CocScale  = 0.0f;
static float  s_CocBias   = 0.0f;
static float  s_LumSum    = 0.0f; // log2 luminance of every source texel this thread loaded
static float3 s_DofColor  = float3(0.0f, 0.0f, 0.0f);
static float  s_DofWeight = 0.0f;
static float  s_DofCocMax = -DOF_MAX_RADIUS;
static float  s_DofCocSum = 0.0f;
static float  s_DofCount  = 0.0f;

AH3 SafeHDR(AH3 color) {
    return min(max(color, 0.0f), clampValue);
}

AH3 QuadraticThreshold(AH3 color)
{
    AH1 brightness = max(max(color.r, color.g), color.b);
    AH1 soft = brightness - threshold + knee;
    soft = clamp(soft, AH1(0.0f), knee * AH1(2.0f));
    soft = soft * soft / max(knee * AH1(4.0f), BLOOM_EPSILON);
    AH1 contribution = max(soft, brightness - threshold) / max(brightness, BLOOM_EPSILON);
    return color * saturate(contribution);
}

groupshared AU1 spdCounter;
groupshared AH4 spdIntermediate[16][16];
#ifdef IS_WEB
groupshared float spdLumWave[256]; // one slot per thread, no subgroups on WebGPU core
#else
groupshared float spdLumWave[64]; // one slot per wave, 256 threads / smallest wave size (4)
#endif
groupshared uint  gsDofTileAbs[16]; // 4x4 tiles of this workgroup, |CoC| float bits (>= 0, so they order as uints)

// Karis style firefly suppression: every source texel is weighted by 1 / (1 + luma), and the
// weight rides along in alpha. The SPD reduction is a plain average of (color * w, w), so the
// stored mips are the weighted mean (color * w / w) and one very bright texel can no longer
// flicker the whole chain. SpdStoreH un-premultiplies, SpdLoadH re-premultiplies.
// Four raw texel loads per output texel, the weight needs the individual samples.
AH4 SpdLoadSourceImageH(ASU2 p, AU1 slice)
{
    // texels past the real mip 0 area (dispatch rounds up to 64px tiles) must not count anywhere
    if (any(uint2(p) >= mip0Size * 2u))
        return AH4(0.0, 0.0, 0.0, 0.0);
    AF2 uv = (AF2(p) + AF2(0.5f, 0.5f)) * invInputSize;
    float3 raw = max(SourceTexture.SampleLevel(SourceSampler, uv, 0.0f).rgb, 0.0f);
    float rawLuma = dot(raw, float3(0.2126f, 0.7152f, 0.0722f));
    s_LumSum += log2(clamp(rawLuma, 1e-4f, 64.0f)); // clamp keeps the sun disc from dominating the average

    if (dofEnabled != 0u)
    {
        float depth = DepthTexture.SampleLevel(DepthSampler, uv, 0.0f);
        float coc = DofCoC(depth, s_CocScale, s_CocBias, dofMaxRadius);
        float w = 1.0f / (1.0f + min(rawLuma, clampValue)); // same Karis weight as bloom
        s_DofColor  += min(raw, clampValue) * w;
        s_DofWeight += w;
        s_DofCocMax  = max(s_DofCocMax, coc);
        s_DofCocSum += coc;
        s_DofCount  += 1.0f;
    }

    AH3 color = SafeHDR(AH3(raw));
    color = QuadraticThreshold(color);
    AH1 luma = AH1(dot(color, AH3(0.2126, 0.7152, 0.0722)));
    AH1 w = AH1(1.0) / (AH1(1.0) + luma);
    return AH4(color * w, w);
}

// Flushes the 2x2 quad accumulated by the four SpdLoadSourceImageH calls before this mip 0 store.
// A quad touching the near field keeps its largest near CoC so foreground edges don't shrink,
// otherwise the CoC is averaged.
void StoreDofHalf(int2 pix)
{
    if (dofEnabled != 0u && SpdMipInBounds(pix, 0u) && s_DofCount > 0.0f)
    {
        float coc = s_DofCocMax > 0.0f ? s_DofCocMax : s_DofCocSum / s_DofCount;
        DofHalf[pix] = float4(s_DofColor / max(s_DofWeight, 1e-4f), coc);
        uint2 tile = (uint2(pix) & 31u) >> 3u; // pix = workgroup * 32 + [0, 32)
        InterlockedMax(gsDofTileAbs[tile.y * 4u + tile.x], asuint(abs(coc)));
    }
    s_DofColor  = float3(0.0f, 0.0f, 0.0f);
    s_DofWeight = 0.0f;
    s_DofCocMax = -DOF_MAX_RADIUS;
    s_DofCocSum = 0.0f;
    s_DofCount  = 0.0f;
}

AH4 SpdLoadH(ASU2 p, AU1 slice) {
#ifdef IS_WEB
    if (!SpdMipInBounds(p, 5u))
        return AH4(0.0, 0.0, 0.0, 0.0); // what an out of bounds texture read returns on desktop
    uint2 packed = Mip5Buffer[uint(p.y) * SPD_MIP5_BUFFER_WIDTH + uint(p.x)];
    AH4 v = AH4(f16tof32(packed.x & 0xFFFFu), f16tof32(packed.x >> 16), f16tof32(packed.y & 0xFFFFu), f16tof32(packed.y >> 16));
#else
    AH4 v = AH4(Mip5[p]);
#endif
    return AH4(v.rgb * v.a, v.a);
}

void SpdStoreH(ASU2 pix, AH4 value, AU1 mip, AU1 slice)
{
    if (mip == 0u)
        StoreDofHalf(pix);
    if (!SpdMipInBounds(pix, mip)) return;
    value = AH4(value.rgb / max(value.a, AH1(1e-4)), value.a);
    switch (mip)
    {
        case 0:  Mip0[pix]  = value; break;
        case 1:  Mip1[pix]  = value; break;
        case 2:  Mip2[pix]  = value; break;
        case 3:  Mip3[pix]  = value; break;
        case 4:  Mip4[pix]  = value; break;
#ifdef IS_WEB
        case 5:
            Mip5[pix] = value;
            Mip5Buffer[uint(pix.y) * SPD_MIP5_BUFFER_WIDTH + uint(pix.x)] =
                uint2(f32tof16(value.x) | (f32tof16(value.y) << 16), f32tof16(value.z) | (f32tof16(value.w) << 16));
            break;
#else
        case 5:  Mip5[pix]  = value; break;
#endif
        case 6:  Mip6[pix]  = value; break;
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

AH4 SpdLoadIntermediateH(AU1 x, AU1 y) {
	return spdIntermediate[x][y];
}

void SpdStoreIntermediateH(AU1 x, AU1 y, AH4 value) {
	spdIntermediate[x][y] = value;
}

AH4 SpdReduce4H(AH4 v0, AH4 v1, AH4 v2, AH4 v3) {
    return (v0 + v1 + v2 + v3) * AH1(0.25);
}

#include "../Vendor/FFX_SPD/ffx_spd.h"

[numthreads(256, 1, 1)]
void main(uint3 WorkGroupId : SV_GroupID, uint LocalThreadIndex : SV_GroupIndex)
{
    s_CocScale = ExposureBuffer[2];
    s_CocBias  = ExposureBuffer[3];
    if (LocalThreadIndex < 16u)
        gsDofTileAbs[LocalThreadIndex] = 0u;
    GroupMemoryBarrierWithGroupSync();

    SpdDownsampleH(
        AU2(WorkGroupId.xy),
        AU1(LocalThreadIndex),
        AU1(mips),
        AU1(numWorkGroups),
        AU1(0));

    // SPD's early outs are workgroup uniform, every thread of the group reaches this point
#ifdef IS_WEB
    // groupshared tree reduction over the 256 threads
    spdLumWave[LocalThreadIndex] = s_LumSum;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 128u; stride > 0u; stride >>= 1u)
    {
        if (LocalThreadIndex < stride)
            spdLumWave[LocalThreadIndex] += spdLumWave[LocalThreadIndex + stride];
        GroupMemoryBarrierWithGroupSync();
    }
    if (LocalThreadIndex == 0u)
        LumPartial[WorkGroupId.y * dispatchX + WorkGroupId.x] = spdLumWave[0];
#else
    uint laneCount = WaveGetLaneCount();
    float waveSum = WaveActiveSum(s_LumSum);
    if (WaveIsFirstLane())
        spdLumWave[LocalThreadIndex / laneCount] = waveSum;
    GroupMemoryBarrierWithGroupSync();
    if (LocalThreadIndex == 0u)
    {
        float sum = 0.0f;
        for (uint i = 0u; i < 256u / laneCount; i++)
            sum += spdLumWave[i];
        LumPartial[WorkGroupId.y * dispatchX + WorkGroupId.x] = sum;
    }
#endif
    if (dofEnabled != 0u && LocalThreadIndex < 16u)
    {
        uint2 tile = WorkGroupId.xy * 4u + uint2(LocalThreadIndex & 3u, LocalThreadIndex >> 2u);
        if (all(tile < dofTiles))
            DofTileMax[tile.y * dofTiles.x + tile.x] = asfloat(gsDofTileAbs[LocalThreadIndex]);
    }
}
