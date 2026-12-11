#include "Debris.h"
#include "Include/Terrain.h"
#include "Include/Physics.h"
#include "Include/Random.h"
#include "Include/Platform.h"
#include "Include/Memory.h"
#include "Include/Audio.h"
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
#define FALL_REST_TIME      0.8f  // lies this long before dissolving
#define FALL_FADE_TIME      0.6f
#define FALL_GRAVITY        9.81f
#define FALL_WOBBLE         0.012f // radians, the tree shaking while it still stands on the cut

#define DEBRIS_MAX_CUT_TREES 8u
#define CUT_COLLIDER_ABOVE   1.2f  // meters the collider of a tree being cut reaches above the band, the axe hits it
#define CUT_HIDDEN_SCALE     1.0e-4f // knocked out pieces shrink to nothing instead of leaving the render set
#define DEBRIS_MAX_STUMPS    64u
#define DEBRIS_MAX_LOGS      64u
#define DEBRIS_LOGS_PER_TREE 3u
#define LOG_LENGTH           3.5f  // meters, a tree is cut into this many
#define LOG_MAX_TRUNK        10.0f // trunk meters turned into logs
#define LOG_MIN_RADIUS       0.1f
#define LOG_FIT              0.65f // thinner than the trunk it replaces
#define LOG_GAP              0.98f
#define LOG_PUSH_RADIUS      1.4f  // grass bends this far around a log
#define DEBRIS_MAX_PUSHER_CANDIDATES (DEBRIS_MAX_BURSTS * DEBRIS_MAX_PIECES + DEBRIS_MAX_LOGS)
#define LOG_DENSITY          900.0f // wet wood
#define LOG_LINEAR_DAMPING   0.5f
#define LOG_ANGULAR_DAMPING  2.0f
#define LOG_FRICTION         1.0f
#define LOG_RESTITUTION      0.0f
#define LOG_ROLLING          0.15f // rolls a little and stops
#define LOG_HIT_SPEED        2.5f  // velocity change that makes a sound
#define LOG_HIT_COOLDOWN     0.25f

extern void Physics_DestroyEntityBody(struct Scene_* scene, const Entity* entity); // Physics.c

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
    f32          delay;  // seconds left before it tips
    f32          time;
    float3       pivotOffset; // from the entity origin to the pivot, scaled but not rotated
    // cut trees turn into logs on landing
    u32          logBundle; // INVALID_BUNDLE for none
    f32          trunkLength, radius, topRadius;
    bool         active;
} FallingTree;

// a tree the axe is working on: stump, wedge pieces and the rest of the tree, spawned in place of the foliage object
typedef struct CutTree_
{
    FoliageInstance instance; // the object it replaced, gives the transform and the key
    FoliageTreeCut  cut;
    Range           sparse;   // every part of the cut bundle
    u32             piecesLeft; // bit per wedge piece
    u32             serial;
    bool            active;
} CutTree;

typedef struct TreeStump_
{
    Range sparse;
    bool  active;
} TreeStump;

typedef struct DebrisLog_
{
    b3BodyId body;
    Range    sparse;
    u32      bundle;
    float3   velocity; // last frame, a sudden change is an impact
    f32      age;
    f32      cooldown;
    bool     active;
} DebrisLog;

static CutTree     gCutTrees[DEBRIS_MAX_CUT_TREES];
static TreeStump   gStumps[DEBRIS_MAX_STUMPS];
static DebrisLog   gLogs[DEBRIS_MAX_LOGS];
static u32         gCutSerial;
static u32         gNextStump;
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
    bd.userData        = NULL; // debris, told apart by PhysBit_Debris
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

static void SpawnLogs(const FallingTree* fall);

// a cut tree that has landed leaves its logs behind, they only show up once the tree is gone
static void RemoveFall(FallingTree* fall)
{
    Scene* scene = Foliage_GetScene();
    RenderSet_RemoveEntityRangeStaged(&scene->surfaceSet, fall->sparse);
    RenderSet_CompactEntities(&scene->surfaceSet);
    scene->renderDataDirty = 1;
    fall->active = false;
    if (!fall->onLand) SpawnLogs(fall);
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
        .logBundle = INVALID_BUNDLE,
        .active = true
    };
}

