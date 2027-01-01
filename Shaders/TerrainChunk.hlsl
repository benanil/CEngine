// transvoxel-unity port terrain surface: heap-resident triangle soup, every chunk lives
// in one shared vertex buffer and draws in a single indirect multidraw.
// share of the grazing sun and sky reflection the ground keeps, rough soil has no mirror edge
#define TERRAIN_GRAZING_SPECULAR 0.25f
#define PBR_GRAZING_F90          TERRAIN_GRAZING_SPECULAR

#include "Bitpack.hlsl"
#include "TextureSampling.hlsl"
#include "PBR.hlsl"
#define WET_REGISTER b1
#include "Wetness.hlsl"
#include "Shadow/Shadow.hlsl"
#include "CommonStructs.hlsl"
#include "NoiseHash.hlsl"

#define TERRAIN_UV_SCALE  (1.0 / 6.0)
#define TERRAIN_NORMAL_STRENGTH 0.8
#define T_CHUNK_CELLS 16.0 /* equal to T_CHUNK_CELLS */
#define T_DESERT_SAND_LAYER 4u /* equal to T_DESERT_SAND_LAYER */
#define T_DESERT_ROCK_LAYER 5u /* equal to T_DESERT_ROCK_LAYER */
#define T_MOUNTAIN_ROCK_LAYER 6u /* equal to T_MOUNTAIN_ROCK_LAYER */
#define T_MOUNTAIN_GROUND_LAYER 7u /* equal to T_MOUNTAIN_GROUND_LAYER */
#define T_HIGH_ROCK_START 33.0 /* temperate ground turns to rock between these world heights */
#define T_HIGH_ROCK_END   41.0
#define T_ORE_LAYER 8u              /* equal to T_ORE_LAYER */
#define T_TILLED_LAYER 12u         /* equal to T_TILLED_LAYER */
#define T_NUM_LAYERS 14u           /* equal to T_LAYER_COUNT */
#define T_TRI_CUTOFF 0.02          /* triplanar planes weighing less are not sampled */
#define T_HEIGHT_BLEND 0.25        /* softness of the height map transition between layers */
#define T_PARALLAX_DISTANCE 35.0   /* meters, parallax fades out up to here */
#ifdef IS_MOBILE
    #define T_SHADE_LAYERS 2u      /* heaviest layers that are sampled per pixel */
    #define T_GRAD_SCALE 2.0       /* one mip blurrier */
#else
    #define T_SHADE_LAYERS 3u
    #define T_GRAD_SCALE 1.0
#endif

// TD_RockLineV (TerrainDensity.c): Value2 of Math/Perlin.h and the same constants
float ValueHashF01(uint h) { return asfloat((h >> 9) | 0x3f800000u) - 1.0; }

float ValueNoiseCpu(float2 p, uint seed)
{
    int2 c = int2(floor(p));
    float2 t = frac(p);
    t = t * t * (3.0 - 2.0 * t);
    uint hx0 = hashPartial(hashKey(uint(c.x)), seed);
    uint hx1 = hashPartial(hashKey(uint(c.x + 1)), seed);
    uint ky0 = hashKey(uint(c.y));
    uint ky1 = hashKey(uint(c.y + 1));
    return lerp(lerp(ValueHashF01(hashFinish(hx0, ky0)), ValueHashF01(hashFinish(hx1, ky0)), t.x),
                lerp(ValueHashF01(hashFinish(hx0, ky1)), ValueHashF01(hashFinish(hx1, ky1)), t.x), t.y);
}

float RockLineOffset(float2 xz)
{
    return (ValueNoiseCpu(xz * (1.0 / 55.0), 0x52C4u) - 0.5) * 16.0 + (ValueNoiseCpu(xz * (1.0 / 13.0), 0x52C5u) - 0.5) * 5.0;
}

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

#define UNDERGROUND_SKY_OPEN 0.55 // of the ambient on dug and cave ground, on top of the camera's (GetSkyOpenness)

struct VSOutput
{
    float4 position : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 normal   : NORMAL;
    nointerpolation uint materials : TEXCOORD1;
    float4 biome : TEXCOORD8; // x desert, y mountain, z ore amount, w tilled, interpolated so borders don't follow triangles
    float4 shadowPos0 : TEXCOORD2;
    float4 shadowPos1 : TEXCOORD3;
    float4 shadowPos2 : TEXCOORD4;
    float4 distantShadowPos : TEXCOORD7;
    float  viewDepth : TEXCOORD5;
    nointerpolation float3 cascadeSplits : TEXCOORD6;
    float  skyOpen : TEXCOORD9; // less than 1 on dug and cave ground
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
#if TERRAIN_PARALLAX
    float4 uParallax;    // x height map depth in meters
#endif
};

