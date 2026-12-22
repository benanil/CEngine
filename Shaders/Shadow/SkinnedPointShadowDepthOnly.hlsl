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
StructuredBuffer<PointShadowMatrix>   sPointShadowSides   : register(t4);
StructuredBuffer<PrimitiveGroupLOD>   sPrimitiveGroupLODs : register(t5);

cbuffer vs_params : register(b0, space1)
{
    uint uShadowSideIndex;
};

struct VSInput {
    f16_4_io  aPos          : POSITION0;
    uint      aTangentSpace : TANGENT0;
    f16_2_io  aTexCoords    : TEXCOORD0;
    uint4     aJoints       : BLENDINDICES0;
    uint      aWeights      : BLENDWEIGHT0;
};

struct VSOutput {
    float4 position     : SV_Position;
#if defined(IS_WEB) || defined(IS_MOBILE) // mobile gpus (Mali) lack shaderClipDistance
    // clip distances are an optional WebGPU feature: interpolate them and discard per face tile in frag instead
    float4 clipDistance : TEXCOORD1;
#else
    float4 clipDistance : SV_ClipDistance;
#endif
};

float4 AtlasPointShadowClip(float4 clip, uint face)
{
    clip.x = (clip.x + (float(face) * 2.0f - 5.0f) * clip.w) * (1.0f / 6.0f);
    return clip;
}

VSOutput MakeAtlasOutput(float4 clip, uint face)
{
    VSOutput output;
    output.position = AtlasPointShadowClip(clip, face);
    output.clipDistance = float4(clip.x + clip.w, clip.w - clip.x, clip.y + clip.w, clip.w - clip.y);
    return output;
}

#include "../DrawInstance.hlsl"

VSOutput vert(VSInput input,
              uint instanceID : SV_InstanceID DRAW_INDEX_PARAM)
{
    uint entityInstanceID = instanceID / POINT_SHADOW_FACE_COUNT;
    uint face         = instanceID % POINT_SHADOW_FACE_COUNT;
    DrawInstance draw = ResolveDrawInstance(sDrawSparseIndices, sEntities, sPrimitiveGroups, entityInstanceID, uint(MAX_ANIM_INSTANCES), DRAW_ID(0u));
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

    float4 clip = MulPointShadowSide(sPointShadowSides[uShadowSideIndex + face], float4(finalWorldPos, 1.0));
    return MakeAtlasOutput(clip, face);
}

#if defined(IS_WEB) || defined(IS_MOBILE) // mobile gpus (Mali) lack shaderClipDistance
float frag(float4 position : SV_Position, float4 clipDistance : TEXCOORD1) : SV_Target0
{
    if (any(clipDistance < 0.0f)) discard;
#else
float frag(float4 position : SV_Position) : SV_Target0
{
#endif
    return position.z;
}
