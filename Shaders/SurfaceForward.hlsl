// Forward+ opaque surface pass. Vertex stage matches Surface.hlsl (the deferred G-buffer
// shader); the fragment stage shades fully: sun PBR + cascade shadow + ambient/AO, then
// accumulates the local lights binned into this pixel's screen tile. Output is a single
// HDR color (no G-buffer). Runs after the depth prepass with depth-test LESS_OR_EQUAL and depth-write off.
#include "TextureSampling.hlsl"
#include "Bitpack.hlsl"
#include "Math.hlsl"
#include "Shadow/Shadow.hlsl"
#include "Entity.hlsl"
#ifdef FOLIAGE_SHADING
#include "Wind.hlsl"
#include "SubsurfaceScattering.hlsl"
#endif

#define LOD_VISUALIZE 0
#define DEFAULT_TEXTURE_DESCRIPTORS 4u // TextureSystem.c, lower ids: the material has no map of its own
#define LEAF_TRANSMISSION  float3(0.45f, 0.5f, 0.25f) // sunlight coming through a leaf
#define LEAF_IMPOSTOR_AO    0.5f  // impostor planes get no screen space ao, a real canopy darkens itself
#define LEAF_SSS_DISTORTION 0.2f // how much the leaf normal bends the glow
#ifdef IS_MOBILE
    #define FOLIAGE_SIMPLE_LOD  1u // foliage at this lod or coarser: no normal and metallic roughness maps, 1 tap shadow
#else
    #define FOLIAGE_SIMPLE_LOD  2u // foliage at this lod or coarser: no normal and metallic roughness maps, 1 tap shadow
#endif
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

StructuredBuffer<Entity>         sEntities          : register(t0);
StructuredBuffer<PrimitiveGroup> sPrimitiveGroups   : register(t1);
StructuredBuffer<uint>           sDrawSparseIndices : register(t2);
#ifdef FOLIAGE_SHADING
StructuredBuffer<MaterialGPU>    sVertexMaterials   : register(t3);
#endif

// Fragment sampled textures (space2): material pages + shadow atlases + AO/contact.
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

// Fragment storage buffers (space2), packed after the 8 sampled textures.
StructuredBuffer<MaterialGPU>        sMaterials          : register(t14, space2);
StructuredBuffer<TextureDescriptor>  sTextureDescriptors : register(t15, space2);
StructuredBuffer<LightGPU>           sLights             : register(t16, space2);
StructuredBuffer<uint2>              sLightGrid          : register(t17, space2);
StructuredBuffer<uint>               sLightIndex         : register(t18, space2);
StructuredBuffer<PointShadowMatrix>  PointShadowMatrices : register(t19, space2);
StructuredBuffer<PointShadowMatrix>  SpotShadowMatrices  : register(t20, space2);
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades    : register(t21, space2);

#include "LocalLights.hlsl"
#include "ReflectionProbes.hlsl"
#define WET_REGISTER b2
#include "Wetness.hlsl"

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
#ifdef CAMERA_DITHER_SURFACE
    float3   toCamera    : TEXCOORD12; // same math as the depth prepass, so near camera dissolve holes match
#endif
    f16_4_io vertexColor : COLOR0; // interpolated, like the depth prepass that alpha tests with it
    nointerpolation uint     materialIndexLod : TEXCOORD8;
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

    f16_3x3 tbn;
    UnpackNormalTangent(input.aTangentSpace, tbn[2], tbn[1]);
    f16 tangentHandedness = UnpackTangentHandedness(input.aTangentSpace);
    tbn[2] = QMulVec3(tbn[2], insRot);
    tbn[1] = QMulVec3(tbn[1], insRot);
    tbn[1] = normalize(Orthonormalize(tbn[1], tbn[2]));
    tbn[0] = normalize(cross(tbn[2], tbn[1])) * tangentHandedness;

    float3 posNorm = UnpackUnorm16x4(input.aPos).xyz;
    float3 localPos = aabbMin + posNorm * (aabbMax - aabbMin);
    f16_3 worldPos = QMulVec3(f16_3(localPos) * insScale, insRot);
    float3 finalWorldPos = float3(worldPos) + entity.position.xyz;
#if defined(FOLIAGE_SHADING) && !defined(IS_MOBILE) 
    float height = (localPos.y - aabbMin.y) * float(insScale.y);
    finalWorldPos = ApplyFoliageMotion(finalWorldPos, float(input.aTexCoords.y), height, posNorm.y, sVertexMaterials[PrimitiveGroup_MaterialIndex(group)]);
#endif
    VSOutput o;
    o.position  = mul(uViewProj, float4(finalWorldPos, 1.0));
    o.texCoords = input.aTexCoords;
    o.normal    = normalize(tbn[2]);
    o.tangent   = tbn[1];
    o.bitangent = tbn[0];
    o.vertexColor = f16_4_io(UnpackAVertexColor(input.aPos));
    o.worldPos  = finalWorldPos;
#ifdef CAMERA_DITHER_SURFACE
    o.toCamera  = uCameraPosition.xyz - finalWorldPos;
#endif
    o.viewDepth = dot(finalWorldPos - uCameraPosition.xyz, uCameraForward.xyz);
    o.materialIndexLod = PrimitiveGroup_MaterialIndex(group) | (EntityGetFade(entity) << MATERIAL_FADE_SHIFT) | (lod << 30);
    return o;
}

