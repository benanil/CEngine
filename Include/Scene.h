#ifndef SCENE_H
#define SCENE_H

#include <SDL3/SDL_atomic.h>

#include "RenderSet.h"
#include "TextureSystem.h"
#include "Animation.h"
#include "Physics.h"
#include "Event.h"
#include "DataStructures/HashMap.h"
#include "Handle.h"

#define MAX_SCENE_BUNDLES  1024u
#define MAX_SCENE_LIGHTS   256u
#define MAX_THROWN_SPHERES 512u

typedef enum RenderKind_
{
    RenderKind_Surface = 0,
    RenderKind_Skinned = 1
} RenderKind;

// one bundle registered in a scene
typedef struct SceneBundleRef_
{
    char*        path;           // bundle cache owned string
    SceneBundle* bundle;
    u32          renderIdx;      // bundle index inside its render set
    u32          materialOffset; // gpu material slot base of the bundle in this scene
    u32          animOffset;     // first animation of the bundle inside the scene's animation system
    u16          gen;            // generation of the BundleHandle, 0 while the slot is free
    RenderKind   kind;
    u16          isRuntime;
    u16          isTransient;
    AnimationBundleAlloc animAlloc;
    u64          cacheKey;       // gBundleCache key (path hash); never store the entry pointer,
    // the cache map relocates entries on grow and on swap-with-last erase
} SceneBundleRef;

typedef struct SceneFileData_ SceneFileData;
typedef struct SceneAsyncRequest_ SceneAsyncRequest;

// a scene owns one render set for skinned meshes, one for static geometry, their gpu
// buffers, its own texture system and animation system. all gpu resources stay resident,
// activating and deactivating scenes only changes the active list
typedef struct Scene_
{
    RenderSet        skinnedSet;
    RenderSet        surfaceSet;
    RenderSetBuffers skinnedBuffers;
    RenderSetBuffers surfaceBuffers;
    DrawBuffers      transparentDrawBuffers;

    TextureSystem    textureSystem;
    AnimationSystem  animSystem;
    PhysicsSystem    physics;

    struct MaterialOverride_* materialOverrides; // Include/Material.h, NULL until one is made
    u32                       numMaterialOverrides;

    bool isFoliageScene;
    bool leafShading;    // surface meshes draw with the leaf wind and backlight shaders
    f32  ambientBoost; // default 1.0f, max 4.0f

    SceneBundleRef*  bundleRefs;   // fixed MAX_SCENE_BUNDLES allocation, indexed by slot. removing one
    // never shifts the others. outside code holds a BundleHandle, see Scene_Bundle
    u64*             usedBundleBits;  // MAX_SCENE_BUNDLES bits, 1 means occupied
    u64*             materialSlots;// MAX_GPU_MATERIALS bits, 1 means occupied

    LightGPU*          lights;    // tlsf, MAX_SCENE_LIGHTS, authored lights pushed by Scene_SubmitLights
    u32                numLights;
    ReflectionProbeGPU probes[MAX_REFLECTION_PROBES]; // authored, pushed with the lights by Scene_SubmitLights
    u32                numProbes;
    HandleList         lightHandles; // LightHandle -> index into lights
    HandleList         probeHandles; // ProbeHandle -> index into probes

    u32 numBundles;      // watermark: highest used bundle slot + 1, slots below may be empty
    u32 numMaterials;    // material slot watermark, offsets stay stable while occupied
    u32 renderDataDirty; // static render set buffers need re-upload, consumed by Render
    u32 texturesBaked;   // pages came from a baked atlas, appends go to new layers
} Scene;

typedef struct SceneManager_
{
    Event  OpenEvent;
    Event  BeforeDestroyEvent;
    
    HashMap      BundleCache;
    SDL_SpinLock BundleCacheLock;
    
    SceneAsyncRequest* asyncRequest;
    Scene* ActiveScene;
    Scene  OwnedActiveScene;
    bool   OwnedActiveSceneInit;
    char   ActiveScenePath[512];
} SceneManager;

extern SceneManager g_SceneManager;

void SceneManager_Init();
void Scene_Init(Scene* scene);
void Scene_Destroy(Scene* scene);

// engine-owned active scene helpers. These are usable without editor code and keep
// the active .scene path in Scene.c.
Scene* Scene_NewActive(void);
// data: null or call SceneSerializer_LoadStage
Scene* Scene_OpenActive(const char* path, SceneFileData* data);
s32    Scene_SaveActive(void);
s32    Scene_SaveActiveAs(const char* path);
const char* Scene_GetActivePath(void);

// adds the scene to the rendered scenes. out: 0 when the active list is full.
// note: the animated vertex pool is shared and indexed by sparse id, only one
// active scene should contain skinned entities at a time
s32 Scene_Activate(Scene* scene);

void Scene_Deactivate(Scene* scene);

// makes this the only rendered scene. out: 0 on failure
s32 Scene_MakeActive(Scene* scene);

// out: the first active scene, NULL when none
Scene* GetActiveScene(void);

const char* GetActiveScenePath();

SceneManager* GetSceneManager();

