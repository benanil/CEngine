// SPDX-FileCopyrightText: 2026 Erin Catto
// SPDX-License-Identifier: MIT
//
// XeGTAO constants and helpers, HLSL port of box3d samples/shaders/common/xe_gtao_common.glsl
// (itself ported from Esoterica's XeGTAO). Differences here: traced at half resolution from the
// hardware depth, 4 depth mips instead of 5 (WebGPU binds at most 4 storage textures), and the
// AO term and packed edges live in 8 bit unorm targets.
#ifndef GTAO_COMMON_HLSL
#define GTAO_COMMON_HLSL

// shared by the three GTAO passes, mirrored by GTAOParams in Source/Rendering/RenderingCompute.c
cbuffer GTAOParams : register(b0, space2)
{
    float4x4 invProjection;
    uint2  fullSize;
    uint2  aoSize;
    float2 ndcToViewMul;
    float2 ndcToViewAdd;
    float  effectRadius;
    float  effectFalloffRange;
    float  finalValuePower;
    float  denoiseBlurBeta;
    float  sliceCount;
    float  stepsPerSlice;
    uint   finalApply;
    uint   gtaoPadding;
};

static const float XE_GTAO_PI = 3.14159265358979f;
static const float XE_GTAO_PI_HALF = 1.57079632679490f;
// keeps the noisy term in [0,1] for storage, the final denoise multiplies it back
static const float XE_GTAO_OCCLUSION_TERM_SCALE = 1.5f;
static const float XE_GTAO_RADIUS_MULTIPLIER = 1.457f;
static const float XE_GTAO_SAMPLE_DISTRIBUTION_POWER = 2.0f;
static const float XE_GTAO_THIN_OCCLUDER_COMPENSATION = 0.0f;
static const float XE_GTAO_DEPTH_MIP_SAMPLING_OFFSET = 3.30f;
static const uint  XE_GTAO_DEPTH_MIP_LEVELS = 4u;
static const float XE_GTAO_SKY_DEPTH = 1.0e9f; // linear depth written for empty pixels
static const uint  XE_HILBERT_WIDTH = 64u;

float XeGTAO_FastSqrt(float x)
{
    return asfloat(0x1fbd1df5 + (asint(x) >> 1));
}

// Lagarde 2014 approximation, input [-1, 1], output [0, PI]
float XeGTAO_FastACos(float inX)
{
    float x = abs(inX);
    float res = -0.156583f * x + XE_GTAO_PI_HALF;
    res *= XeGTAO_FastSqrt(1.0f - x);
    return (inX >= 0.0f) ? res : (XE_GTAO_PI - res);
}

// view space: x right, y up, the camera looks down -Z
float3 XeGTAO_ComputeViewspacePosition(float2 screenPos, float viewspaceDepth)
{
    float3 ret;
    ret.xy = (ndcToViewMul * screenPos + ndcToViewAdd) * viewspaceDepth;
    ret.z = -viewspaceDepth;
    return ret;
}

// per channel 0 = strong edge, 1 = no edge. order: left, right, top, bottom
float4 XeGTAO_CalculateEdges(float centerZ, float leftZ, float rightZ, float topZ, float bottomZ)
{
    float4 edges = float4(leftZ, rightZ, topZ, bottomZ) - centerZ;
    float slopeLR = (edges.y - edges.x) * 0.5f;
    float slopeTB = (edges.w - edges.z) * 0.5f;
    float4 slopeAdjusted = edges + float4(slopeLR, -slopeLR, slopeTB, -slopeTB);
    edges = min(abs(edges), abs(slopeAdjusted));
    return saturate(1.25f - edges / (centerZ * 0.011f));
}

// 4 edges, 2 bits each, in one unorm8 channel
float XeGTAO_PackEdges(float4 edges)
{
    edges = round(saturate(edges) * 2.9f);
    return dot(edges, float4(64.0f / 255.0f, 16.0f / 255.0f, 4.0f / 255.0f, 1.0f / 255.0f));
}

float4 XeGTAO_UnpackEdges(float packedValue)
{
    uint p = uint(packedValue * 255.5f);
    float4 edges;
    edges.x = float((p >> 6) & 0x03u) / 3.0f;
    edges.y = float((p >> 4) & 0x03u) / 3.0f;
    edges.z = float((p >> 2) & 0x03u) / 3.0f;
    edges.w = float((p >> 0) & 0x03u) / 3.0f;
    return saturate(edges);
}

float3 XeGTAO_CalculateNormal(float4 edges, float3 center, float3 left, float3 right, float3 top, float3 bottom)
{
    float4 accepted = saturate(float4(edges.x * edges.z,
                                      edges.z * edges.y,
                                      edges.y * edges.w,
                                      edges.w * edges.x) + 0.01f);
    left   = normalize(left - center);
    right  = normalize(right - center);
    top    = normalize(top - center);
    bottom = normalize(bottom - center);

    float3 normal = accepted.x * cross(top, left)
                  + accepted.y * cross(right, top)
                  + accepted.z * cross(bottom, right)
                  + accepted.w * cross(left, bottom);
    return normalize(normal);
}

// Hilbert curve index in a 64x64 tile, feeds the R2 sequence for blue noise like sampling
uint HilbertIndex(uint posX, uint posY)
{
    uint index = 0u;
    for (uint curLevel = XE_HILBERT_WIDTH / 2u; curLevel > 0u; curLevel /= 2u)
    {
        uint regionX = (posX & curLevel) > 0u ? 1u : 0u;
        uint regionY = (posY & curLevel) > 0u ? 1u : 0u;
        index += curLevel * curLevel * ((3u * regionX) ^ regionY);
        if (regionY == 0u)
        {
            if (regionX == 1u)
            {
                posX = (XE_HILBERT_WIDTH - 1u) - posX;
                posY = (XE_HILBERT_WIDTH - 1u) - posY;
            }
            uint temp = posX;
            posX = posY;
            posY = temp;
        }
    }
    return index;
}

#endif
