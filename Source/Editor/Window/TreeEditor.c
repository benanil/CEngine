//------------------------------------------------------------------------
// Trees window: parameters of the procedural trees (TreeGen.c) with a generated preview scene.
// the scene shows three seeds of the selected tree next to a 1.8 m reference box and is not saved,
// the parameters are: "Save and apply" writes the .tree file the terrain foliage generates from.
#include "../EditorInternal.h"
#include "Include/Scene.h"
#include "Include/AssetManager.h"
#include "Include/Camera.h"
#include "Include/Terrain.h"
#include "Include/Rendering.h"
#include "Include/Platform.h"
#include "Include/Algorithm.h"
#include "Include/Random.h"
#include "Math/Quaternion.h"
#include "Math/Math.h"

#define TREE_PREVIEW_COUNT   3u
#define TREE_PREVIEW_SPACING 40.0f

extern Camera g_Camera;

static struct
{
    Scene*       scene;
    TreeDesc     desc;
    u32          preset;
    u32          cube;
    SceneBundle* bundles[TREE_PREVIEW_COUNT];
    u32          bundleIdx[TREE_PREVIEW_COUNT];
    SceneBundle* retired[TREE_PREVIEW_COUNT]; // freed on the next rebuild, bvh jobs are done by then
    bool         loaded;
    bool         dirty;
    bool         trunkOpen, rootsOpen, levelOpen[TREE_MAX_LEVELS], leavesOpen;
} gTrees;

// the active scene object is reused by new and opened scenes, so check the content
static bool PreviewActive(void)
{
    Scene* scene = GetActiveScene();
    return gTrees.scene && scene == gTrees.scene && gTrees.cube < scene->numBundles &&
           scene->bundleRefs[gTrees.cube].bundle == GetUnitCube();
}

static void RebuildTrees(void)
{
    static const char* names[TREE_PREVIEW_COUNT] = { "TreePreview0", "TreePreview1", "TreePreview2" };
    gTrees.dirty = false;
    bool active = PreviewActive();

    for (u32 v = 0; v < TREE_PREVIEW_COUNT; v++)
    {
        if (active && gTrees.bundles[v])
            Scene_RemoveBundle(gTrees.scene, gTrees.bundleIdx[v]);
        FreeRuntimeBundle(gTrees.retired[v]);
        gTrees.retired[v] = gTrees.bundles[v]; // a replaced scene already released it
        gTrees.bundles[v] = NULL;
    }
    if (!active) return;

    for (u32 v = 0; v < TREE_PREVIEW_COUNT; v++)
    {
        TreeDesc desc = gTrees.desc;
        desc.seed += v * 7919u; // same variants as the terrain
        SceneBundle* bundle = GenerateTree(&desc, names[v]);
        if (!bundle) continue;

        u32 bundleIdx = Scene_AddRuntimeBundle(gTrees.scene, bundle, names[v]);
        if (bundleIdx == INVALID_BUNDLE) { AX_WARN("tree preview: bundle add failed"); continue; }
        gTrees.bundles[v] = bundle;
        gTrees.bundleIdx[v] = bundleIdx;

        float3 position = { ((f32)v - 1.0f) * TREE_PREVIEW_SPACING, 0.0f, 0.0f };
        SpawnResult result = Scene_Spawn(gTrees.scene, bundleIdx, F3toV128(position), QIdentity(), VecOne(), EntityFlags_None);
        if (!result.sparse) AX_WARN("tree preview: spawn failed");
    }
}

static void SpawnBox(float3 position, float3 scale)
{
    SpawnResult result = Scene_Spawn(gTrees.scene, gTrees.cube, F3toV128(position), QIdentity(), F3toV128(scale), EntityFlags_None);
    if (!result.sparse) AX_WARN("tree preview: spawn failed");
}

static void BuildScene(void)
{
    Scene* scene = EditorNewScene();
    if (!scene) { AX_WARN("tree preview: no scene"); return; }
    gTrees.scene = scene;
    scene->ambientBoost = 8.0f; // lit like the terrain foliage scene
    scene->leafShading = true;
    gTrees.cube = Scene_AddRuntimeBundle(scene, GetUnitCube(), GetPrimitiveName(MeshType_Cube));

    // 160 x 80 m floor in 10 m tiles, the engine caps object scale at 10 m
    for (u32 x = 0; x < 16u; x++)
        for (u32 z = 0; z < 8u; z++)
            SpawnBox((float3){ (f32)x * 10.0f - 75.0f, -0.5f, (f32)z * 10.0f - 35.0f }, (float3){ 10.0f, 1.0f, 10.0f });
    SpawnBox((float3){ TREE_PREVIEW_SPACING * 0.5f, 0.9f, 8.0f }, (float3){ 0.5f, 1.8f, 0.5f });

    g_Camera.position = (float3){ 0.0f, 12.0f, 62.0f }; // closer than the impostor distance
    g_Camera.yaw      = -90.0f;
    g_Camera.pitch    = 8.0f;
    Camera_CalculateLook(&g_Camera);
    RebuildTrees();
}

