// terrain authoring window. backend terrain editing and .terrain serialization are
// intentionally not owned here: Terrain.c is the single owner of save/load and of the
// authoring metadata (name, paint layers, grass). this file only drives the UI and the
// per frame brush interaction, binding widgets straight to Terrain_GetAuthoring().
#include "../EditorInternal.h"
#include "Include/Algorithm.h"
#include "Include/FileSystem.h"
#include "Include/Scene.h"
#include "Include/Terrain.h"
#include "Include/DragDrop.h"
#include "Include/Material.h"
#include <SDL3/SDL_stdinc.h>
#include "Include/Platform.h"
#include "Include/Rendering.h"


typedef enum TerrainEditorMode_
{
    TerrainEditorMode_Manipulate,
    TerrainEditorMode_Paint,
    TerrainEditorMode_Grass
} TerrainEditorMode;

typedef struct TerrainEditorState_
{
    bool initialized;
    bool created;
    bool deleteConfirmOpen;
    bool fixedChunkSize;
    bool island;
    bool editMode;
    TerrainEditorMode mode;

    char savePath[512];
    f32 seed;
    f32 seaLevel;
    f32 baseHeight;
    f32 lowlandScale;
    f32 hillFrequency;
    f32 caveAmplitude;
    f32 caveFrequency;
    f32 islandRadius;
    f32 islandFalloff;
    f32 brushRadius;
    f32 brushStrength;
    f32 brushSoftness;

    u32 selectedLayer; // paint-layer index selected in the UI, indexes Terrain authoring
    bool lastSaveOk;
} TerrainEditorState;

static TerrainEditorState terrainUI;
static UITextAreaCustomData terrainTextData[32];
static u32 terrainTextDataCount;

// resolves the active scene's sibling ".terrain" path. the terrain name and the rest
// of the authoring metadata live in Terrain.c; here we only need the file location.
static bool TerrainSyncScenePath(void)
{
    const char* scenePath = Scene_GetActivePath();
    if (!scenePath || !scenePath[0]) return false;
    int len = StringLength(scenePath);
    terrainUI.savePath[len] = '\0';
    MemCopy(terrainUI.savePath, scenePath, len);
    ChangeExtension(terrainUI.savePath, len, "terrain");
    return true;
}

static void TerrainEditorInit(void)
{
    if (terrainUI.initialized) return;
    terrainUI.initialized = true;
    terrainUI.created = tGetEnabled();
    terrainUI.fixedChunkSize = false;
    terrainUI.island   = false;
    terrainUI.editMode = false;
    terrainUI.mode = TerrainEditorMode_Manipulate;
    TerrainSyncScenePath();
    terrainUI.seed           = 1.0f;
    terrainUI.seaLevel       = -45.0f;
    terrainUI.baseHeight     = -60.0f;
    terrainUI.lowlandScale   = 1.3f;
    terrainUI.caveAmplitude  = 0.3f;
    terrainUI.caveFrequency  = 0.045f;
    terrainUI.islandRadius   = 260.0f;
    terrainUI.islandFalloff  = 100.0f;
    terrainUI.brushRadius    = 6.0f;
    terrainUI.brushStrength  = 1.0f;
    terrainUI.brushSoftness  = 0.5f;
    // paint-layer and grass defaults are owned by Terrain.c (Terrain_GetAuthoring),
    // set up in Terrain_Init; the UI binds straight to that struct.
}

static TerrainGenParams TerrainEditorBuildParams(void)
{
    TerrainGenParams params = Terrain_DefaultGenParams();
    params.seed           = (u32)terrainUI.seed;
    params.seaLevel       = terrainUI.seaLevel;
    params.baseHeight     = terrainUI.baseHeight;
    params.landFreq  = Clampf32(terrainUI.lowlandScale, 0.01f, 4.0f);
    params.carveAmplitude = Clampf32(terrainUI.caveAmplitude, 0.0f, 32.0f);
    params.carveFreq = Clampf32(terrainUI.caveFrequency, 0.0001f, 0.2f);
    params.island         = terrainUI.island;
    params.islandRadius   = terrainUI.islandRadius;
    params.islandFalloff  = terrainUI.islandFalloff;
    return params;
}

