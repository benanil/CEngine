#include "../../Include/RenderLimits.h"
#include "../Bitpack.hlsl"
#include "../Math.hlsl"
#include "../CommonStructs.hlsl"
#include "../LOD.hlsl"

#define SMALL_OBJECT_CULL_ENABLED   1

#define LOD_MODE_PROJECTION 0
#define LOD_MODE_DISTANCE   1

#ifndef LOD_SELECT_MODE
    #define LOD_SELECT_MODE LOD_MODE_DISTANCE // LOD selection: distance-to-cullSphere (cheap, no ProjectAABB) vs projected screen size
#endif

#define LOD_NEAR_DISTANCE 5.0f // objects closer than this to cullSphere always LOD0

#define SMALL_CULL_PIXEL_DIAMETER   1.0f
#define SMALL_CULL_DEPTH_THRESHOLD  0.02f // reversed-Z: far ~= 0

#define HIZ_RECT_PADDING_PIXELS     1.0f

#define SHADOW_SWEEP_MIN_HALF_HEIGHT 1.5f  // meters, lower casters keep the short margin only
#define SHADOW_SWEEP_MAX_LENGTH      60.0f // meters of shadow followed toward the view

#define CULL_DRAW_FLAG_ENABLE_HIZ          (1u << 0u)
#define CULL_DRAW_FLAG_VISIBILITY_OUTPUT   (1u << 1u)
#define CULL_DRAW_FLAG_RESET_VISIBILITY    (1u << 2u)
#define CULL_DRAW_FLAG_CULL_SPHERE         (1u << 3u)
#define CULL_DRAW_FLAG_SHADOW              (1u << 4u)
#define CULL_DRAW_FLAG_TRANSPARENT         (1u << 5u)
#define CULL_DRAW_FLAG_OCCLUDED_OUTPUT     (1u << 7u) // early pass: list the Hi-Z rejected entities, reset lateDrawArgs

// modeAndFlags & 0xF
#define CULL_MODE_RESET 0u
#define CULL_MODE_CULL  1u
#define CULL_MODE_LATE  2u // two phase occlusion: re-test occludedList against this frame's Hi-Z

// occludedList layout: [0..2] indirect dispatch args of the late pass, [3] list length, [4..] dense entity indices
#define OCCLUDED_HEADER 4u

Texture2D<float>                 hiZTexture            : register(t0);
StructuredBuffer<Entity>         entities              : register(t1);
StructuredBuffer<PrimitiveGroup> primitiveGroups       : register(t2);
StructuredBuffer<PrimitiveGroupLOD> primitiveGroupLODs : register(t3); 

// 3 read only + 5 read write storage buffers: WebGPU guarantees 8 per stage (CULL_DEBUG_AABBS adds 2)
RWStructuredBuffer<uint>                drawSparseIndices : register(u0, space1);
RWStructuredBuffer<IndexedDrawCommand>  drawArgs          : register(u1, space1);
RWStructuredBuffer<uint>                visibleCount      : register(u2, space1); // one value not an array
// two dispatch args
// numVisible / 32 = dispatchArgs[0].groupCountX = dispatchArgs[1].groupCountY
// maxVertexOfAnyMesh / 32 = dispatchArgs[1].groupCountZ 
RWStructuredBuffer<IndirectDispatchCommand> dispatchArgs     : register(u3, space1); 
// two phase occlusion (see Rendering.c): the early cull appends Hi-Z rejected entities here, the late cull re-tests
// them against the Hi-Z built from this frame's early prepass and draws the ones that became visible.
// the late draw args start as a copy of the early ones after the reset (RenderingCompute.c copies them)
RWStructuredBuffer<uint>                    occludedList     : register(u4, space1); // see OCCLUDED_HEADER
#if CULL_DEBUG_AABBS
RWStructuredBuffer<LineVertex>          lineVertices      : register(u5, space1);
RWStructuredBuffer<IndirectDrawCommand> lineDrawCommand   : register(u6, space1);
#endif

