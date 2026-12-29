#include "Include/Slug.h"
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"
#include "Include/TouchControls.h"
#include "Include/Platform.h"
#include "Include/Camera.h"
#include "Include/FileSystem.h"
#include "Include/Graphics.h"
#include "Include/ShaderPack.h"
#include "Include/Script.h"
#include "Include/Random.h"
#include "Include/Rendering.h"
#include "Include/Algorithm.h"
#include "Include/Scene.h"
#include "Include/SceneSerializer.h"
#include "Include/Terrain.h"
#include "Include/Ragdoll.h"
#include "Include/Raycast.h"
#include "Include/ImageBake.h"
#include "Math/Color.h"
#include "EditorInternal.h"
#include "../UI/WindowButtonIcons.inl"

#define EDITOR_UI_LAYOUT_PATH "EditorUI.txt"
#define EDITOR_TAB_BAR_HEIGHT 40.0f


#ifdef __ANDROID__
int AndroidProp(const char* name, int fallback); // Main.c, adb shell setprop debug.cengine.<name>
#endif

// tab bar dropdowns, each window row below lands in one of them
typedef enum EditorMenu_
{
    EditorMenu_Scene,
    EditorMenu_Windows,
    EditorMenu_Publish,
    EditorMenu_Count
} EditorMenu;

static const char* const kEditorMenuNames[EditorMenu_Count] = { "Scene", "Windows", "Publish" };

typedef struct EditorWindowDesc_
{
    const char*      label;         // row in the tab bar menu
    EditorMenu       menu;
    EditorDrawWindow draw;
    bool             openByDefault;
} EditorWindowDesc;

// every editor window. to add one: write void DrawFooWindow(bool* open) in its own file,
// declare it in EditorInternal.h and add a row here. rows are drawn and listed in this order
static const EditorWindowDesc kEditorWindows[] = {
    { "Scene",     EditorMenu_Scene,   DrawSceneWindow,      false },
    { "Textures",  EditorMenu_Scene,   DrawTexturesWindow,   false },
    { "Terrain",   EditorMenu_Scene,   DrawTerrainWindow,    false },
    { "View",      EditorMenu_Windows, DrawSceneViewWindow,  false }, // closed = the scene fills the whole window
    { "Settings",  EditorMenu_Windows, DrawSettingsWindow,   false },
    { "Assets",    EditorMenu_Windows, DrawAssetsWindow,     false },
    { "Console",   EditorMenu_Windows, DrawConsoleWindow,    false },
    { "Test",      EditorMenu_Windows, DrawTestWindow,       false },
    { "Publish",   EditorMenu_Publish, DrawPublishWindow,    false },
    { "Audio",     EditorMenu_Windows, DrawAudioWindow,      false },
    { "Particles", EditorMenu_Windows, DrawParticlesWindow,  false },
    { "Trees",     EditorMenu_Windows, DrawTreeEditorWindow, false },
    { "Graphics",  EditorMenu_Windows, DrawGraphicsWindow,   true  },
};

#define EDITOR_WINDOW_COUNT ARRAY_SIZE(kEditorWindows)
STATIC_ASSERT(EDITOR_WINDOW_COUNT <= 32u, "open mask is a u32");

typedef struct Editor_
{
    bool ShowFps;
    bool WindowOpen[EDITOR_WINDOW_COUNT];

    UIImageData LogoImage;
    UIImageData MinimizeImage;
    UIImageData MaximizeImage;
    UIImageData RestoreImage;
    UIImageData CloseImage;
    Texture     LogoTexture;
    Texture     MinimizeTexture;
    Texture     MaximizeTexture;
    Texture     RestoreTexture;
    Texture     CloseTexture;

    u32              TabBarButtonBoxCount;
    f32              TabBarHitTestHeight;
    Clay_BoundingBox TabBarButtonBoxes[16];

    u32 MinimizePixels[64 * 64];
    u32 MaximizePixels[64 * 64];
    u32 RestorePixels[64 * 64];
    u32 ClosePixels[64 * 64];
} Editor;

static Editor gEditor;

