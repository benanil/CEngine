// .scene save/load in the CTex text format (Include/CTex.h): the scene's bundles, entities,
// lights and texture tables, with the texture pages dumped raw in the platform's gpu
// format (.ctex) so loading skips transcoding and packing entirely. basis baking of
// the pages moves to the game build step
#include "Include/SceneSerializer.h"
#include "Include/Material.h"
#include "Include/AssetManager.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/FileSystem.h"
#include "Include/CTex.h"
#include "Include/Algorithm.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Random.h"
#include "Include/Rendering.h"
#include "Include/Bitset.h"
#include "Include/ParallelFor.h"
#include "Math/Bitpack.h"
#include <SDL3/SDL_filesystem.h>

#define SCENE_FILE_VERSION 1

// first descriptors of a texture system are the built in defaults (TextureSystem.c)
enum { SceneSer_DefaultDescriptors = 4 };

static const char* const kAtlasSuffix[TextureClass_Count] = { "_albedo.ctex", "_normal.ctex", "_mr.ctex" };

/*//////////////////////////////////////////////////////////////////////////*/
/*                             Scene settings                               */
/*//////////////////////////////////////////////////////////////////////////*/

// count 0: a bool, else that many floats
typedef struct SceneSetting_ { const char* name; u32 offset; u32 count; } SceneSetting;
#define SCENE_BOOL(field)     { #field, (u32)offsetof(RenderSettings, field), 0u }
#define SCENE_FLOATS(field, n) { #field, (u32)offsetof(RenderSettings, field), n }

static const SceneSetting kSceneSettings[] = {
    SCENE_FLOATS(sunYaw, 1u), SCENE_FLOATS(sunPitch, 1u),
    SCENE_BOOL(enableTimeOfDay), SCENE_FLOATS(timeOfDay, 1u), SCENE_FLOATS(dayLengthSeconds, 1u),
    SCENE_BOOL(enableNightAmbient), SCENE_FLOATS(nightAmbientIntensity, 1u),
    SCENE_FLOATS(skyDiffuseIntensity, 1u), SCENE_FLOATS(skySpecularIntensity, 1u),
    SCENE_BOOL(enableWeather), SCENE_FLOATS(weatherSeconds, 1u), SCENE_FLOATS(cloudCoverage, 1u), SCENE_FLOATS(fogginess, 1u),
    SCENE_FLOATS(fogColor, 3u), SCENE_FLOATS(fogDensity, 1u), SCENE_FLOATS(fogHeight, 1u), SCENE_FLOATS(fogFalloff, 1u),
    SCENE_FLOATS(fogSunScatter, 1u), SCENE_FLOATS(volumetricAnisotropy, 1u), SCENE_FLOATS(volumetricSunScale, 1u),
    SCENE_FLOATS(volumetricLightScale, 1u), SCENE_FLOATS(volumetricNoiseAmount, 1u), SCENE_FLOATS(volumetricNoiseSize, 1u),
    SCENE_FLOATS(volumetricNoiseSpeed, 1u),
    SCENE_FLOATS(exposure, 1u), SCENE_FLOATS(godRayIntensity, 1u), SCENE_FLOATS(windStrength, 1u),
};

static bool sSceneSettingsFrozen;

void SceneSettings_Freeze(void) { sSceneSettingsFrozen = true; }

void SceneSettings_Copy(RenderSettings* dst, const RenderSettings* src)
{
    for (u32 i = 0; i < ARRAY_SIZE(kSceneSettings); i++)
    {
        const SceneSetting* s = &kSceneSettings[i];
        u32 size = s->count ? s->count * (u32)sizeof(f32) : (u32)sizeof(bool);
        MemCopy((u8*)dst + s->offset, (const u8*)src + s->offset, size);
    }
}

void SceneSettings_Reset(Scene* scene)
{
    RenderSettings defaults = RenderSettingsDefaults();
    if (!sSceneSettingsFrozen) SceneSettings_Copy(&g_RenderSettings, &defaults);
    scene->ambientBoost = 2.0f;
}

static void WriteSceneSettings(CTexWriter* w, const Scene* scene)
{
    CTexPushKey(w, "settings");
    CTexPushInt(w, (s64)ARRAY_SIZE(kSceneSettings) + 1);
    CTexPushKey(w, "setting");
    CTexPushStr(w, "ambientBoost");
    CTexPushF32(w, scene->ambientBoost);
    for (u32 i = 0; i < ARRAY_SIZE(kSceneSettings); i++)
    {
        const SceneSetting* s = &kSceneSettings[i];
        const u8* field = (const u8*)&g_RenderSettings + s->offset;
        CTexPushKey(w, "setting");
        CTexPushStr(w, s->name);
        if (s->count) CTexPushF32s(w, (const f32*)field, s->count);
        else CTexPushF32(w, *(const bool*)field ? 1.0f : 0.0f);
    }
}

// the "settings" line was just read
static void ReadSceneSettings(CTexReader* r, SceneFileData* data)
{
    u32 count = Minu32(CTexReadU32(r), 256u);
    for (u32 n = 0; n < count && CTexReadLine(r, "setting"); n++)
    {
        char name[64];
        CTexReadStr(r, name, sizeof(name));
        if (SDL_strcmp(name, "ambientBoost") == 0) { data->ambientBoost = CTexReadF32(r); continue; }
        for (u32 i = 0; i < ARRAY_SIZE(kSceneSettings); i++)
        {
            const SceneSetting* s = &kSceneSettings[i];
            if (SDL_strcmp(name, s->name) != 0) continue;
            u8* field = (u8*)&data->settings + s->offset;
            if (s->count) CTexReadF32s(r, (f32*)field, s->count);
            else *(bool*)field = CTexReadF32(r) != 0.0f;
            break;
        }
    }
}

