
#include "Include/Scene.h"
#include "Include/SceneBundleCache.h"
#include "Include/Async.h"
#include "Include/Graphics.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/AssetManager.h"
#include "Include/Animation.h"
#include "Include/FileSystem.h"
#include "Include/Rendering.h"
#include "Include/SceneSerializer.h"
#include "Include/Material.h"
#include "Include/Terrain.h"
#include "Include/Random.h"
#include "Include/Algorithm.h"
#include "Include/Bitset.h"
#include "Include/GLTFParser.h"
#include "Include/Raycast.h"
#include "Include/Camera.h"
#include "Include/ImageBake.h"
#include "Include/DataStructures/HashMap.h"
#include "Math/Quaternion.h"

#include <box3d/box3d.h>
#include <SDL3/SDL_stdinc.h>


SceneManager g_SceneManager;

static u16 sHandleGen;

u16 Handle_NextGen(void)
{
    if (++sHandleGen == 0u) sHandleGen = 1u;
    return sHandleGen;
}

SceneManager* GetSceneManager()
{
    return &g_SceneManager;
}

const char* GetActiveScenePath()
{
    return g_SceneManager.ActiveScenePath;
}

void SceneTerrainPath(const char* scenePath, char* out, u32 outSize)
{
    NormalizePath(scenePath, out, outSize);
    ChangeExtension(out, StringLength(out), "terrain"); // the length of the path: the rest of the buffer is not initialized
}

static void SceneSaveTerrainSidecar(const char* scenePath)
{
    char terrainPath[512];
    SceneTerrainPath(scenePath, terrainPath, sizeof(terrainPath));

    if (tGetEnabled())
        Terrain_SaveWorld(terrainPath);
    else if (FileExist(terrainPath))
        RemoveFile(terrainPath);
}

// reserves the lowest free bundle slot so indices stay stable across removals. the ref array is a
// fixed MAX_SCENE_BUNDLES allocation. out: bundle slot index, INVALID_BUNDLE when full.
// the caller's memset of the ref on free clears the generation, so old handles stop resolving
static u32 Scene_AllocBundleSlot(Scene* scene)
{
    s32 slot = BitsetFindFirstEmpty(scene->usedBundleBits, (s32)MAX_SCENE_BUNDLES);
    if (slot < 0) {
        AX_WARN("maximum scene bundle count reached: %d", MAX_SCENE_BUNDLES);
        return INVALID_BUNDLE;
    }
    BitsetSet(scene->usedBundleBits, slot);
    scene->bundleRefs[slot].gen = Handle_NextGen();
    if ((u32)slot + 1u > scene->numBundles) scene->numBundles = (u32)slot + 1u;
    return (u32)slot;
}

// frees a bundle slot and pulls the watermark back over any trailing empty slots
static void Scene_FreeBundleSlot(Scene* scene, u32 bundleIdx)
{
    BitsetReset(scene->usedBundleBits, (s32)bundleIdx);
    DeAllocTLSF(scene->bundleRefs[bundleIdx].path);
    MemsetZero(&scene->bundleRefs[bundleIdx], sizeof(SceneBundleRef));
    while (scene->numBundles > 0 && !BitsetGet(scene->usedBundleBits, (s32)(scene->numBundles - 1u)))
        scene->numBundles--;
}

// stamps every primitive group of a render bundle with its owning scene bundle index. both indices
// are stable handles, so the group keeps pointing at the right bundle even after group compaction,
// giving O(1) render-group -> scene-bundle without a reverse map.
static void Scene_StampGroupBundle(RenderSet* set, u32 renderIdx, u32 sceneIdx)
{
    Range range = set->bundlePrimRange[renderIdx];
    for (u32 g = 0; g < range.count; g++)
        set->primitiveGroups[range.start + g].bundleIdx = (u16)sceneIdx;
}

void SceneManager_Init()
{
    MemsetZero(&g_SceneManager, sizeof(SceneManager));
    BundleCache_Init();
}

