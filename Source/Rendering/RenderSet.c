
#include "Include/RenderSet.h"
#include "Include/Graphics.h"
#include "Include/Memory.h"
#include "Include/Algorithm.h"
#include "Include/Random.h"
#include "Include/Platform.h"
#include "Include/Bitset.h"
#include "Math/Half.h"
#include "Math/Matrix.h"
#include "Math/Bitpack.h"
#include <box3d/types.h> // b3ShapeType


extern void PhysicsCreateEntityBody(struct Scene_* scene, const Entity* entity, void* data, b3ShapeType shapeType);
extern void Physics_DestroyEntityBody(struct Scene_* scene, const Entity* entity);

void RenderSet_InitSet(RenderSet* set, u32 maxEntities, u32 maxGroups, u32 maxBundles, bool skinned)
{
    MemsetZero(set, sizeof(*set));
    set->maxEntities = maxEntities;
    set->maxGroups   = maxGroups;
    set->maxBundles  = maxBundles;
    set->skinned     = skinned ? 1u : 0u;
    set->numGroups   = 1; // nomesh 
    set->firstHole   = UINT32_MAX;
    set->lodDistanceScale = 1.0f;

    set->entities         = AllocAligned(sizeof(Entity) * maxEntities, sizeof(v128f));
    set->sparseData       = CAllocTLSFArray(SparseData, maxEntities);
    set->subNodes         = CAllocTLSFArray(u16, maxEntities);
    set->sparseBundle     = CAllocTLSFArray(u16, maxEntities);
    set->primitiveGroups  = CAllocTLSFArray(PrimitiveGroup, maxGroups);
    set->bundlePrimRange  = CAllocTLSFArray(Range, maxBundles);
    set->sparseSlots      = CAllocTLSFArray(u64, (maxEntities + 63u) >> 6);
    set->bundles          = CAllocTLSFArray(const SceneBundle*, maxBundles);
    set->bundleSlots      = CAllocTLSFArray(u64, (maxBundles + 63u) >> 6);
    
    for (u32 i = 0; i < maxEntities; i++)
    {
        set->sparseData[i].id = INVALID_ENTITY;
        set->sparseBundle[i] = 0xFFFFu;
    }
}

void RenderSet_Destroy(RenderSet* set)
{
    FreeAligned(set->entities);
    DeAllocTLSF(set->sparseData); 
    DeAllocTLSF(set->sparseSlots);
    DeAllocTLSF(set->subNodes);
    DeAllocTLSF(set->sparseBundle);
    DeAllocTLSF(set->primitiveGroups);
    DeAllocTLSF(set->bundlePrimRange);
    DeAllocTLSF(set->bundles);
    DeAllocTLSF(set->bundleSlots);
    MemsetZero(set, sizeof(RenderSet));
}

void RenderSet_SetHookScene(RenderSet* set, struct Scene_* scene)
{
    set->hookScene = scene;
}

v128f RenderSet_GroupLocalSize(const PrimitiveGroup* group) {
    return VecFabs(VecSub(group->aabbMin, group->aabbMax));
}

v128f RenderSet_GroupLocalCenter(const PrimitiveGroup* group) {
    return VecMulf(VecAdd(group->aabbMin, group->aabbMax), 0.5f);
}

v128f RenderSet_EntityBoundsCenter(const PrimitiveGroup* group, const Entity* entity, v128f rotation, v128f worldScale)
{
    return VecAdd(QMulVec3V(VecMul(RenderSet_GroupLocalCenter(group), worldScale), rotation), entity->position);
}

u32 RenderSet_CountTriangles(const RenderSet* set)
{
    u64 triangles = 0u;
    for (u32 i = 0u; i < set->numGroups; i++)
    {
        const PrimitiveGroup* group = &set->primitiveGroups[i];
        triangles += (u64)(group->lodNumIndices[0] / 3u) * group->numEntities;
    }
    return (u32)Minu64(triangles, 0xFFFFFFFFull);
}

// moves the hint forward past full words, frees lower it again
static s32 SparseFirstEmpty(RenderSet* set)
{
    u32 word = set->sparseHint >> 6;
    s32 rel = BitsetFindFirstEmpty(set->sparseSlots + word, (s32)(set->maxEntities - (word << 6)));
    if (rel < 0) return -1;
    set->sparseHint = (word << 6) + (u32)rel;
    return (s32)set->sparseHint;
}

u32 RenderSet_AllocateSparseID(RenderSet* set)
{
    s32 sparseIdx = SparseFirstEmpty(set);
    if (sparseIdx < 0) {
        AX_WARN("maximum sparse id reached: %d", set->maxEntities);
        return INVALID_ENTITY;
    }

    BitsetSet(set->sparseSlots, sparseIdx);
    return (u32)sparseIdx;
}

u32 RenderSet_AllocateSparseIDRange(RenderSet* set, int count)
{
    if (count <= 0 || (u32)count + set->numEntities > set->maxEntities) return INVALID_ENTITY;

    s32 first = SparseFirstEmpty(set);
    s32 sparseIdx = -1;
    if (first >= 0)
    {
        u32 base = (set->sparseHint >> 6) << 6;
        s32 rel = BitsetFindEmptyRange(set->sparseSlots + (base >> 6), set->maxEntities - base, (u32)count);
        if (rel >= 0) sparseIdx = (s32)base + rel;
    }
    if (sparseIdx < 0) {
        AX_WARN("RenderSet_AllocateSparseIDRange: maximum sparse id reached: %d", set->maxEntities);
        return INVALID_ENTITY;
    }

    BitsetSetRange(set->sparseSlots, sparseIdx, count, true);
    return (u32)sparseIdx;
}

