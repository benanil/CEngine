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

#define FALL_REST_TIME       0.8f  // a tree that leaves no logs lies this long before dissolving
#define FALL_FADE_TIME       0.6f
#define FALL_GRAVITY         9.81f
#define FALL_WOBBLE          0.012f // radians, the tree shaking while it still stands on the cut
#define FALL_START_ANGLE     0.03f  // radians of hinge the trunk starts with
#define FALL_START_SPEED     0.12f  // radians per second
#define FALL_RELEASE_ANGLE   0.55f  // the hinge holds the base this far, then the trunk lets go of the stump
#define FALL_KICK_BACK       1.2f   // m/s the base kicks back when it lets go
#define FALL_TWIST           0.5f   // rad/s of random yaw when it lets go
#define FALL_TRUNK_DENSITY   500.0f
#define FALL_CROWN_DENSITY   40.0f  // leaves are light, the trunk carries the weight
#define FALL_CROWN_HEIGHT    0.65f  // of the tree height, where the crown ball sits
#define FALL_CROWN_RADIUS    0.17f  // of the tree height
#define FALL_FRICTION        0.9f
#define FALL_RESTITUTION     0.05f
#define FALL_LAND_SPEED      3.0f   // m/s velocity change that counts as landing
#define FALL_LAND_TILT       1.0f   // radians the trunk has to be tilted for a landing, not the kick off the stump
#define FALL_SLEEP_SPEED     0.08f  // m/s, slower than this for FALL_SLEEP_TIME means lying
#define FALL_SLEEP_TIME      1.0f
#define FALL_PUSH_RADIUS     2.0f   // grass bends this far around a lying trunk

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
#define DEBRIS_MAX_PUSHER_CANDIDATES (DEBRIS_MAX_BURSTS * DEBRIS_MAX_PIECES + DEBRIS_MAX_LOGS + DEBRIS_MAX_FALLS)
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

typedef enum FallState_
{
    FallState_Standing, // shakes on the stump, no body yet
    FallState_Hinged,   // kinematic body turning around the pivot like a hinge
    FallState_Free,     // dynamic body, the base has let go of the stump
    FallState_Lying     // dynamic body that has come to rest
} FallState;

