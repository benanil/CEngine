#include "Debris.h"
#include "Include/Terrain.h"
#include "Include/Physics.h"
#include "Include/Random.h"
#include "Include/Platform.h"
#include "Include/Memory.h"
#include "Math/Quaternion.h"

#include <box3d/box3d.h>

#define DEBRIS_HULL_MAX_VERTS 32
#define DEBRIS_END_SCALE      0.7f // pieces shrink towards this while dissolving
#define DEBRIS_SPREAD_SPEED   2.5f
#define DEBRIS_PUSH_SPEED     1.5f
#define DEBRIS_LIFT_SPEED     1.5f
#define DEBRIS_SPIN_SPEED     3.0f
#define DEBRIS_DENSITY        400.0f

#define FALL_START_ANGLE    0.03f // radians
#define FALL_START_SPEED    0.12f // radians per second
#define FALL_GROUND_ANGLE   0.35f // the ground is not tested before this, the base always touches it
#define FALL_MAX_ANGLE      2.0f  // falling off a ledge stops here
#define FALL_PROBE_RADIUS   0.5f
#define FALL_BOUNCE         0.18f // speed kept by the one bounce
#define FALL_REST_TIME      2.5f  // lies this long before dissolving
#define FALL_GRAVITY        9.81f

STATIC_ASSERT(sizeof(float3) == sizeof(b3Vec3), "hull points are read straight from mesh positions");

typedef struct DebrisSet_
{
    b3HullData* hulls[DEBRIS_MAX_PIECES];
    float3      centers[DEBRIS_MAX_PIECES]; // local space, pieces share the source object's origin
    u32         bundleIdx;
    u32         numPieces;
} DebrisSet;

typedef struct DebrisBurst_
{
    b3BodyId bodies[DEBRIS_MAX_PIECES];
    Range    sparse;
    f32      age;
    f32      scale;
    u32      setId;
    bool     active;
} DebrisBurst;

typedef struct FallingTree_
{
    v128f        rest;   // rotation while standing
    float3       base;
    float3       dir;    // horizontal fall direction
    Range        sparse;
    DebrisLandFn onLand; // NULL once landed
    f32          height;
    f32          angle;
    f32          speed;
    f32          age;    // seconds since landing
    bool         active;
} FallingTree;

static FallingTree gFalls[DEBRIS_MAX_FALLS];
static DebrisSet   gSets[DEBRIS_MAX_SETS];
static DebrisBurst gBursts[DEBRIS_MAX_BURSTS];
static u32         gNumSets;
static u32         gSeed = 0x2545F491u;

u32 Debris_RegisterSet(u32 bundleIdx, const MeshBuilder* pieces, u32 numPieces)
{
    if (gNumSets >= DEBRIS_MAX_SETS || bundleIdx == INVALID_BUNDLE || numPieces == 0u) {
        AX_WARN("debris set registration failed");
        return DEBRIS_INVALID_SET;
    }

    DebrisSet* set = &gSets[gNumSets];
    MemSet(set, 0, sizeof(*set));
    set->bundleIdx = bundleIdx;
    set->numPieces = Minu32(numPieces, DEBRIS_MAX_PIECES);

    for (u32 i = 0; i < set->numPieces; i++)
    {
        const MeshBuilder* piece = &pieces[i];
        u32 numVertex = (u32)piece->primitive->numVertices;
        set->hulls[i] = b3CreateHull((const b3Vec3*)piece->positions, (int)numVertex, DEBRIS_HULL_MAX_VERTS);
        if (!set->hulls[i]) AX_WARN("debris hull failed, piece %u", i);
        v128f mn = VecLoad(piece->primitive->min);
        v128f mx = VecLoad(piece->primitive->max);
        set->centers[i] = Vec3Get(VecMulf(VecAdd(mn, mx), 0.5f));
    }
    return gNumSets++;
}

static void DestroyBodies(DebrisBurst* burst)
{
    for (u32 i = 0; i < DEBRIS_MAX_PIECES; i++)
    {
        if (B3_IS_NON_NULL(burst->bodies[i])) b3DestroyBody(burst->bodies[i]);
        burst->bodies[i] = b3_nullBodyId;
    }
    burst->active = false;
}

static void RemoveBurst(DebrisBurst* burst)
{
    Scene* scene = Foliage_GetScene();
    DestroyBodies(burst);
    RenderSet_RemoveEntityRangeStaged(&scene->surfaceSet, burst->sparse);
    RenderSet_CompactEntities(&scene->surfaceSet);
    scene->renderDataDirty = 1;
}

