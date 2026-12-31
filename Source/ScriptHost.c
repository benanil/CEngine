// engine side of the gameplay scripting (Include/Script.h): owns the state blocks, registers the
// engine events for the module and with AX_HOT_RELOAD rebuilds and swaps Gameplay.dll
#include "Include/Script.h"
#include "Include/ScriptModule.h"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_loadso.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_timer.h>

#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Physics.h"
#include "Include/Terrain.h" // DEBRIS_INVALID_SET

#define SCRIPT_MAX_BLOCKS 64u
#define SCRIPT_MAX_NAME   48u

typedef struct ScriptBlock_
{
    char  name[SCRIPT_MAX_NAME];
    void* data;
    u32   size, version;
    bool  started; // scripts only, start() already ran
} ScriptBlock;

static ScriptBlock         gBlocks[SCRIPT_MAX_BLOCKS];
static u32                 gNumBlocks;
static const ScriptModule* gModule;
static ScriptBlock*        gScriptBlocks[SCRIPT_MAX_BLOCKS]; // of gModule->scripts, same order

// the game build, web and android run the gameplay from startup. the editor starts it with Play (Gameplay_Start)
// and stops it again (Gameplay_Stop), the module is bound all the time so hot reload keeps working
#if defined(GAME_BUILD) || defined(IS_WEB) || defined(__ANDROID__)
#define SCRIPT_ALWAYS_PLAYING 1
#else
#define SCRIPT_ALWAYS_PLAYING 0
#endif

static bool gPlaying;        // module init ran, the events and updates reach it
static bool gQuitRequested;  // the game asked to quit, the editor treats it as Stop
static bool gSuppressOpen;   // Gameplay_Stop reopens the snapshot scene without the game spawning into it

static ScriptBlock* FindBlock(const char* name)
{
    for (u32 i = 0; i < gNumBlocks; i++)
        if (SDL_strcmp(gBlocks[i].name, name) == 0) return &gBlocks[i];
    return NULL;
}

static bool BlockFits(const char* name, u32 size, u32 version, u32* numNew)
{
    const ScriptBlock* block = FindBlock(name);
    if (!block) { (*numNew)++; return true; }
    if (block->size == size && block->version == version) return true;
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "script state layout of %s changed, restart the engine", name);
    return false;
}

static ScriptBlock* GetBlock(const char* name, u32 size, u32 version, void (*init)(void*))
{
    ScriptBlock* block = FindBlock(name);
    if (block) return block;

    block = &gBlocks[gNumBlocks++];
    SDL_strlcpy(block->name, name, sizeof(block->name));
    block->size    = size;
    block->version = version;
    block->data    = AllocAligned(size ? size : 1u, 16u);
    MemSet(block->data, 0, size);
    if (init) init(block->data);
    return block;
}

static void ScriptBlockName(const ScriptDesc* script, char name[SCRIPT_MAX_NAME])
{
    SDL_snprintf(name, SCRIPT_MAX_NAME, "script/%s", script->name);
}

// hands the state blocks to a module, false leaves the current one untouched
static bool BindModule(const ScriptModule* module)
{
    char name[SCRIPT_MAX_NAME];
    u32 numNew = 0u;
    for (u32 i = 0; module->states[i]; i++)
    {
        const ScriptState* state = module->states[i];
        if (!BlockFits(state->name, state->size, state->version, &numNew)) return false;
    }
    for (u32 i = 0; module->scripts[i]; i++)
    {
        const ScriptDesc* script = module->scripts[i];
        ScriptBlockName(script, name);
        if (!BlockFits(name, script->stateSize, script->version, &numNew)) return false;
    }
    if (gNumBlocks + numNew > SCRIPT_MAX_BLOCKS)
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "too many script states, the limit is %u", SCRIPT_MAX_BLOCKS);
        return false;
    }

    for (u32 i = 0; module->states[i]; i++)
    {
        const ScriptState* state = module->states[i];
        *state->slot = GetBlock(state->name, state->size, state->version, state->init)->data;
    }
    for (u32 i = 0; module->scripts[i]; i++)
    {
        const ScriptDesc* script = module->scripts[i];
        ScriptBlockName(script, name);
        gScriptBlocks[i] = GetBlock(name, script->stateSize, script->version, NULL);
    }
    gModule = module;
    return true;
}

