// transvoxel-unity port terrain surface: heap-resident triangle soup, every chunk lives
// in one shared vertex buffer and draws in a single indirect multidraw.
// share of the grazing sun and sky reflection the ground keeps, rough soil has no mirror edge
#define TERRAIN_GRAZING_SPECULAR 0.25f
#define PBR_GRAZING_F90          TERRAIN_GRAZING_SPECULAR

#include "Bitpack.hlsl"
#include "TextureSampling.hlsl"
#include "PBR.hlsl"
#include "Shadow/Shadow.hlsl"
#include "CommonStructs.hlsl"
#include "NoiseHash.hlsl"

#define TERRAIN_UV_SCALE  (1.0 / 6.0)
#define TERRAIN_NORMAL_DX 1
#define TERRAIN_NORMAL_STRENGTH 0.35
#define T_CHUNK_CELLS 16.0 /* equal to T_CHUNK_CELLS */
#define T_DESERT_SAND_LAYER 4u /* equal to T_DESERT_SAND_LAYER */
#define T_DESERT_ROCK_LAYER 5u /* equal to T_DESERT_ROCK_LAYER */
#define T_MOUNTAIN_ROCK_LAYER 6u /* equal to T_MOUNTAIN_ROCK_LAYER */
#define T_MOUNTAIN_GROUND_LAYER 7u /* equal to T_MOUNTAIN_GROUND_LAYER */
#define T_HIGH_ROCK_START 33.0 /* temperate ground turns to rock between these world heights */
#define T_HIGH_ROCK_END   41.0

Texture2DArray<float4> AlbedoLayers : register(t0, space2);
Texture2DArray<float4> NormalLayers : register(t1, space2);
Texture2DArray<float4> ArmLayers    : register(t2, space2);
Texture2D<float> ShadowMap           : register(t3, space2);
Texture2DArray<float> PointShadowTexture : register(t4, space2);
Texture2DArray<float> SpotShadowTexture  : register(t5, space2);
Texture2D<float> AmbientOcclusion    : register(t6, space2);
Texture2D<float> ContactShadow       : register(t7, space2);
Texture2D<float4> SkyEnvironment    : register(t8, space2); // SkyEnvironmentCompute.hlsl, roughness mips
Texture2D<float4> SkyIrradiance     : register(t9, space2); // SkyIrradianceCompute.hlsl, diffuse ambient
Texture2D<float>  DistantShadowMap  : register(t10, space2); // sun shadow past the cascades
SamplerState Sampler                 : register(s0, space2);
SamplerState ShadowSampler           : register(s3, space2);
SamplerState PointShadowSampler      : register(s4, space2);
SamplerState SpotShadowSampler       : register(s5, space2);
SamplerState SkyEnvSampler         : register(s8, space2); // trilinear, u repeats, v clamps

StructuredBuffer<LightGPU>          sLights             : register(t11, space2);
StructuredBuffer<uint2>             sLightGrid          : register(t12, space2);
StructuredBuffer<uint>              sLightIndex         : register(t13, space2);
StructuredBuffer<PointShadowMatrix> PointShadowMatrices : register(t14, space2);
StructuredBuffer<PointShadowMatrix> SpotShadowMatrices  : register(t15, space2);

#include "LocalLights.hlsl"

StructuredBuffer<uint2> ChunkLocations : register(t0);
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades : register(t1);

struct VSInput
{
    uint position   : POSITION0;
    uint normal      : NORMAL;
    uint materials   : TEXCOORD0;
};

struct VSOutput
{
    float4 position : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 normal   : NORMAL;
    nointerpolation uint materials : TEXCOORD1;
    float2 biome : TEXCOORD8; // x desert, y mountain amount, interpolated so borders don't follow triangles
    float4 shadowPos0 : TEXCOORD2;
    float4 shadowPos1 : TEXCOORD3;
    float4 shadowPos2 : TEXCOORD4;
    float4 distantShadowPos : TEXCOORD7;
    float  viewDepth : TEXCOORD5;
    nointerpolation float3 cascadeSplits : TEXCOORD6;
};

cbuffer vs_params : register(b0, space1)
{
    float4x4 uViewProj;
    float4   uCameraPosition;
    float4   uCameraForward;
};

