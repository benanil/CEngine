// see Include/Ragdoll.h
#include "Include/Ragdoll.h"
#include "Include/GLTFParser.h"
#include "Include/Physics.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Math/Half.h"

#include <box3d/box3d.h>
#include <SDL3/SDL_stdinc.h>

#define NO_SIM           0xFFFFu
#define SETTLE_SECONDS   5.0f  // far from the player a body that is still moving is switched off after this
#define BODY_NEAR        40.0f // world units, inside the terrain's collider radius
#define BODY_FAR         45.0f
#define KICK_MIN_SPEED   0.5f  // slower is standing on it
#define KICK_SHARE       0.7f  // of the player's speed the hit part gets
#define KICK_MAX_SPEED   7.0f
#define KICK_LIFT        0.35f // upwards share of the kick
#define JOINT_FRICTION   0.15f // share of the limb's own weight torque that the joints hold against

// only the ones with bodies need the skeleton
typedef struct RagdollSim_
{
    bool     used;
    u32      numNodes;
    u32      numBones;
    b3BodyId body[RAGDOLL_MAX_BONES];
    s8       nodeBone[MAX_BONES]; // ragdoll bone of a node, -1: follows its parent
    s16      parent[MAX_BONES];
    u16      order[MAX_BONES];    // nodes, parents first
    Pose     local[MAX_BONES];    // at death
} RagdollSim;

typedef struct Ragdoll_
{
    bool used;
    bool enabled; // the bodies simulate, false far from the player
    u16  sim;     // NO_SIM: frozen
    u16  generation;
    AnimationSystem*   anims;
    const SceneBundle* bundle;
    RagdollRange ranges[1u + RAGDOLL_MAX_EXTRA]; // the body, then the clothes
    u32    numRanges, numJoints;
    f32    scale, age, rootRadius;
    b3Quat rotation;
    float3 startPosition, startRoot;
    RagdollState state;
    u32    bones[MAX_BONES * AnimMtxNumF32];
} Ragdoll;

static Ragdoll    gRagdolls[RAGDOLL_MAX];
static RagdollSim gSims[RAGDOLL_MAX_SIMULATING];

static b3Vec3 NodeTranslation(const Pose* pose) { return v128fToB3Vec3(pose->translation); }
static b3Quat NodeRotation(const Pose* pose)    { return ToB3Quat(pose->rotation); }

static s32 FindNode(const SceneBundle* bundle, const char* name)
{
    for (s32 i = 0; i < bundle->numNodes; i++)
        if (bundle->nodes[i].name && SDL_strcmp(bundle->nodes[i].name, name) == 0) return i;
    return -1;
}

static void OrderNodes(const SceneBundle* bundle, RagdollSim* sim)
{
    u8 placed[MAX_BONES] = { 0 };
    u32 count = 0;
    for (u32 i = 0; i < sim->numNodes; i++)
    {
        s32 p = bundle->nodes[i].parent;
        sim->parent[i] = p >= 0 && p < (s32)sim->numNodes ? (s16)p : (s16)-1;
    }
    while (count < sim->numNodes)
    {
        u32 before = count;
        for (u32 i = 0; i < sim->numNodes; i++)
        {
            if (placed[i] || (sim->parent[i] >= 0 && !placed[sim->parent[i]])) continue;
            placed[i] = 1;
            sim->order[count++] = (u16)i;
        }
        if (count == before) { sim->numNodes = count; return; } // a cycle, a broken file
    }
}

// model space transforms of every node from the local ones
static void Flatten(const RagdollSim* sim, const Pose local[MAX_BONES], b3Transform global[MAX_BONES])
{
    for (u32 i = 0; i < sim->numNodes; i++)
    {
        u32 n = sim->order[i];
        b3Transform t = { NodeTranslation(&local[n]), NodeRotation(&local[n]) };
        s32 p = sim->parent[n];
        if (p >= 0)
        {
            t.p = b3Add(global[p].p, b3RotateVector(global[p].q, t.p));
            t.q = b3MulQuat(global[p].q, t.q);
        }
        global[n] = t;
    }
}

