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

#ifdef IS_WEB
VSOutput vert(VSInput input, uint instanceID : SV_InstanceID)
#else
VSOutput vert(VSInput input, uint instanceID : SV_InstanceID, [[vk::builtin("DrawIndex")]] uint drawID : DRAWINDEX)
#endif
{
#ifdef IS_WEB
    // web: no DrawIndex, instanceID is the sparse index slot (firstInstance contract in CullDrawArgsCompute.hlsl)
    uint denseIdx = sDrawSparseIndices[instanceID];
    Entity entity = sEntities[denseIdx];
    uint primitiveIdx = EntityGetPrimitiveID(entity);
    uint lod = instanceID / MAX_ENTITY;
    PrimitiveGroup group = sPrimitiveGroups[primitiveIdx];
#else
    uint primitiveIdx = drawID / MESH_LOD_COUNT;
    uint lod = drawID - primitiveIdx * MESH_LOD_COUNT;
    PrimitiveGroup group = sPrimitiveGroups[primitiveIdx];
    uint denseIdx = sDrawSparseIndices[lod * MAX_ENTITY + PrimitiveGroup_EntityOffset(group) + instanceID];
    Entity entity = sEntities[denseIdx];
#endif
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
