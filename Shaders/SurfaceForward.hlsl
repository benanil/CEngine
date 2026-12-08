// Forward+ opaque surface pass. Vertex stage matches Surface.hlsl (the deferred G-buffer
// shader); the fragment stage shades fully: sun PBR + cascade shadow + ambient/AO, then
// accumulates the local lights binned into this pixel's screen tile. Output is a single
// HDR color (no G-buffer). Runs after the depth prepass with depth-test LESS_OR_EQUAL and depth-write off.
#include "TextureSampling.hlsl"
#include "Bitpack.hlsl"
#include "Math.hlsl"
#include "Shadow/Shadow.hlsl"
#include "Entity.hlsl"

#define LOD_VISUALIZE 0
#define FOLIAGE_SIMPLE_LOD 2u // foliage at this lod or coarser: no normal and metallic roughness maps, 1 tap shadow

cbuffer vs_params : register(b0, space1)
{
    float4x4 uViewProj;
    float4 uCameraPosition;
    float4 uCameraForward;
};

cbuffer ps_params : register(b0, space3)
{
    float4 uSunDirection;
    float4 uCameraPositionPS;
    uint2  uOutputSize;
    uint   uTilesX;
    uint   uTileSize;
    uint   uLocalLightsEnabled;
    float  ambientBoost;
    uint   uSimplifyDistantLod; // set for foliage
    uint   uPad0;
    float4 uSunColor; // rgb direct light scale, w ambient scale
};

StructuredBuffer<Entity>         sEntities          : register(t0);
StructuredBuffer<PrimitiveGroup> sPrimitiveGroups   : register(t1);
StructuredBuffer<uint>           sDrawSparseIndices : register(t2);

// Fragment sampled textures (space2): material pages + shadow atlases + AO/contact.
Texture2DArray<float4> AlbedoPages            : register(t0, space2);
Texture2DArray<float2> NormalPages            : register(t1, space2);
Texture2DArray<float2> MetallicRoughnessPages : register(t2, space2);
Texture2D<float>       ShadowMap              : register(t3, space2);
Texture2DArray<float>  PointShadowTexture     : register(t4, space2);
Texture2DArray<float>  SpotShadowTexture      : register(t5, space2);
Texture2D<float>       AmbientOcclusion       : register(t6, space2);
Texture2D<float>       ContactShadow          : register(t7, space2);
SamplerState           Sampler                : register(s0, space2);
SamplerState           ShadowSampler          : register(s3, space2);
SamplerState           PointShadowSampler     : register(s4, space2);
SamplerState           SpotShadowSampler      : register(s5, space2);

// Fragment storage buffers (space2), packed after the 8 sampled textures.
StructuredBuffer<MaterialGPU>        sMaterials          : register(t8, space2);
StructuredBuffer<TextureDescriptor>  sTextureDescriptors : register(t9, space2);
StructuredBuffer<LightGPU>           sLights             : register(t10, space2);
StructuredBuffer<uint2>              sLightGrid          : register(t11, space2);
StructuredBuffer<uint>               sLightIndex         : register(t12, space2);
StructuredBuffer<PointShadowMatrix>  PointShadowMatrices : register(t13, space2);
StructuredBuffer<PointShadowMatrix>  SpotShadowMatrices  : register(t14, space2);
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades    : register(t15, space2);

#include "LocalLights.hlsl"

struct VSInput
{
    uint2    aPos          : POSITION0;
    uint     aTangentSpace : TANGENT0;
    f16_2_io aTexCoords    : TEXCOORD0;
};

struct VSOutput
{
    float4   position    : SV_Position;
    f16_2_io texCoords   : TEXCOORD0;
    f16_3_io normal      : NORMAL;
    f16_3_io tangent     : TANGENT0;
    f16_3_io bitangent   : TEXCOORD1;
    float    viewDepth   : TEXCOORD6;
    float3   worldPos    : TEXCOORD11;
    nointerpolation f16_4_io vertexColor : COLOR0;
    nointerpolation uint     materialIndexLod : TEXCOORD8;
};

VSOutput vert(VSInput input, uint instanceID : SV_InstanceID, [[vk::builtin("DrawIndex")]] uint drawID : DRAWINDEX)
{
    uint primitiveIdx = drawID / MESH_LOD_COUNT;
    uint lod = drawID - primitiveIdx * MESH_LOD_COUNT;
    PrimitiveGroup group = sPrimitiveGroups[primitiveIdx];
    uint denseIdx = sDrawSparseIndices[lod * MAX_ENTITY + PrimitiveGroup_EntityOffset(group) + instanceID];
    Entity entity = sEntities[denseIdx];
    float3 aabbMin = PrimitiveGroup_AABBMin(group);
    float3 aabbMax = PrimitiveGroup_AABBMax(group);
    f16_4  insRot   = EntityGetRotation(entity);
    f16_3  insScale = EntityGetScale(entity);

    f16_3x3 tbn;
    UnpackNormalTangent(input.aTangentSpace, tbn[2], tbn[1]);
    f16 tangentHandedness = UnpackTangentHandedness(input.aTangentSpace);
    tbn[2] = QMulVec3(insRot, tbn[2]);
    tbn[1] = QMulVec3(insRot, tbn[1]);
    tbn[1] = normalize(Orthonormalize(tbn[1], tbn[2]));
    tbn[0] = normalize(cross(tbn[2], tbn[1])) * tangentHandedness;

    float3 localPos = aabbMin + UnpackUnorm16x4(input.aPos).xyz * (aabbMax - aabbMin);
    f16_3 worldPos = QMulVec3(insRot, f16_3(localPos) * insScale);
    float3 finalWorldPos = float3(worldPos) + entity.position.xyz;
    VSOutput o;
    o.position  = mul(uViewProj, float4(finalWorldPos, 1.0));
    o.texCoords = input.aTexCoords;
    o.normal    = normalize(tbn[2]);
    o.tangent   = tbn[1];
    o.bitangent = tbn[0];
    o.vertexColor = f16_4_io(UnpackAVertexColor(input.aPos));
    o.worldPos  = finalWorldPos;
    o.viewDepth = dot(finalWorldPos - uCameraPosition.xyz, uCameraForward.xyz);
    o.materialIndexLod = PrimitiveGroup_MaterialIndex(group) | (EntityGetFade(entity) << MATERIAL_FADE_SHIFT) | (lod << 30);
    return o;
}

