// .mat assets and the material slots of a scene that use them (Include/Material.h)
#include "Include/Material.h"
#include "Include/Scene.h"
#include "Include/RenderSet.h"
#include "Include/SceneBundleCache.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/TextureSystem.h"
#include "Include/GLTFParser.h"
#include "Include/CTex.h"
#include "Include/Algorithm.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Math/Bitpack.h"

#include <SDL3/SDL_stdinc.h>

#define MATERIAL_FILE_VERSION 1
#define MATERIAL_NO_TEXTURE   0xFFFFu

static const AMaterialAlphaMode kAlphaModes[MaterialAlpha_Count] = {
    [MaterialAlpha_Opaque]      = AMaterialAlphaMode_Opaque,
    [MaterialAlpha_Mask]        = AMaterialAlphaMode_Mask,
    [MaterialAlpha_MaskAllLods] = AMaterialAlphaMode_MaskAllLods,
    [MaterialAlpha_Blend]       = AMaterialAlphaMode_Blend
};

MaterialAsset Material_Default(void)
{
    MaterialAsset m = {0};
    m.baseColor[0] = m.baseColor[1] = m.baseColor[2] = m.baseColor[3] = 1.0f;
    m.roughness = 1.0f;
    m.alphaCutoff = 0.5f;
    return m;
}

bool Material_Save(const MaterialAsset* material, const char* path)
{
    CTexWriter w;
    if (!CTexWriterBegin(&w, path, "material", MATERIAL_FILE_VERSION)) return false;
    CTexPushKey(&w, "albedo");             CTexPushStr(&w, material->albedo);
    CTexPushKey(&w, "normal");             CTexPushStr(&w, material->normal);
    CTexPushKey(&w, "metallic_roughness"); CTexPushStr(&w, material->metallicRoughness);
    CTexPushKey(&w, "base_color");         CTexPushF32s(&w, material->baseColor, 4u);
    CTexPushKey(&w, "metallic");           CTexPushF32(&w, material->metallic);
    CTexPushKey(&w, "roughness");          CTexPushF32(&w, material->roughness);
    CTexPushKey(&w, "alpha_cutoff");       CTexPushF32(&w, material->alphaCutoff);
    CTexPushKey(&w, "alpha_mode");         CTexPushInt(&w, (s64)material->alphaMode);
    return CTexWriterEnd(&w);
}

bool Material_Load(MaterialAsset* material, const char* path)
{
    CTexReader r;
    if (!CTexReaderOpen(&r, path, "material", MATERIAL_FILE_VERSION))
    {
        AX_WARN("material can't be opened: %s", path);
        CTexReaderClose(&r);
        return false;
    }
    *material = Material_Default();
    while (CTexNextLine(&r))
    {
             if (CTexKeyIs(&r, "albedo"))             CTexReadStr(&r, material->albedo, MATERIAL_PATH_SIZE);
        else if (CTexKeyIs(&r, "normal"))             CTexReadStr(&r, material->normal, MATERIAL_PATH_SIZE);
        else if (CTexKeyIs(&r, "metallic_roughness")) CTexReadStr(&r, material->metallicRoughness, MATERIAL_PATH_SIZE);
        else if (CTexKeyIs(&r, "base_color"))         CTexReadF32s(&r, material->baseColor, 4u);
        else if (CTexKeyIs(&r, "metallic"))           material->metallic = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "roughness"))          material->roughness = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "alpha_cutoff"))       material->alphaCutoff = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "alpha_mode"))         material->alphaMode = Minu32(CTexReadU32(&r), MaterialAlpha_Count - 1u);
        else AX_WARN("material unknown key '%s': %s", r.key, path);
    }
    bool ok = !r.failed;
    CTexReaderClose(&r);
    if (!ok) AX_WARN("material partially read: %s", path);
    return ok;
}

