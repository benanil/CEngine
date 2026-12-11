
#include "Include/SceneBundleCache.h"
#include "Include/SceneSerializer.h"
#include "Include/Scene.h"
#include "Include/Async.h"
#include "Include/ParallelFor.h"
#include "Include/Graphics.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/AssetManager.h"
#include "Include/Animation.h"
#include "Include/FileSystem.h"
#include "Include/Rendering.h"
#include "Include/Algorithm.h"
#include "Include/Random.h"
#include "Include/GLTFParser.h"
#include "Include/BVH.h"
#include "Include/ImageBake.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/DataStructures/HashMap.h"

#include <SDL3/SDL_stdinc.h>

extern Graphics gGFX;
extern SceneManager g_SceneManager;

typedef struct BundleCacheEntry_
{
    SceneBundle* bundle;
    u32          refCount;
    // raw geometry heap pointers, needed to free the mega buffer ranges.
    // NULL when the geometry doesn't live in the mega buffers (fbx path)
    void*        vertexHeapPtr;
    void*        indexHeapPtr;
    // blas arrays of every primitive, built after load (BVH.c). gpu shareable layout,
    // primitives point into them through APrimitive.bvhNodeIndex
    BundleBVH    bvh;
} BundleCacheEntry;

// Persists a freshly baked bundle's .abm mesh cache to disk on a worker thread. data is the cache
// key: the bundle is re-found by key and a reference is held for the duration, so its resident
// geometry stays alive while SaveGLTFBinary reads it (the save never mutates it).
typedef struct BundleSaveTask_
{
    u64  cacheKey;
    char abmPath[1024 - sizeof(u64)];
} BundleSaveTask;