void Scene_Init(Scene* scene)
{
    MemsetZero(scene, sizeof(*scene));
    RenderSet_InitSet(&scene->skinnedSet, MAX_ANIM_INSTANCES, MAX_GROUP, MAX_BUNDLES, true);
    RenderSet_InitSet(&scene->surfaceSet, MAX_ENTITY, MAX_GROUP, MAX_BUNDLES, false);
    RenderSet_SetHookScene(&scene->skinnedSet, scene);
    RenderSet_SetHookScene(&scene->surfaceSet, scene);
    // two phase occlusion only re-tests opaque surfaces, skinned and transparent objects rarely hide behind them
    CreateRenderSetBuffers(&scene->skinnedBuffers, MAX_ANIM_INSTANCES, MAX_GROUP, false);
    CreateRenderSetBuffers(&scene->surfaceBuffers, MAX_ENTITY, MAX_GROUP, true);
    CreateDrawBuffers(&scene->transparentDrawBuffers, MAX_ENTITY, MAX_GROUP, false);

    TextureSystem_Init(&scene->textureSystem);
    AnimationSystem_Init(&scene->animSystem);
    Scene_InitPhysics(scene);
    scene->ambientBoost   = 2.0f;
    scene->numProbes      = 0u;
    scene->lights         = (LightGPU*)AllocZeroTLSF(MAX_SCENE_LIGHTS, sizeof(LightGPU));
    scene->materialSlots  = (u64*)AllocZeroTLSF((MAX_GPU_MATERIALS + 63u) >> 6, sizeof(u64));
    scene->usedBundleBits = (u64*)AllocZeroTLSF((MAX_SCENE_BUNDLES + 63u) >> 6, sizeof(u64));
    scene->bundleRefs     = (SceneBundleRef*)AllocZeroTLSF(MAX_SCENE_BUNDLES, sizeof(SceneBundleRef));
}

void Scene_Destroy(Scene* scene)
{
    EventInvoke(&g_SceneManager.BeforeDestroyEvent, scene);
    if (scene->physics.buildTask) AsyncWait(scene->physics.buildTask);
    Scene_DestroyPhysics(scene);
    Scene_Deactivate(scene);
    for (u32 i = 0; i < scene->numBundles; i++)
    {
        if (!scene->bundleRefs[i].bundle) continue;
        BundleCacheReleaseKey(scene->bundleRefs[i].cacheKey);
        if (scene->bundleRefs[i].path) DeAllocTLSF(scene->bundleRefs[i].path);
    }
    DestroyRenderSetBuffers(&scene->skinnedBuffers);
    DestroyRenderSetBuffers(&scene->surfaceBuffers);
    DestroyDrawBuffers(&scene->transparentDrawBuffers);
    TextureSystem_Destroy(&scene->textureSystem);
    AnimationSystem_Destroy(&scene->animSystem);
    RenderSet_Destroy(&scene->skinnedSet);
    RenderSet_Destroy(&scene->surfaceSet);
    if (scene->bundleRefs)    DeAllocTLSF(scene->bundleRefs);
    if (scene->lights)        DeAllocTLSF(scene->lights);
    if (scene->materialSlots) DeAllocTLSF(scene->materialSlots);
    if (scene->usedBundleBits)   DeAllocTLSF(scene->usedBundleBits);
    if (scene->materialOverrides) DeAllocTLSF(scene->materialOverrides);

    if (scene == &g_SceneManager.OwnedActiveScene)
    {
        g_SceneManager.OwnedActiveSceneInit = false;
        g_SceneManager.ActiveScenePath[0] = '\0';
    }
    MemsetZero(scene, sizeof(Scene));
    // render set cpu allocations stay, consistent with the rest of the engine teardown
}

Scene* Scene_NewActive(void)
{
    if (g_SceneManager.OwnedActiveSceneInit)
    {
        if (g_GPUDevice) SDL_WaitForGPUIdle(g_GPUDevice);
        Scene_Destroy(&g_SceneManager.OwnedActiveScene);
    }
    Scene_Init(&g_SceneManager.OwnedActiveScene);
    SceneSettings_Reset(&g_SceneManager.OwnedActiveScene);
    g_SceneManager.OwnedActiveSceneInit = true;
    g_SceneManager.ActiveScenePath[0] = '\0';
    Scene_MakeActive(&g_SceneManager.OwnedActiveScene);
    RendererSetLights(NULL, 0u);
    Terrain_DeleteWorld();
    return &g_SceneManager.OwnedActiveScene;
}