static Entity* SparseEntity(RenderSet* set, u32 sparse)
{
    return &set->entities[set->sparseData[sparse].id];
}

static void RemoveRange(Range sparse)
{
    Scene* scene = Foliage_GetScene();
    RenderSet_RemoveEntityRangeStaged(&scene->surfaceSet, sparse);
    RenderSet_CompactEntities(&scene->surfaceSet);
    scene->renderDataDirty = 1;
}

// spawns the bundle and returns its entities, count 0 on failure
static Range SpawnRange(u32 bundleIdx, v128f position, v128f rotation, v128f scale)
{
    Scene* scene = Foliage_GetScene();
    SpawnResult spawned = Scene_Spawn(scene, bundleIdx, position, rotation, scale, EntityFlags_Transient);
    if (!spawned.sparse) return (Range){ 0 };
    return (Range){ SparseIDFromSparseData(&scene->surfaceSet, spawned.sparse), spawned.numEntityAdded };
}

static CutTree* FindCutTree(u32 key)
{
    for (u32 i = 0; i < DEBRIS_MAX_CUT_TREES; i++)
        if (gCutTrees[i].active && gCutTrees[i].instance.key == key) return &gCutTrees[i];
    return NULL;
}

bool Debris_IsCutTree(u32 key)
{
    return FindCutTree(key) != NULL;
}

bool Debris_FindCutTree(u32 sparseIdx, FoliageInstance* out)
{
    for (u32 i = 0; i < DEBRIS_MAX_CUT_TREES; i++)
    {
        const CutTree* tree = &gCutTrees[i];
        if (!tree->active || sparseIdx < tree->sparse.start || sparseIdx >= tree->sparse.start + tree->sparse.count) continue;
        *out = tree->instance;
        out->sparseIdx = sparseIdx;
        return true;
    }
    return false;
}

static u32 PieceFirstPart(const CutTree* tree, u32 piece)
{
    return tree->sparse.start + tree->cut.numStumpParts + piece * tree->cut.numPieceParts;
}

static void HidePiece(CutTree* tree, u32 piece)
{
    RenderSet* set = &Foliage_GetScene()->surfaceSet;
    for (u32 p = 0; p < tree->cut.numPieceParts; p++)
        EntitySetScaleV(SparseEntity(set, PieceFirstPart(tree, piece) + p), VecSet1(CUT_HIDDEN_SCALE));
    tree->piecesLeft &= ~(1u << piece);
    Foliage_GetScene()->renderDataDirty = 1;
}

// capsule along the trunk of a cut tree on its first part, from the ground to top (meters above the base)
static void SetCutCollider(const CutTree* tree, f32 top)
{
    Scene* scene = Foliage_GetScene();
    Entity* root = SparseEntity(&scene->surfaceSet, tree->sparse.start);
    Physics_DestroyEntityBody(scene, root);
    EntityAddFlags(root, EntityFlags_ColliderEnabled);
    f32 scale = VecGetY(EntityGetScaleV(&tree->instance.entity));
    b3Capsule capsule = {
        .center1 = { tree->cut.axis.x * scale, 0.0f, tree->cut.axis.z * scale },
        .center2 = { tree->cut.axis.x * scale, top, tree->cut.axis.z * scale },
        .radius  = tree->cut.radius * scale
    };
    PhysicsCreateEntityBody(scene, root, &capsule, b3_capsuleShape);
}

