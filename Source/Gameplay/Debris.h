#ifndef DEBRIS_H
#define DEBRIS_H

#include "Include/AssetManager.h"
#include "Include/Scene.h"
#include "Include/Terrain.h"

// short lived physics pieces of broken objects, rendered by the foliage scene.
// each burst simulates, dissolves and then removes its own entities and bodies
#define DEBRIS_MAX_SETS    16u
#define DEBRIS_MAX_PIECES  16u
#define DEBRIS_MAX_BURSTS  8u
#define DEBRIS_INVALID_SET (~0u)
#define DEBRIS_MAX_FALLS   8u

#define DEBRIS_SOLID_TIME 3.0f
#define DEBRIS_FADE_TIME  1.5f

// bundleIdx: published foliage scene bundle whose primitives are the pieces, in order
// out: set id, DEBRIS_INVALID_SET on failure
u32 Debris_RegisterSet(u32 bundleIdx, const MeshBuilder* pieces, u32 numPieces);

// replaces source with the pieces of the set, source gives position, rotation and scale
void Debris_Spawn(u32 setId, const Entity* source, float3 hitPoint, float3 hitDir);

// called once when a felled tree reaches the ground, tip is the top of the lying tree
typedef void (*DebrisLandFn)(float3 base, float3 tip);

typedef enum DebrisLand_
{
    DebrisLand_None,
    DebrisLand_Tree // Harvest_LandTree
} DebrisLand;

// height of an upright foliage object above its origin
f32 Debris_ObjectHeight(const Entity* source);

// replaces source with a copy that topples around its origin towards dir as a rigid body, lies and dissolves
void Debris_Fell(u32 bundleIdx, const Entity* source, float3 dir, DebrisLand onLand);

// axe cuts. key identifies the tree, cut comes from Foliage_GetTreeCut, awayDir is horizontal from the
// character to the tree
#define DEBRIS_FELL_DELAY 0.55f // seconds the cut tree stands and shakes before it tips

// replaces a standing tree with its cut version: stump, a band of wedge pieces and the rest of the tree.
// the caller removes the foliage object afterwards. false when it could not be spawned
bool Debris_BeginCut(const FoliageInstance* instance, const FoliageTreeCut* cut);
bool Debris_IsCutTree(u32 key);
// the tree being cut that owns sparseIdx (any of its parts), out gets the object it replaced
bool Debris_FindCutTree(u32 sparseIdx, FoliageInstance* out);
// knocks out the count pieces closest to where the axe hit
void Debris_CutHit(u32 key, float3 hitPoint, u32 count);
// the band gives way: the stump stays, the rest tips away along awayDir as a rigid body. it hinges on the stump,
// lets go and falls, lands (onLand, may be DebrisLand_None) and then lies there until it is split into logs.
// false when the tree is not being cut
bool Debris_FellCut(u32 key, float3 awayDir, DebrisLand onLand);

// a fallen trunk that lies still and is touched by the tool sweep from..to (a sphere of radius). out: its tree key
bool Debris_FindFallen(float3 from, float3 to, f32 radius, u32* outKey);
// the lying trunk breaks into rigid logs and is gone. outCenter: the middle of the trunk, for effects
bool Debris_SplitFallen(u32 key, float3* outCenter);

// a stump left by a felled tree that is touched by the tool sweep from..to. out: its tree key
bool Debris_FindStump(float3 from, float3 to, f32 radius, u32* outKey);
// the stump is gone and drops one log. outCenter: the top of the stump, for effects
bool Debris_BreakStump(u32 key, float3* outCenter);

void Debris_Update(f32 dt);

// drops all bursts without touching entities, call when the foliage entities are cleared
void Debris_Reset(void);

// writes the live pieces and logs as xyz position + w radius, returns how many were written.
// when there are more than capacity the ones closest to from are kept
u32 Debris_GetPushers(v128f* out, u32 capacity, f32 radius, float3 from);

// reset and release the registered sets
void Debris_Destroy(void);

u32  Debris_NumBursts(void);

#endif // DEBRIS_H