static void DrawFpsOverlay(void)
{
    static char fpsText[32] = "fps:0";
    static char msText[128] = "ms:0";
    static f32 accumulatedTime = 0.0f;
    static u32 accumulatedFrames = 0u;
    static bool initialized = false;
    static int fpsLen = 1, msLen = 1;
    f32 dt = GetDeltaTime();

    if (dt > 0.0f)
    {
        accumulatedTime += dt;
        accumulatedFrames++;
    }

    if (!initialized || accumulatedTime >= 0.25f)
    {
        f32 averageDt = (accumulatedFrames > 0u) ? accumulatedTime / (f32)accumulatedFrames : dt;
        int fps = (averageDt > 1.0e-6f) ? (int)((1.0f / averageDt) + 0.5f) : 0;
        f32 ms = averageDt * 1000.0f;
        fpsLen = IntToString(fpsText + 4, (int64_t)fps, 0);
        fpsText[4 + fpsLen] = '\0';
        msLen = FloatToString(msText + 3, ms, 2);
        msText[3 + msLen] = '\0';
    #ifdef __ANDROID__
        static f32 logTime = 0.0f;
        logTime += accumulatedTime;
        if (logTime >= 2.0f)
        {
            logTime = 0.0f;
            u64 terrainIndices = 0u;
            for (u32 i = 0; i < g_NumTerrainChunkDraws; i++) terrainIndices += g_TerrainChunkDraws[i].indexCount;
            SDL_Log("perf: %d fps %.2f ms, terrain draws %u triangles %llu", fps, ms, g_NumTerrainChunkDraws, terrainIndices / 3u); // adb logcat -s SDL/APP
        }
    #endif
        accumulatedTime = 0.0f;
        accumulatedFrames = 0u;
        initialized = true;
    }

    f32 w = UIScreenW();
    float2 fpsSize = SlugCalcTextSizeN(NULL, fpsText, fpsLen + 4, 32.0f);
    float2 msSize = SlugCalcTextSizeN(NULL, msText, msLen + 3, 32.0f);
    SlugAppendText2DN(NULL, fpsText, fpsLen + 4, (float2){ w - fpsSize.x - 12.0f, 52.0f }, 32.0f, 0xFFCCCCFF);
    SlugAppendText2DN(NULL, msText, msLen + 3, (float2){ w - msSize.x - 12.0f, 88.0f }, 32.0f, 0xFFCCCCFF);
}

static u32 EditorOpenWindowMask(void)
{
    u32 mask = 0u;
    for (u32 i = 0u; i < EDITOR_WINDOW_COUNT; i++) mask |= (u32)gEditor.WindowOpen[i] << i;
    return mask;
}

void EditorSaveUILayout(void)
{
    if (Gameplay_Playing()) return; // the windows hidden for Play must not be saved as closed
    const char* layoutPath = ConcatWithTempPath(EDITOR_UI_LAYOUT_PATH, sizeof(EDITOR_UI_LAYOUT_PATH));
    if (!layoutPath) { AX_WARN("no temp path for the ui layout"); return; }
    UIWindowSaveLayout(layoutPath);
    ArenaPopGlobal(4096);
}

static bool EditorWindowIsMaximized(void)
{
    return (SDL_GetWindowFlags(g_SDLWindow) & SDL_WINDOW_MAXIMIZED) != 0u;
}

static void EditorToggleWindowMaximized(void)
{
    if (EditorWindowIsMaximized()) SDL_RestoreWindow(g_SDLWindow);
    else SDL_MaximizeWindow(g_SDLWindow);
}

static bool EditorPointInBox(Clay_BoundingBox box, f32 x, f32 y)
{
    return x >= box.x && y >= box.y && x <= box.x + box.width && y <= box.y + box.height;
}

static void EditorCacheTabBarButtonBox(Clay_ElementId id)
{
    if (gEditor.TabBarButtonBoxCount >= ARRAY_SIZE(gEditor.TabBarButtonBoxes)) return;
    Clay_ElementData data = Clay_GetElementData(id);
    if (!data.found) return;
    gEditor.TabBarButtonBoxes[gEditor.TabBarButtonBoxCount++] = data.boundingBox;
}

