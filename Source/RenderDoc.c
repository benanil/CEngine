#include <SDL3/SDL_loadso.h>
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_system.h>
#ifdef __ANDROID__
#include <dlfcn.h>
#include <sys/system_properties.h>
#endif

#include "Include/Platform.h"
#include "Include/RenderDoc.h"

// prefix of RENDERDOC_API_1_6_0 (renderdoc_app.h), only what is called is named
typedef struct RenderDocAPI_
{
    void* GetAPIVersion;
    void* SetCaptureOptionU32;
    void* SetCaptureOptionF32;
    void* GetCaptureOptionU32;
    void* GetCaptureOptionF32;
    void* SetFocusToggleKeys;
    void* SetCaptureKeys;
    void* GetOverlayBits;
    void* MaskOverlayBits;
    void* RemoveHooks;
    void* UnloadCrashHandler;
    void (SDLCALL* SetCaptureFilePathTemplate)(const char* pathTemplate);
    void* GetCaptureFilePathTemplate;
    u32  (SDLCALL* GetNumCaptures)(void);
    u32  (SDLCALL* GetCapture)(u32 index, char* filename, u32* pathLength, u64* timestamp);
    void (SDLCALL* TriggerCapture)(void);
    void* IsTargetControlConnected;
    u32  (SDLCALL* LaunchReplayUI)(u32 connectTargetControl, const char* cmdLine);
} RenderDocAPI;

#define RENDERDOC_API_VERSION_1_1_2 10102

typedef int (SDLCALL* RenderDocGetAPIFn)(int version, void** outAPI);

static RenderDocAPI* s_API;
static const char*   s_ExePath;
static bool          s_WantRelaunchArg;
static u32           s_PendingCaptures; // captures requested whose replay UI is not opened yet
static u32           s_KnownCaptures;
static u32           s_WaitFrames;

#if defined(__ANDROID__)
    static const char* const kLibNames[] = { "libVkLayer_GLES_RenderDoc.so" };
#elif defined(_WIN32)
    static const char* const kLibNames[] = { "renderdoc.dll", "C:\\Program Files\\RenderDoc\\renderdoc.dll" };
#else
    static const char* const kLibNames[] = { "librenderdoc.so" };
#endif

static bool RenderDocTryLoad(const char* name)
{
#ifdef __ANDROID__
    // the layer is injected by the system loader into another namespace: only a NOLOAD lookup of the already loaded library finds it
    void* handle = dlopen(name, RTLD_NOW | RTLD_NOLOAD);
    if (!handle) return false;
    RenderDocGetAPIFn getAPI = (RenderDocGetAPIFn)dlsym(handle, "RENDERDOC_GetAPI");
    SDL_SharedObject* lib = NULL;
#else
    SDL_SharedObject* lib = SDL_LoadObject(name);
    if (!lib) return false;
    RenderDocGetAPIFn getAPI = (RenderDocGetAPIFn)SDL_LoadFunction(lib, "RENDERDOC_GetAPI");
#endif
    void* api = NULL;
    if (getAPI && getAPI(RENDERDOC_API_VERSION_1_1_2, &api) == 1 && api)
    {
        s_API = (RenderDocAPI*)api;
        return true;
    }
    if (lib) SDL_UnloadObject(lib);
    return false;
}

bool RenderDocAvailable(void)
{
    return s_API != NULL;
}

u32 RenderDocCaptureCount(void)
{
    return s_API ? s_API->GetNumCaptures() : 0u;
}

void RenderDocCaptureFrame(void)
{
    if (!s_API)
    {
        AX_WARN("renderdoc is not loaded, start with --renderdoc or from the RenderDoc UI");
        return;
    }
    s_KnownCaptures = s_API->GetNumCaptures();
    s_API->TriggerCapture();
    s_PendingCaptures++;
    s_WaitFrames = 0u;
    SDL_Log("renderdoc: capture of the next frame requested");
}

