// leaf sway, ported from the cosmo_tree_gen leaves shader (MIT). every pass that draws leaves has to
// use this so the depth prepass and the forward pass agree on positions
#ifndef WIND_HLSL
#define WIND_HLSL

#include "CommonStructs.hlsl"

cbuffer wind_params : register(b1, space1)
{
    float4 uWind; // xy: direction on the ground plane, z: sway in meters, w: time
};

// leaf cards are the materials alpha tested on every lod, their uv.y is 0 at the tip and 1 at the stem
float3 ApplyLeafWind(float3 worldPos, float uvY, MaterialGPU material)
{
    u16 flags = (u16)(material.metallicRoughnessDescriptorAndFlags >> 16);
    if ((flags & MATERIAL_FLAG_ALPHA_ALL_LODS) == 0u) return worldPos;
    float phase = dot(worldPos, float3(1.0f, 0.7f, 1.3f)) * 0.5f;
    float t = uWind.w;
    float wave = 0.5f * sin(t + phase) + 0.3f * sin(2.0f * t + 1.3f * phase) + 0.2f * sin(5.0f * t + 1.5f * phase);
    worldPos.xz += uWind.xy * (saturate(1.0f - uvY) * uWind.z * wave);
    return worldPos;
}

#endif
