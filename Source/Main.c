
#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_main.h>
#include <box3d/box3d.h>

#include "Include/Physics.h"
#include "Include/Platform.h"
#include "Include/SelfTest.h"
#include "Include/Algorithm.h"
#include "Include/Camera.h"
#include "Include/Rendering.h"
#include "Include/Random.h"
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"
#include "Include/Slug.h"
#include "Include/Editor.h"
#include "Include/Graphics.h"
#include "Include/Memory.h"
#include "Include/Animation.h"
#include "Include/BasisBinding.h"
#include "Include/Scene.h"
#include "Include/DemoScene.h"
#include "Include/Terrain.h"
#include "Include/Editor.h"
#include "Include/JobSystem.h"
#include "Include/AssetManager.h"
#include "Include/SceneSerializer.h"
#include "Include/Audio.h"
#include "Include/Profiler.h"
#include "Include/RenderDoc.h"
#include "Include/ParallelFor.h"
#include "Include/Raycast.h"
#include "Include/Script.h"
#include "Math/Quaternion.h"

#ifdef IS_WEB
// status line of Web/shell.html, empty hides it
static void WebStatus(const char* text)
{
    EM_ASM({ if (Module.setStatus) Module.setStatus(UTF8ToString($0)); }, text);
}
#endif

#ifndef GAME_WINDOW_TITLE
#define GAME_WINDOW_TITLE "C Engine"
#endif

static s32 done = 0;
static bool g_MainLoopTicking;
static bool   s_Bench;
static f32    s_BenchView[4] = { -6.0f, 0.0f, 0.0f, -5.0f }; // x, z, yaw, pitch
static f32    s_BenchDistance; // --distance: terrain view distance in meters, 0 keeps the settings
static f32    s_BenchScale;    // --scale: render scale, 0 keeps the settings

Camera       g_Camera;

static void MainSyncWindowSize(void)
{
    int width, height;
    SDL_GetWindowSize(g_SDLWindow, &width, &height);
    if ((width + height) == 0) return;

    if (PlatformCtx.WindowWidth != width || PlatformCtx.WindowHeight != height)
    {
        Camera_RecalculateProjection(&g_Camera, width, height);
        PlatformCtx.WindowWidth = width;
        PlatformCtx.WindowHeight = height;
    }
}

// --bench [x z yaw pitch]: fixed view, sun and weather at render scale 1, for repeatable gpu captures
// --dof: depth of field on (off by default), to capture its passes
// --distance m: terrain view distance, over whatever the saved settings say
// --scale s: render scale over --bench's 1, a gpu bound frame for shader timings
// --profile-after frames: when the capture starts, a long view distance streams for longer than the default
static void BenchInit(int argc, char* argv[])
{
    u32 captureAfter = 0u;
    for (int i = 1; i + 1 < argc; i++)
        if (SDL_strcmp(argv[i], "--profile-after") == 0) captureAfter = (u32)SDL_atoi(argv[i + 1]);

    for (int i = 1; i < argc; i++)
    {
        if (SDL_strcmp(argv[i], "--dof") == 0) g_RenderSettings.enableDOF = true;
        if (SDL_strcmp(argv[i], "--distance") == 0 && i + 1 < argc) s_BenchDistance = (f32)SDL_atof(argv[i + 1]);
        if (SDL_strcmp(argv[i], "--scale") == 0 && i + 1 < argc) s_BenchScale = (f32)SDL_atof(argv[i + 1]);
        if (SDL_strcmp(argv[i], "--ca") == 0) g_RenderSettings.enableChromaticAberration = true;
        if (SDL_strcmp(argv[i], "--profile-gpu") == 0) ProfilerRequestGpuCapture(captureAfter ? captureAfter : 900u); // after streaming settles
        if (SDL_strcmp(argv[i], "--profile-cpu") == 0)
        {
            ProfilerRequestCpuCapture(captureAfter ? captureAfter : 3000u); // without vsync the frames pass faster than the streaming
            g_RenderSettings.vsyncMode = VSync_Off;
        }
        if (SDL_strcmp(argv[i], "--bench") != 0) continue;
        s_Bench = true;
        if (i + 4 < argc)
        {
            s_BenchView[0] = (f32)SDL_atof(argv[i + 1]);
            s_BenchView[1] = (f32)SDL_atof(argv[i + 2]);
            s_BenchView[2] = (f32)SDL_atof(argv[i + 3]);
            s_BenchView[3] = (f32)SDL_atof(argv[i + 4]);
        }
        g_RenderSettings.renderScale     = 1.0f;
        g_RenderSettings.enableTimeOfDay = false;
        g_RenderSettings.enableWeather   = false;
        SceneSettings_Freeze();
    }
}