static bool EditU32(const char* label, s32 id, u32* value, s32 mn, s32 mx)
{
    f32 f = (f32)*value;
    if (!UIEditIntID(label, id, &f, mn, mx)) return false;
    *value = (u32)f;
    return true;
}

static bool EditF32(const char* label, s32 id, f32* value, f32 mn, f32 mx)
{
    return UIEditFloatID(label, id, value, mn, mx, (mx - mn) * 0.005f, 3);
}

static bool Header(Clay_ElementId id, const char* label, bool* open)
{
    *open ^= UICollapsingHeader(id, UIStr(label), *open);
    return *open;
}

static bool EditLevel(TreeBranchLevel* level, s32 id)
{
    bool changed = false;
    changed |= EditU32("Branches", id, &level->count, 0, 60);
    changed |= UICheckboxID("Terminal branch", id, &level->terminal);
    changed |= EditF32("Start", id, &level->start, 0.0f, 1.0f);
    changed |= EditF32("End", id, &level->end, 0.0f, 1.0f);
    changed |= EditF32("Angle", id, &level->angle, 0.0f, 90.0f);
    changed |= EditF32("Length", id, &level->length, 0.05f, 1.0f);
    changed |= EditF32("Radius", id, &level->radius, 0.05f, 0.8f);
    changed |= EditU32("Segments", id, &level->segments, 1, 8);
    changed |= EditF32("Gnarl", id, &level->gnarl, 0.0f, 2.0f);
    changed |= EditF32("Up force", id, &level->upForce, -4.0f, 4.0f);
    changed |= EditF32("Broken chance", id, &level->brokenChance, 0.0f, 1.0f);
    return changed;
}

static bool EditTrunk(TreeTrunkDesc* trunk)
{
    bool changed = false;
    changed |= EditU32("Quality", 0, &trunk->quality, 1, 4);
    changed |= EditU32("Trunks", 0, &trunk->amount, 1, 6);
    changed |= EditF32("Spread", 0, &trunk->spread, 0.0f, 4.0f);
    changed |= EditF32("Height", 0, &trunk->height, 0.1f, 25.0f);
    changed |= EditF32("Radius bottom", 0, &trunk->radiusBottom, 0.0f, 2.0f);
    changed |= EditF32("Radius top", 0, &trunk->radiusTop, 0.0f, 0.5f);
    changed |= EditF32("Lean", 0, &trunk->lean, 0.0f, 2.0f);
    changed |= EditF32("Wobble", 0, &trunk->wobble, 0.0f, 2.0f);
    changed |= EditF32("Flare", 0, &trunk->flare, 0.0f, 3.0f);
    changed |= EditF32("Flare height", 0, &trunk->flareHeight, 0.01f, 1.0f);
    changed |= EditF32("Flare lobes", 0, &trunk->flareLobes, 0.0f, 1.0f);
    changed |= EditF32("Sink depth", 0, &trunk->sinkDepth, 0.0f, 2.0f);
    return changed;
}

static bool EditLeaves(TreeFoliageDesc* leaves)
{
    bool changed = false;
    changed |= UIDropdown("Leaf texture", TreeLeafTextureNames, TREE_NUM_LEAF_TEXTURES, &leaves->texture);
    changed |= EditU32("Leaves per branch", 0, &leaves->count, 0, 50);
    changed |= UICheckbox("Tip leaf", &leaves->tipLeaf);
    changed |= UICheckbox("Crossed cards", &leaves->crossed);
    changed |= EditF32("Leaf size", 0, &leaves->size, 0.05f, 3.0f);
    changed |= EditF32("Leaf width", 0, &leaves->width, 0.1f, 3.0f);
    changed |= EditF32("Size variance", 0, &leaves->sizeVariance, 0.0f, 0.9f);
    changed |= EditF32("Length influence", 0, &leaves->lengthInfluence, 0.0f, 1.0f);
    changed |= EditF32("Leaf start", 0, &leaves->start, 0.0f, 1.0f);
    changed |= EditF32("Leaf angle", 0, &leaves->angle, 0.0f, 90.0f);
    changed |= EditF32("Gravity", 0, &leaves->gravity, 0.0f, 1.0f);
    changed |= EditF32("Canopy normals", 0, &leaves->canopyNormals, 0.0f, 1.0f);
    changed |= EditF32("Inner brightness", 0, &leaves->innerAO, 0.0f, 1.0f);
    return changed;
}