// free slot, otherwise the oldest burst gets recycled
static DebrisBurst* AcquireBurst(void)
{
    DebrisBurst* oldest = &gBursts[0];
    for (u32 i = 0; i < DEBRIS_MAX_BURSTS; i++)
    {
        if (!gBursts[i].active) return &gBursts[i];
        if (gBursts[i].age > oldest->age) oldest = &gBursts[i];
    }
    RemoveBurst(oldest);
    return oldest;
}

static f32 NextRandom(f32 mn, f32 mx)
{
    gSeed = WangHash(gSeed + 0x9E3779B9u);
    return RepeatMinMaxF32(gSeed, mn, mx);
}

static b3BodyId CreatePieceBody(const DebrisSet* set, u32 piece, const Entity* entity, f32 scale, float3 hitPoint, float3 hitDir)
{
    if (!set->hulls[piece]) return b3_nullBodyId;

    float3 center = F3Add(EntityGetPos(entity), QMulVec3(F3MulF(set->centers[piece], scale), EntityGetRotation(entity)));
    float3 away = F3NormSafe(F3Sub(center, hitPoint));
    float3 velocity = F3Add(F3MulF(away, DEBRIS_SPREAD_SPEED), F3MulF(hitDir, DEBRIS_PUSH_SPEED));
    velocity.y += DEBRIS_LIFT_SPEED;

    b3BodyDef bd       = b3DefaultBodyDef();
    bd.type            = b3_dynamicBody;
    bd.position        = v128fToB3Vec3(entity->position);
    bd.rotation        = EntityGetB3Quat(entity);
    bd.linearVelocity  = Float3ToB3Vec3(velocity);
    bd.angularVelocity = (b3Vec3){ NextRandom(-DEBRIS_SPIN_SPEED, DEBRIS_SPIN_SPEED),
                                   NextRandom(-DEBRIS_SPIN_SPEED, DEBRIS_SPIN_SPEED),
                                   NextRandom(-DEBRIS_SPIN_SPEED, DEBRIS_SPIN_SPEED) };
    bd.userData        = (void*)PHYSICS_DEBRIS_USERDATA;
    b3BodyId body = b3CreateBody(Physics_GetWorld(), &bd);

    // no piece to piece contacts: fracture hulls overlap at spawn and would explode apart
    b3ShapeDef sd          = b3DefaultShapeDef();
    sd.density             = DEBRIS_DENSITY;
    sd.filter.categoryBits = PhysBit_Debris;
    sd.filter.maskBits     = PhysBit_Surface | PhysBit_Terrain | PhysBit_Foliage;
    b3ShapeId shape = b3CreateTransformedHullShape(body, &sd, set->hulls[piece], b3Transform_identity,
                                                   (b3Vec3){ scale, scale, scale });
    if (B3_IS_NULL(shape))
    {
        AX_WARN("debris shape failed, piece %u", piece);
        b3DestroyBody(body);
        return b3_nullBodyId;
    }
    return body;
}

void Debris_Spawn(u32 setId, const Entity* source, float3 hitPoint, float3 hitDir)
{
    if (setId >= gNumSets) {
        AX_WARN("debris spawn: invalid set");
        return;
    }
    const DebrisSet* set = &gSets[setId];
    Scene* scene = Foliage_GetScene();
    DebrisBurst* burst = AcquireBurst();

    v128f scaleV = EntityGetScaleV(source);
    SpawnResult spawned = Scene_Spawn(scene, set->bundleIdx, source->position, EntityGetRotation(source),
                                      scaleV, EntityFlags_Transient);
    if (!spawned.sparse) {
        AX_WARN("debris spawn failed");
        return;
    }

    RenderSet* renderSet = &scene->surfaceSet;
    MemSet(burst, 0, sizeof(*burst));
    burst->sparse = (Range){ SparseIDFromSparseData(renderSet, spawned.sparse), spawned.numEntityAdded };
    burst->scale  = VecGetX(scaleV);
    burst->setId  = setId;
    burst->active = true;

    u32 numPieces = Minu32(spawned.numEntityAdded, set->numPieces);
    for (u32 i = 0; i < numPieces; i++)
    {
        const Entity* entity = &renderSet->entities[renderSet->sparseData[burst->sparse.start + i].id];
        burst->bodies[i] = CreatePieceBody(set, i, entity, burst->scale, hitPoint, hitDir);
    }
}

