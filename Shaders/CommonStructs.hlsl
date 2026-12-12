#ifndef COMMON_STRUCTS
#define COMMON_STRUCTS

#include "Common.hlsl"
#include "../Include/RenderLimits.h"
#include "../Include/GPUStructs.h"

typedef PrimitiveGroupGPU PrimitiveGroup;

uint PrimitiveGroup_EntityOffset(PrimitiveGroup group)
{
    return group.aabbMinEntity.w;
}

uint PrimitiveGroup_NumEntities(PrimitiveGroup group)
{
    return group.aabbMaxMaterial.w >> 16u;
}

uint PrimitiveGroup_MaterialIndex(PrimitiveGroup group)
{
    return group.aabbMaxMaterial.w & 0xFFFFu;
}

float3 PrimitiveGroup_AABBMin(PrimitiveGroup group)
{
    return asfloat(group.aabbMinEntity.xyz);
}

float3 PrimitiveGroup_AABBMax(PrimitiveGroup group)
{
    return asfloat(group.aabbMaxMaterial.xyz);
}

#define MATERIAL_FLAG_ALPHA_MASK       (1u << 0)
#define MATERIAL_FLAG_ALPHA_ALL_LODS   (1u << 1)
#define MATERIAL_ALPHA_CUTOFF_SHIFT    8u
#define MATERIAL_ALPHA_CUTOFF_MASK     (0xffu << MATERIAL_ALPHA_CUTOFF_SHIFT)

bool MaterialIsAlphaMasked(u16 flags)
{
    return (flags & MATERIAL_FLAG_ALPHA_MASK) != 0u;
}

bool MaterialAlphaTestsLod(u16 flags, uint lod)
{
    return lod < 1u || (flags & MATERIAL_FLAG_ALPHA_ALL_LODS) != 0u;
}

float MaterialAlphaCutoff(u16 flags)
{
    return float((flags & MATERIAL_ALPHA_CUTOFF_MASK) >> MATERIAL_ALPHA_CUTOFF_SHIFT) * (1.0f / 255.0f);
}

float MaterialBaseAlpha(uint baseColorFactor)
{
    return float(baseColorFactor >> 24u) * (1.0f / 255.0f);
}

void AlphaClipMaterial(MaterialGPU material, float albedoAlpha)
{
	u16 flags = (u16)(material.metallicRoughnessDescriptorAndFlags >> 16);
    if (MaterialIsAlphaMasked(flags) && albedoAlpha * MaterialBaseAlpha(material.baseColorFactor) < MaterialAlphaCutoff(flags))
        discard;
}

#define LIGHT_TYPE_POINT 0u
#define LIGHT_TYPE_SPOT  1u
#define LIGHT_TYPE_RECT  2u

#define LIGHT_FLAG_SHADOWED 1u
#define LIGHT_SHADOW_INDEX_INVALID 0xffu

#define LIGHT_DRAW_FULLSCREEN 1u

#ifdef IS_WEB
float4 LightGPU_UnpackDirectionCone(uint2 packed)
{
    return float4(f16tof32(packed.x & 0xFFFFu), f16tof32(packed.x >> 16), f16tof32(packed.y & 0xFFFFu), f16tof32(packed.y >> 16));
}
#define LIGHT_DIRECTION_CONE(light) LightGPU_UnpackDirectionCone((light).directionConePacked)
#else
#define LIGHT_DIRECTION_CONE(light) (light).directionCone
#endif

float3 LightGPU_Color(LightGPU light)
{
    return float3(light.colorShadow & 0xffu,
                  (light.colorShadow >> 8u) & 0xffu,
                  (light.colorShadow >> 16u) & 0xffu) * (1.0f / 255.0f);
}

uint LightGPU_ShadowIndex(LightGPU light)
{
    return (light.colorShadow >> 24u) & 0xffu;
}

float LightGPU_Intensity(LightGPU light)
{
    return f16tof32(light.intensityTypeFlags & 0xffffu);
}

uint LightGPU_Type(LightGPU light)
{
    return (light.intensityTypeFlags >> 16u) & 0xffu;
}

uint LightGPU_Flags(LightGPU light)
{
    return (light.intensityTypeFlags >> 24u) & 0xffu;
}

#endif