float4 frag(VSOutput input) : SV_Target0
{
#ifdef CAMERA_DITHER_SURFACE
    if (SurfaceDitherDiscarded(UnpackMaterialFade(input.materialIndexLod), input.toCamera, input.position.xy)) discard;
#else
    if (EntityDitherDiscarded(UnpackMaterialFade(input.materialIndexLod), input.position.xy)) discard;
#endif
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
#ifdef FOLIAGE_SHADING
    // a tree impostor (alpha tested on every lod, with a normal map of its own) is all normal map: without it the
    // planes would be lit flat
    u32 materialFlags = material.metallicRoughnessDescriptorAndFlags >> 16;
    bool impostor = (materialFlags & MATERIAL_FLAG_ALPHA_ALL_LODS) != 0u &&
                    (material.AlbedoNormalDescriptor >> 16) >= DEFAULT_TEXTURE_DESCRIPTORS;
    bool detailMaps = impostor || (input.materialIndexLod >> 30) < FOLIAGE_SIMPLE_LOD;
#else
    bool detailMaps = true;
#endif
    f16_2 mr = f16_2(0.0, 1.0); // without the map: not metal, roughness from the material factor
    float3 N = normalize(float3(input.normal));
    float3 L = normalize(uSunDirection.xyz);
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
    f16 metallic  = mr.x * f16(metallicFactor);
    f16 roughness = mr.y * f16(roughnessFactor);

    float3 worldPos = input.worldPos;
    float3 viewDir = uCameraPositionPS.xyz - worldPos;
// FOLIAGE_SHADING (leaf wind and backlight) is set for the Foliage* variants in CompileShaders.py
#ifdef FOLIAGE_SHADING
    bool leaf = MaterialIsAlphaMasked((u16)(material.metallicRoughnessDescriptorAndFlags >> 16)); // tree leaves and plants
    if (leaf)
    {
        // mirror normals facing away into the viewer side, flipping them would point canopy normals down
        float3 V = normalize(viewDir);
        N = normalize(N - 2.0f * min(dot(N, V), 0.0f) * V);
    }
#endif
    // ApplyPBR lights the side that faces the viewer. when that side faces away from the sun the
    // direct term is zero whatever the shadow is, so it does not have to be sampled
    float3 litNormal = dot(N, viewDir) < 0.0f ? -N : N;
    float shadow = 1.0f;
#ifdef FOLIAGE_SHADING
    bool backLit = leaf && dot(litNormal, L) <= 0.0f;
#else
    const bool backLit = false; // folds away
#endif
    if (dot(litNormal, L) > 0.0f || backLit)
    {
        shadow = SampleCascadedShadowWorld(ShadowMap, ShadowSampler, DistantShadowMap, sShadowCascades, worldPos, input.viewDepth,
                                           backLit ? -N : N, L, input.position.xy, !detailMaps);
    }
    roughness = f16(SpecularAntiAliasing(float(roughness), ddx(N), ddy(N)));
    ApplyWetness(worldPos, N, saturate(metallic), baseColor, roughness);

    float2 uv = (input.position.xy) / float2(uOutputSize);
    float ao = AmbientOcclusion.SampleLevel(Sampler, uv, 0.0f);
    shadow *= ContactShadow.SampleLevel(Sampler, uv, 0.0f);
    f16_3 normal16 = f16_3(N);
    metallic = saturate(metallic);
    roughness = saturate(roughness);
    float3 color = ApplyPBR(baseColor, normal16, viewDir, metallic, roughness,
                            saturate(shadow), L, uSunColor);
#if defined(FOLIAGE_SHADING) && !defined(IS_MOBILE) 
    if (leaf) 
    {
        float3 radiance = float3(3.0f, 2.9f, 2.7f) * 2.0f * uSunColor.rgb * SunMoonGlow(uSunColor.w); // same sun as ApplyPBR
        float lit = lerp(0.3f, 1.0f, saturate((shadow - 0.2f) * 1.25f)); // shadowed canopies still glow a bit
        float through = backLit ? saturate(dot(-litNormal, L)) : 0.0f;
        float scatter = SubsurfaceScatter(viewDir, L, N * LEAF_SSS_DISTORTION);
        // reduce SSS effect on distant lods
        float lodReduce = 1.0 - (float(input.materialIndexLod >> 30) * 0.25f);
        color += float3(baseColor) * radiance * (LEAF_TRANSMISSION * through * lit + SSS_COLOR * scatter * max(lit, 0.6f)) * lodReduce * MATH_OneDivPI;
    }
#endif
    // a reflection probe capture (uSkyLight.z) sees the sun and the sky only: the light clusters, SSR and the
    // probes all belong to the main camera, and a probe must not reflect itself
    bool probeCapture = uSkyLight.z > 0.5f;
    if (!probeCapture)
        color += AccumulateClusterLights(baseColor, normal16, viewDir, metallic, roughness,
                                         worldPos, ao, uv, input.viewDepth);
#ifdef TRANSPARENT_SHADING
    // tex_ssr was traced from the opaque surface behind this one (the prepass has no transparents),
    // its reflection would be the wrong one: the sky environment alone is the specular ambient
    float4 reflection = float4(0.0f, 0.0f, 0.0f, 0.0f);
#else
    float4 reflection = Reflection.SampleLevel(ReflectionSampler, uv, ScreenSpaceReflectionLod(float(roughness)));
#endif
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
#ifdef FOLIAGE_SHADING
    if (leaf)
    {
        diffuseLight  *= FoliageAmbient(L.y);
        specularLight *= FoliageAmbient(L.y);
    }
#endif
    color += ApplyAmbientLighting(baseColor, normal16, viewDir, metallic, roughness, f16(ao),
                                  f16_3(diffuseLight), f16_3(specularLight), f16_4(reflection));
    #if LOD_VISUALIZE == 1
    color[min(input.lod, 3)] += .2;
    #endif
    return float4(color, alpha);
}