int DecodeS16(uint v) {
    return int(v << 16) >> 16;
}

float3 DecodeTerrainPosition(uint packedPosition, uint chunkIndex)
{
    uint2 chunkLocation = ChunkLocations[chunkIndex];
    int3 chunkCoord = int3(DecodeS16(chunkLocation.x), int(chunkLocation.x) >> 16, DecodeS16(chunkLocation.y));
    // 32 bit and the last code is exactly the chunk size: half floats put it 8 mm past the neighbor's first vertex,
    // which opened cracks between the chunks
    const uint3 last = uint3(0x7FFu, 0x7FFu, 0x3FFu);
    uint3 code = uint3(packedPosition, packedPosition >> 11, packedPosition >> 22) & last;
    float3 local = select(code == last, T_CHUNK_CELLS, float3(code) * (T_CHUNK_CELLS / float3(last)));
    return float3(chunkCoord * (int)T_CHUNK_CELLS) + local;
}

// each terrain chunk draw is 1 instance with firstInstance = its chunk's index in ChunkLocations
// (TERRAIN_FIRST_INSTANCE), read from SV_InstanceID. not from DrawIndex: the shadow cascades submit only the chunks
// inside them, a command's place in such a list is not its chunk's index
VSOutput vert(VSInput i, uint instanceID : SV_InstanceID)
{
    VSOutput o;
    float3 worldPos = DecodeTerrainPosition(i.position, instanceID);
    o.position = mul(uViewProj, float4(worldPos, 1.0));
    o.worldPos = worldPos;
    f16_3 normal = UnpackNormal(i.normal);
    o.normal = float3(normal);
    o.materials = i.materials;
    o.biome.xyz = float3((i.materials >> 24) & 0xFu, i.materials >> 28, (i.materials >> 12) & 0xFu) * (1.0 / 15.0);
    o.biome.w = (i.materials & 0xFu) == T_TILLED_LAYER ? float((i.materials >> 16) & 0xFFu) * (1.0 / 255.0) : 0.0;
    o.skyOpen = (i.materials & 0x80u) ? UNDERGROUND_SKY_OPEN : 1.0; // T_UNDERGROUND_BIT
    ShadowCascadeBuffer cascades = sShadowCascades[0];
    o.shadowPos0 = MulShadowCascade(cascades, 0u, float4(worldPos, 1.0));
    o.shadowPos1 = MulShadowCascade(cascades, 1u, float4(worldPos, 1.0));
    o.shadowPos2 = MulShadowCascade(cascades, 2u, float4(worldPos, 1.0));
    o.distantShadowPos = MulShadowCascade(cascades, SHADOW_DISTANT_INDEX, float4(worldPos, 1.0));
    o.viewDepth = dot(worldPos - uCameraPosition.xyz, uCameraForward.xyz);
    o.cascadeSplits = cascades.splitDistances.xyz;
    return o;
}

// triplanar with explicit gradients of the undisplaced surface, parallax would break the implicit ones.
// planes with a zero weight are skipped, flat ground samples one
f16_4 SampleTriplanarLayer(Texture2DArray<float4> tex, uint layer, float3 wpos, float3 blend, float3 dx, float3 dy)
{
    float3 p = wpos * TERRAIN_UV_SCALE;
    f16_3 weight = f16_3(blend);
    f16_4 result = f16(0.0);
    if (blend.x > 0.0) result += f16_4(tex.SampleGrad(Sampler, float3(p.zy, float(layer)), dx.zy, dy.zy)) * weight.x;
    if (blend.y > 0.0) result += f16_4(tex.SampleGrad(Sampler, float3(p.xz, float(layer)), dx.xz, dy.xz)) * weight.y;
    if (blend.z > 0.0) result += f16_4(tex.SampleGrad(Sampler, float3(p.xy, float(layer)), dx.xy, dy.xy)) * weight.z;
    return result;
}

#if TERRAIN_PARALLAX && !defined(IS_MOBILE)
// height of the two heaviest layers, 1 is the mesh surface. stored in the alpha of the arm array
float SampleHeight(uint2 layers, float2 weights, float3 wpos, float3 blend, float3 dx, float3 dy)
{
    float height = float(SampleTriplanarLayer(ArmLayers, layers.x, wpos, blend, dx, dy).a) * weights.x;
    if (weights.y > 0.0) height += float(SampleTriplanarLayer(ArmLayers, layers.y, wpos, blend, dx, dy).a) * weights.y;
    return height;
}