// the bundle whose material range holds the slot
static const SceneBundleRef* SlotOwner(Scene* scene, u32 slot, u32* local)
{
    for (u32 i = 0; i < scene->numBundles; i++)
    {
        const SceneBundleRef* ref = &scene->bundleRefs[i];
        if (!ref->bundle || ref->bundle->numMaterials <= 0) continue;
        if (slot < ref->materialOffset || slot >= ref->materialOffset + (u32)ref->bundle->numMaterials) continue;
        *local = slot - ref->materialOffset;
        return ref;
    }
    return NULL;
}

MaterialOverride* Scene_FindMaterialOverride(Scene* scene, u32 slot)
{
    for (u32 i = 0; i < scene->numMaterialOverrides; i++)
        if (scene->materialOverrides[i].slot == slot) return &scene->materialOverrides[i];
    return NULL;
}

static void CopyImagePath(const SceneBundle* bundle, u32 textureIndex, char out[MATERIAL_PATH_SIZE])
{
    out[0] = '\0';
    if (textureIndex >= (u32)bundle->numTextures) return;
    s32 image = bundle->textures[textureIndex].source;
    if (image < 0 || image >= bundle->numImages || !bundle->images[image].path) return;
    StringCopy(bundle->images[image].path, out, MATERIAL_PATH_SIZE);
}

bool Scene_GetMaterial(Scene* scene, u32 slot, MaterialAsset* out)
{
    const MaterialOverride* found = Scene_FindMaterialOverride(scene, slot);
    if (found) { *out = found->asset; return true; }

    u32 local;
    const SceneBundleRef* ref = SlotOwner(scene, slot, &local);
    if (!ref) return false;
    const AMaterial* src = &ref->bundle->materials[local];
    *out = Material_Default();
    CopyImagePath(ref->bundle, src->baseColorTexture.index, out->albedo);
    CopyImagePath(ref->bundle, src->textures[0].index, out->normal);
    CopyImagePath(ref->bundle, src->metallicRoughnessTexture.index, out->metallicRoughness);
    u32 color = src->baseColorFactor;
    for (u32 i = 0; i < 4u; i++) out->baseColor[i] = (f32)((color >> (i * 8u)) & 0xFFu) * (1.0f / 255.0f);
    out->metallic    = (f32)src->metallicFactor * (1.0f / 65535.0f);
    out->roughness   = (f32)src->roughnessFactor * (1.0f / 65535.0f);
    out->alphaCutoff = src->alphaCutoff;
    for (u32 i = 0; i < MaterialAlpha_Count; i++)
        if (kAlphaModes[i] == src->alphaMode) out->alphaMode = i;
    return true;
}

static u32 PackColor(const f32 color[4])
{
    u32 packed = 0u;
    for (u32 i = 0; i < 4u; i++) packed |= (u32)(Saturatef32(color[i]) * 255.0f + 0.5f) << (i * 8u);
    return packed;
}

// transparency is a flag of each entity, which the draw lists are built from
static void SetSlotBlend(Scene* scene, u32 slot, bool blend)
{
    RenderSet* set = &scene->surfaceSet;
    for (u32 g = 0; g < set->numGroups; g++)
    {
        const PrimitiveGroup* group = &set->primitiveGroups[g];
        if (group->materialIndex != slot) continue;
        for (u32 e = 0; e < group->numEntities; e++)
        {
            Entity* entity = &set->entities[group->entityOffset + e];
            u32 flags = EntityGetFlags(entity);
            u32 wanted = blend ? flags | EntityFlags_Transparent : flags & ~(u32)EntityFlags_Transparent;
            if (wanted == flags) continue;
            EntitySetFlags(entity, (EntityFlags)wanted);
            scene->renderDataDirty = 1;
        }
    }
}

void Scene_ApplyMaterialBlend(Scene* scene)
{
    for (u32 i = 0; i < scene->numMaterialOverrides; i++)
        SetSlotBlend(scene, scene->materialOverrides[i].slot, scene->materialOverrides[i].asset.alphaMode == MaterialAlpha_Blend);
}