#ifdef __ANDROID__
// the editor ui does not take touch on the phone: adb shell setprop debug.cengine.renderdoc <any new value> captures the next frame
static void RenderDocPollProperty(void)
{
    static u32 s_PollFrame;
    static char s_LastValue[PROP_VALUE_MAX];
    if ((s_PollFrame++ & 15u) != 0u) return;
    char value[PROP_VALUE_MAX] = {0};
    __system_property_get("debug.cengine.renderdoc", value);
    if (SDL_strcmp(value, s_LastValue) == 0) return;
    bool first = s_LastValue[0] == '\0' && value[0] == '\0';
    SDL_strlcpy(s_LastValue, value, sizeof(s_LastValue));
    if (first || value[0] == '\0') return;
    SDL_Log("renderdoc: property trigger '%s', api %s", value, s_API ? "ready" : "NOT loaded");
    RenderDocCaptureFrame();
}
#endif

void RenderDocUpdate(void)
{
#ifdef __ANDROID__
    RenderDocPollProperty();
#endif
    if (!s_API || s_PendingCaptures == 0u) return;
    if (s_API->GetNumCaptures() <= s_KnownCaptures)
    {
        if (++s_WaitFrames > 600u) { s_PendingCaptures = 0u; SDL_Log("renderdoc: capture never finished"); }
        return;
    }
    s_PendingCaptures = 0u;
    char path[512];
    u32 length = sizeof(path);
    u64 timestamp = 0u;
    u32 index = s_API->GetNumCaptures() - 1u;
    if (!s_API->GetCapture(index, path, &length, &timestamp)) return;
    SDL_Log("renderdoc: captured %s", path);
#ifndef __ANDROID__
    // android captures are pulled by the RenderDoc desktop UI over the remote server
    s_API->LaunchReplayUI(1u, path);
#endif
}

void RenderDocRelaunch(void)
{
#ifdef __ANDROID__
    AX_WARN("launch the app from the RenderDoc UI on android");
#else
    if (!s_ExePath) return;
    const char* args[] = { s_ExePath, "--renderdoc", NULL };
    SDL_Process* process = SDL_CreateProcess(args, false);
    if (!process)
    {
        AX_WARN("renderdoc relaunch failed: %s", SDL_GetError());
        return;
    }
    SDL_DestroyProcess(process);
    SDL_Event quit = { .type = SDL_EVENT_QUIT };
    SDL_PushEvent(&quit);
#endif
}

void RenderDocInit(s32 argc, char* argv[])
{
    if (argc > 0) s_ExePath = argv[0];
    for (s32 i = 1; i < argc; i++)
        if (SDL_strcmp(argv[i], "--renderdoc") == 0) s_WantRelaunchArg = true;

    // already injected when the engine was started from RenderDoc, else only load it when asked for
    // (on android the layer is only present when started by RenderDoc, the lookup is harmless)
    bool loaded = false;
#ifdef __ANDROID__
    loaded = RenderDocTryLoad(kLibNames[0]);
#else
    if (s_WantRelaunchArg || SDL_getenv("RENDERDOC_CAPTUREOPTS") != NULL)
    {
        for (u32 i = 0u; i < SDL_arraysize(kLibNames) && !loaded; i++) loaded = RenderDocTryLoad(kLibNames[i]);
        if (!loaded) AX_WARN("renderdoc.dll not found, install RenderDoc");
    }
#endif
#ifdef __ANDROID__
    SDL_Log("renderdoc: layer %s", loaded ? "found" : "not loaded in this process");
#endif
    if (!loaded) return;
#ifdef __ANDROID__
    // app external storage: writable without permissions, readable with adb pull and by the RenderDoc desktop UI
    const char* external = SDL_GetAndroidExternalStoragePath();
    if (external)
    {
        static char pathTemplate[512];
        SDL_snprintf(pathTemplate, sizeof(pathTemplate), "%s/cengine", external);
        s_API->SetCaptureFilePathTemplate(pathTemplate);
        SDL_Log("renderdoc: captures go to %s_*.rdc", pathTemplate);
    }
#else
    SDL_CreateDirectory("Captures");
    s_API->SetCaptureFilePathTemplate("Captures/cengine");
#endif
    SDL_Log("renderdoc: in-app api ready");
}