static void TerrainEditorApplyParams(const TerrainGenParams* params)
{
    terrainUI.seed           = (f32)params->seed;
    terrainUI.seaLevel       = params->seaLevel;
    terrainUI.baseHeight     = params->baseHeight;
    terrainUI.lowlandScale  = params->landFreq;
    terrainUI.caveAmplitude  = params->carveAmplitude;
    terrainUI.caveFrequency  = params->carveFreq;
    terrainUI.island         = params->island;
    terrainUI.islandRadius   = params->islandRadius;
    terrainUI.islandFalloff  = params->islandFalloff;
}

// per frame brush interaction, runs from the main loop before gizmo/picking and
// consumes the mouse while terrain edit mode is active over the scene
bool TerrainEditorUpdate(Camera* camera)
{
    bool wantsBrush = terrainUI.initialized && terrainUI.editMode && terrainUI.created &&
                      tGetEnabled() && EditorSceneInteractAllowed();
    if (!wantsBrush)
    {
        Terrain_SetBrushCursor(F3Zero(), 0.0f, false);
        return false;
    }

    RayV ray = ScreenPointToRay(camera, EditorSceneMouse());
    float3 origin = Vec3Get(ray.origin);
    float3 dir = F3Norm(Vec3Get(ray.dir));
    BVHHit hit;
    // the mesh raycast only covers the near lod rings (cpu copies), distant terrain
    // falls back to tracing the analytic density field so everywhere stays editable
    if (!tRaycast(origin, dir, 600.0f, 1u, &hit) &&
        !tRaycastField(origin, dir, 600.0f, &hit))
    {
        Terrain_SetBrushCursor(F3Zero(), 0.0f, false);
        return false;
    }

    float3 hitPos = Vec3Get(BVH_HitPositionV(ray.origin, ray.dir, &hit));
    Terrain_SetBrushCursor(hitPos, terrainUI.brushRadius, true);

    if (GetMouseDown(MouseButton_Left))
    {
        switch (terrainUI.mode)
        {
        case TerrainEditorMode_Manipulate:
        {
            // strength is meters per second, shift inverts to dig
            f32 strength = terrainUI.brushStrength * 18.0f * PlatformCtx.DeltaTime;
            if (GetKeyDown(SDLK_LSHIFT)) strength = -strength;
            Terrain_SculptSphere(hitPos, terrainUI.brushRadius, strength, terrainUI.brushSoftness);
            break;
        }
        case TerrainEditorMode_Paint:
            // strength slider scales how fast the blend weight saturates. only
            // enabled layers paint, disabled list entries do nothing
            if (Terrain_GetAuthoring()->layers[terrainUI.selectedLayer].enabled)
                Terrain_PaintSphere(hitPos, terrainUI.brushRadius, terrainUI.selectedLayer,
                                    Absf32(terrainUI.brushStrength) * 520.0f * PlatformCtx.DeltaTime,
                                    terrainUI.brushSoftness);
            break;
        default: // grass mode has no brush, it only shows the grass settings
            break;
        }
        return true;
    }
    return false;
}

// Save/Load are owned by Terrain.c (Terrain_SaveWorld/Terrain_LoadWorld handle the
// .terrain params + authoring metadata and the sibling .chunks edits). the editor only
// resolves the active scene's .terrain path and pushes the current UI params into the
// runtime first so the save reflects on-screen settings.
static bool TerrainEditorSave(void)
{
    if (!TerrainSyncScenePath()) {
        AX_WARN("terrain save skipped: active scene has no saved .scene path");
        return false;
    }
    char terrainPath[512];
    SceneTerrainPath(terrainUI.savePath, terrainPath, sizeof(terrainPath));
    return Terrain_SaveWorld(terrainPath);
}

static bool TerrainEditorLoad(void)
{
    if (!TerrainSyncScenePath()) {
        AX_WARN("terrain load skipped: active scene has no saved .scene path");
        return false;
    }
    Terrain_LoadWorld(terrainUI.savePath);;

    // Terrain_LoadWorld rebuilt the world from the file; mirror its params back into
    // the UI so the editor widgets show the loaded settings
    TerrainEditorApplyParams(Terrain_GetGenParams());
    terrainUI.created = true;
    return true;
}

void TerrainEditorSceneChanged()
{
    TerrainEditorInit();
    terrainUI.created = tGetEnabled();
    terrainUI.editMode = false;
    terrainUI.lastSaveOk = false;
    TerrainSyncScenePath();
    if (terrainUI.created)
        TerrainEditorApplyParams(Terrain_GetGenParams());
}