// parallax occlusion mapping in world space: marches the view ray under the mesh surface until it is below the height
// field, returns the offset to the hit
float3 ParallaxOffset(uint2 layers, float2 weights, float3 wpos, float3 viewDir, float NdotV, float depth,
                      float3 blend, float3 dx, float3 dy)
{
    uint steps = uint(lerp(20.0, 8.0, saturate(NdotV)));
    float3 ray = -viewDir * (depth / max(NdotV, 0.25)); // ray.length reaches the full depth
    float stepSize = 1.0 / float(steps);
    float lastDiff = SampleHeight(layers, weights, wpos, blend, dx, dy) - 1.0;
    [loop] for (uint s = 1u; s <= steps; s++)
    {
        float t = float(s) * stepSize;
        float diff = t - (1.0 - SampleHeight(layers, weights, wpos + ray * t, blend, dx, dy));
        if (diff >= 0.0)
            return ray * (t - stepSize * diff / max(diff - lastDiff, 1.0e-4));
        lastDiff = diff;
    }
    return ray;
}
#endif

#ifndef IS_MOBILE
// bend of the surface normal by a layer's normal map, in world space, added to the mesh normal.
// the maps are DirectX style: green points along +v, which is a positive world axis on all three planes
f16_3 SampleTriplanarBump(uint layer, float3 wpos, float3 blend, float3 dx, float3 dy)
{
    float3 p = wpos * TERRAIN_UV_SCALE;
    f16_3 weight = f16_3(blend);
    f16_3 bump = f16(0.0);
    if (blend.x > 0.0)
    {
        f16_2 n = f16_2(NormalLayers.SampleGrad(Sampler, float3(p.zy, float(layer)), dx.zy, dy.zy).xy) * f16(2.0) - f16(1.0);
        bump += f16_3(f16(0.0), n.y, n.x) * weight.x;
    }
    if (blend.y > 0.0)
    {
        f16_2 n = f16_2(NormalLayers.SampleGrad(Sampler, float3(p.xz, float(layer)), dx.xz, dy.xz).xy) * f16(2.0) - f16(1.0);
        bump += f16_3(n.x, f16(0.0), n.y) * weight.y;
    }
    if (blend.z > 0.0)
    {
        f16_2 n = f16_2(NormalLayers.SampleGrad(Sampler, float3(p.xy, float(layer)), dx.xy, dy.xy).xy) * f16(2.0) - f16(1.0);
        bump += f16_3(n.x, n.y, f16(0.0)) * weight.z;
    }
    return bump;
}
#endif

