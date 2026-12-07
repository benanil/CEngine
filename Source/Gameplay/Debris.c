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

void Debris_Update(f32 dt)
{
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
