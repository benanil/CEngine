// Froxel volumetric fog, pass 1: per froxel density and in-scattered light (sun with cascade shadows,
// ambient fog color, point and spot lights with their shadow maps), blended with the reprojected
// previous frame. One 4x4x4 cluster per workgroup, the local lights are culled per cluster first.
#include "../../Include/RenderLimits.h"
#include "../CommonStructs.hlsl"
#include "../Shadow/Shadow.hlsl"

cbuffer FroxelInjectParams : register(b0, space2)
{
    float4x4 invViewProj;       // unjittered
    float4x4 prevViewProj;      // the history volume's frame
    float4 cameraPosition;      // w = slice jitter, -0.5..0.5
    float4 cameraForward;       // w = 1 when the history is valid
    float4 prevCameraPosition;
    float4 prevCameraForward;
    float4 lightDirection;      // toward the sun / moon that casts the cascade shadows, w = HG anisotropy
    float4 sunColor;            // rgb direct sun light (GetRenderSunLight) * sun scale, w = local light scale
    float4 sunDirection;        // sky sun direction, only for the FogSunTint of the ambient term
    float4 fogColorDensity;     // rgb = fog color, w = overall density scale
    float4 fogParams;           // x = base height, y = height falloff, z = sun scatter amt, w = enable (0/1)
    float4 weather;             // x = cloud coverage, y = fogginess
    float4 noiseParams;         // xyz = drift offset in noise cells, w = 1 / noise cell size (meters)
    float4 noiseAmount;         // x = 0 uniform fog, 1 fully broken up
    uint   numLights;
    uint   frame;
    float2 padding0;
};

Texture2D<float>      ShadowMap          : register(t0, space0);
Texture2DArray<float> PointShadowTexture : register(t1, space0);
Texture2DArray<float> SpotShadowTexture  : register(t2, space0);
Texture3D<float4>     HistoryTexture     : register(t3, space0);
Texture2DArray<float> NoiseTexture       : register(t4, space0); // 64^3 random bytes, g_RenderState.skyNoise3D
StructuredBuffer<LightGPU>            sLights             : register(t5, space0);
StructuredBuffer<PointShadowMatrix>   PointShadowMatrices : register(t6, space0);
StructuredBuffer<PointShadowMatrix>   SpotShadowMatrices  : register(t7, space0);
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades     : register(t8, space0);
SamplerState ShadowSampler      : register(s0, space0);
SamplerState PointShadowSampler : register(s1, space0);
SamplerState SpotShadowSampler  : register(s2, space0);
SamplerState HistorySampler     : register(s3, space0);
SamplerState NoiseSampler       : register(s4, space0); // bilinear, repeat
[[vk::image_format("rgba16f")]] RWTexture3D<float4> OutputScatter : register(u0, space1);

#define LOCAL_SHADOW_TAPS 1
#define LOCAL_LIGHTS_NO_TILE_GRID
#include "../LocalLights.hlsl"
#include "FogCommon.hlsl"     // FogSunTint
#include "FroxelCommon.hlsl"

#define FROXEL_HISTORY_WEIGHT 0.9f
#define FROXEL_SUN_RADIANCE   float3(12.0f, 11.6f, 10.8f) // float3(3.0, 2.9, 2.7) * 4, same sun as ApplyPBR

groupshared float3 gClusterMin;
groupshared float3 gClusterMax;
groupshared uint   gLightCount;
groupshared uint   gLightList[FROXEL_MAX_CLUSTER_LIGHTS];
#ifdef IS_WEB
groupshared float3 gClusterCorners[8]; // no subgroups on WebGPU core, the 8 corners meet in LDS instead
#endif

float3 FroxelWorldPosition(float3 rayDir, float viewDepth)
{
    return cameraPosition.xyz + rayDir * (viewDepth / max(dot(rayDir, cameraForward.xyz), 1e-3f));
}

// smooth value noise, p in noise cells. the smoothed fraction drives the bilinear filter in xy,
// z blends two layers of the array by hand
float FogValueNoise(float3 p)
{
    float3 i = floor(p);
    float3 f = frac(p);
    f = f * f * (3.0f - 2.0f * f);
    float2 uv = (i.xy + f.xy + 0.5f) / 64.0f;
    float z0 = i.z - 64.0f * floor(i.z / 64.0f);
    float z1 = z0 + 1.0f;
    if (z1 >= 64.0f) z1 = 0.0f;
    float a = NoiseTexture.SampleLevel(NoiseSampler, float3(uv, z0), 0.0f);
    float b = NoiseTexture.SampleLevel(NoiseSampler, float3(uv, z1), 0.0f);
    return lerp(a, b, f.z);
}

