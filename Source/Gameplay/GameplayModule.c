// the one thing the engine sees of Source/Gameplay, see Include/ScriptModule.h
#include "Include/ScriptModule.h"

#include "Gameplay.h"
#include "Debris.h"
#include "HitShake.h"

extern const ScriptState Gameplay_State, Debris_State, Harvest_State, HitShake_State, Placeables_State;
extern const ScriptDesc* const gScriptRegistry[]; // ScriptRegistry.gen.c, written by CMake from Scripts/*.c

static const ScriptState* const states[] = {
    &Gameplay_State, &Debris_State, &Harvest_State, &HitShake_State, &Placeables_State, NULL
};

static const ScriptModule module = {
    .states             = states,
    .scripts            = gScriptRegistry,
    .init               = Game_Init,
    .initDevice         = Game_InitDevice,
    .update             = Game_Update,
    .updateBones        = Game_UpdateBones,
    .useBones           = Game_UseBones,
    .destroy            = Game_Destroy,
    .openScene          = Game_OpenScene,
    .beforeDestroyScene = Game_BeforeDestroyScene,
    .afterPhysics       = Game_AfterPhysics,
    .reload             = Game_Reload,
    .busy               = Game_Busy,
    .debrisRegisterSet  = Debris_RegisterSet,
    .debrisSpawn        = Debris_Spawn,
    .debrisUpdate       = Debris_Update,
    .debrisNumBursts    = Debris_NumBursts,
    .debrisReset        = Debris_Reset,
    .debrisDestroy      = Debris_Destroy,
    .hitShakeStart      = HitShake_Start,
    .hitShakeUpdate     = HitShake_Update
};

const ScriptModule* ScriptModule_Get(void)
{
    return &module;
}