static void WriteMaterialOverrides(CTexWriter* w, const Scene* scene)
{
    u32 count = 0u;
    for (u32 i = 0; i < scene->numMaterialOverrides; i++) count += scene->materialOverrides[i].path[0] != '\0';
    CTexPushKey(w, "material_overrides");
    CTexPushInt(w, (s64)count);
    for (u32 i = 0; i < scene->numMaterialOverrides; i++)
    {
        const MaterialOverride* material = &scene->materialOverrides[i];
        if (!material->path[0]) { AX_WARN("material without a file is not saved, slot %u", material->slot); continue; }
        CTexPushKey(w, "override");
        CTexPushInt(w, (s64)material->slot);
        CTexPushStr(w, material->path);
    }
}

// the files were written when the scene was: only a .mat edited since then has to be packed again
static void LoadMaterialOverrides(Scene* scene, const SceneFileData* data, const char* scenePath, bool baked)
{
    SDL_PathInfo sceneInfo, materialInfo;
    bool hasTime = SDL_GetPathInfo(scenePath, &sceneInfo);
    for (u32 i = 0; i < data->numOverrides; i++)
    {
        u32 slot = data->overrideSlot[i];
        const char* path = data->overridePath[i];
        bool current = baked && hasTime && SDL_GetPathInfo(path, &materialInfo) && materialInfo.modify_time <= sceneInfo.modify_time;
        if (!current) { Scene_AssignMaterial(scene, slot, path); continue; }

        MaterialAsset asset;
        if (scene->numMaterialOverrides >= SCENE_MAX_MATERIAL_OVERRIDES || !Material_Load(&asset, path)) continue;
        if (!scene->materialOverrides)
            scene->materialOverrides = (MaterialOverride*)AllocZeroTLSF(SCENE_MAX_MATERIAL_OVERRIDES, sizeof(MaterialOverride));
        if (!scene->materialOverrides) { AX_WARN("no memory for material overrides"); return; }
        MaterialOverride* material = &scene->materialOverrides[scene->numMaterialOverrides++];
        *material = (MaterialOverride){ .slot = slot, .asset = asset };
        StringCopy(path, material->path, MATERIAL_PATH_SIZE);
    }
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                                  Save                                    */
/*//////////////////////////////////////////////////////////////////////////*/

static void WriteProceduralBundle(CTexWriter* w, const SceneBundle* bundle)
{
    const APrimitive* p = &bundle->meshes[0].primitives[0];
    CTexPushKey(w, "runtime");
    CTexPushInt(w, (s64)p->numVertices);
    CTexPushInt(w, (s64)p->numIndices);
    CTexPushBlob(w, "positions", p->Attributes[AAttribIdx_POSITION]  , sizeof(float3) * p->numVertices);
    CTexPushBlob(w, "texcoords", p->Attributes[AAttribIdx_TEXCOORD_0], sizeof(float2) * p->numVertices);
    CTexPushBlob(w, "normals"  , p->Attributes[AAttribIdx_NORMAL]    , sizeof(float3) * p->numVertices);
    CTexPushBlob(w, "tangents" , p->Attributes[AAttribIdx_TANGENT]   , sizeof(v128f ) * p->numVertices);
    CTexPushBlob(w, "indices"  , p->indices                          , sizeof(u32)    * p->numIndices);

    CTexPushKey(w, "runtimeImages");
    CTexPushInt(w, (s64)bundle->numImages);
    for (s32 i = 0; i < bundle->numImages; i++)
    {
        CTexPushKey(w, "runtimeImage");
        CTexPushStr(w, bundle->images[i].path);
    }
    CTexPushKey(w, "runtimeMaterials");
    CTexPushInt(w, (s64)bundle->numMaterials);
    for (s32 m = 0; m < bundle->numMaterials; m++)
    {
        const AMaterial* material = &bundle->materials[m];
        CTexPushKey(w, "runtimeMaterial");
        CTexPushInt(w, (s64)material->baseColorTexture.index);
        CTexPushInt(w, (s64)material->textures[0].index);
        CTexPushInt(w, (s64)material->metallicRoughnessTexture.index);
        CTexPushInt(w, (s64)material->metallicFactor);
        CTexPushInt(w, (s64)material->roughnessFactor);
        CTexPushInt(w, (s64)material->baseColorFactor);
        CTexPushF32(w, material->alphaCutoff);
        CTexPushInt(w, (s64)material->alphaMode);
        CTexPushInt(w, material->doubleSided ? 1 : 0);
    }
}

static bool IsEntitySaved(const Entity* entity)
{
    return (EntityGetFlags(entity) & EntityFlags_Transient) == 0;
}

static u32 CountSavedEntities(const RenderSet* set, Range range)
{
    u32 count = 0;
    for (u32 g = range.start; g < range.start + range.count; g++)
    {
        const PrimitiveGroup* group = &set->primitiveGroups[g];
        for (u32 e = 0; e < group->numEntities; e++)
            count += IsEntitySaved(&set->entities[group->entityOffset + e]);
    }
    return count;
}

static bool IsBundleSaved(const Scene* scene, const SceneBundleRef* ref)
{
    if (!ref->bundle) return false;
    if (!ref->isTransient) return true;
    const RenderSet* set = SceneBundleRef_IsSkinned(ref) ? &scene->skinnedSet : &scene->surfaceSet;
    return CountSavedEntities(set, set->bundlePrimRange[ref->renderIdx]) > 0u;
}

static u32* BuildSavedGroupRemap(const Scene* scene, RenderKind kind)
{
    const RenderSet* set = kind == RenderKind_Skinned ? &scene->skinnedSet : &scene->surfaceSet;
    u32* remap = (u32*)AllocZeroTLSF(Maxu32(set->numGroups, 1u), sizeof(u32));
    u32 next = 1u;
    for (u32 b = 0; b < scene->numBundles; b++)
    {
        const SceneBundleRef* ref = &scene->bundleRefs[b];
        if (ref->kind != kind || !IsBundleSaved(scene, ref)) continue;
        Range range = set->bundlePrimRange[ref->renderIdx];
        for (u32 g = 0; g < range.count; g++)
            remap[range.start + g] = next++;
    }
    return remap;
}

s32 SceneSerializer_Save(Scene* scene, const char* path)
{
    double startTime = TimeSinceStartup();
    TextureSystem* ts = &scene->textureSystem;
    Scene_SaveMaterials(scene); // the edited .mat files

    // dump the page atlases raw in the gpu format, the text file references them by
    // name. empty scenes (only default descriptors) skip the dumps entirely
    char atlasPath[TextureClass_Count][1024];
    s32 atlasBaked[TextureClass_Count] = { 0, 0, 0 };

    if (ts->compressed && ts->numDescriptors > SceneSer_DefaultDescriptors)
    {
        for (u32 c = 0; c < TextureClass_Count; c++)
        {
            ChangeExtAndCopy(path, kAtlasSuffix[c], atlasPath[c], sizeof(atlasPath[c]));
            atlasBaked[c] = TextureSystem_SaveBakedClass(ts, c, atlasPath[c]);
        }
    }
    else if (!ts->compressed)
        AX_WARN("texture pages are not block compressed, scene saves without page dumps");

    CTexWriter w;
    if (!CTexWriterBegin(&w, path, "scene", SCENE_FILE_VERSION)) return 0;

    CTexPushKey(&w, "sun");
    CTexPushF32(&w, g_RenderSettings.sunYaw);
    CTexPushF32(&w, g_RenderSettings.sunPitch);

    for (u32 c = 0; c < TextureClass_Count; c++)
    {
        CTexPushKey(&w, "atlas");
        CTexPushInt(&w, (s64)c);
        CTexPushInt(&w, atlasBaked[c] > 0 ? (s64)ts->classes[c].openPages : 0);
        CTexPushStr(&w, atlasBaked[c] > 0 ? GetFileName(atlasPath[c]) : "");
    }

    // bundle indices are stable handles and may contain holes; persist only the live bundles,
    // a reload re-adds them sequentially into a hole-free scene.
    u32 liveBundles = 0;
    for (u32 b = 0; b < scene->numBundles; b++)
        liveBundles += IsBundleSaved(scene, &scene->bundleRefs[b]);

    CTexPushKey(&w, "bundles");
    CTexPushInt(&w, (s64)liveBundles);
    for (u32 b = 0; b < scene->numBundles; b++)
    {
        const SceneBundleRef* ref = &scene->bundleRefs[b];
        if (!IsBundleSaved(scene, ref)) continue;
        MeshType meshType = IsBundlePrimitive(ref->bundle);
        meshType = ref->isRuntime && meshType == MeshType_Default ? MeshType_Runtime : meshType;

        CTexPushKey(&w, "bundle");
        CTexPushInt(&w, ref->kind == RenderKind_Skinned ? 1 : 0);
        CTexPushInt(&w, (s64)ref->materialOffset);
        CTexPushInt(&w, (s64)ref->bundle->numMaterials);
        CTexPushInt(&w, (s64)meshType);
        CTexPushStr(&w, ref->path);
        if (meshType == MeshType_Runtime) WriteProceduralBundle(&w, ref->bundle);
    }

    CTexPushKey(&w, "descriptors");
    CTexPushInt(&w, (s64)ts->numDescriptors);
    for (u32 i = 0; i < ts->numDescriptors; i++)
    {
        const TextureDescriptor* desc = &ts->descriptors[i];
        CTexPushKey(&w, "desc");
        CTexPushInt(&w, (s64)desc->pageIndex);
        CTexPushInt(&w, (s64)(u32)(desc->uvBias.x  * TEXTURE_PAGE_SIZE + 0.5f));
        CTexPushInt(&w, (s64)(u32)(desc->uvBias.y  * TEXTURE_PAGE_SIZE + 0.5f));
        CTexPushInt(&w, (s64)(u32)(desc->uvScale.x * TEXTURE_PAGE_SIZE + 0.5f));
        CTexPushInt(&w, (s64)(u32)(desc->uvScale.y * TEXTURE_PAGE_SIZE + 0.5f));
        CTexPushInt(&w, (s64)desc->flags);
    }

    CTexPushKey(&w, "materials");
    CTexPushInt(&w, (s64)ts->materialWatermark);
    for (u32 i = 0; i < ts->materialWatermark; i++)
    {
        const MaterialGPU* material = &ts->materials[i];
        CTexPushKey(&w, "mat");
        CTexPushInt(&w, (s64)material->albedoDescriptor);
        CTexPushInt(&w, (s64)material->normalDescriptor);
        CTexPushInt(&w, (s64)material->metallicRoughnessDescriptor);
        CTexPushInt(&w, (s64)material->flags);
        CTexPushInt(&w, (s64)material->baseColorFactor);
        CTexPushInt(&w, (s64)material->metallicRoughnessFactor);
    }

    CTexPushKey(&w, "lights");
    CTexPushInt(&w, (s64)scene->numLights);
    for (u32 i = 0; i < scene->numLights; i++)
    {
        const LightGPU* light = &scene->lights[i];
        f32 directionCone[4];
        f32 colorIntensity[4];
        LightGPU_GetDirectionCone(light, directionCone);
        LightGPU_GetColor3(light, colorIntensity);
        colorIntensity[3] = LightGPU_GetIntensity(light);
        CTexPushKey(&w, "light");
        CTexPushInt(&w, (s64)light->type);
        CTexPushInt(&w, (s64)light->flags);
        CTexPushF32s(&w, light->positionRadius, 4u);
        CTexPushF32s(&w, directionCone, 4u);
        CTexPushF32s(&w, colorIntensity, 4u);
    }

    // raw render set entities in (group, local) order, the dense layout reproduces on load.
    // rotation and scale stay in their packed forms so the round trip is exact
    for (u32 s = 0; s < 2u; s++)
    {
        const RenderSet* set = s == 0u ? &scene->surfaceSet : &scene->skinnedSet;
        Range allGroups = { 0u, set->numGroups };
        u32* remap = BuildSavedGroupRemap(scene, s == 0u ? RenderKind_Surface : RenderKind_Skinned);
        CTexPushKey(&w, "entities");
        CTexPushInt(&w, (s64)s);
        CTexPushInt(&w, (s64)CountSavedEntities(set, allGroups));

        for (u32 g = 0; g < set->numGroups; g++)
        {
            const PrimitiveGroup* group = &set->primitiveGroups[g];
            for (u32 e = 0; e < group->numEntities; e++)
            {
                const Entity* entity = &set->entities[group->entityOffset + e];
                if (!IsEntitySaved(entity)) continue;
                u32 sparseId = EntityGetSparseID(entity);
                const SparseData* sparseData = &set->sparseData[sparseId];
                AX_ALIGN(16) float position[4];
                VecStore(position, entity->position);

                CTexPushKey(&w, "ent");
                CTexPushInt(&w, (s64)remap[g]);
                CTexPushF32s(&w, position, 3u);
                CTexPushU64(&w, entity->rotation);
                CTexPushU64(&w, entity->scale);
                CTexPushInt(&w, (s64)sparseId);
                CTexPushInt(&w, (s64)EntityGetFlags(entity));
                CTexPushInt(&w, (s64)sparseData->subNodeCount);
                for (s32 i = 0; i < sparseData->subNodeCount; i++)
                    CTexPushInt(&w, set->subNodes[sparseData->subNodeOffset + i]);
                CTexPushInt(&w, (s64)sparseData->parent);
            }
        }
        DeAllocTLSF(remap);
    }

    // physics overrides: only surface entities whose body deviates from the default
    // static-mesh collider. reapplied on load once the async collider build finishes.
    const RenderSet* surfaceSet = &scene->surfaceSet;
    u32 physCount = 0;
    for (u32 g = 0; g < surfaceSet->numGroups; g++)
    {
        const PrimitiveGroup* group = &surfaceSet->primitiveGroups[g];
        for (u32 e = 0; e < group->numEntities; e++)
        {
            ScenePhysicsRecord rec;
            const Entity* entity = &surfaceSet->entities[group->entityOffset + e];
            if (!IsEntitySaved(entity)) continue;
            physCount += Physics_GetEntityOverride(scene, EntityGetSparseID(entity), &rec);
        }
    }

    CTexPushKey(&w, "physics");
    CTexPushInt(&w, (s64)physCount);
    for (u32 g = 0; g < surfaceSet->numGroups; g++)
    {
        const PrimitiveGroup* group = &surfaceSet->primitiveGroups[g];
        for (u32 e = 0; e < group->numEntities; e++)
        {
            ScenePhysicsRecord rec;
            const Entity* entity = &surfaceSet->entities[group->entityOffset + e];
            if (!IsEntitySaved(entity) || !Physics_GetEntityOverride(scene, EntityGetSparseID(entity), &rec))
                continue;
            CTexPushKey(&w, "phys");
            CTexPushInt(&w, (s64)rec.sparseIdx);
            CTexPushInt(&w, (s64)rec.bodyType);
            CTexPushInt(&w, (s64)rec.shapeType);
            CTexPushInt(&w, (s64)rec.fixedRotation);
            CTexPushF32(&w, rec.friction);
            CTexPushF32(&w, rec.restitution);
            CTexPushF32(&w, rec.density);
            CTexPushF32(&w, rec.linearDamping);
            CTexPushF32(&w, rec.angularDamping);
            CTexPushF32(&w, rec.gravityScale);
            CTexPushF32(&w, rec.sleepThreshold);
        }
    }

    // last block: files from before probes simply end before it
    CTexPushKey(&w, "probes");
    CTexPushInt(&w, (s64)scene->numProbes);
    for (u32 i = 0; i < scene->numProbes; i++)
    {
        CTexPushKey(&w, "probe");
        CTexPushF32s(&w, scene->probes[i].positionBlend, 4u);
        CTexPushF32s(&w, scene->probes[i].halfExtentsIntensity, 4u);
    }

    WriteSceneSettings(&w, scene); // after the probes, older files end before it
    WriteMaterialOverrides(&w, scene);

    if (!CTexWriterEnd(&w)) return 0;
    AX_LOG("scene saved: %s bundles=%d entities=%d lights=%d %.2fs",
           path, liveBundles, scene->surfaceSet.numEntities + scene->skinnedSet.numEntities,
           scene->numLights, TimeSinceStartup() - startTime);
    return 1;
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                                  Load                                    */
/*//////////////////////////////////////////////////////////////////////////*/

static SceneBundle* ReadProceduralBundle(CTexReader* r)
{
    if (!CTexReadLine(r, "runtime")) return NULL;
    u32 numVertex = CTexReadU32(r);
    u32 numIndex  = CTexReadU32(r);
    if (r->failed) return NULL;

    MeshBuilder builder = MeshBuilder_Create((s32)numVertex, (s32)numIndex, "RuntimeMesh");
    CTexReadBlob(r, "positions", builder.positions, sizeof(float3) * numVertex);
    CTexReadBlob(r, "texcoords", builder.texCoords, sizeof(float2) * numVertex);
    CTexReadBlob(r, "normals"  , builder.normals  , sizeof(float3) * numVertex);
    CTexReadBlob(r, "tangents" , builder.tangents , sizeof(v128f ) * numVertex);
    CTexReadBlob(r, "indices"  , builder.indices  , sizeof(u32)    * numIndex);

    SceneBundle* bundle = builder.bundle;
    u32 numImages = CTexReadCount(r, "runtimeImages", MAX_TEXTURE_DESCRIPTORS);
    for (u32 i = 0; i < numImages && CTexReadLine(r, "runtimeImage"); i++)
    {
        char imagePath[1024];
        CTexReadStr(r, imagePath, sizeof(imagePath));
        SceneBundle_AddImageFile(bundle, imagePath);
    }
    u32 numMaterials = CTexReadCount(r, "runtimeMaterials", MAX_GPU_MATERIALS);
    for (u32 m = 0; m < numMaterials && CTexReadLine(r, "runtimeMaterial"); m++)
    {
        MaterialDesc desc = MaterialDesc_Default();
        u32 index = SceneBundle_AddMaterial(bundle, &desc);
        if (index == MATERIAL_INDEX_INVALID) continue;
        AMaterial* material = &bundle->materials[index];
        material->baseColorTexture.index         = (u16)CTexReadInt(r);
        material->textures[0].index              = (u16)CTexReadInt(r);
        material->metallicRoughnessTexture.index = (u16)CTexReadInt(r);
        material->metallicFactor                 = (u16)CTexReadInt(r);
        material->roughnessFactor                = (u16)CTexReadInt(r);
        material->baseColorFactor                = CTexReadU32(r);
        material->diffuseColor                   = material->baseColorFactor;
        material->alphaCutoff                    = CTexReadF32(r);
        material->alphaMode                      = (AMaterialAlphaMode)CTexReadInt(r);
        material->doubleSided                    = CTexReadInt(r) != 0;
    }
    return bundle;
}

static s32 ParseSceneFile(const char* path, SceneFileData* data)
{
    CTexReader r;
    if (!CTexReaderOpen(&r, path, "scene", SCENE_FILE_VERSION))
    {
        AX_ERROR("scene file can't be opened: %s", path);
        CTexReaderClose(&r);
        return 0;
    }

    char baseDir[1024];
    GetBaseDir(path, baseDir);
    s32 baseLen = StringLength(baseDir);

    data->settings = RenderSettingsDefaults();
    data->ambientBoost = 2.0f;
    if (CTexReadLine(&r, "sun"))
    {
        data->settings.sunYaw   = CTexReadF32(&r);
        data->settings.sunPitch = CTexReadF32(&r);
    }

    for (u32 c = 0; c < TextureClass_Count && CTexReadLine(&r, "atlas"); c++)
    {
        char name[512];
        CTexReadU32(&r); // class index, implied by the order
        data->atlasLayers[c] = CTexReadU32(&r);
        s32 nameLen = CTexReadStr(&r, name, sizeof(name));
        data->atlasPath[c][0] = '\0';
        if (data->atlasLayers[c] > 0u && nameLen > 0 && baseLen + nameLen + 1 <= (s32)sizeof(data->atlasPath[c]))
        {
            MemCopy(data->atlasPath[c], baseDir, baseLen);
            MemCopy(data->atlasPath[c] + baseLen, name, nameLen + 1);
        }
    }

    data->numBundles        = CTexReadCount(&r, "bundles", MAX_SCENE_BUNDLES);
    data->bundlePaths       = (char*)CAllocTLSF((u64)Maxu32(data->numBundles, 1u) * 1024u);
    data->bundleSkinned     = (u32*)CAllocTLSF(Maxu32(data->numBundles, 1u) * sizeof(u32));
    data->bundleMaterialOff = (u32*)CAllocTLSF(Maxu32(data->numBundles, 1u) * sizeof(u32));
    data->runtimeBundles    = (SceneBundle**)CAllocTLSF(Maxu32(data->numBundles, 1u) * sizeof(SceneBundle*));
    for (u32 b = 0; b < data->numBundles && CTexReadLine(&r, "bundle"); b++)
    {
        data->bundleSkinned[b]     = CTexReadU32(&r);
        data->bundleMaterialOff[b] = CTexReadU32(&r);
        u32 numMaterials           = CTexReadU32(&r);
        u32 meshType               = CTexReadU32(&r); // MeshType
        char* bundlePath = data->bundlePaths + (u64)b * 1024u;
        CTexReadStr(&r, bundlePath, 1024);

        if (meshType == MeshType_Runtime)
        {
            data->runtimeBundles[b] = ReadProceduralBundle(&r);
        }
        else if (meshType > MeshType_Runtime) // unit mesh
        {
            data->runtimeBundles[b] = GetUnitPrimitive(meshType);
            if (numMaterials != (u32)data->runtimeBundles[b]->numMaterials)
                data->staleMaterials = true;
            const char* name = GetPrimitiveName(meshType);
            MemCopy(bundlePath, name, StringLength(name) + 1);
        }
        else if (bundlePath[0] == '\0')
        {
            AX_WARN("scene bundle %u has no path: %s", b, path);
            r.failed = true;
        }
    }

    data->numDescriptors = CTexReadCount(&r, "descriptors", MAX_TEXTURE_DESCRIPTORS);
    data->descriptors = (TextureDescriptor*)AllocTLSF(Maxu32(data->numDescriptors, 1u) * sizeof(TextureDescriptor));
    for (u32 i = 0; i < data->numDescriptors && CTexReadLine(&r, "desc"); i++)
    {
        TextureDescriptor* desc = &data->descriptors[i];
        desc->pageIndex = CTexReadU32(&r);
        desc->uvBias.x  = (float)CTexReadU32(&r) / (float)TEXTURE_PAGE_SIZE;
        desc->uvBias.y  = (float)CTexReadU32(&r) / (float)TEXTURE_PAGE_SIZE;
        desc->uvScale.x = (float)CTexReadU32(&r) / (float)TEXTURE_PAGE_SIZE;
        desc->uvScale.y = (float)CTexReadU32(&r) / (float)TEXTURE_PAGE_SIZE;
        desc->flags     = CTexReadU32(&r);
    }

    data->materialWatermark = CTexReadCount(&r, "materials", MAX_GPU_MATERIALS);
    data->materials = (MaterialGPU*)AllocTLSF(Maxu32(data->materialWatermark, 1u) * sizeof(MaterialGPU));
    for (u32 i = 0; i < data->materialWatermark && CTexReadLine(&r, "mat"); i++)
    {
        MaterialGPU* material = &data->materials[i];
        material->albedoDescriptor            = (u16)CTexReadU32(&r);
        material->normalDescriptor            = (u16)CTexReadU32(&r);
        material->metallicRoughnessDescriptor = (u16)CTexReadU32(&r);
        material->flags                       = (u16)CTexReadU32(&r);
        material->baseColorFactor             = CTexReadU32(&r);
        material->metallicRoughnessFactor     = CTexReadU32(&r);
    }

    data->numLights = CTexReadCount(&r, "lights", MAX_SCENE_LIGHTS);
    data->lights = (LightGPU*)AllocTLSF(Maxu32(data->numLights, 1u) * sizeof(LightGPU));
    for (u32 i = 0; i < data->numLights && CTexReadLine(&r, "light"); i++)
    {
        LightGPU* light = &data->lights[i];
        u32 type  = CTexReadU32(&r);
        u32 flags = CTexReadU32(&r);
        f32 directionCone[4];
        f32 colorIntensity[4];
        CTexReadF32s(&r, light->positionRadius, 4u);
        CTexReadF32s(&r, directionCone, 4u);
        CTexReadF32s(&r, colorIntensity, 4u);
        LightGPU_SetDirectionCone(light, directionCone);
        LightGPU_SetColor3(light, colorIntensity);
        LightGPU_SetIntensity(light, colorIntensity[3]);
        light->type = (u8)type;
        light->flags = (u8)flags;
        light->shadowIndex = LIGHT_SHADOW_INDEX_INVALID;
    }

    for (u32 s = 0; s < 2u && CTexReadLine(&r, "entities"); s++)
    {
        u32 setIdx = CTexReadU32(&r);
        u32 maxEntities = s == 1u ? MAX_ANIM_INSTANCES : MAX_ENTITY;
        data->numEntities[s] = CTexReadU32(&r);
        if (setIdx != s || data->numEntities[s] > maxEntities)
        {
            AX_WARN("scene entity set %u invalid, count %u: %s", setIdx, data->numEntities[s], path);
            data->numEntities[s] = 0u;
            r.failed = true;
            break;
        }
        data->entities[s] = (SceneEntRecord*)AllocTLSF(Maxu32(data->numEntities[s], 1u) * sizeof(SceneEntRecord));
        data->subNodes[s] = (u16*)AllocTLSF(Maxu32(data->numEntities[s], 1u) * sizeof(u16));
        u32 subNodeOffset = 0;
        for (u32 i = 0; i < data->numEntities[s] && CTexReadLine(&r, "ent"); i++)
        {
            SceneEntRecord* record = &data->entities[s][i];
            record->primGroupIdx = CTexReadU32(&r);
            CTexReadF32s(&r, record->position, 3u);
            record->rotation     = CTexReadU64(&r);
            record->scale        = CTexReadU64(&r);
            record->sparseIdx    = CTexReadU32(&r);
            record->flags        = CTexReadU32(&r);
            record->subNodeCount = CTexReadU32(&r);
            record->subNodeOffset = subNodeOffset;
            // subnodes are child entities, the whole set can't have more than its entity count
            if (subNodeOffset + record->subNodeCount > data->numEntities[s])
            {
                AX_WARN("scene entity sub nodes overflow: %s", path);
                r.failed = true;
                break;
            }
            for (u32 k = 0; k < record->subNodeCount; k++)
                data->subNodes[s][subNodeOffset++] = (u16)CTexReadU32(&r);
            record->parent = CTexReadU32(&r);
        }
    }

    data->numPhysics = CTexReadCount(&r, "physics", MAX_ENTITY);
    data->physics = (ScenePhysicsRecord*)AllocTLSF(Maxu32(data->numPhysics, 1u) * sizeof(ScenePhysicsRecord));
    for (u32 i = 0; i < data->numPhysics && CTexReadLine(&r, "phys"); i++)
    {
        ScenePhysicsRecord* rec = &data->physics[i];
        rec->sparseIdx      = CTexReadU32(&r);
        rec->bodyType       = CTexReadU32(&r);
        rec->shapeType      = CTexReadU32(&r);
        rec->fixedRotation  = CTexReadU32(&r);
        rec->friction       = CTexReadF32(&r);
        rec->restitution    = CTexReadF32(&r);
        rec->density        = CTexReadF32(&r);
        rec->linearDamping  = CTexReadF32(&r);
        rec->angularDamping = CTexReadF32(&r);
        rec->gravityScale   = CTexReadF32(&r);
        rec->sleepThreshold = CTexReadF32(&r);
    }

    // optional trailing block, older files end above
    data->numProbes = 0u;
    if (!r.failed && CTexNextLine(&r) && CTexKeyIs(&r, "probes"))
    {
        u32 count = Minu32(CTexReadU32(&r), MAX_REFLECTION_PROBES);
        for (u32 i = 0; i < count && CTexReadLine(&r, "probe"); i++)
        {
            CTexReadF32s(&r, data->probes[i].positionBlend, 4u);
            CTexReadF32s(&r, data->probes[i].halfExtentsIntensity, 4u);
            data->numProbes = i + 1u;
        }
    }

    if (!r.failed && CTexNextLine(&r) && CTexKeyIs(&r, "settings"))
    {
        ReadSceneSettings(&r, data);
        if (!r.failed && CTexNextLine(&r) && CTexKeyIs(&r, "material_overrides"))
        {
            u32 count = Minu32(CTexReadU32(&r), SCENE_MAX_MATERIAL_OVERRIDES);
            for (u32 i = 0; i < count && CTexReadLine(&r, "override"); i++)
            {
                data->overrideSlot[i] = CTexReadU32(&r);
                CTexReadStr(&r, data->overridePath[i], MATERIAL_PATH_SIZE);
                data->numOverrides = i + 1u;
            }
        }
    }

    bool ok = !r.failed;
    CTexReaderClose(&r);
    if (!ok) AX_ERROR("scene file parse failed: %s", path);
    return ok;
}

static void BuildColliderEndCallback(void* data, s32 result)
{
    Scene* scene = (Scene*)data;
    Physics_ApplyPendingOverrides(scene); // no-op when nothing was persisted
    scene->physics.ready = true;
}

void SceneFileData_Destroy(SceneFileData* data)
{
    if (PTR_VALID(data->bundlePaths))    DeAllocTLSF(data->bundlePaths);
    if (PTR_VALID(data->bundleSkinned))  DeAllocTLSF(data->bundleSkinned);
    if (PTR_VALID(data->runtimeBundles)) DeAllocTLSF(data->runtimeBundles);
    if (PTR_VALID(data->descriptors))    DeAllocTLSF(data->descriptors);
    if (PTR_VALID(data->materials))      DeAllocTLSF(data->materials);
    if (PTR_VALID(data->lights))         DeAllocTLSF(data->lights);
    MemSet(data, 0, sizeof(SceneFileData));
    DeAllocTLSF(data);
}

SceneFileData* SceneSerializer_LoadStage(const char* path)
{
    SceneFileData* data = AllocTLSFArray(SceneFileData, 1);
    MemsetZero(data, sizeof(*data));
    if (!ParseSceneFile(path, data))
    {
        SceneFileData_Destroy(data);
        return NULL;
    }

    TextureSystem_WaitDumps(); // a save may still be writing them
    bool restore = !data->staleMaterials && TextureSystem_DeviceCompressed() && data->numDescriptors >= SceneSer_DefaultDescriptors;
    for (u32 c = 0; c < TextureClass_Count && restore; c++)
        if (data->atlasLayers[c] > 0u && (data->atlasPath[c][0] == '\0' || !FileExist(data->atlasPath[c])))
            restore = false;
    data->textureMode = restore ? TextureMode_Restored : TextureMode_Stage;

    SceneBundleStage* stages = CAllocTLSFArray(SceneBundleStage, Maxu32(data->numBundles, 1u));
    data->stages = stages;
    for (u32 b = 0; b < data->numBundles; b++)
    {
        BundleDesc desc = {0};
        desc.path                = data->bundlePaths + ((u64)b * 1024u);
        desc.runtime             = PTR_VALID(data->runtimeBundles[b]) ? data->runtimeBundles[b] : NULL;
        desc.textureMode         = data->textureMode;
        desc.fixedMaterialOffset = !data->staleMaterials;
        desc.materialOffset      = data->bundleMaterialOff[b];
        SceneBundleStage_Init(&stages[b], &desc);
    }

    return data;
}

static bool SceneSerializer_LoadBundles(Scene* scene, SceneFileData* data, const char* path)
{
    SceneBundleStage* stages = data->stages;
    bool restored = false;

    if (data->textureMode == TextureMode_Restored)
    {
        const char* atlasPaths[TextureClass_Count];
        for (u32 c = 0; c < TextureClass_Count; c++)
            atlasPaths[c] = data->atlasLayers[c] > 0u ? data->atlasPath[c] : NULL;

        restored = TextureSystem_RestoreBaked(&scene->textureSystem, atlasPaths,
                                              data->descriptors, data->numDescriptors,
                                              data->materials, data->materialWatermark) != 0;
        if (restored)
        {
            scene->texturesBaked = 1;
            if (data->materialWatermark > scene->numMaterials)
                scene->numMaterials = data->materialWatermark;
        }
        else
        {
            AX_WARN("baked atlas restore failed, staging bundle images: %s", path);
            for (u32 b = 0; b < data->numBundles; b++)
                SceneBundleStage_LoadImages(&stages[b]);
        }
    }
    else AX_LOG("scene loaded through the slow path (no baked atlases): %s", path);

    bool ok = true;
    for (u32 b = 0; b < data->numBundles; b++)
    {
        if (Scene_PublishBundle(scene, &stages[b]) == INVALID_BUNDLE)
            ok = false;
    }

    DeAllocTLSF(stages);
    data->stages = NULL;
    return ok;
}

s32 SceneSerializer_Load(Scene* scene, const char* path, SceneFileData* data)
{
    double startTime = TimeSinceStartup();
    
    if (!data)
    {
        data = SceneSerializer_LoadStage(path);
        if (!data) return 0;
        ParallelFor(data->numBundles, 1u, SceneStageRange, data->stages);
    }

    if (!SceneSerializer_LoadBundles(scene, data, path))
    {
        return 0;
    }

    // entities restore straight into the render sets, records are in (group, local) order
    // so the dense layout and sparse ids come back exactly as saved
    for (u32 s = 0; s < 2u; s++)
    {
        bool isSkinned = s == 1u;
        RenderSet* set = s == 0u ? &scene->surfaceSet : &scene->skinnedSet;
        MemCopy(set->subNodes, data->subNodes[s], data->numEntities[s] * sizeof(u16));
        set->subNodeHint = 0;

        u32* primitiveCounts = (u32*)ArenaAllocGlobal(set->numGroups * sizeof(u32));
        MemSet(primitiveCounts, 0, set->numGroups * sizeof(u32));
        u32 validEntities = 0;

        for (u32 i = 0; i < data->numEntities[s]; i++)
        {
            const SceneEntRecord* record = &data->entities[s][i];
            if (record->primGroupIdx >= set->numGroups)
            {
                AX_WARN("scene entity group out of range: %d >= %d", record->primGroupIdx, set->numGroups);
                U16SetSetRange(set->subNodes, record->subNodeOffset, record->subNodeCount, 0);
                continue;
            }
            if (record->sparseIdx >= set->maxEntities)
            {
                AX_WARN("scene entity sparse id out of range: %d >= %d", record->sparseIdx, set->maxEntities);
                U16SetSetRange(set->subNodes, record->subNodeOffset, record->subNodeCount, 0);
                continue;
            }
            primitiveCounts[record->primGroupIdx]++;
            validEntities++;
        }

        u32 entityOffset = 0;
        for (u32 g = 0; g < set->numGroups; g++)
        {
            PrimitiveGroup* group = &set->primitiveGroups[g];
            group->entityOffset = entityOffset;
            u32 numEntities = primitiveCounts[g];
            group->numEntities = 0;
            entityOffset += numEntities;
        }
        set->numEntities = validEntities;
        primitiveCounts = NULL;
        ArenaPopGlobal(set->numGroups * sizeof(u32)); // primitiveCounts

        for (u32 i = 0; i < data->numEntities[s]; i++)
        {
            const SceneEntRecord* record = &data->entities[s][i];
            u32 groupIdx = record->primGroupIdx;
            if (groupIdx >= set->numGroups || record->sparseIdx >= set->maxEntities)
                continue;

            PrimitiveGroup* group = &set->primitiveGroups[groupIdx];
            u32 denseIdx = group->entityOffset + group->numEntities;
            Entity* entity = &set->entities[denseIdx];
            MemsetZero(entity, sizeof(Entity));
            group->numEntities++;
            entity->position  = Vec3Load(record->position);
            entity->rotation  = record->rotation;
            entity->scale     = record->scale;
            EntitySetSparseID(entity, record->sparseIdx);
            EntitySetPrimitiveID(entity, groupIdx);
            EntitySetFlags(entity, record->flags);

            BitsetSet(set->sparseSlots, (s32)record->sparseIdx);
            // if (set->sparseData[record->sparseIdx].id == INVALID_ENTITY || denseIdx < set->sparseData[record->sparseIdx].id)
            SparseData* sparseData = &set->sparseData[record->sparseIdx];
            sparseData->subNodeOffset = record->subNodeOffset;
            sparseData->subNodeCount = record->subNodeCount;
            sparseData->parent = (u16)record->parent;
            sparseData->id = denseIdx;

            if (isSkinned)
            {
                u32 bundleIdx = Scene_FindBundleForRenderGroup(scene, RenderKind_Skinned, groupIdx);
                if (bundleIdx != INVALID_BUNDLE)
                {
                    GPUAnimationInstance instance;
                    instance.Idx8x4     = Scene_DefaultAnimation(scene, bundleIdx);
                    instance.ratioUnorm16x4[0] = 0;
                    instance.weightsUnorm8x4  = 255;
                    instance.neckSpineSnorm8x4 = 0;
                    instance.armSnorm8x4 = 0;
                    instance.footIkSnorm8x4 = 0;
                    MemSet(instance.activeBoneBitset, 0, sizeof(u32) * 9);
                    AnimationSystem_SetInstance(&scene->animSystem, record->sparseIdx, instance);
                }
            }
        }
        RenderSet_Validate(set, isSkinned ? "load skinned" : "load surface");
    }

    if (data->numLights > 0)
        MemCopy(scene->lights, data->lights, data->numLights * sizeof(LightGPU));
    scene->numLights = data->numLights;
    if (data->numProbes) MemCopy(scene->probes, data->probes, data->numProbes * sizeof(ReflectionProbeGPU));
    scene->numProbes = data->numProbes;
    HandleList_Reset(&scene->lightHandles, scene->numLights);
    HandleList_Reset(&scene->probeHandles, scene->numProbes);
    RendererInvalidateReflectionProbes(); // same positions in another scene still need new captures

    if (!sSceneSettingsFrozen) SceneSettings_Copy(&g_RenderSettings, &data->settings);
    else
    {
        g_RenderSettings.sunYaw   = data->settings.sunYaw;
        g_RenderSettings.sunPitch = data->settings.sunPitch;
    }
    scene->ambientBoost = data->ambientBoost;
    scene->renderDataDirty = 1;

    if (scene->physics.pending) DeAllocTLSF(scene->physics.pending);
    scene->physics.pending = NULL;
    scene->physics.numPending = 0;
    if (data->numPhysics > 0)
    {
        scene->physics.pending = AllocTLSFArray(ScenePhysicsRecord, data->numPhysics);
        if (scene->physics.pending)
        {
            MemCopy(scene->physics.pending, data->physics, data->numPhysics * sizeof(ScenePhysicsRecord));
            scene->physics.numPending = data->numPhysics;
        }
    }

    scene->physics.ready = false;
    // every mesh instance is static for now: give each a static rigid body with a triangle collider
    Physics_BuildStaticCollidersAsync(scene, BuildColliderEndCallback);

    LoadMaterialOverrides(scene, data, path, scene->texturesBaked != 0);

    AX_LOG("scene loaded: %s bundles=%d entities=%d lights=%d baked=%d %.2fs",
           path, scene->numBundles, scene->surfaceSet.numEntities + scene->skinnedSet.numEntities,
           scene->numLights, scene->texturesBaked, TimeSinceStartup() - startTime);
    
    SceneFileData_Destroy(data);
    return 1;
}