// drifting density variation, averages to 1 so the overall fog amount stays the same
float FogDensityNoise(float3 worldPos)
{
    if (noiseAmount.x <= 0.0f)
        return 1.0f;
    float3 p = worldPos * noiseParams.w + noiseParams.xyz;
    float n = FogValueNoise(p) * 0.65f + FogValueNoise(p * 2.03f + 17.3f) * 0.35f;
    return max(lerp(1.0f, n * 2.0f, noiseAmount.x), 0.0f);
}

// same density as the analytic height fog in TonemapCompute.hlsl, so both modes match
float FroxelExtinction(float3 worldPos)
{
    float heightExp = min(-max(fogParams.y, 1e-4f) * (worldPos.y - fogParams.x), 30.0f);
    return (fogColorDensity.w * 0.01f * exp(heightExp) + weather.y * 0.004f) * FogDensityNoise(worldPos);
}

float3 FroxelLocalLight(LightGPU light, float3 worldPos, float3 rayDir, float g)
{
    float3 lightVector = light.positionRadius.xyz - worldPos;
    float distanceSq = dot(lightVector, lightVector);
    float radius = max(light.positionRadius.w, 0.001f);
    if (distanceSq >= radius * radius)
        return float3(0.0f, 0.0f, 0.0f);

    float distanceToLight = sqrt(max(distanceSq, 0.00001f));
    float3 lightDir = lightVector / distanceToLight;
    float attenuation = saturate(1.0f - distanceToLight / radius);
    attenuation *= attenuation;

    uint lightType = LightGPU_Type(light);
    if (lightType == LIGHT_TYPE_SPOT)
    {
        float coneCos = float(LIGHT_DIRECTION_CONE(light).w);
        float spotCos = dot(normalize(-float3(LIGHT_DIRECTION_CONE(light).xyz)), lightDir);
        float spot = saturate((spotCos - coneCos) / max(1.0f - coneCos, 0.0001f));
        attenuation *= spot * spot;
    }
    if (attenuation <= 0.0f)
        return float3(0.0f, 0.0f, 0.0f);

    // a froxel has no surface, the normal facing the light keeps the receiver bias minimal
    float shadow = 1.0f;
    if (lightType == LIGHT_TYPE_POINT)
        shadow = LocalLights_SamplePointShadow(light, worldPos, lightDir, lightDir);
    else if (lightType == LIGHT_TYPE_SPOT)
        shadow = LocalLights_SampleSpotShadow(light, worldPos, lightDir, lightDir);

    float phase = FroxelPhaseHG(dot(lightDir, rayDir), g);
    return LightGPU_Color(light) * LightGPU_Intensity(light) * attenuation * shadow * phase;
}

void CullClusterLights(uint3 groupId, uint groupIndex)
{
    if (groupIndex == 0u)
        gLightCount = 0u;
    // cluster bounds: lanes 0..7 each build one corner, widened by half a slice on both depth sides for the jitter.
    // the 8 lanes always share the first wave, so a wave min / max reduces them without groupshared atomics
    if (groupIndex < 8u)
    {
        float2 uv0 = float2(groupId.xy * FROXEL_GROUP_SIZE) / float2(FROXEL_X, FROXEL_Y);
        float2 uv1 = min(float2((groupId.xy + 1u) * FROXEL_GROUP_SIZE) / float2(FROXEL_X, FROXEL_Y), 1.0f);
        float depth0 = FroxelSliceToDepth(saturate((float(groupId.z * FROXEL_GROUP_SIZE) - 0.5f) / float(FROXEL_Z)));
        float depth1 = FroxelSliceToDepth(saturate((float((groupId.z + 1u) * FROXEL_GROUP_SIZE) + 0.5f) / float(FROXEL_Z)));
        if (groupId.z == 0u)
            depth0 = 0.0f;

        float2 uv = float2((groupIndex & 1u) != 0u ? uv1.x : uv0.x, (groupIndex & 2u) != 0u ? uv1.y : uv0.y);
        float depth = (groupIndex & 4u) != 0u ? depth1 : depth0;
        float3 corner = FroxelWorldPosition(FroxelViewRay(invViewProj, cameraPosition.xyz, uv), depth);
#ifdef IS_WEB
        gClusterCorners[groupIndex] = corner;
#else
        float3 minP = WaveActiveMin(corner);
        float3 maxP = WaveActiveMax(corner);
        if (groupIndex == 0u)
        {
            gClusterMin = minP;
            gClusterMax = maxP;
        }
#endif
    }
    GroupMemoryBarrierWithGroupSync();

    const uint groupThreads = FROXEL_GROUP_SIZE * FROXEL_GROUP_SIZE * FROXEL_GROUP_SIZE;
#ifdef IS_WEB
    float3 clusterMin = gClusterCorners[0];
    float3 clusterMax = gClusterCorners[0];
    [unroll]
    for (uint c = 1u; c < 8u; c++)
    {
        clusterMin = min(clusterMin, gClusterCorners[c]);
        clusterMax = max(clusterMax, gClusterCorners[c]);
    }
#else
    float3 clusterMin = gClusterMin;
    float3 clusterMax = gClusterMax;
#endif
    for (uint i = groupIndex; i < numLights; i += groupThreads)
    {
        LightGPU light = sLights[i];
        float radius = max(light.positionRadius.w, 0.001f);
        float3 closest = clamp(light.positionRadius.xyz, clusterMin, clusterMax);
        float3 delta = closest - light.positionRadius.xyz;
        bool hit = dot(delta, delta) < radius * radius;
#ifdef IS_WEB
        // no subgroups: one groupshared atomic per hit lane
        if (hit)
        {
            uint slot;
            InterlockedAdd(gLightCount, 1u, slot);
            if (slot < FROXEL_MAX_CLUSTER_LIGHTS)
                gLightList[slot] = i;
        }
#else
        // one groupshared atomic per wave, lanes take consecutive slots by prefix count
        uint hits = WaveActiveCountBits(hit);
        uint base = 0u;
        if (hits != 0u && WaveIsFirstLane())
            InterlockedAdd(gLightCount, hits, base);
        base = WaveReadLaneFirst(base);
        uint slot = base + WavePrefixCountBits(hit);
        if (hit && slot < FROXEL_MAX_CLUSTER_LIGHTS)
            gLightList[slot] = i;
#endif
    }
    GroupMemoryBarrierWithGroupSync();
}