// the local pose of the instance, blended the way AnimationCompute.hlsl does it
static void SamplePose(const RagdollDesc* desc, Pose poses[MAX_BONES])
{
    const GPUAnimationInstance* instance = &desc->anims->instances[desc->sparse];
    const u32 numAnimations = (u32)desc->bundle->numAnimations;
    Pose layer[MAX_BONES];
    for (u32 a = 0; a < 4u; a++)
    {
        f32 weight = (f32)((instance->weightsUnorm8x4 >> (a * 8u)) & 0xFFu) / 255.0f;
        if (a > 0u && weight < 0.005f) continue;
        u32 anim = ((instance->Idx8x4 >> (a * 8u)) & 0xFFu) - desc->animOffset;
        if (anim >= numAnimations) continue;
        f32 phase = (f32)((instance->ratioUnorm16x4[a >> 1u] >> ((a & 1u) * 16u)) & 0xFFFFu) / 65535.0f;

        Pose* target = a == 0u ? poses : layer;
        SceneBundleInitAnimations(desc->bundle, target);
        SampleSkinnedAnimationPose(desc->bundle, target, (s32)anim, phase);
        if (a == 0u) continue;
        for (s32 i = 0; i < desc->bundle->numNodes; i++)
        {
            // a layer only moves the joints of its mask (an upper body action)
            if (i >= 96 || !((instance->activeBoneBitset[(a - 1u) * 3u + ((u32)i >> 5u)] >> (i & 31)) & 1u)) continue;
            poses[i].translation = VecLerp(poses[i].translation, layer[i].translation, weight);
            poses[i].rotation    = QNLerp(poses[i].rotation, layer[i].rotation, weight);
        }
    }
    for (s32 i = 0; i < desc->bundle->numNodes; i++) poses[i].rotation = QNorm(poses[i].rotation);
}

// invBind * node, packed like WriteBone of AnimationCompute.hlsl
static void WriteBones(Ragdoll* r, const b3Transform global[MAX_BONES])
{
    const ASkin* skin = &r->bundle->skins[0];
    const f32* invBind = (const f32*)skin->inverseBindMatrices;
    for (u32 i = 0; i < r->numJoints; i++)
    {
        b3Transform node = global[skin->joints[i]];
        mat4x4 inverse;
        MemCopy(&inverse, invBind + i * 16u, sizeof(mat4x4));
        mat4x4 m = M44Multiply(inverse, M44PositionRotationVec(VecSetR(node.p.x, node.p.y, node.p.z, 1.0f),
                                                               VecSetR(node.q.v.x, node.q.v.y, node.q.v.z, node.q.s)));
        u32* out = r->bones + i * AnimMtxNumF32;
        out[0] = PackHalf2((float2){ m.m[0][0], m.m[0][1] });
        out[1] = PackHalf2((float2){ m.m[0][2], m.m[1][0] });
        out[2] = PackHalf2((float2){ m.m[1][1], m.m[1][2] });
        out[3] = PackHalf2((float2){ m.m[2][0], m.m[2][1] });
        out[4] = PackHalf2((float2){ m.m[2][2], 0.0f });
        MemCopy(out + 5, &m.m[3][0], 3u * sizeof(f32));
    }
}

// the node transforms from where the bodies are, and the bones from them
static void Pull(Ragdoll* r, const RagdollSim* sim)
{
    float3 root = B3VecToFloat3(b3Body_GetPosition(sim->body[0]));
    float3 position = F3Add(r->startPosition, F3Sub(root, r->startRoot));
    r->state.position = position;
    r->state.ground   = (float3){ root.x, root.y - r->rootRadius, root.z };

    b3Transform global[MAX_BONES];
    const f32 toModel = 1.0f / r->scale;
    for (u32 i = 0; i < sim->numNodes; i++)
    {
        u32 n = sim->order[i];
        s32 bone = sim->nodeBone[n];
        if (bone >= 0)
        {
            float3 at = F3Sub(B3VecToFloat3(b3Body_GetPosition(sim->body[bone])), position);
            global[n].p = b3MulSV(toModel, b3InvRotateVector(r->rotation, Float3ToB3Vec3(at)));
            global[n].q = b3InvMulQuat(r->rotation, b3Body_GetRotation(sim->body[bone]));
            continue;
        }
        b3Transform t = { NodeTranslation(&sim->local[n]), NodeRotation(&sim->local[n]) };
        s32 p = sim->parent[n];
        if (p >= 0)
        {
            t.p = b3Add(global[p].p, b3RotateVector(global[p].q, t.p));
            t.q = b3MulQuat(global[p].q, t.q);
        }
        global[n] = t;
    }
    WriteBones(r, global);
}