cbuffer params : register(b0, space2)
{
    float4   frustumPlanes[6];
    float4   cameraPlanes[6]; // only for shadow cull passes
    float4x4 viewProjection;
    float4 cullSphere;
    uint   maxEntityID;
    uint   numPrimitiveGroups; // 16bit
    uint   modeAndFlags; // mode 0 reset, mode 1 cull | (CullDrawFlags_ << 8) 8bit
    uint2  hiZSize; // 16bit
    uint   hiZMipCount; // 8bit
    float  hiZDepthBias;
    uint   sparseIndexLODStride;
    float  lodDistanceModifier;
    uint   instanceMultiplier; // 8bit
    uint2 padding;
    float4 sunDirection; // only for shadow cull passes, toward the sun
};

uint WangHash(uint x) {
    x ^= x >> 16u; x *= 0x7feb352du;
    x ^= x >> 15u; x *= 0x846ca68bu;
    return x ^ (x >> 16u);
}

#if CULL_DEBUG_AABBS
void AddLine(float3 a, float3 b, uint idx, uint color)
{
    lineVertices[idx].x = a.x;
    lineVertices[idx].y = a.y;
    lineVertices[idx].z = a.z;
    lineVertices[idx].color = color;

    lineVertices[idx + 1].x = b.x;
    lineVertices[idx + 1].y = b.y;
    lineVertices[idx + 1].z = b.z;
    lineVertices[idx + 1].color = color;
}

void AddAABBLineColored(float3 worldMin, float3 worldMax, uint color)
{
    uint start;
    InterlockedAdd(lineDrawCommand[1].numVertices, 24, start);

    if (start + 24 > MAX_LINE_COUNT)
    {
        lineDrawCommand[1].numVertices = MAX_LINE_COUNT;
        return;
    }

    float3 p000 = float3(worldMin.x, worldMin.y, worldMin.z);
    float3 p100 = float3(worldMax.x, worldMin.y, worldMin.z);
    float3 p010 = float3(worldMin.x, worldMax.y, worldMin.z);
    float3 p110 = float3(worldMax.x, worldMax.y, worldMin.z);

    float3 p001 = float3(worldMin.x, worldMin.y, worldMax.z);
    float3 p101 = float3(worldMax.x, worldMin.y, worldMax.z);
    float3 p011 = float3(worldMin.x, worldMax.y, worldMax.z);
    float3 p111 = float3(worldMax.x, worldMax.y, worldMax.z);

    AddLine(p000, p100, start + 0,  color);
    AddLine(p100, p110, start + 2,  color);
    AddLine(p110, p010, start + 4,  color);
    AddLine(p010, p000, start + 6,  color);

    AddLine(p001, p101, start + 8,  color);
    AddLine(p101, p111, start + 10, color);
    AddLine(p111, p011, start + 12, color);
    AddLine(p011, p001, start + 14, color);

    AddLine(p000, p001, start + 16, color);
    AddLine(p100, p101, start + 18, color);
    AddLine(p110, p111, start + 20, color);
    AddLine(p010, p011, start + 22, color);
}

void AddAABBLine(float3 worldMin, float3 worldMax)
{
    uint3 d = uint3(worldMin * 100.0f);
    AddAABBLineColored(worldMin, worldMax, WangHash(d.x + d.y + d.z));
}
#endif // CULL_DEBUG_AABBS

bool AABBVisible(float3 center, float3 extent, uint flags, in float4 planes[6])
{
    if ((flags & CULL_DRAW_FLAG_CULL_SPHERE) != 0u)
    {
        float3 closest = clamp(cullSphere.xyz, center - extent, center + extent);
        float3 delta = cullSphere.xyz - closest;
        return dot(delta, delta) <= cullSphere.w * cullSphere.w;
    }

    [unroll]
    for (uint i = 0; i < 6; i++)
    {
        float4 plane = planes[i];
        float d = dot(plane.xyz, center) + plane.w;
        float r = dot(abs(plane.xyz), extent);
        if (d + r < -0.001f)
            return false;
    }
    return true;
}