cbuffer ps_params : register(b0, space3)
{
    float4 uBrushPosRadius; // xyz world position, w radius (<= 0 when inactive)
    float4 uSunDirection;
    float4 uCameraPositionPS;
    uint2  uOutputSize;
    uint   uTilesX;
    uint   uTileSize;
    float4 uSunColor; // rgb direct light scale, w ambient scale
    float4 uSkyLight; // x sky diffuse scale, y sky specular scale, z 1 in a reflection probe capture
    float4 uAmbientFill; // rgb flat diffuse light: the night fill, plus the whole ambient while sky lighting is off. w 1 = sky lighting
};

int DecodeS16(uint v) {
    return int(v << 16) >> 16;
}

float3 DecodeTerrainPosition(uint packedPosition, uint drawID)
{
    uint2 chunkLocation = ChunkLocations[drawID];
    int3 chunkCoord = int3(DecodeS16(chunkLocation.x), int(chunkLocation.x) >> 16, DecodeS16(chunkLocation.y));
    float3 local = UnpackVec3XY11Z10Unorm(packedPosition) * (f32)T_CHUNK_CELLS;
    return float3(chunkCoord) * (f32)T_CHUNK_CELLS + local;
}

#include "DrawInstance.hlsl"

// each terrain chunk draw is 1 instance with firstInstance = its draw index (TERRAIN_FIRST_INSTANCE), so web (no
// DrawIndex) reads the chunk from SV_InstanceID, desktop from DrawIndex
VSOutput vert(VSInput i, uint instanceID : SV_InstanceID DRAW_INDEX_PARAM)
{
    VSOutput o;
    float3 worldPos = DecodeTerrainPosition(i.position, DRAW_ID(instanceID));
    o.position = mul(uViewProj, float4(worldPos, 1.0));
    o.worldPos = worldPos;
    f16_3 normal = UnpackNormal(i.normal);
    o.normal = float3(normal);
    o.materials = i.materials;
    o.biome = float2((i.materials >> 24) & 0xFu, i.materials >> 28) * (1.0 / 15.0);
    ShadowCascadeBuffer cascades = sShadowCascades[0];
    o.shadowPos0 = MulShadowCascade(cascades, 0u, float4(worldPos, 1.0));
    o.shadowPos1 = MulShadowCascade(cascades, 1u, float4(worldPos, 1.0));
    o.shadowPos2 = MulShadowCascade(cascades, 2u, float4(worldPos, 1.0));
    o.distantShadowPos = MulShadowCascade(cascades, SHADOW_DISTANT_INDEX, float4(worldPos, 1.0));
    o.viewDepth = dot(worldPos - uCameraPosition.xyz, uCameraForward.xyz);
    o.cascadeSplits = cascades.splitDistances.xyz;
    return o;
}

float4 SampleTriplanarLayer(Texture2DArray<float4> tex, float layer, float3 wpos, float3 blend)
{
#ifdef IS_MOBILE
    // texture bound on phones: planes that carry almost no weight are skipped (flat ground samples one plane)
    float3 b = float3(blend.x > 0.04 ? blend.x : 0.0, blend.y > 0.04 ? blend.y : 0.0, blend.z > 0.04 ? blend.z : 0.0);
    b /= max(b.x + b.y + b.z, 1.0e-4);
    float4 result = 0.0;
    if (b.x > 0.0) result += tex.SampleBias(Sampler, float3(wpos.zy * TERRAIN_UV_SCALE, layer), 1.0) * b.x;
    if (b.y > 0.0) result += tex.SampleBias(Sampler, float3(wpos.xz * TERRAIN_UV_SCALE, layer), 1.0) * b.y;
    if (b.z > 0.0) result += tex.SampleBias(Sampler, float3(wpos.xy * TERRAIN_UV_SCALE, layer), 1.0) * b.z;
    return result;
#else
    float4 sx = tex.Sample(Sampler, float3(wpos.zy * TERRAIN_UV_SCALE, layer));
    float4 sy = tex.Sample(Sampler, float3(wpos.xz * TERRAIN_UV_SCALE, layer));
    float4 sz = tex.Sample(Sampler, float3(wpos.xy * TERRAIN_UV_SCALE, layer));
    return sx * blend.x + sy * blend.y + sz * blend.z;
#endif
}
// biome ground by slope, rockness 1 on the steep parts
float4 SampleSlope(Texture2DArray<float4> tex, uint flatLayer, uint steepLayer, float rockness, float3 wpos, float3 blend)
{
    return lerp(SampleTriplanarLayer(tex, float(flatLayer), wpos, blend),
                SampleTriplanarLayer(tex, float(steepLayer), wpos, blend), rockness);
}

