#include "../CommonStructs.hlsl"
#include "../Bitpack.hlsl"
#include "../Math.hlsl"
#include "Shadow.hlsl"
#include "Entity.hlsl"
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
    f16_3 worldPos = QMulVec3(insRot, f16_3(localPos) * insScale);
    float3 finalWorldPos = float3(worldPos) + entity.position.xyz;
#if defined(FOLIAGE_SHADING) && !defined(IS_MOBILE) // no wind on mobile, same as the forward pass
    float height = (localPos.y - aabbMin.y) * float(insScale.y);
    finalWorldPos = ApplyFoliageMotion(finalWorldPos, float(input.aTexCoords.y), height, posNorm.y, sVertexMaterials[PrimitiveGroup_MaterialIndex(group)]);
#endif
    VSOutput output;
    output.position = MulShadowCascade(sShadowCascades[0], uCascadeIndex, float4(finalWorldPos, 1.0));
    output.fade = EntityGetFade(entity);
    return output;
}

float frag(VSOutput input) : SV_Target0
{
    float depth = ShadowCasterDepth(input.position.z); // derivative before the discard
    if (EntityDitherDiscarded(input.fade, input.position.xy)) discard;
    return depth;
}
