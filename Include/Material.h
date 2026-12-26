#ifndef CENGINE_MATERIAL_H
#define CENGINE_MATERIAL_H

// material assets (.mat): textures and factors that replace what a model's own material says, assigned to a
// material slot of a scene and saved with it

#include "Common.h"

#if defined(__cplusplus)
extern "C" {
#endif

struct Scene_;

#define MATERIAL_PATH_SIZE           192u
#define SCENE_MAX_MATERIAL_OVERRIDES 128u

// Blend: see through by base color alpha, surface meshes only
enum { MaterialAlpha_Opaque, MaterialAlpha_Mask, MaterialAlpha_MaskAllLods, MaterialAlpha_Blend, MaterialAlpha_Count };

typedef struct MaterialAsset_
{
    char albedo[MATERIAL_PATH_SIZE]; // image files, empty: the default texture
    char normal[MATERIAL_PATH_SIZE];
    char metallicRoughness[MATERIAL_PATH_SIZE];
    f32  baseColor[4];
    f32  metallic, roughness;
    f32  alphaCutoff;
    u32  alphaMode; // MaterialAlpha_
} MaterialAsset;

typedef struct MaterialOverride_
{
    u32  slot;  // gpu material slot of the scene
    bool dirty; // the asset differs from its file, the next scene save writes it
    char path[MATERIAL_PATH_SIZE];
    MaterialAsset asset;
} MaterialOverride;

MaterialAsset Material_Default(void);
bool Material_Save(const MaterialAsset* material, const char* path);
bool Material_Load(MaterialAsset* material, const char* path);

// NULL: the slot shows the model's own material
MaterialOverride* Scene_FindMaterialOverride(struct Scene_* scene, u32 slot);
// what the slot shows now: its override, else the material of the bundle that owns it
bool Scene_GetMaterial(struct Scene_* scene, u32 slot, MaterialAsset* out);
// replaces the slot's material. textures: the image paths changed, they are packed again (a new image is
// compressed first, which takes a moment), else only the factors are written. path NULL keeps the current one
bool Scene_SetMaterial(struct Scene_* scene, u32 slot, const MaterialAsset* material, const char* path, bool textures);
// compresses the asset's images into the runtime cache ahead of Scene_SetMaterial, which is then quick.
// thread safe, takes seconds for large images
void Material_CompressTextures(const MaterialAsset* material);
// loads the .mat file and assigns it
bool Scene_AssignMaterial(struct Scene_* scene, u32 slot, const char* path);
// back to the model's own material
void Scene_ResetMaterial(struct Scene_* scene, u32 slot);
// writes the edited material files, before a scene save
void Scene_SaveMaterials(struct Scene_* scene);
// packs every override again, after the texture pages were rebuilt
void Scene_ReapplyMaterials(struct Scene_* scene);
// entities spawned after a material was set start with the model's transparency, this gives them the override's
void Scene_ApplyMaterialBlend(struct Scene_* scene);
// overrides of slots [first, first + count) are dropped, their bundle is going away
void Scene_DropMaterials(struct Scene_* scene, u32 first, u32 count);

#if defined(__cplusplus)
}
#endif

#endif // CENGINE_MATERIAL_H
