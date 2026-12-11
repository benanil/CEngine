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
#ifdef IS_WEB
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

#ifdef IS_WEB
VSOutput vert(VSInput input,
              uint instanceID : SV_InstanceID)
#else
VSOutput vert(VSInput input,
              uint instanceID : SV_InstanceID,
              [[vk::builtin("DrawIndex")]] uint drawID : DRAWINDEX)
#endif
{
    uint entityInstanceID = instanceID / POINT_SHADOW_FACE_COUNT;
    uint face         = instanceID % POINT_SHADOW_FACE_COUNT;
#ifdef IS_WEB
    // web: no DrawIndex, entityInstanceID is the sparse index slot (firstInstance contract in CullDrawArgsCompute.hlsl)
    uint denseIdx = sDrawSparseIndices[entityInstanceID];
    Entity entity = sEntities[denseIdx];
    uint primitiveIdx = EntityGetPrimitiveID(entity);
    uint lod = entityInstanceID / uint(MAX_ANIM_INSTANCES);
    PrimitiveGroup group = sPrimitiveGroups[primitiveIdx];
#else
    uint primitiveIdx = drawID / MESH_LOD_COUNT;
    uint lod          = drawID - primitiveIdx * MESH_LOD_COUNT;

    PrimitiveGroup group  = sPrimitiveGroups[primitiveIdx];
    uint denseIdx = sDrawSparseIndices[lod * uint(MAX_ANIM_INSTANCES) + PrimitiveGroup_EntityOffset(group) + entityInstanceID];
    Entity entity  = sEntities[denseIdx];
#endif

    f16_4 insRot = EntityGetRotation(entity);
    f16_3 insScale = EntityGetScale(entity);

    f16_4x3 animMat = VertexAnimatef16(sBoneMtx, denseIdx * MAX_BONES, input.aJoints, input.aWeights);
    f16_3 pos = mul(f16_4(input.aPos.xyz, 1.0), animMat);
    float3 finalWorldPos = AnimatedWorldPos(float3(pos), float4(insRot), float3(insScale), entity.position.xyz);

    float4 clip = MulPointShadowSide(sPointShadowSides[uShadowSideIndex + face], float4(finalWorldPos, 1.0));
    return MakeAtlasOutput(clip, face);
}

#ifdef IS_WEB
float frag(float4 position : SV_Position, float4 clipDistance : TEXCOORD1) : SV_Target0
{
    if (any(clipDistance < 0.0f)) discard;
#else
float frag(float4 position : SV_Position) : SV_Target0
{
#endif
    return position.z;
}
