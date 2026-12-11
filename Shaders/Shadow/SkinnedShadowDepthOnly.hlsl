#include "../../Include/RenderLimits.h"
#include "../CommonStructs.hlsl"
#include "../Bitpack.hlsl"
#include "../Math.hlsl"
#include "../AnimatedTransform.hlsl"
#include "Shadow.hlsl"
#include "Entity.hlsl"

StructuredBuffer<Entity>              sEntities           : register(t0);
StructuredBuffer<PrimitiveGroup>      sPrimitiveGroups    : register(t1);
StructuredBuffer<uint>                sDrawSparseIndices  : register(t2);
StructuredBuffer<uint>                sBoneMtx            : register(t3);
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades     : register(t4);
StructuredBuffer<PrimitiveGroupLOD>   sPrimitiveGroupLODs : register(t5);

cbuffer vs_params : register(b0, space1)
{
    uint uCascadeIndex;
};

struct VSInput
{
    f16_4_io  aPos          : POSITION0;
    uint      aTangentSpace : TANGENT0;
    f16_2_io  aTexCoords    : TEXCOORD0;
    uint4     aJoints       : BLENDINDICES0;
    uint      aWeights      : BLENDWEIGHT0;
};

#ifdef IS_WEB
float4 vert(VSInput input,
            uint instanceID : SV_InstanceID) : SV_Position
#else
float4 vert(VSInput input,
            uint instanceID : SV_InstanceID,
            [[vk::builtin("DrawIndex")]] uint drawID : DRAWINDEX) : SV_Position
#endif
{
#ifdef IS_WEB
    // web: no DrawIndex, instanceID is the sparse index slot (firstInstance contract in CullDrawArgsCompute.hlsl)
    uint denseIdx = sDrawSparseIndices[instanceID];
    Entity entity = sEntities[denseIdx];
    uint primitiveIdx = EntityGetPrimitiveID(entity);
    uint lod = instanceID / uint(MAX_ANIM_INSTANCES);
    PrimitiveGroup group = sPrimitiveGroups[primitiveIdx];
#else
    uint primitiveIdx = drawID / MESH_LOD_COUNT;
    uint lod = drawID - primitiveIdx * MESH_LOD_COUNT;
    PrimitiveGroup group = sPrimitiveGroups[primitiveIdx];
    uint denseIdx  = sDrawSparseIndices[lod * uint(MAX_ANIM_INSTANCES) + PrimitiveGroup_EntityOffset(group) + instanceID];
    Entity entity = sEntities[denseIdx];
#endif
    f16_4 insRot = EntityGetRotation(entity);
    f16_3 insScale = EntityGetScale(entity);

    f16_4x3 animMat = VertexAnimatef16(sBoneMtx, denseIdx * MAX_BONES, input.aJoints, input.aWeights);
    f16_3 pos = mul(f16_4(input.aPos.xyz, 1.0), animMat);
    float3 finalWorldPos = AnimatedWorldPos(float3(pos), float4(insRot), float3(insScale), entity.position.xyz);

    return MulShadowCascade(sShadowCascades[0], uCascadeIndex, float4(finalWorldPos, 1.0));
}

float frag(float4 position : SV_Position) : SV_Target0
{
    return ShadowCasterDepth(position.z);
}
