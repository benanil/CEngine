#ifndef SCRIPT_MODULE_H
#define SCRIPT_MODULE_H

#include "Include/Script.h"
#include "Include/AssetManager.h"
#include "Include/Scene.h"

// everything the engine calls in the gameplay goes through this table, so it can be swapped.
// only ScriptHost.c and GameplayModule.c include it.
// states and scripts are required, every function may be NULL
typedef struct ScriptModule_
{
    const ScriptState* const* states;  // NULL terminated
    const ScriptDesc*  const* scripts; // NULL terminated

    void (*init)(void);
    void (*initDevice)(void);
    void (*update)(f32 dt);
    void (*updateBones)(void);
    void (*useBones)(void);
    void (*destroy)(void);
    void (*openScene)(void* ctx, void* scene);
    void (*beforeDestroyScene)(void* ctx, void* scene);
    void (*afterPhysics)(void* ctx, void* unused);
    void (*reload)(void);
    bool (*busy)(void); // a worker thread runs module code, do not swap yet

    // see the Gameplay_ functions of the same names in Include/Script.h
    u32  (*debrisRegisterSet)(u32 bundleIdx, const MeshBuilder* pieces, u32 numPieces);
    void (*debrisReset)(void);
    void (*debrisDestroy)(void);
    void (*selfTest)(ScriptCheckFn check);
} ScriptModule;

typedef const ScriptModule* (*ScriptModuleGetFn)(void);

#if defined(AX_SCRIPT_MODULE)
__declspec(dllexport)
#endif
const ScriptModule* ScriptModule_Get(void);

#endif // SCRIPT_MODULE_H
