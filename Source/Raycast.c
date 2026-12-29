#include "Include/Raycast.h"
#include "Include/Graphics.h"
#include "Include/Physics.h"
#include "Math/Quaternion.h"
#include "Math/Half.h"
#include "Include/Memory.h"
#include "Include/ParallelFor.h"
#include "Include/Platform.h"
#include "Include/Editor.h"
#include "Include/GLTFParser.h"

#define RAYCAST_MISS 1e30f

// the bones the instance is drawn with. out: false when there is nothing to pose it from, the bind pose then
static bool InstanceBones(const Scene* scene, u32 sparseIdx, mat4x4 bones[MAX_BONES], const SceneBundle** skeleton)
{
    const AnimationSystem* anims = &scene->animSystem;
    *skeleton = NULL;
    bool overridden = AnimationSystem_GetOverrideBones(anims, sparseIdx, bones);
    if (sparseIdx >= MAX_ANIM_INSTANCES) return overridden;
    // the clips may belong to another bundle than the mesh (clothes play the body's)
    u32 slot = anims->instances[sparseIdx].Idx8x4 & 0xFFu;
    for (u32 i = 0; i < scene->numBundles; i++)
    {
        const SceneBundleRef* ref = &scene->bundleRefs[i];
        if (!ref->bundle || slot - (u32)ref->animAlloc.animOffset >= (u32)ref->animAlloc.animCount) continue;
        *skeleton = ref->bundle;
        if (overridden) return true;
        // the compute pass skips an instance without weights, it stays in the bind pose
        if (anims->instances[sparseIdx].weightsUnorm8x4 == 0u) return false;
        Pose local[MAX_BONES];
        AnimationPose_Local(anims, ref->bundle, ref->animAlloc.animOffset, &anims->instances[sparseIdx], local);
        AnimationPose_Matrices(ref->bundle, local, bones);
        return true;
    }
    return overridden;
}

// the joint with the largest share of the skin weights at the point u, v of a triangle
static u32 DominantJoint(const ASkinedVertex* vertices, const u32* corners, f32 u, f32 v)
{
    const f32 share[3] = { 1.0f - u - v, u, v };
    u32 joints[12], count = 0u;
    f32 totals[12];
    for (u32 c = 0; c < 3u; c++)
    {
        const ASkinedVertex* vertex = &vertices[corners[c]];
        f32 weights[4];
        weights[0] = (f32)(vertex->weights & 2047u) * (1.0f / 2047.0f);
        weights[1] = (f32)((vertex->weights >> 11) & 2047u) * (1.0f / 2047.0f);
        weights[2] = (f32)(vertex->weights >> 22) * (1.0f / 1023.0f);
        weights[3] = Saturatef32(1.0f - weights[0] - weights[1] - weights[2]);
        for (u32 k = 0; k < 4u; k++)
        {
            u32 joint = (vertex->joints >> (k * 8u)) & 255u;
            u32 i = 0;
            while (i < count && joints[i] != joint) i++;
            if (i == count) { joints[count] = joint; totals[count++] = 0.0f; }
            totals[i] += weights[k] * share[c];
        }
    }
    u32 best = 0u;
    for (u32 i = 1; i < count; i++)
        if (totals[i] > totals[best]) best = i;
    return joints[best];
}

static v128f SkinPosition(const ASkinedVertex* source, const mat4x4 bones[MAX_BONES])
{
    f32 weights[4];
    weights[0] = (f32)(source->weights & 2047u) * (1.0f / 2047.0f);
    weights[1] = (f32)((source->weights >> 11) & 2047u) * (1.0f / 2047.0f);
    weights[2] = (f32)(source->weights >> 22) * (1.0f / 1023.0f);
    weights[3] = Saturatef32(1.0f - weights[0] - weights[1] - weights[2]);
    v128f position = Half4ToFloat4Vec(&source->positionXY);
    v128f result = VecZero();
    for (u32 k = 0; k < 4u; k++)
    {
        u32 joint = (source->joints >> (k * 8u)) & 255u;
        v128f moved = Vec3Transform(position, bones[joint < MAX_BONES ? joint : 0u].r);
        result = VecFmadd(moved, VecSet1(weights[k]), result);
    }
    return result;
}

