#ifndef SCENE_SERIALIZER_H
#define SCENE_SERIALIZER_H

#include "SceneBundleCache.h"
#include "Rendering.h"
#include "Material.h"

#if defined(__cplusplus)
extern "C" {
#endif

// one serialized render set entity, packed transform forms round trip exactly
typedef struct SceneEntRecord_
{
    u64   rotation;
    u64   scale;
    float position[3];
    u32   primGroupIdx;
    u32   sparseIdx;
    u32   flags;
    u32   parent;
    u32   subNodeOffset;
    u32   subNodeCount;
} SceneEntRecord;

// internal no need to know its content
// lifetime ends after scene load
struct SceneFileData_
{
    RenderSettings settings;     // the scene settings fields, defaults where the file has none
    f32            ambientBoost;
    u32  numOverrides;               // material overrides: slot and .mat path
    u32  overrideSlot[SCENE_MAX_MATERIAL_OVERRIDES];
    char overridePath[SCENE_MAX_MATERIAL_OVERRIDES][MATERIAL_PATH_SIZE];
    u32 atlasLayers[TextureClass_Count];
    char atlasPath[TextureClass_Count][1024];
    SceneBundleStage* stages;
    TextureMode       textureMode;
    bool              staleMaterials;

    u32           numBundles;
    char*         bundlePaths;       // numBundles * 1024
    u32*          bundleSkinned;
    u32*          bundleMaterialOff;
    SceneBundle** runtimeBundles;

    TextureDescriptor* descriptors;
    u32 numDescriptors;

    MaterialGPU* materials;
    u32 materialWatermark;

    LightGPU* lights;
    u32 numLights;
    ReflectionProbeGPU probes[MAX_REFLECTION_PROBES];
    u32 numProbes;

    SceneEntRecord* entities[2]; // 0 surface, 1 skinned
    u32 numEntities[2];

    ScenePhysicsRecord* physics; // surface entities that override the default collider
    u32 numPhysics;
    u16* subNodes[2];
};

// the part of RenderSettings that belongs to a scene (sun, sky, ambient, weather, fog look, exposure, wind) and is
// saved in the .scene file. everything else is the player's graphics settings
void SceneSettings_Copy(RenderSettings* dst, const RenderSettings* src);
// default scene settings into g_RenderSettings and the scene
void SceneSettings_Reset(Scene* scene);
// a benchmark fixes the sky: scene loads leave everything but the sun angles alone
void SceneSettings_Freeze(void);

// writes the scene as a line separated .scene text file describing its .abm bundles,
// spawns, lights, sun and texture tables, plus the texture pages baked next to it as
// .basis texture 2d arrays with mips: <name>_albedo.basis, <name>_normal.basis,
// <name>_mr.basis. out: 0 on failure
s32 SceneSerializer_Save(Scene* scene, const char* path);

// thread safe function can be called async. after this call SceneSerializer_Load
SceneFileData* SceneSerializer_LoadStage(const char* path);

// in case SceneSerializer_LoadStage fail, otherwise no need to destroy
void SceneFileData_Destroy(SceneFileData* data);

// loads a .scene file into a freshly initialized empty scene. when the baked atlases
// are usable the texture system restores from them directly (no per image packing),
// otherwise every bundle appends through the normal path. out: 0 on failure
// data: can be null, or retrive from SceneSerializer_LoadStage
s32 SceneSerializer_Load(Scene* scene, const char* path, SceneFileData* data);

#if defined(__cplusplus)
}
#endif

#endif // SCENE_SERIALIZER_H
