#ifndef SCRIPT_H
#define SCRIPT_H

#include "Include/Common.h"

// native C gameplay scripting. with AX_HOT_RELOAD everything in Source/Gameplay is Gameplay.dll,
// rebuilt and swapped while the engine runs, otherwise it is linked into the executable.
// state that has to survive a swap lives in blocks owned by the engine (Source/ScriptHost.c),
// static variables of gameplay code start over after every reload

// state of one gameplay source file
typedef struct ScriptState_
{
    const char* name;
    void**      slot;              // the module's pointer to the block
    u32         size;
    u32         version;           // bump when fields change meaning without changing the size
    void      (*init)(void* data); // once, on the zeroed block. may be NULL
} ScriptState;

// a script: Source/Gameplay/Scripts/Name.c defines `const ScriptDesc Script_Name`, nothing else to register.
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

// engine side, called by the main loop
bool Gameplay_Init(void);
void Gameplay_InitEvents(void);
void Gameplay_Update(f32 dt);
void Gameplay_UpdateBones(void); // dispatches animation and queues a bone readback, never waits on the GPU
void Gameplay_UseBones(void);
void Gameplay_Destroy(void);

// hot reload, these do nothing without AX_HOT_RELOAD
void  Script_Poll(void);         // top of the frame: watches the sources and swaps a new module in
void  Script_Compile(void);
bool  Script_Compiling(void);
bool* Script_AutoCompile(void);  // compile when a file in Source/Gameplay changes

#endif // SCRIPT_H