static bool IsAwake(const RagdollSim* sim)
{
    for (u32 i = 0; i < sim->numBones; i++)
        if (b3Body_IsAwake(sim->body[i])) return true;
    return false;
}

static void Freeze(Ragdoll* r)
{
    if (r->sim == NO_SIM) return;
    RagdollSim* sim = &gSims[r->sim];
    for (u32 i = 0; i < sim->numBones; i++)
        if (B3_IS_NON_NULL(sim->body[i])) b3DestroyBody(sim->body[i]); // its joints go with it
    sim->used = false;
    r->sim = NO_SIM;
}

// a free simulation slot, the oldest ragdoll gives up its bodies when there is none
static u32 AcquireSim(void)
{
    for (u32 i = 0; i < RAGDOLL_MAX_SIMULATING; i++)
        if (!gSims[i].used) return i;
    Ragdoll* oldest = NULL;
    for (u32 i = 0; i < RAGDOLL_MAX; i++)
    {
        Ragdoll* r = &gRagdolls[i];
        if (r->used && r->sim != NO_SIM && (!oldest || r->age > oldest->age)) oldest = r;
    }
    if (!oldest) return NO_SIM;
    u32 sim = oldest->sim;
    Freeze(oldest);
    return sim;
}

static Ragdoll* FromHandle(u32 handle)
{
    u32 index = (handle & 0xFFFFu) - 1u;
    if (index >= RAGDOLL_MAX) return NULL;
    Ragdoll* r = &gRagdolls[index];
    return r->used && r->generation == (u16)(handle >> 16) ? r : NULL;
}

static b3BodyId CreateBone(const RagdollDesc* desc, const RagdollBoneDef* def, b3Transform at, b3Vec3 tip, s32 group)
{
    b3BodyDef bodyDef = b3DefaultBodyDef();
    bodyDef.type           = b3_dynamicBody;
    bodyDef.position       = b3ToPos(at.p);
    bodyDef.rotation       = at.q;
    bodyDef.linearVelocity = Float3ToB3Vec3(desc->velocity);
    bodyDef.gravityScale   = desc->gravityScale;
    bodyDef.linearDamping  = 0.1f;
    bodyDef.angularDamping = 0.6f;
    b3BodyId body = b3CreateBody(Physics_GetWorld(), &bodyDef);
    if (B3_IS_NULL(body)) return body;

    // no Player: the mover walks through, a negative group: no contacts between the bones of one ragdoll
    b3ShapeDef shapeDef = b3DefaultShapeDef();
    shapeDef.filter.categoryBits = PhysBit_Debris;
    shapeDef.filter.maskBits     = PhysBit_Surface | PhysBit_Terrain | PhysBit_Foliage;
    shapeDef.filter.groupIndex   = group;
    shapeDef.baseMaterial.friction          = 0.8f;
    shapeDef.baseMaterial.rollingResistance = 0.2f;

    const f32 radius = def->radius * desc->worldPerMeter;
    const f32 length = b3Length(tip);
    b3ShapeId shape;
    if (length > radius * 1.5f)
    {
        // the far cap ends at the tip, a foot capsule would start inside the ground otherwise
        b3Capsule capsule = { b3Vec3_zero, b3MulSV((length - radius) / length, tip), radius };
        shape = b3CreateCapsuleShape(body, &shapeDef, &capsule);
    }
    else
    {
        b3Sphere sphere = { b3MulSV(0.5f, tip), radius };
        shape = b3CreateSphereShape(body, &shapeDef, &sphere);
    }
    if (B3_IS_NULL(shape)) { b3DestroyBody(body); return b3_nullBodyId; }
    return body;
}

