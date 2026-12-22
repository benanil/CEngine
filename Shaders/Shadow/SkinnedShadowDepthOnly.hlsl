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

#include "../DrawInstance.hlsl"

float4 vert(VSInput input,
            uint instanceID : SV_InstanceID DRAW_INDEX_PARAM) : SV_Position
{
    DrawInstance draw = ResolveDrawInstance(sDrawSparseIndices, sEntities, sPrimitiveGroups, instanceID, uint(MAX_ANIM_INSTANCES), DRAW_ID(0u));
    uint           denseIdx     = draw.denseIdx;
    Entity         entity       = draw.entity;
    uint           primitiveIdx = draw.primitiveIdx;
    uint           lod          = draw.lod;
    PrimitiveGroup group        = draw.group;
    f16_4 insRot = EntityGetRotation(entity);
    f16_3 insScale = EntityGetScale(entity);

    f16_4x3 animMat = VertexAnimatef16(sBoneMtx, EntityGetSparseID(entity) * MAX_BONES, input.aJoints, input.aWeights);
    f16_3 pos = mul(f16_4(input.aPos.xyz, 1.0), animMat);
    float3 finalWorldPos = AnimatedWorldPos(float3(pos), float4(insRot), float3(insScale), entity.position.xyz);

    return MulShadowCascade(sShadowCascades[0], uCascadeIndex, float4(finalWorldPos, 1.0));
}

float frag(float4 position : SV_Position) : SV_Target0
{
    return ShadowCasterDepth(position.z);
}