static void UpdateScripts(f32 dt)
{
    for (u32 i = 0; gModule->scripts[i]; i++)
    {
        const ScriptDesc* script = gModule->scripts[i];
        ScriptBlock* block = gScriptBlocks[i];
        if (!block->started && script->start) script->start(block->data);
        block->started = true;
        if (script->update) script->update(block->data, dt);
    }
}

//------------------------------------------------------------------------
// hot reload

#if defined(AX_HOT_RELOAD)

#define SCRIPT_SOURCE_DIR  CENGINE_GAMEPLAY_DIR // of CMakeLists.txt
#define SCRIPT_COPY_DIR    "Cache/Scripts"
#define SCRIPT_POLL_MS     500u
// old modules are never unloaded, the engine keeps pointers into them (names, titles, paths)
#define SCRIPT_MAX_LOADS   64u
#define SCRIPT_OUTPUT_SIZE (16u * 1024u)

static char         gDllPath[1024];
static SDL_Time     gDllTime;    // of the loaded dll
static SDL_Time     gDllSeen;    // of the last poll, a dll still being written keeps changing
static SDL_Time     gSourceTime; // newest source a compile already covers
static SDL_Process* gCompiler;
static u32          gNumLoads;
static u64          gNextPoll;
static bool         gAutoCompile = true;
static char         gCompilerOutput[SCRIPT_OUTPUT_SIZE];
static u32          gCompilerOutputSize;

static SDL_Time FileTime(const char* path)
{
    SDL_PathInfo info;
    return SDL_GetPathInfo(path, &info) ? info.modify_time : 0;
}

// newest .c or .h under a folder. Assets and dot folders (.git) are not entered: thousands of files that never
// compile, listing them stalled the frame for tens of ms at every poll
static SDL_EnumerationResult SDLCALL NewestSourceEntry(void* userData, const char* dirName, const char* name)
{
    SDL_Time* newest = (SDL_Time*)userData;
    if (name[0] == '.' || SDL_strcmp(name, "Assets") == 0) return SDL_ENUM_CONTINUE;

    char path[1024];
    SDL_snprintf(path, sizeof(path), "%s%s", dirName, name);
    const char* ext = SDL_strrchr(name, '.');
    bool source = ext && (SDL_strcmp(ext, ".c") == 0 || SDL_strcmp(ext, ".h") == 0);
    if (ext && !source) return SDL_ENUM_CONTINUE; // a file, not worth a stat

    SDL_PathInfo info;
    if (!SDL_GetPathInfo(path, &info)) return SDL_ENUM_CONTINUE;
    if (info.type == SDL_PATHTYPE_DIRECTORY)
        SDL_EnumerateDirectory(path, NewestSourceEntry, userData);
    else if (source && info.modify_time > *newest)
        *newest = info.modify_time;
    return SDL_ENUM_CONTINUE;
}

static SDL_Time NewestSource(void)
{
    SDL_Time newest = 0;
    SDL_EnumerateDirectory(SCRIPT_SOURCE_DIR, NewestSourceEntry, &newest);
    return newest;
}

// loads a copy of Gameplay.dll, so the next build can write the original
static bool LoadModule(void)
{
    char copy[256];
    bool copied = false;
    SDL_CreateDirectory(SCRIPT_COPY_DIR);
    // a copy that another running engine holds cannot be overwritten, take the next one
    while (!copied && gNumLoads < SCRIPT_MAX_LOADS)
    {
        SDL_snprintf(copy, sizeof(copy), SCRIPT_COPY_DIR "/Gameplay_%u.dll", gNumLoads++);
        copied = SDL_CopyFile(gDllPath, copy);
    }
    if (!copied)
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "cannot copy %s: %s", gDllPath, SDL_GetError());
        return false;
    }

    // absolute: windows looks for a relative path next to the executable first and could find an old copy there
    char full[1024];
    char* directory = SDL_GetCurrentDirectory(); // ends with a separator
    SDL_snprintf(full, sizeof(full), "%s%s", directory ? directory : "", copy);
    SDL_free(directory);
    SDL_SharedObject* object = SDL_LoadObject(full);
    ScriptModuleGetFn get = object ? (ScriptModuleGetFn)SDL_LoadFunction(object, "ScriptModule_Get") : NULL;
    if (!get)
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "cannot load %s: %s", copy, SDL_GetError());
        if (object) SDL_UnloadObject(object);
        return false;
    }
    return BindModule(get()); // a rejected module stays loaded, the states may have no user of it
}