u32 RenderSet_FindSubNodes(RenderSet* set, u32 count)
{
    if (count == 0u) return 0u;
    // the set fills from the bottom: a scan from zero made adding entities quadratic in their number
    while (set->subNodeHint < set->maxEntities && set->subNodes[set->subNodeHint]) set->subNodeHint++;
    u32 found = U16SetGetEmptyRange(set->subNodes + set->subNodeHint, set->maxEntities - set->subNodeHint, count);
    return found == UINT32_MAX ? UINT32_MAX : set->subNodeHint + found;
}

static void FreeSubNodes(RenderSet* set, u32 offset, u32 count)
{
    U16SetSetRange(set->subNodes, offset, count, 0); // zero is free
    set->subNodeHint = Minu32(set->subNodeHint, offset);
}

void RenderSet_FreeSparseIDRangePtr(RenderSet* set, SparseData* sparse, u32 count)
{
    u32 sparseIdx = (u32)(sparse - set->sparseData);
    if (sparseIdx + count > set->maxEntities) { AX_WARN("freeing sparse id range failed!"); return; }

    BitsetSetRange(set->sparseSlots, sparseIdx, count, false);
    if (sparseIdx < set->sparseHint) set->sparseHint = sparseIdx;
    for (u32 i = 0; i < count; i++)
    {
        SparseData* sd = &set->sparseData[sparseIdx + i];
        if (sd->subNodeCount) FreeSubNodes(set, sd->subNodeOffset, sd->subNodeCount);
        sd->subNodeOffset = 0;
        sd->subNodeCount  = 0;
        sd->parent        = 0;
        sd->hasPrim       = 0;
        sd->id            = INVALID_ENTITY;
        sd->gen++;
        set->sparseBundle[sparseIdx + i] = 0xFFFFu;
    }
}

void RenderSet_FreeSparseIDPtr(RenderSet* set, SparseData* sparseData)
{
    RenderSet_FreeSparseIDRangePtr(set, sparseData, 1);
}

static s32 GetNumPrimitivesOfSceneBundle(const SceneBundle* sceneBundle)
{
    s32 res = 0;
    for (s32 m = 0; m < sceneBundle->numMeshes; m++)
        res += sceneBundle->meshes[m].numPrimitives;
    return res;
}

u32 RenderSet_AddSceneBundle(RenderSet* set, const SceneBundle* sceneBundle, u32 materialOffset)
{
    u32 numNewGroups = GetNumPrimitivesOfSceneBundle(sceneBundle);
    if (set->numGroups + numNewGroups > set->maxGroups) {
        AX_WARN("maximum primitive group count reached: %d + %d > %d", set->numGroups, numNewGroups, set->maxGroups);
        return INVALID_BUNDLE;
    }

    // bundle slots are stable handles, the lowest free slot is reused so removing a bundle
    // never shifts the indices of the others. numBundles tracks the highest used slot + 1.
    s32 slot = BitsetFindFirstEmpty(set->bundleSlots, (s32)set->maxBundles);
    if (slot < 0) {
        AX_WARN("maximum render bundle count reached: %d", set->maxBundles);
        return INVALID_BUNDLE;
    }

    u32 bundleIdx = (u32)slot;
    BitsetSet(set->bundleSlots, slot);
    if (bundleIdx + 1u > set->numBundles) set->numBundles = bundleIdx + 1u;
    set->bundles[bundleIdx] = sceneBundle;
    u32 primitiveStart = set->numGroups;

    s32 totalPrimitives = 0;
    for (u32 m = 0; m < (u32)sceneBundle->numMeshes; m++)
    {
        const AMesh* mesh = sceneBundle->meshes + m;
        for (u32 p = 0; p < (u32)mesh->numPrimitives; p++)
        {
            const APrimitive* primitive = mesh->primitives + p;
            PrimitiveGroup* group = set->primitiveGroups + primitiveStart + totalPrimitives + (s32)p;
            group->numEntities    = 0;
            group->meshIndex      = (u16)m;
            group->primitiveIndex = (u16)p;
            // a primitive without a material has (u16)-1, it takes the first one of the bundle
            u32 material = primitive->material < sceneBundle->numMaterials ? primitive->material : 0u;
            group->materialIndex  = (u16)Minu32(materialOffset + material, MAX_GPU_MATERIALS - 1u);
            group->bundleIdx      = (u16)INVALID_BUNDLE; // owner-assigned bundle handle, stamped by the caller
            // lod reference index count / 16, see CullDrawArgsCompute
            group->lodRefFlags        = (primitive->attributes & AAttribType_AUTHORED_LODS) ? (u16)primitive->lodPadding : 0u;
            group->entityOffset   = set->numEntities;

            v128f aabbMin = VecLoad(primitive->min);
            v128f aabbMax = VecLoad(primitive->max);
            PrimitiveGroup_SetAABB(group, aabbMin, aabbMax);
            
            for (u32 lod = 0; lod < MESH_LOD_COUNT; lod++)
            {
                group->lodIndexOffset[lod]  = (u32)primitive->lodIndexOffset[lod];
                group->lodNumIndices[lod]   = (u32)primitive->lodNumIndices[lod];
                group->lodVertexOffset[lod] = (u32)primitive->lodVertexOffset[lod];
                group->lodNumVertices[lod]  = (u32)primitive->lodNumVertices[lod];
            }
        }
        totalPrimitives += mesh->numPrimitives;
    }
    set->numGroups += totalPrimitives;
    set->bundlePrimRange[bundleIdx].start = primitiveStart;
    set->bundlePrimRange[bundleIdx].count = set->numGroups - primitiveStart;
    return bundleIdx;
}

static u32 FindPrimitiveGroup(RenderSet* set, Range range, u32 meshIndex, u32 primitiveIndex)
{
    for (u32 i = range.start; i < range.start + range.count; i++)
    {
        const PrimitiveGroup* group = set->primitiveGroups + i;
        if (group->meshIndex == meshIndex && group->primitiveIndex == primitiveIndex)
            return i;
    }
    AX_WARN("primitive group couldnt found: %d", primitiveIndex);
    return INVALID_GROUP;
}

