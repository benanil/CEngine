// material editing: the material section of the scene window, the material window (a .mat file or a slot of the
// scene), their texture picker, and materials dropped on objects
#include "EditorInternal.h"
#include "AssetBrowser.h"
#include "MaterialPreview.h"
#include "Include/UIWindow.h"
#include "Include/UIRenderer.h"
#include "Include/DragDrop.h"
#include "Include/Scene.h"
#include "Include/Material.h"
#include "Include/Terrain.h"
#include "Include/Camera.h"
#include "Include/Raycast.h"
#include "Include/FileSystem.h"
#include "Include/Platform.h"
#include "Include/Random.h"
#include "Include/Algorithm.h"

#include <SDL3/SDL.h>

#define MATERIAL_FOLDER "Assets/Materials"
#define MATERIAL_IMAGES ".png;.jpg;.jpeg;.tga;.bmp"
#define MATERIAL_DOUBLE_CLICK_SECONDS 0.4f

// what is being edited
typedef struct MaterialTarget_
{
    bool isSlot, isFoliage;
    u32  slot;                     // of the active scene, the type of a foliage target
    u32  local;                    // material of a foliage type
    char* strings[3];              // plain image paths someone else owns, all NULL for a material
    char path[MATERIAL_PATH_SIZE]; // the .mat file when not a slot
} MaterialTarget;

// what the file picker is open for
typedef enum MaterialPick_
{
    MaterialPick_Albedo,
    MaterialPick_Normal,
    MaterialPick_MetallicRoughness,
    MaterialPick_Load,
    MaterialPick_SaveAs
} MaterialPick;

// new images compress on a thread, the target changes when it is done
typedef struct MaterialJob_
{
    SDL_Thread* thread;
    SDL_AtomicInt done;
    MaterialAsset asset;
    MaterialTarget target;
    char assign[MATERIAL_PATH_SIZE]; // .mat to assign to the slot, empty: the asset itself
    char scene[512];                 // a slot result is dropped when another scene was opened meanwhile
} MaterialJob;

// the sphere of one view, the last made one stays while the next one renders
typedef struct MaterialSphere_
{
    MaterialAsset shown;
    bool hasShown;
} MaterialSphere;

typedef struct MaterialEditor_
{
    bool sectionOpen;
    u32  local;    // material of the selected bundle
    u32  groupIdx; // selection it was chosen for
    MaterialSphere sectionSphere, windowSphere;
    f32  sphereClickTime;

    bool windowOpen, windowDirty;
    MaterialTarget window;
    MaterialAsset windowAsset; // of a file target
    char windowScene[512];     // of a slot target

    bool pickerOpen;
    u32  pick;
    MaterialTarget pickTarget;
    AssetBrowser picker;

    MaterialJob job, queued; // one compresses at a time, the newest request waits
    bool hasQueued;
} MaterialEditor;

static MaterialEditor gMaterialUI = { .sectionOpen = true };