// factors straight into the gpu slot, the textures stay
static void WriteFactors(Scene* scene, u32 slot, const MaterialAsset* asset)
{
    TextureSystem* ts = &scene->textureSystem;
    MaterialGPU* dst = &ts->materials[slot];
    u32 flags = ((u32)(Saturatef32(asset->alphaCutoff) * 255.0f + 0.5f) << MATERIAL_ALPHA_CUTOFF_SHIFT) & MATERIAL_ALPHA_CUTOFF_MASK;
    if (asset->alphaMode == MaterialAlpha_Mask || asset->alphaMode == MaterialAlpha_MaskAllLods) flags |= MATERIAL_FLAG_ALPHA_MASK;
    if (asset->alphaMode == MaterialAlpha_MaskAllLods) flags |= MATERIAL_FLAG_ALPHA_ALL_LODS;
    dst->flags = flags;
    dst->baseColorFactor = PackColor(asset->baseColor);
    dst->metallicRoughnessFactor = ((u32)PackUnorm16(Saturatef32(asset->metallic)) << 16u) | PackUnorm16(Saturatef32(asset->roughness));
    UpdateGPUBuffer(ts->materialBuffer, dst, sizeof(MaterialGPU), slot * sizeof(MaterialGPU));
    SetSlotBlend(scene, slot, asset->alphaMode == MaterialAlpha_Blend);
}

// a one material bundle of the asset's images, so they load and pack like any model's
typedef struct AssetBundle_
{
    AImage images[3];
    ATexture textures[3];
    AMaterial material;
    SceneBundle bundle;
} AssetBundle;

static void BuildAssetBundle(const MaterialAsset* asset, AssetBundle* out)
{
    const char* paths[3] = { asset->albedo, asset->normal, asset->metallicRoughness };
    MemSet(out, 0, sizeof(*out));
    u32 numImages = 0u;
    u16 textureOf[3];
    for (u32 i = 0; i < 3u; i++)
    {
        textureOf[i] = MATERIAL_NO_TEXTURE;
        if (!paths[i][0]) continue;
        if (!SceneBundle_HasImage(paths[i], (int)i)) { AX_WARN("material texture missing: %s", paths[i]); continue; }
        out->images[numImages].path = (char*)paths[i];
        out->images[numImages].bufferViewIndex = -1;
        out->textures[numImages].source = (s32)numImages;
        textureOf[i] = (u16)numImages++;
    }

    AMaterial* material = &out->material;
    material->baseColorTexture.index         = textureOf[0];
    material->textures[0].index              = textureOf[1];
    material->metallicRoughnessTexture.index = textureOf[2];
    material->textures[1].index = material->textures[2].index = material->specularTexture.index = MATERIAL_NO_TEXTURE;

    out->bundle.images = out->images;
    out->bundle.textures = out->textures;
    out->bundle.materials = material;
    out->bundle.numImages = (s32)numImages;
    out->bundle.numTextures = (s32)numImages;
    out->bundle.numMaterials = 1;
}

void Material_CompressTextures(const MaterialAsset* asset)
{
    AssetBundle built;
    BuildAssetBundle(asset, &built);
    RuntimeBundleImages_Bake(&built.bundle);
}

static bool PackSlot(Scene* scene, u32 slot, const MaterialAsset* asset)
{
    // out of pages: the repack packs every override again, this one included
    if (TextureSystem_NeedsRepack(&scene->textureSystem) && Scene_FindMaterialOverride(scene, slot))
        return Scene_RepackTextures(scene) != 0;

    AssetBundle built;
    BuildAssetBundle(asset, &built);
    u32 numImages = (u32)built.bundle.numImages;
    Texture staging[3] = {0};
    if (numImages && !RuntimeBundleImages_Load(&built.bundle, staging))
    {
        AX_WARN("material textures failed to load");
        TextureSystem_ReleaseTextures(staging, numImages);
        return false;
    }
    TextureSystem_RemoveBundle(&scene->textureSystem, &built.bundle, slot); // lets go of the slot's old textures
    bool ok = TextureSystem_AppendBundle(&scene->textureSystem, &built.bundle, staging, slot) != 0;
    TextureSystem_ReleaseTextures(staging, numImages);
    if (ok) WriteFactors(scene, slot, asset);
    return ok;
}