static Clay_Color EditorButtonColor(bool hovered, bool selected)
{
    if (hovered) return UIGetClayColor(UIColor_Hovered);
    if (selected) return UIGetClayColor(UIColor_SelectedBorder);
    return UIGetClayColor(UIColor_Quad);
}

static bool EditorTabBarIconButton(Clay_ElementId id, UIImageData* image, Clay_Dimensions size)
{
    bool clicked = false;
    f32 radius = UIFloatStackZero(UIFloat_CornerRadius) ? size.height * 0.5f : UIGetFloat(UIFloat_CornerRadius);
    CLAY(id, {
        .layout = {
            .sizing = { CLAY_SIZING_FIXED(size.width), CLAY_SIZING_FIXED(size.height) },
            .childAlignment = { CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER }
        },
        .backgroundColor = EditorButtonColor(Clay_Hovered(), false),
        .cornerRadius = CLAY_CORNER_RADIUS(radius),
        .border = { .color = UIGetClayColor(UIColor_Border), .width = CLAY_BORDER_ALL(UIGetFloat(UIFloat_BorderWidth)) }
    }) {
        if (UIClicked()) clicked = true;
        if (image && image->texture)
        {
            CLAY(CLAY_ID_LOCAL("Icon"), {
                .layout = { .sizing = { CLAY_SIZING_FIXED(16.0f), CLAY_SIZING_FIXED(16.0f) } },
                .image = { .imageData = image }
            }) {}
        }
    }
    return clicked;
}

// a tab bar dropdown listing every window of the menu, clicking a row flips that window open/closed
static void EditorWindowMenu(EditorMenu menu)
{
    UIMenuItem items[EDITOR_WINDOW_COUNT + PUBLISH_PLATFORM_COUNT + 1u];
    u8 windowIndex[EDITOR_WINDOW_COUNT];
    u32 count = 0u;
    for (u32 i = 0u; i < EDITOR_WINDOW_COUNT; i++)
    {
        if (kEditorWindows[i].menu != menu) continue;
        items[count].label = kEditorWindows[i].label;
        items[count].checked = gEditor.WindowOpen[i];
        windowIndex[count++] = (u8)i;
    }

    // the publish menu also starts publishes: one row per game platform and the engine, after the window row
    u32 windowRows = count;
    static char gameLabels[PUBLISH_PLATFORM_COUNT][24]; // static: the ui reads the label text after this function returned
    if (menu == EditorMenu_Publish)
    {
        for (u32 p = 0u; p < PUBLISH_PLATFORM_COUNT; p++)
        {
            const char* name = PublishPlatformName(p);
            u32 len = 0u;
            const char* prefix = "Game: ";
            while (prefix[len]) { gameLabels[p][len] = prefix[len]; len++; }
            for (u32 c = 0u; name[c] && len + 1u < sizeof(gameLabels[p]); c++) gameLabels[p][len++] = name[c];
            gameLabels[p][len] = '\0';
            items[count].label = gameLabels[p];
            items[count++].checked = false;
        }
        items[count].label = "Engine";
        items[count++].checked = false;
    }

    Clay_ElementId id = Clay_GetElementId(UIStr(kEditorMenuNames[menu]));
    s32 clicked = UIMenuButton(id, UIStr(kEditorMenuNames[menu]), (Clay_Dimensions){ UIGetFloat(UIFloat_ButtonSize), 25.0f }, items, count);
    if (clicked < 0) return;
    if ((u32)clicked < windowRows) gEditor.WindowOpen[windowIndex[clicked]] ^= true;
    else if ((u32)clicked - windowRows < PUBLISH_PLATFORM_COUNT) PublishStartGame(1u << ((u32)clicked - windowRows));
    else PublishStartEngine();
}

static bool EditorPointInCachedTabBarButton(f32 x, f32 y)
{
    for (u32 i = 0; i < gEditor.TabBarButtonBoxCount; i++)
        if (EditorPointInBox(gEditor.TabBarButtonBoxes[i], x, y)) return true;
    return false;
}