bool Debris_BeginCut(const FoliageInstance* instance, const FoliageTreeCut* cut)
{
    if (FindCutTree(instance->key)) return true;

    CutTree* slot = NULL;
    for (u32 i = 0; i < DEBRIS_MAX_CUT_TREES && !slot; i++)
        if (!gCutTrees[i].active) slot = &gCutTrees[i];
    if (!slot)
    {
        // too many half cut trees, the oldest gives way
        CutTree* oldest = &gCutTrees[0];
        for (u32 i = 1; i < DEBRIS_MAX_CUT_TREES; i++)
            if (gCutTrees[i].serial < oldest->serial) oldest = &gCutTrees[i];
        float3 dir = { 1.0f, 0.0f, 0.0f };
        Debris_FellCut(oldest->instance.key, dir, NULL);
        slot = oldest;
    }

    const Entity* source = &instance->entity;
    Range sparse = SpawnRange(cut->treeBundle, source->position, EntityGetRotation(source), EntityGetScaleV(source));
    u32 expected = cut->numStumpParts + TREE_CUT_PIECES * cut->numPieceParts + cut->numUpperParts;
    if (sparse.count != expected)
    {
        AX_WARN("cut tree spawn failed, %u parts of %u", sparse.count, expected);
        if (sparse.count) RemoveRange(sparse);
        return false;
    }

    *slot = (CutTree){
        .instance   = *instance,
        .cut        = *cut,
        .sparse     = sparse,
        .piecesLeft = (1u << TREE_CUT_PIECES) - 1u,
        .serial     = ++gCutSerial,
        .active     = true
    };
    f32 scale = VecGetY(EntityGetScaleV(source));
    SetCutCollider(slot, cut->bandHigh * scale + CUT_COLLIDER_ABOVE);
    return true;
}

void Debris_CutHit(u32 key, float3 hitPoint, u32 count)
{
    CutTree* tree = FindCutTree(key);
    if (!tree) return;

    // the side of the trunk the axe hit, in the tree's own space
    const Entity* source = &tree->instance.entity;
    f32 scale = Maxf32(VecGetY(EntityGetScaleV(source)), 1.0e-4f);
    float3 local = F3MulF(QMulVec3(F3Sub(hitPoint, EntityGetPos(source)), QInverse(EntityGetRotation(source))), 1.0f / scale);
    f32 angle = ATan2(local.z - tree->cut.axis.z, local.x - tree->cut.axis.x);
    f32 step = 2.0f * MATH_PI / (f32)TREE_CUT_PIECES;

    for (u32 n = 0; n < count && tree->piecesLeft; n++)
    {
        u32 best = 0u;
        f32 bestDistance = 1.0e30f;
        for (u32 k = 0; k < TREE_CUT_PIECES; k++)
        {
            if (!(tree->piecesLeft & (1u << k))) continue;
            f32 d = Absf32(angle - (-MATH_PI + ((f32)k + 0.5f) * step));
            d = Minf32(d, 2.0f * MATH_PI - d);
            if (d < bestDistance) { bestDistance = d; best = k; }
        }
        HidePiece(tree, best);
    }
}

bool Debris_FellCut(u32 key, float3 awayDir, DebrisLandFn onLand)
{
    CutTree* tree = FindCutTree(key);
    if (!tree) return false;
    for (u32 k = 0; k < TREE_CUT_PIECES; k++)
        if (tree->piecesLeft & (1u << k)) HidePiece(tree, k);

    const Entity* source = &tree->instance.entity;
    v128f rest = EntityGetRotation(source);
    f32 scale = VecGetY(EntityGetScaleV(source));
    const FoliageTreeCut* cut = &tree->cut;
    SetCutCollider(tree, cut->bandLow * scale); // only the stump is left standing

    // the stump and the hidden pieces stay
    u32 standing = cut->numStumpParts + TREE_CUT_PIECES * cut->numPieceParts;
    TreeStump* stump = NULL;
    for (u32 i = 0; i < DEBRIS_MAX_STUMPS && !stump; i++)
        if (!gStumps[i].active) stump = &gStumps[i];
    if (!stump)
    {
        stump = &gStumps[gNextStump++ % DEBRIS_MAX_STUMPS];
        RemoveRange(stump->sparse);
    }
    *stump = (TreeStump){ .sparse = { tree->sparse.start, standing }, .active = true };

    // the rest of the tree tips over the upper edge of the band
    FallingTree* fall = AcquireFall();
    float3 pivotOffset = F3MulF(cut->pivot, scale);
    *fall = (FallingTree){
        .rest        = rest,
        .base        = F3Add(EntityGetPos(source), QMulVec3(pivotOffset, rest)),
        .dir         = awayDir,
        .sparse      = { tree->sparse.start + standing, cut->numUpperParts },
        .onLand      = onLand,
        .height      = Maxf32(cut->upperHeight * scale, 1.0f),
        .angle       = FALL_START_ANGLE,
        .speed       = FALL_START_SPEED,
        .delay       = DEBRIS_FELL_DELAY,
        .pivotOffset = pivotOffset,
        .logBundle   = cut->logBundle,
        .trunkLength = cut->trunkLength * scale,
        .radius      = cut->radius * scale,
        .topRadius   = cut->topRadius * scale,
        .active      = true
    };
    tree->active = false;
    return true;
}

