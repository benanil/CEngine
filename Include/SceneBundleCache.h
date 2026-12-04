#ifndef SCENE_BUNDLE_CACHE_H
#define SCENE_BUNDLE_CACHE_H

#include "Scene.h"
#include "BVH.h"

#if defined(__cplusplus)
extern "C" {
#endif

typedef enum TextureMode_
{
    TextureMode_Stage = 0,
    TextureMode_Restored
} TextureMode;

typedef enum SceneAsyncOp_
{
    SceneAsyncOp_None = 0,
    SceneAsyncOp_ImportMesh,
    SceneAsyncOp_OpenScene
} SceneAsyncOp;

typedef struct BundleDesc_
{
    const char*  path;
    SceneBundle* runtime;
    u64          key;
    TextureMode  textureMode;
    bool         fixedMaterialOffset;
    u32          materialOffset;
    bool         allowDuplicate;
    bool         transient;
} BundleDesc;

typedef struct SceneBundleStage_
{
    SceneBundle* bundle;
    u64          cacheKey;
    u32          materialOffset;
    RenderKind   kind;
    TextureMode  textureMode;
    bool         fixedMaterialOffset;
    bool         allowDuplicate;
    bool         transient;
    bool         runtime;
    bool         loaded;
    char*        path;
    Texture*     staging;
    u32          numStaging;
} SceneBundleStage;

typedef void (*SceneAsyncRequestCallback)( SceneAsyncRequest* request);

struct SceneAsyncRequest_
{
    SceneAsyncOp op;
    SDL_AtomicInt done;
    SceneFileData* sceneFileData;
    SceneBundleStage* sceneBundleStage;
    SceneAsyncRequestCallback callback;
    void*  context; // caller's data, nullable
    s32    result;
    u32    bundleIdx;
    v128f  position;
    v128f  rotation;
    v128f  scale;
    char   path[512];
};

// Global resident mesh-bundle cache shared between scenes and repeated adds. Bundles are keyed by
// path hash and reference counted; their geometry stays resident in the mega buffers until the last
// reference is dropped. Every entry is addressed by key, never by stored pointer, because the
// underlying HashMap relocates values on grow and on swap-with-last erase.
//
// The cache also owns the async scene/mesh import pipeline (SceneAsyncBegin/SceneAsyncUpdate) and the
// worker-thread .abm/.bdc bake-persist and picking-BVH builds. See SceneBundleCache.c.
void BundleCache_Init(void);

// drops one reference to the cached bundle. When the last reference goes away the geometry is
// returned to the mega buffers and the entry is erased.
void BundleCacheReleaseKey(u64 key);

s32 BundleCache_LoadImages(const char* path, bool runtime, SceneBundle* bundle, Texture* staging);

// Copies the bvh of a scene bundle into *out (looked up by key under the cache lock). out: false when
// the bundle is not resident. The copied pointers stay valid while the bundle is referenced.
bool BundleCache_GetBVH(const Scene* scene, u32 bundleIdx, BundleBVH* out);

u64 Bundle_KeyFromPath(const char* path);
u64 Bundle_KeyFromRuntime(const SceneBundle* bundle);

void              SceneBundleStage_Init(SceneBundleStage* stage, const BundleDesc* desc);
s32               SceneBundleStage_Prepare(SceneBundleStage* stage);
s32               SceneBundleStage_LoadImages(SceneBundleStage* stage);
void              SceneBundleStage_Release(SceneBundleStage* stage);
SceneBundleStage* Scene_StageBundle(const BundleDesc* desc);
void              SceneStageRange(u32 begin, u32 end, void* stages);
u32               Scene_PublishBundle(Scene* scene, SceneBundleStage* stage);
void              Scene_AbortBundle(SceneBundleStage* stage);

bool SceneAsyncBegin(SceneAsyncOp op, const char* path, const char* taskName, SceneAsyncRequestCallback callback, void* context);

// Pumps a pending async scene/mesh import to completion, running its callback and dropping the
// probe's warming references. Call once per frame from the main thread.
void Scene_AsyncUpdate(void);

#if defined(__cplusplus)
}
#endif

#endif // SCENE_BUNDLE_CACHE_H
