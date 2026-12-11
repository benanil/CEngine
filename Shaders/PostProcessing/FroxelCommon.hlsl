#ifndef FROXEL_COMMON_HLSL
#define FROXEL_COMMON_HLSL

#include "../../Include/RenderLimits.h"

// Froxel volume shared by FroxelInjectCompute, FroxelIntegrateCompute and the tonemap.
// x, y follow the screen uv, z is the view depth (along the camera forward) spread exponentially
// between FROXEL_NEAR and FROXEL_FAR. slice coordinate w is 0..1 over the whole depth range.

float FroxelSliceToDepth(float w)
{
    return FROXEL_NEAR * pow(FROXEL_FAR / FROXEL_NEAR, w);
}

float FroxelDepthToSlice(float viewDepth)
{
    return log2(max(viewDepth, FROXEL_NEAR) / FROXEL_NEAR) / log2(FROXEL_FAR / FROXEL_NEAR);
}

// far edge view depth of slice z, the integrated volume stores the fog from the camera up to here
float FroxelSliceFarDepth(uint z)
{
    return FroxelSliceToDepth(float(z + 1u) / float(FROXEL_Z));
}

// texture z coordinate that reads the integrated fog from the camera to viewDepth.
// texel z holds the integral up to its far edge, so the lookup is shifted back half a slice
float FroxelIntegratedCoord(float viewDepth)
{
    return saturate(FroxelDepthToSlice(viewDepth) - 0.5f / float(FROXEL_Z));
}

// world space direction from the camera through a screen uv (reversed-Z, near plane at 1)
float3 FroxelViewRay(float4x4 invViewProj, float3 cameraPos, float2 uv)
{
    float4 clip = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 1.0f, 1.0f);
    float4 world = mul(invViewProj, clip);
    return normalize(world.xyz / world.w - cameraPos);
}

// Henyey-Greenstein phase, cosTheta between the light travel direction and the direction toward the viewer
float FroxelPhaseHG(float cosTheta, float g)
{
    float g2 = g * g;
    float denom = max(1.0f + g2 - 2.0f * g * cosTheta, 1e-4f);
    return (1.0f - g2) / (4.0f * 3.14159265f * denom * sqrt(denom));
}

#endif