// the rest of a cut tree after the band gave way, a rigid body (capsule trunk and a ball for the crown) that is first
// held on a hinge and then released. a tree without logs (no cut meshes) dissolves after it lies still
typedef struct FallingTree_
{
    b3BodyId     body;
    v128f        rest;       // rotation while standing
    float3       base;       // the pivot in the world
    float3       dir;        // horizontal fall direction
    float3       hingeAxis;  // horizontal, turns the tree towards dir
    float3       pivotOffset; // from the entity origin to the pivot, scaled but not rotated
    float3       comLocal;   // center of mass of the body, relative to the pivot
    float3       velocity;   // last frame, a sudden change is an impact
    Range        sparse;
    DebrisLandFn onLand;     // NULL once landed
    u32          key;        // of the tree, 0 for none
    u32          logBundle;  // INVALID_BUNDLE: no logs, the tree dissolves
    f32          height;     // pivot to the top
    f32          trunkLength, radius, topRadius;
    f32          hingeAngle, hingeSpeed;
    f32          delay;      // seconds left before it tips
    f32          time;
    f32          stillTime;  // seconds the body has hardly moved
    f32          age;        // seconds of a dissolving tree since it lies
    FallState    state;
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

static FallingTree* AcquireFall(void);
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

// capsule along the trunk of a cut tree on its first part, from the ground to top (meters above the base, the round
// end included)
static void SetCutCollider(const CutTree* tree, f32 top)
{
    Scene* scene = Foliage_GetScene();
    Entity* root = SparseEntity(&scene->surfaceSet, tree->sparse.start);
    Physics_DestroyEntityBody(scene, root);
    EntityAddFlags(root, EntityFlags_ColliderEnabled);
    f32 scale = VecGetY(EntityGetScaleV(&tree->instance.entity));
    b3Capsule capsule = {
        .center1 = { tree->cut.axis.x * scale, 0.0f, tree->cut.axis.z * scale },
        .center2 = { tree->cut.axis.x * scale, Maxf32(top - tree->cut.radius * scale, 0.0f), tree->cut.axis.z * scale },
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
    float3 hinge = F3NormSafe(F3Cross(F3Up(), awayDir));
    *fall = (FallingTree){
        .body        = b3_nullBodyId,
        .rest        = rest,
        .base        = F3Add(EntityGetPos(source), QMulVec3(pivotOffset, rest)),
        .dir         = awayDir,
        .hingeAxis   = hinge,
        .pivotOffset = pivotOffset,
        .sparse      = { tree->sparse.start + standing, cut->numUpperParts },
        .onLand      = onLand,
        .key         = key,
        .logBundle   = cut->logBundle,
        .height      = Maxf32(cut->upperHeight * scale, 1.0f),
        .trunkLength = cut->trunkLength * scale,
        .radius      = cut->radius * scale,
        .topRadius   = cut->topRadius * scale,
        .hingeAngle  = FALL_START_ANGLE,
        .hingeSpeed  = FALL_START_SPEED,
        .delay       = DEBRIS_FELL_DELAY,
        .state       = FallState_Standing,
        .active      = true
    };
    tree->active = false;
    return true;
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
static void SpawnLog(u32 bundleIdx, float3 center, float3 axis, f32 length, f32 radius, float3 velocity)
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
    bd.linearVelocity = Float3ToB3Vec3(velocity);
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

// the quaternion and the world position of the origin of the tree parts for a body pose
static void TreePose(const FallingTree* fall, float3 pivot, v128f rotation, v128f* outPosition)
{
    float3 origin = F3Sub(pivot, QMulVec3(fall->pivotOffset, rotation));
    *outPosition = VecSetR(origin.x, origin.y, origin.z, 0.0f);
}

static void ApplyTreePose(const FallingTree* fall, v128f rotation, f32 fade)
{
    Scene* scene = Foliage_GetScene();
    RenderSet* set = &scene->surfaceSet;
    v128f position;
    float3 pivot = fall->state >= FallState_Hinged ? B3VecToFloat3(b3Body_GetPosition(fall->body)) : fall->base;
    TreePose(fall, pivot, rotation, &position);
    u32 level = fade > 0.0f ? Minu32(1u + (u32)(fade * ENTITY_FADE_MAX), ENTITY_FADE_MAX) : 0u;
    for (u32 i = 0; i < fall->sparse.count; i++)
    {
        Entity* entity = SparseEntity(set, fall->sparse.start + i);
        EntitySetPositionV(entity, position);
        EntitySetRotation(entity, rotation);
        EntitySetFade(entity, level);
    }
    scene->renderDataDirty = 1;
}

static float3 FallAxis(const FallingTree* fall)
{
    v128f rotation = B3ToQuat(b3Body_GetRotation(fall->body));
    return QMulVec3(F3Up(), rotation);
}

// the lying trunk becomes logs along its axis, thrown a little so they drop out of it
static void SpawnLogs(const FallingTree* fall)
{
    if (fall->logBundle == INVALID_BUNDLE) return;
    f32 usable = Minf32(fall->trunkLength, LOG_MAX_TRUNK);
    u32 count = Clampu32((u32)(usable / LOG_LENGTH + 0.5f), 1u, DEBRIS_LOGS_PER_TREE);
    f32 length = usable / (f32)count;
    float3 axis = FallAxis(fall);
    float3 base = B3VecToFloat3(b3Body_GetPosition(fall->body));
    float3 side = F3NormSafe(F3Cross(axis, F3Up()));

    for (u32 i = 0; i < count; i++)
    {
        f32 along = ((f32)i + 0.5f) * length;
        f32 radius = Lerpf32(fall->radius, fall->topRadius, along / Maxf32(fall->trunkLength, 0.01f));
        float3 center = F3Add(base, F3MulF(axis, along));
        // every log goes its own way, outwards from the middle of the trunk
        float3 velocity = F3MulF(F3Add(side, F3MulF(F3Up(), 0.8f)), (f32)i - (f32)(count - 1u) * 0.5f);
        SpawnLog(fall->logBundle, center, axis, length * LOG_GAP, Maxf32(radius * LOG_FIT, LOG_MIN_RADIUS), velocity);
    }
}

// takes the tree out of the scene and the physics world, trunks that lie turn into logs
static void RemoveFall(FallingTree* fall, bool makeLogs)
{
    Scene* scene = Foliage_GetScene();
    if (makeLogs && fall->state >= FallState_Free) SpawnLogs(fall);
    if (B3_IS_NON_NULL(fall->body)) b3DestroyBody(fall->body);
    fall->body = b3_nullBodyId;
    RenderSet_RemoveEntityRangeStaged(&scene->surfaceSet, fall->sparse);
    RenderSet_CompactEntities(&scene->surfaceSet);
    scene->renderDataDirty = 1;
    fall->active = false;
}

// free slot, otherwise the oldest tree gives way: a lying one turns into logs
static FallingTree* AcquireFall(void)
{
    FallingTree* oldest = &gFalls[0];
    for (u32 i = 0; i < DEBRIS_MAX_FALLS; i++)
    {
        if (!gFalls[i].active) return &gFalls[i];
        if (gFalls[i].state > oldest->state || (gFalls[i].state == oldest->state && gFalls[i].time > oldest->time))
            oldest = &gFalls[i];
    }
    RemoveFall(oldest, true);
    return oldest;
}

// the body of a falling tree: a trunk capsule and a ball for the crown, kinematic until the hinge lets go
static bool CreateFallBody(FallingTree* fall)
{
    b3BodyDef bd = b3DefaultBodyDef();
    bd.type     = b3_kinematicBody;
    bd.position = Float3ToB3Vec3(fall->base);
    bd.rotation = ToB3Quat(fall->rest);
    bd.userData = NULL; // debris, told apart by PhysBit_Debris
    bd.angularDamping = 0.15f;
    fall->body = b3CreateBody(Physics_GetWorld(), &bd);

    b3ShapeDef sd          = b3DefaultShapeDef();
    sd.density             = FALL_TRUNK_DENSITY;
    sd.baseMaterial.friction    = FALL_FRICTION;
    sd.baseMaterial.restitution = FALL_RESTITUTION;
    sd.filter.categoryBits = PhysBit_Debris;
    sd.filter.maskBits     = PhysBit_Surface | PhysBit_Terrain | PhysBit_Foliage | PhysBit_Debris | PhysBit_Player;

    // the round end of the capsule starts at the pivot, so it doesn't sink into the stump
    f32 radius = Maxf32(Lerpf32(fall->radius, fall->topRadius, 0.35f) * 0.85f, 0.05f);
    f32 bottom = Minf32(radius, fall->trunkLength * 0.5f);
    b3Capsule trunk = { .center1 = { 0.0f, bottom, 0.0f }, .center2 = { 0.0f, Maxf32(fall->trunkLength - radius, bottom), 0.0f },
                        .radius = radius };
    b3ShapeId shape = b3CreateCapsuleShape(fall->body, &sd, &trunk);

    sd.density = FALL_CROWN_DENSITY;
    b3Sphere crown = { .center = { 0.0f, fall->height * FALL_CROWN_HEIGHT, 0.0f }, .radius = fall->height * FALL_CROWN_RADIUS };
    b3CreateSphereShape(fall->body, &sd, &crown);

    if (B3_IS_NULL(shape))
    {
        AX_WARN("falling tree shape failed");
        b3DestroyBody(fall->body);
        fall->body = b3_nullBodyId;
        return false;
    }
    fall->comLocal = B3VecToFloat3(b3Body_GetMassData(fall->body).center);
    return true;
}

// the hinge lets go: the body keeps its swing and gets a kick back off the stump and a bit of twist
static void ReleaseFall(FallingTree* fall)
{
    v128f rotation = B3ToQuat(b3Body_GetRotation(fall->body));
    float3 center = QMulVec3(fall->comLocal, rotation);
    float3 spin = F3MulF(fall->hingeAxis, fall->hingeSpeed);
    float3 velocity = F3Add(F3Cross(spin, center), F3MulF(fall->dir, -FALL_KICK_BACK));
    gSeed = WangHash(gSeed + 0x9E3779B9u);
    spin.y += RepeatMinMaxF32(gSeed, -FALL_TWIST, FALL_TWIST);

    b3Body_SetType(fall->body, b3_dynamicBody);
    b3Body_SetLinearVelocity(fall->body, Float3ToB3Vec3(velocity));
    b3Body_SetAngularVelocity(fall->body, Float3ToB3Vec3(spin));
    b3Body_SetAwake(fall->body, true);
    fall->velocity = velocity;
    fall->state = FallState_Free;
}

// the hinge phase turns the kinematic body around the pivot like a rod, the same swing as a tree on its stump
static void UpdateHinge(FallingTree* fall, f32 dt)
{
    f32 reach = Maxf32(F3Len(fall->comLocal) * 2.0f, 1.0f);
    fall->hingeSpeed += 1.5f * FALL_GRAVITY / reach * Sin(fall->hingeAngle) * dt;
    fall->hingeAngle += fall->hingeSpeed * dt;
    v128f rotation = QNormEst(QMul(fall->rest, QFromAxisAngle(fall->hingeAxis, fall->hingeAngle)));
    b3Body_SetTransform(fall->body, Float3ToB3Vec3(fall->base), ToB3Quat(rotation));
    if (fall->hingeAngle >= FALL_RELEASE_ANGLE) ReleaseFall(fall);
}

static void UpdateFalls(f32 dt)
{
    for (u32 f = 0; f < DEBRIS_MAX_FALLS; f++)
    {
        FallingTree* fall = &gFalls[f];
        if (!fall->active) continue;

        f32 step = Minf32(dt, 1.0f / 30.0f);
        fall->time += step;

        if (fall->state == FallState_Standing)
        {
            // a cut tree shakes on its stump before it gives way
            fall->delay -= step;
            v128f rotation = QNormEst(QMul(fall->rest, QFromAxisAngle(fall->hingeAxis, FALL_WOBBLE * Sin(fall->time * 55.0f))));
            ApplyTreePose(fall, rotation, 0.0f);
            if (fall->delay <= 0.0f && CreateFallBody(fall)) fall->state = FallState_Hinged;
            else if (fall->delay <= 0.0f) RemoveFall(fall, false);
            continue;
        }

        if (fall->state == FallState_Hinged) UpdateHinge(fall, step);
        if (fall->state == FallState_Hinged) { ApplyTreePose(fall, B3ToQuat(b3Body_GetRotation(fall->body)), 0.0f); continue; }

        // dynamic body: the landing thud, resting and the pose
        float3 velocity = B3VecToFloat3(b3Body_GetLinearVelocity(fall->body));
        if (fall->onLand && F3Len(F3Sub(velocity, fall->velocity)) > FALL_LAND_SPEED && FallAxis(fall).y < Cos(FALL_LAND_TILT))
        {
            fall->onLand(B3VecToFloat3(b3Body_GetPosition(fall->body)),
                         F3Add(B3VecToFloat3(b3Body_GetPosition(fall->body)), F3MulF(FallAxis(fall), fall->height)));
            fall->onLand = NULL;
        }
        fall->velocity = velocity;

        bool awake = b3Body_IsAwake(fall->body);
        fall->stillTime = (awake && F3Len(velocity) > FALL_SLEEP_SPEED) ? 0.0f : fall->stillTime + step;
        if (fall->stillTime > FALL_SLEEP_TIME) fall->state = FallState_Lying;
        else fall->state = FallState_Free;

        // trees without logs dissolve once they lie
        f32 fade = 0.0f;
        if (fall->logBundle == INVALID_BUNDLE && fall->state == FallState_Lying)
        {
            fall->age += dt;
            if (fall->age >= FALL_REST_TIME + FALL_FADE_TIME) { RemoveFall(fall, false); continue; }
            fade = Saturatef32((fall->age - FALL_REST_TIME) / FALL_FADE_TIME);
        }
        if (awake || fade > 0.0f) ApplyTreePose(fall, B3ToQuat(b3Body_GetRotation(fall->body)), fade);
    }
}

void Debris_Fell(u32 bundleIdx, const Entity* source, float3 dir, DebrisLandFn onLand)
{
    Scene* scene = Foliage_GetScene();
    f32 height = Debris_ObjectHeight(source);
    SpawnResult spawned = Scene_Spawn(scene, bundleIdx, source->position, EntityGetRotation(source),
                                      EntityGetScaleV(source), EntityFlags_Transient);
    if (!spawned.sparse) {
        AX_WARN("falling tree spawn failed");
        return;
    }

    // no cut meshes: the whole tree is a rigid body with a guessed trunk and dissolves when it lies
    FallingTree* fall = AcquireFall();
    *fall = (FallingTree){
        .body        = b3_nullBodyId,
        .rest        = EntityGetRotation(source),
        .base        = EntityGetPos(source),
        .dir         = dir,
        .hingeAxis   = F3NormSafe(F3Cross(F3Up(), dir)),
        .sparse      = { SparseIDFromSparseData(&scene->surfaceSet, spawned.sparse), spawned.numEntityAdded },
        .onLand      = onLand,
        .logBundle   = INVALID_BUNDLE,
        .height      = height,
        .trunkLength = height * 0.85f,
        .radius      = height * 0.03f,
        .topRadius   = height * 0.01f,
        .hingeAngle  = FALL_START_ANGLE,
        .hingeSpeed  = FALL_START_SPEED,
        .delay       = 0.0f,
        .state       = FallState_Standing,
        .active      = true
    };
}

static FallingTree* FindLyingTree(u32 key)
{
    for (u32 i = 0; i < DEBRIS_MAX_FALLS; i++)
        if (gFalls[i].active && gFalls[i].key == key && gFalls[i].logBundle != INVALID_BUNDLE && gFalls[i].state == FallState_Lying)
            return &gFalls[i];
    return NULL;
}

bool Debris_FindFallen(float3 from, float3 to, f32 radius, u32* outKey)
{
    for (u32 i = 0; i < DEBRIS_MAX_FALLS; i++)
    {
        const FallingTree* fall = &gFalls[i];
        if (!fall->active || fall->logBundle == INVALID_BUNDLE || fall->state != FallState_Lying) continue;

        float3 base = B3VecToFloat3(b3Body_GetPosition(fall->body));
        float3 axis = FallAxis(fall);
        f32 reach = radius + Maxf32(fall->radius, fall->topRadius);
        // samples along the sweep of the tool against the trunk segment
        for (u32 s = 0; s <= 4u; s++)
        {
            float3 p = F3Lerp(from, to, (f32)s * 0.25f);
            f32 along = Clampf32(F3Dot(F3Sub(p, base), axis), 0.0f, fall->trunkLength);
            float3 d = F3Sub(p, F3Add(base, F3MulF(axis, along)));
            if (F3Dot(d, d) > reach * reach) continue;
            *outKey = fall->key;
            return true;
        }
    }
    return false;
}

bool Debris_SplitFallen(u32 key, float3* outCenter)
{
    FallingTree* fall = FindLyingTree(key);
    if (!fall) return false;
    *outCenter = F3Add(B3VecToFloat3(b3Body_GetPosition(fall->body)), F3MulF(FallAxis(fall), fall->trunkLength * 0.5f));
    RemoveFall(fall, true);
    return true;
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
    for (u32 i = 0; i < DEBRIS_MAX_FALLS; i++)
    {
        const FallingTree* fall = &gFalls[i];
        if (!fall->active || fall->state < FallState_Free || B3_IS_NULL(fall->body)) continue;
        float3 middle = F3Add(B3VecToFloat3(b3Body_GetPosition(fall->body)), F3MulF(FallAxis(fall), fall->trunkLength * 0.5f));
        AddPusher(list, &total, middle, FALL_PUSH_RADIUS, from);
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
    for (u32 i = 0; i < DEBRIS_MAX_FALLS; i++)
        if (gFalls[i].active && B3_IS_NON_NULL(gFalls[i].body)) b3DestroyBody(gFalls[i].body);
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
