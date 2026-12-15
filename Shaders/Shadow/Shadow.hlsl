#ifndef SHADOW_HLSL
#define SHADOW_HLSL

#include "../../Include/RenderLimits.h"

static const float2 ShadowKernel[32] =
{
    float2(0.382143, -0.750672),
    float2(-0.699118, 0.417980),
    float2(0.017911, 0.530034),
    float2(0.461916, -0.497940),
    float2(0.138959, -0.753612),
    float2(-0.619547, 0.523433),
    float2(-0.403566, 0.251649),
    float2(0.501719, -0.631005),
    float2(0.409324, 0.174980),
    float2(-0.649627, -0.377275),
    float2(0.134689, -0.450591),
    float2(-0.686986, 0.133178),
    float2(-0.089575, -0.083734),
    float2(0.007943, 0.826362),
    float2(-0.057125, -0.329970),
    float2(0.078787, -0.175278),
    float2(-0.772931, 0.384923),
    float2(0.551949, -0.669406),
    float2(-0.087713, 0.962403),
    float2(0.094594, -0.576342),
    float2(-0.362402, -0.462390),
    float2(0.714690, -0.311474),
    float2(0.801766, -0.471645),
    float2(0.069921, 0.802410),
    float2(0.422638, -0.300293),
    float2(-0.774194, -0.435089),
    float2(0.359599, -0.633199),
    float2(-0.721211, -0.323427),
    float2(0.242559, 0.850162),
    float2(-0.737375, -0.288707),
    float2(-0.865741, 0.433705),
    float2(-0.191099, -0.707353)
};

struct ShadowCascadeBuffer {
    float4 lightViewProj[SHADOW_MATRIX_COUNT * 4]; // cascades, then the distant map (SHADOW_DISTANT_INDEX). a zero distant matrix: off
    float4 splitDistances;
};

struct PointShadowMatrix {
    float4 lightViewProj[4];
};

float4 MulShadowCascade(ShadowCascadeBuffer cascades, uint cascadeIndex, float4 p)
{
    uint row = cascadeIndex * 4u;
    return float4(dot(p, cascades.lightViewProj[row + 0u]),
                  dot(p, cascades.lightViewProj[row + 1u]),
                  dot(p, cascades.lightViewProj[row + 2u]),
                  dot(p, cascades.lightViewProj[row + 3u]));
}

float4 MulPointShadowSide(PointShadowMatrix side, float4 p)
{
    return float4(dot(p, side.lightViewProj[0u]),
                  dot(p, side.lightViewProj[1u]),
                  dot(p, side.lightViewProj[2u]),
                  dot(p, side.lightViewProj[3u]));
}

#define SHADOW_SLOPE_BIAS     2.0f   // in shadow texels, covers the pcf kernel radius
#define SHADOW_SLOPE_BIAS_MAX 0.005f // limits light leaking on grazing surfaces

// cascade caster depth. fwidth is the depth change over one shadow texel, so the bias
// follows the texel size, which grows with every cascade
float ShadowCasterDepth(float depth)
{
    return depth + min(fwidth(depth) * SHADOW_SLOPE_BIAS, SHADOW_SLOPE_BIAS_MAX);
}

#define SHADOW_PCF_RADIUS   1.75f       // in shadow texels
#define SHADOW_GOLDEN_STEP  float2(-0.73736888f, 0.67549029f) // cos, sin of the golden angle

// bilinearly weighted 2x2 depth compare. the cascades are mips of a color texture, so
// neither a comparison sampler nor Gather can be used. samp is a nearest, clamping sampler
float ShadowCompareBilinear(Texture2D<float> shadowMap, SamplerState samp, float2 uv,
                            float size, float mip, float depth)
{
    float2 texelPos = uv * size - 0.5f;
    float2 base = floor(texelPos);
    float2 f = texelPos - base;
    float invSize = 1.0f / size;
    float2 uv00 = (base + 0.5f) * invSize;

    float s00 = float(shadowMap.SampleLevel(samp, uv00, mip) >= depth);
    float s10 = float(shadowMap.SampleLevel(samp, uv00 + float2(invSize, 0.0f), mip) >= depth);
    float s01 = float(shadowMap.SampleLevel(samp, uv00 + float2(0.0f, invSize), mip) >= depth);
    float s11 = float(shadowMap.SampleLevel(samp, uv00 + float2(invSize, invSize), mip) >= depth);
    return lerp(lerp(s00, s10, f.x), lerp(s01, s11, f.x), f.y);
}

uint ShadowTapCount(uint cascadeIndex)
{
#ifdef IS_MOBILE
    return 1u; // each tap is 4 texture fetches, the tile gpus are texture bound
#else
    return 8u - cascadeIndex * 2u;
#endif
}