static float3 FallPoint(const FallingTree* fall, f32 t)
{
    float3 axis = F3MulF(fall->dir, Sin(fall->angle));
    axis.y += Cos(fall->angle);
    return F3Add(fall->base, F3MulF(axis, fall->height * t));
}

static void RemoveLog(DebrisLog* log)
{
    if (B3_IS_NON_NULL(log->body)) b3DestroyBody(log->body);
    log->body = b3_nullBodyId;
    RemoveRange(log->sparse);
    log->active = false;
}

// a rigid log lying where the trunk is. length and radius scale the unit cylinder mesh. when every slot is taken the
// oldest log of the same mesh is moved here, so the render set is not compacted
static void SpawnLog(u32 bundleIdx, float3 center, float3 axis, f32 length, f32 radius)
{
    Scene* scene = Foliage_GetScene();
    RenderSet* set = &scene->surfaceSet;
    float3 rotationAxis = F3Cross(F3Up(), axis);
    v128f rotation = QNormEst(QFromAxisAngle(F3NormSafe(rotationAxis), ACos(Clampf32(axis.y, -1.0f, 1.0f))));
    v128f position = VecSetR(center.x, center.y, center.z, 0.0f);
    v128f scale = VecSetR(radius, length, radius, 0.0f);

    DebrisLog* log = NULL;
    DebrisLog* oldest = NULL;
    DebrisLog* oldestSame = NULL;
    for (u32 i = 0; i < DEBRIS_MAX_LOGS && !log; i++)
    {
        DebrisLog* l = &gLogs[i];
        if (!l->active) { log = l; break; }
        if (!oldest || l->age > oldest->age) oldest = l;
        if (l->bundle == bundleIdx && (!oldestSame || l->age > oldestSame->age)) oldestSame = l;
    }

    Range sparse;
    if (!log && oldestSame)
    {
        log = oldestSame;
        if (B3_IS_NON_NULL(log->body)) b3DestroyBody(log->body);
        sparse = log->sparse;
        for (u32 p = 0; p < sparse.count; p++)
        {
            Entity* entity = SparseEntity(set, sparse.start + p);
            EntitySetPositionV(entity, position);
            EntitySetRotation(entity, rotation);
            EntitySetScaleV(entity, scale);
        }
        scene->renderDataDirty = 1;
    }
    else
    {
        if (!log) { log = oldest; RemoveLog(log); } // no log of this mesh to reuse
        sparse = SpawnRange(bundleIdx, position, rotation, scale);
        if (sparse.count == 0u) { AX_WARN("log spawn failed"); log->active = false; return; }
    }
    const Entity* entity = SparseEntity(set, sparse.start);

    b3BodyDef bd = b3DefaultBodyDef();
    bd.type      = b3_dynamicBody;
    bd.position  = Float3ToB3Vec3(center);
    bd.rotation  = EntityGetB3Quat(entity);
    bd.userData  = NULL; // debris, told apart by PhysBit_Debris
    bd.linearDamping  = LOG_LINEAR_DAMPING;
    bd.angularDamping = LOG_ANGULAR_DAMPING;
    b3BodyId body = b3CreateBody(Physics_GetWorld(), &bd);

    b3ShapeDef sd          = b3DefaultShapeDef();
    sd.density             = LOG_DENSITY;
    sd.baseMaterial.friction          = LOG_FRICTION;
    sd.baseMaterial.restitution       = LOG_RESTITUTION;
    sd.baseMaterial.rollingResistance = LOG_ROLLING;
    sd.filter.categoryBits = PhysBit_Debris;
    sd.filter.maskBits     = PhysBit_Surface | PhysBit_Terrain | PhysBit_Foliage | PhysBit_Debris | PhysBit_Player;
    f32 half = Maxf32(length * 0.5f - radius, 0.01f);
    b3Capsule capsule = { .center1 = { 0.0f, -half, 0.0f }, .center2 = { 0.0f, half, 0.0f }, .radius = radius };
    if (B3_IS_NULL(b3CreateCapsuleShape(body, &sd, &capsule)))
    {
        AX_WARN("log shape failed");
        b3DestroyBody(body);
        RemoveRange(sparse);
        log->active = false;
        return;
    }
    *log = (DebrisLog){ .body = body, .sparse = sparse, .bundle = bundleIdx, .active = true };
}