static void TerrainTextEdit(Clay_ElementId id, char* buffer, u32 capacity, f32 height)
{
    if (terrainTextDataCount >= (u32)(sizeof(terrainTextData) / sizeof(terrainTextData[0]))) return;
    UITextAreaCustomData* textData = &terrainTextData[terrainTextDataCount++];
    textData->type = UICustomType_TextArea;
    textData->buffer = buffer;
    textData->capacity = capacity;
    textData->flags = UITextAreaFlags_CenterY | UITextAreaFlags_NoWrap | UITextAreaFlags_Clip;
    textData->edited = 0u;
    CLAY(id, {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(height) } },
        .custom = { .customData = textData }
    }) {}
}

static void TerrainTextLabel(const char* label)
{
    CLAY_TEXT(UIStr(label), CLAY_TEXT_CONFIG({
        .fontSize = 13,
        .textColor = UIGetClayColor(UIColor_SubText)
    }));
}

static void TerrainLabeledText(Clay_ElementId id, const char* label, char* buffer, u32 capacity)
{
    TerrainTextLabel(label);
    TerrainTextEdit(id, buffer, capacity, 26.0f);
}

static void TerrainToolbar(void)
{
    CLAY(CLAY_ID("TerrainToolbar"), {
        .layout = {
            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30.0f) },
            .childGap = 8,
            .layoutDirection = CLAY_LEFT_TO_RIGHT
        }
    }) {
        UIPushFloatAdd(UIFloat_TextScale, -0.15f);
        if (UIButton("Create", (Clay_Dimensions){ 78.0f, 26.0f }, false))
        {
            TerrainSyncScenePath();
            // applies the current noise settings, also regenerates an existing world
            TerrainGenParams params = TerrainEditorBuildParams();
            Terrain_CreateWorld(&params);
            terrainUI.created = true;
        }
        if (UIButton("Delete", (Clay_Dimensions){ 78.0f, 26.0f }, false))
            terrainUI.deleteConfirmOpen = true;
        if (UIButton("Save", (Clay_Dimensions){ 78.0f, 26.0f }, false))
            terrainUI.lastSaveOk = TerrainEditorSave();
        if (UIButton("Load", (Clay_Dimensions){ 78.0f, 26.0f }, false))
            terrainUI.lastSaveOk = TerrainEditorLoad();
        UIPopFloat(UIFloat_TextScale);
    }
}

static void TerrainNoiseUI(void)
{
    UISectionHeader("Noise Settings");
    bool hasScenePath = TerrainSyncScenePath();
    TerrainTextLabel("Terrain file (from active scene)");
    if (hasScenePath)
    {
        CLAY_TEXT(UIStr(terrainUI.savePath), CLAY_TEXT_CONFIG({
            .fontSize = 13,
            .textColor = UIGetClayColor(UIColor_Text)
        }));
    }
    else
    {
        CLAY_TEXT(CLAY_STRING("Save the scene first to create ScenePathAndName.terrain"), CLAY_TEXT_CONFIG({
            .fontSize = 13,
            .textColor = UIGetClayColor(UIColor_SubText)
        }));
    }
    bool edited = false;
    edited |= UICheckbox("Fixed chunk size, do not stream with movement", &terrainUI.fixedChunkSize);
    edited |= UICheckbox("Island mask, center area above sea level", &terrainUI.island);
    edited |= UIEditFloat("Seed", &terrainUI.seed, 0.0f, 999999.0f, 1.0f, 0);
    edited |= UIEditFloat("Sea level", &terrainUI.seaLevel, -200.0f, 200.0f, 1.0f, 2);
    edited |= UIEditFloat("Base height", &terrainUI.baseHeight, -200.0f, 200.0f, 1.0f, 2);
    edited |= UIEditFloat("land scale", &terrainUI.lowlandScale, 0.015f, 10.0f, 0.1f, 2);
    edited |= UIEditFloat("Carve amplitude", &terrainUI.caveAmplitude, 0.0f, 32.0f, 0.5f, 2);
    edited |= UIEditFloat("Carve frequency", &terrainUI.caveFrequency, 0.0001f, 0.2f, 0.001f, 5);
    if (edited)
    {
        AX_LOG("terrain edited");
        // applies the current noise settings, also regenerates an existing world
        TerrainGenParams params = TerrainEditorBuildParams();
        Terrain_CreateWorld(&params);
        terrainUI.created = true;
    }
    if (terrainUI.island)
    {
        UIEditFloat("Island radius", &terrainUI.islandRadius, 1.0f, 10000.0f, 10.0f, 1);
        UIEditFloat("Island falloff", &terrainUI.islandFalloff, 1.0f, 5000.0f, 10.0f, 1);
    }
}