bool Scene_SetMaterial(Scene* scene, u32 slot, const MaterialAsset* asset, const char* path, bool textures)
{
    u32 local;
    if (!SlotOwner(scene, slot, &local)) { AX_WARN("no material at slot %u", slot); return false; }

    // packing compresses images it has not seen: only when the files differ from what the slot shows
    MaterialAsset before;
    if (textures && Scene_GetMaterial(scene, slot, &before))
        textures = SDL_strcmp(before.albedo, asset->albedo) != 0 || SDL_strcmp(before.normal, asset->normal) != 0 ||
                   SDL_strcmp(before.metallicRoughness, asset->metallicRoughness) != 0;

    MaterialOverride* found = Scene_FindMaterialOverride(scene, slot);
    if (!found)
    {
        if (scene->numMaterialOverrides >= SCENE_MAX_MATERIAL_OVERRIDES) { AX_WARN("too many material overrides"); return false; }
        if (!scene->materialOverrides)
            scene->materialOverrides = (MaterialOverride*)AllocZeroTLSF(SCENE_MAX_MATERIAL_OVERRIDES, sizeof(MaterialOverride));
        if (!scene->materialOverrides) { AX_WARN("no memory for material overrides"); return false; }
        found = &scene->materialOverrides[scene->numMaterialOverrides++];
        MemSet(found, 0, sizeof(*found));
        found->slot = slot;
    }
    if (path && path != found->path) StringCopy(path, found->path, MATERIAL_PATH_SIZE);
    found->asset = *asset;
    found->dirty = true;

    // slots that share the file change together
    for (u32 i = 0; i < scene->numMaterialOverrides; i++)
    {
        MaterialOverride* other = &scene->materialOverrides[i];
        bool shares = other == found || (found->path[0] && SDL_strcmp(other->path, found->path) == 0);
        if (!shares) continue;
        other->asset = *asset;
        other->dirty = true;
        if (!textures) WriteFactors(scene, other->slot, asset);
        else if (!PackSlot(scene, other->slot, asset)) return false;
    }
    return true;
}

bool Scene_AssignMaterial(Scene* scene, u32 slot, const char* path)
{
    MaterialAsset asset;
    if (!Material_Load(&asset, path)) return false;
    MaterialOverride* found = Scene_FindMaterialOverride(scene, slot);
    if (found) found->path[0] = '\0'; // don't carry the loaded values over to the old file's other users
    if (!Scene_SetMaterial(scene, slot, &asset, path, true)) return false;
    Scene_FindMaterialOverride(scene, slot)->dirty = false;
    return true;
}

static void RemoveOverride(Scene* scene, MaterialOverride* found)
{
    *found = scene->materialOverrides[--scene->numMaterialOverrides];
}

void Scene_ResetMaterial(Scene* scene, u32 slot)
{
    MaterialOverride* found = Scene_FindMaterialOverride(scene, slot);
    if (!found) return;
    RemoveOverride(scene, found);
    MaterialAsset own;
    if (Scene_GetMaterial(scene, slot, &own)) PackSlot(scene, slot, &own);
}

void Scene_SaveMaterials(Scene* scene)
{
    for (u32 i = 0; i < scene->numMaterialOverrides; i++)
    {
        MaterialOverride* material = &scene->materialOverrides[i];
        if (!material->dirty || !material->path[0]) continue;
        EnsurePath(material->path);
        if (Material_Save(&material->asset, material->path)) material->dirty = false;
        else AX_WARN("material not saved: %s", material->path);
    }
}

void Scene_ReapplyMaterials(Scene* scene)
{
    for (u32 i = 0; i < scene->numMaterialOverrides; i++)
        PackSlot(scene, scene->materialOverrides[i].slot, &scene->materialOverrides[i].asset);
}

void Scene_DropMaterials(Scene* scene, u32 first, u32 count)
{
    for (u32 i = scene->numMaterialOverrides; i-- > 0u;)
        if (scene->materialOverrides[i].slot >= first && scene->materialOverrides[i].slot < first + count)
            RemoveOverride(scene, &scene->materialOverrides[i]);
}