float SampleShadow(Texture2D<float> shadowMap, SamplerState samp,
                   float4 shadowPos, uint cascadeIndex,
                   float3 normal, float3 lightDir, float rotation)
{
    uint tapCount = ShadowTapCount(cascadeIndex);
    float3 proj  = shadowPos.xyz / shadowPos.w;
    float2 uv    = proj.xy * float2(0.5f, -0.5f) + 0.5f;
    float  depth = proj.z;
    if (shadowPos.w <= 0.0f || any(uv < 0.0f) || any(uv > 1.0f) || depth < 0.0f || depth > 1.0f)
        return 1.0f;

    uint width, height;
    shadowMap.GetDimensions(width, height);
    float cascadeSize = float(max(width >> cascadeIndex, 1u));
    float texel = 1.0f / cascadeSize;

    // small on purpose, the slope part of the bias is applied by ShadowCasterDepth
    float cascadeBiasScale = 1.0 + (cascadeIndex * 0.15);
    float ndotl = saturate(dot(normal, lightDir));
    float bias  = max(0.00012f * (1.0f - ndotl), 0.00005f) * cascadeBiasScale;
    // facing away from the sun the diffuse term is zero already, one tap keeps back lit translucency approximately right
    if (ndotl <= 0.0f) tapCount = 1u;

    float shadow = 0.0f;
    float2 direction;
    sincos(rotation, direction.y, direction.x);

    [loop]
    for (uint i = 0u; i < tapCount; i++)
    {
        // vogel disk, evenly covers the disk for any tap count
        // a single tap stays in the center, so it does not turn into noise
        float radius = sqrt((float(i) + 0.5f) / float(tapCount)) * SHADOW_PCF_RADIUS * float(tapCount > 1u);
        float2 sampleUV = uv + direction * (radius * texel);
        direction = float2(direction.x * SHADOW_GOLDEN_STEP.x - direction.y * SHADOW_GOLDEN_STEP.y,
                           direction.x * SHADOW_GOLDEN_STEP.y + direction.y * SHADOW_GOLDEN_STEP.x);
        shadow += ShadowCompareBilinear(shadowMap, samp, sampleUV, cascadeSize, float(cascadeIndex), depth - bias);
        // the first 4 taps cover the kernel disk: all lit or all shadowed means no penumbra here, skip the rest
        if (i == 3u && tapCount > 4u)
        {
            if (shadow >= 3.999f) return 1.0f;
            if (shadow <= 0.001f) return 0.02f;
        }
    }
    return max(shadow / float(tapCount), 0.02f);
}

struct ShadowSelection
{
    uint  cascade;
    float blend;    // weight of cascade + 1, 0 when only one is sampled
    float rotation; // of the kernel
    uint  cheap;
};

// selects the cascade by view depth, with a cross fade into the next one near the split
// cheap: one tap in one cascade
ShadowSelection SelectShadowCascade(float viewDepth, float3 splits, float2 pixel, bool cheap)
{
    ShadowSelection selection;
    uint cascade = 0u;
    if (viewDepth > splits.x) cascade = 1u;
    if (viewDepth > splits.y) cascade = 2u;

    // interleaved gradient noise rotates the kernel per pixel
    float noise = frac(52.9829189f * frac(dot(pixel, float2(0.06711056f, 0.00583715f))));
    float blend = 0.0f;
    if (cascade < SHADOW_CASCADE_COUNT - 1u)
    {
        float split = splits[cascade];
        blend = saturate((viewDepth - split * (1.0f - SHADOW_CASCADE_BLEND)) / (split * SHADOW_CASCADE_BLEND));
    }

    bool singleCascade = cheap;
#ifdef IS_MOBILE
    singleCascade = true;
#endif
    if (singleCascade)
    {
        // the noise picks between the two cascades inside the blend band
        if (blend > noise)
            cascade++;
        blend = 0.0f;
    }

    selection.cascade  = cascade;
    selection.blend    = blend;
    selection.rotation = noise * 6.2831853f;
    selection.cheap    = uint(cheap);
    return selection;
}

#define DISTANT_SHADOW_BAND  0.15f // fraction of the last split cross faded from the cascades into the distant map
#define DISTANT_SHADOW_BIAS  0.0004f

