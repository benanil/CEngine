// SPDX-FileCopyrightText: 2026 Erin Catto
// SPDX-License-Identifier: MIT
//
// XeGTAO depth prefilter (box3d samples/shaders/post/gtao_prefilter_depth.glsl): one 16x16 half res
// tile per group, writes linear view depth and its 3 weighted mips for the main pass.
#include "PostProcessing/GTAOCommon.hlsl"

Texture2D<float> DepthTexture : register(t0, space0);
[[vk::image_format("r32f")]] RWTexture2D<float> OutDepth0 : register(u0, space1);
[[vk::image_format("r32f")]] RWTexture2D<float> OutDepth1 : register(u1, space1);
[[vk::image_format("r32f")]] RWTexture2D<float> OutDepth2 : register(u2, space1);
[[vk::image_format("r32f")]] RWTexture2D<float> OutDepth3 : register(u3, space1);

groupshared float s_scratch[8][8];

// half res texel to positive linear view depth, reversed-Z: cleared depth 0 is the sky
float LoadViewDepth(uint2 p)
{
    p = min(p, aoSize - 1u); // out of bounds threads replicate the edge
    uint2 fullP = min(p * 2u + 1u, fullSize - 1u);
    float depth = DepthTexture.Load(int3(fullP, 0));
    if (depth <= 0.00001f) return XE_GTAO_SKY_DEPTH;
    float4 v = mul(invProjection, float4(0.0f, 0.0f, depth, 1.0f));
    return min(abs(v.z / v.w), XE_GTAO_SKY_DEPTH);
}

// weighted average that drops the taps outside an effect radius sized window
float DepthMIPFilter(float depth0, float depth1, float depth2, float depth3)
{
    float maxDepth = max(max(depth0, depth1), max(depth2, depth3));
    const float depthRangeScaleFactor = 0.75f; // "found empirically" in XeGTAO
    float radius = depthRangeScaleFactor * effectRadius * XE_GTAO_RADIUS_MULTIPLIER;
    float falloffRange = effectFalloffRange * radius;
    float falloffFrom = radius * (1.0f - effectFalloffRange);
    float falloffMul = -1.0f / falloffRange;
    float falloffAdd = falloffFrom / falloffRange + 1.0f;

    float4 depths = float4(depth0, depth1, depth2, depth3);
    float4 weights = saturate((maxDepth - depths) * falloffMul + falloffAdd);
    return dot(weights, depths) / dot(weights, float4(1.0f, 1.0f, 1.0f, 1.0f));
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID)
{
    uint2 pix = tid.xy * 2u;
    float depth0 = LoadViewDepth(pix + uint2(0, 0));
    float depth1 = LoadViewDepth(pix + uint2(1, 0));
    float depth2 = LoadViewDepth(pix + uint2(0, 1));
    float depth3 = LoadViewDepth(pix + uint2(1, 1));

    if (all(pix + uint2(0, 0) < aoSize)) OutDepth0[pix + uint2(0, 0)] = depth0;
    if (all(pix + uint2(1, 0) < aoSize)) OutDepth0[pix + uint2(1, 0)] = depth1;
    if (all(pix + uint2(0, 1) < aoSize)) OutDepth0[pix + uint2(0, 1)] = depth2;
    if (all(pix + uint2(1, 1) < aoSize)) OutDepth0[pix + uint2(1, 1)] = depth3;

    float dm1 = DepthMIPFilter(depth0, depth1, depth2, depth3);
    if (all(tid.xy < max(aoSize >> 1u, 1u))) OutDepth1[tid.xy] = dm1;
    s_scratch[gtid.x][gtid.y] = dm1;

    GroupMemoryBarrierWithGroupSync();

    if (all((gtid.xy & 1u) == 0u))
    {
        float dm2 = DepthMIPFilter(s_scratch[gtid.x + 0][gtid.y + 0], s_scratch[gtid.x + 1][gtid.y + 0],
                                   s_scratch[gtid.x + 0][gtid.y + 1], s_scratch[gtid.x + 1][gtid.y + 1]);
        uint2 p2 = tid.xy >> 1u;
        if (all(p2 < max(aoSize >> 2u, 1u))) OutDepth2[p2] = dm2;
        s_scratch[gtid.x][gtid.y] = dm2;
    }

    GroupMemoryBarrierWithGroupSync();

    if (all((gtid.xy & 3u) == 0u))
    {
        float dm3 = DepthMIPFilter(s_scratch[gtid.x + 0][gtid.y + 0], s_scratch[gtid.x + 2][gtid.y + 0],
                                   s_scratch[gtid.x + 0][gtid.y + 2], s_scratch[gtid.x + 2][gtid.y + 2]);
        uint2 p3 = tid.xy >> 2u;
        if (all(p3 < max(aoSize >> 3u, 1u))) OutDepth3[p3] = dm3;
    }
}