void Scene_Update(float deltaTime)
{
    Scene_AsyncUpdate();

    Scene* activeScene = GetActiveScene();
    if (activeScene == NULL) return;
    
    Physics_Update(activeScene, g_TimePaused ? 0.0f : deltaTime);
}

Scene* Scene_OpenActive(const char* path, SceneFileData* data)
{
    if (path == NULL || !FileExist(path))
    {
        AX_WARN("the scene you try to open is not exist!");
        return NULL;
    }
    char pathCopy[512];
    NormalizePath(path, pathCopy, sizeof(pathCopy));

    Scene* scene = Scene_NewActive();
    if (!scene) return NULL;
    if (!SceneSerializer_Load(scene, pathCopy, data))
    {
        AX_ERROR("scene load failed: %s", pathCopy);
        return NULL;
    }
    MemCopy(g_SceneManager.ActiveScenePath, pathCopy, StringLength(pathCopy) + 1);

    Terrain_DeleteWorld();
    char terrainPath[512];
    SceneTerrainPath(pathCopy, terrainPath, sizeof(terrainPath));
    Terrain_LoadWorld(terrainPath);

    EventInvoke(&g_SceneManager.OpenEvent, scene);
    return scene;
}

s32 Scene_SaveActive(void)
{
    Scene* scene = GetActiveScene();
    if (!scene || g_SceneManager.ActiveScenePath[0] == '\0') return 0;
    if (!SceneSerializer_Save(scene, g_SceneManager.ActiveScenePath)) return 0;
    SceneSaveTerrainSidecar(g_SceneManager.ActiveScenePath);
    return 1;
}

s32 Scene_SaveActiveAs(const char* path)
{
    Scene* scene = GetActiveScene();
    if (!scene || !path || path[0] == '\0') return 0;

    char normalized[512];
    NormalizePath(path, normalized, sizeof(normalized));
    EnsurePath(normalized);
    if (!SceneSerializer_Save(scene, normalized)) return 0;
    MemCopy(g_SceneManager.ActiveScenePath, normalized, StringLength(normalized) + 1);
    SceneSaveTerrainSidecar(g_SceneManager.ActiveScenePath);
    return 1;
}

const char* Scene_GetActivePath(void)
{
    return g_SceneManager.ActiveScenePath;
}

s32 Scene_Activate(Scene* scene)
{
    if (g_SceneManager.ActiveScene == scene) return 1;
    g_SceneManager.ActiveScene = scene;
    scene->renderDataDirty = 1;
    return 1;
}

void Scene_Deactivate(Scene* scene)
{
    if (g_SceneManager.ActiveScene != scene) return;
    g_SceneManager.ActiveScene = NULL;
}

bool Entity_IsTransparent(const Entity* entity)
{
    return !!(EntityGetFlags(entity) & EntityFlags_Transparent);
}

// out: handle of the bundle with this cache key, INVALID_BUNDLE when not present
static u32 Scene_FindBundle(const Scene* scene, u64 cacheKey)
{
    IterateSetBits(scene->usedBundleBits, MAX_SCENE_BUNDLES,
        if (scene->bundleRefs[bitId].cacheKey == cacheKey)
            return Scene_BundleHandle(scene, bitId);
    );
    return INVALID_BUNDLE;
}

static void Scene_UpdateMaterialWatermark(Scene* scene)
{
    while (scene->numMaterials > 0 && !BitsetGet(scene->materialSlots, (s32)(scene->numMaterials - 1u)))
        scene->numMaterials--;
    scene->textureSystem.materialWatermark = scene->numMaterials;
}

static s32 Scene_AllocateMaterialSlots(Scene* scene, u32 numMaterials)
{
    if (numMaterials == 0) return 0;
    s32 firstEmpty = BitsetFindEmptyRange(scene->materialSlots, MAX_GPU_MATERIALS, numMaterials);
    if (firstEmpty != -1)
    {
        BitsetSetRange(scene->materialSlots, firstEmpty, numMaterials, true);
        return firstEmpty;
    }
    AX_WARN("maximum GPU materials reached: count=%d", numMaterials);
    return -1;
}