#ifdef __ANDROID__
#include <sys/system_properties.h>
int AndroidProp(const char* name, int fallback)
{
    char value[PROP_VALUE_MAX] = {0};
    return __system_property_get(name, value) > 0 ? SDL_atoi(value) : fallback;
}

// tuning without a rebuild: adb shell setprop debug.cengine.<name> <value>, read at startup
//   quality 0-3, scale percent, occlusion 0/1, msaa 1/2/4, shadow percent (distance), grass percent, fog 0/1, bloom 0/1, lights 0/1
static void AndroidApplyTuning(void)
{
    RenderSettings* s = &g_RenderSettings;
    ApplyQualityPreset((u32)AndroidProp("debug.cengine.quality", 0));
    int v;
    if ((v = AndroidProp("debug.cengine.scale", 0)) > 0)     s->renderScale = (f32)v * 0.01f;
    s->enableOcclusion = AndroidProp("debug.cengine.occlusion", 0) != 0; // the hi-z chain costs ~20 ms on a mid phone gpu
    if ((v = AndroidProp("debug.cengine.msaa", 0)) > 0)      s->msaaSamples = (u32)v;
    if ((v = AndroidProp("debug.cengine.shadow", 0)) > 0)    s->shadowMaxDistance = SHADOW_MAX_DISTANCE * (f32)v * 0.01f;
    if ((v = AndroidProp("debug.cengine.grass", -1)) >= 0)   s->grassDensity = (f32)v * 0.01f;
    if ((v = AndroidProp("debug.cengine.fog", -1)) >= 0)     s->enableHeightFog = v != 0;
    if ((v = AndroidProp("debug.cengine.bloom", -1)) >= 0)   s->enableBloom = v != 0;
    if ((v = AndroidProp("debug.cengine.lights", -1)) >= 0)  s->enableLocalLights = v != 0;
    if ((v = AndroidProp("debug.cengine.lod", 0)) > 0)       s->lodDistanceModifier = (f32)v * 0.01f;
    if ((v = AndroidProp("debug.cengine.terrain", 0)) > 0)   s->terrainDrawDistance = (f32)v; // meters
    SDL_Log("tuning: scale %.2f msaa %u occlusion %d shadow %.1f grass %.2f bloom %d lights %d", s->renderScale, s->msaaSamples,
            (int)s->enableOcclusion, s->shadowMaxDistance, s->grassDensity, (int)s->enableBloom, (int)s->enableLocalLights);
}
#endif

static void BenchApplyView(void)
{
    SceneHit hit;
    float3 origin = { s_BenchView[0], 300.0f, s_BenchView[1] };
    if (!tRaycastField(origin, (float3){ 0.0f, -1.0f, 0.0f }, 600.0f, &hit)) return;

    g_Camera.position = (float3){ origin.x, origin.y - hit.hit.t + 1.8f, origin.z };
    g_Camera.yaw      = s_BenchView[2];
    g_Camera.pitch    = s_BenchView[3];
    Camera_CalculateLook(&g_Camera);
    Camera_RecalculateView(&g_Camera);
}

void DestroyMain()
{
    done = 1;
}

