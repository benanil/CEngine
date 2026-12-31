///////////////////////////////////////////////////////////
//  sparse dense set optimized for rendering
#ifndef RENDER_SET_H
#define RENDER_SET_H

#include "GLTFParser.h"
#include "Entity.h"
#include "RenderLimits.h"
#include "../Math/Half.h" 

#define INVALID_GROUP   (~0u)
#define INVALID_BUNDLE  (~0u)

typedef struct Range_
{
    u32 start;
    u32 count;
} Range;

typedef struct PrimitiveGroup_ PrimitiveGroup;

struct Scene_;

// each prim in same mesh has same transformation data we might use that for optimization
// instead of transforming all primitives only one is enough
typedef struct SparseData_
{
    u32  id      : 24;
    u32  gen     : 7;
    u32  hasPrim : 1; // is entity after this is another primitive of this mesh?
 
    u16  parent; // 0 no parent, relative to this sparseId
    u16  subNodeCount;  // numChildren
    u32  subNodeOffset; // offset to buffer
} SparseData;

STATIC_ASSERT(sizeof(SparseData) == 12, "SparseData size missmatch");

typedef struct RenderSet_
{
    Entity*             entities;
    SparseData*         sparseData;   // sparse to dense
    u64*                sparseSlots;  // bitset for used sparse id's
    u16*                subNodes;     // sparseID relative offsets 
    u16*                sparseBundle; // kind of wastefull memory and access cost
    // we can remove sparseBundle with Per-bundle no-mesh group. 
    // Give each bundle its own no-mesh group inside its primitive range, 
    // instead of the shared group 0. Then every entity maps to its bundle through its group, 
    // and I’d also stamp group->bundleIdx = bundleIdx in AddSceneBundle. 
    // This removes the array and the full scan, and EntityGetBundleId becomes correct for every entity.
    // It changes the “group 0 is no-mesh” convention, so the renderer and anything that assumes it would need checking.

    PrimitiveGroup*     primitiveGroups;
    Range*              bundlePrimRange;
    const SceneBundle** bundles;
    u64*                bundleSlots; // bitset for used bundle slots, 1 means occupied

    u32 maxEntities;
    u32 maxGroups;
    u32 maxBundles;
    u32 numEntities;
    u32 numGroups;
    u32 sparseHint; // lower bound of the first free sparse slot
    u32 subNodeHint; // lower bound of the first free subNodes slot
    u32 numHoles;   // staged removed entities not compacted yet
    u32 firstHole;  // lower bound of the first hole in dense order, UINT32_MAX when none
    u32 numBundles; // watermark: highest used bundle slot + 1, slots below may be empty
    u32 skinned;
    // dense entities or group ranges moved since the last upload. the gpu copy has to be
    // refreshed before it is culled with the new counts, the renderer clears this
    u32 layoutDirty;
    f32 lodDistanceScale; // multiplies the lod distance setting, below 1 a dense set switches to cheaper lods sooner
    struct Scene_* hookScene;
} RenderSet;

// lodRefFlags: low 15 bits lod reference (read by CullDrawArgsCompute, mask 0x7FFF), top bit set while the
// group has staged removed entities, cleared by RenderSet_CompactEntities
#define PRIMITIVE_GROUP_HOLE_BIT 0x8000u

struct PrimitiveGroup_
{
    v128f aabbMin;
    v128f aabbMax;
    u32 lodIndexOffset[3];
    u16 bundleIdx, numEntities;
    u32 lodNumIndices[3];
    u16 lodRefFlags, meshIndex;
    u32 lodVertexOffset[3];
    u16 primitiveIndex, materialIndex; 
    u32 lodNumVertices[3];
    u32 entityOffset;
};

STATIC_ASSERT(sizeof(PrimitiveGroup) == 96, "PrimitiveGroup CPU/GPU stride mismatch");

static inline void PrimitiveGroup_SetAABB(PrimitiveGroup* group, v128f aabbMin, v128f aabbMax)
{
    group->aabbMin = aabbMin;
    group->aabbMax = aabbMax;
}

static inline bool EntityIDIsSkinned(EntityID id) { return (id >> 31u); }

static inline u32 EntityIDGen(EntityID id) { return (id >> 24) & 0x7Fu; }

static inline u32 EntityIDSparse(EntityID id) { return id & 0x00FFFFFFu; }

static inline bool RenderSet_EntityExpired(const RenderSet* rs, EntityID entityID)
{
    if (AX_UNLIKELY((entityID & INVALID_ENTITY) == INVALID_ENTITY)) return true;
    SparseData sparse = rs->sparseData[entityID & 0x00FFFFFFu];
    return sparse.id == INVALID_ENTITY || sparse.gen != EntityIDGen(entityID);
}

static inline Entity* RenderSet_GetEntity(const RenderSet* rs, EntityID entityID)
{
    if (AX_UNLIKELY((entityID & INVALID_ENTITY) == INVALID_ENTITY)) return NULL;
    SparseData sparse = rs->sparseData[entityID & 0x00FFFFFFu];
    if (sparse.id == INVALID_ENTITY || sparse.gen != EntityIDGen(entityID)) return NULL; // unmapped entity likely deleted
    return &rs->entities[sparse.id];
}

