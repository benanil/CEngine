// the one thing the engine sees of the gameplay, see Include/ScriptModule.h
#include "Include/ScriptModule.h"

#include "Gameplay.h"

extern const ScriptState Gameplay_State;             // one per source file that has state
extern const ScriptDesc* const gScriptRegistry[];    // ScriptRegistry.gen.c, written by CMake from Scripts/*.c

static const ScriptState* const states[] = {
    &Gameplay_State, NULL
};

// every function is optional, the rest of the table is in Include/ScriptModule.h
static const ScriptModule module = {
    .states    = states,
    .scripts   = gScriptRegistry,
    .init      = Game_Init,
    .update    = Game_Update,
    .openScene = Game_OpenScene
};

const ScriptModule* ScriptModule_Get(void)
{
    return &module;
}