static SDL_AppResult SDLCALL MainAppInit(void** appstate, int argc, char* argv[])
{
    (void)appstate;
    s32 msaa = 1;
    done = 0;

#if defined(__ANDROID__) || defined(IS_WEB)
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0"); // fingers drive the touch controls (Include/TouchControls.h), not the mouse
#endif
#ifdef __ANDROID__
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
        return SDL_APP_FAILURE;

#ifdef __ANDROID__
    const SDL_WindowFlags windowFlags = SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
#elif defined(GAME_BUILD)
    const SDL_WindowFlags windowFlags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY; // the os title bar, there is no editor tab bar
#else
    const SDL_WindowFlags windowFlags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_BORDERLESS;
#endif
    s32 width, height;
    wGetMonitorSize(&width, &height);
#ifndef __ANDROID__
    width -= width >> 3;
    height -= height >> 3;
#endif
    SDL_Window* window = SDL_CreateWindow(GAME_WINDOW_TITLE, width, height, windowFlags);
    g_SDLWindow = window;
    if (!window) {
        AX_ERROR("creating window failed!");
        return SDL_APP_FAILURE;
    }

    EditorConsoleInit();
    RenderDocInit(argc, argv); // before the GPU device exists
    GraphicsInit(msaa, window, width, height);
    TextureSystem_InitDevice();
    RendererInit();
#ifdef __ANDROID__
    AndroidApplyTuning();
    GraphicsApplyMSAASettings();
#elif defined(IS_MOBILE)
    ApplyQualityPreset(0u); // Low: mobile gpus and the mobile web build, after RendererInit set the defaults
    GraphicsApplyMSAASettings();
#endif

    InitBuffers();
    Physics_InitHooks();

    if (SelfTest_Requested(argc, argv))
        return SelfTest_Run() ? SDL_APP_SUCCESS : SDL_APP_FAILURE;

#ifdef IS_WEB
    WebStatus("Loading scene...");
    WebSetLoading(true);
    emscripten_sleep(0); // let the page paint the status before the first long load
#endif
    Renderer_LoadingScreen("Loading sounds", 0.15f);
    AudioInit(); // game keeps running silent when no audio device exists
    Gameplay_InitEvents();
    // if (DemoScene_Create()) if (!Scene_MakeActive(DemoScene_Get())) return SDL_APP_FAILURE;
    // editor scene loaded or empty scene created
    Renderer_LoadingScreen("Loading scene", 0.35f);
    bool lastSceneLoaded = EditorInit();
    if (!lastSceneLoaded && !Scene_NewActive()) return SDL_APP_FAILURE;

    CameraInit(&g_Camera, width, height);
    Renderer_LoadingScreen("Building the world", 0.6f); // held until the first frame of the loop is drawn

    BenchInit(argc, argv);
#ifdef __ANDROID__
    MemoryLogUsage("after load");
    GeometryHeapLogUsage("after load"); // used vs reserved per buffer: sizes the phone limits in RenderLimits.h
#endif
#ifdef IS_WEB
    MemoryLogUsage("after load");
    GeometryHeapLogUsage("after load");
    WebSetLoading(false);
    WebStatus("");
#endif
    return SDL_APP_CONTINUE;
}