static SDL_HitTestResult SDLCALL EditorWindowHitTest(SDL_Window* window, const SDL_Point* area, void* data)
{
    (void)data;
    if (!window || !area) return SDL_HITTEST_NORMAL;

    SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    if ((flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN)) != 0u) return SDL_HITTEST_NORMAL;

    int width, height;
    SDL_GetWindowSize(window, &width, &height);

    const int edge = 8;
    bool left   = area->x >= 0 && area->x < edge;
    bool right  = area->x >= width - edge && area->x < width;
    bool top    = area->y >= 0 && area->y < edge;
    bool bottom = area->y >= height - edge && area->y < height;

    if (top && left)     return SDL_HITTEST_RESIZE_TOPLEFT;
    if (top && right)    return SDL_HITTEST_RESIZE_TOPRIGHT;
    if (bottom && left)  return SDL_HITTEST_RESIZE_BOTTOMLEFT;
    if (bottom && right) return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
    if (left)   return SDL_HITTEST_RESIZE_LEFT;
    if (right)  return SDL_HITTEST_RESIZE_RIGHT;
    if (top)    return SDL_HITTEST_RESIZE_TOP;
    if (bottom) return SDL_HITTEST_RESIZE_BOTTOM;

    // the tab bar is laid out in ui units, the hit test point is in window coordinates
    f32 uiX = (f32)area->x * UIScreenW() / (f32)(width  > 0 ? width  : 1);
    f32 uiY = (f32)area->y * UIScreenH() / (f32)(height > 0 ? height : 1);
    if (uiY < gEditor.TabBarHitTestHeight && !EditorPointInCachedTabBarButton(uiX, uiY))
        return SDL_HITTEST_DRAGGABLE;

    return SDL_HITTEST_NORMAL;
}


//------------------------------------------------------------------------
// play mode: Play snapshots the scene (terrain included) and the editor camera, starts the gameplay module in the
// open scene. Stop shuts the module down, reopens the snapshot and gives the camera back. the game runs on the
// engine's normal frame, so hot reload and the editor windows keep working while it plays

#if !defined(IS_WEB) && !defined(__ANDROID__)
#define EDITOR_PLAY_AVAILABLE 1
#else
#define EDITOR_PLAY_AVAILABLE 0
#endif

#define EDITOR_PLAY_SNAPSHOT "Cache/PlaySnapshot.scene"

extern void EditorSceneResetState(void); // SceneEditor.c
extern void TerrainEditorSceneChanged(void);

typedef struct EditorPlay_
{
    Camera camera;               // the editor view, back on Stop
    char   scenePath[512];       // the scene as the editor had it, the snapshot is only a stand in
    bool   stopPending;          // waiting for the game's worker threads
} EditorPlay;

static EditorPlay gPlay;

bool EditorPlaying(void) { return Gameplay_Playing(); }

static void PlayDeleteSnapshot(void)
{
    char terrainPath[512];
    SceneTerrainPath(EDITOR_PLAY_SNAPSHOT, terrainPath, sizeof(terrainPath));
    RemoveFile(EDITOR_PLAY_SNAPSHOT);
    RemoveFile(terrainPath);
}

static bool PlayWriteSnapshot(Scene* scene)
{
    EnsurePath(EDITOR_PLAY_SNAPSHOT);
    if (!SceneSerializer_Save(scene, EDITOR_PLAY_SNAPSHOT))
    {
        AX_WARN("play: snapshot of the scene failed, not starting");
        return false;
    }
    char terrainPath[512];
    SceneTerrainPath(EDITOR_PLAY_SNAPSHOT, terrainPath, sizeof(terrainPath));
    if (tGetEnabled())
    {
        if (!Terrain_SaveWorld(terrainPath))
        {
            AX_WARN("play: snapshot of the terrain failed, not starting");
            return false;
        }
    }
    else RemoveFile(terrainPath);
    return true;
}

static bool gPlayWindowOpen[EDITOR_WINDOW_COUNT]; // windows open before Play, restored on stop

