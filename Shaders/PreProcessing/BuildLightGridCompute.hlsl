// Clustered light culling, shared by the forward shaders (LocalLights.hlsl AccumulateClusterLights) and the froxel
// fog (FroxelInjectCompute). The clusters are the fog's 4x4x4 froxel groups: LIGHT_CLUSTER_X x Y columns over the
// screen, LIGHT_CLUSTER_Z exponential depth slices (FroxelCommon.hlsl), the last slice reaches to infinity so
// surfaces past FROXEL_FAR still find their lights.
//
// One workgroup per cluster column. It reads the depth of its screen rect once to learn which slices hold geometry
// and how deep the column goes, then tests every light against the slice boxes. Slices behind the column's farthest
// surface stay empty: neither a surface nor the visible fog reads them. A column that sees sky keeps every slice,
// the fog is visible through it. sLightVisibility only counts slices that hold geometry, so the shadow assignment
// still sees which lights touch visible surfaces.
#include "../../Include/RenderLimits.h"
#include "../CommonStructs.hlsl"
#include "../PostProcessing/FroxelCommon.hlsl"

// Read-only (space0): sampled depth first, then the light storage buffer.
Texture2D<float>           DepthTexture : register(t0, space0); // reversed-Z device depth, 0 = sky
SamplerState               DepthSampler : register(s0, space0);
StructuredBuffer<LightGPU> sLights      : register(t1, space0);
// Read-write (space1).
RWStructuredBuffer<uint2> sLightGrid       : register(u0, space1); // per cluster {offset, count}
RWStructuredBuffer<uint>  sLightIndex      : register(u1, space1); // MAX_LIGHTS_PER_CLUSTER slots per cluster
RWStructuredBuffer<uint>  sLightVisibility : register(u2, space1); // per light, 1 if it reaches visible geometry

cbuffer Params : register(b0, space2)
{
    float4x4 invViewProj;    // unjittered, the fog's camera
    float4   cameraPosition; // xyz
    float4   cameraForward;  // xyz
    uint2    screenSize;     // the depth texture
    uint     numLights;
    uint     resetMode;      // 1 = clear the per-light visibility, then return
};

#define CLUSTER_THREADS 64u

groupshared uint   gSliceMask;   // slices that hold geometry
groupshared uint   gSliceLimit;  // slices [0, gSliceLimit) get light lists
groupshared float3 gSliceMin[LIGHT_CLUSTER_Z];
groupshared float3 gSliceMax[LIGHT_CLUSTER_Z];
groupshared uint   gCount[LIGHT_CLUSTER_Z];
groupshared uint   gList[LIGHT_CLUSTER_Z * MAX_LIGHTS_PER_CLUSTER];

uint ClusterSliceOfDepth(float viewDepth)
{
    uint froxelSlice = uint(saturate(FroxelDepthToSlice(viewDepth)) * float(FROXEL_Z));
    return min(froxelSlice / FROXEL_GROUP_SIZE, LIGHT_CLUSTER_Z - 1u);
}

float3 ClusterWorldPosition(float3 rayDir, float viewDepth)
{
    return cameraPosition.xyz + rayDir * (viewDepth / max(dot(rayDir, cameraForward.xyz), 1e-3f));
}

