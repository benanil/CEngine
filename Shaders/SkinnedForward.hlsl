// Forward+ opaque skinned pass. Vertex stage matches Skinned.hlsl (re-skins the tangent
// frame from the bone matrices); fragment stage shades fully like SurfaceForward.hlsl.
#include "../Include/RenderLimits.h"
#include "TextureSampling.hlsl"
#include "PBR.hlsl"
#include "Bitpack.hlsl"
#include "Math.hlsl"
#include "AnimatedTransform.hlsl"
#include "Shadow/Shadow.hlsl"
#include "Entity.hlsl"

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
    float4 uSunColor; // rgb direct light scale, w day / ambient scale (leaf glow)
    float4 uSkyLight; // x sky diffuse scale (includes the scene's ambient boost), y sky specular scale, z 1 in a probe capture
    float4 uAmbientFill; // rgb flat diffuse light: the night fill, plus the whole ambient while sky lighting is off. w 1 = sky lighting
};

cbuffer probe_params : register(b1, space3)
{
    float4 uProbeCount; // see ReflectionProbes.hlsl
    float4 uProbeFade[MAX_REFLECTION_PROBES / 4];
    ReflectionProbeGPU uProbes[MAX_REFLECTION_PROBES];
};

StructuredBuffer<Entity>         sEntities            : register(t0);
StructuredBuffer<PrimitiveGroup> sPrimitiveGroups     : register(t1);
StructuredBuffer<uint>           sDrawSparseIndices   : register(t2);
StructuredBuffer<uint>           sBoneMtx             : register(t3);
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades : register(t4);
StructuredBuffer<PrimitiveGroupLOD> sPrimitiveGroupLODs : register(t5); // C binds it right after the cascades

Texture2DArray<float4> AlbedoPages            : register(t0, space2);
Texture2DArray<float2> NormalPages            : register(t1, space2);
Texture2DArray<float2> MetallicRoughnessPages : register(t2, space2);
Texture2D<float>       ShadowMap              : register(t3, space2);
Texture2DArray<float>  PointShadowTexture     : register(t4, space2);
Texture2DArray<float>  SpotShadowTexture      : register(t5, space2);
Texture2D<float>       AmbientOcclusion       : register(t6, space2);
Texture2D<float>       ContactShadow          : register(t7, space2);
Texture2D<float4>      Reflection             : register(t8, space2); // SSRCompute.hlsl, rgb premultiplied by confidence a
Texture2D<float4>      SkyEnvironment         : register(t9, space2);  // SkyEnvironmentCompute.hlsl, roughness mips
Texture2D<float4>      SkyIrradiance          : register(t10, space2); // SkyIrradianceCompute.hlsl, diffuse ambient
Texture2DArray<float4> ProbeEnvironment       : register(t11, space2); // ReflectionProbeFilterCompute.hlsl, layer per probe
Texture2DArray<float4> ProbeIrradiance        : register(t12, space2); // SkyIrradianceCompute.hlsl per probe layer
Texture2D<float>       DistantShadowMap       : register(t13, space2); // sun shadow past the cascades

SamplerState           Sampler                : register(s0, space2);
SamplerState           ShadowSampler          : register(s3, space2);
SamplerState           PointShadowSampler     : register(s4, space2);
SamplerState           SpotShadowSampler      : register(s5, space2);
SamplerState           ReflectionSampler      : register(s8, space2); // trilinear clamp, the mip is the blur
SamplerState           SkyEnvSampler          : register(s9, space2);  // trilinear, u repeats, v clamps

StructuredBuffer<MaterialGPU>        sMaterials          : register(t14, space2);
StructuredBuffer<TextureDescriptor>  sTextureDescriptors : register(t15, space2);
StructuredBuffer<LightGPU>           sLights             : register(t16, space2);
StructuredBuffer<uint2>              sLightGrid          : register(t17, space2);
StructuredBuffer<uint>               sLightIndex         : register(t18, space2);
StructuredBuffer<PointShadowMatrix>  PointShadowMatrices : register(t19, space2);
StructuredBuffer<PointShadowMatrix>  SpotShadowMatrices  : register(t20, space2);

#include "LocalLights.hlsl"
#include "ReflectionProbes.hlsl"
#define WET_REGISTER b2
#include "Wetness.hlsl"

struct VSInput
{
    f16_4_io  aPos          : POSITION0;
    uint      aTangentSpace : TANGENT0;
    f16_2_io  aTexCoords    : TEXCOORD0;
    uint4     aJoints       : BLENDINDICES0;
    uint      aWeights      : BLENDWEIGHT0;
};

