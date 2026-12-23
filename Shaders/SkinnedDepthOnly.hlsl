#include "../Include/RenderLimits.h"
#include "TextureSampling.hlsl"
#include "Bitpack.hlsl"
#include "Math.hlsl"
#include "AnimatedTransform.hlsl"
#include "Entity.hlsl"

cbuffer vs_params : register(b0, space1)
{
    float4x4 uViewProj;
    float4   uCameraPosition; // main camera, for the near camera dissolve
};

StructuredBuffer<Entity>            sEntities           : register(t0);
StructuredBuffer<PrimitiveGroup>    sPrimitiveGroups    : register(t1);
StructuredBuffer<uint>              sDrawSparseIndices  : register(t2);
StructuredBuffer<uint>              sBoneMtx            : register(t3);
StructuredBuffer<PrimitiveGroupLOD> sPrimitiveGroupLODs : register(t4);

StructuredBuffer<MaterialGPU> sMaterials : register(t1, space2);
StructuredBuffer<TextureDescriptor> sTextureDescriptors : register(t2, space2);

Texture2DArray<float4> AlbedoPages : register(t0, space2);
SamplerState           Sampler     : register(s0, space2);

struct VSInput {
    f16_4_io  aPos          : POSITION0;
    uint      aTangentSpace : TANGENT0;
    f16_2_io  aTexCoords    : TEXCOORD0;
    uint4     aJoints       : BLENDINDICES0;
    uint      aWeights      : BLENDWEIGHT0;
};

struct VSOutput {
    float4 position : SV_Position;
    f16_2_io texCoords : TEXCOORD0;
#ifdef CAMERA_DITHER_SKINNED
    float3 toCamera : TEXCOORD2;
#endif
    nointerpolation uint materialIndex : TEXCOORD1;
};

#include "DrawInstance.hlsl"

VSOutput vert(VSInput input, uint instanceID : SV_InstanceID DRAW_INDEX_PARAM,
            uint vertexId : SV_VertexID)
{
    DrawInstance draw = ResolveDrawInstance(sDrawSparseIndices, sEntities, sPrimitiveGroups, instanceID, uint(MAX_ANIM_INSTANCES), DRAW_ID(0u));
    uint           denseIdx     = draw.denseIdx;
    Entity         entity       = draw.entity;
    uint           primitiveIdx = draw.primitiveIdx;
    uint           lod          = draw.lod;
    PrimitiveGroup group        = draw.group;

    f16_4  insRot   = EntityGetRotation(entity);
    f16_3  insScale = EntityGetScale(entity);

    float4x3 animMat = VertexAnimate(sBoneMtx, EntityGetSparseID(entity) * MAX_BONES, input.aJoints, input.aWeights);
    float3 pos = mul(float4(input.aPos.xyz, 1.0), animMat);
    float3 finalWorldPos = AnimatedWorldPos(pos, float4(insRot), float3(insScale), entity.position.xyz);

    VSOutput o;
    o.position = mul(uViewProj, float4(finalWorldPos, 1.0));
    o.texCoords = input.aTexCoords;
#ifdef CAMERA_DITHER_SKINNED
    o.toCamera = uCameraPosition.xyz - finalWorldPos;
#endif
    o.materialIndex = PrimitiveGroup_MaterialIndex(group) | (EntityGetFade(entity) << MATERIAL_FADE_SHIFT);
    return o;
}

float frag(VSOutput input) : SV_Target0
{
#ifdef CAMERA_DITHER_SKINNED
    if (CameraDitherDiscarded(input.toCamera, input.position.xy)) discard;
#endif
    // entity dissolve (a creature fading in), the same test in the depth and the color pass
    if (EntityDitherDiscarded(UnpackMaterialFade(input.materialIndex), input.position.xy)) discard;
    MaterialGPU material = sMaterials[input.materialIndex & ((1u << MATERIAL_FADE_SHIFT) - 1u)];
	u16 flags = (u16)(material.metallicRoughnessDescriptorAndFlags >> 16);
	if (MaterialIsAlphaMasked(flags))
    {
        TextureDescriptor albedo = sTextureDescriptors[material.AlbedoNormalDescriptor & 0xFFFF];
        f16_4 albedoSample = SampleTexturePageRGBA(AlbedoPages, Sampler, albedo, float2(input.texCoords), f16_4(1.0, 1.0, 1.0, 1.0));
        AlphaClipMaterial(material, float(albedoSample.a));
    }
    return input.position.z;
}