/*
// https://bgolus.medium.com/normal-mapping-for-a-triplanar-shader-10bf39dca05a
float3 SampleTriplanarNormal(float layer, float3 wpos, float3 blend, float3 N)
{
    float3 tx = NormalLayers.Sample(Sampler, float3(wpos.zy * TERRAIN_UV_SCALE, layer)).xyz * 2.0 - 1.0;
    float3 ty = NormalLayers.Sample(Sampler, float3(wpos.xz * TERRAIN_UV_SCALE, layer)).xyz * 2.0 - 1.0;
    float3 tz = NormalLayers.Sample(Sampler, float3(wpos.xy * TERRAIN_UV_SCALE, layer)).xyz * 2.0 - 1.0;
#if TERRAIN_NORMAL_DX
    tx.y = -tx.y;
    ty.y = -ty.y;
    tz.y = -tz.y;
#endif
    tx.xy *= TERRAIN_NORMAL_STRENGTH;
    ty.xy *= TERRAIN_NORMAL_STRENGTH;
    tz.xy *= TERRAIN_NORMAL_STRENGTH;
    tx.z = sqrt(saturate(1.0 - dot(tx.xy, tx.xy)));
    ty.z = sqrt(saturate(1.0 - dot(ty.xy, ty.xy)));
    tz.z = sqrt(saturate(1.0 - dot(tz.xy, tz.xy)));

    float signX = N.x < 0.0 ? -1.0 : 1.0;
    float signY = N.y < 0.0 ? -1.0 : 1.0;
    float signZ = N.z < 0.0 ? -1.0 : 1.0;
    float3 nx = float3(tx.z * signX, tx.y, tx.x);
    float3 ny = float3(ty.x, ty.z * signY, ty.y);
    float3 nz = float3(tz.x, tz.y, tz.z * signZ);
    float3 detailN = normalize(nx * blend.x + ny * blend.y + nz * blend.z);
    if (dot(detailN, N) < 0.0) detailN = -detailN;
    return normalize(lerp(N, detailN, 0.8));
}
*/
float4 frag(VSOutput i) : SV_Target0
{
    float3 N = normalize(i.normal);
    float3 triBlend = pow(abs(N), 4.0);
    triBlend /= max(triBlend.x + triBlend.y + triBlend.z, 1.0e-4);

    uint layerA = i.materials & 0xFFu;
    uint layerB = (i.materials >> 8) & 0xFFu;
    float wA = float((i.materials >> 16) & 0xFFu) * (1.0 / 255.0);
    float wB = 1.0 - wA;

    float desert = i.biome.x;
    float mountain = i.biome.y;
    float temperate = saturate(1.0 - desert - mountain);
    float desertRock = 1.0 - smoothstep(0.68, 0.82, N.y);

    float4 albedoSample = 0.0;
    float4 armSample = 0.0;
    if (temperate > 0.0)
    {
#ifdef IS_MOBILE
        // a layer with almost no weight is not sampled at all, most of the ground is one material
        float4 albedo = 0.0;
        float wSum = 0.0;
        if (wA > 0.03) { albedo += SampleTriplanarLayer(AlbedoLayers, float(layerA), i.worldPos, triBlend) * wA; wSum += wA; }
        if (wB > 0.03) { albedo += SampleTriplanarLayer(AlbedoLayers, float(layerB), i.worldPos, triBlend) * wB; wSum += wB; }
        albedo /= max(wSum, 1.0e-4);
        float4 arm = SampleTriplanarLayer(ArmLayers, float(wA >= wB ? layerA : layerB), i.worldPos, triBlend);
#else
        float4 albedo = SampleTriplanarLayer(AlbedoLayers, float(layerA), i.worldPos, triBlend) * wA
                      + SampleTriplanarLayer(AlbedoLayers, float(layerB), i.worldPos, triBlend) * wB;
        float4 arm = SampleTriplanarLayer(ArmLayers, float(layerA), i.worldPos, triBlend) * wA
                   + SampleTriplanarLayer(ArmLayers, float(layerB), i.worldPos, triBlend) * wB;
#endif
        // the highest temperate ground is bare rock
        float highRock = smoothstep(T_HIGH_ROCK_START, T_HIGH_ROCK_END, i.worldPos.y);
        if (highRock > 0.0)
        {
            albedo = lerp(albedo, SampleTriplanarLayer(AlbedoLayers, float(T_MOUNTAIN_ROCK_LAYER), i.worldPos, triBlend), highRock);
            arm = lerp(arm, SampleTriplanarLayer(ArmLayers, float(T_MOUNTAIN_ROCK_LAYER), i.worldPos, triBlend), highRock);
        }
        albedoSample += albedo * temperate;
        armSample += arm * temperate;
    }
    if (desert > 0.0)
    {
        albedoSample += SampleSlope(AlbedoLayers, T_DESERT_SAND_LAYER, T_DESERT_ROCK_LAYER, desertRock, i.worldPos, triBlend) * desert;
        armSample += SampleSlope(ArmLayers, T_DESERT_SAND_LAYER, T_DESERT_ROCK_LAYER, desertRock, i.worldPos, triBlend) * desert;
    }
    if (mountain > 0.0)
    {
        float rock = 1.0 - smoothstep(0.70, 0.84, N.y);
        albedoSample += SampleSlope(AlbedoLayers, T_MOUNTAIN_GROUND_LAYER, T_MOUNTAIN_ROCK_LAYER, rock, i.worldPos, triBlend) * mountain;
        armSample += SampleSlope(ArmLayers, T_MOUNTAIN_GROUND_LAYER, T_MOUNTAIN_ROCK_LAYER, rock, i.worldPos, triBlend) * mountain;
    }

    // float normalLayer = wA >= wB ? layerA : layerB;
    float3 shadingN = N; // SampleTriplanarNormal(normalLayer, i.worldPos, triBlend, N);
    float3 baseColor = float3(SRGBToLinear(f16_3(albedoSample.rgb))) * max(armSample.r, 0.08);

    if (uBrushPosRadius.w > 0.0)
    {
        float brushDist = distance(i.worldPos, uBrushPosRadius.xyz);
        float glow = 1.0 - smoothstep(uBrushPosRadius.w * 0.7, uBrushPosRadius.w, brushDist);
        baseColor = lerp(baseColor, float3(1.0, 0.85, 0.45), glow * 0.55);
    }

    float3 viewDir = uCameraPositionPS.xyz - i.worldPos;
    if (dot(shadingN, viewDir) < 0.0) shadingN = -shadingN;
    float metallic = saturate(armSample.b);
    float roughness = SpecularAntiAliasing(saturate(armSample.g), ddx(shadingN), ddy(shadingN));

    float shadow = SampleCascadedShadow(ShadowMap, ShadowSampler, DistantShadowMap,
                                        i.shadowPos0, i.shadowPos1, i.shadowPos2, i.distantShadowPos,
                                        i.viewDepth, i.cascadeSplits, shadingN, uSunDirection.xyz, i.position.xy);
    float2 uv = saturate(i.position.xy / float2(uOutputSize));
    float ao = AmbientOcclusion.SampleLevel(Sampler, uv, 0.0);
    shadow *= ContactShadow.SampleLevel(Sampler, uv, 0.0);
    
    float3 color = ApplyPBR(baseColor, shadingN, viewDir, metallic, roughness,
                            shadow, ao, uSunDirection.xyz, uSunColor);
    // terrain has no screen space reflection, the sky environment is its whole specular ambient
    float3 diffuseLight = uAmbientFill.rgb;
    float3 specularLight = float3(0.0f, 0.0f, 0.0f);
#if SKY_IBL
    if (uAmbientFill.w > 0.5f)
    {
        SkyLookup sky = MakeSkyLookup(shadingN, normalize(viewDir), roughness);
        diffuseLight += SampleSkyIrradiance(SkyIrradiance, SkyEnvSampler, sky.normalUV) * uSkyLight.x;
        float facing = saturate(dot(shadingN, normalize(viewDir)));
        specularLight = SampleSkySpecular(SkyEnvironment, SkyEnvSampler, sky) * uSkyLight.y
                      * lerp(TERRAIN_GRAZING_SPECULAR, 1.0f, facing);
    }
#endif
    color += ApplyAmbientLighting(baseColor, shadingN, viewDir, metallic, roughness, ao,
                                  diffuseLight, specularLight, float4(0.0f, 0.0f, 0.0f, 0.0f));
    if (uSkyLight.z < 0.5f) // a probe capture has no light clusters of its own
        color += AccumulateClusterLights(baseColor, shadingN, viewDir, metallic, roughness,
                                         i.worldPos, ao, uv, i.viewDepth);
    return float4(color, 1.0);
}