static void PlayStart(void)
{
    Scene* scene = GetActiveScene();
    if (!scene) { AX_WARN("play: no scene is open"); return; }
    if (Gameplay_Playing() || !Gameplay_Present()) return;
    if (!PlayWriteSnapshot(scene)) return;

    SDL_strlcpy(gPlay.scenePath, Scene_GetActivePath(), sizeof(gPlay.scenePath));
    gPlay.camera = g_Camera;
    gPlay.stopPending = false;
    EditorGizmoClear(); // no selection while playing, the scene is never touched by the gizmos
    if (!Gameplay_Start())
    {
        PlayDeleteSnapshot();
        return;
    }
    // only the tab bar while playing, its menus still open any window
    for (u32 i = 0u; i < EDITOR_WINDOW_COUNT; i++)
    {
        gPlayWindowOpen[i] = gEditor.WindowOpen[i];
        gEditor.WindowOpen[i] = false;
    }
}

// the game's worker threads may still load into the scene, the stop waits one frame at a time for them
static void PlayStop(void)
{
    if (Gameplay_StopBusy()) { gPlay.stopPending = true; return; }
    gPlay.stopPending = false;

    SDL_SetWindowRelativeMouseMode(g_SDLWindow, false);
    Gameplay_BeginStop();
    Gameplay_BeginReopen();
    if (!Scene_OpenActive(EDITOR_PLAY_SNAPSHOT, NULL))
    {
        AX_ERROR("play: the scene snapshot did not load, the editor continues with an empty scene");
        Scene_NewActive();
    }
    else
    {
        // the snapshot is a stand in, the editor scene is the one before Play
        SDL_strlcpy(g_SceneManager.ActiveScenePath, gPlay.scenePath, sizeof(g_SceneManager.ActiveScenePath));
        PlayDeleteSnapshot();
    }
    Gameplay_EndStop();

    int2 size = g_Camera.viewportSize;
    g_Camera = gPlay.camera;
    Camera_RecalculateProjection(&g_Camera, size.x, size.y); // the window may have changed while playing
    Camera_CalculateLook(&g_Camera);
    g_Camera.lookLocked = false;
    TouchControlsSetPlaying(false);
    for (u32 i = 0u; i < EDITOR_WINDOW_COUNT; i++) gEditor.WindowOpen[i] = gPlayWindowOpen[i];
    UIWindowKeepDepthOnReopen();
    UIWindowMarkLayoutChanged();
    EditorSceneResetState();
    TerrainEditorSceneChanged();
}

static void EditorPlayUpdate(void)
{
    if (!EDITOR_PLAY_AVAILABLE) return;
    const bool ctrl = GetKeyDown(SDLK_LCTRL) || GetKeyDown(SDLK_RCTRL);
    const bool toggle = ctrl && GetKeyPressed(SDLK_P);
    const bool quit = Gameplay_ConsumeQuit();

    if (Gameplay_Playing())
    {
        if (toggle || quit || gPlay.stopPending) PlayStop();
    }
    else if (toggle) PlayStart();
}

// background work shown in the bottom right status panel
static void EditorReportTasks(void)
{
    SceneAsyncRequest* request = GetSceneManager()->asyncRequest;
    if (request)
    {
        const char* text = "Spawning bundle...";
        if (request->op == SceneAsyncOp_OpenScene) text = "Opening scene...";
        else if (request->op == SceneAsyncOp_ImportMesh) text = "Importing mesh...";
        UIStatusTask(text, -1.0f);
    }

    u32 done, total;
    if (ImageBake_Progress(false, &done, &total)) UIStatusTask("Compressing textures", (f32)done / (f32)total);
    if (ImageBake_Progress(true, &done, &total)) UIStatusTask("Mobile textures (background)", (f32)done / (f32)total);
#if !defined(IS_WEB)
    if (ShaderPackCompiling()) UIStatusTask("Compiling shaders", -1.0f);
#endif
#if defined(AX_HOT_RELOAD)
    if (Script_Compiling()) UIStatusTask("Compiling scripts", -1.0f);
#endif
    if (PublishRunning()) UIStatusTask("Publishing", -1.0f);
}

