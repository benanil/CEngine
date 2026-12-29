// editor settings persisted to EditorSettings.txt, plus the global physics settings
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"
#include "Include/FileSystem.h"
#include "Include/CTex.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Random.h"
#include "Include/Algorithm.h"
#include "Include/Graphics.h"
#include "Include/Physics.h"
#include "../EditorInternal.h"

#define EDITOR_SETTINGS_PATH    "EditorSettings.txt"
#define EDITOR_SETTINGS_VERSION 1
#define EDITOR_DPI_MIN  50u
#define EDITOR_DPI_MAX  200u
#define EDITOR_DPI_STEP 10u

EditorSettings g_EditorSettings = { .ContinueLastUI = true, .ShowLightIcons = true, .ShowProbeIcons = true, .PlayAnimations = true, .DpiPercent = 100u };
static bool gSettingsLoaded;

static void EditorApplyDpi(u32 percent)
{
    g_EditorSettings.DpiPercent = Minu32(Maxu32(percent, EDITOR_DPI_MIN), EDITOR_DPI_MAX);
    g_UIUserScale = (f32)g_EditorSettings.DpiPercent / 100.0f; // picked up by the next UIBeginFrame
}

void EditorSettingsSave(void)
{
    const char* path = ConcatWithTempPath(EDITOR_SETTINGS_PATH, sizeof(EDITOR_SETTINGS_PATH));
    if (!path) return;
    CTexWriter w;
    if (CTexWriterBegin(&w, path, "editorSettings", EDITOR_SETTINGS_VERSION))
    {
        CTexPushKey(&w, "open_last_scene");  CTexPushInt(&w, g_EditorSettings.OpenLastScene ? 1 : 0);
        CTexPushKey(&w, "continue_last_ui"); CTexPushInt(&w, g_EditorSettings.ContinueLastUI ? 1 : 0);
        CTexPushKey(&w, "show_light_icons"); CTexPushInt(&w, g_EditorSettings.ShowLightIcons ? 1 : 0);
        CTexPushKey(&w, "show_probe_icons"); CTexPushInt(&w, g_EditorSettings.ShowProbeIcons ? 1 : 0);
        CTexPushKey(&w, "play_animations");  CTexPushInt(&w, g_EditorSettings.PlayAnimations ? 1 : 0);
        CTexPushKey(&w, "debug_lines");      CTexPushInt(&w, g_EditorSettings.DebugLines ? 1 : 0);
        CTexPushKey(&w, "dpi_percent");      CTexPushInt(&w, (s64)g_EditorSettings.DpiPercent);
        CTexPushKey(&w, "last_scene");       CTexPushStr(&w, g_EditorSettings.LastScene);
        CTexWriterEnd(&w);
    }
    ArenaPopGlobal(4096);
}

void EditorSettingsLoad(void)
{
    if (gSettingsLoaded) return;
    gSettingsLoaded = true;

    const char* path = ConcatWithTempPath(EDITOR_SETTINGS_PATH, sizeof(EDITOR_SETTINGS_PATH));
    if (!path) return;
    CTexReader r;
    if (FileExist(path) && CTexReaderOpen(&r, path, "editorSettings", EDITOR_SETTINGS_VERSION))
    {
        while (CTexNextLine(&r))
        {
                 if (CTexKeyIs(&r, "open_last_scene"))  g_EditorSettings.OpenLastScene  = CTexReadInt(&r) != 0;
            else if (CTexKeyIs(&r, "continue_last_ui")) g_EditorSettings.ContinueLastUI = CTexReadInt(&r) != 0;
            else if (CTexKeyIs(&r, "show_light_icons")) g_EditorSettings.ShowLightIcons = CTexReadInt(&r) != 0;
            else if (CTexKeyIs(&r, "show_probe_icons")) g_EditorSettings.ShowProbeIcons = CTexReadInt(&r) != 0;
            else if (CTexKeyIs(&r, "play_animations"))  g_EditorSettings.PlayAnimations  = CTexReadInt(&r) != 0;
            else if (CTexKeyIs(&r, "debug_lines"))      g_EditorSettings.DebugLines      = CTexReadInt(&r) != 0;
            else if (CTexKeyIs(&r, "dpi_percent"))      EditorApplyDpi((u32)CTexReadInt(&r));
            else if (CTexKeyIs(&r, "last_scene"))       CTexReadStr(&r, g_EditorSettings.LastScene, sizeof(g_EditorSettings.LastScene));
            else AX_WARN("editor settings unknown key '%s'", r.key);
        }
        CTexReaderClose(&r);
    }
    ArenaPopGlobal(4096);
}

bool EditorPlayAnimations(void)
{
    EditorSettingsLoad();
    return g_EditorSettings.PlayAnimations;
}

void EditorSettingsSetLastScene(const char* path)
{
    EditorSettingsLoad();
    if (!path) return;
    u32 len = Minu32((u32)StringLength(path), sizeof(g_EditorSettings.LastScene) - 1u);
    MemCopy(g_EditorSettings.LastScene, path, len);
    g_EditorSettings.LastScene[len] = '\0';
    EditorSettingsSave();
}

