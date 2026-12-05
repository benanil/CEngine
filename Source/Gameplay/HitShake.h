#ifndef HIT_SHAKE_H
#define HIT_SHAKE_H

#include "Include/Terrain.h"

// short shake and scale punch on a foliage object that was hit but did not break.
// only the rendered transform moves, the collider stays where it is
#define HIT_SHAKE_MAX      4u
#define HIT_SHAKE_DURATION 0.3f

// dir: hit direction, the object wobbles along it. restarts when the object is already shaking
void HitShake_Start(const FoliageInstance* instance, float3 dir);

void HitShake_Update(f32 dt);

// puts the object back to its rest transform, call before reading or removing it
void HitShake_Stop(u32 sparseIdx);

#endif // HIT_SHAKE_H