static void TerrainEditModeUI(void)
{
    UISectionHeader("Edit Mode");
    UICheckbox("Terrain edit mode", &terrainUI.editMode);
    CLAY(CLAY_ID("TerrainModeButtons"), {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30.0f) }, .childGap = 6, .layoutDirection = CLAY_LEFT_TO_RIGHT }
    }) {
        if (UIButtonFlags("Manipulate", (Clay_Dimensions){ 72.0f, 26.0f }, terrainUI.mode == TerrainEditorMode_Manipulate, UIButtonFlag_FitText)) terrainUI.mode = TerrainEditorMode_Manipulate;
        if (UIButtonFlags("Paint", (Clay_Dimensions){ 58.0f, 26.0f }, terrainUI.mode == TerrainEditorMode_Paint, UIButtonFlag_FitText)) terrainUI.mode = TerrainEditorMode_Paint;
        if (UIButtonFlags("Grass", (Clay_Dimensions){ 58.0f, 26.0f }, terrainUI.mode == TerrainEditorMode_Grass, UIButtonFlag_FitText)) terrainUI.mode = TerrainEditorMode_Grass;
    }
    if (terrainUI.mode == TerrainEditorMode_Grass)
    {
        UISliderFloatValue("Grass density", &g_RenderSettings.grassDensity, 0.0f, 1.0f, 2);
        UISliderFloatValue("Grass distance", &g_RenderSettings.grassDistance, 20.0f, TERRAIN_GRASS_MAX_DISTANCE, 0);
        return;
    }
    UIEditFloat("Brush radius", &terrainUI.brushRadius, 0.1f, 200.0f, 1.0f, 2);
    UIEditFloat("Brush strength", &terrainUI.brushStrength, -10.0f, 10.0f, 0.1f, 2);
    UIEditFloat("Brush softness", &terrainUI.brushSoftness, 0.0f, 1.0f, 0.05f, 2);
    CLAY_TEXT(CLAY_STRING("Cursor preview: terrain hit point whitens while edit mode is active."), CLAY_TEXT_CONFIG({
        .fontSize = 13,
        .textColor = UIGetClayColor(UIColor_SubText)
    }));
}

static void TerrainLayersUI(void)
{
    UISectionHeader("Paint Layers");
    static const char* layerOptions[] = { "Layer 0", "Layer 1", "Layer 2", "Layer 3", "Layer 4", "Layer 5", "Layer 6", "Layer 7" };
    UIDropdown("Selected layer", layerOptions, TERRAIN_MAX_LAYERS, &terrainUI.selectedLayer);
    TerrainLayerDesc* layer = &Terrain_GetAuthoring()->layers[terrainUI.selectedLayer];
    UICheckbox("Layer enabled", &layer->enabled);
    TerrainLabeledText(CLAY_ID("TerrainLayerAlbedo"), "Albedo texture path", layer->albedo, sizeof(layer->albedo));
    TerrainLabeledText(CLAY_ID("TerrainLayerNormal"), "Normal texture path", layer->normal, sizeof(layer->normal));
    TerrainLabeledText(CLAY_ID("TerrainLayerArm"), "AO / rough / metal path", layer->metallicRoughness, sizeof(layer->metallicRoughness));

    // a material's three images become the layer's, its factors don't apply to terrain
    Clay_ElementId id = CLAY_ID("TerrainLayerDrop");
    bool hover = DragDrop_Hovering(id, ".mat");
    CLAY(id, {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(28.0f) },
                    .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER } },
        .border = { .color = UIGetClayColor(hover ? UIColor_SelectedBorder : UIColor_Border), .width = CLAY_BORDER_OUTSIDE(1) }
    }) {
        CLAY_TEXT(CLAY_STRING("Drop a .mat here for this layer"), CLAY_TEXT_CONFIG({ .fontSize = 12, .textColor = UIGetClayColor(UIColor_SubText) }));
    }
    const char* dropped = DragDrop_Accept(id, ".mat");
    MaterialAsset material;
    if (dropped && Material_Load(&material, dropped))
    {
        if (material.albedo[0]) StringCopy(material.albedo, layer->albedo, sizeof(layer->albedo));
        if (material.normal[0]) StringCopy(material.normal, layer->normal, sizeof(layer->normal));
        if (material.metallicRoughness[0]) StringCopy(material.metallicRoughness, layer->metallicRoughness, sizeof(layer->metallicRoughness));
    }

    if (Terrain_LayersBaking()) UIText("Compressing terrain layers, this takes a while...");
    else if (UIButton("Apply layer textures", (Clay_Dimensions){ 200.0f, 26.0f }, false)) Terrain_ApplyLayers();
}