// opens `shift` free slots in front of the group by moving the group up. only min(shift, count)
// entities are copied, the group head goes to the slots behind its old tail, so entity order inside
// the group changes. groups after it must already be moved (call from the last group backwards)
static void ShiftGroupUp(RenderSet* set, u32 groupIdx, u32 shift)
{
    PrimitiveGroup* group = &set->primitiveGroups[groupIdx];
    const u32 start = group->entityOffset;
    const u32 count = group->numEntities;
    const u32 moveCount = Minu32(shift, count);
    group->entityOffset = start + shift;
    if (moveCount == 0u) return;

    const u32 dst = start + shift + count - moveCount;
    MemCopy(set->entities + dst, set->entities + start, (size_t)moveCount * sizeof(Entity));
    for (u32 k = 0; k < moveCount; k++)
    {
        u32 sparseIdx = EntityGetSparseID(&set->entities[dst + k]);
        if (sparseIdx < set->maxEntities && set->sparseData[sparseIdx].id == start + k)
            set->sparseData[sparseIdx].id = dst + k;
    }
}

// skinned sets have no static colliders, the physics body slots are indexed by the surface set's sparse ids
static void CreateEntityBodies(RenderSet* set, u32 sparseStart, u32 count)
{
    if (set->skinned) return;
    for (u32 i = 0; i < count; i++)
    {
        u32 dense = set->sparseData[sparseStart + i].id;
        if (dense == INVALID_ENTITY) continue;
        const Entity* entity = &set->entities[dense];
        if (EntityGetFlags(entity) & EntityFlags_NoMesh) continue;
        PhysicsCreateEntityBody(set->hookScene, entity, NULL, b3_meshShape);
    }
}

static bool ANodeIsMesh(const ANode* node, bool skinned)
{
    return !(node->type != 0 || node->index < 0 || (skinned && node->skin < 0));
}

static bool PrimitiveIsTransparent(const SceneBundle* bundle, const APrimitive* primitive)
{
    AMaterialAlphaMode alphaMode = AMaterialAlphaMode_Opaque;
    if (primitive->material < (u32)bundle->numMaterials)
        alphaMode = bundle->materials[primitive->material].alphaMode;
    return alphaMode == AMaterialAlphaMode_Blend && bundle->numSkins == 0;
}

// totalEntityAdded = SumU32(primitiveCounts, numPrimitives)
void BatchLeaveSpacePrimitives(RenderSet* set, u32 primitiveStart, u32 numPrimitives, u32* primitiveCounts, u32 totalEntityAdded)
{
    u32 insertedBefore = totalEntityAdded; 
    if (insertedBefore == 0) return;
    for (s32 g = (s32)set->numGroups - 1; g >= (s32)primitiveStart; g--)
    {
        insertedBefore -= primitiveCounts[g];
        ShiftGroupUp(set, (u32)g, insertedBefore);
    }

    set->numEntities += totalEntityAdded;
    set->layoutDirty = 1;
}

u32 CountNumEntities(const RenderSet* set, u32 bundleIdx, u32 numScenes, u32* primitiveCounts, bool wantSkinned)
{
    const SceneBundle* bundle = set->bundles[bundleIdx];
    const Range range = set->bundlePrimRange[bundleIdx];
    u32 meshNodeCount = 0, totalPrimAdded = 0;
    // count num nodesfor allocations
    for (u32 m = 0; m < (u32)bundle->numNodes; m++)
    {
        const ANode* node = bundle->nodes + m;
        if (!ANodeIsMesh(node, wantSkinned))
        {
            // make group0 for non meshes
            if (set->skinned) continue;
            if (primitiveCounts) primitiveCounts[0] += numScenes;
            totalPrimAdded += numScenes;
            continue;
        }

        const AMesh* mesh = bundle->meshes + node->index;
        meshNodeCount += numScenes;

        for (u32 p = 0; p < (u32)mesh->numPrimitives; p++)
        {
            if (primitiveCounts) primitiveCounts[range.start + (u32)mesh->primitiveOffset + p] += numScenes;
            totalPrimAdded += numScenes;
        }
    }

    (void)meshNodeCount;
    return totalPrimAdded;
}
// when an entity removed: 
// - look at the entity on the left:
//      left.hasPrim = hasPrim
// - unordered remove this index from its parent