#define RAYCAST_SKIN_CHUNK 1024u // vertices of one job item

typedef struct RaycastSkinJob_
{
    const ASkinedVertex* vertices;
    const mat4x4* bones;
    v128f* out;
    u32 count;
} RaycastSkinJob;

static void RaycastSkinRange(u32 begin, u32 end, void* userData)
{
    const RaycastSkinJob* job = (const RaycastSkinJob*)userData;
    for (u32 v = begin * RAYCAST_SKIN_CHUNK; v < Minu32(end * RAYCAST_SKIN_CHUNK, job->count); v++)
        job->out[v] = SkinPosition(&job->vertices[v], job->bones);
}

// skinned meshes have no box3d collider: the lod0 triangles of every entity whose bounds the ray enters are skinned
// and tested one by one. meant for picks and debugging, not for hundreds of rays a frame
s32 Scene_RaycastSkinned(const Scene* scene, v128f origin, v128f dir, SceneHit* hit)
{
    const RenderSet* set = &scene->skinnedSet;
    const ASkinedVertex* vertices = gGFX.SkinnedVertexBuffer;
    s32 anyHit = 0;

    for (u32 g = 0; g < set->numGroups; g++)
    {
        const PrimitiveGroup* group = &set->primitiveGroups[g];
        const u32* indices = gGFX.IndexBuffer + group->lodIndexOffset[1];
        const u32 numIndices = group->lodNumIndices[1];
        if (numIndices < 3u || group->numEntities == 0u) continue;
        u32 first = 0xFFFFFFFFu, last = 0u;
        for (u32 i = 0; i < numIndices; i++)
        {
            first = Minu32(first, indices[i]);
            last  = Maxu32(last, indices[i]);
        }
        // posed limbs leave the bind pose bounds, so they are widened by a share of their size
        v128f pad = VecMulf(VecSub(group->aabbMax, group->aabbMin), 0.5f);

        for (u32 e = 0; e < group->numEntities; e++)
        {
            const Entity* entity = &set->entities[group->entityOffset + e];
            u32 sparseIdx = EntityGetSparseID(entity);
            if (sparseIdx == INVALID_ENTITY || (EntityGetFlags(entity) & EntityFlags_Hidden)) continue;

            // transform the ray into entity local space instead of the mesh into
            // world space, the unnormalized direction keeps t in world units
            v128f rotation = EntityGetRotation(entity);
            v128f invRot = QConjugate(rotation);
            v128f scale  = VecMax(EntityGetScaleV(entity), VecSet1(1.0e-6f));
            VecSetW(scale, 1.0f);
            v128f localOrigin = VecDiv(QMulVec3V(VecSub(origin, entity->position), invRot), scale);
            v128f localDir    = VecDiv(QMulVec3V(dir, invRot), scale);

            mat4x4 bones[MAX_BONES];
            const SceneBundle* skeleton;
            if (!InstanceBones(scene, sparseIdx, bones, &skeleton))
                for (u32 j = 0; j < MAX_BONES; j++) bones[j] = M44Identity();

            ArenaMark mark = ArenaSave(&GlobalArena);
            v128f* posed = (v128f*)ArenaAllocZero(&GlobalArena, (size_t)(last - first + 1u) * sizeof(v128f));
            v128f low = VecSet1(RAYCAST_MISS), high = VecSet1(-RAYCAST_MISS);
            // cheap reject first: every bone's image of the bind pose middle, widened
            v128f middle = VecMulf(VecAdd(group->aabbMin, group->aabbMax), 0.5f);
            for (u32 i = 0; i < numIndices; i++)
            {
                u32 joint = vertices[indices[i]].joints & 255u;
                v128f at = Vec3Transform(middle, bones[joint < MAX_BONES ? joint : 0u].r);
                low = VecMin(low, at);
                high = VecMax(high, at);
                i += 63u; // a sample of the vertices is enough
            }
            v128f invDir = VecDiv(VecSet1(1.0f), localDir); // full precision, the approximate VecRcp misses thin aabbs
            if (IntersectAABB(localOrigin, invDir, VecSub(low, pad), VecAdd(high, pad), hit->hit.t) != RAYCAST_MISS)
            {
                RaycastSkinJob job = { .vertices = vertices + first, .bones = bones, .out = posed, .count = last - first + 1u };
                ParallelFor((job.count + RAYCAST_SKIN_CHUNK - 1u) / RAYCAST_SKIN_CHUNK, 2u, RaycastSkinRange, &job);
                u32 hitAt = 0xFFFFFFFFu;
                for (u32 i = 0; i + 2u < numIndices; i += 3u)
                {
                    if (IntersectTriangle(localOrigin, localDir, posed[indices[i] - first], posed[indices[i + 1u] - first],
                                          posed[indices[i + 2u] - first], &hit->hit)) hitAt = i; // only a nearer t
                }
                if (hitAt != 0xFFFFFFFFu)
                {
                    for (u32 k = 0; k < 3u; k++)
                    {
                        v128f world = VecAdd(QMulVec3V(VecMul(posed[indices[hitAt + k] - first], scale), rotation), entity->position);
                        Vec3Store(&hit->triangle[k].x, world);
                    }
                    hit->bone = NULL;
                    hit->joint = DominantJoint(vertices, &indices[hitAt], hit->hit.u, hit->hit.v);
                    if (skeleton && hit->joint < (u32)skeleton->skins[0].numJoints)
                    {
                        hit->node = (u32)skeleton->skins[0].joints[hit->joint];
                        hit->bone = skeleton->nodes[hit->node].name;
                    }
                    hit->entityID = EntityIDFromSparseData(scene, set->sparseData + sparseIdx);
                    hit->scene = (Scene*)scene;
                    anyHit = 1;
                }
            }
            ArenaRestore(&GlobalArena, mark);
        }
    }
    return anyHit;
}