struct VSOutput
{
    float4   position   : SV_Position;
    f16_2_io texCoords  : TEXCOORD0;
    f16_3_io normal     : NORMAL;
    f16_3_io tangent    : TANGENT0;
    f16_3_io bitangent  : TEXCOORD1;
    float4   shadowPos0 : TEXCOORD3;
    float4   shadowPos1 : TEXCOORD4;
    float4   shadowPos2 : TEXCOORD5;
    float4   distantShadowPos : TEXCOORD9;
    float    viewDepth  : TEXCOORD6;
    float3   worldPos   : TEXCOORD11;
#ifdef CAMERA_DITHER_SKINNED
    float3   toCamera   : TEXCOORD12; // same math as SkinnedDepthOnly, so near camera dissolve holes match
#endif
    nointerpolation float3 cascadeSplits : TEXCOORD7;
    nointerpolation uint   materialIndex : TEXCOORD8;
    nointerpolation uint   tint          : TEXCOORD10; // srgb, 0: none
};

#include "DrawInstance.hlsl"

VSOutput vert(VSInput input, uint instanceID : SV_InstanceID DRAW_INDEX_PARAM)
{
    DrawInstance draw = ResolveDrawInstance(sDrawSparseIndices, sEntities, sPrimitiveGroups, instanceID, uint(MAX_ANIM_INSTANCES), DRAW_ID(0u));
    uint           denseIdx     = draw.denseIdx;
    Entity         entity       = draw.entity;
    uint           primitiveIdx = draw.primitiveIdx;
    uint           lod          = draw.lod;
    PrimitiveGroup group        = draw.group;
    f16_4  insRot   = EntityGetRotation(entity);
    f16_3  insScale = EntityGetScale(entity);

    float4x3 animMat = VertexAnimate(sBoneMtx, EntityGetSparseID(entity) * MAX_BONES, input.aJoints, input.aWeights);
    float3 pos = mul(float4(input.aPos.xyz, 1.0), animMat);
    float3 finalWorldPos = AnimatedWorldPos(pos, float4(insRot), float3(insScale), entity.position.xyz);

    f16_3 restNormal, restTangent;
    UnpackNormalTangent(input.aTangentSpace, restNormal, restTangent);
    f16 tangentHandedness = UnpackTangentHandedness(input.aTangentSpace);

    f16_3x3 rotMat = transpose((f16_3x3)animMat);
    f16_3x3 tbn;
    tbn[2] = normalize(QMulVec3(mul(rotMat, f16_4(restNormal,  f16(0.0))), insRot));
    tbn[1] = normalize(Orthonormalize(QMulVec3(mul(rotMat, f16_4(restTangent, f16(0.0))), insRot), tbn[2]));

    VSOutput o;
    o.position  = mul(uViewProj, float4(finalWorldPos, 1.0));
    o.texCoords = input.aTexCoords;
    o.normal    = tbn[2];
    o.tangent   = tbn[1];
    o.bitangent = cross(tbn[2], tbn[1]) * tangentHandedness;
    o.worldPos  = finalWorldPos;
#ifdef CAMERA_DITHER_SKINNED
    o.toCamera  = uCameraPosition.xyz - finalWorldPos;
#endif
    ShadowCascadeBuffer cascades = sShadowCascades[0];
    o.shadowPos0 = MulShadowCascade(cascades, 0u, float4(finalWorldPos, 1.0));
    o.shadowPos1 = MulShadowCascade(cascades, 1u, float4(finalWorldPos, 1.0));
    o.shadowPos2 = MulShadowCascade(cascades, 2u, float4(finalWorldPos, 1.0));
    o.distantShadowPos = MulShadowCascade(cascades, SHADOW_DISTANT_INDEX, float4(finalWorldPos, 1.0));
    o.viewDepth = dot(finalWorldPos - uCameraPosition.xyz, uCameraForward.xyz);
    o.cascadeSplits = cascades.splitDistances.xyz;
    o.materialIndex = PrimitiveGroup_MaterialIndex(group) | (EntityGetFade(entity) << MATERIAL_FADE_SHIFT);
    o.tint = sBoneMtx[(EntityGetSparseID(entity) * MAX_BONES + INSTANCE_TINT_BONE) * AnimMtxNumF32];
    return o;
}

