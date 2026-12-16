#ifndef HARVEST_H
#define HARVEST_H

#include "Gameplay.h"
#include "Include/Terrain.h"

// tool swings and what they do to the world. adding a mechanic means filling the
// tool and target rows in Harvest.c, input and swing timing stay as they are

// plays the swing animation, ignored while the previous swing is still running
void Harvest_Swing(Character* ch, ToolID tool, u16 anim);

// call every frame: a swing hits when the tool's contact point comes down onto a matching target
void Harvest_Update(Gameplay* gp, f32 dt);

// effects of a felled tree reaching the ground, DebrisLand_Tree
void Harvest_LandTree(float3 base, float3 tip);

#endif // HARVEST_H