void SceneTerrainPath(const char* scenePath, char* out, u32 outSize);

bool Entity_IsTransparent(const Entity* entity);

// per-frame scene tick: pumps async loads and steps physics for the active scene
void Scene_Update(float deltaTime);

u32 Scene_AddRuntimeBundle(Scene* scene, SceneBundle* bundle, const char* name);
u32 Scene_AddBundleFromPath(Scene* scene, const char* path);
u32 Scene_BundleIdx(const Scene* scene, const SceneBundle* bundle);
// scene bundle slots (what Scene_PublishBundle/Scene_AddRuntimeBundle return, Scene_* takes) are not render set
// bundle indices (what CountNumEntities, AddBundleAsScene and RenderSet::bundlePrimRange take). maps one to the other
u32 Scene_BundleRenderIdx(const Scene* scene, u32 bundleSlot);
u32 Scene_BundleFindFromPath(const Scene* scene, const char* path);

u32 Scene_DefaultAnimation(const Scene* scene, u32 bundleIdx);
u32 Scene_FindBundleForRenderGroup(const Scene* scene, RenderKind kind, u32 groupIdx);

// authored lights and reflection probes. the arrays stay dense, so a remove shifts the later elements:
// keep the handle, not the index or the pointer
STATIC_ASSERT(MAX_SCENE_LIGHTS <= HANDLE_LIST_CAPACITY && MAX_REFLECTION_PROBES <= HANDLE_LIST_CAPACITY, "handle list too small");
LightHandle         Scene_AddLight(Scene* scene, const LightGPU* light); // out: 0 when full
void                Scene_RemoveLight(Scene* scene, LightHandle handle); // stale handles are ignored
ProbeHandle         Scene_AddProbe(Scene* scene, const ReflectionProbeGPU* probe);
void                Scene_RemoveProbe(Scene* scene, ProbeHandle handle);

static inline LightGPU* Scene_GetLight(const Scene* scene, LightHandle handle) // NULL when stale
{
    s32 index = HandleList_Index(&scene->lightHandles, handle);
    return index < 0 ? NULL : &scene->lights[index];
}

static inline ReflectionProbeGPU* Scene_GetProbe(Scene* scene, ProbeHandle handle) // NULL when stale
{
    s32 index = HandleList_Index(&scene->probeHandles, handle);
    return index < 0 ? NULL : &scene->probes[index];
}

// every scene bundle argument and return value below is a BundleHandle, INVALID_BUNDLE when there is none.
// out: NULL when the handle is stale
static inline SceneBundleRef* Scene_Bundle(const Scene* scene, BundleHandle handle)
{
    u32 slot = Handle_Slot(handle);
    if (slot >= scene->numBundles) return NULL;
    SceneBundleRef* ref = &scene->bundleRefs[slot];
    return ref->bundle && ref->gen == Handle_Gen(handle) ? ref : NULL;
}

// handle of a slot, for loops over 0..numBundles and for PrimitiveGroup.bundleIdx
static inline BundleHandle Scene_BundleHandle(const Scene* scene, u32 slot)
{
    if (slot >= scene->numBundles || !scene->bundleRefs[slot].bundle) return INVALID_BUNDLE;
    return Handle_Make(slot, scene->bundleRefs[slot].gen);
}

// render set bundle index (EntityGetBundleId) to the scene bundle handle
BundleHandle Scene_BundleFromRenderIdx(const Scene* scene, RenderKind kind, u32 renderIdx);

// pushes the active scene's authored lights to the renderer, call once per frame
void Scene_SubmitLights(void);

// lights that exist only at runtime (a held torch): they are not saved with the scene, and stay until replaced
// by the next call. at most SCENE_MAX_DYNAMIC_LIGHTS, submitted after the authored ones
#define SCENE_MAX_DYNAMIC_LIGHTS 8u
void Scene_SetDynamicLights(const LightGPU* lights, u32 count);

// removes the bundle's entities and primitive groups from the render set and clears its
// material slots. page space leaks until Scene_RepackTextures. out: number of entities removed
u32 Scene_RemoveBundle(Scene* scene, u32 bundleIdx);

// rebuilds the texture pages from the remaining bundles, reclaiming the space of removed
// ones. material offsets are preserved so baked group indices stay valid. stalls on io
// and transcode, do not call mid frame. out: 0 on failure
s32 Scene_RepackTextures(Scene* scene);

typedef struct SpawnResult_
{
    SparseData* sparse;
    u32 numEntityAdded;
} SpawnResult;
// instances the bundle node hierarchy with the given transform. out: number of entities added
// editor without a game: loops the clip of every skinned entity and runs the animation compute for it.
// play off holds the poses, the compute then only runs after an instance changed
void Scene_UpdateEditorAnimations(Scene* scene, f32 dt, bool play);
SpawnResult Scene_Spawn(Scene* scene, u32 bundleIdx, v128f position, v128f rotation, v128f scale, EntityFlags flags);

void Scene_ClearEntities(Scene* scene);

static inline bool SceneBundleRef_IsSkinned(const SceneBundleRef* ref)
{
    return ref->kind == RenderKind_Skinned;
}