static void SyncBurst(const DebrisBurst* burst, RenderSet* renderSet)
{
    const DebrisSet* set = &gSets[burst->setId];
    f32 fade = Saturatef32((burst->age - DEBRIS_SOLID_TIME) / DEBRIS_FADE_TIME);
    u32 level = fade > 0.0f ? Minu32(1u + (u32)(fade * ENTITY_FADE_MAX), ENTITY_FADE_MAX) : 0u;
    f32 shrink = 1.0f + (DEBRIS_END_SCALE - 1.0f) * fade;
    u32 numPieces = Minu32(burst->sparse.count, set->numPieces);

    for (u32 i = 0; i < numPieces; i++)
    {
        if (B3_IS_NULL(burst->bodies[i])) continue;
        Entity* entity = &renderSet->entities[renderSet->sparseData[burst->sparse.start + i].id];
        v128f rotation = B3ToQuat(b3Body_GetRotation(burst->bodies[i]));
        float3 position = B3VecToFloat3(b3Body_GetPosition(burst->bodies[i]));
        // shrink around the piece center instead of the shared object origin
        float3 offset = F3MulF(set->centers[i], burst->scale * (1.0f - shrink));
        position = F3Add(position, QMulVec3(offset, rotation));

        EntitySetPositionV(entity, VecSetR(position.x, position.y, position.z, 0.0f));
        EntitySetRotation(entity, rotation);
        EntitySetScaleV(entity, VecSet1(burst->scale * shrink));
        EntitySetFade(entity, level);
    }
}

f32 Debris_ObjectHeight(const Entity* source)
{
    const RenderSet* set = &Foliage_GetScene()->surfaceSet;
    const PrimitiveGroup* group = &set->primitiveGroups[EntityGetPrimitiveID(source)];
    return VecGetY(group->aabbMax) * VecGetY(EntityGetScaleV(source));
}

static void RemoveFall(FallingTree* fall)
{
    Scene* scene = Foliage_GetScene();
    RenderSet_RemoveEntityRangeStaged(&scene->surfaceSet, fall->sparse);
    RenderSet_CompactEntities(&scene->surfaceSet);
    scene->renderDataDirty = 1;
    fall->active = false;
}

// free slot, otherwise the one that has been lying the longest gets recycled
static FallingTree* AcquireFall(void)
{
    FallingTree* oldest = &gFalls[0];
    for (u32 i = 0; i < DEBRIS_MAX_FALLS; i++)
    {
        if (!gFalls[i].active) return &gFalls[i];
        if (gFalls[i].age > oldest->age) oldest = &gFalls[i];
    }
    RemoveFall(oldest);
    return oldest;
}

void Debris_Fell(u32 bundleIdx, const Entity* source, float3 dir, DebrisLandFn onLand)
{
    Scene* scene = Foliage_GetScene();
    FallingTree* fall = AcquireFall();
    f32 height = Debris_ObjectHeight(source);

    SpawnResult spawned = Scene_Spawn(scene, bundleIdx, source->position, EntityGetRotation(source),
                                      EntityGetScaleV(source), EntityFlags_Transient);
    if (!spawned.sparse) {
        AX_WARN("falling tree spawn failed");
        return;
    }

    *fall = (FallingTree){
        .rest   = EntityGetRotation(source),
        .base   = EntityGetPos(source),
        .dir    = dir,
        .sparse = { SparseIDFromSparseData(&scene->surfaceSet, spawned.sparse), spawned.numEntityAdded },
        .onLand = onLand,
        .height = height,
        .angle  = FALL_START_ANGLE,
        .speed  = FALL_START_SPEED,
        .active = true
    };
}

static float3 FallPoint(const FallingTree* fall, f32 t)
{
    float3 axis = F3MulF(fall->dir, Sin(fall->angle));
    axis.y += Cos(fall->angle);
    return F3Add(fall->base, F3MulF(axis, fall->height * t));
}

static bool FallTouchesGround(const FallingTree* fall)
{
    if (fall->angle < FALL_GROUND_ANGLE) return false;
    static const f32 probes[3] = { 0.35f, 0.6f, 0.85f };
    for (u32 i = 0; i < 3u; i++)
    {
        float3 point = FallPoint(fall, probes[i]);
        PhysTouch touch;
        Physics_OverlapCapsule(point, point, FALL_PROBE_RADIUS, PhysBit_Terrain, &touch);
        if (touch.terrain) return true;
    }
    return false;
}