u32 AddBundleAsScene(RenderSet* set, u32 bundleIdx, u32 sparseStart, const Entity* root, bool wantSkinned)
{
    const Range range = set->bundlePrimRange[bundleIdx];
    const SceneBundle* bundle = set->bundles[bundleIdx];
    const ANode* nodes = bundle->nodes;
    const int numNodes = bundle->numNodes;

    // zeroed: flags is never set below, was left as garbage
    Entity* nodeEntities = ArenaAllocGlobal(((u32)numNodes + 1u) * sizeof(Entity));
    u16* nodeSparseMapper = ArenaAllocGlobal(numNodes * sizeof(u16));
    MemsetZero(nodeEntities, ((u32)numNodes + 1u) * sizeof(Entity));
    MemsetZero(nodeSparseMapper, numNodes * sizeof(u16));
    
    nodeEntities++;
    // world: staging entities -1 is root
    nodeEntities[-1] = root[0];
    EntityFlags flags = EntityGetFlags(&root[0]);
    // transform entities. a parent can sit after its child (flatten emits the animation root first),
    // so a node walks up to its nearest finished ancestor and the chain is resolved from there
    u8* nodeDone = ArenaAllocGlobal((u32)numNodes);
    MemsetZero(nodeDone, (u32)numNodes);
    s32* pending = ArenaAllocGlobal((u32)numNodes * sizeof(s32));
    for (s32 n = 0; n < numNodes; n++)
    {
        s32 numPending = 0;
        for (s32 cur = n; cur >= 0 && cur < numNodes && !nodeDone[cur] && numPending < numNodes; cur = nodes[cur].parent)
            pending[numPending++] = cur;
        while (numPending > 0)
        {
            s32 idx = pending[--numPending];
            const ANode* node = nodes + idx;
            v128f localPos   = VecLoad(node->translation);
            v128f localRot   = VecNorm(VecLoad(node->rotation));
            v128f localScale = VecLoad(node->scale);
            const Entity* parent = nodeEntities + node->parent;
            Entity* added = nodeEntities + idx;
            v128f parentRot = EntityGetRotation(parent);
            v128f parentScale = EntityGetScaleV(parent);
            EntitySetPositionV(added, VecAdd(QMulVec3V(VecMul(localPos, parentScale), parentRot), parent->position));
            EntitySetRotation(added, VecNorm(QMul(localRot, parentRot)));
            EntitySetScaleV(added, VecMul(localScale, parentScale));
            EntitySetFlags(added, flags);
            nodeDone[idx] = 1;
        }
    }
    ArenaPopGlobal((u32)numNodes * sizeof(s32)); // pending
    ArenaPopGlobal((u32)numNodes);               // nodeDone

    u32 sparseCursor = 0;
    for (u32 n = 0; n < (u32)numNodes; n++)
    {
        const ANode* node = nodes + n;
        Entity* added = nodeEntities + n;
        u16 parent = Maxs32(node->parent, 0);
        nodeSparseMapper[n] = sparseCursor;
        if (!ANodeIsMesh(node, wantSkinned))
        {
            ASSERTR(set->primitiveGroups[0].numEntities < UINT16_MAX, continue);
            if (set->skinned) continue;
            u32 denseId = set->primitiveGroups[0].numEntities++;
            u32 sparseId = sparseStart + sparseCursor++;
            EntityAddFlags(added, EntityFlags_NoMesh);
            EntitySetPrimitiveID(added, 0);
            EntitySetSparseID(added, sparseId);
            set->entities[denseId] = *added;
            SparseData* sparseData = &set->sparseData[sparseId];
            sparseData->id = denseId;
            continue;
        }

        const AMesh* mesh = bundle->meshes + node->index;
        u32 firstGroupIdx = range.start + (u32)mesh->primitiveOffset;
        // every primitive gets its own sparse id, skinned or not: the id is also its animation instance (the bones are
        // read by it) and callers that spawn a skinned bundle step through numEntityAdded consecutive ids
        for (u32 p = 0; p < (u32)mesh->numPrimitives; p++)
        {
            const APrimitive* primitive = mesh->primitives + p;
        
            Entity prim = *added;
            EntitySetPrimitiveID(&prim, firstGroupIdx + p);
            u32 sparseId = sparseStart + sparseCursor++;
            EntitySetSparseID(&prim, sparseId);
            EntityAddFlags(&prim, PrimitiveIsTransparent(bundle, primitive) * EntityFlags_Transparent);
            PrimitiveGroup* group = &set->primitiveGroups[firstGroupIdx + p];
            u32 localIdx = (u32)group->numEntities;
            u32 denseIdx = group->entityOffset + localIdx;
            ASSERTR(localIdx < UINT16_MAX, continue);
            ASSERTR(denseIdx < MAX_ENTITY, continue);
            group->numEntities++;
            set->entities[denseIdx] = prim;

            SparseData* sparseData = &set->sparseData[sparseId];
            sparseData->id = denseIdx;
            sparseData->hasPrim = p < mesh->numPrimitives - 1;
        }
    }
    CreateEntityBodies(set, sparseStart, sparseCursor);

    u32 sparseCursor2 = 0;
    for (u32 n = 0; n < (u32)numNodes && !wantSkinned; n++)
    {
        const ANode* node = nodes + n;
        SparseData* sparseData = &set->sparseData[sparseStart + sparseCursor2];
        sparseData->subNodeCount  = node->numChildren; 
        sparseData->subNodeOffset = RenderSet_FindSubNodes(set, sparseData->subNodeCount);
        sparseData->parent = node->parent == -1 ? 0 : sparseCursor2 - nodeSparseMapper[node->parent];
        
        if (sparseData->subNodeCount != 0 && sparseData->subNodeOffset == UINT32_MAX)
        {
            AX_ERROR("subnode allocation failed!");
            sparseData->subNodeCount  = 0;
            sparseData->subNodeOffset = 0;
        }
        else for (s32 s = 0; s < sparseData->subNodeCount; s++)
        {
            set->subNodes[sparseData->subNodeOffset + s] = (u16)(nodeSparseMapper[node->children[s]] - sparseCursor2);
        }

        if (!ANodeIsMesh(node, wantSkinned))
            sparseCursor2++;
        else
            sparseCursor2 += bundle->meshes[node->index].numPrimitives;
    }

    nodeEntities--;
    ArenaPopGlobal(((u32)numNodes + 1u) * sizeof(Entity)); // nodeEntities
    ArenaPopGlobal(numNodes * sizeof(u16)); // nodesparseMapper
    return sparseCursor;
}

SparseData* RenderSet_AddScene(RenderSet* set, u32 bundleIdx, v128f position, v128f rotation, v128f scale, bool wantSkinned, EntityFlags flag)
{
    Entity e = { 0 };
    EntitySetPositionV(&e, position);
    EntitySetRotation(&e, rotation);
    EntitySetScaleV(&e, scale);
    EntitySetFlags(&e, flag);
    return RenderSet_AddSceneArray(set, bundleIdx, &e, 1, wantSkinned);
}