static inline bool Scene_SparseDataIsSkinned(const Scene* scene, const SparseData* sparse)
{
    SparseData* skinnedSparse = scene->skinnedSet.sparseData;
    return (sparse >= skinnedSparse) && 
        (sparse < (skinnedSparse + scene->skinnedSet.maxEntities));
}

static inline bool Scene_EntityIsSkinned(const Scene* scene, const Entity* entity)
{
    Entity* entityStart = scene->skinnedSet.entities;
    return (entity >= entityStart) && 
        (entity < (entityStart + scene->skinnedSet.maxEntities));
}

static inline RenderSet* Scene_GetEntityRenderSet(Scene* scene, EntityID id)
{
    return EntityIDIsSkinned(id) ? &scene->skinnedSet : &scene->surfaceSet;
}

static inline EntityID EntityIDFromSparseData(const Scene* scene, const SparseData* sparse)
{
    bool isSkinned = Scene_SparseDataIsSkinned(scene, sparse);
    const RenderSet* rs = isSkinned ? &scene->skinnedSet : &scene->surfaceSet;
    return (u32)(sparse - rs->sparseData) | (sparse->gen << 24) | ((u32)isSkinned << 31);
}

static inline Entity* Scene_GetEntity(const Scene* scene, EntityID id)
{
    const RenderSet* rs = (id >> 31) ? &scene->skinnedSet : &scene->surfaceSet;
    return RenderSet_GetEntity(rs, id);
}

static inline void Scene_RemoveEntityRec(Scene* scene, RenderSet* set, EntityID id)
{
    u32 sparseId = EntityIDSparse(id);
    ASSERT(sparseId < set->maxEntities);
    const SparseData* sparse = set->sparseData + sparseId;
    for (s32 c = 0; c < sparse->subNodeCount; c++)
    {
        s32 child = sparseId + set->subNodes[sparse->subNodeOffset + c];
        Scene_RemoveEntityRec(scene, set, EntityIDFromSparseData(scene, &set->sparseData[child]));
    }
    RenderSet_RemoveEntityStaged(set, sparseId);
}

static inline void Scene_RemoveEntity(Scene* scene, EntityID id)
{
    if (id == INVALID_ENTITY) return;
    RenderSet* set = Scene_GetEntityRenderSet(scene, id);
    Scene_RemoveEntityRec(scene, set, id);
    RenderSet_CompactEntities(set);
}

static inline void EntityAddPosRec(Scene* scene, Entity* entity, v128f offset)
{
    bool skinned = Scene_EntityIsSkinned(scene, entity);
    RenderSet* set = skinned ? &scene->skinnedSet : &scene->surfaceSet;
    u32 sparseId = EntityGetSparseID(entity);
    ASSERT(sparseId < set->maxEntities);
    const SparseData* sparse = set->sparseData + sparseId;
    EntityAddPositionV(&set->entities[sparse->id], offset);
    if (!skinned) Entity_SyncPhysicsBody(scene, entity);
    
    for (s32 c = 0; c < sparse->subNodeCount; c++)
    {
        s32 child = sparseId + set->subNodes[sparse->subNodeOffset + c];
        Entity* entity = &set->entities[set->sparseData[child].id];
        EntityAddPosRec(scene, entity, offset);
    }
}

static inline void EntityRotateRec(Scene* scene, Entity* entity, Quaternion rotation)
{
    bool skinned = Scene_EntityIsSkinned(scene, entity);
    u32 sparseId = EntityGetSparseID(entity);
    RenderSet* set = skinned ? &scene->skinnedSet : &scene->surfaceSet;
    ASSERT(sparseId < set->maxEntities);
    EntityAddRotation(entity, rotation);
    if (!skinned) Entity_SyncPhysicsBody(scene, entity);
    
    const SparseData* sparse = set->sparseData + sparseId;
    for (s32 c = 0; c < sparse->subNodeCount; c++)
    {
        s32 child = sparseId + set->subNodes[sparse->subNodeOffset + c];
        Entity* entity = &set->entities[set->sparseData[child].id];
        EntityRotateRec(scene, entity, rotation);
    }
}

static inline void EntityScaleRec(Scene* scene, Entity* entity, v128f scale, bool root)
{
    bool skinned = Scene_EntityIsSkinned(scene, entity);
    u32 sparseId = EntityGetSparseID(entity);
    RenderSet* set = skinned ? &scene->skinnedSet : &scene->surfaceSet;
    ASSERT(sparseId < set->maxEntities);
    if (!root) EntityMulScaleV(entity, scale);
    if (!skinned) Entity_SyncPhysicsBody(scene, entity);
    
    const SparseData* sparse = set->sparseData + sparseId;
    for (s32 c = 0; c < sparse->subNodeCount; c++)
    {
        s32 child = sparseId + set->subNodes[sparse->subNodeOffset + c];
        Entity* entity = &set->entities[set->sparseData[child].id];
        EntityScaleRec(scene, entity, scale, false);
    }
}

#endif // SCENE_H