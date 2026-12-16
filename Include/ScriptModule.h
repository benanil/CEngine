#ifndef SCRIPT_MODULE_H
#define SCRIPT_MODULE_H

#include "Include/Script.h"
#include "Include/AssetManager.h"
#include "Include/Scene.h"
#include "Include/Terrain.h"

// everything the engine calls in Source/Gameplay goes through this table, so it can be swapped.
// only ScriptHost.c and GameplayModule.c include it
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

    u32  (*debrisRegisterSet)(u32 bundleIdx, const MeshBuilder* pieces, u32 numPieces);
    void (*debrisSpawn)(u32 setId, const Entity* source, float3 hitPoint, float3 hitDir);
    void (*debrisUpdate)(f32 dt);
    u32  (*debrisNumBursts)(void);
    void (*debrisReset)(void);
    void (*debrisDestroy)(void);
    void (*hitShakeStart)(const FoliageInstance* instance, float3 dir);
    void (*hitShakeUpdate)(f32 dt);
} ScriptModule;

typedef const ScriptModule* (*ScriptModuleGetFn)(void);

#if defined(AX_SCRIPT_MODULE)
__declspec(dllexport)
#endif
const ScriptModule* ScriptModule_Get(void);

#endif // SCRIPT_MODULE_H