// negative means out of frustum. p and p + sweep are the caster and the far end of its shadow,
// a plane only rejects when both are behind it
float SweptClosestPlaneDistance(float3 p, float3 sweep, float4 planes[6])
{
    float dst = 9999.0f;
    [unroll]
    for (uint i = 0; i < 6; i++)
        dst = min(dst, dot(planes[i].xyz, p) + planes[i].w + max(dot(planes[i].xyz, sweep), 0.0f));
    return dst;
}

#ifdef IS_WEB
// tint (Dawn v20261210) asserts when a plane array of this cbuffer (which also holds the row major
// viewProjection) reaches a function as an array, or is copied whole. These index the cbuffer directly.
bool AABBVisibleFrustum(float3 center, float3 extent, uint flags)
{
    if ((flags & CULL_DRAW_FLAG_CULL_SPHERE) != 0u)
    {
        float3 closest = clamp(cullSphere.xyz, center - extent, center + extent);
        float3 delta = cullSphere.xyz - closest;
        return dot(delta, delta) <= cullSphere.w * cullSphere.w;
    }

    [unroll]
    for (uint i = 0; i < 6; i++)
    {
        float4 plane = frustumPlanes[i];
        float d = dot(plane.xyz, center) + plane.w;
        float r = dot(abs(plane.xyz), extent);
        if (d + r < -0.001f)
            return false;
    }
    return true;
}

float CameraSweptPlaneDistance(float3 p, float3 sweep)
{
    float dst = 9999.0f;
    [unroll]
    for (uint i = 0; i < 6; i++)
        dst = min(dst, dot(cameraPlanes[i].xyz, p) + cameraPlanes[i].w + max(dot(cameraPlanes[i].xyz, sweep), 0.0f));
    return dst;
}
#endif

bool AABBTooSmallAndFar(in ProjectedAABB proj, uint flags)
{
    #if SMALL_OBJECT_CULL_ENABLED
    if ((flags & CULL_DRAW_FLAG_ENABLE_HIZ) == 0u)
        return false;

    if (proj.anyFront == 0u || proj.anyBehind != 0u)
        return false;

    return proj.screenDiameterPixels < SMALL_CULL_PIXEL_DIAMETER &&
           proj.nearestDepth <= SMALL_CULL_DEPTH_THRESHOLD;
    #else
    return false;
    #endif
}

bool AABBOccludedHiZ(in ProjectedAABB proj, uint flags)
{
    if ((flags & CULL_DRAW_FLAG_ENABLE_HIZ) == 0u || hiZMipCount == 0u || hiZSize.x == 0u || hiZSize.y == 0u)
        return false;

    if (proj.anyFront == 0u || proj.anyBehind != 0u)
        return false;

    if (ProjectedRectOutside(proj))
        return false;

    if (proj.nearestDepth <= 0.0f) // reversed-Z: at/behind the far plane, nothing to occlude
        return false;

    float2 rectMin = proj.uvMin;
    float2 rectMax = proj.uvMax;

    float2 rectPadding = HIZ_RECT_PADDING_PIXELS / float2(hiZSize);
    rectMin = saturate(rectMin - rectPadding);
    rectMax = saturate(rectMax + rectPadding);

    float2 extentPixels = max((rectMax - rectMin) * float2(hiZSize), 1.0f);

    float mip = clamp(
        ceil(log2(max(extentPixels.x, extentPixels.y))),
        0.0f,
        float(hiZMipCount - 1u));

    float lowerMip = max(mip - 1.0f, 0.0f);

    float2 lowerMipSize = max(floor(float2(hiZSize) / exp2(lowerMip)), 1.0f);
    float2 lowerDims = ceil(rectMax * lowerMipSize) - floor(rectMin * lowerMipSize);

    if (lowerDims.x <= 2.0f && lowerDims.y <= 2.0f)
        mip = lowerMip;

    int selectedMip = int(mip);

    uint2 mipSize = max(hiZSize >> uint(selectedMip), uint2(1u, 1u));
    float2 mipSizeF = float2(mipSize);

    uint2 p0 = uint2(max(floor(rectMin * mipSizeF - 0.001f), 0.0f));
    uint2 p1 = min(uint2(floor(rectMax * mipSizeF + 0.001f)), mipSize - 1u);

    uint2 sampleDims = p1 - p0 + 1u;

    // Avoid accidentally turning one huge object into a slow 64+ sample path.
    if (sampleDims.x > 8u || sampleDims.y > 8u)
        return false;

    // reversed-Z: the Hi-Z stores the farthest occluder as the minimum depth value
    float minOccluderDepth = 1.0f;

    for (uint sy = p0.y; sy <= p1.y; sy++)
    {
        for (uint sx = p0.x; sx <= p1.x; sx++)
        {
            minOccluderDepth = min(minOccluderDepth, hiZTexture.Load(int3(sx, sy, selectedMip)));
        }
    }

    // occluded when the object's nearest point is still behind (smaller depth than) the
    // farthest occluder; the bias keeps it conservative (under-cull) like the original test
    return proj.nearestDepth + hiZDepthBias < minOccluderDepth;
}