static s32 Scene_ReserveMaterialSlots(Scene* scene, u32 materialOffset, u32 numMaterials)
{
    if (numMaterials == 0) return 1;
    if (materialOffset + numMaterials > MAX_GPU_MATERIALS)
    {
        AX_WARN("maximum GPU materials reached: offset=%d count=%d", materialOffset, numMaterials);
        return 0;
    }

    for (u32 i = 0; i < numMaterials; i++)
    {
        if (BitsetGet(scene->materialSlots, (s32)(materialOffset + i)))
        {
            AX_WARN("material slot range overlaps existing bundle: offset=%d count=%d", materialOffset, numMaterials);
            return 0;
        }
    }

    BitsetSetRange(scene->materialSlots, materialOffset, numMaterials, true);
    return 1;
}

static void Scene_ConsumeStage(SceneBundleStage* stage)
{
    if (stage->staging)
    {
        TextureSystem_ReleaseTextures(stage->staging, stage->numStaging);
        DeAllocTLSF(stage->staging);
        stage->staging = NULL;
        stage->numStaging = 0;
    }
    stage->path = NULL;
    stage->loaded = false;
}

u32 Scene_BundleRenderIdx(const Scene* scene, u32 bundle)
{
    const SceneBundleRef* ref = Scene_Bundle(scene, bundle);
    return ref ? ref->renderIdx : INVALID_BUNDLE;
}

BundleHandle Scene_BundleFromRenderIdx(const Scene* scene, RenderKind kind, u32 renderIdx)
{
    IterateSetBits(scene->usedBundleBits, MAX_SCENE_BUNDLES,
        if (scene->bundleRefs[bitId].kind == kind && scene->bundleRefs[bitId].renderIdx == renderIdx)
            return Scene_BundleHandle(scene, bitId);
    );
    return INVALID_BUNDLE;
}

