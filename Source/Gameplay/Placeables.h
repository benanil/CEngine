#ifndef PLACEABLES_H
#define PLACEABLES_H

#include "Include/Scene.h"
#include "Include/Graphics.h"

// torches and campfires the player sets down in the world, and the flames of the torch in the hand.
// everything is session only, nothing is saved with the scene

// torch mesh (GenerateTorch in PropGen.c): the butt is at +y, the burning end at -y, the grip near the origin
#define TORCH_SCALE      1.4f
#define TORCH_BUTT_Y     0.34f
#define TORCH_FLAME_Y    0.47f

typedef enum FireKind_
{
    Fire_Torch,
    Fire_Campfire,
    Fire_Count
} FireKind;

typedef struct FireState_
{
    f32 acc[4]; // fractions of particles not emitted yet, one per emitter of the fire
} FireState;

// emits this frame's particles of a fire burning at pos, they stay where they are born so a moving fire leaves a trail
void Fire_Emit(FireKind kind, float3 pos, f32 dt, FireState* state);
// flickering point light of a fire, time is seconds plus a per fire offset
void Fire_MakeLight(FireKind kind, float3 pos, f32 time, LightGPU* out);

// bundles published in the scene: the torch and the campfire model
void Placeables_SetBundles(u32 torchBundle, u32 campfireBundle);

// sets a fire down where the camera looks (ray from eye along dir, within reach of the character), or picks up the
// one that is close to that point. false when nothing was done
bool Placeables_Toggle(FireKind kind, Scene* scene, float3 characterPos, float3 eye, float3 dir);

// particles of the placed fires near the viewer
void Placeables_Update(f32 dt, float3 viewer);
// lights of the placed fires closest to the viewer, returns how many were written
u32 Placeables_Lights(LightGPU* out, u32 capacity, float3 viewer, f32 time);

// entities are gone with their scene, forget them
void Placeables_Reset(void);

#endif // PLACEABLES_H