static bool StartModule(void)
{
    SDL_snprintf(gDllPath, sizeof(gDllPath), "%sGameplay.dll", SDL_GetBasePath());
    gDllTime = gDllSeen = gSourceTime = FileTime(gDllPath);
    return LoadModule();
}

void Script_Compile(void)
{
    if (gCompiler) return;

    const char* args[] = { "python", "-u", "Build/Compile.py", "--scripts", CENGINE_BUILD_DIR, NULL };

    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    gCompiler = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);

    gSourceTime = NewestSource();
    gCompilerOutputSize = 0u;
    if (!gCompiler)
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "script compile did not start: %s", SDL_GetError());
    else
        SDL_Log("compiling scripts...");
}

bool Script_Compiling(void) { return gCompiler != NULL; }

bool* Script_AutoCompile(void) { return &gAutoCompile; }

// the pipe is non blocking, it has to be emptied while the compiler runs or it stalls on a full pipe
static void ReadCompilerOutput(void)
{
    SDL_IOStream* output = SDL_GetProcessOutput(gCompiler);
    char chunk[1024];
    size_t count;

    while (output && (count = SDL_ReadIO(output, chunk, sizeof(chunk))) > 0)
    {
        const u32 capacity = sizeof(gCompilerOutput) - 1u;
        if (gCompilerOutputSize + (u32)count > capacity)
        {
            const u32 keep = capacity / 2u;
            SDL_memmove(gCompilerOutput, gCompilerOutput + gCompilerOutputSize - keep, keep);
            gCompilerOutputSize = keep;
        }
        SDL_memcpy(gCompilerOutput + gCompilerOutputSize, chunk, count);
        gCompilerOutputSize += (u32)count;
    }
}

// one log per line, the editor console shows them as separate entries
static void PollCompiler(void)
{
    if (!gCompiler) return;
    ReadCompilerOutput();

    int exitCode = 0;
    if (!SDL_WaitProcess(gCompiler, false, &exitCode)) return;

    ReadCompilerOutput();
    SDL_DestroyProcess(gCompiler);
    gCompiler = NULL;
    if (exitCode == 0) return; // the new dll is picked up by its time

    gCompilerOutput[gCompilerOutputSize] = '\0';
    char* state = NULL;
    for (char* line = SDL_strtok_r(gCompilerOutput, "\r\n", &state); line; line = SDL_strtok_r(NULL, "\r\n", &state))
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "%s", line);
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "script compile failed, the old code keeps running");
}

void Script_Poll(void)
{
    if (!gModule) return;
    PollCompiler();

    u64 now = SDL_GetTicks();
    if (gCompiler || now < gNextPoll) return;
    gNextPoll = now + SCRIPT_POLL_MS;

    if (gAutoCompile && NewestSource() > gSourceTime)
    {
        Script_Compile();
        return;
    }

    // also picks up a dll built outside of the engine
    SDL_Time time = FileTime(gDllPath);
    bool stable = time == gDllSeen;
    gDllSeen = time;
    if (!time || time == gDllTime || !stable || (gModule->busy && gModule->busy())) return;

    gDllTime = time;
    if (gNumLoads >= SCRIPT_MAX_LOADS)
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "too many script reloads, restart the engine");
        return;
    }
    if (!LoadModule()) return;

    if (gPlaying && gModule->reload) gModule->reload();
    for (u32 i = 0; gModule->scripts[i]; i++)
        if (gPlaying && gScriptBlocks[i]->started && gModule->scripts[i]->reload)
            gModule->scripts[i]->reload(gScriptBlocks[i]->data);
    SDL_Log("scripts reloaded");
}

static void StopCompiler(void)
{
    if (!gCompiler) return;
    SDL_KillProcess(gCompiler, true);
    SDL_DestroyProcess(gCompiler);
    gCompiler = NULL;
}

#else // static link

static bool StartModule(void) { return BindModule(ScriptModule_Get()); }
static void StopCompiler(void) {}

void  Script_Poll(void) {}
void  Script_Compile(void) {}
bool  Script_Compiling(void) { return false; }
bool* Script_AutoCompile(void) { static bool off; return &off; }

#endif

//------------------------------------------------------------------------
// engine events, registered here so they never point into a module