static bool CreateJoint(const RagdollDesc* desc, const RagdollBoneDef* def, b3BodyId parent, b3BodyId child,
                        b3Quat restParent, b3Quat restChild, b3Vec3 restDirection, f32 length)
{
    // the joint's z: the bone's direction at rest (cone and twist) or the hinge axis, both in model space
    b3Vec3 axis = restDirection;
    if (def->joint == RagdollJoint_Hinge)
        axis = b3InvRotateVector(ToB3Quat(desc->modelRotation), Float3ToB3Vec3(def->axis));
    b3Quat frame = b3ComputeQuatBetweenUnitVectors(b3Vec3_axisZ, b3Normalize(axis));

    b3Vec3 offset = b3SubPos(b3Body_GetPosition(child), b3Body_GetPosition(parent));
    b3Transform frameA = { b3InvRotateVector(b3Body_GetRotation(parent), offset), b3InvMulQuat(restParent, frame) };
    b3Transform frameB = { b3Vec3_zero, b3InvMulQuat(restChild, frame) };

    const f32 torque = JOINT_FRICTION * b3Body_GetMass(child) * 9.81f * desc->gravityScale * Maxf32(length, 0.1f);
    b3JointId joint;
    if (def->joint == RagdollJoint_Hinge)
    {
        b3RevoluteJointDef jointDef = b3DefaultRevoluteJointDef();
        jointDef.base.bodyIdA     = parent;
        jointDef.base.bodyIdB     = child;
        jointDef.base.localFrameA = frameA;
        jointDef.base.localFrameB = frameB;
        jointDef.enableLimit    = true;
        jointDef.lowerAngle     = def->minAngle * MATH_DegToRad;
        jointDef.upperAngle     = def->maxAngle * MATH_DegToRad;
        jointDef.enableMotor    = true;
        jointDef.maxMotorTorque = torque;
        joint = b3CreateRevoluteJoint(Physics_GetWorld(), &jointDef);
    }
    else
    {
        b3SphericalJointDef jointDef = b3DefaultSphericalJointDef();
        jointDef.base.bodyIdA     = parent;
        jointDef.base.bodyIdB     = child;
        jointDef.base.localFrameA = frameA;
        jointDef.base.localFrameB = frameB;
        jointDef.enableConeLimit  = true;
        jointDef.coneAngle        = def->cone * MATH_DegToRad;
        jointDef.enableTwistLimit = true;
        jointDef.lowerTwistAngle  = def->minAngle * MATH_DegToRad;
        jointDef.upperTwistAngle  = def->maxAngle * MATH_DegToRad;
        jointDef.enableMotor      = true;
        jointDef.maxMotorTorque   = torque;
        joint = b3CreateSphericalJoint(Physics_GetWorld(), &jointDef);
    }
    return B3_IS_NON_NULL(joint);
}

static bool BuildBodies(const RagdollDesc* desc, Ragdoll* r, RagdollSim* sim, s32 group)
{
    const SceneBundle* bundle = desc->bundle;
    u16 node[RAGDOLL_MAX_BONES];
    b3Transform rest[MAX_BONES], death[MAX_BONES];
    {
        Pose restLocal[MAX_BONES];
        if (!SceneBundleInitAnimations(bundle, restLocal)) return false;
        Flatten(sim, restLocal, rest);
    }
    Flatten(sim, sim->local, death);

    for (u32 b = 0; b < desc->numBones; b++)
    {
        const RagdollBoneDef* def = &desc->bones[b];
        s32 n = FindNode(bundle, def->node);
        s32 tip = def->tip ? FindNode(bundle, def->tip) : n;
        if (n < 0 || tip < 0) { AX_WARN("ragdoll node missing: %s", n < 0 ? def->node : def->tip); return false; }
        node[b] = (u16)n;
        sim->nodeBone[n] = (s8)b;

        b3Transform at;
        at.p = b3Add(Float3ToB3Vec3(r->startPosition), b3MulSV(r->scale, b3RotateVector(r->rotation, death[n].p)));
        at.q = b3MulQuat(r->rotation, death[n].q);
        b3Vec3 toTip = b3MulSV(r->scale, b3InvRotateVector(death[n].q, b3Sub(death[tip].p, death[n].p)));
        sim->body[b] = CreateBone(desc, def, at, toTip, group);
        sim->numBones = b + 1u;
        if (B3_IS_NULL(sim->body[b])) { AX_WARN("ragdoll body failed: %s", def->node); return false; }
    }

    for (u32 b = 1; b < desc->numBones; b++)
    {
        s32 p = sim->parent[node[b]];
        while (p >= 0 && sim->nodeBone[p] < 0) p = sim->parent[p];
        u32 parent = p >= 0 ? (u32)sim->nodeBone[p] : 0u;

        const RagdollBoneDef* def = &desc->bones[b];
        s32 tip = def->tip ? FindNode(bundle, def->tip) : node[b];
        b3Vec3 direction = b3Sub(rest[tip].p, rest[node[b]].p);
        f32 length = b3Length(direction) * r->scale;
        if (length < 1.0e-4f) direction = b3Sub(rest[node[b]].p, rest[node[parent]].p);
        if (!CreateJoint(desc, def, sim->body[parent], sim->body[b], rest[node[parent]].q, rest[node[b]].q,
                         b3Normalize(direction), length))
        {
            AX_WARN("ragdoll joint failed: %s", def->node);
            return false;
        }
    }
    return true;
}

