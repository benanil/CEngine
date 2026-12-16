#ifndef GAMEPLAY_H
#define GAMEPLAY_H

#include "Include/Common.h"

// entry points of the module, listed in GameplayModule.c. the engine calls Include/Script.h
void Game_Init(void); // once per run, not after a reload
void Game_Update(f32 dt);
void Game_OpenScene(void* ctx, void* scene);

#endif // GAMEPLAY_H