static int CompressThread(void* userData)
{
    MaterialJob* job = (MaterialJob*)userData;
    Material_CompressTextures(&job->asset);
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

static void StartQueuedJob(void)
{
    MaterialJob* job = &gMaterialUI.job;
    if (job->thread || !gMaterialUI.hasQueued) return;
    *job = gMaterialUI.queued;
    gMaterialUI.hasQueued = false;
    SDL_SetAtomicInt(&job->done, 0);
    job->thread = SDL_CreateThread(CompressThread, "MaterialCompress", job);
    if (!job->thread) AX_WARN("material compress thread failed");
}

static void QueueTextures(const MaterialAsset* asset, const MaterialTarget* target, const char* assign)
{
    MaterialJob* next = &gMaterialUI.queued;
    MemsetZero(next, sizeof(*next));
    next->asset = *asset;
    next->target = *target;
    SDL_strlcpy(next->assign, assign ? assign : "", sizeof(next->assign));
    SDL_strlcpy(next->scene, Scene_GetActivePath(), sizeof(next->scene));
    gMaterialUI.hasQueued = true;
    StartQueuedJob();
}

// the first override of the scene that uses the file, a change to it reaches the others
static const MaterialOverride* OverrideOfFile(const Scene* scene, const char* path)
{
    for (u32 i = 0u; i < scene->numMaterialOverrides; i++)
        if (SDL_strcmp(scene->materialOverrides[i].path, path) == 0) return &scene->materialOverrides[i];
    return NULL;
}

static void ApplyToScene(Scene* scene, const MaterialTarget* target, const MaterialAsset* asset, bool textures)
{
    if (target->isSlot) { Scene_SetMaterial(scene, target->slot, asset, NULL, textures); return; }
    const MaterialOverride* used = OverrideOfFile(scene, target->path);
    if (used) Scene_SetMaterial(scene, used->slot, asset, NULL, textures);
}

static void FinishJob(Scene* scene)
{
    MaterialJob* job = &gMaterialUI.job;
    if (!job->thread || !SDL_GetAtomicInt(&job->done)) return;
    SDL_WaitThread(job->thread, NULL);
    job->thread = NULL;
    bool sameScene = SDL_strcmp(job->scene, Scene_GetActivePath()) == 0;
    if (job->target.isFoliage) Foliage_SetMaterial(job->target.slot, job->target.local, job->assign);
    else if (scene && (sameScene || !job->target.isSlot))
    {
        if (job->assign[0]) Scene_AssignMaterial(scene, job->target.slot, job->assign);
        else ApplyToScene(scene, &job->target, &job->asset, true);
    }
    StartQueuedJob();
}

static void AssignFile(u32 slot, const char* path)
{
    MaterialAsset loaded;
    if (!Material_Load(&loaded, path)) return;
    MaterialTarget target = { .isSlot = true, .slot = slot };
    QueueTextures(&loaded, &target, path);
}

void MaterialAssignFoliage(u32 type, u32 local, const char* path)
{
    MaterialAsset loaded;
    if (!Material_Load(&loaded, path)) return;
    MaterialTarget target = { .isFoliage = true, .slot = type, .local = local };
    QueueTextures(&loaded, &target, path);
}

//------------------------------------------------------------------------
// the window

static bool OpenWindow(const MaterialTarget* target)
{
    if (!target->isSlot && !Material_Load(&gMaterialUI.windowAsset, target->path)) return false;
    gMaterialUI.window = *target;
    gMaterialUI.windowOpen = true;
    gMaterialUI.windowDirty = false;
    gMaterialUI.windowSphere.hasShown = false;
    SDL_strlcpy(gMaterialUI.windowScene, Scene_GetActivePath(), sizeof(gMaterialUI.windowScene));
    return true;
}

void MaterialWindowOpen(const char* path)
{
    MaterialTarget target = {0};
    SDL_strlcpy(target.path, path, sizeof(target.path));
    OpenWindow(&target);
}

// the file is written once the mouse is up, not on every step of a slider
static void SaveWindowFile(Scene* scene)
{
    if (!gMaterialUI.windowDirty || gMaterialUI.window.isSlot || GetMouseDown(MouseButton_Left)) return;
    gMaterialUI.windowDirty = false;
    if (!Material_Save(&gMaterialUI.windowAsset, gMaterialUI.window.path)) { AX_WARN("material not saved: %s", gMaterialUI.window.path); return; }
    Foliage_RefreshMaterial(gMaterialUI.window.path);
    if (!scene) return;
    for (u32 i = 0u; i < scene->numMaterialOverrides; i++)
        if (SDL_strcmp(scene->materialOverrides[i].path, gMaterialUI.window.path) == 0) scene->materialOverrides[i].dirty = false;
}

//------------------------------------------------------------------------
// shared widgets

static void PickFile(u32 pick, const MaterialTarget* target)
{
    bool material = pick >= MaterialPick_Load;
    static const char* const titles[] = { "Pick albedo", "Pick normal map", "Pick metallic roughness", "Load material", "Save material as" };
    if (material) CreateFolder(MATERIAL_FOLDER);
    AssetBrowser* picker = &gMaterialUI.picker;
    AssetBrowserInit(picker, 100u, titles[pick], material ? MATERIAL_FOLDER : "Assets");
    picker->pickMode = pick == MaterialPick_SaveAs ? AssetPick_Save : AssetPick_Open;
    SDL_strlcpy(picker->filter, material ? ".mat" : MATERIAL_IMAGES, sizeof(picker->filter));
    if (pick == MaterialPick_SaveAs) SDL_strlcpy(picker->nameInput, "material.mat", sizeof(picker->nameInput));
    gMaterialUI.pick = pick;
    gMaterialUI.pickTarget = *target;
    gMaterialUI.pickerOpen = true;
}

static char* TexturePath(MaterialAsset* asset, u32 which)
{
    char* paths[3] = { asset->albedo, asset->normal, asset->metallicRoughness };
    return paths[which];
}

// out: true when the sphere was double clicked. a .mat dropped on it goes to dropped
static bool DrawSphere(Clay_ElementId id, MaterialSphere* view, const MaterialAsset* asset, const char** dropped)
{
    // asked for again every frame, an image that is not asked for may be given to another material
    UIImageData* image = MaterialPreview_Get(asset, false);
    if (image) { view->shown = *asset; view->hasShown = true; }
    else if (view->hasShown) image = MaterialPreview_Get(&view->shown, false);

    bool doubleClicked = false;
    bool hover = DragDrop_Hovering(id, ".mat");
    CLAY(id, {
        .layout = { .sizing = { CLAY_SIZING_FIXED(128.0f), CLAY_SIZING_FIXED(128.0f) } },
        .image = { .imageData = image },
        .border = { .color = UIGetClayColor(hover ? UIColor_SelectedBorder : UIColor_Border), .width = CLAY_BORDER_OUTSIDE(hover ? 2 : 1) }
    }) {
        if (UIClicked())
        {
            f32 now = TimeSinceStartup();
            doubleClicked = now - gMaterialUI.sphereClickTime < MATERIAL_DOUBLE_CLICK_SECONDS;
            gMaterialUI.sphereClickTime = doubleClicked ? -10.0f : now;
        }
    }
    *dropped = DragDrop_Accept(id, ".mat");
    return doubleClicked;
}

// an image dropped from outside the project is copied in, a material never points out of it
static void UseImage(const char* file, char out[MATERIAL_PATH_SIZE])
{
    if (SDL_strncasecmp(file, "Assets", 6) == 0) { SDL_strlcpy(out, file, MATERIAL_PATH_SIZE); return; }
    char copy[MATERIAL_PATH_SIZE];
    SDL_snprintf(copy, sizeof(copy), MATERIAL_FOLDER "/Textures/%s", GetFileName(file));
    if (FileExist(copy)) AX_WARN("using the file already in the project: %s", copy);
    else
    {
        EnsurePath(copy);
        ACopyFile(file, copy, NULL);
    }
    if (FileExist(copy)) SDL_strlcpy(out, copy, MATERIAL_PATH_SIZE);
    else AX_WARN("image not copied into the project: %s", file);
}

// the three images: click to pick, drop a file, right click to clear. out: true when a path changed
static bool DrawTextures(Clay_String idName, char* const paths[3], const char* thirdLabel, const MaterialTarget* target)
{
    const char* const labels[3] = { "Albedo", "Normal", thirdLabel };
    bool changed = false;
    CLAY(Clay_GetElementIdWithIndex(idName, 10u), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .childGap = 10 } }) {
        for (u32 i = 0u; i < 3u; i++)
        {
            char* path = paths[i];
            Clay_ElementId id = Clay_GetElementIdWithIndex(idName, i);
            UIImageData* image = path[0] ? MaterialPreview_Image(path) : NULL;
            bool hover = DragDrop_Hovering(id, MATERIAL_IMAGES);
            CLAY(Clay_GetElementIdWithIndex(idName, 20u + i), {
                .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = 4, .childAlignment = { .x = CLAY_ALIGN_X_CENTER } }
            }) {
                CLAY(id, {
                    .layout = { .sizing = { CLAY_SIZING_FIXED(96.0f), CLAY_SIZING_FIXED(96.0f) },
                                .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER } },
                    .backgroundColor = image ? (Clay_Color){ 0, 0, 0, 0 } : (Clay_Color){ 30, 30, 30, 200 }, // drawn over the image
                    .image = { .imageData = image },
                    .border = { .color = UIGetClayColor(hover || Clay_Hovered() ? UIColor_SelectedBorder : UIColor_Border),
                                .width = CLAY_BORDER_OUTSIDE(hover ? 2 : 1) }
                }) {
                    if (!path[0]) CLAY_TEXT(CLAY_STRING("default"), CLAY_TEXT_CONFIG({ .fontSize = 12, .textColor = UIGetClayColor(UIColor_SubText) }));
                    if (UIClicked()) PickFile(MaterialPick_Albedo + i, target);
                    if (Clay_Hovered() && GetMousePressed(MouseButton_Right) && path[0]) { path[0] = '\0'; changed = true; }
                }
                CLAY_TEXT(UIStr(labels[i]), CLAY_TEXT_CONFIG({ .fontSize = 12, .textColor = UIGetClayColor(UIColor_SubText) }));
            }
            const char* dropped = DragDrop_Accept(id, MATERIAL_IMAGES);
            if (!dropped) continue;
            if (SDL_strlen(dropped) >= MATERIAL_PATH_SIZE) { AX_WARN("texture path too long: %s", dropped); continue; }
            UseImage(dropped, path);
            changed = true;
        }
    }
    return changed;
}

