#include "../CommonStructs.hlsl"
#include "../Bitpack.hlsl"
#include "../Math.hlsl"
#include "Shadow.hlsl"
#include "Entity.hlsl"

cbuffer vs_params : register(b0, space1)
{
    uint uShadowSideIndex;
};

StructuredBuffer<Entity>              sEntities          : register(t0);
StructuredBuffer<PrimitiveGroup>      sPrimitiveGroups   : register(t1);
StructuredBuffer<uint>                sDrawSparseIndices : register(t2);
StructuredBuffer<PointShadowMatrix>   sPointShadowSides  : register(t3);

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
    float3 localPos = aabbMin + UnpackUnorm16x4(input.aPos).xyz * (aabbMax - aabbMin);
    f16_3 worldPos = QMulVec3(insRot, f16_3(localPos) * insScale);
    float3 finalWorldPos = float3(worldPos) + entity.position.xyz;
    VSOutput output;
    output.position = MulPointShadowSide(sPointShadowSides[uShadowSideIndex], float4(finalWorldPos, 1.0));
    output.fade = EntityGetFade(entity);
    return output;
}

float frag(VSOutput input) : SV_Target0
{
    if (EntityDitherDiscarded(input.fade, input.position.xy)) discard;
    return input.position.z;
}
