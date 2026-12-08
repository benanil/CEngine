// leaf and plant sway, ported from the cosmo_tree_gen leaves shader (MIT). every pass that draws leaves has to
// use this so the depth prepass and the forward pass agree on positions
#ifndef WIND_HLSL
#define WIND_HLSL

#include "CommonStructs.hlsl"

#include "MeshPush.hlsl"

cbuffer wind_params : register(b1, space1)
{
    float4 uWind; // xy: direction on the ground plane, z: sway in meters, w: time
    float4 uCharacterPos; // xyz world position, w push radius
};

#define WIND_PLANT_SWAY 0.5f // authored plants relative to tree leaves, reached 1 meter above their base

// every alpha clipped material sways. tree leaf cards (alpha tested on every lod) have uv.y 0 at the tip and
// 1 at the stem. authored plants use texture atlases, they sway by height above the bottom of the mesh instead
float3 ApplyLeafWind(float3 worldPos, float uvY, float height, MaterialGPU material)
{
    u16 flags = (u16)(material.metallicRoughnessDescriptorAndFlags >> 16);
    float weight = (flags & MATERIAL_FLAG_ALPHA_ALL_LODS) != 0u ? saturate(1.0f - uvY) : saturate(height) * WIND_PLANT_SWAY;
    float phase = dot(worldPos, float3(1.0f, 0.7f, 1.3f)) * 0.5f;
    float t = uWind.w;
    float wave = 0.5f * sin(t + phase) + 0.3f * sin(2.0f * t + 1.3f * phase) + 0.2f * sin(5.0f * t + 1.5f * phase);
    worldPos.xz += uWind.xy * (weight * uWind.z * wave);
    return worldPos;
}

// every pass moves foliage through this. heightNorm: 0 bottom of the mesh, 1 top, the bottom bends less
float3 ApplyFoliageMotion(float3 worldPos, float uvY, float height, float heightNorm, MaterialGPU material)
{
    u16 flags = (u16)(material.metallicRoughnessDescriptorAndFlags >> 16);
    if ((flags & MATERIAL_FLAG_ALPHA_MASK) == 0u) return worldPos;
    worldPos = ApplyLeafWind(worldPos, uvY, height, material);
    return worldPos + ApplyMeshPush(worldPos, uCharacterPos) * heightNorm;
}

#endif