u32 Scene_PublishBundle(Scene* scene, SceneBundleStage* stage)
{
    if (!stage->loaded)
    {
        SceneBundleStage_Release(stage);
        return INVALID_BUNDLE;
    }

    if (!stage->allowDuplicate)
    {
        u32 existing = Scene_FindBundle(scene, stage->cacheKey);
        if (existing != INVALID_BUNDLE)
        {
            if (!stage->transient) Scene_Bundle(scene, existing)->isTransient = 0;
            SceneBundleStage_Release(stage);
            return existing;
        }
    }

    if (BitsetFindFirstEmpty(scene->usedBundleBits, (s32)MAX_SCENE_BUNDLES) < 0)
    {
        AX_WARN("maximum scene bundle count reached: %d", MAX_SCENE_BUNDLES);
        SceneBundleStage_Release(stage);
        return INVALID_BUNDLE;
    }

    bool stageTextures = stage->textureMode == TextureMode_Stage;
    if (stageTextures && TextureSystem_NeedsRepack(&scene->textureSystem) && !Scene_RepackTextures(scene))
    {
        SceneBundleStage_Release(stage);
        return INVALID_BUNDLE;
    }

    SceneBundle* bundle       = stage->bundle;
    RenderKind   kind         = stage->kind;
    RenderSet*   set          = kind == RenderKind_Skinned ? &scene->skinnedSet : &scene->surfaceSet;
    u32          numMaterials = bundle->numMaterials > 0 ? (u32)bundle->numMaterials : 0u;
    u32          materialOffset = 0;
    u32          renderIdx    = INVALID_BUNDLE;
    u32          bundleIdx    = INVALID_BUNDLE;
    bool         animAppended = false;
    bool         materialsReserved = false;
    bool         texturesAppended  = false;

    AnimationBundleAlloc animAlloc;
    MemsetZero(&animAlloc, sizeof(animAlloc));

    if (kind == RenderKind_Skinned)
    {
        if (!AnimationSystem_AppendBundle(&scene->animSystem, bundle, &animAlloc))
        {
            AX_ERROR("scene animation creation failed: %s", stage->path);
            goto fail;
        }
        animAppended = true;
    }

    if (stage->fixedMaterialOffset)
    {
        materialOffset = stage->materialOffset;
        if (!Scene_ReserveMaterialSlots(scene, materialOffset, numMaterials)) goto fail;
    }
    else
    {
        s32 allocated = Scene_AllocateMaterialSlots(scene, numMaterials);
        if (allocated < 0) goto fail;
        materialOffset = (u32)allocated;
    }
    materialsReserved = true;

    if (stageTextures)
    {
        s32 appended = TextureSystem_AppendBundle(&scene->textureSystem, bundle, stage->staging, materialOffset);
        if (stage->staging) TextureSystem_ReleaseTextures(stage->staging, stage->numStaging);
        if (!appended) goto fail;
        texturesAppended = true;
    }

    renderIdx = RenderSet_AddSceneBundle(set, bundle, materialOffset);
    if (renderIdx == INVALID_BUNDLE)
    {
        AX_ERROR("render set bundle registration failed: %s", stage->path);
        goto fail;
    }

    bundleIdx = Scene_AllocBundleSlot(scene);
    if (bundleIdx == INVALID_BUNDLE) goto fail;

    SceneBundleRef* ref = &scene->bundleRefs[bundleIdx];
    ref->path           = stage->path;
    ref->bundle         = bundle;
    ref->renderIdx      = renderIdx;
    ref->materialOffset = materialOffset;
    ref->animAlloc      = animAlloc;
    ref->kind           = kind;
    ref->cacheKey       = stage->cacheKey;
    ref->isRuntime      = stage->runtime ? 1u : 0u;
    ref->isTransient    = stage->transient ? 1u : 0u;
    Scene_StampGroupBundle(set, renderIdx, bundleIdx);

    if (materialOffset + numMaterials > scene->numMaterials)
        scene->numMaterials = materialOffset + numMaterials;
    scene->renderDataDirty = 1;
    Scene_ConsumeStage(stage);
    return Scene_BundleHandle(scene, bundleIdx);

fail:
    if (renderIdx != INVALID_BUNDLE) RenderSet_RemoveSceneBundle(set, renderIdx);
    if (texturesAppended) TextureSystem_RemoveBundle(&scene->textureSystem, bundle, materialOffset);
    if (materialsReserved && numMaterials > 0) BitsetSetRange(scene->materialSlots, materialOffset, numMaterials, false);
    if (animAppended) AnimationSystem_RemoveBundle(&scene->animSystem, animAlloc);
    SceneBundleStage_Release(stage);
    return INVALID_BUNDLE;
}

void Scene_AbortBundle(SceneBundleStage* stage)
{
    SceneBundleStage_Release(stage);
}

u32 Scene_AddRuntimeBundle(Scene* scene, SceneBundle* bundle, const char* name)
{
    BundleDesc desc = { .path = name, .runtime = bundle };
    SceneBundleStage stage;
    SceneBundleStage_Init(&stage, &desc);
    if (!SceneBundleStage_Prepare(&stage)) return INVALID_BUNDLE;
    return Scene_PublishBundle(scene, &stage);
}

u32 Scene_AddBundleFromPath(Scene* scene, const char* path)
{
    BundleDesc desc = { .path = path };
    SceneBundleStage stage;
    SceneBundleStage_Init(&stage, &desc);
    if (!SceneBundleStage_Prepare(&stage)) return INVALID_BUNDLE;
    return Scene_PublishBundle(scene, &stage);
}

u32 Scene_BundleIdx(const Scene* scene, const SceneBundle* bundle)
{
    IterateSetBits(scene->usedBundleBits, MAX_SCENE_BUNDLES,
        if (scene->bundleRefs[bitId].bundle == bundle)
            return Scene_BundleHandle(scene, bitId);
    );
    return ~0u;
}

u32 Scene_BundleFindFromPath(const Scene* scene, const char* path)
{
    IterateSetBits(scene->usedBundleBits, MAX_SCENE_BUNDLES,
        const char* bundlePath = scene->bundleRefs[bitId].path;
        if (StringEqual(bundlePath, path, StringLength(path)))
            return Scene_BundleHandle(scene, bitId);
    );
    return ~0u;
}

