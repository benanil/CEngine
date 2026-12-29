#include "Include/Raycast.h"
#include "Include/Graphics.h"
#include "Include/Physics.h"
#include "Math/Quaternion.h"
#include "Math/Half.h"

#define RAYCAST_MISS 1e30f

// skinned meshes have no box3d collider. a pick runs once per click, so the lod0 triangles of every
// entity whose bounds the ray enters are tested one by one, in the bind pose
static s32 RaycastSkinned(const Scene* scene, v128f origin, v128f dir, SceneHit* hit)
{
    const RenderSet* set = &scene->skinnedSet;
    const ASkinedVertex* vertices = gGFX.SkinnedVertexBuffer;
    const v128f boundsPadding = VecSet1(1.0e-3f); // flat bounds would never be hit
    s32 anyHit = 0;

    for (u32 g = 0; g < set->numGroups; g++)
    {
        const PrimitiveGroup* group = &set->primitiveGroups[g];
        const u32* indices = gGFX.IndexBuffer + group->lodIndexOffset[0];
        const v128f aabbMin = VecSub(group->aabbMin, boundsPadding);
        const v128f aabbMax = VecAdd(group->aabbMax, boundsPadding);

        for (u32 e = 0; e < group->numEntities; e++)
        {
            const Entity* entity = &set->entities[group->entityOffset + e];
            u32 sparseIdx = EntityGetSparseID(entity);
            if (sparseIdx == INVALID_ENTITY) continue; // removed, not compacted yet

            // transform the ray into entity local space instead of the mesh into
            // world space, the unnormalized direction keeps t in world units
            v128f invRot = QConjugate(EntityGetRotation(entity));
            v128f scale  = VecMax(EntityGetScaleV(entity), VecSet1(1.0e-6f));
            VecSetW(scale, 1.0f);
            v128f localOrigin = VecDiv(QMulVec3V(VecSub(origin, entity->position), invRot), scale);
            v128f localDir    = VecDiv(QMulVec3V(dir, invRot), scale);
            // full precision reciprocal, the approximate VecRcp misses thin aabbs
            v128f invDir      = VecDiv(VecSet1(1.0f), localDir);
            if (IntersectAABB(localOrigin, invDir, aabbMin, aabbMax, hit->hit.t) == RAYCAST_MISS) continue;

            bool entityHit = false;
            for (u32 i = 0; i + 2u < group->lodNumIndices[0]; i += 3u)
            {
                v128f v0 = Half4ToFloat4Vec(&vertices[indices[i + 0u]].positionXY);
                v128f v1 = Half4ToFloat4Vec(&vertices[indices[i + 1u]].positionXY);
                v128f v2 = Half4ToFloat4Vec(&vertices[indices[i + 2u]].positionXY);
                entityHit |= IntersectTriangle(localOrigin, localDir, v0, v1, v2, &hit->hit); // only accepts a nearer t
            }
            if (!entityHit) continue;
            hit->entityID = EntityIDFromSparseData(scene, set->sparseData + sparseIdx);
            hit->scene = (Scene*)scene;
            anyHit = 1;
        }
    }
    return anyHit;
}

s32 Scene_Raycast(const Scene* scene, v128f origin, v128f dir, SceneHit* hit)
{
    MemsetZero(hit, sizeof(*hit));
    hit->hit.t = RAYCAST_MISS;
    hit->entityID = INVALID_ENTITY;
    // both always run, the second one only overwrites a farther hit
    s32 surfaceHit = Physics_PhysicsRaycastPick(origin, dir, PHYS_PICK_MAX_DIST, hit, PhysBit_Surface);
    s32 skinnedHit = RaycastSkinned(scene, origin, dir, hit);
    return surfaceHit | skinnedHit;
}