// the lying trunk becomes logs along its axis, inside the trunk mesh until that dissolves
static void SpawnLogs(const FallingTree* fall)
{
    if (fall->logBundle == INVALID_BUNDLE) return;
    f32 usable = Minf32(fall->trunkLength, LOG_MAX_TRUNK);
    u32 count = Clampu32((u32)(usable / LOG_LENGTH + 0.5f), 1u, DEBRIS_LOGS_PER_TREE);
    f32 length = usable / (f32)count;
    float3 axis = F3NormSafe(F3Sub(FallPoint(fall, 1.0f), fall->base));

    for (u32 i = 0; i < count; i++)
    {
        f32 along = ((f32)i + 0.5f) * length;
        f32 radius = Lerpf32(fall->radius, fall->topRadius, along / Maxf32(fall->trunkLength, 0.01f));
        float3 center = F3Add(fall->base, F3MulF(axis, along));
        SpawnLog(fall->logBundle, center, axis, length * LOG_GAP, Maxf32(radius * LOG_FIT, LOG_MIN_RADIUS));
    }
}

static void UpdateLogs(f32 dt)
{
    Scene* scene = Foliage_GetScene();
    RenderSet* set = &scene->surfaceSet;
    for (u32 i = 0; i < DEBRIS_MAX_LOGS; i++)
    {
        DebrisLog* log = &gLogs[i];
        if (!log->active) continue;
        log->age += dt;
        log->cooldown -= dt;

        float3 position = B3VecToFloat3(b3Body_GetPosition(log->body));
        v128f rotation = B3ToQuat(b3Body_GetRotation(log->body));
        for (u32 p = 0; p < log->sparse.count; p++)
        {
            Entity* entity = SparseEntity(set, log->sparse.start + p);
            EntitySetPositionV(entity, VecSetR(position.x, position.y, position.z, 0.0f));
            EntitySetRotation(entity, rotation);
        }
        scene->renderDataDirty = 1;

        float3 velocity = B3VecToFloat3(b3Body_GetLinearVelocity(log->body));
        float3 change = F3Sub(velocity, log->velocity);
        if (log->cooldown <= 0.0f && F3Len(change) > LOG_HIT_SPEED)
        {
            AudioPlay3D(AudioEvent("log_hit"), position);
            log->cooldown = LOG_HIT_COOLDOWN;
        }
        log->velocity = velocity;
    }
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

        f32 step = Minf32(dt, 1.0f / 30.0f);
        fall->time += step;
        f32 wobble = 0.0f;
        if (fall->delay > 0.0f)
        {
            // a cut tree shakes on its stump before it gives way
            fall->delay -= step;
            wobble = FALL_WOBBLE * Sin(fall->time * 55.0f);
        }
        else SimulateFall(fall, step);
        if (!fall->onLand) fall->age += dt;
        if (fall->age >= FALL_REST_TIME + FALL_FADE_TIME)
        {
            RemoveFall(fall);
            continue;
        }

        f32 fade = Saturatef32((fall->age - FALL_REST_TIME) / FALL_FADE_TIME);
        u32 level = fade > 0.0f ? Minu32(1u + (u32)(fade * ENTITY_FADE_MAX), ENTITY_FADE_MAX) : 0u;
        float3 axis = F3NormSafe(F3Cross(F3Up(), fall->dir));
        v128f rotation = QNormEst(QMul(fall->rest, QFromAxisAngle(axis, fall->angle + wobble)));

        // the parts keep the origin of the standing tree, it swings around the pivot
        float3 origin = F3Sub(fall->base, QMulVec3(fall->pivotOffset, rotation));
        v128f position = VecSetR(origin.x, origin.y, origin.z, 0.0f);
        for (u32 i = 0; i < fall->sparse.count; i++)
        {
            Entity* entity = &set->entities[set->sparseData[fall->sparse.start + i].id];
            EntitySetPositionV(entity, position);
            EntitySetRotation(entity, rotation);
            EntitySetFade(entity, level);
        }
        scene->renderDataDirty = 1;
    }
}