// returns the bundle's vertex/index ranges to the geometry heaps. safe to call
// twice, the pointers are nulled after the free. bundles whose geometry lives
// outside the mega buffers (fbx path) have NULL heap pointers and are skipped
static void Scene_FreeBundleGeometry(SceneBundle* bundle, BundleCacheEntry* cache)
{
    bool skinned = bundle->numSkins > 0;
    if (cache->vertexHeapPtr)
    {
        GeometryHeapFree(skinned ? GeometryBuffer_SkinnedVertex : GeometryBuffer_SurfaceVertex, cache->vertexHeapPtr);
        if (skinned) gGFX.NumSkinnedVertices -= (u32)bundle->totalVertices;
        else         gGFX.NumSurfaceVertices -= (u32)bundle->totalVertices;
        cache->vertexHeapPtr = NULL;
        bundle->allVertices = NULL;
    }
    if (cache->indexHeapPtr)
    {
        GeometryHeapFree(GeometryBuffer_Index, cache->indexHeapPtr);
        gGFX.NumIndices -= (u32)bundle->totalIndices;
        cache->indexHeapPtr = NULL;
        bundle->allIndices = NULL;
    }
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                              Async                                       */
/*//////////////////////////////////////////////////////////////////////////*/

static s32 PreloadAllBundlesOfScene(SceneAsyncRequest* request)
{
    SceneFileData* data = SceneSerializer_LoadStage(request->path);
    if (!data) return 0;
    ParallelFor(data->numBundles, 1u, SceneStageRange, data->stages);
    request->sceneFileData = data;
    return 1;
}

static s32 SceneAsyncProbe(void* userData)
{
    SceneAsyncRequest* request = (SceneAsyncRequest*)userData;
    if (request->op == SceneAsyncOp_ImportMesh)
    {
        BundleDesc desc = { .path = request->path };
        request->sceneBundleStage = Scene_StageBundle(&desc);
        return request->sceneBundleStage != NULL;
    }

    if (request->op == SceneAsyncOp_OpenScene)
        return PreloadAllBundlesOfScene(request);

    return 1;
}

static void SceneAsyncDone(void* userData, s32 result)
{
    SceneAsyncRequest* request = (SceneAsyncRequest*)userData;
    request->result = result;
    if (!result) AX_WARN("scene async request start failed: %s", request->path);
    SDL_SetAtomicInt(&request->done, 1);
}

bool SceneAsyncBegin(SceneAsyncOp op, const char* path, const char* taskName, SceneAsyncRequestCallback callback, void* context)
{
    if (!path || path[0] == '\0') {
        AX_WARN("scene async request invalid path");
        return false;
    }

    if (g_SceneManager.asyncRequest) {
        AX_WARN("scene async request already running: %s", g_SceneManager.asyncRequest->path);
        return false;
    }

    SceneAsyncRequest* request = (SceneAsyncRequest*)SDL_calloc(1, sizeof(SceneAsyncRequest));
    request->callback = callback;
    request->op = op;
    request->context = context;

    NormalizePath(path, request->path, StringLength(path)+1);
    AsyncRun(taskName, SceneAsyncProbe, SceneAsyncDone, request);
    g_SceneManager.asyncRequest = request;
    return true;
}

// only one async task is not good design
void Scene_AsyncUpdate(void)
{
    SceneAsyncRequest* request = g_SceneManager.asyncRequest;
    if (!request || !SDL_GetAtomicInt(&request->done)) return;
    g_SceneManager.asyncRequest = NULL;

    if (!request->result) {
        AX_ERROR("scene async request failed: %s", request->path);
    }
    else if (request->callback) {
        request->callback(request);
    }

    if (request->sceneBundleStage) DeAllocTLSF(request->sceneBundleStage);
    SDL_free(request);
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                              Bundle Cache                                */
/*//////////////////////////////////////////////////////////////////////////*/

void BundleCache_Init(void)
{
    g_SceneManager.BundleCache = HMCreate(128, sizeof(BundleCacheEntry));
}

// resident mesh bundles keyed by path hash, shared between scenes and repeated adds.
// async scene/mesh import touches this from worker threads, so every map operation (and every
// access to an entry) is serialized through g_BundleCacheLock. Entries are addressed by key, never
// by stored pointer, because HashMap relocates values on grow and on swap-with-last erase.

// Look up a cached bundle by key under the cache lock. The returned SceneBundle* is stable (each
// bundle is allocated separately and never moves in the map), so it stays valid after the lock is
// released. out: NULL when no entry has that key.
static SceneBundle* BundleCacheFindBundle(u64 key)
{
    SDL_LockSpinlock(&g_SceneManager.BundleCacheLock);
    BundleCacheEntry* entry = (BundleCacheEntry*)HMFind(&g_SceneManager.BundleCache, key);
    SceneBundle* bundle = entry ? entry->bundle : NULL;
    SDL_UnlockSpinlock(&g_SceneManager.BundleCacheLock);
    return bundle;
}

static s32 SaveBundleCacheTask(void* data)
{
    BundleSaveTask* task = (BundleSaveTask*)data;
    SceneBundle* bundle = BundleCacheFindBundle(task->cacheKey);
    if (!bundle) return 0;
    return SaveGLTFBinary(bundle, task->abmPath);
}

static void SaveBundleCacheDone(void* data, s32 result)
{
    BundleSaveTask* task = (BundleSaveTask*)data;
    if (!result) AX_WARN("abm cache save failed: %s", task->abmPath);
    BundleCacheReleaseKey(task->cacheKey); // drop the reference held for the save
    SDL_free(task);
}

// Build + queue (or, on spawn failure, run) the async .abm persist for a just-baked bundle. The
// caller must already hold the reference this releases (incremented under the cache lock at insert).
static void BundleCacheQueueSave(const char* path, u64 key)
{
    BundleSaveTask* task = (BundleSaveTask*)SDL_calloc(1, sizeof(BundleSaveTask));
    if (!task) { BundleCacheReleaseKey(key); return; }

    int pathLen = StringLength(path);
    MemCopy(task->abmPath, path, (size_t)pathLen + 1);
    ChangeExtension(task->abmPath, pathLen, "abm");
    task->cacheKey = key;

    AsyncRun("Save Bundle Cache", SaveBundleCacheTask, SaveBundleCacheDone, task);
}

static void BVHCallback(void* data, s32 result)
{
    (void)data;
    if (result) AX_LOG("bvh creation success");
    else AX_LOG("bvh creation skipped/failed");
}

// Builds the picking BVH off the main thread. data is an SDL_malloc'd copy of the 64 bit cache key
// (a pointer can't carry it on 32 bit targets): entries move in the map, so we re-find by key under
// the lock to read the bundle and to publish the result.
static s32 CreateBVH(void* data)
{
    u64 key = *(const u64*)data;
    SDL_free(data); // BVHCallback ignores its data

    SceneBundle* bundle = BundleCacheFindBundle(key);
    if (!bundle) return 0;
    // Build using the stable bundle pointer (the SceneBundle is allocated separately, it never moves).
    // Results land in a local entry; nodes/tris are SDL_malloc'd and stable once built. A second
    // build is prevented by the !entry->bvh.nodes check when publishing below (only one task is spawned
    // per bundle anyway, on the fresh insert).
    BundleBVH built;
    MemsetZero(&built, sizeof(built));
    if (!BVH_BuildBundleCached(bundle, &built, bundle->numSkins > 0))
        return 0;

    SDL_LockSpinlock(&g_SceneManager.BundleCacheLock);
    BundleCacheEntry* entry = (BundleCacheEntry*)HMFind(&g_SceneManager.BundleCache, key);
    if (entry && !entry->bvh.nodes)
    {
        entry->bvh = built;
        SDL_UnlockSpinlock(&g_SceneManager.BundleCacheLock);
        return 1;
    }
    // entry was released while we built (or another build won the race): drop our copy
    SDL_UnlockSpinlock(&g_SceneManager.BundleCacheLock);
    BVH_FreeBundle(&built);
    return 0;
}

static void AddBundleCacheEntry(SceneBundle* bundle, void* vertexHeapPtr, void* indexHeapPtr, bool baked, u64 key)
{
    BundleCacheEntry value = { bundle, 1u };
    value.vertexHeapPtr = vertexHeapPtr;
    value.indexHeapPtr = indexHeapPtr;
    SDL_LockSpinlock(&g_SceneManager.BundleCacheLock);
    BundleCacheEntry* entry = (BundleCacheEntry*)HMInsert(&g_SceneManager.BundleCache, key, &value);
    if (entry && baked) entry->refCount++; // hold a reference for the async cache save
    SDL_UnlockSpinlock(&g_SceneManager.BundleCacheLock);
}

static void ResetRuntimeGeometryTotals(SceneBundle* bundle)
{
    s32 numVertices = 0, numIndices = 0;
    for (s32 m = 0; m < bundle->numMeshes; m++)
    {
        for (s32 p = 0; p < bundle->meshes[m].numPrimitives; p++)
        {
            numVertices += bundle->meshes[m].primitives[p].numVertices;
            numIndices  += bundle->meshes[m].primitives[p].numIndices;
        }
    }
    bundle->totalVertices = numVertices;
    bundle->totalIndices  = numIndices;
}

static bool BundleCacheAcquireBundle(SceneBundleStage* stage)
{
    SDL_LockSpinlock(&g_SceneManager.BundleCacheLock);
    BundleCacheEntry* entry = (BundleCacheEntry*)HMFind(&g_SceneManager.BundleCache, stage->cacheKey);
    if (entry)
    {
        entry->refCount++;
        stage->bundle = entry->bundle;
        AX_LOG("bundle cache hit: %s refs=%d", stage->path, entry->refCount);
        SDL_UnlockSpinlock(&g_SceneManager.BundleCacheLock);
        return true;
    }
    SDL_UnlockSpinlock(&g_SceneManager.BundleCacheLock);

    bool isRuntime = PTR_VALID(stage->bundle);
    SceneBundle* bundle = isRuntime ? stage->bundle : (SceneBundle*)AllocTLSF(sizeof(SceneBundle));
    void* vertexHeapPtr = NULL;
    void* indexHeapPtr = NULL;
    bool baked = false;
    if (!isRuntime && !LoadBundleMeshCached(stage->path, bundle, &vertexHeapPtr, &indexHeapPtr, &baked))
    {
        DeAllocTLSF(bundle);
        stage->bundle = NULL;
        return false;
    }

    if (isRuntime)
    {
        ResetRuntimeGeometryTotals(bundle);
        // stages are prepared on async workers: bake scratch must not bump the main thread's GlobalArena
        ArenaScratch bakeArena;
        if (!ArenaBeginScratch(&bakeArena, ARENA_SCRATCH_SIZE, "RuntimeBundleBake"))
        {
            AX_WARN("asset import failed: scratch arena allocation failed: %s", stage->path);
            return false;
        }
        bool bakeOk = BakeSceneMeshesAndAnimations(bundle, &vertexHeapPtr, &indexHeapPtr) != 0;
        ArenaEndScratch(&bakeArena);
        if (!bakeOk)
        {
            AX_WARN("asset import failed during mesh bake: %s vertices=%d indices=%d", stage->path, bundle->totalVertices, bundle->totalIndices);
            return false;
        }
    }
    stage->bundle = bundle;
    AddBundleCacheEntry(bundle, vertexHeapPtr, indexHeapPtr, baked, stage->cacheKey);

    if (baked)
        BundleCacheQueueSave(stage->path, stage->cacheKey);

    u64* key = (u64*)SDL_malloc(sizeof(u64));
    *key = stage->cacheKey;
    AsyncRun("Create BVH", CreateBVH, BVHCallback, key);
    return true;
}

void BundleCacheReleaseKey(u64 key)
{
    SDL_LockSpinlock(&g_SceneManager.BundleCacheLock);
    BundleCacheEntry* entry = (BundleCacheEntry*)HMFind(&g_SceneManager.BundleCache, key);
    if (!entry || entry->refCount == 0) { SDL_UnlockSpinlock(&g_SceneManager.BundleCacheLock); return; }
    if (--entry->refCount > 0) { SDL_UnlockSpinlock(&g_SceneManager.BundleCacheLock); return; }

    // Snapshot what we need to free, erase the entry, then free outside the lock. Freeing through the
    // snapshot is safe: bvh arrays and geometry heap blocks are stable heap allocations, not in the map.
    BundleCacheEntry freed = *entry;
    HMErase(&g_SceneManager.BundleCache, key);
    SDL_UnlockSpinlock(&g_SceneManager.BundleCacheLock);

    // geometry returns to the mega buffers. the rest of the bundle cpu data stays
    // allocated, consistent with the engine teardown ownership model
    BVH_FreeBundle(&freed.bvh);
    Scene_FreeBundleGeometry(freed.bundle, &freed);
}

bool BundleCache_GetBVH(const Scene* scene, u32 bundleIdx, BundleBVH* out)
{
    if (bundleIdx >= scene->numBundles || !scene->bundleRefs[bundleIdx].bundle) return false;
    const SceneBundleRef* ref = &scene->bundleRefs[bundleIdx];

    // Copy out under the lock, addressed by key: the map relocates entries on grow and on
    // swap-with-last erase. The copied arrays are stable heap allocations.
    SDL_LockSpinlock(&g_SceneManager.BundleCacheLock);
    const BundleCacheEntry* entry = (const BundleCacheEntry*)HMFind(&g_SceneManager.BundleCache, ref->cacheKey);
    if (entry) *out = entry->bvh;
    SDL_UnlockSpinlock(&g_SceneManager.BundleCacheLock);
    return entry != NULL;
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                              Bundle Stage                                */
/*//////////////////////////////////////////////////////////////////////////*/

u64 Bundle_KeyFromPath(const char* path)
{
    return StringToHash64(path);
}

u64 Bundle_KeyFromRuntime(const SceneBundle* bundle)
{
    return (u64)MurmurHash((u64)(uintptr_t)bundle);
}

s32 BundleCache_LoadImages(const char* path, bool runtime, SceneBundle* bundle, Texture* staging)
{
    if (runtime) return RuntimeBundleImages_Load(bundle, staging);
    return LoadBundleImagesFromCache(path, bundle, staging);
}

void SceneBundleStage_Init(SceneBundleStage* stage, const BundleDesc* desc)
{
    MemsetZero(stage, sizeof(*stage));
    const char* name = desc->path ? desc->path : "Runtime";
    stage->path                = StringDuplicate(name);
    stage->bundle              = desc->runtime;
    stage->runtime             = desc->runtime != NULL;
    stage->textureMode         = desc->textureMode;
    stage->fixedMaterialOffset = desc->fixedMaterialOffset;
    stage->materialOffset      = desc->materialOffset;
    stage->allowDuplicate      = desc->allowDuplicate;
    stage->transient           = desc->transient;
    if (desc->key)            stage->cacheKey = desc->key;
    else if (desc->runtime)   stage->cacheKey = Bundle_KeyFromRuntime(desc->runtime);
    else                      stage->cacheKey = Bundle_KeyFromPath(name);
}

void SceneBundleStage_Release(SceneBundleStage* stage)
{
    if (stage->staging)
    {
        TextureSystem_ReleaseTextures(stage->staging, stage->numStaging);
        DeAllocTLSF(stage->staging);
        stage->staging = NULL;
        stage->numStaging = 0;
    }
    if (stage->loaded)
    {
        BundleCacheReleaseKey(stage->cacheKey);
        stage->loaded = false;
    }
    if (PTR_VALID(stage->path))
        DeAllocTLSF(stage->path);
    stage->path = NULL;
}

s32 SceneBundleStage_LoadImages(SceneBundleStage* stage)
{
    stage->textureMode = TextureMode_Stage;
    if (!stage->loaded) return 0;

    u32 numImages = stage->bundle->numImages > 0 ? (u32)stage->bundle->numImages : 0u;
    if (numImages == 0u || stage->staging) return 1;

    Texture* staging = (Texture*)AllocZeroTLSF(numImages, sizeof(Texture));
    if (!BundleCache_LoadImages(stage->path, stage->runtime, stage->bundle, staging))
    {
        AX_WARN("bundle image load failed: %s", stage->path);
        TextureSystem_ReleaseTextures(staging, numImages);
        DeAllocTLSF(staging);
        SceneBundleStage_Release(stage);
        return 0;
    }
    stage->staging    = staging;
    stage->numStaging = numImages;
    return 1;
}

s32 SceneBundleStage_Prepare(SceneBundleStage* stage)
{
    stage->loaded = false;
    stage->runtime = PTR_VALID(stage->bundle);
    if (!BundleCacheAcquireBundle(stage))
    {
        AX_WARN("bundle load failed: %s", stage->path);
        SceneBundleStage_Release(stage);
        return 0;
    }
    stage->loaded = true;
    stage->kind = stage->bundle->numSkins > 0 ? RenderKind_Skinned : RenderKind_Surface;
    if (stage->textureMode == TextureMode_Stage && !SceneBundleStage_LoadImages(stage))
        return 0;
    return 1;
}

SceneBundleStage* Scene_StageBundle(const BundleDesc* desc)
{
    SceneBundleStage* stage = (SceneBundleStage*)AllocZeroTLSF(1, sizeof(SceneBundleStage));
    SceneBundleStage_Init(stage, desc);
    if (!SceneBundleStage_Prepare(stage))
    {
        DeAllocTLSF(stage);
        return NULL;
    }
    return stage;
}

void SceneStageRange(u32 begin, u32 end, void* stages)
{
    SceneBundleStage* list = (SceneBundleStage*)stages;
    for (u32 b = begin; b < end; b++)
        SceneBundleStage_Prepare(&list[b]);
}