static bool foliageTypeOpen[64];

// one drop box per material of the type's mesh
static void TerrainFoliageMaterials(u32 type)
{
    u32 count = Foliage_NumMaterials(type);
    for (u32 m = 0u; m < count; m++)
    {
        const char* path = Foliage_MaterialPath(type, m);
        Clay_ElementId id = Clay_GetElementIdWithIndex(CLAY_STRING("FoliageMaterial"), type * FOLIAGE_MATERIALS + m);
        bool hover = DragDrop_Hovering(id, ".mat");
        char* text = UIFrameStringAlloc(256u);
        if (!text) return;
        SDL_snprintf(text, 256u, "Material %u: %s", m, path[0] ? path : "drop a .mat here");
        CLAY(id, {
            .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(24.0f) }, .padding = { 6, 6, 0, 0 },
                        .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
            .border = { .color = UIGetClayColor(hover ? UIColor_SelectedBorder : UIColor_Border), .width = CLAY_BORDER_OUTSIDE(1) }
        }) {
            CLAY_TEXT(UIStr(text), CLAY_TEXT_CONFIG({ .fontSize = 12, .textColor = UIGetClayColor(UIColor_Text), .wrapMode = CLAY_TEXT_WRAP_NONE }));
            // right click: back to the mesh's own
            if (Clay_Hovered() && GetMousePressed(MouseButton_Right) && path[0]) Foliage_SetMaterial(type, m, NULL);
        }
        const char* dropped = DragDrop_Accept(id, ".mat");
        if (dropped) MaterialAssignFoliage(type, m, dropped);
    }
}

static void TerrainFoliageUI(void)
{
    UISectionHeader("Foliage");
    u32 numTypes = Foliage_NumTypes();
    if (numTypes == 0u)
    {
        CLAY_TEXT(CLAY_STRING("No foliage meshes found under Assets/Foliage"), CLAY_TEXT_CONFIG({
            .fontSize = 13,
            .textColor = UIGetClayColor(UIColor_SubText)
        }));
        return;
    }

    if (UIButton("Randomize density + rarity",
                 (Clay_Dimensions){ 240.0f, 26.0f }, false))
        Foliage_RandomizeParams();

    bool anyEdited = false;
    for (u32 i = 0u; i < numTypes && i < (u32)(sizeof(foliageTypeOpen) / sizeof(foliageTypeOpen[0])); i++)
    {
        FoliageParams params;
        if (!Foliage_GetParams(i, &params)) continue;

        Clay_ElementId headerId = Clay_GetElementIdWithIndex(CLAY_STRING("FoliageTypeHeader"), i);
        foliageTypeOpen[i] ^= UICollapsingHeader(headerId, UIStr(Foliage_TypeName(i)), foliageTypeOpen[i]);
        if (!foliageTypeOpen[i]) continue;

        bool edited = false;
        edited |= UICheckboxS32ID("Enabled", i, &params.enabled);
        if (params.enabled)
        {
            edited |= UIDropdownID("Collider", i, Physics_ShapeNames(), (u32)b3_shapeTypeCount + 1, &params.colliderType);
            if (params.colliderType != b3_shapeTypeCount)
            {
                edited |= UIEditIntID("ColliderEntity", i, &params.colliderEntity, 0, 10);
                edited |= UIEditFloatID("ColliderRadius", i, &params.colliderRadius, 0.0f, 10.0f, 0.05f, 3);
            }
            edited |= UICheckboxS32ID("Size variance (+-30%)", i, &params.sizeVariance);
            edited |= UIEditFloatID("Size", i, &params.size, 0.05f, 10.0f, 0.05f, 2);
            edited |= UIEditIntID("Group", i, &params.groupIndex, 0, 63);
        }
     
        s32 isBaseType = Foliage_BaseTypeOfGroup(params.groupIndex) == i;
        // these parameters only need to be shown with base types
        if (isBaseType)
        {
            edited |= UIEditFloatID("Density", i, &params.density, 0.5f, 32.0f, 0.5f, 2);
            edited |= UIEditFloatID("Rarity", i, &params.rarity, 0.0f, 1.0f, 0.05f, 2);
            edited |= UIEditFloatID("Frequency", i, &params.frequency, 0.05f, 4.0f, 0.01f, 2);
        }
        
        TerrainFoliageMaterials(i);

        anyEdited |= edited;
        // params changed: bump this type's build generation so resident chunks rebuild
        // just their foliage instances, the terrain mesh itself is left alone
        if (edited)
            Foliage_SetParams(i, &params);
    }

    if (anyEdited && TerrainSyncScenePath())
    {
        char foliagePath[512];
        StringCopy(terrainUI.savePath, foliagePath, sizeof(foliagePath));
        ChangeExtension(foliagePath, StringLength(foliagePath), "foliage");
        Foliage_Save(foliagePath);
    }
}