static void MainLoopTick(void)
{
    if (g_MainLoopTicking) return;

    g_MainLoopTicking = true;
    PlatformShowMemoryGrowth();
    MainSyncWindowSize();
    Script_Poll();

    SetPressedAndReleasedKeys();
    PlatformUpdate();
    ProfilerFrame();
    RenderDocUpdate();
    UIBeginFrame();

    ProfilerBegin(CpuZone_Editor);
    if (!TerrainEditorUpdate(&g_Camera) && !EditorGizmoUpdate(&g_Camera) && !EditorLightGizmoUpdate(&g_Camera))
        EditorPickingUpdate(&g_Camera);
    ProfilerEnd(CpuZone_Editor);

    ProfilerBegin(CpuZone_Gameplay);
    Gameplay_Update(PlatformCtx.DeltaTime);
    DemoScene_Update(PlatformCtx.DeltaTime);
    ProfilerEnd(CpuZone_Gameplay);
    ProfilerBegin(CpuZone_Physics);
    Scene_Update(PlatformCtx.DeltaTime);
    ProfilerEnd(CpuZone_Physics);
    ProfilerBegin(CpuZone_Animation);
    // the game animates and dispatches the compute itself, without one the editor does
    if (Gameplay_Playing()) Gameplay_UpdateBones();
    else Scene_UpdateEditorAnimations(GetActiveScene(), PlatformCtx.DeltaTime, EditorPlayAnimations());
    ProfilerEnd(CpuZone_Animation);
    ProfilerBegin(CpuZone_EditorUI);
    EditorSceneHotkeys();
    EditorDrawUI();
    ProfilerEnd(CpuZone_EditorUI);
    Gameplay_UseBones(); // moves the camera to the head of this frame's pose

    CameraUpdate(&g_Camera, PlatformCtx.DeltaTime);
    if (s_BenchDistance > 0.0f) g_RenderSettings.terrainDrawDistance = s_BenchDistance; // before tUpdate reads it
    if (s_BenchScale > 0.0f) g_RenderSettings.renderScale = s_BenchScale;
    if (s_Bench) BenchApplyView();
    tUpdate(); // after the camera, it frustum culls the chunks and grass that Render draws
    if (ProfilerRequestedCaptureDone()) DestroyMain();
    ProfilerBegin(CpuZone_Audio);
    AudioSetListener(g_Camera.position, g_Camera.front, g_Camera.up);
    AudioUpdate(PlatformCtx.DeltaTime);
    ProfilerEnd(CpuZone_Audio);
    
    ProfilerBegin(CpuZone_GizmoLights);
    EditorGizmoSubmitLines();

    Scene_SubmitLights();
    ProfilerEnd(CpuZone_GizmoLights);
    if (!done) Render();
    ProfilerBegin(CpuZone_SwapchainWait);
    GraphicsPaceFrame(); // after submit, so the next frame reads fresh input
    ProfilerEnd(CpuZone_SwapchainWait);
    // else emscripten_cancel_main_loop();

    RecordLastKeys();
    PlatformCtx.FrameCount++;
    PlatformCtx.MouseWheelDelta = 0.0f;
    PlatformCtx.MouseMotionX = 0.0f;
    PlatformCtx.MouseMotionY = 0.0f;

    g_MainLoopTicking = false;
}

static SDL_AppResult SDLCALL MainAppEvent(void* appstate, SDL_Event* event)
{
    (void)appstate;
    if (!event) return SDL_APP_CONTINUE;
    done = done || (event->type == SDL_EVENT_QUIT);
    EventCallback(event);
    return done ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

static SDL_AppResult SDLCALL MainAppIterate(void* appstate)
{
    (void)appstate;
    if (done) return SDL_APP_SUCCESS;
    MainLoopTick();
    return done ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

static void SDLCALL MainAppQuit(void* appstate, SDL_AppResult result)
{
    (void)appstate;
    (void)result;
    AudioDestroy();
    Gameplay_Destroy();
    tDestroy(); // before foliage, clearing the chunks removes their foliage entities
    Foliage_Destroy();
    Physics_Destroy();
}

s32 main(s32 argc, char* argv[])
{
    InitGlobalArena();
    PlatformInit();
    BasisuSetup();
    SceneManager_Init();
    if (!Gameplay_Init()) return 1;
    s32 result = SDL_EnterAppMainCallbacks(argc, argv, MainAppInit, MainAppIterate, MainAppEvent, MainAppQuit);
#if !defined(__ANDROID__) && !defined(IS_WEB) // these return to their host, and never bake textures
    PlatformExit(result);
#endif
    return result;
}
