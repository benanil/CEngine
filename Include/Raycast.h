#ifndef RAYCAST_H
#define RAYCAST_H

#include "Math/Vector.h"
#include "SIMD.h"
#include "Scene.h"

#if defined(__cplusplus)
extern "C" {
#endif

typedef struct SceneHit_
{
    RayHit hit;
    EntityID entityID; // render set, group and bundle are found from it. INVALID_ENTITY on terrain
    Scene* scene;      // foliage or active scene, NULL on terrain
    float3 triangle[3]; // world corners of the hit triangle, skinned hits only
    // the bone that moves the hit point the most, skinned hits only. name is owned by the model, NULL on other hits
    const char* bone;
    u32 joint;          // in the skin
    u32 node;           // in the skeleton's bundle, for walking up to a parent (head, a leg)
} SceneHit;

static inline v128f SceneHit_Position(v128f origin, v128f dir, const SceneHit* hit)
{
    return VecAdd(origin, VecMulf(dir, hit->hit.t));
}

// nearest entity under a world space ray, used by the editor for click picking. static surfaces are
// tested by box3d, skinned meshes by their posed triangles. out: 1 when *hit is filled
s32 Scene_Raycast(const Scene* scene, v128f origin, v128f dir, SceneHit* hit);

// skinned entities only, in the pose they are drawn in (animation or ragdoll). only hits nearer than hit->hit.t,
// so set that to the ray length (dir normalized) or to an earlier hit first. out: 1 when *hit is written
s32 Scene_RaycastSkinned(const Scene* scene, v128f origin, v128f dir, SceneHit* hit);

// casts against the skinned meshes and draws the hit triangle and point as gizmo lines, once per frame
void Scene_DebugDrawRaycast(const Scene* scene, v128f origin, v128f dir);

// box3d raycast against the static colliders, fills *hit when the physics hit is nearer than
// hit->hit.t. implemented in Physics.c. out: 1 when *hit is written
// mask: PhysBit_Surface | PhysBit_Terrain
s32 Physics_PhysicsRaycastPick(v128f origin, v128f dir, float rayLen, SceneHit* hit, u64 mask);

#if defined(__cplusplus)
}
#endif

#endif // RAYCAST_H
