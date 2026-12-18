#ifndef SCRIPT_H
#define SCRIPT_H

#include "Include/Common.h"
#include "Include/AssetManager.h" // MeshBuilder

// native C gameplay scripting. with AX_HOT_RELOAD the gameplay folder is Gameplay.dll,
// rebuilt and swapped while the engine runs, otherwise it is linked into the executable.
// state that has to survive a swap lives in blocks owned by the engine (Source/ScriptHost.c),
// static variables of gameplay code start over after every reload.
// the folder is Source/Gameplay (template) or Source/Game (your repository), see CMakeLists.txt

// state of one gameplay source file
typedef struct ScriptState_
{
    const char* name;
    void**      slot;              // the module's pointer to the block
    u32         size;
    u32         version;           // bump when fields change meaning without changing the size
    void      (*init)(void* data); // once, on the zeroed block. may be NULL
} ScriptState;

// a script: Scripts/Name.c in the gameplay folder defines `const ScriptDesc Script_Name`, nothing else to register.
// every callback may be NULL, state is a zeroed block of stateSize bytes
typedef struct ScriptDesc_
{
    const char* name;
    u32  stateSize;
    u32  version;
    void (*start)(void* state);          // once, when the state is new
    void (*update)(void* state, f32 dt); // every frame, after the gameplay
    void (*stop)(void* state);           // engine shutdown
    void (*reload)(void* state);         // after the code was swapped
} ScriptDesc;

// one check of the engine self test (Source/SelfTest.c), returns ok
typedef bool (*ScriptCheckFn)(bool ok, const char* expression, int line);

// engine side, called by the main loop
bool Gameplay_Init(void);
void Gameplay_InitEvents(void);
void Gameplay_Update(f32 dt);
void Gameplay_UpdateBones(void); // dispatches animation and queues a bone readback, never waits on the GPU
void Gameplay_UseBones(void);
void Gameplay_Destroy(void);

// editor play mode (Source/Editor/Editor.c). the editor build keeps the module bound for hot reload but only runs it
// between Gameplay_Start and the Stop sequence: Gameplay_StopBusy waits, Gameplay_BeginStop shuts the module down while
// the world is there, the editor reopens its scene (Gameplay_BeginReopen .. Gameplay_EndStop, the game cleans up through
// the destroy event of the old scene). the game build, web and android play from startup
bool Gameplay_Present(void);
bool Gameplay_Playing(void);
bool Gameplay_Start(void);       // init, initDevice, openScene for the open scene
bool Gameplay_StopBusy(void);    // worker threads of the game still run
void Gameplay_BeginStop(void);
void Gameplay_BeginReopen(void);
void Gameplay_EndStop(void);
bool Gameplay_ConsumeQuit(void);

// for the game: the player chose Quit. in the editor this is Stop, in the game build it closes the window
void Gameplay_RequestQuit(void);

// gameplay hooks of the engine, they do nothing when the module leaves them NULL
// pieces a breakable foliage object shatters into, DEBRIS_INVALID_SET when nothing can shatter it
u32  Gameplay_RegisterDebrisSet(u32 bundleIdx, const MeshBuilder* pieces, u32 numPieces);
void Gameplay_ResetDebris(void);   // the foliage entities are cleared
void Gameplay_DestroyDebris(void); // the registered sets are released
void Gameplay_SelfTest(ScriptCheckFn check); // inside the self test world, foliage is generated

// hot reload, these do nothing without AX_HOT_RELOAD
void  Script_Poll(void);         // top of the frame: watches the sources and swaps a new module in
void  Script_Compile(void);
bool  Script_Compiling(void);
bool* Script_AutoCompile(void);  // compile when a gameplay file changes

#endif // SCRIPT_H