// ragdoll capsules (they only exist in play) and the skinned triangle under the mouse, in play under the crosshair
static void DrawDebugLines(void)
{
    if (!g_EditorSettings.DebugLines) return;
    Ragdoll_DebugDraw();
    v128f origin = VecLoad(&g_Camera.position.x), dir = VecLoad(&g_Camera.front.x);
    if (Gameplay_Playing())
    {
        // past the own body in third person
        f32 skip = g_Camera.mode == CameraMode_TPS ? g_Camera.distance + 1.5f : 1.5f;
        origin = VecAdd(origin, VecMulf(dir, skip));
    }
    else
    {
        if (!EditorSceneInteractAllowed()) return;
        RayV ray = ScreenPointToRay(&g_Camera, EditorSceneMouse());
        origin = ray.origin;
        dir = ray.dir;
    }
    VecSetW(origin, 0.0f);
    VecSetW(dir, 0.0f);
    Scene_DebugDrawRaycast(GetActiveScene(), origin, dir);
}

void EditorDrawUI(void)
{
    EditorPlayUpdate();
    const f32 tabBarHeight = EDITOR_TAB_BAR_HEIGHT;
    // static char textArea[512] = "Text area 中文测试 日本語テスト\nArabic: العربية\nGreek: Ελληνικά";
    // UIText("SDF + Slug Immediate UI", (float2){ 56.0f, 56.0f });
    // UITextArea("Text Area", (float2){ 56.0f, 292.0f }, textArea, (u32)sizeof(textArea), (float2){ 520.0f, 160.0f });
      
    if (GetKeyPressed(SDLK_F7)) gEditor.ShowFps = !gEditor.ShowFps;
#ifdef __ANDROID__
    static bool fpsDefaultApplied = false;
    if (!fpsDefaultApplied) { gEditor.ShowFps = true; fpsDefaultApplied = true; } // no F7 on a phone
#endif

    int screenWidth = (int)UIScreenW(); // ui units, not window pixels
    int screenHeight = (int)UIScreenH();
    u16 borderWidth = (u16)UIGetFloat(UIFloat_BorderWidth);

    UIWindowSetTopInset(tabBarHeight);

    u32 openMaskBefore = EditorOpenWindowMask();
    UIPushFloat(UIFloat_BorderWidth, 0.0f);
    CLAY(CLAY_ID("TabBar"), {
        .layout = {
            .sizing = { CLAY_SIZING_FIXED(screenWidth), CLAY_SIZING_FIXED(tabBarHeight) },
            .childAlignment = { .x = CLAY_ALIGN_X_LEFT, .y = CLAY_ALIGN_Y_CENTER },
            .layoutDirection = CLAY_LEFT_TO_RIGHT
        },
        .backgroundColor = UIPanelColor(),
    }) {

        CLAY(CLAY_ID("TabBarLeft"), {
            .layout = { 
                .sizing = { CLAY_SIZING_FIXED(screenWidth >> 1), CLAY_SIZING_GROW(0) },
                .childAlignment = { .x = CLAY_ALIGN_X_LEFT, .y = CLAY_ALIGN_Y_CENTER },
                .childGap = 15,
                .padding  = { 20, 0 },
                .layoutDirection = CLAY_LEFT_TO_RIGHT
            }
        }) {
            UIPushFloatAdd(UIFloat_TextScale, -0.15f);
            UIPushFloat(UIFloat_CornerRadius, 1.0f);
            if (gEditor.LogoImage.texture)
            {
                CLAY(CLAY_ID("TabBarLogo"), {
                    .layout = { .sizing = { CLAY_SIZING_FIXED(26.0f), CLAY_SIZING_FIXED(26.0f) } },
                    .image = { .imageData = &gEditor.LogoImage }
                }) {
                    if (UIClicked()) AX_LOG("C Engine logo clicked. The C is for chaos.");
                }
            }
            for (u32 menu = 0u; menu < EditorMenu_Count; menu++) EditorWindowMenu((EditorMenu)menu);

        #if !defined(IS_WEB)
            CLAY(CLAY_ID("TabBarCompileShaders"), {0}) // the box the window drag hit test skips
            {
                const bool compiling = ShaderPackCompiling();
                if (UIButtonFlags(compiling ? "Compiling..." : "Compile Shaders", (Clay_Dimensions){ UIGetFloat(UIFloat_ButtonSize), 25.0f }, compiling, UIButtonFlag_FitText))
                    ShaderPackCompile();
            }
        #endif

        #if defined(AX_HOT_RELOAD)
            CLAY(CLAY_ID("TabBarCompileScripts"), { .layout = { .childGap = 8, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } })
            {
                const bool compiling = Script_Compiling();
                if (UIButtonFlags(compiling ? "Compiling..." : "Compile Scripts", (Clay_Dimensions){ UIGetFloat(UIFloat_ButtonSize), 25.0f }, compiling, UIButtonFlag_FitText))
                    Script_Compile();
                UICheckbox("Auto", Script_AutoCompile());
            }
        #endif

        #if !defined(IS_WEB) && !defined(__ANDROID__)
            if (Gameplay_Present())
            {
                CLAY(CLAY_ID("TabBarPlay"), {0})
                {
                    const bool playing = Gameplay_Playing();
                    UIButtonPushColors(UCOLOR_SUCCESS, playing ? UCOLOR_RED : UCOLOR_DARK_GREEN, playing ? UCOLOR_DARK_RED : UCOLOR_GREEN);
                    if (UIButtonFlags(playing ? "Stop (Ctrl+P)" : "Play (Ctrl+P)", (Clay_Dimensions){ UIGetFloat(UIFloat_ButtonSize), 25.0f }, playing, UIButtonFlag_FitText))
                    {
                        if (playing) gPlay.stopPending = true;
                        else PlayStart();
                    }
                    UIButtonPopColors();
                }
            }
        #endif

            UIPopFloat(UIFloat_CornerRadius);
            UIPopFloat(UIFloat_TextScale);
        }

        CLAY(CLAY_ID("TabBarRight"), {
            .layout = { 
                .sizing = { CLAY_SIZING_FIXED((screenWidth >> 1) - 10), CLAY_SIZING_GROW(0) },
                .childAlignment = { .x = CLAY_ALIGN_X_RIGHT, .y = CLAY_ALIGN_Y_CENTER },
                .childGap = 15,
            }
        }) {
            UIPushFloat(UIFloat_CornerRadius, 9.0f);
            UIButtonPushColors(UCOLOR_GOLD, UCOLOR_GOLD, UCOLOR_ORANGE);
            
            if (EditorTabBarIconButton(CLAY_ID("TabBarMinimizeProgram"), &gEditor.MinimizeImage, (Clay_Dimensions) { 23, 23 }))
            {
                SDL_MinimizeWindow(g_SDLWindow);
            }

            UIButtonPushColors(UCOLOR_SUCCESS, UCOLOR_DARK_GREEN, UCOLOR_GREEN);
            if (EditorTabBarIconButton(CLAY_ID("TabBarMaximizeProgram"), EditorWindowIsMaximized() ? &gEditor.RestoreImage : &gEditor.MaximizeImage, (Clay_Dimensions) { 23, 23 }))
            {
                EditorToggleWindowMaximized();
            }
 
            UIButtonPushColors(UCOLOR_ERROR, UCOLOR_DARK_RED, UCOLOR_RED);
            if (EditorTabBarIconButton(CLAY_ID("TabBarExitProgram"), &gEditor.CloseImage, (Clay_Dimensions) { 23, 23 }))
            {
                extern void DestroyMain();
                DestroyMain();
            }
         
            UIPopFloat(UIFloat_CornerRadius);
            UIButtonPopColors();
            UIButtonPopColors();
            UIButtonPopColors();
        }
    }

    gEditor.TabBarButtonBoxCount = 0u;
    for (u32 menu = 0u; menu < EditorMenu_Count; menu++)
        EditorCacheTabBarButtonBox(Clay_GetElementId(UIStr(kEditorMenuNames[menu])));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarCompileShaders"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarCompileScripts"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarPlay"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarMinimizeProgram"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarMaximizeProgram"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarExitProgram"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarLogo"));

    UIPopFloat(UIFloat_BorderWidth);
    if (gEditor.ShowFps) DrawFpsOverlay();
    if (!EditorSceneViewActive() && !Gameplay_Playing()) DrawSceneLightGizmos(&g_Camera);
    DrawDebugLines();
    for (u32 i = 0u; i < EDITOR_WINDOW_COUNT; i++) kEditorWindows[i].draw(&gEditor.WindowOpen[i]);
    MaterialEditorUpdate();

    if (EditorOpenWindowMask() != openMaskBefore) UIWindowMarkLayoutChanged();
    if (UIWindowConsumeLayoutChanged() && g_EditorSettings.ContinueLastUI) EditorSaveUILayout();

    EditorSceneViewEndFrame();

    EditorReportTasks();
    UIStatusDraw();

    TouchControlsDraw(); // on top of everything, no-op until a finger touched the screen
}

