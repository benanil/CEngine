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
} SceneHit;

static inline v128f SceneHit_Position(v128f origin, v128f dir, const SceneHit* hit)
{
    return VecAdd(origin, VecMulf(dir, hit->hit.t));
}

// nearest entity under a world space ray, used by the editor for click picking. static surfaces are
// tested by box3d, skinned meshes by their bind pose triangles. out: 1 when *hit is filled
s32 Scene_Raycast(const Scene* scene, v128f origin, v128f dir, SceneHit* hit);

// box3d raycast against the static colliders, fills *hit when the physics hit is nearer than
// hit->hit.t. implemented in Physics.c. out: 1 when *hit is written
// mask: PhysBit_Surface | PhysBit_Terrain
s32 Physics_PhysicsRaycastPick(v128f origin, v128f dir, float rayLen, SceneHit* hit, u64 mask);

#if defined(__cplusplus)
}
#endif

#endif // RAYCAST_H