SparseData* RenderSet_AddSceneArray(RenderSet* set, u32 bundleIdx, const Entity* transforms, u32 numScenes, bool wantSkinned)
{
    if (bundleIdx >= set->numBundles || set->bundles[bundleIdx] == NULL) {
        AX_WARN("add scene bundle bounds check failed!");
        return NULL;
    }

    const Range primRange = set->bundlePrimRange[bundleIdx];
    if (set->bundles[bundleIdx]->numNodes <= 0 || primRange.count == 0u) {
        AX_WARN("no nodes in bundle to add!");
        return NULL;
    }

    u32 countsBytes = set->numGroups * sizeof(u32);
    u32* primitiveCounts = ArenaAllocGlobal(countsBytes);
    MemSet(primitiveCounts, 0, countsBytes);

    u32 sparseCount = CountNumEntities(set, bundleIdx, numScenes, primitiveCounts, wantSkinned);
    u32 denseCount = 0;
    for (u32 g = 0; g < set->numGroups; g++) denseCount += primitiveCounts[g];

    if (sparseCount == 0u || set->numEntities + denseCount > set->maxEntities)
    {
        AX_WARN("maximum entity reached: %d", set->maxEntities);
        ArenaPopGlobal(countsBytes);
        return NULL;
    }

    u32 sparseStart = RenderSet_AllocateSparseIDRange(set, (int)sparseCount);
    if (sparseStart == INVALID_ENTITY)
    {
        ArenaPopGlobal(countsBytes);
        return NULL;
    }

    BatchLeaveSpacePrimitives(set, 0u, set->numGroups, primitiveCounts, denseCount);

    u32 cursor = sparseStart;
    for (u32 i = 0; i < numScenes; i++)
        cursor += AddBundleAsScene(set, bundleIdx, cursor, transforms + i, wantSkinned);

    for (u32 i = 0; i < sparseCount; i++)
        set->sparseBundle[sparseStart + i] = (u16)bundleIdx;

    ArenaPopGlobal(countsBytes);
    return set->sparseData + sparseStart;
}

SparseData* RenderSet_AddEntity(RenderSet* set, u32 groupIdx, const Entity* data)
{
    const Entity entity = *data; // making space can move data when it is in the set
    const u32 sparseIdx = EntityGetSparseID(&entity);
    if (sparseIdx >= set->maxEntities) {
        AX_WARN("cannot add entity, invalid sparse id: %d", sparseIdx);
        return NULL;
    }
    if (groupIdx >= set->numGroups || set->numEntities >= set->maxEntities || set->primitiveGroups[groupIdx].numEntities >= UINT16_MAX) {
        AX_WARN("cannot add entity to group %d, entities: %d/%d", groupIdx, set->numEntities, set->maxEntities);
        RenderSet_FreeSparseID(set, sparseIdx);
        return NULL;
    }

    for (u32 g = set->numGroups - 1u; g > groupIdx; g--)
        ShiftGroupUp(set, g, 1u);

    PrimitiveGroup* group = &set->primitiveGroups[groupIdx];
    u32 dense = group->entityOffset + group->numEntities++;
    set->numEntities++;
    set->layoutDirty = 1;
    set->entities[dense] = entity;
    EntitySetPrimitiveID(&set->entities[dense], groupIdx);
    set->sparseData[sparseIdx].id = dense;
    CreateEntityBodies(set, sparseIdx, 1u);
    return &set->sparseData[sparseIdx];
}

SparseData* RenderSet_DuplicateEntity(RenderSet* set, const Entity* source, v128f position)
{
    u32 sparseIdx = RenderSet_AllocateSparseID(set);
    if (sparseIdx == INVALID_ENTITY) return NULL;

    Entity copy = *source;
    EntitySetPositionV(&copy, position);
    EntitySetSparseID(&copy, sparseIdx);
    set->sparseBundle[sparseIdx] = (u16)EntityGetBundleId(set, source);
    return RenderSet_AddEntity(set, EntityGetPrimitiveID(source), &copy);
}

static void ResetHoles(RenderSet* set)
{
    set->numHoles  = 0;
    set->firstHole = UINT32_MAX;
}

// dense entity is about to be marked removed
static void MarkHole(RenderSet* set, u32 dense)
{
    set->primitiveGroups[EntityGetPrimitiveID(&set->entities[dense])].lodRefFlags |= PRIMITIVE_GROUP_HOLE_BIT;
    set->numHoles++;
    set->firstHole = Minu32(set->firstHole, dense);
}

// moves as few entities as possible, entity order inside a group is not preserved.
// 1. a group with holes fills them with live entities taken from its own tail
// 2. free slots collect in front of the next group (gap), which closes it by moving
//    min(gap, count) entities from its tail as one block instead of shifting the whole group
// groups without the hole bit are only touched by step 2, the clean prefix before firstHole
// is never read
void RenderSet_CompactEntities(RenderSet* set)
{
    if (set->numHoles == 0) return;

    Entity* entities = set->entities;
    SparseData* sparseData = set->sparseData;
    u32 gap = 0;

    for (u32 groupIdx = 0; groupIdx < set->numGroups; groupIdx++)
    {
        PrimitiveGroup* group = &set->primitiveGroups[groupIdx];
        const u32 start = group->entityOffset;
        const u32 count = group->numEntities;
        u32 live = count;

        if (group->lodRefFlags & PRIMITIVE_GROUP_HOLE_BIT)
        {
            const u32 end = start + count;
            u32 i = Minu32(Maxu32(set->firstHole, start), end);
            u32 j = end;
            for (;;)
            {
                while (i < j && EntityGetSparseID(&entities[i]) != INVALID_ENTITY) i++;
                while (i < j && EntityGetSparseID(&entities[j - 1u]) == INVALID_ENTITY) j--;
                if (i >= j) break;
                entities[i] = entities[j - 1u];
                sparseData[EntityGetSparseID(&entities[i])].id = i;
                i++; j--;
            }
            live = i - start;
            group->lodRefFlags &= (u16)~PRIMITIVE_GROUP_HOLE_BIT;
        }

        const u32 newStart = start - gap;
        if (gap != 0u && live != 0u)
        {
            const u32 moveCount = Minu32(gap, live);
            const u32 src = start + live - moveCount;
            MemCopy(entities + newStart, entities + src, (size_t)moveCount * sizeof(Entity));
            for (u32 k = 0; k < moveCount; k++)
                sparseData[EntityGetSparseID(&entities[newStart + k])].id = newStart + k;
        }

        group->entityOffset = newStart;
        group->numEntities = (u16)live;
        gap += count - live;
    }
    set->numEntities -= gap;
    ResetHoles(set);
    set->layoutDirty = 1;
}