// out: true when a factor changed. the labels differ between views, widgets are told apart by them
static bool DrawFactors(MaterialAsset* asset, u32 idBase, const char* colorLabel, const char* alphaLabel)
{
    bool changed = UIColorEdit3(colorLabel, asset->baseColor);
    changed |= UISliderFloatValueId("Metallic", idBase, &asset->metallic, 0.0f, 1.0f, 2);
    changed |= UISliderFloatValueId("Roughness", idBase + 1u, &asset->roughness, 0.0f, 1.0f, 2);
    static const char* alphaModes[MaterialAlpha_Count] = { "Opaque", "Alpha mask", "Alpha mask, all LODs", "Blend" };
    changed |= UIDropdown(alphaLabel, alphaModes, MaterialAlpha_Count, &asset->alphaMode);
    if (asset->alphaMode == MaterialAlpha_Blend)
        changed |= UISliderFloatValueId("Opacity", idBase + 3u, &asset->baseColor[3], 0.0f, 1.0f, 2);
    else if (asset->alphaMode != MaterialAlpha_Opaque)
        changed |= UISliderFloatValueId("Alpha cutoff", idBase + 2u, &asset->alphaCutoff, 0.0f, 1.0f, 2);
    return changed;
}

//------------------------------------------------------------------------
// boxes for other windows