// the first clip named like an idle ("Boar|Boar_Idle", "Arm_Deer|Idle_1", "idle"), -1 when none is
static s32 FindIdleClip(const SceneBundle* bundle)
{
    for (s32 i = 0; i < bundle->numAnimations; i++)
    {
        const char* name = bundle->animations[i].name;
        if (!name) continue;
        if (StringContains(name, "Idle") || StringContains(name, "idle") || StringContains(name, "IDLE")) return i;
    }
    return -1;
}

u32 Scene_DefaultAnimation(const Scene* scene, u32 bundleIdx)
{
    const SceneBundleRef* ref = scene ? Scene_Bundle(scene, bundleIdx) : NULL;
    if (!ref) return 0u;
    u32 numAnims = (u32)ref->bundle->numAnimations;
    if (numAnims == 0u) return 0u;
    // an idle clip when the bundle has one, else the second clip (the first is usually a rest or t pose)
    s32 idle = FindIdleClip(ref->bundle);
    u32 clip = idle >= 0 ? (u32)idle : (numAnims > 1u ? 1u : 0u);
    return ref->animAlloc.animOffset + clip;
}

u32 Scene_FindBundleForRenderGroup(const Scene* scene, RenderKind kind, u32 groupIdx)
{
    if (!scene) return INVALID_BUNDLE;
    const RenderSet* set = kind == RenderKind_Skinned ? &scene->skinnedSet : &scene->surfaceSet;
    if (groupIdx >= set->numGroups) return INVALID_BUNDLE;

    // each group stores its owning scene bundle slot directly. slots are stable and the field rides
    // along through group compaction, so this is a plain O(1) read.
    return Scene_BundleHandle(scene, set->primitiveGroups[groupIdx].bundleIdx);
}

u32 Scene_RemoveBundle(Scene* scene, u32 bundleIdx)
{
    SceneBundleRef* ref = Scene_Bundle(scene, bundleIdx);
    if (!ref) return 0;

    bool skinned = ref->kind == RenderKind_Skinned;
    RenderSet* set = skinned ? &scene->skinnedSet : &scene->surfaceSet;
    u32 removedRenderIdx = ref->renderIdx;

    u32 removedEntities = RenderSet_RemoveSceneBundle(set, removedRenderIdx);
    Scene_DropMaterials(scene, ref->materialOffset, (u32)ref->bundle->numMaterials);
    TextureSystem_RemoveBundle(&scene->textureSystem, ref->bundle, ref->materialOffset);
    BitsetSetRange(scene->materialSlots, ref->materialOffset, (u32)ref->bundle->numMaterials, false);
    Scene_UpdateMaterialWatermark(scene);
    if (skinned) AnimationSystem_RemoveBundle(&scene->animSystem, ref->animAlloc);
    BundleCacheReleaseKey(ref->cacheKey);

    // both the render set and the scene keep stable slot handles now, so removing this bundle
    // leaves every other bundle's index (and its renderIdx) untouched. just free the slot.
    Scene_FreeBundleSlot(scene, Handle_Slot(bundleIdx));
    scene->renderDataDirty = 1;
    return removedEntities;
}

s32 Scene_RepackTextures(Scene* scene)
{
    AX_LOG("Scene_RepackTextures");
    TextureSystem_ResetPacking(&scene->textureSystem);
    scene->texturesBaked = 0;

    for (u32 b = 0; b < scene->numBundles; b++)
    {
        SceneBundle* bundle = scene->bundleRefs[b].bundle;
        if (!bundle || (bundle->numImages <= 0 && bundle->numMaterials <= 0)) continue;

        ArenaMark mark = ArenaSave(&GlobalArena);
        Texture* staging = (Texture*)ArenaAllocZero(&GlobalArena, MAX_SCENE_TEXTURES * sizeof(Texture));
        bool loaded = bundle->numImages <= 0 ||
                      BundleCache_LoadImages(scene->bundleRefs[b].path, scene->bundleRefs[b].isRuntime != 0, bundle, staging) != 0;
        if (!loaded)
        {
            AX_ERROR("scene image load failed during repack: %s", scene->bundleRefs[b].path);
            ArenaRestore(&GlobalArena, mark);
            return 0;
        }

        s32 appended = TextureSystem_AppendBundle(&scene->textureSystem, bundle, staging, scene->bundleRefs[b].materialOffset);
        TextureSystem_ReleaseTextures(staging, (u32)bundle->numImages);
        ArenaRestore(&GlobalArena, mark);
        if (!appended)
            return 0;
    }
    Scene_ReapplyMaterials(scene);
    return 1;
}

