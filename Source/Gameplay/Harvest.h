#ifndef HARVEST_H
#define HARVEST_H

#include "Gameplay.h"
#include "Include/Terrain.h"

// tool swings and what they do to the world. adding a mechanic means filling the
// tool and target rows in Harvest.c, input and swing timing stay as they are

// plays the swing animation, ignored while the previous swing is still running
void Harvest_Swing(Character* ch, ToolID tool, u16 anim);

// resolves the hit once the swing animation reaches its impact moment
void Harvest_Update(Gameplay* gp);

// swing animation phase (0..1) of the hit, editable for tuning
f32* Harvest_ImpactPhase(ToolID tool);

#endif // HARVEST_H