void MaterialPathBoxes(Clay_String idName, char* albedo, char* normal, char* arm)
{
    MaterialTarget target = { .strings = { albedo, normal, arm } };
    DrawTextures(idName, target.strings, "AO / rough / metal", &target);
}

// the material of a foliage type as a sphere: click to pick, drop a .mat, right click for the mesh's own
void MaterialFoliageBox(u32 type, u32 local)
{
    const char* path = Foliage_MaterialPath(type, local);
    Clay_ElementId id = Clay_GetElementIdWithIndex(CLAY_STRING("FoliageMaterial"), type * FOLIAGE_MATERIALS + local);
    MaterialAsset own;
    UIImageData* image = NULL;
    if (path[0]) image = MaterialPreview_File(path);
    else if (Scene_GetMaterial(Foliage_GetScene(), Foliage_MaterialSlot(type, local), &own)) image = MaterialPreview_Get(&own, false);

    MaterialTarget target = { .isFoliage = true, .slot = type, .local = local };
    bool hover = DragDrop_Hovering(id, ".mat");
    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("FoliageMaterialColumn"), type * FOLIAGE_MATERIALS + local), {
        .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = 4, .childAlignment = { .x = CLAY_ALIGN_X_CENTER } }
    }) {
        CLAY(id, {
            .layout = { .sizing = { CLAY_SIZING_FIXED(72.0f), CLAY_SIZING_FIXED(72.0f) } },
            .image = { .imageData = image },
            .border = { .color = UIGetClayColor(hover || Clay_Hovered() ? UIColor_SelectedBorder : UIColor_Border),
                        .width = CLAY_BORDER_OUTSIDE(hover ? 2 : 1) }
        }) {
            if (UIClicked()) PickFile(MaterialPick_Load, &target);
            if (Clay_Hovered() && GetMousePressed(MouseButton_Right) && path[0]) Foliage_SetMaterial(type, local, NULL);
        }
        CLAY_TEXT(path[0] ? UIStr(GetFileName(path)) : CLAY_STRING("own"),
                  CLAY_TEXT_CONFIG({ .fontSize = 11, .textColor = UIGetClayColor(UIColor_SubText) }));
    }
    const char* dropped = DragDrop_Accept(id, ".mat");
    if (dropped) MaterialAssignFoliage(type, local, dropped);
}