[numthreads(CLUSTER_THREADS, 1, 1)]
void main(uint3 groupId : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
    if (resetMode != 0u)
    {
        uint flat = groupId.x * CLUSTER_THREADS + groupIndex;
        if (flat < numLights) sLightVisibility[flat] = 0u;
        return;
    }

    if (groupIndex == 0u)
    {
        gSliceMask = 0u;
        gSliceLimit = 0u;
    }
    if (groupIndex < LIGHT_CLUSTER_Z)
        gCount[groupIndex] = 0u;
    GroupMemoryBarrierWithGroupSync();

    // screen rect of this column, in froxel cells then pixels
    float2 uv0 = float2(groupId.xy * FROXEL_GROUP_SIZE) / float2(FROXEL_X, FROXEL_Y);
    float2 uv1 = min(float2((groupId.xy + 1u) * FROXEL_GROUP_SIZE) / float2(FROXEL_X, FROXEL_Y), 1.0f);
    uint2 p0 = min(uint2(uv0 * float2(screenSize)), screenSize - 1u);
    uint2 p1 = max(min(uint2(ceil(uv1 * float2(screenSize))), screenSize), p0 + 1u);
    uint2 rect = p1 - p0;

    uint sliceMask = 0u;
    uint sliceLimit = 0u;
    for (uint i = groupIndex; i < rect.x * rect.y; i += CLUSTER_THREADS)
    {
        uint2 pixel = p0 + uint2(i % rect.x, i / rect.x);
        float depth = DepthTexture.Load(int3(pixel, 0));
        if (depth <= 0.0f)
        {
            sliceLimit = LIGHT_CLUSTER_Z; // sky: the fog shows through every slice
            continue;
        }
        float2 uv = (float2(pixel) + 0.5f) / float2(screenSize);
        float4 world = mul(invViewProj, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
        float viewDepth = dot(world.xyz / world.w - cameraPosition.xyz, cameraForward.xyz);
        uint slice = ClusterSliceOfDepth(viewDepth);
        sliceMask |= 1u << slice;
        sliceLimit = max(sliceLimit, slice + 1u);
    }
    InterlockedOr(gSliceMask, sliceMask);
    InterlockedMax(gSliceLimit, sliceLimit);

    // slice boxes from the 4 corner rays, widened by half a froxel slice on both depth sides for the fog's jitter
    if (groupIndex < LIGHT_CLUSTER_Z)
    {
        uint z = groupIndex;
        float depth0 = FroxelSliceToDepth(saturate((float(z * FROXEL_GROUP_SIZE) - 0.5f) / float(FROXEL_Z)));
        float depth1 = FroxelSliceToDepth(saturate((float((z + 1u) * FROXEL_GROUP_SIZE) + 0.5f) / float(FROXEL_Z)));
        if (z == 0u) depth0 = 0.0f;
        if (z == LIGHT_CLUSTER_Z - 1u) depth1 = 1e6f; // surfaces past the fog range
        float3 boxMin = float3(1e30f, 1e30f, 1e30f);
        float3 boxMax = float3(-1e30f, -1e30f, -1e30f);
        [unroll]
        for (uint c = 0u; c < 4u; c++)
        {
            float2 uv = float2((c & 1u) != 0u ? uv1.x : uv0.x, (c & 2u) != 0u ? uv1.y : uv0.y);
            float3 rayDir = FroxelViewRay(invViewProj, cameraPosition.xyz, uv);
            float3 nearP = ClusterWorldPosition(rayDir, depth0);
            float3 farP  = ClusterWorldPosition(rayDir, depth1);
            boxMin = min(boxMin, min(nearP, farP));
            boxMax = max(boxMax, max(nearP, farP));
        }
        gSliceMin[z] = boxMin;
        gSliceMax[z] = boxMax;
    }
    GroupMemoryBarrierWithGroupSync();

    uint limit = gSliceLimit;
    uint occupied = gSliceMask;
    for (uint li = groupIndex; li < numLights && limit != 0u; li += CLUSTER_THREADS)
    {
        LightGPU light = sLights[li];
        float radius = max(light.positionRadius.w, 0.001f);
        float3 center = light.positionRadius.xyz;
        float lightDepth = dot(center - cameraPosition.xyz, cameraForward.xyz);
        if (lightDepth + radius < 0.0f)
            continue;
        uint zBegin = ClusterSliceOfDepth(lightDepth - radius);
        uint zEnd = min(ClusterSliceOfDepth(lightDepth + radius) + 1u, limit);
        bool reachesGeometry = false;
        for (uint z = zBegin; z < zEnd; z++)
        {
            float3 closest = clamp(center, gSliceMin[z], gSliceMax[z]);
            float3 delta = closest - center;
            if (dot(delta, delta) >= radius * radius)
                continue;
            uint slot;
            InterlockedAdd(gCount[z], 1u, slot);
            if (slot < MAX_LIGHTS_PER_CLUSTER)
                gList[z * MAX_LIGHTS_PER_CLUSTER + slot] = li;
            reachesGeometry = reachesGeometry || ((occupied >> z) & 1u) != 0u;
        }
        if (reachesGeometry)
            sLightVisibility[li] = 1u;
    }
    GroupMemoryBarrierWithGroupSync();

    for (uint e = groupIndex; e < LIGHT_CLUSTER_Z * MAX_LIGHTS_PER_CLUSTER; e += CLUSTER_THREADS)
    {
        uint z = e / MAX_LIGHTS_PER_CLUSTER;
        uint k = e - z * MAX_LIGHTS_PER_CLUSTER;
        uint cluster = (z * LIGHT_CLUSTER_Y + groupId.y) * LIGHT_CLUSTER_X + groupId.x;
        uint count = min(gCount[z], MAX_LIGHTS_PER_CLUSTER);
        if (z >= limit) count = 0u;
        if (k == 0u)
            sLightGrid[cluster] = uint2(cluster * MAX_LIGHTS_PER_CLUSTER, count);
        if (k < count)
            sLightIndex[cluster * MAX_LIGHTS_PER_CLUSTER + k] = gList[e];
    }
}