float4 frag(VSOutput input) : SV_Target0
{
#ifdef CAMERA_DITHER_SKINNED
    if (CameraDitherDiscarded(input.toCamera, input.position.xy)) discard;
#endif
    // entity dissolve (a creature fading in), the same test in the depth and the color pass
    if (EntityDitherDiscarded(UnpackMaterialFade(input.materialIndex), input.position.xy)) discard;
    MaterialGPU material = sMaterials[input.materialIndex & ((1u << MATERIAL_FADE_SHIFT) - 1u)];
    TextureDescriptor albedo = sTextureDescriptors[material.AlbedoNormalDescriptor & 0xFFFF];
    TextureDescriptor normalDesc = sTextureDescriptors[(material.AlbedoNormalDescriptor >> 16)];
    TextureDescriptor mrDesc = sTextureDescriptors[material.metallicRoughnessDescriptorAndFlags & 0xFFFF];

    f16_4 albedoSample = SampleTexturePageRGBA(AlbedoPages, Sampler, albedo, float2(input.texCoords), f16_4(1.0, 1.0, 1.0, 1.0));
    float4 baseFactor = UnpackColor4Uint(material.baseColorFactor);
    AlphaClipMaterial(material, float(albedoSample.a));
    f16_3 baseColor = SRGBToLinear(albedoSample.rgb) * f16_3(baseFactor.rgb);
    if (input.tint != 0u) baseColor *= SRGBToLinear(f16_3(UnpackColor4Uint(input.tint).rgb));

    f16_3 tangentNormal = DecodeNormalRG16(SampleTexturePageRG(NormalPages, Sampler, normalDesc, float2(input.texCoords), f16_2(0.5, 0.5)));
    f16_2 mr = SampleTexturePageRG(MetallicRoughnessPages, Sampler, mrDesc, float2(input.texCoords), f16_2(1.0, 1.0));

    f16_3 normal16 = normalize(tangentNormal.x * normalize(f16_3(input.tangent)) +
                               tangentNormal.y * normalize(f16_3(input.bitangent)) +
                               tangentNormal.z * normalize(f16_3(input.normal)));
    float3 N = float3(normal16); // shadows, wetness and the sky lookup
    float metallicFactor  = float((material.metallicRoughnessFactor >> 16u) & 0xFFFFu) * (1.0f / 65535.0f);
    float roughnessFactor = float(material.metallicRoughnessFactor & 0xFFFFu) * (1.0f / 65535.0f);
    f16 metallic  = mr.x * f16(metallicFactor);
    f16 roughness = mr.y * f16(roughnessFactor);

    float shadow = SampleCascadedShadow(ShadowMap, ShadowSampler, DistantShadowMap,
                                        input.shadowPos0, input.shadowPos1, input.shadowPos2, input.distantShadowPos,
                                        input.viewDepth, input.cascadeSplits, N, uSunDirection.xyz, input.position.xy);

    roughness = f16(SpecularAntiAliasing(float(roughness), ddx(N), ddy(N)));
    ApplyWetness(input.worldPos, N, saturate(metallic), baseColor, roughness);

    float3 worldPos = input.worldPos;
    float3 viewDir = uCameraPositionPS.xyz - worldPos;
    float2 uv = (input.position.xy) / float2(uOutputSize);
    float ao = AmbientOcclusion.SampleLevel(Sampler, uv, 0.0f);
    shadow *= ContactShadow.SampleLevel(Sampler, uv, 0.0f);

    metallic = saturate(metallic);
    roughness = saturate(roughness);
    float3 color = ApplyPBR(baseColor, normal16, viewDir, metallic, roughness,
                            saturate(shadow), uSunDirection.xyz, uSunColor);
    // a reflection probe capture (uSkyLight.z) sees the sun and the sky only: the light clusters, SSR and the
    // probes all belong to the main camera, and a probe must not reflect itself
    bool probeCapture = uSkyLight.z > 0.5f;
    if (!probeCapture)
        color += AccumulateClusterLights(baseColor, normal16, viewDir, metallic, roughness,
                                         worldPos, ao, uv, input.viewDepth);
    float4 reflection = Reflection.SampleLevel(ReflectionSampler, uv, ScreenSpaceReflectionLod(float(roughness)));
    if (probeCapture) reflection = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float3 diffuseLight = uAmbientFill.rgb;
    float3 specularLight = float3(0.0f, 0.0f, 0.0f);
#if SKY_IBL
    if (uAmbientFill.w > 0.5f)
    {
        SkyLookup sky = MakeSkyLookup(N, normalize(viewDir), float(roughness));
        float3 irradiance = SampleSkyIrradiance(SkyIrradiance, SkyEnvSampler, sky.normalUV);
        float3 environment = SampleSkySpecular(SkyEnvironment, SkyEnvSampler, sky);
        if (!probeCapture) ApplyReflectionProbes(worldPos, length(viewDir.xz), sky, environment, irradiance);
        diffuseLight += irradiance * uSkyLight.x;
        specularLight = environment * uSkyLight.y;
    }
#endif
    color += ApplyAmbientLighting(baseColor, normal16, viewDir, metallic, roughness, f16(ao),
                                  f16_3(diffuseLight), f16_3(specularLight), f16_4(reflection));
    return float4(color, 1.0f);
}