u32 Ragdoll_Start(const RagdollDesc* desc)
{
    const SceneBundle* bundle = desc->bundle;
    if (!bundle || bundle->numSkins <= 0 || bundle->numNodes > (s32)MAX_BONES ||
        desc->numBones == 0u || desc->numBones > RAGDOLL_MAX_BONES || desc->scale <= 0.0f ||
        desc->sparse >= MAX_ANIM_INSTANCES)
    {
        AX_WARN("ragdoll: unusable model or bone list");
        return 0u;
    }

    u32 index = 0;
    while (index < RAGDOLL_MAX && gRagdolls[index].used) index++;
    if (index == RAGDOLL_MAX) { AX_WARN("too many ragdolls"); return 0u; }
    u32 s = AcquireSim();
    if (s == NO_SIM) return 0u;

    Ragdoll* r = &gRagdolls[index];
    RagdollSim* sim = &gSims[s];
    u16 generation = (u16)(r->generation + 1u);
    MemsetZero(r, sizeof(*r));
    MemsetZero(sim, sizeof(*sim));
    MemSet(sim->nodeBone, 0xFF, sizeof(sim->nodeBone));
    sim->used = true;
    sim->numNodes = (u32)bundle->numNodes;
    r->used        = true;
    r->sim         = (u16)s;
    r->enabled     = true;
    r->generation  = generation;
    r->anims       = desc->anims;
    r->bundle      = bundle;
    r->ranges[0]   = (RagdollRange){ desc->sparse, desc->numEntities };
    r->numRanges   = 1u + Minu32(desc->numExtra, RAGDOLL_MAX_EXTRA);
    for (u32 i = 1; i < r->numRanges; i++) r->ranges[i] = desc->extra[i - 1u];
    r->numJoints   = Minu32((u32)bundle->skins[0].numJoints, MAX_BONES);
    r->scale       = desc->scale;
    r->rootRadius  = desc->bones[0].radius * desc->worldPerMeter;
    r->rotation    = ToB3Quat(desc->rotation);
    Vec3Store(&r->startPosition.x, desc->position);

    OrderNodes(bundle, sim);
    SamplePose(desc, sim->local);
    // bones of one ragdoll never collide with each other
    if (!BuildBodies(desc, r, sim, -(s32)(index + 1u)))
    {
        Freeze(r);
        r->used = false;
        return 0u;
    }
    r->startRoot = B3VecToFloat3(b3Body_GetPosition(sim->body[0]));

    u32 chest = desc->numBones > 1u ? 1u : 0u;
    f32 mass = 0.0f;
    for (u32 i = 0; i < sim->numBones; i++) mass += b3Body_GetMass(sim->body[i]);
    b3Body_ApplyLinearImpulseToCenter(sim->body[chest], b3MulSV(mass, Float3ToB3Vec3(desc->push)), true);

    Pull(r, sim);
    for (u32 k = 0; k < r->numRanges; k++)
        for (u32 i = 0; i < r->ranges[k].numEntities; i++)
            AnimationSystem_SetBoneOverride(r->anims, r->ranges[k].sparse + i, r->bones, r->numJoints);
    return ((u32)generation << 16) | (index + 1u);
}