uint SelectLOD(in ProjectedAABB proj, float indexCountModifier)
{
    if (proj.anyFront == 0u)
        return 0u;

    // >1 keeps high detail longer for cheap (low-poly) meshes, <1 swaps sooner for dense ones.
    // Hits exactly lodDistanceModifier at mid density and 0.25x at max density.
    float polyScale = 1.0 + (0.5 - indexCountModifier) * 1.5; // [0..1] -> [1.75..0.25]
    float lodModifier = lodDistanceModifier * polyScale;
    return SelectLODFromScreenDiameter(proj.screenDiameterPixels * lodModifier, MESH_LOD_COUNT);
}

// cheap alternative to SelectLOD: no ProjectAABB, just distance to cullSphere. Objects that has
// more index will swap lod earlier. Objects within LOD_NEAR_DISTANCE always stay LOD0.
uint SelectLODFromDistance(float3 worldCenter, float3 cameraPos, float indexCountModifier)
{
    float dist = distance(worldCenter, cameraPos) - LOD_NEAR_DISTANCE;
    int lodOffset = int(floor(dist * 0.2f * lodDistanceModifier * indexCountModifier));
    return (uint)clamp(lodOffset, 0, int(MESH_LOD_COUNT) - 1);
}

void Initialize(uint idx, uint flags)
{
    uint numDraws = numPrimitiveGroups * MESH_LOD_COUNT;

    if (idx < numDraws)
    {
        uint primitiveIdx = idx / MESH_LOD_COUNT;
        uint lod = idx - primitiveIdx * MESH_LOD_COUNT;

        PrimitiveGroup group = primitiveGroups[primitiveIdx];
        PrimitiveGroupLOD lodGroup = primitiveGroupLODs[primitiveIdx];
        drawArgs[idx].numIndices    = lodGroup.lodNumIndices[lod];
        drawArgs[idx].numInstances  = 0;
        drawArgs[idx].firstIndex    = lodGroup.lodIndexOffset[lod];
        drawArgs[idx].vertexOffset  = 0;
        // No DrawIndex (WebGPU has none and SDL loops its multi draw indirect), so the vertex shaders get their
        // draw from firstInstance instead: SV_InstanceID = firstInstance + local instance on Vulkan (InstanceIndex,
        // drawIndirectFirstInstance), Metal and WebGPU (indirect-first-instance). firstInstance is the draw's first sparse index slot, scaled by the
        // instance multiplier (6 for point shadow faces), so in the vertex shader:
        //   slot     = SV_InstanceID / instanceMultiplier  (face = SV_InstanceID % instanceMultiplier)
        //   denseIdx = drawSparseIndices[slot], primitive = EntityGetPrimitiveID(entities[denseIdx]), lod = slot / stride
        // This needs the reset (mode 0) dispatch to carry the same sparseIndexLODStride and instanceMultiplier as the
        // cull dispatch, and stride must match the vertex shaders (MAX_ENTITY, MAX_ANIM_INSTANCES for skinned).
        // No per instance vertex buffer may be bound for these draws, firstInstance would offset it.
        // Terrain chunk draws (args written on the CPU) use the same idea: 1 instance, firstInstance = draw index.
        drawArgs[idx].firstInstance = (lod * sparseIndexLODStride + PrimitiveGroup_EntityOffset(group)) * max(instanceMultiplier, 1u);
    }
    const uint visibilityOutReset = CULL_DRAW_FLAG_VISIBILITY_OUTPUT | CULL_DRAW_FLAG_RESET_VISIBILITY;
    if (idx == 0)
    {
#if CULL_DEBUG_AABBS
        lineDrawCommand[1].numVertices   = 0;
        lineDrawCommand[1].numInstances  = 1;
        lineDrawCommand[1].firstVertex   = 0;
        lineDrawCommand[1].firstInstance = 0;
#endif

        if ((flags & visibilityOutReset) == visibilityOutReset)
        {
            visibleCount[0] = 0;
            dispatchArgs[0].groupCountX = 0;
            dispatchArgs[0].groupCountY = 1;
            dispatchArgs[0].groupCountZ = 1;
        }

        if ((flags & CULL_DRAW_FLAG_OCCLUDED_OUTPUT) != 0u)
        {
            occludedList[0] = 0; // dispatch x
            occludedList[1] = 1;
            occludedList[2] = 1;
            occludedList[3] = 0; // count
        }
    }
}