void Debris_Update(f32 dt)
{
    UpdateFalls(dt);
    UpdateLogs(dt);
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

typedef struct PusherCandidate_
{
    v128f position; // xyz and radius
    f32   distance; // squared, to the viewer
} PusherCandidate;

static void AddPusher(PusherCandidate* list, u32* count, float3 p, f32 radius, float3 from)
{
    if (*count >= DEBRIS_MAX_PUSHER_CANDIDATES) return;
    float3 d = F3Sub(p, from);
    list[(*count)++] = (PusherCandidate){ VecSetR(p.x, p.y, p.z, radius), F3Dot(d, d) };
}

u32 Debris_GetPushers(v128f* out, u32 capacity, f32 radius, float3 from)
{
    PusherCandidate list[DEBRIS_MAX_PUSHER_CANDIDATES];
    u32 total = 0u;
    for (u32 b = 0; b < DEBRIS_MAX_BURSTS; b++)
    {
        const DebrisBurst* burst = &gBursts[b];
        if (!burst->active) continue;
        for (u32 i = 0; i < DEBRIS_MAX_PIECES; i++)
        {
            if (B3_IS_NULL(burst->bodies[i]) || !b3Body_IsValid(burst->bodies[i])) continue;
            AddPusher(list, &total, B3VecToFloat3(b3Body_GetPosition(burst->bodies[i])), radius, from);
        }
    }
    for (u32 i = 0; i < DEBRIS_MAX_LOGS; i++)
    {
        if (!gLogs[i].active || B3_IS_NULL(gLogs[i].body) || !b3Body_IsValid(gLogs[i].body)) continue;
        AddPusher(list, &total, B3VecToFloat3(b3Body_GetPosition(gLogs[i].body)), LOG_PUSH_RADIUS, from);
    }

    // the closest ones win the limited slots, selection sort is fine for a handful of picks
    u32 count = Minu32(capacity, total);
    for (u32 pick = 0; pick < count; pick++)
    {
        u32 best = pick;
        for (u32 i = pick + 1u; i < total; i++)
            if (list[i].distance < list[best].distance) best = i;
        PusherCandidate chosen = list[best];
        list[best] = list[pick];
        out[pick] = chosen.position;
    }
    return count;
}

void Debris_Reset(void)
{
    for (u32 i = 0; i < DEBRIS_MAX_BURSTS; i++)
        if (gBursts[i].active) DestroyBodies(&gBursts[i]);
    MemSet(gFalls, 0, sizeof(gFalls));

    // the entities are cleared by the caller, the log bodies belong to us
    for (u32 i = 0; i < DEBRIS_MAX_LOGS; i++)
        if (gLogs[i].active && B3_IS_NON_NULL(gLogs[i].body)) b3DestroyBody(gLogs[i].body);
    MemSet(gLogs, 0, sizeof(gLogs));
    MemSet(gCutTrees, 0, sizeof(gCutTrees));
    MemSet(gStumps, 0, sizeof(gStumps));
    gNextStump = 0u;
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