SpawnResult Scene_Spawn(Scene* scene, u32 bundleIdx, v128f position, v128f rotation, v128f scale, EntityFlags flags)
{
    const SceneBundleRef* bundle = Scene_Bundle(scene, bundleIdx);
    if (!bundle) return (SpawnResult){ NULL, 0 };

    bool skinned = bundle->kind == RenderKind_Skinned;
    RenderSet* set = skinned ? &scene->skinnedSet : &scene->surfaceSet;
    Range range = set->bundlePrimRange[bundle->renderIdx];
    u32* oldCounts = NULL;
    if (skinned && range.count > 0u)
    {
        oldCounts = (u32*)ArenaAllocGlobal(range.count * sizeof(u32));
        for (u32 i = 0; i < range.count; i++)
            oldCounts[i] = set->primitiveGroups[range.start + i].numEntities;
    }
    u32 numEntities = set->numEntities;
    SparseData* added = RenderSet_AddScene(set, bundle->renderIdx, position, rotation, scale, skinned, flags);

    if (skinned && added != NULL && oldCounts)
    {
        GPUAnimationInstance instance;
        instance.Idx8x4      = Scene_DefaultAnimation(scene, bundleIdx) * 0x01010101U; // set all anim indices to animIdx0
        instance.ratioUnorm16x4[0]  = 0;
        instance.weightsUnorm8x4   = 255;
        instance.neckSpineSnorm8x4 = 0;
        instance.armSnorm8x4 = 0;
        instance.footIkSnorm8x4 = 0;
        MemSet(&instance.activeBoneBitset, 0xFF, sizeof(u32) * 9);

        for (u32 i = 0; i < range.count; i++)
        {
            PrimitiveGroup* group = &set->primitiveGroups[range.start + i];
            for (u32 e = oldCounts[i]; e < group->numEntities; e++)
            {
                u32 sparseIdx = EntityGetSparseID(&set->entities[group->entityOffset + e]);
                AnimationSystem_SetInstance(&scene->animSystem, sparseIdx, instance);
            }
        }
    }
    if (oldCounts) ArenaPopGlobal(range.count * sizeof(u32));

    if (added != NULL) scene->renderDataDirty = 1;
    if (scene->numMaterialOverrides) Scene_ApplyMaterialBlend(scene); // moves no entity
    return (SpawnResult){ .sparse = added, .numEntityAdded = set->numEntities - numEntities };
}

// editor without a game: nobody advances the skinned entities' clip time and nobody runs the animation compute.
// every skinned entity loops the clip its instance holds (the default idle, or the one picked in the inspector).
// with play off the clips hold, the compute only runs when an instance changed (spawn, clip pick, time scrub)
void Scene_UpdateEditorAnimations(Scene* scene, f32 dt, bool play)
{
    if (!scene || scene->skinnedSet.numEntities == 0u) return;
    AnimationSystem* anims = &scene->animSystem;
    const RenderSet* set = &scene->skinnedSet;
    if (!play)
    {
        if (anims->instanceDirtyStart < anims->instanceDirtyEnd) RendererDispatchAnimations(scene);
        return;
    }
    for (u32 i = 0; i < set->numEntities; i++)
    {
        u32 sparseIdx = EntityGetSparseID(&set->entities[i]);
        if (sparseIdx >= MAX_ANIM_INSTANCES) continue;
        GPUAnimationInstance instance = anims->instances[sparseIdx];
        u32 clip = instance.Idx8x4 & 0xFFu;
        f32 duration = clip < MAX_ANIM_COUNT ? anims->animData[clip].duration : 0.0f;
        if (duration <= 0.01f) continue;
        f32 ratio = (f32)(instance.ratioUnorm16x4[0] & 0xFFFFu) * (1.0f / 65535.0f) + dt / duration;
        ratio -= Floorf32(ratio);
        instance.ratioUnorm16x4[0] = (instance.ratioUnorm16x4[0] & 0xFFFF0000u) | (u32)PackUnorm16(ratio);
        AnimationSystem_SetInstance(anims, sparseIdx, instance);
    }
    RendererDispatchAnimations(scene);
}

