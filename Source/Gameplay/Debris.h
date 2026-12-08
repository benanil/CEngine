#ifndef DEBRIS_H
#define DEBRIS_H

#include "Include/AssetManager.h"
#include "Include/Scene.h"

// short lived physics pieces of broken objects, rendered by the foliage scene.
// each burst simulates, dissolves and then removes its own entities and bodies
#define DEBRIS_MAX_SETS    16u
#define DEBRIS_MAX_PIECES  16u
#define DEBRIS_MAX_BURSTS  8u
#define DEBRIS_INVALID_SET (~0u)
#define DEBRIS_MAX_FALLS   4u

#define DEBRIS_SOLID_TIME 3.0f
#define DEBRIS_FADE_TIME  1.5f

// bundleIdx: published foliage scene bundle whose primitives are the pieces, in order
// out: set id, DEBRIS_INVALID_SET on failure
u32 Debris_RegisterSet(u32 bundleIdx, const MeshBuilder* pieces, u32 numPieces);

// replaces source with the pieces of the set, source gives position, rotation and scale
void Debris_Spawn(u32 setId, const Entity* source, float3 hitPoint, float3 hitDir);

// called once when a felled tree reaches the ground, tip is the top of the lying tree
typedef void (*DebrisLandFn)(float3 base, float3 tip);

// height of an upright foliage object above its origin
f32 Debris_ObjectHeight(const Entity* source);

// replaces source with a copy that topples around its origin towards dir, lies and dissolves
void Debris_Fell(u32 bundleIdx, const Entity* source, float3 dir, DebrisLandFn onLand);

void Debris_Update(f32 dt);

// drops all bursts without touching entities, call when the foliage entities are cleared
void Debris_Reset(void);

// writes the live pieces as xyz position + w radius, returns how many were written
u32 Debris_GetPushers(v128f* out, u32 capacity, f32 radius);

// reset and release the registered sets
void Debris_Destroy(void);

u32  Debris_NumBursts(void);

#endif // DEBRIS_H
