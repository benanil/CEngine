// SPDX-FileCopyrightText: 2026 Erin Catto
// SPDX-License-Identifier: MIT
//
// XeGTAO cross bilateral 3x3 denoise (box3d samples/shaders/post/gtao_denoise.glsl), weighted by
// the packed edges. 2 horizontal pixels per thread. The last pass (finalApply) scales the term back.
#include "PostProcessing/GTAOCommon.hlsl"

Texture2D<float> EdgesTexture : register(t0, space0);
Texture2D<float> NoisyAO      : register(t1, space0);
#ifdef IS_WEB
[[vk::image_format("rgba8")]] RWTexture2D<float> OutputAO : register(u0, space1);
#else
[[vk::image_format("r8")]] RWTexture2D<float> OutputAO : register(u0, space1);
#endif

void AddSample(float value, float weight, inout float sum, inout float sumWeight)
{
    sum += weight * value;
    sumWeight += weight;
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    int2 pixCoordBase = int2(tid.x * 2u, tid.y);
    if (any(pixCoordBase >= int2(aoSize))) return;

    bool isFinal = finalApply != 0u;
    float blurAmount = isFinal ? denoiseBlurBeta : (denoiseBlurBeta / 5.0f);
    const float diagWeight = 0.85f * 0.5f;

    // 4 x 3 neighbourhood of the pixel pair
    float edgesN[4][3];
    float ao[4][3];
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        [unroll]
        for (int j = 0; j < 3; ++j)
        {
            int3 c = int3(clamp(pixCoordBase + int2(i - 1, j - 1), int2(0, 0), int2(aoSize) - 1), 0);
            edgesN[i][j] = EdgesTexture.Load(c);
            ao[i][j] = NoisyAO.Load(c);
        }
    }

    [unroll]
    for (int side = 0; side < 2; ++side)
    {
        int2 pixCoord = pixCoordBase + int2(side, 0);
        if (pixCoord.x < int(aoSize.x))
        {
            int cC = 1 + side;
            int cL = cC - 1;
            int cR = cC + 1;

            float4 edgesC = XeGTAO_UnpackEdges(edgesN[cC][1]);
            float4 edgesL = XeGTAO_UnpackEdges(edgesN[cL][1]);
            float4 edgesR = XeGTAO_UnpackEdges(edgesN[cR][1]);
            float4 edgesT = XeGTAO_UnpackEdges(edgesN[cC][0]);
            float4 edgesB = XeGTAO_UnpackEdges(edgesN[cC][2]);

            // edge symmetry nudge
            edgesC *= float4(edgesL.y, edgesR.x, edgesT.w, edgesB.z);

            // leak a little when a pixel is boxed in by 3-4 edges, reduces aliasing
            const float leakThreshold = 2.5f;
            const float leakStrength = 0.5f;
            float edginess = (saturate(4.0f - leakThreshold - dot(edgesC, float4(1.0f, 1.0f, 1.0f, 1.0f)))
                              / (4.0f - leakThreshold)) * leakStrength;
            edgesC = saturate(edgesC + edginess);

            float weightTL = diagWeight * (edgesC.x * edgesL.z + edgesC.z * edgesT.x);
            float weightTR = diagWeight * (edgesC.z * edgesT.y + edgesC.y * edgesR.z);
            float weightBL = diagWeight * (edgesC.w * edgesB.x + edgesC.x * edgesL.w);
            float weightBR = diagWeight * (edgesC.y * edgesR.w + edgesC.w * edgesB.y);

            float sumWeight = blurAmount;
            float sum = ao[cC][1] * sumWeight;

            AddSample(ao[cL][1], edgesC.x, sum, sumWeight);
            AddSample(ao[cR][1], edgesC.y, sum, sumWeight);
            AddSample(ao[cC][0], edgesC.z, sum, sumWeight);
            AddSample(ao[cC][2], edgesC.w, sum, sumWeight);
            AddSample(ao[cL][0], weightTL, sum, sumWeight);
            AddSample(ao[cR][0], weightTR, sum, sumWeight);
            AddSample(ao[cL][2], weightBL, sum, sumWeight);
            AddSample(ao[cR][2], weightBR, sum, sumWeight);

            float scale = isFinal ? XE_GTAO_OCCLUSION_TERM_SCALE : 1.0f;
            OutputAO[pixCoord] = saturate(sum / sumWeight * scale);
        }
    }
}