[numthreads(FROXEL_GROUP_SIZE, FROXEL_GROUP_SIZE, FROXEL_GROUP_SIZE)]
void main(uint3 tid : SV_DispatchThreadID, uint3 groupId : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
    CullClusterLights(groupId, groupIndex);
    if (tid.x >= FROXEL_X || tid.y >= FROXEL_Y || tid.z >= FROXEL_Z) return;

    float2 uv = (float2(tid.xy) + 0.5f) / float2(FROXEL_X, FROXEL_Y);
    float3 rayDir = FroxelViewRay(invViewProj, cameraPosition.xyz, uv);
    float jitteredDepth = FroxelSliceToDepth((float(tid.z) + 0.5f + cameraPosition.w) / float(FROXEL_Z));
    float3 worldPos = FroxelWorldPosition(rayDir, jitteredDepth);

    float extinction = FroxelExtinction(worldPos);
    float g = lightDirection.w;

    // ambient: the old fog color, so an unlit volume converges to the analytic fog
    float3 inscatter = FogSunTint(fogColorDensity.rgb, rayDir);

    if (any(sunColor.rgb > 0.0f))
    {
        float2 pixel = float2(tid.xy) + float2(frame * 7u, frame * 13u);
        float shadow = SampleCascadedShadowWorld(ShadowMap, ShadowSampler, sShadowCascades, worldPos, jitteredDepth,
                                                 lightDirection.xyz, lightDirection.xyz, pixel, true);
        float phase = FroxelPhaseHG(dot(lightDirection.xyz, rayDir), g);
        inscatter += FROXEL_SUN_RADIANCE * sunColor.rgb * saturate(shadow) * phase;
    }

    uint lightCount = min(gLightCount, FROXEL_MAX_CLUSTER_LIGHTS);
    float3 local = float3(0.0f, 0.0f, 0.0f);
    for (uint i = 0u; i < lightCount; i++)
        local += FroxelLocalLight(sLights[gLightList[i]], worldPos, rayDir, g);
    inscatter += local * sunColor.w;

    // scattering albedo 1: scattering == extinction
    float4 current = float4(inscatter * extinction, extinction);

    if (cameraForward.w > 0.5f)
    {
        // reproject the froxel center (not the jittered sample) into last frame's volume
        float centerDepth = FroxelSliceToDepth((float(tid.z) + 0.5f) / float(FROXEL_Z));
        float3 centerPos = FroxelWorldPosition(rayDir, centerDepth);
        float4 prevClip = mul(prevViewProj, float4(centerPos, 1.0f));
        if (prevClip.w > 0.0f)
        {
            float2 prevUV = prevClip.xy / prevClip.w * float2(0.5f, -0.5f) + 0.5f;
            float prevDepth = dot(centerPos - prevCameraPosition.xyz, prevCameraForward.xyz);
            float prevW = FroxelDepthToSlice(prevDepth);
            if (all(prevUV >= 0.0f) && all(prevUV <= 1.0f) && prevDepth > 0.0f && prevW <= 1.0f)
            {
                float4 history = HistoryTexture.SampleLevel(HistorySampler, float3(prevUV, prevW), 0.0f);
                current = lerp(current, history, FROXEL_HISTORY_WEIGHT);
            }
        }
    }
    OutputScatter[tid] = current;
}