static void LoadSelected(void)
{
    gTrees.desc = TreeDescLoad((TreePreset)gTrees.preset);
    gTrees.dirty = true;
}

void DrawTreeEditorWindow(bool* open)
{
    Clay_ElementId windowID = (Clay_ElementId){ .id = StringToHash("TreesWindow", 5381u) };
    if (!UIBeginWindowId(windowID, "Trees", (float2){ 560.0f, 18.0f }, (float2){ 420.0f, 700.0f }, open, 0u)) return;

    if (!gTrees.loaded)
    {
        gTrees.loaded = true;
        gTrees.trunkOpen = gTrees.leavesOpen = true;
        LoadSelected();
    }

    CLAY(CLAY_ID("TreeEditorScroll"), UIScrollPanelDeclaration(UIWindowRemainingHeight(windowID, CLAY_ID("TreeEditorScroll"), 0.0f), 6u)) {
        UIText("Preview replaces the active scene, not saved (unsaved scene changes are lost).");
        Clay_Dimensions size = { 200.0f, 26.0f };
        if (UIButton(PreviewActive() ? "Rebuild preview scene" : "Create preview scene", size, false)) BuildScene();

        static const char* presets[TreePreset_Count];
        for (u32 i = 0; i < TreePreset_Count; i++) presets[i] = TreePresetName((TreePreset)i);
        if (UIDropdown("Tree", presets, TreePreset_Count, &gTrees.preset)) LoadSelected();

        if (UIButton("Save and apply", size, false) && TreeDescSave((TreePreset)gTrees.preset, &gTrees.desc))
            Foliage_ReloadTrees();
        if (UIButton("Reset to preset", size, false))
        {
            TreeDescRemove((TreePreset)gTrees.preset);
            LoadSelected();
            Foliage_ReloadTrees();
        }
        UIText("Terrain places Oak, Ash, Spruce and Bush.");
        UISliderFloatValue("Wind", &g_RenderSettings.windStrength, 0.0f, 1.0f, 2);

        TreeDesc* desc = &gTrees.desc;
        bool changed = false;
        UIDivider(CLAY_ID("TreesDivider"));
        changed |= EditF32("Scale", 0, &desc->scale, 0.5f, 12.0f);
        changed |= EditU32("Seed", 0, &desc->seed, 0, 1000000);
        changed |= UICheckbox("Create trunk", &desc->createTrunk);
        changed |= UIDropdown("Bark texture", TreeBarkTextureNames, TREE_NUM_BARK_TEXTURES, &desc->barkTexture);
        changed |= UIColorEdit3("Bark color", desc->barkColor);
        changed |= EditU32("Branch levels", 0, &desc->numLevels, 0, TREE_MAX_LEVELS);

        if (Header(CLAY_ID("TreesTrunk"), "Trunk", &gTrees.trunkOpen))
            changed |= EditTrunk(&desc->trunk);

        static const char* levelNames[TREE_MAX_LEVELS] = { "Branch level 1", "Branch level 2", "Branch level 3" };
        for (u32 l = 0; l < desc->numLevels; l++)
            if (Header(CLAY_IDI("TreesLevel", l), levelNames[l], &gTrees.levelOpen[l]))
                changed |= EditLevel(&desc->levels[l], (s32)l + 1);

        if (Header(CLAY_ID("TreesRoots"), "Roots", &gTrees.rootsOpen))
        {
            changed |= UICheckbox("Has roots", &desc->hasRoots);
            if (desc->hasRoots) changed |= EditLevel(&desc->roots, (s32)TREE_MAX_LEVELS + 1);
        }

        if (Header(CLAY_ID("TreesLeaves"), "Leaves", &gTrees.leavesOpen))
            changed |= EditLeaves(&desc->foliage);

        gTrees.dirty |= changed;
    }
    UIEndWindow();

    // not while dragging a value, generating takes a moment
    if (gTrees.dirty && PreviewActive() && !GetMouseDown(MouseButton_Left)) RebuildTrees();
}