void DrawSettingsWindow(bool* open)
{
    Clay_ElementId windowID = (Clay_ElementId) { .id = StringToHash("SettingsWindow", 5381u) };
    if (UIBeginWindowId(windowID, "Settings", (float2) { 18.0f, 18.0f }, (float2) { 500.0f, 760.0f }, open, 0u))
    {
        EditorSettingsLoad();

        CLAY_TEXT(CLAY_STRING("Editor"), CLAY_TEXT_CONFIG({
            .fontSize = 18,
            .textColor = UIGetClayColor(UIColor_Text)
        }));
        static char dpiText[32];
        SDL_snprintf(dpiText, sizeof(dpiText), "Editor DPI: %u%%", g_EditorSettings.DpiPercent);
        CLAY(CLAY_ID("SettingsDpiRow"), {
            .layout = {
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(34.0f) },
                .childGap = 10,
                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                .layoutDirection = CLAY_LEFT_TO_RIGHT
            }
        }) {
            // buttons, not a slider: rescaling while dragging would move the slider under the mouse
            CLAY_TEXT(UIStr(dpiText), CLAY_TEXT_CONFIG({ .fontSize = 15, .textColor = UIGetClayColor(UIColor_Text) }));
            u32 percent = g_EditorSettings.DpiPercent;
            if (UIButton("-", (Clay_Dimensions){ 32.0f, 30.0f }, false))     percent -= EDITOR_DPI_STEP;
            if (UIButton("+", (Clay_Dimensions){ 32.0f, 30.0f }, false))     percent += EDITOR_DPI_STEP;
            if (UIButton("Reset", (Clay_Dimensions){ 80.0f, 30.0f }, false)) percent = 100u;
            if (percent != g_EditorSettings.DpiPercent)
            {
                EditorApplyDpi(percent);
                EditorSettingsSave();
            }
        }
        bool openLast = g_EditorSettings.OpenLastScene;
        if (UICheckbox("Open last active scene on startup", &openLast))
        {
            g_EditorSettings.OpenLastScene = openLast;
            EditorSettingsSave();
        }
        bool continueUI = g_EditorSettings.ContinueLastUI;
        if (UICheckbox("Continue from last UI", &continueUI))
        {
            g_EditorSettings.ContinueLastUI = continueUI;
            EditorSettingsSave();
            
            if (continueUI) EditorSaveUILayout();
        }
        if (UICheckbox("Show local light icons", &g_EditorSettings.ShowLightIcons)) EditorSettingsSave();
        if (UICheckbox("Show reflection probe icons", &g_EditorSettings.ShowProbeIcons)) EditorSettingsSave();
        if (UICheckbox("Play animations in the scene", &g_EditorSettings.PlayAnimations)) EditorSettingsSave();
        if (UICheckbox("Ragdoll and ray lines", &g_EditorSettings.DebugLines)) EditorSettingsSave();
        CLAY_TEXT(CLAY_STRING("Last active scene:"), CLAY_TEXT_CONFIG({
            .fontSize = 13,
            .textColor = UIGetClayColor(UIColor_SubText)
        }));
        CLAY_TEXT(UIStr(g_EditorSettings.LastScene[0] ? g_EditorSettings.LastScene : "None"), CLAY_TEXT_CONFIG({
            .fontSize = 13,
            .textColor = UIGetClayColor(UIColor_Text)
        }));

        CLAY(CLAY_ID("SettingsButtons"), {
            .layout = {
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(34.0f) },
                .childGap = 10,
                .layoutDirection = CLAY_LEFT_TO_RIGHT
            }
        }) {
            if (UIButtonFlags("Clear Last Scene", (Clay_Dimensions){ 140.0f, 30.0f }, false, UIButtonFlag_FitText))
            {
                g_EditorSettings.LastScene[0] = '\0';
                EditorSettingsSave();
            }
        }

        UIDivider(CLAY_ID("SettingsPhysicsDivider"));
        CLAY_TEXT(CLAY_STRING("World Physics"), CLAY_TEXT_CONFIG({
            .fontSize = 18,
            .textColor = UIGetClayColor(UIColor_Text)
        }));

        // global (not per-scene); persisted to PhysicsSettings.txt and pushed live onto
        // the active world so edits take effect without reloading.
        Physics_Settings_Load();
        PhysicsSettings* phys = &g_PhysicsSettings;
        bool physChanged = UIEditFloat("Gravity", &phys->gravity[1], -1000.0f, 1000.0f, 0.02, 3);

        f32 substeps = (f32)phys->substepCount;
        if (UIEditInt("Substep count", &substeps, 1, 32))
        {
            phys->substepCount = (u32)substeps;
            physChanged = true;
        }

        physChanged |= UICheckbox("Enable sleeping", &phys->enableSleep);
        physChanged |= UICheckbox("Enable continuous collision", &phys->enableContinuous);

        // mesh colliders of dense meshes use render lod 1/2 (physics + acoustics), affects colliders built afterwards
        physChanged |= UIEditFloat("Collider max tris/m2 (0 = lod 0)", &phys->colliderMaxDensity, 0.0f, 1000.0f, 0.1, 1);
        f32 minTris = (f32)phys->colliderMinTriangles;
        if (UIEditInt("Collider lod min triangles", &minTris, 1, 100000))
        {
            phys->colliderMinTriangles = (u32)minTris;
            physChanged = true;
        }

        if (physChanged)
        {
            Physics_ApplyWorldSettings();
            Physics_Settings_Save();
        }

        UIEndWindow();
    }
}