void SparseDataRemoveFromParent(RenderSet* set, SparseData* sparseData)
{
    if (!sparseData->parent) return;
    SparseData* parent = sparseData - sparseData->parent;
    bool found = false;
    u16* subNodes = set->subNodes + parent->subNodeOffset;
    for (s32 i = 0; i < parent->subNodeCount; i++)
    {
        SparseData* child = parent + subNodes[i];
        if (child == sparseData)
        {
            subNodes[i] = subNodes[parent->subNodeCount - 1];
            subNodes[--parent->subNodeCount] = 0;
            set->subNodeHint = Minu32(set->subNodeHint, parent->subNodeOffset + parent->subNodeCount);
            found = true;
            break;
        }
    }
    if (!found) AX_WARN("child couldn't found in parent");
    sparseData->parent = 0;
}

bool RenderSet_AttachChild(RenderSet* set, u32 parentSparse, u32 childSparse)
{
    if (childSparse <= parentSparse || childSparse - parentSparse > UINT16_MAX || childSparse >= set->maxEntities)
    {
        AX_WARN("cannot attach entity %u under %u", childSparse, parentSparse);
        return false;
    }
    SparseData* parent = &set->sparseData[parentSparse];
    u32 count = parent->subNodeCount;
    u32 offset = count < UINT16_MAX ? RenderSet_FindSubNodes(set, count + 1u) : UINT32_MAX;
    if (offset == UINT32_MAX)
    {
        AX_WARN("cannot attach entity, the child list is full");
        return false;
    }
    u16 child = (u16)(childSparse - parentSparse);
    if (count)
    {
        MemCopy(set->subNodes + offset, set->subNodes + parent->subNodeOffset, count * sizeof(u16));
        FreeSubNodes(set, parent->subNodeOffset, count);
    }
    set->subNodes[offset + count] = child;
    parent->subNodeOffset = offset;
    parent->subNodeCount = (u16)(count + 1u);
    set->sparseData[childSparse].parent = child;
    return true;
}

void RenderSet_RemoveEntityStaged(RenderSet* set, u32 sparseId)
{
    if (sparseId >= set->maxEntities) return;
    SparseData* sparseData = &set->sparseData[sparseId];
    if (sparseData->id == INVALID_ENTITY) return;
    Entity* entity = &set->entities[sparseData->id];
    Physics_DestroyEntityBody(set->hookScene, entity);
    MarkHole(set, sparseData->id);
    EntitySetSparseID(entity, INVALID_ENTITY);
    SparseDataRemoveFromParent(set, sparseData);
    RenderSet_FreeSparseIDPtr(set, sparseData);
}

void RenderSet_RemoveEntityRangeStaged(RenderSet* set, Range range)
{
    if (range.start + range.count > set->maxEntities) return;

    for (u32 i = 0; i < range.count; i++)
    {
        SparseData* sparseData = &set->sparseData[range.start + i];
        if (sparseData->id == INVALID_ENTITY) continue;
        Physics_DestroyEntityBody(set->hookScene, &set->entities[sparseData->id]);
    }

    for (u32 i = 0; i < range.count; i++)
    {
        SparseData* sparseData = &set->sparseData[range.start + i];
        if (sparseData->id == INVALID_ENTITY) continue;
        MarkHole(set, sparseData->id);
        EntitySetSparseID(&set->entities[sparseData->id], INVALID_ENTITY);
        SparseDataRemoveFromParent(set, sparseData);
    }
    RenderSet_FreeSparseIDRangePtr(set, set->sparseData + range.start, range.count);
}

static void ShiftEntitiesLeft(RenderSet* set, u32 firstRemoved, u32 count)
{
    if (count == 0) return;

    u32 oldNumEntities = set->numEntities;
    u32 endRemoved = firstRemoved + count;

    for (u32 i = firstRemoved; i < endRemoved && i < oldNumEntities; i++)
    {
        u32 sparseIdx = EntityGetSparseID(&set->entities[i]);
        if (sparseIdx >= set->maxEntities) continue;
        SparseData* sd = &set->sparseData[sparseIdx];
        if (sd->id < firstRemoved || sd->id >= endRemoved) continue;
        SparseDataRemoveFromParent(set, sd);
    }

    for (u32 i = firstRemoved; i < endRemoved && i < oldNumEntities; i++)
    {
        u32 sparseIdx = EntityGetSparseID(&set->entities[i]);
        if (sparseIdx >= set->maxEntities) continue;
        SparseData* sd = &set->sparseData[sparseIdx];
        if (sd->id < firstRemoved || sd->id >= endRemoved) continue;
        RenderSet_FreeSparseIDPtr(set, sd);
    }

    for (u32 i = endRemoved; i < oldNumEntities; i++)
    {
        u32 dst = i - count;
        set->entities[dst] = set->entities[i];

        u32 sparseIdx = EntityGetSparseID(&set->entities[dst]);
        bool validSparse = sparseIdx != INVALID_ENTITY && sparseIdx < set->maxEntities;
        bool sparseMapsToMovedSource = validSparse && set->sparseData[sparseIdx].id == i;
        bool sparseNeedsReplacement = validSparse && set->sparseData[sparseIdx].id == INVALID_ENTITY;
        if (sparseMapsToMovedSource || sparseNeedsReplacement)
        {
            set->sparseData[sparseIdx].id = dst;
            BitsetSet(set->sparseSlots, (s32)sparseIdx);
        }
    }

    set->numEntities -= count;
    set->firstHole = Minu32(set->firstHole, firstRemoved);
    set->layoutDirty = 1;
}