// a rod pivoting at its end. the first ground contact bounces it once
static void SimulateFall(FallingTree* fall, f32 dt)
{
    // speed is zero only at rest on the ground
    if (!fall->onLand && fall->speed == 0.0f) return;

    f32 previous = fall->angle;
    fall->speed += 1.5f * FALL_GRAVITY / Maxf32(fall->height, 1.0f) * Sin(fall->angle) * dt;
    fall->angle += fall->speed * dt;

    if (fall->angle < FALL_MAX_ANGLE && !(fall->speed > 0.0f && FallTouchesGround(fall))) return;

    fall->angle = previous;
    if (fall->onLand)
    {
        fall->onLand(fall->base, FallPoint(fall, 1.0f));
        fall->onLand = NULL;
        fall->speed *= -FALL_BOUNCE;
    }
    else fall->speed = 0.0f;
}

static void UpdateFalls(f32 dt)
{
    Scene* scene = Foliage_GetScene();
    RenderSet* set = &scene->surfaceSet;
    for (u32 f = 0; f < DEBRIS_MAX_FALLS; f++)
    {
        FallingTree* fall = &gFalls[f];
        if (!fall->active) continue;

        SimulateFall(fall, Minf32(dt, 1.0f / 30.0f));
        if (!fall->onLand) fall->age += dt;
        if (fall->age >= FALL_REST_TIME + DEBRIS_FADE_TIME)
        {
            RemoveFall(fall);
            continue;
        }

        f32 fade = Saturatef32((fall->age - FALL_REST_TIME) / DEBRIS_FADE_TIME);
        u32 level = fade > 0.0f ? Minu32(1u + (u32)(fade * ENTITY_FADE_MAX), ENTITY_FADE_MAX) : 0u;
        float3 axis = F3NormSafe(F3Cross(F3Up(), fall->dir));
        v128f rotation = QNormEst(QMul(fall->rest, QFromAxisAngle(axis, fall->angle)));

        // every part of a tree has its origin at the base, so rotating them is enough
        for (u32 i = 0; i < fall->sparse.count; i++)
        {
            Entity* entity = &set->entities[set->sparseData[fall->sparse.start + i].id];
            EntitySetRotation(entity, rotation);
            EntitySetFade(entity, level);
        }
        scene->renderDataDirty = 1;
    }
}

void Debris_Update(f32 dt)
{
    UpdateFalls(dt);
    Scene* scene = Foliage_GetScene();
    for (u32 i = 0; i < DEBRIS_MAX_BURSTS; i++)
    {
        DebrisBurst* burst = &gBursts[i];
        if (!burst->active) continue;
        burst->age += dt;
        if (burst->age >= DEBRIS_SOLID_TIME + DEBRIS_FADE_TIME)
        {
            RemoveBurst(burst);
            continue;
        }
        SyncBurst(burst, &scene->surfaceSet);
        scene->renderDataDirty = 1;
    }
}

u32 Debris_GetPushers(v128f* out, u32 capacity, f32 radius)
{
    u32 count = 0u;
    for (u32 b = 0; b < DEBRIS_MAX_BURSTS; b++)
    {
        const DebrisBurst* burst = &gBursts[b];
        if (!burst->active) continue;
        for (u32 i = 0; i < DEBRIS_MAX_PIECES && count < capacity; i++)
        {
            if (B3_IS_NULL(burst->bodies[i]) || !b3Body_IsValid(burst->bodies[i])) continue;
            float3 p = B3VecToFloat3(b3Body_GetPosition(burst->bodies[i]));
            out[count++] = VecSetR(p.x, p.y, p.z, radius);
        }
    }
    return count;
}

void Debris_Reset(void)
{
    for (u32 i = 0; i < DEBRIS_MAX_BURSTS; i++)
        if (gBursts[i].active) DestroyBodies(&gBursts[i]);
    MemSet(gFalls, 0, sizeof(gFalls));
}

void Debris_Destroy(void)
{
    Debris_Reset();
    for (u32 s = 0; s < gNumSets; s++)
        for (u32 i = 0; i < gSets[s].numPieces; i++)
            if (gSets[s].hulls[i]) b3DestroyHull(gSets[s].hulls[i]);
    MemSet(gSets, 0, sizeof(gSets));
    gNumSets = 0;
}

u32 Debris_NumBursts(void)
{
    u32 count = 0;
    for (u32 i = 0; i < DEBRIS_MAX_BURSTS; i++)
        count += gBursts[i].active;
    return count;
}