void CullEntity(uint dense, uint flags, bool late)
{
    const bool onlyTransparent = (flags & CULL_DRAW_FLAG_TRANSPARENT) != 0;

    Entity entity = entities[dense];
    uint entityFlags = EntityGetFlags(entity);
    const bool entityTransparent = (entityFlags & EntityFlags_Transparent) != 0;
    
    uint primitiveIdx = EntityGetPrimitiveID(entity);
    if (!(onlyTransparent == entityTransparent) || 
         (entityFlags & (EntityFlags_NoMesh | EntityFlags_Hidden)) != 0u || 
        primitiveIdx == 0x0000ffffu || primitiveIdx == 0)
        return;

    PrimitiveGroup group = primitiveGroups[primitiveIdx];
    PrimitiveGroupLOD lodGroup = primitiveGroupLODs[primitiveIdx];

    float3 worldCenter;
    float3 worldExtent;
    float3 worldMin;
    float3 worldMax;
    BuildWorldAABB(entity, group, worldCenter, worldExtent, worldMin, worldMax);

#ifdef IS_WEB
    bool frustumVisible = AABBVisibleFrustum(worldCenter, worldExtent, flags);
#else
    bool frustumVisible = AABBVisible(worldCenter, worldExtent, flags, frustumPlanes);
#endif
    bool needProjection = frustumVisible && ((flags & CULL_DRAW_FLAG_ENABLE_HIZ) != 0u ||
                                                       SMALL_OBJECT_CULL_ENABLED != 0);
    ProjectedAABB proj;
    bool tooSmallFar = false;
    bool hiZOccluded = false;

    if (needProjection)
    {
        needProjection = false;
        ProjectAABB(proj, worldMin, worldMax, viewProjection, hiZSize);
        tooSmallFar = AABBTooSmallAndFar(proj, flags);
        if (!tooSmallFar)
            hiZOccluded = AABBOccludedHiZ(proj, flags);
    }

    bool visible = frustumVisible && !tooSmallFar && !hiZOccluded;
    const uint isShadow = (flags & CULL_DRAW_FLAG_SHADOW) != 0;
    if (isShadow && frustumVisible)
    {
        // the shadow reaches away from the sun, its length grows as the sun sinks. without this a caster
        // behind the camera loses the long shadow it throws into view at sunset
        // bounded, and only for tall casters: every extra caster is drawn into the shadow maps again
        float shadowLength = worldExtent.y > SHADOW_SWEEP_MIN_HALF_HEIGHT
                           ? min(2.0f * worldExtent.y / max(sunDirection.y, 0.1f), SHADOW_SWEEP_MAX_LENGTH) : 0.0f;
        float3 sweep = -sunDirection.xyz * shadowLength;
#ifdef IS_WEB
        float playerVisibleDist = CameraSweptPlaneDistance(worldCenter, sweep);
#else
        float playerVisibleDist = SweptClosestPlaneDistance(worldCenter, sweep, cameraPlanes);
#endif
        float shadowDistance = max(15.0f, length(worldExtent) * 4.0f);
        // we are expanding player frustum and testing
        visible &= playerVisibleDist + shadowDistance > 0.0f;
    }

#if CULL_DEBUG_AABBS
    if (!frustumVisible) AddAABBLineColored(worldMin, worldMax, 0xFF0000FFu);
    else if (tooSmallFar) AddAABBLineColored(worldMin, worldMax, 0x00FFFFFFu);
    else if (hiZOccluded) AddAABBLineColored(worldMin, worldMax, 0xFFFF00FFu);
    else if (isShadow && frustumVisible && !visible) AddAABBLineColored(worldMin, worldMax, 0x8000FFFFu); // culled by shadow player-distance rule
#endif
    // early pass: the frustum keeps it and only last frame's Hi-Z hides it, so it may have been disoccluded
    if (!late && hiZOccluded && (flags & CULL_DRAW_FLAG_OCCLUDED_OUTPUT) != 0u)
    {
        uint occludedSlot;
        InterlockedAdd(occludedList[3], 1u, occludedSlot);
        occludedList[OCCLUDED_HEADER + occludedSlot] = dense;
        InterlockedMax(occludedList[0], (occludedSlot + 64u) / 64u);
    }

    if (!visible)
        return;

    uint lod = 0u;
    // objects that has more index will swap lod earlier
    float indexCountModifier = saturate(float(lodGroup.lodNumIndices[0]) / 100000.0);
    // multi part meshes (trees) share a reference index count so their parts switch together
    uint lodReference = (lodGroup.lodNumIndices.w & 0x7FFFu) * 16u;
    if (lodReference != 0u) indexCountModifier = saturate(float(lodReference) / 100000.0);
#if LOD_SELECT_MODE == LOD_MODE_DISTANCE
    lod = SelectLODFromDistance(worldCenter, cullSphere.xyz, indexCountModifier);
#else
    if ((flags & (CULL_DRAW_FLAG_SHADOW | CULL_DRAW_FLAG_CULL_SPHERE)) != 0u)
    {
        lod = SelectLODFromDistance(worldCenter, cullSphere.xyz, indexCountModifier);
    }
    else
    {
        if (needProjection)
            ProjectAABB(proj, worldMin, worldMax, viewProjection, hiZSize);
        lod = SelectLOD(proj, indexCountModifier);
    }
#endif
    // their last lod is an alpha tested impostor, shadow passes would draw it as solid quads
    if (isShadow != 0u && lodReference != 0u) lod = min(lod, MESH_LOD_COUNT - 2u);

    uint drawIdx = primitiveIdx * MESH_LOD_COUNT + lod;
    uint visibleInstanceCount = max(instanceMultiplier, 1u);
    uint localVisibleInstance;
    InterlockedAdd(drawArgs[drawIdx].numInstances, visibleInstanceCount, localVisibleInstance);
    uint localVisibleIdx = localVisibleInstance / visibleInstanceCount;

    drawSparseIndices[lod * sparseIndexLODStride + PrimitiveGroup_EntityOffset(group) + localVisibleIdx] = dense;

    if ((flags & CULL_DRAW_FLAG_VISIBILITY_OUTPUT) != 0u)
    {
        uint visibleSlot;
        InterlockedAdd(visibleCount[0], 1, visibleSlot);
        InterlockedMax(dispatchArgs[0].groupCountX, (visibleSlot + 32u) / 32u);
    }
}

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint idx = tid.x;
    uint flags = modeAndFlags >> 8;
    uint mode = modeAndFlags & 0xFu;

    if (mode == CULL_MODE_RESET)
    {
        Initialize(idx, flags);
        return;
    }

    if (mode == CULL_MODE_LATE)
    {
        if (idx >= occludedList[3])
            return;
        CullEntity(occludedList[OCCLUDED_HEADER + idx], flags, true);
        return;
    }

    if (idx >= maxEntityID)
        return;
    CullEntity(idx, flags, false);
}