void Scene_ClearEntities(Scene* scene)
{
    RenderSet_ClearEntities(&scene->skinnedSet);
    RenderSet_ClearEntities(&scene->surfaceSet);
    scene->renderDataDirty = 1;
}

LightHandle Scene_AddLight(Scene* scene, const LightGPU* light)
{
    if (scene->numLights >= MAX_SCENE_LIGHTS)
    {
        AX_WARN("maximum scene lights reached: %d", MAX_SCENE_LIGHTS);
        return 0u;
    }
    scene->lights[scene->numLights] = *light;
    return HandleList_Push(&scene->lightHandles, scene->numLights++);
}

void Scene_RemoveLight(Scene* scene, LightHandle handle)
{
    s32 index = HandleList_Index(&scene->lightHandles, handle);
    if (index < 0) return;
    HandleList_Remove(&scene->lightHandles, scene->numLights, (u32)index);
    for (u32 i = (u32)index + 1u; i < scene->numLights; i++)
        scene->lights[i - 1u] = scene->lights[i];
    scene->numLights--;
}

ProbeHandle Scene_AddProbe(Scene* scene, const ReflectionProbeGPU* probe)
{
    if (scene->numProbes >= MAX_REFLECTION_PROBES)
    {
        AX_WARN("maximum reflection probes reached: %u", MAX_REFLECTION_PROBES);
        return 0u;
    }
    scene->probes[scene->numProbes] = *probe;
    return HandleList_Push(&scene->probeHandles, scene->numProbes++);
}

void Scene_RemoveProbe(Scene* scene, ProbeHandle handle)
{
    s32 index = HandleList_Index(&scene->probeHandles, handle);
    if (index < 0) return;
    HandleList_Remove(&scene->probeHandles, scene->numProbes, (u32)index);
    for (u32 i = (u32)index + 1u; i < scene->numProbes; i++)
        scene->probes[i - 1u] = scene->probes[i];
    scene->numProbes--;
}

static LightGPU sDynamicLights[SCENE_MAX_DYNAMIC_LIGHTS];
static u32      sNumDynamicLights;
static LightGPU sSubmitLights[MAX_SCENE_LIGHTS + SCENE_MAX_DYNAMIC_LIGHTS];

void Scene_SetDynamicLights(const LightGPU* lights, u32 count)
{
    sNumDynamicLights = Minu32(count, SCENE_MAX_DYNAMIC_LIGHTS);
    if (sNumDynamicLights) MemCopy(sDynamicLights, lights, sizeof(LightGPU) * sNumDynamicLights);
}

void Scene_SubmitLights(void)
{
    Scene* scene = GetActiveScene();
    if (!scene) return;
    RendererSetReflectionProbes(scene->probes, scene->numProbes);
    static bool sSubmittedDynamic;
    if (sNumDynamicLights == 0u)
    {
        if (scene->numLights) RendererSetLights(scene->lights, scene->numLights);
        else if (sSubmittedDynamic) RendererSetLights(NULL, 0u); // the torch was the only light
        sSubmittedDynamic = false;
        return;
    }
    sSubmittedDynamic = true;

    u32 numAuthored = Minu32(scene->numLights, MAX_SCENE_LIGHTS);
    if (numAuthored) MemCopy(sSubmitLights, scene->lights, sizeof(LightGPU) * numAuthored);
    MemCopy(sSubmitLights + numAuthored, sDynamicLights, sizeof(LightGPU) * sNumDynamicLights);
    RendererSetLights(sSubmitLights, numAuthored + sNumDynamicLights);
}

s32 Scene_MakeActive(Scene* scene)
{
    if (g_SceneManager.ActiveScene) Scene_Deactivate(g_SceneManager.ActiveScene);
    return Scene_Activate(scene);
}

Scene* GetActiveScene(void)
{
    return g_SceneManager.ActiveScene;
}