static void TerrainStatsUI(void)
{
    UISectionHeader("Runtime Stats");
    TerrainStats stats = tGetStats();
    UITextU32("Live chunks", stats.liveChunks);
    UITextU32("Empty chunks", stats.emptyChunks);
    UITextU32("Queued chunks", stats.queuedChunks);
    UITextU32("Jobs in flight", stats.jobsInFlight);
    UITextU32("Drawn chunks", stats.drawnChunks);
    UITextU32("Vertices", stats.numVertices);
    UITextU32("Indices", stats.numIndices);
}

static void TerrainDeletePopup(void)
{
    if (!terrainUI.deleteConfirmOpen) return;
    if (!UIBeginPopup("Delete Terrain?", (float2){ 440.0f, 170.0f }, &terrainUI.deleteConfirmOpen)) return;

    UIPopupText("Delete the active terrain from the scene?", "Saved .terrain files are not removed.");
    UIPopupResult result = UIPopupButtons("Delete", NULL, "Cancel");
    if (result == UIPopupResult_Confirm)
    {
        terrainUI.created = false;
        terrainUI.editMode = false;
        Terrain_DeleteWorld();
    }
    if (result != UIPopupResult_None) terrainUI.deleteConfirmOpen = false;
    UIEndWindow();
}

void DrawTerrainWindow(bool* open)
{
    TerrainEditorInit();
    terrainTextDataCount = 0u;
    terrainUI.created = terrainUI.created || tGetEnabled();

    Clay_ElementId windowID = CLAY_ID("TerrainWindow");
    if (UIBeginWindowId(windowID, "Terrain", (float2){ 540.0f, 80.0f }, (float2){ 520.0f, 760.0f }, open, 0u))
    {
        TerrainToolbar();
        CLAY(CLAY_ID("TerrainEditorScroll"), UIScrollPanelDeclaration(UIWindowRemainingHeight(windowID, CLAY_ID("TerrainEditorScroll"), 0.0f), 12u)) {
            TerrainNoiseUI();
            UIDivider(CLAY_ID("TerrainNoiseDivider"));
            TerrainEditModeUI();
            UIDivider(CLAY_ID("TerrainEditDivider"));
            TerrainLayersUI();
            UIDivider(CLAY_ID("TerrainLayerDivider"));
            TerrainFoliageUI();
            UIDivider(CLAY_ID("TerrainFoliageDivider"));
            TerrainStatsUI();
            CLAY_TEXT(terrainUI.lastSaveOk ? CLAY_STRING("Last save: ok") : CLAY_STRING("Last save: pending"), CLAY_TEXT_CONFIG({
                .fontSize = 13,
                .textColor = UIGetClayColor(UIColor_SubText)
            }));
        }
        UIEndWindow();
    }
    TerrainDeletePopup();
}