float4 frag(VSOutput input) : SV_Target0
{
    if (EntityDitherDiscarded(UnpackMaterialFade(input.materialIndexLod), input.position.xy)) discard;
    MaterialGPU material = sMaterials[input.materialIndexLod & 0x03FFFFFFu];
    TextureDescriptor albedo = sTextureDescriptors[material.AlbedoNormalDescriptor & 0xFFFF];
    TextureDescriptor normalDesc = sTextureDescriptors[(material.AlbedoNormalDescriptor >> 16)];
    TextureDescriptor mrDesc = sTextureDescriptors[material.metallicRoughnessDescriptorAndFlags & 0xFFFF];

    // Untextured materials keep the built-in fallback descriptors, whose atlas pages hold no
    // real data. Substitute neutral values so shading falls back to the material factors:
    // white albedo (baseColor == baseFactor), flat tangent normal, and pass-through metal/rough.
    f16_4 albedoSample = SampleTexturePageRGBA(AlbedoPages, Sampler, albedo, float2(input.texCoords), f16_4(1.0, 1.0, 1.0, 1.0));
    f16_4 baseFactor = UnpackColor4UintF16(material.baseColorFactor);
    f16_4 vertexColor = f16_4(input.vertexColor);
    if (MaterialAlphaTestsLod((u16)(material.metallicRoughnessDescriptorAndFlags >> 16), input.materialIndexLod >> 30))
    {
        AlphaClipMaterial(material, float(albedoSample.a * vertexColor.a));
    }
    else
    {
        albedoSample.a = 1.0f;
        baseFactor.a   = 1.0f;
        vertexColor.a = 1.0f;
    }
    
    f16_3 baseColor = SRGBToLinear(albedoSample.rgb) * f16_3(baseFactor.rgb) * f16_3(vertexColor.rgb);
    float alpha = float(albedoSample.a * baseFactor.a * vertexColor.a);
    // lod is constant over a primitive, so the implicit derivatives inside the branch stay valid
    bool detailMaps = uSimplifyDistantLod == 0u || (input.materialIndexLod >> 30) < FOLIAGE_SIMPLE_LOD;
    f16_2 mr = f16_2(0.0, 1.0); // without the map: not metal, roughness from the material factor
    float3 N = normalize(float3(input.normal));
    if (detailMaps)
    {
        mr = SampleTexturePageRG(MetallicRoughnessPages, Sampler, mrDesc, float2(input.texCoords), f16_2(1.0, 1.0));
        // mr.x = 1.0f - mr.x;
        float3 tangentNormal = DecodeNormalRG(float2(SampleTexturePageRG(NormalPages, Sampler, normalDesc, float2(input.texCoords), f16_2(0.5f, 0.5f))));
        N = normalize(tangentNormal.x * normalize(float3(input.tangent)) +
                      tangentNormal.y * normalize(float3(input.bitangent)) +
                      tangentNormal.z * normalize(float3(input.normal)));
    }

    float metallicFactor  = float((material.metallicRoughnessFactor >> 16u) & 0xFFFFu) * (1.0f / 65535.0f);
    float roughnessFactor = float(material.metallicRoughnessFactor & 0xFFFFu) * (1.0f / 65535.0f);
    float metallic  = float(mr.x) * metallicFactor;
    float roughness = float(mr.y) * roughnessFactor;

    float3 worldPos = input.worldPos;
    float3 viewDir = uCameraPositionPS.xyz - worldPos;
    // ApplyPBR lights the side that faces the viewer. when that side faces away from the sun the
    // direct term is zero whatever the shadow is, so it does not have to be sampled
    float3 litNormal = dot(N, viewDir) < 0.0f ? -N : N;
    float shadow = 1.0f;
    if (dot(litNormal, uSunDirection.xyz) > 0.0f)
    {
        shadow = SampleCascadedShadowWorld(ShadowMap, ShadowSampler, sShadowCascades, worldPos, input.viewDepth,
                                           N, uSunDirection.xyz, input.position.xy, !detailMaps);
    }
    roughness = SpecularAntiAliasing(roughness, ddx(N), ddy(N));

    float2 uv = (input.position.xy) / float2(uOutputSize);
    float ao = AmbientOcclusion.SampleLevel(Sampler, uv, 0.0f);
    shadow *= ContactShadow.SampleLevel(Sampler, uv, 0.0f);
    float3 color = ApplyPBR(float3(baseColor), N, viewDir, saturate(metallic), saturate(roughness),
                            saturate(shadow), ao, uSunDirection.xyz, ambientBoost, uSunColor);
    if (uLocalLightsEnabled != 0u)
        color += AccumulateTileLights(float3(baseColor), N, viewDir, saturate(metallic), saturate(roughness),
                                      worldPos, ao, uint2(input.position.xy), uTilesX, uTileSize);
    #if LOD_VISUALIZE == 1
    color[min(input.lod, 3)] += .2;
    #endif
    return float4(color, alpha);
}