float4 frag(VSOutput i) : SV_Target0
{
    float3 N = normalize(i.normal);
    float3 triBlend = pow(abs(N), 4.0);
    triBlend /= max(triBlend.x + triBlend.y + triBlend.z, 1.0e-4);
    triBlend = max(triBlend - T_TRI_CUTOFF, 0.0);
    triBlend /= max(triBlend.x + triBlend.y + triBlend.z, 1.0e-4);
    float3 dx = ddx(i.worldPos) * (TERRAIN_UV_SCALE * T_GRAD_SCALE);
    float3 dy = ddy(i.worldPos) * (TERRAIN_UV_SCALE * T_GRAD_SCALE);

    uint layerA = min(i.materials & 0xFu, T_NUM_LAYERS - 1u);
    uint layerB = min((i.materials >> 8) & 0xFu, T_NUM_LAYERS - 1u);
    uint ore = min((i.materials >> 4) & 0x7u, T_TILLED_LAYER - T_ORE_LAYER); // 0 none
    float wA = float((i.materials >> 16) & 0xFFu) * (1.0 / 255.0);

    if (layerA == T_TILLED_LAYER) layerA = layerB; // the ground under the hoed share, which is interpolated

    float desert = i.biome.x;
    float mountain = i.biome.y;
    float temperate = saturate(1.0 - desert - mountain);
    float desertRock = 1.0 - smoothstep(0.68, 0.82, N.y);
    float mountainRock = 1.0 - smoothstep(0.70, 0.84, N.y);
    // the highest temperate ground is bare rock
    float highRock = smoothstep(T_HIGH_ROCK_START, T_HIGH_ROCK_END, i.worldPos.y - RockLineOffset(i.worldPos.xz));
    if (i.materials & 0x80u) highRock = 0.0; // T_UNDERGROUND_BIT, the mesher already picked its soil and stone

    // how much of every layer this pixel has, biomes pick theirs by slope
    float layerWeights[T_NUM_LAYERS] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
    layerWeights[layerA] += wA * (1.0 - highRock) * temperate;
    layerWeights[layerB] += (1.0 - wA) * (1.0 - highRock) * temperate;
    layerWeights[T_DESERT_SAND_LAYER] += (1.0 - desertRock) * desert;
    layerWeights[T_DESERT_ROCK_LAYER] += desertRock * desert;
    layerWeights[T_MOUNTAIN_GROUND_LAYER] += (1.0 - mountainRock) * mountain;
    layerWeights[T_MOUNTAIN_ROCK_LAYER] += highRock * temperate + mountainRock * mountain;
    // a deposit under the surface takes over from the ground
    float oreAmount = ore ? saturate(i.biome.z * 1.5) : 0.0;
    if (oreAmount > 0.0)
    {
        for (uint l = 0u; l < T_ORE_LAYER; l++) layerWeights[l] *= 1.0 - oreAmount;
        layerWeights[T_ORE_LAYER + ore - 1u] = oreAmount;
    }
    // hoed earth covers whatever the ground was
    if (i.biome.w > 0.0)
    {
        for (uint l = 0u; l < T_NUM_LAYERS; l++) layerWeights[l] *= 1.0 - i.biome.w;
        layerWeights[T_TILLED_LAYER] = i.biome.w;
    }

    // the heaviest layers, the weight of the first one left out is subtracted so it fades instead of popping
    uint layers[T_SHADE_LAYERS];
    float weights[T_SHADE_LAYERS];
    float leftOut = 0.0;
    for (uint k = 0u; k <= T_SHADE_LAYERS; k++)
    {
        uint best = 0u;
        for (uint l = 1u; l < T_NUM_LAYERS; l++)
            if (layerWeights[l] > layerWeights[best]) best = l;
        if (k < T_SHADE_LAYERS)
        {
            layers[k] = best;
            weights[k] = layerWeights[best];
            layerWeights[best] = 0.0;
        }
        else leftOut = layerWeights[best];
    }
    float weightSum = 0.0;
    for (uint k = 0u; k < T_SHADE_LAYERS; k++)
    {
        weights[k] = max(weights[k] - leftOut, 0.0);
        weightSum += weights[k];
    }
    for (uint k = 0u; k < T_SHADE_LAYERS; k++) weights[k] /= max(weightSum, 1.0e-4);

    float3 texPos = i.worldPos;
#if TERRAIN_PARALLAX && !defined(IS_MOBILE)
    float3 toCamera = uCameraPositionPS.xyz - i.worldPos;
    float cameraDist = length(toCamera);
    float depth = uParallax.x * saturate((T_PARALLAX_DISTANCE - cameraDist) / (T_PARALLAX_DISTANCE * 0.3));
    float3 rayDir = toCamera / max(cameraDist, 1.0e-4);
    float NdotV = dot(N, rayDir);
    
    if (depth > 0.0 && NdotV > 0.0 && uSkyLight.z < 0.5) // not in probe captures
    {
        float2 marchWeights = max(float2(weights[0], weights[1]) - weights[2], 0.0);
        marchWeights /= max(marchWeights.x + marchWeights.y, 1.0e-4);
        texPos += ParallaxOffset(uint2(layers[0], layers[1]), marchWeights, i.worldPos, rayDir, NdotV, depth,
                                 triBlend, dx, dy);
    }
#endif

    // height blend: where layers meet, the one that sticks out higher covers the other. the material is 16 bit
    f16_4 albedos[T_SHADE_LAYERS];
    f16_4 arms[T_SHADE_LAYERS];
    f16 layerShare[T_SHADE_LAYERS];
    f16 highest = f16(0.0);
    for (uint k = 0u; k < T_SHADE_LAYERS; k++)
    {
        albedos[k] = f16(0.0);
        arms[k] = f16(0.0);
        layerShare[k] = f16(weights[k]);
        if (weights[k] <= 0.0) continue;
        albedos[k] = SampleTriplanarLayer(AlbedoLayers, layers[k], texPos, triBlend, dx, dy);
        arms[k] = SampleTriplanarLayer(ArmLayers, layers[k], texPos, triBlend, dx, dy);
        highest = max(highest, layerShare[k] + arms[k].a);
    }
    f16_4 albedoSample = f16(0.0);
    f16_4 armSample = f16(0.0);
    f16 blendSum = f16(0.0);
    f16_3 bump = f16(0.0);
    for (uint k = 0u; k < T_SHADE_LAYERS; k++)
    {
        f16 b = max(layerShare[k] + arms[k].a - (highest - f16(T_HEIGHT_BLEND)), f16(0.0)) * saturate(layerShare[k] * f16(8.0));
        albedoSample += albedos[k] * b;
        armSample += arms[k] * b;
        blendSum += b;
#ifndef IS_MOBILE
        if (b > f16(0.0)) bump += SampleTriplanarBump(layers[k], texPos, triBlend, dx, dy) * b;
#endif
    }
    f16 invSum = f16(1.0) / max(blendSum, f16(0.0001));
    albedoSample *= invSum;
    armSample *= invSum;
    bump *= invSum;

    // 32 bit: derivatives (specular anti aliasing), the shadow and the sky lookup take it
    float3 shadingN = normalize(N + float3(bump) * TERRAIN_NORMAL_STRENGTH);
    f16_3 baseColor = SRGBToLinear(albedoSample.rgb) * max(armSample.r, f16(0.08));
    // broad patches of lighter and darker, warmer and cooler ground: a wide field of one layer is not one repeated
    // picture. flat ground only, from above the noise would streak down the cliffs
    float patches = Noise(i.worldPos.xz * 0.045) * 0.65 + Noise(i.worldPos.xz * 0.17 + 19.0) * 0.35;
    f16_3 cast = lerp(f16_3(1.09, 1.0, 0.86), f16_3(0.90, 1.02, 1.08), f16(Noise(i.worldPos.xz * 0.021 + 71.0)));
    baseColor *= lerp(f16_3(1.0, 1.0, 1.0), cast * lerp(f16(0.76), f16(1.2), f16(patches)), f16(saturate(N.y)));

    if (uBrushPosRadius.w > 0.0)
    {
        float brushDist = distance(i.worldPos, uBrushPosRadius.xyz);
        float glow = 1.0 - smoothstep(uBrushPosRadius.w * 0.7, uBrushPosRadius.w, brushDist);
        baseColor = lerp(baseColor, f16_3(1.0, 0.85, 0.45), f16(glow * 0.55));
    }

    float3 viewDir = uCameraPositionPS.xyz - i.worldPos;
    // the side of the mesh faces the camera, not the bumped normal: bumps may tilt away at grazing angles
    float facing = dot(N, viewDir) < 0.0 ? -1.0 : 1.0;
    shadingN *= facing;
    f16 metallic = saturate(armSample.b);
    f16 roughness = f16(SpecularAntiAliasing(float(saturate(armSample.g)), ddx(shadingN), ddy(shadingN)));
    ApplyWetness(i.worldPos, N * facing, metallic, baseColor, roughness);

    float shadow = SampleCascadedShadow(ShadowMap, ShadowSampler, DistantShadowMap,
                                        i.shadowPos0, i.shadowPos1, i.shadowPos2, i.distantShadowPos,
                                        i.viewDepth, i.cascadeSplits, N * facing, uSunDirection.xyz, i.position.xy);
    float2 uv = saturate(i.position.xy / float2(uOutputSize));
    float ao = AmbientOcclusion.SampleLevel(Sampler, uv, 0.0);
    shadow *= ContactShadow.SampleLevel(Sampler, uv, 0.0);
    
    f16_3 normal16 = f16_3(shadingN);
    float3 color = ApplyPBR(baseColor, normal16, viewDir, metallic, roughness,
                            shadow, uSunDirection.xyz, uSunColor);
    // terrain has no screen space reflection, the sky environment is its whole specular ambient
    float3 diffuseLight = uAmbientFill.rgb;
    float3 specularLight = float3(0.0f, 0.0f, 0.0f);
#if SKY_IBL
    if (uAmbientFill.w > 0.5f)
    {
        SkyLookup sky = MakeSkyLookup(shadingN, normalize(viewDir), float(roughness));
        diffuseLight += SampleSkyIrradiance(SkyIrradiance, SkyEnvSampler, sky.normalUV) * uSkyLight.x;
        float grazing = saturate(dot(shadingN, normalize(viewDir)));
        specularLight = SampleSkySpecular(SkyEnvironment, SkyEnvSampler, sky) * uSkyLight.y
                      * lerp(TERRAIN_GRAZING_SPECULAR, 1.0f, grazing);
    }
#endif
    diffuseLight  *= i.skyOpen;
    specularLight *= i.skyOpen;
    color += ApplyAmbientLighting(baseColor, normal16, viewDir, metallic, roughness, f16(ao),
                                  f16_3(diffuseLight), f16_3(specularLight), f16_4(0.0, 0.0, 0.0, 0.0));
    if (uSkyLight.z < 0.5f) // a probe capture has no light clusters of its own
        color += AccumulateClusterLights(baseColor, normal16, viewDir, metallic, roughness,
                                         i.worldPos, ao, uv, i.viewDepth);
    return float4(color, 1.0);
}