//------------------------------------------------------------------------
// material section of the scene window

void SceneMaterialUI(Scene* scene)
{
    gMaterialUI.sectionOpen ^= UICollapsingHeader(CLAY_ID("SceneMaterialHeader"), CLAY_STRING("Material"), gMaterialUI.sectionOpen);
    if (!gMaterialUI.sectionOpen || !sceneObjectSelection.valid) return;

    RenderSet* set = sceneObjectSelection.skinned ? &scene->skinnedSet : &scene->surfaceSet;
    u32 groupIdx = sceneObjectSelection.groupIdx;
    if (groupIdx >= set->numGroups) return;
    const SceneBundleRef* ref = Scene_Bundle(scene, Scene_BundleHandle(scene, set->primitiveGroups[groupIdx].bundleIdx));
    if (!ref || !ref->bundle || ref->bundle->numMaterials <= 0) return;

    u32 numMaterials = (u32)ref->bundle->numMaterials;
    if (gMaterialUI.groupIdx != groupIdx) // a new selection starts at the material of the picked mesh
    {
        gMaterialUI.groupIdx = groupIdx;
        u32 picked = (u32)set->primitiveGroups[groupIdx].materialIndex - ref->materialOffset;
        gMaterialUI.local = picked < numMaterials ? picked : 0u;
        gMaterialUI.sectionSphere.hasShown = false;
    }
    gMaterialUI.local = Minu32(gMaterialUI.local, numMaterials - 1u);

    if (numMaterials > 1u)
    {
        CLAY(CLAY_ID("MaterialSlots"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(28.0f) }, .childGap = 6 } }) {
            for (u32 i = 0u; i < numMaterials && i < 12u; i++)
            {
                Clay_ElementId id = Clay_GetElementIdWithIndex(CLAY_STRING("MaterialSlotButton"), i);
                char* label = UIFrameStringAlloc(8u);
                if (!label) break;
                SDL_snprintf(label, 8u, "%u", i);
                if (UIButtonID(label, (s32)id.id, (Clay_Dimensions){ 30.0f, 26.0f }, i == gMaterialUI.local))
                {
                    gMaterialUI.local = i;
                    gMaterialUI.sectionSphere.hasShown = false;
                }
            }
        }
    }

    MaterialTarget target = { .isSlot = true, .slot = ref->materialOffset + gMaterialUI.local };
    MaterialAsset asset;
    if (!Scene_GetMaterial(scene, target.slot, &asset)) return;
    const MaterialOverride* current = Scene_FindMaterialOverride(scene, target.slot);
    if (!current) UIText("Model material, edits make a scene override");
    else if (!current->path[0]) UIText("Override without a file: Save as to keep it");
    else
    {
        UIText(current->path);
        if (current->dirty) UIText("Edited, the scene save writes it");
    }
    if (gMaterialUI.job.thread) UIText("Compressing textures...");

    const char* dropped;
    if (DrawSphere(CLAY_ID("MaterialSphere"), &gMaterialUI.sectionSphere, &asset, &dropped))
    {
        MaterialTarget window = target;
        if (current && current->path[0]) { window.isSlot = false; SDL_strlcpy(window.path, current->path, sizeof(window.path)); }
        if (!OpenWindow(&window)) OpenWindow(&target); // the file is not written yet
    }
    if (dropped) AssignFile(target.slot, dropped);

    char* slotPaths[3] = { asset.albedo, asset.normal, asset.metallicRoughness };
    if (DrawTextures(CLAY_STRING("SectionTexture"), slotPaths, "Metal / rough", &target)) QueueTextures(&asset, &target, NULL);
    else if (DrawFactors(&asset, 901u, "Base color", "Alpha")) Scene_SetMaterial(scene, target.slot, &asset, NULL, false);

    CLAY(CLAY_ID("MaterialFileButtons"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(28.0f) }, .childGap = 8 } }) {
        if (UIButton("Load .mat", (Clay_Dimensions){ 100.0f, 26.0f }, false)) PickFile(MaterialPick_Load, &target);
        if (UIButton("Save as", (Clay_Dimensions){ 90.0f, 26.0f }, false)) PickFile(MaterialPick_SaveAs, &target);
        if (UIButton("Save", (Clay_Dimensions){ 70.0f, 26.0f }, false))
        {
            if (current && current->path[0]) Scene_SaveMaterials(scene);
            else PickFile(MaterialPick_SaveAs, &target);
        }
        if (UIButton("Revert", (Clay_Dimensions){ 80.0f, 26.0f }, false)) Scene_ResetMaterial(scene, target.slot);
    }
}