// stages the range as holes and compacts, entity order inside the group changes
u32 RenderSet_RemoveEntities(RenderSet* set, u32 groupIdx, u32 localStartIdx, u32 count)
{
    if (groupIdx >= set->numGroups || count == 0) return 0;

    PrimitiveGroup* group = &set->primitiveGroups[groupIdx];
    if (localStartIdx >= group->numEntities) return 0;

    if (localStartIdx + count > group->numEntities)
        count = group->numEntities - localStartIdx;

    RenderSet_RemoveRangeCallback(set, groupIdx, localStartIdx, count);

    const u32 first = group->entityOffset + localStartIdx;
    const u32 end = first + count;

    for (u32 i = first; i < end; i++)
    {
        u32 sparseIdx = EntityGetSparseID(&set->entities[i]);
        if (sparseIdx >= set->maxEntities) continue;
        SparseData* sd = &set->sparseData[sparseIdx];
        if (sd->id < first || sd->id >= end) continue;
        SparseDataRemoveFromParent(set, sd);
    }

    for (u32 i = first; i < end; i++)
    {
        Entity* entity = &set->entities[i];
        u32 sparseIdx = EntityGetSparseID(entity);
        if (sparseIdx == INVALID_ENTITY) continue; // already staged
        if (sparseIdx < set->maxEntities)
        {
            SparseData* sd = &set->sparseData[sparseIdx];
            if (sd->id >= first && sd->id < end) RenderSet_FreeSparseIDPtr(set, sd);
        }
        MarkHole(set, i);
        EntitySetSparseID(entity, INVALID_ENTITY);
    }

    RenderSet_CompactEntities(set);
    return count;
}

u32 RenderSet_RemoveEntity(RenderSet* set, u32 groupIdx, u32 localEntityIdx)
{
    return RenderSet_RemoveEntities(set, groupIdx, localEntityIdx, 1);
}

u32 RenderSet_RemoveSceneBundle(RenderSet* set, u32 bundleIdx)
{
    if (bundleIdx >= set->numBundles || set->bundles[bundleIdx] == NULL) return 0;

    Range range = set->bundlePrimRange[bundleIdx];
    if (range.count == 0) return 0;

    u32 firstGroup = range.start;
    u32 groupCount = range.count;
    u32 lastGroup = firstGroup + groupCount - 1;
    if (firstGroup >= set->numGroups || lastGroup >= set->numGroups) return 0;

    RenderSet_RemoveGroupsCallback(set, firstGroup, groupCount);

    // the bundle's entities sit in its own groups, or in the shared no-mesh group 0
    u32 removed = 0;
    const PrimitiveGroup* noMesh = &set->primitiveGroups[0];
    const PrimitiveGroup* lastBundleGroup = &set->primitiveGroups[lastGroup];
    const u32 bundleFirst = set->primitiveGroups[firstGroup].entityOffset;
    const u32 bundleEnd = lastBundleGroup->entityOffset + lastBundleGroup->numEntities;
    const u32 scanStart[2] = { noMesh->entityOffset, bundleFirst };
    const u32 scanEnd[2]   = { noMesh->entityOffset + noMesh->numEntities, bundleEnd };
    for (u32 r = 0; r < 2; r++)
    {
        for (u32 e = scanStart[r]; e < scanEnd[r]; e++)
        {
            u32 i = EntityGetSparseID(&set->entities[e]);
            if (i >= set->maxEntities) continue;
            if (set->sparseBundle[i] != (u16)bundleIdx || !BitsetGet(set->sparseSlots, (s32)i)) continue;
            SparseData* sd = &set->sparseData[i];
            if (sd->id != INVALID_ENTITY && sd->id < set->numEntities)
            {
                MarkHole(set, sd->id);
                EntitySetSparseID(&set->entities[sd->id], INVALID_ENTITY);
                removed++;
            }
            RenderSet_FreeSparseIDPtr(set, sd);
        }
    }
    if (removed) RenderSet_CompactEntities(set);

    u32 firstEntity = set->primitiveGroups[firstGroup].entityOffset;
    const PrimitiveGroup* last = &set->primitiveGroups[lastGroup];
    u32 entityCount = (last->entityOffset + last->numEntities) - firstEntity;
    ShiftEntitiesLeft(set, firstEntity, entityCount);
    removed += entityCount;

    for (u32 i = firstGroup + groupCount; i < set->numGroups; i++)
    {
        PrimitiveGroup moved = set->primitiveGroups[i];
        moved.entityOffset = moved.entityOffset - entityCount;
        set->primitiveGroups[i - groupCount] = moved;
        for (u32 e = 0; e < moved.numEntities; e++)
            EntitySetPrimitiveID(&set->entities[moved.entityOffset + e], i - groupCount);
    }
    set->numGroups -= groupCount;
    MemSet(&set->primitiveGroups[set->numGroups], 0, groupCount * sizeof(PrimitiveGroup));

    BitsetReset(set->bundleSlots, (s32)bundleIdx);
    set->bundles[bundleIdx] = NULL;
    set->bundlePrimRange[bundleIdx] = (Range){0};

    for (u32 i = 0; i < set->numBundles; i++)
    {
        if (set->bundles[i] == NULL) continue;
        if (set->bundlePrimRange[i].start > firstGroup)
            set->bundlePrimRange[i].start -= groupCount;
    }

    while (set->numBundles > 0 && !BitsetGet(set->bundleSlots, (s32)(set->numBundles - 1u)))
        set->numBundles--;

    return removed;
}

