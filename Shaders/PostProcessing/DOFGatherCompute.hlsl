// Depth of field, half res scatter-as-gather blur. Each 8x8 workgroup covers one CoC tile, dilates
// the tile max |CoC| (written by PostSPDCompute) over 5x5 neighbours (2 tiles = DOF_MAX_RADIUS) and
// gathers concentric rings out to that radius. A sample only counts where its own CoC disc reaches
// the center:
//   far field   samples with CoC <= 0, so a sharp foreground never bleeds into the blurred background
//   near field  samples with CoC > 0, alpha = how much of the kernel they cover, so a blurry foreground
//               spreads over whatever is behind it
// TonemapCompute blends both over the full res scene using the full res CoC.
// Taps are bilinear texture fetches: an LDS copy of the footprint (fp16 packed, rounded taps) was
// measured ~10% slower on RTX at 49 taps, the footprint load costs more than the texture cache misses.
#include "DOFCommon.hlsl"

cbuffer DofGatherParams : register(b0, space2)
{
    uint2  halfSize;
    float2 invHalfSize;
    uint2  tileCount;
    uint   ringCount;  // 2 (25 taps) or 3 (49 taps)
    float  padding0;
};

Texture2D<float4> DofHalf : register(t0, space0); // rgb color, a signed CoC
SamplerState LinearSampler : register(s0, space0);
StructuredBuffer<float> DofTileMax : register(t1, space0); // max |CoC| per tile
[[vk::image_format("rgba16f")]] RWTexture2D<float4> DofFar  : register(u0, space1); // rgb, a unused
[[vk::image_format("rgba16f")]] RWTexture2D<float4> DofNear : register(u1, space1); // rgb, a coverage

groupshared float gsRadiusWave[64]; // one slot per wave

[numthreads(DOF_TILE_SIZE, DOF_TILE_SIZE, 1)]
void main(uint3 groupId : SV_GroupID, uint3 tid : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex)
{
    // 5x5 tile dilation: 25 lanes load, wave max, then the per wave maxima meet in LDS
    float tileMax = 0.0f;
    if (groupIndex < 25u)
    {
        int2 tile = int2(groupId.xy) + int2(groupIndex % 5u, groupIndex / 5u) - 2;
        tile = clamp(tile, int2(0, 0), int2(tileCount) - 1);
        tileMax = DofTileMax[uint(tile.y) * tileCount.x + uint(tile.x)];
    }
#ifdef IS_WEB
    // no subgroups on WebGPU core: the 25 tile maxima go through LDS, every thread reads them back
    if (groupIndex < 25u)
        gsRadiusWave[groupIndex] = tileMax;
    GroupMemoryBarrierWithGroupSync();
    float radius = 0.0f;
    for (uint w = 0u; w < 25u; w++)
        radius = max(radius, gsRadiusWave[w]);
#else
    uint laneCount = WaveGetLaneCount();
    float waveMax = WaveActiveMax(tileMax);
    if (WaveIsFirstLane())
        gsRadiusWave[groupIndex / laneCount] = waveMax;
    GroupMemoryBarrierWithGroupSync();
    float radius = 0.0f;
    for (uint w = 0u; w < (DOF_TILE_SIZE * DOF_TILE_SIZE) / laneCount; w++)
        radius = max(radius, gsRadiusWave[w]);
#endif

    bool inside = all(tid.xy < halfSize);

    // workgroup uniform, the in focus majority of the screen leaves here
    if (radius < 0.5f)
    {
        if (inside)
        {
            float4 center = DofHalf.Load(int3(tid.xy, 0));
            DofFar[tid.xy]  = float4(center.rgb, 1.0f);
            DofNear[tid.xy] = float4(center.rgb, 0.0f);
        }
        return;
    }

    if (!inside) return;
    float2 uv = (float2(tid.xy) + 0.5f) * invHalfSize;
    float4 center = DofHalf.Load(int3(tid.xy, 0));

    float  farW     = (center.a <= 0.0f) ? 1.0f : 0.0f;
    float  nearW    = (center.a > 0.0f) ? 1.0f : 0.0f;
    float3 farSum   = center.rgb * farW;
    float3 nearSum  = center.rgb * nearW;
    float  numTaps  = 1.0f;
    uint   rings    = max(ringCount, 1u);

    for (uint ring = 1u; ring <= rings; ring++)
    {
        float  dist  = radius * float(ring) / float(rings);
        uint   taps  = ring * 8u;
        float  step  = 6.2831853f / float(taps);
        float  start = (ring & 1u) != 0u ? 0.5f * step : 0.0f; // stagger odd rings so taps don't line up
        float2 dir;
        sincos(start, dir.y, dir.x);
        float2 rot;
        sincos(step, rot.y, rot.x);

        for (uint t = 0u; t < taps; t++)
        {
            float4 s = DofHalf.SampleLevel(LinearSampler, uv + dir * dist * invHalfSize, 0.0f);
            float wFar  = (s.a <= 0.0f) ? saturate(-s.a - dist + 1.0f) : 0.0f;
            float wNear = (s.a > 0.0f) ? saturate(s.a - dist + 1.0f) : 0.0f;
            farSum  += s.rgb * wFar;
            farW    += wFar;
            nearSum += s.rgb * wNear;
            nearW   += wNear;
            dir = float2(dir.x * rot.x - dir.y * rot.y, dir.x * rot.y + dir.y * rot.x);
        }
        numTaps += float(taps);
    }

    float3 farColor  = farW  > 1e-4f ? farSum  / farW  : center.rgb;
    float3 nearColor = nearW > 1e-4f ? nearSum / nearW : center.rgb;
    // an edge half covered by the foreground should already read as fully blurred, hence the 2x
    float nearAlpha = saturate(2.0f * nearW / numTaps);
    DofFar[tid.xy]  = float4(farColor, 1.0f);
    DofNear[tid.xy] = float4(nearColor, nearAlpha);
}