//------------------------------------------------------------------------
// windows and scene drops, every frame whatever windows are open

static void DrawMaterialWindow(Scene* scene)
{
    if (!gMaterialUI.windowOpen) return;
    MaterialTarget target = gMaterialUI.window;
    MaterialAsset slotAsset;
    MaterialAsset* asset = &gMaterialUI.windowAsset;
    if (target.isSlot)
    {
        bool valid = scene && SDL_strcmp(gMaterialUI.windowScene, Scene_GetActivePath()) == 0 &&
                     Scene_GetMaterial(scene, target.slot, &slotAsset);
        if (!valid) { gMaterialUI.windowOpen = false; return; }
        asset = &slotAsset;
    }

    const char* dropped = NULL;
    Clay_ElementId windowID = { .id = StringToHash("MaterialWindow", 5381u) };
    if (UIBeginWindowId(windowID, "Material", (float2){ 620.0f, 110.0f }, (float2){ 420.0f, 560.0f }, &gMaterialUI.windowOpen,
                        UIWindowFlags_OpenByCaller))
    {
        UIText(target.isSlot ? "Model material of the scene" : gMaterialUI.window.path);
        if (gMaterialUI.job.thread) UIText("Compressing textures...");

        DrawSphere(CLAY_ID("WindowSphere"), &gMaterialUI.windowSphere, asset, &dropped);
        char* windowPaths[3] = { asset->albedo, asset->normal, asset->metallicRoughness };
        bool textures = DrawTextures(CLAY_STRING("WindowTexture"), windowPaths, "Metal / rough", &target);
        bool factors = DrawFactors(asset, 911u, "Tint", "Alpha mode");

        if (target.isSlot && UIButton("Save as .mat", (Clay_Dimensions){ 130.0f, 26.0f }, false))
            PickFile(MaterialPick_SaveAs, &target);
        if (scene && textures) QueueTextures(asset, &target, NULL);
        else if (scene && factors) ApplyToScene(scene, &target, asset, false);
        if ((textures || factors) && !target.isSlot) gMaterialUI.windowDirty = true;
        UIEndWindow();
    }
    SaveWindowFile(scene);

    if (!dropped) return;
    if (target.isSlot) AssignFile(target.slot, dropped);
    else MaterialWindowOpen(dropped);
}