void Scene_DebugDrawRaycast(const Scene* scene, v128f origin, v128f dir)
{
#if !defined(AX_GAME_BUILD)
    SceneHit hit;
    MemsetZero(&hit, sizeof(hit));
    hit.hit.t = 100.0f;
    if (!scene || !Scene_RaycastSkinned(scene, origin, dir, &hit)) return;
    GizmoSetLineWidth(0.01f);
    for (u32 k = 0; k < 3u; k++)
        GizmoLine(F3toV128(hit.triangle[k]), F3toV128(hit.triangle[(k + 1u) % 3u]), 0xFF00FFFFu);
    GizmoSphere(SceneHit_Position(origin, dir, &hit), 0.08f, 0xFF00FFFFu);
    static const char* last;
    if (hit.bone != last && hit.bone) AX_LOG("raycast bone: %s", hit.bone);
    last = hit.bone;
#endif
}

s32 Scene_Raycast(const Scene* scene, v128f origin, v128f dir, SceneHit* hit)
{
    MemsetZero(hit, sizeof(*hit));
    hit->hit.t = RAYCAST_MISS;
    hit->entityID = INVALID_ENTITY;
    // both always run, the second one only overwrites a farther hit
    s32 surfaceHit = Physics_PhysicsRaycastPick(origin, dir, PHYS_PICK_MAX_DIST, hit, PhysBit_Surface);
    s32 skinnedHit = Scene_RaycastSkinned(scene, origin, dir, hit);
    return surfaceHit | skinnedHit;
}