static inline u32 SparseIDFromSparseData(const RenderSet* rs, const SparseData* sparse)
{
    return (u32)(sparse - rs->sparseData);
}

static inline u32 EntityGetBundleId(const RenderSet* rs, const Entity* entity)
{
    return rs->sparseBundle[EntityGetSparseID(entity)]; // rs->primitiveGroups[EntityGetPrimitiveID(entity)].bundleIdx;
}

v128f RenderSet_GroupLocalSize(const PrimitiveGroup* group);
v128f RenderSet_GroupLocalCenter(const PrimitiveGroup* group);
v128f RenderSet_EntityBoundsCenter(const PrimitiveGroup* group, const Entity* entity, v128f rotation, v128f worldScale);

u32   RenderSet_AllocateSparseID(RenderSet* set);
u32   RenderSet_AllocateSparseIDRange(RenderSet* set, int count);
// count free entries of subNodes (zero is free) the caller then writes, UINT32_MAX when there is no room
u32   RenderSet_FindSubNodes(RenderSet* set, u32 count);
void  RenderSet_FreeSparseIDPtr(RenderSet* set, SparseData* sparse);
void  RenderSet_FreeSparseIDRangePtr(RenderSet* set, SparseData* sparse, u32 count);

static inline void RenderSet_FreeSparseIDRange(RenderSet* set, u32 sparseIdx, u32 count) {
    RenderSet_FreeSparseIDRangePtr(set, set->sparseData + sparseIdx, count);
}

static inline void RenderSet_FreeSparseID(RenderSet* set, u32 sparseIdx) {
    RenderSet_FreeSparseIDPtr(set, set->sparseData + sparseIdx);
}

u32   RenderSet_CountTriangles(const RenderSet* set);

// debug validation for insertion/upload invariants. out: false when corruption is found.
bool  RenderSet_Validate(const RenderSet* set, const char* label);

void  RenderSet_Destroy(RenderSet* set);
void  RenderSet_InitSet(RenderSet* set, u32 maxEntities, u32 maxGroups, u32 maxBundles, bool skinned);
void  RenderSet_SetHookScene(RenderSet* set, struct Scene_* scene);

// materialOffset is the scene's gpu material slot base of the bundle.
// out: groupIdx, ~0u outherwise
u32   RenderSet_AddSceneBundle(RenderSet* set, const SceneBundle* sceneBundle, u32 materialOffset);
// returns: root node, first entity that is added: sparseID | (generation << 24)
//    since always parentID < childID look at: SceneNormalize.c EmitRemappedNode
SparseData* RenderSet_AddScene(RenderSet* set, u32 bundleIdx, v128f position, v128f rotation, v128f scale, bool wantSkinned, EntityFlags flags);

SparseData* RenderSet_AddSceneArray(RenderSet* set, u32 bundleIdx, const Entity* transforms, u32 numScenes, bool wantSkinned);

// adds one entity to a primitive group, Source/Game builds its parts with it. data carries a sparse id from
// RenderSet_AllocateSparseID, the caller sets sparseBundle. out: NULL when the set is full, the sparse id is freed then
SparseData* RenderSet_AddEntity(RenderSet* set, u32 groupIdx, const Entity* data);

// copies one entity of the set into the same primitive group, without its parent and children.
// out: NULL when the set is full
SparseData* RenderSet_DuplicateEntity(RenderSet* set, const Entity* source, v128f position);

void SparseDataRemoveFromParent(RenderSet* set, SparseData* sparseData);

u32  CountNumEntities(const RenderSet* set, u32 bundleIdx, u32 numScenes, u32* primitiveCounts, bool wantSkinned);

// returns num entity added
u32  AddBundleAsScene(RenderSet* set, u32 bundleIdx, u32 sparseStart, const Entity* root, bool wantSkinned);

void BatchLeaveSpacePrimitives(RenderSet* set, u32 primitiveStart, u32 numPrimitives, u32* primitiveCounts, u32 totalEntityAdded);

void RenderSet_Clear(RenderSet* set);

// removes all entities, keeps registered bundles and primitive groups
void RenderSet_ClearEntities(RenderSet* set);

u32  RenderSet_RemoveEntity(RenderSet* set, u32 groupIdx, u32 localEntityIdx);

u32  RenderSet_RemoveEntities(RenderSet* set, u32 groupIdx, u32 localStartIdx, u32 count);

u32  RenderSet_RemoveSceneBundle(RenderSet* set, u32 bundleIdx);

void RenderSet_CompactEntities(RenderSet* set);

// makes child a hierarchy child of parent. the offsets are unsigned: the child's sparse id has to be above the
// parent's and at most 65535 away. out: false when it is not, or the child list has no room
bool RenderSet_AttachChild(RenderSet* set, u32 parentSparse, u32 childSparse);

void RenderSet_RemoveEntityStaged(RenderSet* set, u32 sparseId);

void RenderSet_RemoveEntityRangeStaged(RenderSet* set, Range range);

// define these somewhere
void RenderSet_RemoveRangeCallback(RenderSet* set, u32 groupIdx, u32 localStartIdx, u32 count);
void RenderSet_RemoveGroupsCallback(RenderSet* set, u32 firstGroup, u32 groupCount);
void RenderSet_ClearEntitiesCallback(RenderSet* set);

#endif