static void ApplyPickedFile(Scene* scene, const char* path)
{
    const MaterialTarget* target = &gMaterialUI.pickTarget;
    u32 pick = gMaterialUI.pick;
    MaterialAsset asset;
    if (target->strings[0])
    {
        SDL_strlcpy(target->strings[pick - MaterialPick_Albedo], path, MATERIAL_PATH_SIZE);
        return;
    }
    if (target->isFoliage) { MaterialAssignFoliage(target->slot, target->local, path); return; }
    if (target->isSlot) { if (!scene || !Scene_GetMaterial(scene, target->slot, &asset)) return; }
    else asset = gMaterialUI.windowAsset;

    if (pick == MaterialPick_Load) { AssignFile(target->slot, path); return; }
    if (pick == MaterialPick_SaveAs)
    {
        char file[MATERIAL_PATH_SIZE];
        SDL_strlcpy(file, path, sizeof(file));
        size_t length = SDL_strlen(file);
        if (length < 4u || SDL_strcasecmp(file + length - 4u, ".mat") != 0) SDL_strlcat(file, ".mat", sizeof(file));
        // same images as the slot shows: nothing to compress, only the file is written
        if (scene && Scene_SetMaterial(scene, target->slot, &asset, file, false)) Scene_SaveMaterials(scene);
        return;
    }
    SDL_strlcpy(TexturePath(&asset, pick - MaterialPick_Albedo), path, MATERIAL_PATH_SIZE);
    if (!target->isSlot)
    {
        gMaterialUI.windowAsset = asset;
        gMaterialUI.windowDirty = true;
    }
    if (scene) QueueTextures(&asset, target, NULL);
}

// a .mat released over an object of the scene becomes the material of the mesh under the mouse
static void DropOnScene(Scene* scene)
{
    if (!scene || !DragDrop_Find(".mat") || !EditorSceneInteractAllowed()) return;
    const char* path = DragDrop_Take(".mat"); // only on the release frame
    if (!path) return;

    RayV ray = ScreenPointToRay(&g_Camera, EditorSceneMouse());
    SceneHit hit;
    if (!Scene_Raycast(scene, ray.origin, ray.dir, &hit)) return;
    if (hit.scene && hit.scene == Foliage_GetScene())
    {
        Entity* plant = Scene_GetEntity(hit.scene, hit.entityID);
        u32 type, local;
        if (plant && Foliage_FindMaterialSlot(Scene_GetEntityRenderSet(hit.scene, hit.entityID)->primitiveGroups[EntityGetPrimitiveID(plant)].materialIndex, &type, &local))
            MaterialAssignFoliage(type, local, path);
        return;
    }
    if (hit.scene != scene) return;
    Entity* entity = Scene_GetEntity(scene, hit.entityID);
    if (!entity) return;
    RenderSet* set = Scene_GetEntityRenderSet(scene, hit.entityID);
    u32 groupIdx = EntityGetPrimitiveID(entity);
    if (groupIdx >= set->numGroups) return;

    sceneSelectedEntity = hit.entityID;
    SceneSelectObject(hit.entityID);
    EditorGizmoSetTarget(hit.entityID);
    AssignFile(set->primitiveGroups[groupIdx].materialIndex, path);
}

void MaterialEditorUpdate(void)
{
    Scene* scene = GetActiveScene();
    FinishJob(scene);
    DrawMaterialWindow(scene);
    if (gMaterialUI.pickerOpen &&
        AssetBrowserDraw(&gMaterialUI.picker, &gMaterialUI.pickerOpen, (float2){ 540.0f, 120.0f }, (float2){ 860.0f, 520.0f }))
        ApplyPickedFile(scene, gMaterialUI.picker.selected);
    DropOnScene(scene); // last: ui targets take a drop first
}