static void ResetSparseData(RenderSet* set)
{
    for (u32 i = 0; i < set->maxEntities; i++)
    {
        SparseData* sd = &set->sparseData[i];
        u32 gen = (sd->gen + 1u) & 0x7Fu;
        MemsetZero(sd, sizeof(*sd));
        sd->gen = gen;
        sd->id = INVALID_ENTITY;
    }
    MemSet(set->sparseBundle, 0xFF, sizeof(u16) * set->maxEntities);
    set->sparseHint = 0;
}

void RenderSet_ClearEntities(RenderSet* set)
{
    RenderSet_ClearEntitiesCallback(set);
    MemsetZero(set->entities, set->maxEntities * sizeof(Entity));
    ResetSparseData(set);
    MemSet64(set->sparseSlots, 0, ((set->maxEntities + 63u) >> 6));
    MemSet(set->subNodes, 0, set->maxEntities * sizeof(u16));
    set->subNodeHint = 0;

    for (u32 g = 0; g < set->numGroups; g++)
    {
        PrimitiveGroup* group = set->primitiveGroups + g;
        group->entityOffset = 0;
        group->numEntities = 0;
        group->lodRefFlags &= (u16)~PRIMITIVE_GROUP_HOLE_BIT;
    }

    set->numEntities = 0;
    ResetHoles(set);
    set->layoutDirty = 1;
}

void RenderSet_Clear(RenderSet* set)
{
    RenderSet_RemoveGroupsCallback(set, 0u, set->numGroups);
    set->numEntities = 0;
    set->layoutDirty = 1;
    set->numGroups   = 1;
    set->numBundles  = 0;

    ResetSparseData(set);
    MemSet64(set->sparseSlots, 0, ((set->maxEntities + 63u) >> 6));
    MemSet(set->entities, 0, set->maxEntities * sizeof(Entity));
    MemSet(set->subNodes, 0, set->maxEntities * sizeof(u16));
    set->subNodeHint = 0;
    MemsetZero(set->primitiveGroups, set->maxGroups * sizeof(PrimitiveGroup));
    ResetHoles(set);
    MemsetZero(set->bundlePrimRange, set->maxBundles * sizeof(Range));
    MemsetZero(set->bundles, set->maxBundles * sizeof(SceneBundle*));
    MemsetZero(set->bundleSlots, ((set->maxBundles + 63u) >> 6) * sizeof(u64));
}

bool RenderSet_Validate(const RenderSet* set, const char* label)
{
    if (!set) return false;

    bool ok = true;
    u32 countedEntities = 0;
    u32 prevEnd = 0;

    for (u32 b = 0; b < set->numBundles; b++)
    {
        if (set->bundles[b] == NULL) continue;
        Range range = set->bundlePrimRange[b];
        if (range.start + range.count > set->numGroups) {
            AX_WARN("RenderSet invalid %s: bundle %d range start=%d count=%d groups=%d",
                    label ? label : "", b, range.start, range.count, set->numGroups);
            ok = false;
        }
    }

    for (u32 g = 0; g < set->numGroups; g++)
    {
        const PrimitiveGroup* group = &set->primitiveGroups[g];
        u32 end = group->entityOffset + group->numEntities;
        if (group->entityOffset < prevEnd || end > set->numEntities) {
            AX_WARN("RenderSet invalid %s: group %d entity range offset=%d count=%d prevEnd=%d entities=%d mesh=%d prim=%d mat=%d idx=%d/%d",
                    label ? label : "", g, group->entityOffset, group->numEntities, prevEnd, set->numEntities,
                    group->meshIndex, group->primitiveIndex, group->materialIndex, group->lodIndexOffset[0], group->lodNumIndices[0]);
            ok = false;
        }
        prevEnd = Maxu32(prevEnd, end);
        countedEntities += group->numEntities;

        if (g > 0 && group->numEntities > 0 && group->lodNumIndices[0] == 0) {
            AX_WARN("RenderSet invalid %s: group %d has entities but no lod0 indices mesh=%d prim=%d",
                    label ? label : "", g, group->meshIndex, group->primitiveIndex);
            ok = false;
        }
    }

    if (countedEntities != set->numEntities) {
        AX_WARN("RenderSet invalid %s: counted drawable entities=%d set entities=%d groups=%d bundles=%d",
                label ? label : "", countedEntities, set->numEntities, set->numGroups, set->numBundles);
        ok = false;
    }

    for (u32 e = 0; e < set->numEntities; e++)
    {
        Entity* entity = &set->entities[e];
        u32 groupIdx = EntityGetPrimitiveID(entity);

        if (groupIdx >= set->numGroups) {
            AX_WARN("RenderSet invalid %s: dense %d primitive=%d groups=%d", label ? label : "", e, groupIdx, set->numGroups);
            ok = false;
            continue;
        }

        const PrimitiveGroup* group = &set->primitiveGroups[groupIdx];
        if (e < group->entityOffset || e >= group->entityOffset + group->numEntities) {
            // abbaov
            AX_WARN("RenderSet invalid %s: dense %d points group %d range=%d..%d",
                    label ? label : "", e, groupIdx, group->entityOffset, group->entityOffset + group->numEntities);
            ok = false;
        }

        u32 sparseIdx = EntityGetSparseID(entity);
        if (sparseIdx == INVALID_ENTITY) {
            AX_WARN("RenderSet invalid sparse id: %d", e);
            continue;
        }

        if (sparseIdx >= set->maxEntities || set->sparseData[sparseIdx].id == INVALID_ENTITY 
            || set->sparseData[sparseIdx].id >= set->numEntities) {
            AX_WARN("RenderSet invalid %s: dense %d sparse %d missing sparseToDense", label ? label : "", e, sparseIdx);
            ok = false;
        }
    }

    return ok;
}
