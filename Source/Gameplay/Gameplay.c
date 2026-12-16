// template gameplay, start here. edit and save while the engine runs
#include "Gameplay.h"

#include <SDL3/SDL_log.h>

#include "Include/Platform.h"
#include "Include/Script.h"

// static variables start over after a hot reload, what has to survive lives in a ScriptState block
typedef struct GameState_
{
    f32 playTime;
    u32 numScenes;
} GameState;

static GameState* gState;
const ScriptState Gameplay_State = { "Gameplay", (void**)&gState, sizeof(GameState), 1, NULL };

void Game_Init(void)
{
    SDL_Log("gameplay: init");
}

void Game_OpenScene(void* ctx, void* scene)
{
    (void)ctx;
    (void)scene; // Scene*, spawn the entities of the game here
    gState->numScenes++;
}

void Game_Update(f32 dt)
{
    gState->playTime += dt;
    if (GetKeyPressed(SDLK_P))
        SDL_Log("gameplay: %.1f seconds, %u scenes opened", gState->playTime, gState->numScenes);
}
