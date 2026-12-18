#include "TextureSampling.hlsl"
#include "Bitpack.hlsl"
#include "Math.hlsl"
#include "Entity.hlsl"
#ifdef FOLIAGE_SHADING
#include "Wind.hlsl"
#endif

cbuffer vs_params : register(b0, space1)
{
    float4x4 uViewProj;
    float4   uCameraPosition; // main camera, for the near camera dissolve
};

StructuredBuffer<Entity>         sEntities          : register(t0);
StructuredBuffer<PrimitiveGroup> sPrimitiveGroups   : register(t1);
StructuredBuffer<uint>           sDrawSparseIndices : register(t2);
#ifdef FOLIAGE_SHADING
StructuredBuffer<MaterialGPU>    sVertexMaterials   : register(t3);
#endif
// frag
StructuredBuffer<MaterialGPU>       sMaterials          : register(t1, space2);
StructuredBuffer<TextureDescriptor> sTextureDescriptors : register(t2, space2);
Texture2DArray<float4> AlbedoPages : register(t0, space2);
SamplerState Sampler               : register(s0, space2);

struct VSInput
{
    uint2    aPos          : POSITION0;
    uint     aTangentSpace : TANGENT0;
    f16_2_io aTexCoords    : TEXCOORD0;
};

struct VSOutput
{
    float4 position : SV_Position;
    f16_2_io texCoords : TEXCOORD0;
    f16_4_io vertexColor : COLOR0;
#ifdef CAMERA_DITHER_SURFACE
    float3 toCamera : TEXCOORD2;
#endif
    nointerpolation uint materialIndex : TEXCOORD1;
};

#include "DrawInstance.hlsl"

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

    f16_4  insRot   = EntityGetRotation(entity);
    f16_3  insScale = EntityGetScale(entity);
    float3 posNorm = UnpackUnorm16x4(input.aPos).xyz;
    float3 localPos = aabbMin + posNorm * (aabbMax - aabbMin);
    f16_3  worldPos = QMulVec3(insRot, f16_3(localPos) * insScale);
    float3 finalWorldPos = float3(worldPos) + entity.position.xyz;
#if defined(FOLIAGE_SHADING) && !defined(IS_MOBILE) // no wind on mobile, same as the forward pass
    float height = (localPos.y - aabbMin.y) * float(insScale.y);
    finalWorldPos = ApplyFoliageMotion(finalWorldPos, float(input.aTexCoords.y), height, posNorm.y, sVertexMaterials[PrimitiveGroup_MaterialIndex(group)]);
#endif

    VSOutput o;
    o.position = mul(uViewProj, float4(finalWorldPos, 1.0));
    o.texCoords = input.aTexCoords;
    o.vertexColor = f16_4_io(UnpackAVertexColor(input.aPos));
#ifdef CAMERA_DITHER_SURFACE
    o.toCamera = uCameraPosition.xyz - finalWorldPos;
#endif
    o.materialIndex = PrimitiveGroup_MaterialIndex(group) | (EntityGetFade(entity) << MATERIAL_FADE_SHIFT) | (lod << 30);
    return o;
}

#ifdef IS_WEB // the msaa foliage depth pass has an rgba16f target, webgpu wants an output for every channel even when none is written
#define DepthOutput float4
#else
#define DepthOutput float
#endif

DepthOutput frag(VSOutput input) : SV_Target0
{
#ifdef CAMERA_DITHER_SURFACE
    if (SurfaceDitherDiscarded(UnpackMaterialFade(input.materialIndex), input.toCamera, input.position.xy)) discard;
#else
    if (EntityDitherDiscarded(UnpackMaterialFade(input.materialIndex), input.position.xy)) discard;
#endif
    MaterialGPU material = sMaterials[input.materialIndex & 0x03FFFFFFu];
	u16 flags = (u16)(material.metallicRoughnessDescriptorAndFlags >> 16);
	if (MaterialAlphaTestsLod(flags, input.materialIndex >> 30) && MaterialIsAlphaMasked(flags))
    {
        TextureDescriptor albedo = sTextureDescriptors[material.AlbedoNormalDescriptor & 0xFFFF];
        f16_4 albedoSample = SampleTexturePageRGBA(AlbedoPages, Sampler, albedo, float2(input.texCoords), f16_4(1.0, 1.0, 1.0, 1.0));
        AlphaClipMaterial(material, float(albedoSample.a * f16_4(input.vertexColor).a));
    }
    return (DepthOutput)input.position.z;
}