bool EditorInit()
{
    gEditor.TabBarHitTestHeight = EDITOR_TAB_BAR_HEIGHT;
    if (!SDL_SetWindowHitTest(g_SDLWindow, EditorWindowHitTest, NULL))
        AX_WARN("failed to set editor window hit test: %s", SDL_GetError());

    gEditor.LogoTexture = rImportTexture("Assets/Icons/CLogo.png", TexFlags_MipMap, "EditorLogo");
    gEditor.LogoImage   = UIImageFromTexture(&gEditor.LogoTexture);
	const u32 color = 0xFF115694;
    gEditor.MinimizeTexture = Create64pxBitTexture(EditorMinimizeIconRows, gEditor.MinimizePixels, color, "EditorMinimizeIcon");
    gEditor.MaximizeTexture = Create64pxBitTexture(EditorMaximizeIconRows, gEditor.MaximizePixels, color, "EditorMaximizeIcon");
    gEditor.RestoreTexture  = Create64pxBitTexture(EditorRestoreIconRows , gEditor.RestorePixels , color, "EditorRestoreIcon");
    gEditor.CloseTexture    = Create64pxBitTexture(EditorCloseIconRows   , gEditor.ClosePixels   , color, "EditorCloseIcon");
    gEditor.MinimizeImage = UIImageFromTexture(&gEditor.MinimizeTexture);
    gEditor.MaximizeImage = UIImageFromTexture(&gEditor.MaximizeTexture);
    gEditor.RestoreImage  = UIImageFromTexture(&gEditor.RestoreTexture);
    gEditor.CloseImage    = UIImageFromTexture(&gEditor.CloseTexture);
    for (u32 i = 0u; i < EDITOR_WINDOW_COUNT; i++) gEditor.WindowOpen[i] = kEditorWindows[i].openByDefault;

    EditorSettingsLoad();
    if (g_EditorSettings.ContinueLastUI)
    {
        const char* layoutPath = ConcatWithTempPath(EDITOR_UI_LAYOUT_PATH, sizeof(EDITOR_UI_LAYOUT_PATH));
        if (layoutPath)
        {
            UIWindowLoadLayout(layoutPath);
            ArenaPopGlobal(4096);
        }
    }
#ifdef __ANDROID__
    // adb shell setprop debug.cengine.scene 1: empty scene, measures the fixed render cost without terrain streaming
    if (AndroidProp("debug.cengine.scene", 0) == 1) return false;
#endif
#if defined(IS_WEB) || defined(__ANDROID__)
    // the web and android builds ship the gameplay scene only: terrain, foliage, character and tools (Web/assets.txt)
    return Scene_OpenActive("Assets/Scenes/Terrain.scene", NULL) != NULL;
#else
    if (g_EditorSettings.OpenLastScene && g_EditorSettings.LastScene[0])
        return Scene_OpenActive(g_EditorSettings.LastScene, NULL) != NULL;
    return false;
#endif
}
