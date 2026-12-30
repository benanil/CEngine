// ALPHA_CLIP_SHADOW: foliage that cuts the leaf textures out of its shadow too, High and Ultra
#ifdef ALPHA_CLIP_SHADOW
#define FOLIAGE_SHADING
#endif
#include "../CommonStructs.hlsl"
#include "../Bitpack.hlsl"
#include "../Math.hlsl"
#include "Shadow.hlsl"
#include "Entity.hlsl"
#ifdef ALPHA_CLIP_SHADOW
#include "../TextureSampling.hlsl"
#endif
#ifdef FOLIAGE_SHADING
#include "../Wind.hlsl"
#endif

cbuffer vs_params : register(b0, space1)
{
    uint uCascadeIndex;
};

StructuredBuffer<Entity>         sEntities         : register(t0);
StructuredBuffer<PrimitiveGroup> sPrimitiveGroups  : register(t1);
StructuredBuffer<uint>           sDrawSparseIndices : register(t2);
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades : register(t3);
#ifdef FOLIAGE_SHADING
StructuredBuffer<MaterialGPU>    sVertexMaterials  : register(t4);
#endif

#ifdef ALPHA_CLIP_SHADOW
StructuredBuffer<MaterialGPU>       sMaterials          : register(t1, space2);
StructuredBuffer<TextureDescriptor> sTextureDescriptors : register(t2, space2);
Texture2DArray<float4> AlbedoPages : register(t0, space2);
SamplerState Sampler               : register(s0, space2);
#endif

struct VSInput
{
    uint2    aPos          : POSITION0;
    uint     aTangentSpace : TANGENT0;
    f16_2_io aTexCoords    : TEXCOORD0;
};

struct VSOutput
{
    float4 position : SV_Position;
    nointerpolation uint fade : TEXCOORD0;
#ifdef ALPHA_CLIP_SHADOW
    f16_2_io texCoords : TEXCOORD1;
    f16_io   alpha     : TEXCOORD2; // of the vertex color
    nointerpolation uint materialIndex : TEXCOORD3; // the lod in the top two bits
#endif
};

#include "../DrawInstance.hlsl"

VSOutput vert(VSInput input, uint instanceID : SV_InstanceID DRAW_INDEX_PARAM)
{
    DrawInstance draw = ResolveDrawInstance(sDrawSparseIndices, sEntities, sPrimitiveGroups, instanceID, MAX_ENTITY, DRAW_ID(0u));
    uint           denseIdx     = draw.denseIdx;
    Entity         entity       = draw.entity;
    uint           primitiveIdx = draw.primitiveIdx;
    uint           lod          = draw.lod;
    PrimitiveGroup group        = draw.group;
    float3 aabbMin = PrimitiveGroup_AABBMin(group);
    float3 aabbMax = PrimitiveGroup_AABBMax(group);

    f16_4 insRot = EntityGetRotation(entity);
    f16_3 insScale = EntityGetScale(entity);
    float3 posNorm = UnpackUnorm16x4(input.aPos).xyz;
    float3 localPos = aabbMin + posNorm * (aabbMax - aabbMin);
    f16_3 worldPos = QMulVec3(f16_3(localPos) * insScale, insRot);
    float3 finalWorldPos = float3(worldPos) + entity.position.xyz;
#if defined(FOLIAGE_SHADING) && !defined(IS_MOBILE) // no wind on mobile, same as the forward pass
    float height = (localPos.y - aabbMin.y) * float(insScale.y);
    finalWorldPos = ApplyFoliageMotion(finalWorldPos, float(input.aTexCoords.y), height, posNorm.y, sVertexMaterials[PrimitiveGroup_MaterialIndex(group)]);
#endif
    VSOutput output;
    output.position = MulShadowCascade(sShadowCascades[0], uCascadeIndex, float4(finalWorldPos, 1.0));
    output.fade = EntityGetFade(entity);
#ifdef ALPHA_CLIP_SHADOW
    output.texCoords = input.aTexCoords;
    output.alpha = f16_io(UnpackAVertexColor(input.aPos).a);
    output.materialIndex = PrimitiveGroup_MaterialIndex(group) | (lod << 30);
#endif
    return output;
}

float frag(VSOutput input) : SV_Target0
{
    float depth = ShadowCasterDepth(input.position.z); // derivative before the discard
    if (EntityDitherDiscarded(input.fade, input.position.xy)) discard;
#ifdef ALPHA_CLIP_SHADOW
    MaterialGPU material = sMaterials[input.materialIndex & 0x03FFFFFFu];
    u16 flags = (u16)(material.metallicRoughnessDescriptorAndFlags >> 16);
    if (MaterialAlphaTestsLod(flags, input.materialIndex >> 30) && MaterialIsAlphaMasked(flags))
    {
        TextureDescriptor albedo = sTextureDescriptors[material.AlbedoNormalDescriptor & 0xFFFF];
        f16_4 albedoSample = SampleTexturePageRGBA(AlbedoPages, Sampler, albedo, float2(input.texCoords), f16_4(1.0, 1.0, 1.0, 1.0));
        AlphaClipMaterial(material, float(albedoSample.a * f16(input.alpha)));
    }
#endif
    return depth;
}
