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
    float4 position     : SV_Position;
#if defined(IS_WEB) || defined(IS_MOBILE) // mobile gpus (Mali) lack shaderClipDistance
    // clip distances are an optional WebGPU feature: interpolate them and discard per face tile in frag instead
    float4 clipDistance : TEXCOORD1;
#else
    float4 clipDistance : SV_ClipDistance;
#endif
    nointerpolation uint fade : TEXCOORD0;
};

float4 AtlasPointShadowClip(float4 clip, uint face)
{
    clip.x = (clip.x + (float(face) * 2.0f - 5.0f) * clip.w) * (1.0f / 6.0f);
    return clip;
}

VSOutput MakeAtlasOutput(float4 clip, uint face)
{
    VSOutput output = (VSOutput)0;
    output.position = AtlasPointShadowClip(clip, face);
    output.clipDistance = float4(clip.x + clip.w, clip.w - clip.x, clip.y + clip.w, clip.w - clip.y);
    return output;
}

#include "../DrawInstance.hlsl"

VSOutput vert(VSInput input, uint instanceID : SV_InstanceID DRAW_INDEX_PARAM)
{
    uint face = instanceID % POINT_SHADOW_FACE_COUNT;
    uint entityInstanceID = instanceID / POINT_SHADOW_FACE_COUNT;
    DrawInstance draw = ResolveDrawInstance(sDrawSparseIndices, sEntities, sPrimitiveGroups, entityInstanceID, MAX_ENTITY, DRAW_ID(0u));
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
    float4 clip = MulPointShadowSide(sPointShadowSides[uShadowSideIndex + face], float4(finalWorldPos, 1.0));
    VSOutput output = MakeAtlasOutput(clip, face);
    output.fade = EntityGetFade(entity);
    return output;
}

#if defined(IS_WEB) || defined(IS_MOBILE) // mobile gpus (Mali) lack shaderClipDistance
float frag(float4 position : SV_Position, float4 clipDistance : TEXCOORD1, nointerpolation uint fade : TEXCOORD0) : SV_Target0
{
    if (any(clipDistance < 0.0f)) discard;
#else
float frag(float4 position : SV_Position, nointerpolation uint fade : TEXCOORD0) : SV_Target0
{
#endif
    if (EntityDitherDiscarded(fade, position.xy)) discard;
    return position.z;
}