bool Ragdoll_Update(u32 handle, f32 dt, RagdollState* out)
{
    Ragdoll* r = FromHandle(handle);
    if (!r) return false;
    if (r->sim != NO_SIM && dt > 0.0f)
    {
        const RagdollSim* sim = &gSims[r->sim];
        r->age += dt;
        if (r->enabled && IsAwake(sim)) Pull(r, sim);
    }
    *out = r->state;
    return true;
}

// every bone the player's cylinder touches is brought up to a share of the player's speed, away from them
static void Kick(const RagdollSim* sim, float3 feet, f32 height, f32 radius, float3 velocity, f32 speed)
{
    const f32 wanted = Minf32(speed * KICK_SHARE, KICK_MAX_SPEED);
    for (u32 i = 0; i < sim->numBones; i++)
    {
        b3ShapeId shape;
        if (b3Body_GetShapes(sim->body[i], &shape, 1) < 1) continue;
        b3AABB box = b3Shape_GetAABB(shape);
        if (box.upperBound.y < feet.y - height * 0.5f || box.lowerBound.y > feet.y + height) continue;
        b3Vec3 point = { Clampf32(feet.x, box.lowerBound.x, box.upperBound.x),
                         (box.lowerBound.y + box.upperBound.y) * 0.5f,
                         Clampf32(feet.z, box.lowerBound.z, box.upperBound.z) };
        f32 dx = point.x - feet.x, dz = point.z - feet.z;
        f32 distance = Sqrtf(dx * dx + dz * dz);
        if (distance > radius) continue;

        // half where the player goes, half out of the way
        b3Vec3 direction = { velocity.x / speed, 0.0f, velocity.z / speed };
        if (distance > 0.01f) direction = b3Add(direction, (b3Vec3){ dx / distance, 0.0f, dz / distance });
        direction.y = KICK_LIFT;
        direction = b3Normalize(direction);

        f32 missing = wanted - b3Dot(b3Body_GetLinearVelocity(sim->body[i]), direction);
        if (missing <= 0.0f) continue;
        b3Body_ApplyLinearImpulse(sim->body[i], b3MulSV(missing * b3Body_GetMass(sim->body[i]), direction),
                                  b3ToPos(point), true);
    }
}

void Ragdoll_Interact(float3 feet, f32 height, f32 radius, float3 velocity)
{
    const f32 speed = Sqrtf(velocity.x * velocity.x + velocity.z * velocity.z);
    for (u32 index = 0; index < RAGDOLL_MAX; index++)
    {
        Ragdoll* r = &gRagdolls[index];
        if (!r->used || r->sim == NO_SIM) continue;
        const RagdollSim* sim = &gSims[r->sim];
        f32 dx = r->state.ground.x - feet.x, dz = r->state.ground.z - feet.z;
        f32 distanceSq = dx * dx + dz * dz;

        bool enable = r->enabled;
        if (distanceSq < BODY_NEAR * BODY_NEAR) enable = true;
        else if (distanceSq > BODY_FAR * BODY_FAR && (r->age > SETTLE_SECONDS || !IsAwake(sim))) enable = false;
        if (enable != r->enabled)
        {
            r->enabled = enable;
            for (u32 i = 0; i < sim->numBones; i++)
            {
                if (enable) b3Body_Enable(sim->body[i]);
                else        b3Body_Disable(sim->body[i]);
            }
        }
        // a body is a few units long, farther than this no bone is in reach
        if (r->enabled && speed > KICK_MIN_SPEED && distanceSq < 64.0f) Kick(sim, feet, height, radius, velocity, speed);
    }
}

bool Ragdoll_GetJoint(u32 handle, u32 joint, mat4x4* out)
{
    Ragdoll* r = FromHandle(handle);
    if (!r || joint >= r->numJoints) return false;
    *out = UnpackGPUBone(r->bones + joint * AnimMtxNumF32);
    return true;
}

void Ragdoll_Stop(u32 handle)
{
    Ragdoll* r = FromHandle(handle);
    if (!r) return;
    Freeze(r);
    for (u32 k = 0; k < r->numRanges; k++)
        for (u32 i = 0; i < r->ranges[k].numEntities; i++)
            AnimationSystem_ClearBoneOverride(r->anims, r->ranges[k].sparse + i);
    r->used = false;
}
