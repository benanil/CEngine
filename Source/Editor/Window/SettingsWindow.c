// editor settings persisted to EditorSettings.txt, plus the global physics settings
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"
#include "Include/FileSystem.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Random.h"
#include "Include/Algorithm.h"
#include "Include/Physics.h"
#include "../EditorInternal.h"

#define EDITOR_SETTINGS_PATH "EditorSettings.txt"

EditorSettings g_EditorSettings = { .ContinueLastUI = true };
static bool gSettingsLoaded;

static bool EditorLineStartsWith(const char* line, const char* prefix)
{
    while (*prefix)
        if (*line++ != *prefix++) return false;
    return true;
}

static void EditorSettingsSave(void)
{
    char text[1200];
    char* p = text;

    const char* openLine = g_EditorSettings.OpenLastScene ? "open_last_scene 1\n" : "open_last_scene 0\n";
    u32 openLen = (u32)StringLength(openLine);
    MemCopy(p, openLine, openLen); p += openLen;

    const char* uiLine = g_EditorSettings.ContinueLastUI ? "continue_last_ui 1\n" : "continue_last_ui 0\n";
    u32 uiLen = (u32)StringLength(uiLine);
    MemCopy(p, uiLine, uiLen); p += uiLen;

    const char* lastPrefix = "last_scene ";
    u32 prefixLen = (u32)StringLength(lastPrefix);
    MemCopy(p, lastPrefix, prefixLen); p += prefixLen;
    u32 pathLen = Minu32((u32)StringLength(g_EditorSettings.LastScene), 511u);
    MemCopy(p, g_EditorSettings.LastScene, pathLen); p += pathLen;
    *p++ = '\n';
    
    const char* path = ConcatWithTempPath(EDITOR_SETTINGS_PATH, sizeof(EDITOR_SETTINGS_PATH));
    if (!path) return;
    WriteAllBytes(path, text, (unsigned long)(p - text));
    ArenaPopGlobal(4096);
}

void EditorSettingsLoad(void)
{
    if (gSettingsLoaded) return;
    gSettingsLoaded = true;

    uint64_t size = 0;
    const char* path = ConcatWithTempPath(EDITOR_SETTINGS_PATH, sizeof(EDITOR_SETTINGS_PATH));
    if (!path || !FileExist(path)) return;
    char* text = ReadAllTextAlloc(path, &size, NULL);
    ArenaPopGlobal(4096);
    if (!text) return;

    const char* line = text;
    while (*line)
    {
        const char* end = line;
        while (*end && *end != '\n' && *end != '\r') end++;

        if (EditorLineStartsWith(line, "open_last_scene "))
            g_EditorSettings.OpenLastScene = line[16] == '1';
        else if (EditorLineStartsWith(line, "continue_last_ui "))
            g_EditorSettings.ContinueLastUI = line[17] == '1';
        else if (EditorLineStartsWith(line, "last_scene "))
        {
            const char* value = line + 11;
            u32 len = (u32)Minu64((u64)(end - value), sizeof(g_EditorSettings.LastScene) - 1u);
            MemCopy(g_EditorSettings.LastScene, value, len);
            g_EditorSettings.LastScene[len] = '\0';
        }

        line = end;
        while (*line == '\n' || *line == '\r') line++;
    }
    FreeAllText(text);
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