static void HostOpenScene(void* ctx, void* scene) { if (gPlaying && !gSuppressOpen && gModule->openScene) gModule->openScene(ctx, scene); }
static void HostBeforeDestroyScene(void* ctx, void* scene) { if (gPlaying && gModule->beforeDestroyScene) gModule->beforeDestroyScene(ctx, scene); }
static void HostAfterPhysics(void* ctx, void* unused) { if (gPlaying && gModule->afterPhysics) gModule->afterPhysics(ctx, unused); }

void Gameplay_Update(f32 dt)
{
    if (!gPlaying) return;
    if (gModule->update) gModule->update(dt);
    UpdateScripts(dt);
}

void Gameplay_UpdateBones(void) { if (gPlaying && gModule->updateBones) gModule->updateBones(); }
void Gameplay_UseBones(void) { if (gPlaying && gModule->useBones) gModule->useBones(); }

u32 Gameplay_RegisterDebrisSet(u32 bundleIdx, const MeshBuilder* pieces, u32 numPieces)
{
    return gModule->debrisRegisterSet ? gModule->debrisRegisterSet(bundleIdx, pieces, numPieces) : DEBRIS_INVALID_SET;
}

void Gameplay_ResetDebris(void) { if (gModule->debrisReset) gModule->debrisReset(); }
void Gameplay_DestroyDebris(void) { if (gModule->debrisDestroy) gModule->debrisDestroy(); }
void Gameplay_SelfTest(ScriptCheckFn check) { if (gModule->selfTest) gModule->selfTest(check); }

bool Gameplay_Init(void)
{
    return StartModule();
}

void Gameplay_InitEvents(void)
{
    SceneManager* sm = GetSceneManager();
    EventAdd(&sm->OpenEvent, HostOpenScene, NULL);
    EventAdd(&sm->BeforeDestroyEvent, HostBeforeDestroyScene, NULL);
    Physics_AddOnAfterUpdateEvent(HostAfterPhysics, NULL);
#if SCRIPT_ALWAYS_PLAYING
    // only now: the game applies the player's settings to the renderer, the window and the audio as it starts
    gPlaying = true;
    if (gModule->init) gModule->init();
    if (gModule->initDevice) gModule->initDevice();
#endif
}

bool Gameplay_Present(void) { return gModule != NULL; }
bool Gameplay_Playing(void) { return gPlaying; }

bool Gameplay_Start(void)
{
    if (!gModule) { AX_WARN("no gameplay module to start"); return false; }
    if (gPlaying) return true;
    gQuitRequested = false;
    gPlaying = true; // before init, the module may open scenes
    if (gModule->init) gModule->init();
    if (gModule->initDevice) gModule->initDevice();
    Scene* scene = GetActiveScene();
    if (scene && gModule->openScene) gModule->openScene(NULL, scene); // the scene is already open, the event passed
    return true;
}

// the game is still loading models on worker threads, the scene must not change under them
bool Gameplay_StopBusy(void) { return gPlaying && gModule->busy && gModule->busy(); }

void Gameplay_BeginReopen(void) { gSuppressOpen = true; }

// after the editor reopened its scene (the game cleaned up through the destroy event of the old one)
void Gameplay_EndStop(void)
{
    gSuppressOpen = false;
    for (u32 i = 0; gModule->scripts[i]; i++) gScriptBlocks[i]->started = false;
    gPlaying = false;
    gQuitRequested = false;
}

// the world is still there while the module shuts down, the game saves in its destroy
void Gameplay_BeginStop(void)
{
    if (!gPlaying) return;
    for (u32 i = 0; gModule->scripts[i]; i++)
        if (gScriptBlocks[i]->started && gModule->scripts[i]->stop)
            gModule->scripts[i]->stop(gScriptBlocks[i]->data);
    if (gModule->destroy) gModule->destroy();
}

void Gameplay_RequestQuit(void)
{
#if defined(GAME_BUILD)
    SDL_Event quit = { .type = SDL_EVENT_QUIT };
    SDL_PushEvent(&quit); // there is no editor to return to
#elif !SCRIPT_ALWAYS_PLAYING
    gQuitRequested = true; // the editor stops the game, see EditorPlayUpdate
#endif
}

bool Gameplay_ConsumeQuit(void)
{
    bool requested = gQuitRequested;
    gQuitRequested = false;
    return requested;
}

void Gameplay_Destroy(void)
{
    StopCompiler();
    SceneManager* sm = GetSceneManager();
    sm->OpenEvent.numAction = sm->BeforeDestroyEvent.numAction = 0;

    if (!gPlaying) return;
    Gameplay_BeginStop();
    gPlaying = false;
}