// the distant map: one sun shadow map covering far past the cascades, low resolution, a 2x2 compare.
// w <= 0 (zero matrix) when the distant map is off
float SampleDistantShadow(Texture2D<float> distantMap, SamplerState samp, float4 shadowPos, float3 normal, float3 lightDir)
{
    float3 proj = shadowPos.xyz / shadowPos.w;
    float2 uv   = proj.xy * float2(0.5f, -0.5f) + 0.5f;
    if (any(uv < 0.0f) || any(uv > 1.0f) || proj.z < 0.0f || proj.z > 1.0f) return 1.0f;
    uint width, height;
    distantMap.GetDimensions(width, height);
    float ndotl = saturate(dot(normal, lightDir));
    float bias = DISTANT_SHADOW_BIAS * (2.0f - ndotl);
    return max(ShadowCompareBilinear(distantMap, samp, uv, float(width), 0.0f, proj.z - bias), 0.02f);
}

// how much of the distant map replaces the cascades at viewDepth: 0 before the band, 1 past the last split
float DistantShadowWeight(float4 distantPos, float viewDepth, float lastSplit)
{
#ifdef IS_MOBILE
    return 0.0f; // no distant map on mobile, the compiler drops every distant fetch
#endif
    if (distantPos.w <= 0.0f) return 0.0f; // off: the cascades fade to unshadowed as before
    return saturate((viewDepth - lastSplit * (1.0f - DISTANT_SHADOW_BAND)) / (lastSplit * DISTANT_SHADOW_BAND));
}

// for light space positions interpolated from the vertex shader. distantPos: SHADOW_DISTANT_INDEX
float SampleCascadedShadow(Texture2D<float> shadowMap, SamplerState samp, Texture2D<float> distantMap,
                           float4 shadowPos0, float4 shadowPos1, float4 shadowPos2, float4 distantPos,
                           float viewDepth, float3 splits,
                           float3 normal, float3 lightDir, float2 pixel)
{
    float distant = DistantShadowWeight(distantPos, viewDepth, splits.z);
    if (distant >= 1.0f) return SampleDistantShadow(distantMap, samp, distantPos, normal, lightDir);
    float4 positions[3] = { shadowPos0, shadowPos1, shadowPos2 };
    ShadowSelection selection = SelectShadowCascade(viewDepth, splits, pixel, false);
    uint cascade = selection.cascade;
    float shadow = SampleShadow(shadowMap, samp, positions[cascade], cascade, normal, lightDir, selection.rotation);
    if (selection.blend > 0.0f)
    {
        float next = SampleShadow(shadowMap, samp, positions[cascade + 1u], cascade + 1u, normal, lightDir, selection.rotation);
        shadow = lerp(shadow, next, selection.blend);
    }
    if (distant > 0.0f) shadow = lerp(shadow, SampleDistantShadow(distantMap, samp, distantPos, normal, lightDir), distant);
    return shadow;
}

// reads only the matrix of one cascade, a dynamic index into a copy of the buffer would load all of it
float4 LoadShadowCascadePosition(StructuredBuffer<ShadowCascadeBuffer> cascades, uint cascadeIndex, float4 p)
{
    uint row = cascadeIndex * 4u;
    return float4(dot(p, cascades[0].lightViewProj[row + 0u]),
                  dot(p, cascades[0].lightViewProj[row + 1u]),
                  dot(p, cascades[0].lightViewProj[row + 2u]),
                  dot(p, cascades[0].lightViewProj[row + 3u]));
}

// per pixel: only transforms into the cascades it samples
float SampleCascadedShadowWorld(Texture2D<float> shadowMap, SamplerState samp, Texture2D<float> distantMap,
                                StructuredBuffer<ShadowCascadeBuffer> cascades,
                                float3 worldPos, float viewDepth,
                                float3 normal, float3 lightDir, float2 pixel, bool cheap)
{
    float4 distantPos = LoadShadowCascadePosition(cascades, SHADOW_DISTANT_INDEX, float4(worldPos, 1.0f));
    float distant = DistantShadowWeight(distantPos, viewDepth, cascades[0].splitDistances.z);
    if (distant >= 1.0f) return SampleDistantShadow(distantMap, samp, distantPos, normal, lightDir);
    ShadowSelection selection = SelectShadowCascade(viewDepth, cascades[0].splitDistances.xyz, pixel, cheap);
    uint cascade = selection.cascade;
    float4 world = float4(worldPos, 1.0f);
    float shadow = SampleShadow(shadowMap, samp, LoadShadowCascadePosition(cascades, cascade, world), cascade, normal, lightDir, selection.rotation);
    if (selection.blend > 0.0f)
    {
        float next = SampleShadow(shadowMap, samp, LoadShadowCascadePosition(cascades, cascade + 1u, world), cascade + 1u, normal, lightDir, selection.rotation);
        shadow = lerp(shadow, next, selection.blend);
    }
    if (distant > 0.0f) shadow = lerp(shadow, SampleDistantShadow(distantMap, samp, distantPos, normal, lightDir), distant);
    return shadow;
}

#endif
