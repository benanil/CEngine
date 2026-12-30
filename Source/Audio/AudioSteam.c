// Steam Audio simulation: acoustic scene mirrored from the static physics geometry, occlusion/transmission
// and real time reflections.
//
// steam audio traces through our callbacks (IPL_SCENETYPE_CUSTOM) instead of embree: a box3d dynamic tree over
// one instance per physics body and box3d's ray tests for the shapes (front faces only). the tree and the shape
// copies belong to audio, the physics world is never queried, so rays never wait for the physics step.
//
// threads, nobody waits on the slow steam work:
//   physics (any thread)  OnPhysicsGeometry queues body ops under geoLock. no steam calls, microseconds per event
//   acoustic thread       owns the tree: applies the body ops in time sliced batches under editLock, runs
//                         reflections (steam's workers only read the tree)
//   game thread           occlusion (iplSimulatorRunDirect) under a try lock of editLock: while the acoustic
//                         thread edits the tree the previous occlusion values are kept for that frame
#include "AudioInternal.h"

#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>
#include <box3d/collision.h>

#include "Include/Platform.h"
#include "Include/Memory.h"
#include "Include/Physics.h"
#include "Include/DataStructures/HashMap.h"
#include "Include/Scene.h"
#include "Include/RenderLimits.h"

#define GEO_MAX_MESHES     4096             // unique meshes and hulls
#define GEO_MAX_INSTANCES  MAX_GROUP
#define GEO_MAX_OPS        (GEO_MAX_INSTANCES + 4096) // ops coalesce per body, see PushOp
#define GEO_COMMIT_DELAY_MS 100u            // min time between taking two op batches with adds/removes
#define GEO_MOVE_DELAY_MS  250u             // same for batches that only move bodies, stale by 250 ms is inaudible
#define GEO_MOVE_EPSILON   0.15f            // meters, smaller moves keep the shape already in the tree
#define GEO_SIZE_EPSILON   0.07f            // relative scale or size change
#define GEO_ROTATION_DOT   0.99939f         // quaternion dot, ~4 degrees
#define GEO_SLICE_MS       6.0f             // editLock hold per batch slice, the game thread skips occlusion meanwhile
#define GEO_POLL_MS        10               // acoustic thread wakeup without a reflection request
#define GEO_RAY_MAX        10000.0f         // meters
#define GEO_RAY_BATCH      64
#define STEAM_OCCLUSION_SAMPLES 16
#define STEAM_DIRECT_INTERVAL   (1.0f / 30.0f) // seconds between occlusion runs
#define STEAM_OCCLUSION_RADIUS  0.6f

enum GeoOpType_ { GeoOp_Add, GeoOp_Remove, GeoOp_Clear };
enum GeoShapeType_ { GeoShape_Mesh, GeoShape_Hull, GeoShape_Box, GeoShape_Sphere, GeoShape_Capsule };

// physics' b3MeshData shared as is (immutable, ours to destroy once released), or our copy of a b3HullData
typedef struct GeoMesh_
{
    u64   key;                  // meshMap key while live
    void* data;
    u32   refs;                 // body ops and instances using it
    u32   triangleCount;
    bool  used;
    bool  live;                 // in meshMap: physics mesh not released yet, or a hull
    bool  released;             // physics handed the mesh over, destroyed with its last instance
    bool  transient;            // hull, released with its last instance
} GeoMesh;

typedef struct GeoShape_
{
    b3Vec3 position;            // body
    b3Quat rotation;
    b3Vec3 a, b;                // body local. mesh: a scale. box: a center, b half extents. sphere: a center. capsule: a, b ends
    f32    radius;
    u32    type;
    u32    mesh;                // UINT32_MAX for box, sphere and capsule
    u32    category;
} GeoShape;

typedef struct GeoInstance_
{
    u64      body;
    GeoShape shape;
    float3   worldMin, worldMax;
    s32      proxy;             // tree leaf
} GeoInstance;

typedef struct GeoOp_
{
    u32      type;
    u64      body;
    GeoShape shape;
    float3   worldMin, worldMax;
} GeoOp;

typedef struct GeoRay_
{
    f32    fraction;            // closest hit so far, of the ray translation
    b3Vec3 normal;              // world, faces the ray origin
    u32    category;
    bool   hit;
    bool   any;                 // stop at the first hit
} GeoRay;

static struct
{
    IPLContext      context;
    IPLScene        scene;                // custom: only holds the ray callbacks
    IPLSimulator    simulator;
    IPLSource       sources[AUDIO_MAX_MIX_VOICES];          // direct (occlusion), one per mixer slot
    IPLSource       reflSources[AUDIO_REFLECTION_SLOTS];    // reverb, assigned to the loudest slots
    s32             reflSlot[AUDIO_REFLECTION_SLOTS];       // acoustic thread: slot of each reverb source, -1 free

    // shared with the physics threads, guarded by geoLock. maps are reserved to the max counts, never grow
    SDL_Mutex*   geoLock;
    GeoMesh      meshes[GEO_MAX_MESHES];
    HashMap      meshMap;                 // b3MeshData address or hull hash -> u32 mesh index, live meshes only
    HashMap      pendingMap;              // physics body id -> u32 index of its queued op
    u32          freeMeshes[GEO_MAX_MESHES];
    u32          numFreeMeshes;
    GeoOp        ops[GEO_MAX_OPS];
    u32          numOps;
    u32          droppedOps;
    u32          numMeshes;
    u32          numTriangles;
    bool         orphans;                 // a mesh may have lost its last reference outside ReleaseMesh
    bool         structural;              // queued ops add/remove bodies (not only moves), short batch delay

    // acoustic thread. tree/instances/bodyMap change only under editLock, the game thread reads them with a try lock
    SDL_Mutex*   editLock;
    b3DynamicTree tree;                   // leaf userData = instance index
    GeoInstance  instances[GEO_MAX_INSTANCES];
    HashMap      bodyMap;                 // physics body id -> u32 instance index
    u32          freeInstances[GEO_MAX_INSTANCES];
    u32          numFreeInstances;
    u32          numInstances;
    GeoOp        work[GEO_MAX_OPS];       // batch taken from ops, applied in slices
    u32          numWork;
    u32          workCursor;
    u64          lastTake;                // ticks of the last batch taken
    bool         dirty;
    SDL_AtomicInt sceneInstances;         // applied instance count, read by the game thread
    SDL_AtomicInt queueUs;                // last batch: time from taking the ops to applying them
    SDL_AtomicInt inFlight;               // taken ops not yet applied, read by the game thread
    f32          commitMs;                // last slice
    u32          commits;
    u32          movesSkipped;            // moves below GEO_MOVE_EPSILON / GEO_SIZE_EPSILON

    // occlusion results per slot, game thread
    f32 occlusion[AUDIO_MAX_MIX_VOICES];
    f32 transmission[AUDIO_MAX_MIX_VOICES][AUDIO_NUM_BANDS];
    f32 directMs;
    u32 skippedDirect;                    // frames the tree was being edited

    // acoustic thread control
    SDL_Thread*    thread;
    SDL_Semaphore* wake;
    SDL_Mutex*     snapLock;
    SDL_AtomicInt  busy;                  // reflection request pending
    SDL_AtomicInt  quit;
    SDL_AtomicInt  runs;
    SDL_AtomicInt  reflectionUs;
    SDL_AtomicInt  irSize;                                  // samples of the last simulated impulse responses
    SDL_AtomicInt  slotRefl[AUDIO_MAX_MIX_VOICES];          // reverb source of each slot in the last run, -1 none
    AudioSteamFrame snapshot;             // guarded by snapLock
    f32  reflectionTimer;
    f32  directTimer;
    u32  directGen[AUDIO_MAX_MIX_VOICES]; // voice of each slot in the last direct run
    bool ready;
} gSteam;

static const IPLMaterial kMaterialConcrete = { { 0.05f, 0.07f, 0.08f }, 0.05f, { 0.015f, 0.002f, 0.001f } };
static const IPLMaterial kMaterialGround   = { { 0.30f, 0.45f, 0.60f }, 0.30f, { 0.020f, 0.005f, 0.002f } };
static const IPLMaterial kMaterialRock     = { { 0.13f, 0.20f, 0.24f }, 0.05f, { 0.015f, 0.002f, 0.001f } };

//------------------------------------------------------------------------
// Helpers

static IPLVector3 ToIPL(float3 v) { return (IPLVector3){ v.x, v.y, v.z }; }

static IPLCoordinateSpace3 ListenerSpace(const AudioSteamFrame* f)
{
    return (IPLCoordinateSpace3){ ToIPL(f->listenerRight), ToIPL(f->listenerUp), ToIPL(f->listenerForward), ToIPL(f->listenerPos) };
}

static IPLSimulationInputs SourceInputs(const AudioSteamSlot* slot, IPLSimulationFlags flags)
{
    IPLSimulationInputs in;
    MemsetZero(&in, sizeof(in));
    in.flags       = flags;
    in.directFlags = IPL_DIRECTSIMULATIONFLAGS_OCCLUSION | IPL_DIRECTSIMULATIONFLAGS_TRANSMISSION;
    in.source      = (IPLCoordinateSpace3){ { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, -1 }, ToIPL(slot->position) };
    in.distanceAttenuationModel.type = IPL_DISTANCEATTENUATIONTYPE_DEFAULT;
    in.airAbsorptionModel.type       = IPL_AIRABSORPTIONTYPE_DEFAULT;
    in.occlusionType       = IPL_OCCLUSIONTYPE_VOLUMETRIC;
    in.occlusionRadius     = STEAM_OCCLUSION_RADIUS;
    in.numOcclusionSamples = STEAM_OCCLUSION_SAMPLES;
    in.numTransmissionRays = 2;
    in.reverbScale[0] = in.reverbScale[1] = in.reverbScale[2] = 1.0f;
    return in;
}

static f32 ElapsedMs(u64 begin)
{
    return (f32)((f64)(SDL_GetPerformanceCounter() - begin) * 1000.0 / (f64)SDL_GetPerformanceFrequency());
}


static u32 MapFind(const HashMap* map, u64 key) // out: index, UINT32_MAX if missing
{
    const u32* index = (const u32*)HMFind(map, key);
    if (!index) return UINT32_MAX;
    return *index;
}

static const IPLMaterial* CategoryMaterial(u32 category)
{
    if (category & PhysBit_Terrain) return &kMaterialGround;
    if (category & PhysBit_Foliage) return &kMaterialRock;
    return &kMaterialConcrete;
}

//------------------------------------------------------------------------
// Meshes, physics side (geoLock held): lookup or copy

static u64 MeshKey(const void* mesh) { return (u64)(uintptr_t)mesh; } // aligned, low bit 0

// odd so it never equals a b3MeshData address
static u64 HullKey(u64 hash)
{
    u64 k = hash * 0x9E3779B97F4A7C15ull;
    k ^= k >> 29; k *= 0xBF58476D1CE4E5B9ull; k ^= k >> 32;
    return k | 1ull;
}

// out: mesh index with one reference taken, UINT32_MAX on failure. hull data is only valid during the physics
// callback and gets copied, a mesh is read in place
static u32 AcquireData(u64 key, const void* data, s32 byteCount, u32 triangleCount, bool transient)
{
    u32 index = MapFind(&gSteam.meshMap, key);
    if (index != UINT32_MAX) { gSteam.meshes[index].refs++; return index; }
    if (gSteam.numFreeMeshes == 0) { AX_WARN("audio geometry mesh limit reached"); return UINT32_MAX; }
    if (byteCount <= 0 || triangleCount == 0) { AX_WARN("audio geometry mesh has no triangles"); return UINT32_MAX; }

    index = gSteam.freeMeshes[--gSteam.numFreeMeshes];
    GeoMesh* m = &gSteam.meshes[index];
    m->data = (void*)data;
    if (transient)
    {
        m->data = AllocTLSFArray(u8, byteCount);
        MemCopy(m->data, data, (u32)byteCount);
    }
    m->key           = key;
    m->refs          = 1u;
    m->triangleCount = triangleCount;
    m->used          = true;
    m->live          = true;
    m->transient     = transient;
    gSteam.numMeshes++;
    gSteam.numTriangles += triangleCount;
    HMInsert(&gSteam.meshMap, key, &index);
    return index;
}

// an axis aligned box hull (b3MakeOffsetBoxHull), every point sits on an aabb corner
static bool IsAxisAlignedBox(const b3HullData* hull)
{
    if (hull->vertexCount != 8 || hull->faceCount != 6) return false;
    const b3Vec3* points = b3GetHullPoints(hull);
    b3Vec3 lo = hull->aabb.lowerBound, hi = hull->aabb.upperBound;
    for (s32 i = 0; i < 8; i++)
    {
        bool x = points[i].x == lo.x || points[i].x == hi.x;
        bool y = points[i].y == lo.y || points[i].y == hi.y;
        bool z = points[i].z == lo.z || points[i].z == hi.z;
        if (!x || !y || !z) return false;
    }
    return true;
}

// out: body local shape and bounds, a reference on its data for meshes and hulls
static bool AcquireShape(const PhysicsGeometry* g, GeoShape* s, b3AABB* local)
{
    MemsetZero(s, sizeof(GeoShape));
    s->position = (b3Vec3){ g->position.x, g->position.y, g->position.z };
    s->rotation = (b3Quat){ { g->rotation[0], g->rotation[1], g->rotation[2] }, g->rotation[3] };
    s->category = g->category;
    s->mesh     = UINT32_MAX;
    switch (g->shapeType)
    {
        case b3_meshShape:
        {
            if (!g->mesh || !g->mesh->nodeOffset) { AX_WARN("audio geometry mesh shape without data"); return false; }
            s->type = GeoShape_Mesh;
            s->a    = (b3Vec3){ g->scale.x, g->scale.y, g->scale.z };
            b3Vec3 p = b3Mul(s->a, g->mesh->bounds.lowerBound), q = b3Mul(s->a, g->mesh->bounds.upperBound);
            *local = (b3AABB){ b3Min(p, q), b3Max(p, q) };
            s->mesh = AcquireData(MeshKey(g->mesh), g->mesh, g->mesh->byteCount, (u32)Maxs32(g->mesh->triangleCount, 0), false);
            return s->mesh != UINT32_MAX;
        }
        case b3_hullShape:
        {
            if (!g->hull) { AX_WARN("audio geometry hull shape without data"); return false; }
            *local = g->hull->aabb;
            if (IsAxisAlignedBox(g->hull))
            {
                s->type = GeoShape_Box;
                s->a    = b3MulSV(0.5f, b3Add(local->lowerBound, local->upperBound));
                s->b    = b3MulSV(0.5f, b3Sub(local->upperBound, local->lowerBound));
                return true;
            }
            s->type = GeoShape_Hull;
            s->mesh = AcquireData(HullKey(g->hull->hash), g->hull, g->hull->byteCount, (u32)Maxs32(g->hull->edgeCount - g->hull->faceCount * 2, 0), true);
            return s->mesh != UINT32_MAX;
        }
        case b3_sphereShape:
        {
            s->type   = GeoShape_Sphere;
            s->a      = g->sphere.center;
            s->radius = g->sphere.radius;
            b3Vec3 r  = { s->radius, s->radius, s->radius };
            *local = (b3AABB){ b3Sub(s->a, r), b3Add(s->a, r) };
            return true;
        }
        case b3_capsuleShape:
        {
            s->type   = GeoShape_Capsule;
            s->a      = g->capsule.center1;
            s->b      = g->capsule.center2;
            s->radius = g->capsule.radius;
            b3Vec3 r  = { s->radius, s->radius, s->radius };
            *local = (b3AABB){ b3Sub(b3Min(s->a, s->b), r), b3Add(b3Max(s->a, s->b), r) };
            return true;
        }
        default:
            AX_WARN("audio geometry unsupported shape %u", g->shapeType);
            return false;
    }
}

static void WorldBounds(const GeoShape* s, b3AABB local, float3* outMin, float3* outMax)
{
    float3 mn = { FLT_MAX, FLT_MAX, FLT_MAX }, mx = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
    b3Vec3 lo = local.lowerBound, hi = local.upperBound;
    for (u32 c = 0; c < 8; c++)
    {
        b3Vec3 p = { (c & 1) ? hi.x : lo.x, (c & 2) ? hi.y : lo.y, (c & 4) ? hi.z : lo.z };
        b3Vec3 w = b3Add(b3RotateVector(s->rotation, p), s->position);
        mn = F3Min(mn, (float3){ w.x, w.y, w.z });
        mx = F3Max(mx, (float3){ w.x, w.y, w.z });
    }
    *outMin = mn;
    *outMax = mx;
}

// physics meshes stay cached while physics keeps them (bodies are often recreated with the same mesh),
// hulls and released meshes go away with their last reference
static bool MeshUnused(const GeoMesh* m)
{
    return m->used && m->refs == 0 && (m->transient || !m->live);
}

// geoLock held
static void FreeMesh(u32 index)
{
    GeoMesh* m = &gSteam.meshes[index];
    if (m->live) HMErase(&gSteam.meshMap, m->key);
    if (m->transient)     DeAllocTLSF(m->data);
    else if (m->released) b3DestroyMesh((b3MeshData*)m->data);
    gSteam.numTriangles -= m->triangleCount;
    gSteam.numMeshes--;
    MemsetZero(m, sizeof(GeoMesh));
    gSteam.freeMeshes[gSteam.numFreeMeshes++] = index;
}

// geoLock held. physics is done with the mesh: forget the address and destroy it now, or with its last instance
static void TakeMesh(const b3MeshData* mesh)
{
    u32 index = MapFind(&gSteam.meshMap, MeshKey(mesh));
    if (index == UINT32_MAX) { b3DestroyMesh((b3MeshData*)mesh); return; } // never mirrored
    HMErase(&gSteam.meshMap, MeshKey(mesh));
    gSteam.meshes[index].live = false;
    gSteam.meshes[index].released = true;
    if (MeshUnused(&gSteam.meshes[index])) FreeMesh(index);
}

// physics thread, the queued op that held the reference was replaced or dropped
static void DropMeshRef(const GeoOp* op)
{
    if (op->type != GeoOp_Add || op->shape.mesh == UINT32_MAX) return;
    GeoMesh* m = &gSteam.meshes[op->shape.mesh];
    m->refs--;
    gSteam.orphans |= MeshUnused(m);
}

// body ops coalesce: only the latest add/move/remove of a body since the last batch matters, so the
// queue is bounded by the number of distinct bodies, not by how often they changed
static void PushOp(const GeoOp* op)
{
    if (op->type == GeoOp_Clear)
    {
        HMClear(&gSteam.pendingMap); // later body ops must run after the clear, no merging across it
    }
    else
    {
        const u32* pending = (const u32*)HMFind(&gSteam.pendingMap, op->body);
        if (pending)
        {
            DropMeshRef(&gSteam.ops[*pending]);
            gSteam.ops[*pending] = *op;
            return;
        }
    }
    if (gSteam.numOps >= GEO_MAX_OPS)
    {
        gSteam.droppedOps++;
        DropMeshRef(op);
        return;
    }
    u32 index = gSteam.numOps++;
    gSteam.ops[index] = *op;
    if (op->type != GeoOp_Clear) HMInsert(&gSteam.pendingMap, op->body, &index);
}

// physics thread(s)
static void OnPhysicsGeometry(PhysicsGeometryEvent event, const PhysicsGeometry* g, void* user)
{
    (void)user;
    SDL_LockMutex(gSteam.geoLock);
    gSteam.structural |= event != PhysicsGeometry_Move && event != PhysicsGeometry_MeshReleased;
    switch (event)
    {
        case PhysicsGeometry_Add:
        case PhysicsGeometry_Move:
        {
            GeoOp op = { .type = GeoOp_Add, .body = g->body };
            b3AABB local;
            if (!AcquireShape(g, &op.shape, &local))
            {
                PushOp(&(GeoOp){ .type = GeoOp_Remove, .body = g->body }); // drop a stale entry of the body
                break;
            }
            WorldBounds(&op.shape, local, &op.worldMin, &op.worldMax);
            PushOp(&op);
            break;
        }
        case PhysicsGeometry_Remove:
            PushOp(&(GeoOp){ .type = GeoOp_Remove, .body = g->body });
            break;
        case PhysicsGeometry_MeshReleased:
            TakeMesh(g->mesh);
            break;
        case PhysicsGeometry_Clear:
            PushOp(&(GeoOp){ .type = GeoOp_Clear });
            break;
    }
    SDL_UnlockMutex(gSteam.geoLock);
}

static void ReleaseMesh(u32 index)
{
    if (index == UINT32_MAX) return;
    SDL_LockMutex(gSteam.geoLock);
    GeoMesh* m = &gSteam.meshes[index];
    if (m->refs) m->refs--;
    if (MeshUnused(m)) FreeMesh(index);
    SDL_UnlockMutex(gSteam.geoLock);
}

//------------------------------------------------------------------------
// Ray tracing, any thread, read only

// box3d's ray tests are front face only, a ray starting inside a solid misses it
static b3CastOutput CastShape(const GeoShape* s, const b3RayCastInput* input)
{
    switch (s->type)
    {
        case GeoShape_Mesh:    return b3RayCastMesh(&(b3Mesh){ (const b3MeshData*)gSteam.meshes[s->mesh].data, s->a }, input);
        case GeoShape_Hull:    return b3RayCastHull((const b3HullData*)gSteam.meshes[s->mesh].data, input);
        case GeoShape_Sphere:  return b3RayCastSphere(&(b3Sphere){ s->a, s->radius }, input);
        case GeoShape_Capsule: return b3RayCastCapsule(&(b3Capsule){ s->a, s->b, s->radius }, input);
        default: break;
    }
    b3BoxHull box = b3MakeOffsetBoxHull(s->b.x, s->b.y, s->b.z, s->a);
    return b3RayCastHull(&box.base, input);
}

static f32 RayInstance(const b3RayCastInput* input, int proxyId, uint64_t userData, void* context)
{
    (void)proxyId;
    GeoRay* ray = (GeoRay*)context;
    const GeoShape* s = &gSteam.instances[userData].shape;
    b3RayCastInput local = { b3InvRotateVector(s->rotation, b3Sub(input->origin, s->position)),
                             b3InvRotateVector(s->rotation, input->translation), ray->fraction };
    b3CastOutput out = CastShape(s, &local);
    if (!out.hit || out.fraction <= 0.0f || out.fraction >= ray->fraction) return input->maxFraction;

    ray->normal   = b3RotateVector(s->rotation, out.normal);
    ray->fraction = out.fraction;
    ray->category = s->category;
    ray->hit      = true;
    return ray->any ? 0.0f : out.fraction;
}

// out: distance of the hit. maxDistance > minDistance
static f32 TraceRay(const IPLRay* ray, f32 minDistance, f32 maxDistance, GeoRay* out)
{
    f32 length = Minf32(maxDistance, GEO_RAY_MAX) - minDistance;
    if (length <= 0.0f) return 0.0f;
    b3Vec3 dir = { ray->direction.x, ray->direction.y, ray->direction.z };
    b3RayCastInput input;
    input.origin      = b3Add((b3Vec3){ ray->origin.x, ray->origin.y, ray->origin.z }, b3MulSV(minDistance, dir));
    input.translation = b3MulSV(length, dir);
    input.maxFraction = 1.0f;
    out->fraction = 1.0f;
    b3DynamicTree_RayCast(&gSteam.tree, &input, ~0ull, false, RayInstance, out);
    return minDistance + out->fraction * length;
}

static void IPLCALL ClosestHit(const IPLRay* ray, IPLfloat32 minDistance, IPLfloat32 maxDistance, IPLHit* hit, void* user)
{
    (void)user;
    static const union { u32 bits; f32 value; } kInfinity = { 0x7F800000u };
    GeoRay result;
    MemsetZero(&result, sizeof(result));
    f32 distance = maxDistance > minDistance ? TraceRay(ray, minDistance, maxDistance, &result) : 0.0f;
    hit->distance      = result.hit ? distance : kInfinity.value;
    hit->triangleIndex = -1;
    hit->objectIndex   = -1;
    hit->materialIndex = -1;
    hit->normal        = (IPLVector3){ result.normal.x, result.normal.y, result.normal.z };
    hit->material      = result.hit ? (IPLMaterial*)CategoryMaterial(result.category) : NULL; // steam only reads it
}

static void IPLCALL AnyHit(const IPLRay* ray, IPLfloat32 minDistance, IPLfloat32 maxDistance, IPLuint8* occluded, void* user)
{
    (void)user;
    GeoRay result;
    MemsetZero(&result, sizeof(result));
    result.any = true;
    if (maxDistance > minDistance) TraceRay(ray, minDistance, maxDistance, &result);
    else result.hit = true; // steam's convention for an empty range
    *occluded = result.hit;
}

//------------------------------------------------------------------------
// Acoustic thread: instances, editLock held

static void RemoveInstance(u32 index)
{
    GeoInstance* inst = &gSteam.instances[index];
    b3DynamicTree_DestroyProxy(&gSteam.tree, inst->proxy);
    HMErase(&gSteam.bodyMap, inst->body);
    ReleaseMesh(inst->shape.mesh);
    gSteam.freeInstances[gSteam.numFreeInstances++] = index;
    gSteam.numInstances--;
    gSteam.dirty = true;
}

static bool NearlyEqual(b3Vec3 a, b3Vec3 b)
{
    return Absf32(a.x - b.x) <= GEO_SIZE_EPSILON * Maxf32(Absf32(a.x), 0.1f) &&
           Absf32(a.y - b.y) <= GEO_SIZE_EPSILON * Maxf32(Absf32(a.y), 0.1f) &&
           Absf32(a.z - b.z) <= GEO_SIZE_EPSILON * Maxf32(Absf32(a.z), 0.1f);
}

// acoustically identical. compared with the shape in the tree, so slow drift is applied once it adds up
static bool ShapeNearlyEqual(const GeoShape* x, const GeoShape* y)
{
    if (x->type != y->type || x->mesh != y->mesh || x->category != y->category) return false;
    b3Vec3 d = b3Sub(x->position, y->position);
    if (b3Dot(d, d) > GEO_MOVE_EPSILON * GEO_MOVE_EPSILON) return false;
    if (Absf32(b3Dot(x->rotation.v, y->rotation.v) + x->rotation.s * y->rotation.s) < GEO_ROTATION_DOT) return false;
    return NearlyEqual(x->a, y->a) && NearlyEqual(x->b, y->b) && NearlyEqual((b3Vec3){ x->radius, 0, 0 }, (b3Vec3){ y->radius, 0, 0 });
}

static void ApplyAdd(const GeoOp* op)
{
    b3AABB aabb = { { op->worldMin.x, op->worldMin.y, op->worldMin.z }, { op->worldMax.x, op->worldMax.y, op->worldMax.z } };
    u32 index = MapFind(&gSteam.bodyMap, op->body);
    if (index != UINT32_MAX)
    {
        GeoInstance* inst = &gSteam.instances[index];
        if (ShapeNearlyEqual(&inst->shape, &op->shape))
        {
            ReleaseMesh(op->shape.mesh); // the instance keeps its reference
            gSteam.movesSkipped++;
            return;
        }
        b3DynamicTree_MoveProxy(&gSteam.tree, inst->proxy, aabb);
        ReleaseMesh(inst->shape.mesh);
        inst->shape    = op->shape; // takes over the op's reference
        inst->worldMin = op->worldMin;
        inst->worldMax = op->worldMax;
        gSteam.dirty = true;
        return;
    }
    if (gSteam.numFreeInstances == 0) { AX_WARN("audio geometry instance limit reached"); ReleaseMesh(op->shape.mesh); return; }

    index = gSteam.freeInstances[--gSteam.numFreeInstances];
    s32 proxy = b3DynamicTree_CreateProxy(&gSteam.tree, aabb, 1ull, index);
    gSteam.instances[index] = (GeoInstance){ op->body, op->shape, op->worldMin, op->worldMax, proxy };
    HMInsert(&gSteam.bodyMap, op->body, &index);
    gSteam.numInstances++;
    gSteam.dirty = true;
}

static void ApplyOp(const GeoOp* op)
{
    switch (op->type)
    {
        case GeoOp_Add: ApplyAdd(op); break;
        case GeoOp_Remove:
        {
            u32 index = MapFind(&gSteam.bodyMap, op->body);
            if (index != UINT32_MAX) RemoveInstance(index);
            break;
        }
        case GeoOp_Clear:
        {
            // dense arrays of the map: walk the live instances without scanning every slot
            while (HMSize(&gSteam.bodyMap)) RemoveInstance(((const u32*)gSteam.bodyMap.values)[0]);
            break;
        }
    }
}

//------------------------------------------------------------------------
// Acoustic thread: geometry step

//------------------------------------------------------------------------
// Acoustic thread: geometry step

// takes the queued ops as one batch and applies it to the tree in slices of GEO_SLICE_MS, the game thread
// traces occlusion between slices. force: shutdown, no pacing
static void GeometryStep(bool force)
{
    if (gSteam.workCursor >= gSteam.numWork)
    {
        // continuous moves are taken at most every GEO_MOVE_DELAY_MS. an isolated change after a quiet period
        // is taken right away
        u64 now = SDL_GetTicks();
        if (!force && now - gSteam.lastTake < GEO_COMMIT_DELAY_MS) return;
        SDL_LockMutex(gSteam.geoLock);
        bool structural = gSteam.structural || gSteam.orphans;
        bool tooSoon = !force && !structural && now - gSteam.lastTake < GEO_MOVE_DELAY_MS;
        if ((gSteam.numOps == 0 && !structural) || tooSoon)
        {
            SDL_UnlockMutex(gSteam.geoLock);
            return;
        }
        gSteam.structural = false;
        MemCopy(gSteam.work, gSteam.ops, gSteam.numOps * sizeof(GeoOp));
        gSteam.numWork    = gSteam.numOps;
        SDL_SetAtomicInt(&gSteam.inFlight, (int)gSteam.numOps); // pending never reads 0 meanwhile
        gSteam.workCursor = 0;
        gSteam.numOps     = 0;
        HMClear(&gSteam.pendingMap);
        if (gSteam.droppedOps) AX_WARN("audio geometry op queue full, %u changes dropped", gSteam.droppedOps);
        gSteam.droppedOps = 0;
        if (gSteam.orphans) // meshes whose last reference went away outside ReleaseMesh (dropped ops)
        {
            for (u32 k = 0; k < GEO_MAX_MESHES; k++)
                if (MeshUnused(&gSteam.meshes[k])) FreeMesh(k);
            gSteam.orphans = false;
        }
        SDL_UnlockMutex(gSteam.geoLock);
        gSteam.lastTake = now;
    }
    if (gSteam.workCursor >= gSteam.numWork) return;

    SDL_LockMutex(gSteam.editLock);
    u64 begin = SDL_GetPerformanceCounter();
    while (gSteam.workCursor < gSteam.numWork && (force || ElapsedMs(begin) < GEO_SLICE_MS))
    {
        ApplyOp(&gSteam.work[gSteam.workCursor]);
        gSteam.workCursor++;
    }
    if (gSteam.dirty)
    {
        gSteam.commitMs = ElapsedMs(begin);
        gSteam.commits++;
        gSteam.dirty = false;
    }
    SDL_SetAtomicInt(&gSteam.sceneInstances, (int)gSteam.numInstances);
    SDL_SetAtomicInt(&gSteam.inFlight, (int)(gSteam.numWork - gSteam.workCursor));
    SDL_UnlockMutex(gSteam.editLock);
    if (gSteam.workCursor >= gSteam.numWork)
        SDL_SetAtomicInt(&gSteam.queueUs, (int)((SDL_GetTicks() - gSteam.lastTake) * 1000u));
}

//------------------------------------------------------------------------
// Acoustic thread: reflections

static void RunReflections(const AudioSteamFrame* frame)
{
    IPLSimulationSharedInputs shared;
    MemsetZero(&shared, sizeof(shared));
    shared.listener   = ListenerSpace(frame);
    shared.numRays    = (IPLint32)Clampu32(frame->reflectionRays, 64u, AUDIO_REFLECTION_MAX_RAYS);
    shared.numBounces = (IPLint32)Clampu32(frame->reflectionBounces, 1u, AUDIO_REFLECTION_MAX_BOUNCES);
    f32 duration      = Clampf32(frame->reflectionDuration, 0.1f, AUDIO_REFLECTION_DURATION);
    shared.duration   = duration;
    shared.order      = AUDIO_REFLECTION_ORDER;
    shared.irradianceMinDistance = 1.0f;
    iplSimulatorSetSharedInputs(gSteam.simulator, IPL_SIMULATIONFLAGS_REFLECTIONS, &shared);

    // impulse response reconstruction costs the same per source whatever the scene, so only the most audible
    // voices of any mixer slot get reverb. selection sort over the 64 slots, budget <= 16
    bool picked[AUDIO_MAX_MIX_VOICES] = { 0 };
    u32 budget = Clampu32(frame->reflectionSources, 1u, AUDIO_REFLECTION_SLOTS);
    for (u32 pick = 0; pick < budget; pick++)
    {
        u32 best = UINT32_MAX;
        for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
        {
            const AudioSteamSlot* slot = &frame->slots[i];
            if (picked[i] || !slot->active || !slot->reflections) continue;
            if (best == UINT32_MAX || slot->audibility > frame->slots[best].audibility) best = i;
        }
        if (best == UINT32_MAX) break;
        picked[best] = true;
    }

    // sticky assignment: a voice that stays among the loudest keeps its source, so the mixer's convolution
    // (and its tail) is not reset every run. freed sources go to the newcomers
    s32 assigned[AUDIO_MAX_MIX_VOICES];
    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++) assigned[i] = -1;
    for (u32 r = 0; r < AUDIO_REFLECTION_SLOTS; r++)
    {
        s32 slot = gSteam.reflSlot[r];
        if (slot >= 0 && picked[slot]) assigned[slot] = (s32)r;
        else gSteam.reflSlot[r] = -1;
    }
    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
    {
        if (!picked[i] || assigned[i] >= 0) continue;
        for (u32 r = 0; r < AUDIO_REFLECTION_SLOTS; r++)
        {
            if (gSteam.reflSlot[r] >= 0) continue;
            gSteam.reflSlot[r] = (s32)i;
            assigned[i] = (s32)r;
            break;
        }
    }
    for (u32 r = 0; r < AUDIO_REFLECTION_SLOTS; r++)
    {
        s32 slot = gSteam.reflSlot[r];
        AudioSteamSlot idle = { 0 };
        const AudioSteamSlot* s = &idle;
        if (slot >= 0) s = &frame->slots[slot];
        IPLSimulationInputs inputs = SourceInputs(s, slot >= 0 ? IPL_SIMULATIONFLAGS_REFLECTIONS : 0);
        iplSourceSetInputs(gSteam.reflSources[r], IPL_SIMULATIONFLAGS_REFLECTIONS, &inputs);
    }
    u64 begin = SDL_GetPerformanceCounter();
    iplSimulatorRunReflections(gSteam.simulator);
    SDL_SetAtomicInt(&gSteam.reflectionUs, (int)(ElapsedMs(begin) * 1000.0f));
    SDL_SetAtomicInt(&gSteam.irSize, (int)(duration * AUDIO_SAMPLE_RATE));
    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++) SDL_SetAtomicInt(&gSteam.slotRefl[i], assigned[i]);
    SDL_AddAtomicInt(&gSteam.runs, 1);
}

// reflections run between geometry slices, a long batch (world load) delays them by one slice at most
static int SDLCALL AcousticThread(void* data)
{
    (void)data;
    AudioSteamFrame frame;
    while (!SDL_GetAtomicInt(&gSteam.quit))
    {
        SDL_WaitSemaphoreTimeout(gSteam.wake, GEO_POLL_MS);
        if (SDL_GetAtomicInt(&gSteam.quit)) break;
        GeometryStep(false);
        if (!SDL_GetAtomicInt(&gSteam.busy)) continue;
        SDL_LockMutex(gSteam.snapLock);
        frame = gSteam.snapshot;
        SDL_UnlockMutex(gSteam.snapLock);
        if (SDL_GetAtomicInt(&gSteam.sceneInstances) > 0) RunReflections(&frame);
        else for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++) SDL_SetAtomicInt(&gSteam.slotRefl[i], -1); // no geometry, no reverb
        SDL_SetAtomicInt(&gSteam.busy, 0);
    }
    return 0;
}

//------------------------------------------------------------------------
// Public

bool AudioSteam_Init(IPLContext context)
{
    MemsetZero(&gSteam, sizeof(gSteam));
    gSteam.context = context;
    for (u32 i = 0; i < GEO_MAX_INSTANCES; i++) gSteam.freeInstances[i] = GEO_MAX_INSTANCES - 1u - i;
    gSteam.numFreeInstances = GEO_MAX_INSTANCES;
    for (u32 i = 0; i < GEO_MAX_MESHES; i++) gSteam.freeMeshes[i] = GEO_MAX_MESHES - 1u - i;
    gSteam.numFreeMeshes = GEO_MAX_MESHES;
    gSteam.bodyMap    = HMCreate(GEO_MAX_INSTANCES, sizeof(u32));
    gSteam.meshMap    = HMCreate(GEO_MAX_MESHES, sizeof(u32));
    gSteam.pendingMap = HMCreate(GEO_MAX_OPS, sizeof(u32));
    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++) gSteam.occlusion[i] = 1.0f;
    gSteam.tree = b3DynamicTree_Create(GEO_MAX_INSTANCES);

    IPLSceneSettings sceneSettings = { .type = IPL_SCENETYPE_CUSTOM, .closestHitCallback = ClosestHit, .anyHitCallback = AnyHit };
    if (iplSceneCreate(context, &sceneSettings, &gSteam.scene) != IPL_STATUS_SUCCESS) {
        AX_WARN("steam audio scene creation failed");
        return false;
    }
    iplSceneCommit(gSteam.scene);

    IPLSimulationSettings sim;
    MemsetZero(&sim, sizeof(sim));
    sim.flags                  = IPL_SIMULATIONFLAGS_DIRECT | IPL_SIMULATIONFLAGS_REFLECTIONS;
    sim.sceneType              = IPL_SCENETYPE_CUSTOM;
    sim.rayBatchSize           = GEO_RAY_BATCH;
    sim.reflectionType         = IPL_REFLECTIONEFFECTTYPE_CONVOLUTION;
    sim.maxNumOcclusionSamples = STEAM_OCCLUSION_SAMPLES;
    sim.maxNumRays             = (IPLint32)AUDIO_REFLECTION_MAX_RAYS;
    sim.numDiffuseSamples      = 32;
    sim.maxDuration            = AUDIO_REFLECTION_DURATION;
    sim.maxOrder               = AUDIO_REFLECTION_ORDER;
    sim.maxNumSources          = AUDIO_REFLECTION_SLOTS;
    sim.numThreads             = 2;
    sim.samplingRate           = AUDIO_SAMPLE_RATE;
    sim.frameSize              = AUDIO_FRAME_SIZE;
    if (iplSimulatorCreate(context, &sim, &gSteam.simulator) != IPL_STATUS_SUCCESS) {
        AX_WARN("steam audio simulator creation failed");
        return false;
    }
    iplSimulatorSetScene(gSteam.simulator, gSteam.scene);

    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
    {
        IPLSourceSettings sourceSettings = { IPL_SIMULATIONFLAGS_DIRECT };
        if (iplSourceCreate(gSteam.simulator, &sourceSettings, &gSteam.sources[i]) != IPL_STATUS_SUCCESS) {
            AX_WARN("steam audio source creation failed");
            return false;
        }
        iplSourceAdd(gSteam.sources[i], gSteam.simulator);
        SDL_SetAtomicInt(&gSteam.slotRefl[i], -1);
    }
    for (u32 r = 0; r < AUDIO_REFLECTION_SLOTS; r++)
    {
        IPLSourceSettings sourceSettings = { IPL_SIMULATIONFLAGS_REFLECTIONS };
        if (iplSourceCreate(gSteam.simulator, &sourceSettings, &gSteam.reflSources[r]) != IPL_STATUS_SUCCESS) {
            AX_WARN("steam audio reflection source creation failed");
            return false;
        }
        iplSourceAdd(gSteam.reflSources[r], gSteam.simulator);
        gSteam.reflSlot[r] = -1;
    }
    iplSimulatorCommit(gSteam.simulator);

    gSteam.geoLock  = SDL_CreateMutex();
    gSteam.editLock = SDL_CreateMutex();
    gSteam.snapLock = SDL_CreateMutex();
    gSteam.wake     = SDL_CreateSemaphore(0);
    gSteam.thread   = SDL_CreateThread(AcousticThread, "AudioAcoustics", NULL);
    if (!gSteam.thread) { AX_WARN("audio acoustic thread failed: %s", SDL_GetError()); return false; }

    Physics_SetGeometryListener(OnPhysicsGeometry, NULL);
    gSteam.ready = true;
    return true;
}

void AudioSteam_Destroy(void)
{
    Physics_SetGeometryListener(NULL, NULL);
    if (gSteam.thread)
    {
        SDL_SetAtomicInt(&gSteam.quit, 1);
        SDL_SignalSemaphore(gSteam.wake);
        SDL_WaitThread(gSteam.thread, NULL);
        gSteam.thread = NULL;
    }
    if (gSteam.geoLock && gSteam.editLock) // the acoustic thread is gone, finish its work here
    {
        SDL_LockMutex(gSteam.geoLock);
        PushOp(&(GeoOp){ .type = GeoOp_Clear });
        SDL_UnlockMutex(gSteam.geoLock);
        for (u32 pass = 0; pass < 3; pass++) GeometryStep(true); // pending batch, then the clear
    }
    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
    {
        if (!gSteam.sources[i]) continue;
        iplSourceRemove(gSteam.sources[i], gSteam.simulator);
        iplSourceRelease(&gSteam.sources[i]);
    }
    for (u32 r = 0; r < AUDIO_REFLECTION_SLOTS; r++)
    {
        if (!gSteam.reflSources[r]) continue;
        iplSourceRemove(gSteam.reflSources[r], gSteam.simulator);
        iplSourceRelease(&gSteam.reflSources[r]);
    }
    if (gSteam.simulator) iplSimulatorRelease(&gSteam.simulator);
    if (gSteam.scene)     iplSceneRelease(&gSteam.scene);
    if (gSteam.tree.nodes) b3DynamicTree_Destroy(&gSteam.tree);
    if (gSteam.wake)      SDL_DestroySemaphore(gSteam.wake);
    if (gSteam.geoLock)   SDL_DestroyMutex(gSteam.geoLock);
    if (gSteam.editLock)  SDL_DestroyMutex(gSteam.editLock);
    if (gSteam.snapLock)  SDL_DestroyMutex(gSteam.snapLock);
    if (gSteam.bodyMap.buckets)    HMDestroy(&gSteam.bodyMap);
    if (gSteam.meshMap.buckets)    HMDestroy(&gSteam.meshMap);
    if (gSteam.pendingMap.buckets) HMDestroy(&gSteam.pendingMap);
    gSteam.ready = false;
}

// game thread, never blocks: a busy scene keeps last frame's occlusion
void AudioSteam_Update(const AudioSteamFrame* frame)
{
    if (!gSteam.ready) return;
    gSteam.reflectionTimer += frame->dt;
    bool hasGeometry = frame->geometry && SDL_GetAtomicInt(&gSteam.sceneInstances) > 0;

    // 1. occlusion and transmission. most of a millisecond on the game thread, and the voices ease toward the result
    // (AUDIO_OCCLUSION_SPEED), so it does not follow the frame rate. a new voice does not wait for its turn
    gSteam.directTimer += frame->dt;
    bool newVoice = false;
    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
        newVoice |= frame->slots[i].active && frame->slots[i].gen != gSteam.directGen[i];
    if (hasGeometry && frame->occlusion && (newVoice || gSteam.directTimer >= STEAM_DIRECT_INTERVAL))
    {
        if (SDL_TryLockMutex(gSteam.editLock))
        {
            IPLSimulationSharedInputs shared;
            MemsetZero(&shared, sizeof(shared));
            shared.listener = ListenerSpace(frame);
            iplSimulatorSetSharedInputs(gSteam.simulator, IPL_SIMULATIONFLAGS_DIRECT, &shared);
            for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
            {
                IPLSimulationInputs inputs = SourceInputs(&frame->slots[i], frame->slots[i].active ? IPL_SIMULATIONFLAGS_DIRECT : 0);
                iplSourceSetInputs(gSteam.sources[i], IPL_SIMULATIONFLAGS_DIRECT, &inputs);
            }
            u64 begin = SDL_GetPerformanceCounter();
            iplSimulatorRunDirect(gSteam.simulator);
            gSteam.directMs = ElapsedMs(begin);
            gSteam.directTimer = 0.0f;
            SDL_UnlockMutex(gSteam.editLock);

            for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
            {
                gSteam.directGen[i] = frame->slots[i].gen;
                if (!frame->slots[i].active) continue;
                IPLSimulationOutputs out;
                iplSourceGetOutputs(gSteam.sources[i], IPL_SIMULATIONFLAGS_DIRECT, &out);
                gSteam.occlusion[i] = out.direct.occlusion;
                for (u32 b = 0; b < AUDIO_NUM_BANDS; b++) gSteam.transmission[i][b] = out.direct.transmission[b];
            }
        }
        else gSteam.skippedDirect++;
    }

    // 2. reflections on the acoustic thread, paced and never queued twice
    bool wantReflections = hasGeometry && frame->reflections && gSteam.reflectionTimer >= frame->reflectionInterval;
    if (wantReflections && !SDL_GetAtomicInt(&gSteam.busy))
    {
        SDL_LockMutex(gSteam.snapLock);
        gSteam.snapshot = *frame;
        SDL_UnlockMutex(gSteam.snapLock);
        SDL_SetAtomicInt(&gSteam.busy, 1);
        SDL_SignalSemaphore(gSteam.wake);
        gSteam.reflectionTimer = 0.0f;
    }
}

bool AudioSteam_GetDirect(u32 slot, f32* occlusion, f32 transmission[AUDIO_NUM_BANDS])
{
    if (!gSteam.ready || slot >= AUDIO_MAX_MIX_VOICES) return false;
    if (SDL_GetAtomicInt(&gSteam.sceneInstances) == 0) // nothing left to block, the last simulated values are stale
    {
        *occlusion = 1.0f;
        for (u32 b = 0; b < AUDIO_NUM_BANDS; b++) transmission[b] = 1.0f;
        return true;
    }
    *occlusion = gSteam.occlusion[slot];
    for (u32 b = 0; b < AUDIO_NUM_BANDS; b++) transmission[b] = gSteam.transmission[slot][b];
    return true;
}

s32 AudioSteam_ReverbSource(u32 slot)
{
    if (!gSteam.ready || slot >= AUDIO_MAX_MIX_VOICES) return -1;
    return SDL_GetAtomicInt(&gSteam.slotRefl[slot]);
}

bool AudioSteam_GetReflections(u32 slot, u32* outSource, IPLReflectionEffectParams* out)
{
    if (!gSteam.ready || slot >= AUDIO_MAX_MIX_VOICES || SDL_GetAtomicInt(&gSteam.runs) == 0) return false;
    s32 source = SDL_GetAtomicInt(&gSteam.slotRefl[slot]);
    if (source < 0) return false; // quieter than the voices that got the reverb sources
    *outSource = (u32)source;
    IPLSimulationOutputs outputs;
    iplSourceGetOutputs(gSteam.reflSources[source], IPL_SIMULATIONFLAGS_REFLECTIONS, &outputs);
    *out = outputs.reflections;
    out->irSize = SDL_GetAtomicInt(&gSteam.irSize);
    return out->ir != NULL;
}

// counters written by other threads, a stale value for one frame is fine for stats
void AudioSteam_Stats(AudioStats* stats)
{
    stats->geometryMeshes    = gSteam.numMeshes;
    stats->geometryInstances = (u32)SDL_GetAtomicInt(&gSteam.sceneInstances);
    stats->geometryTriangles = gSteam.numTriangles;
    stats->geometryPending   = gSteam.numOps + (u32)SDL_GetAtomicInt(&gSteam.inFlight);
    stats->geometryLatencyMs = (f32)SDL_GetAtomicInt(&gSteam.queueUs) * 0.001f;
    stats->directSkipped     = gSteam.skippedDirect;
    stats->geometryCommits   = gSteam.commits;
    stats->geometryMovesSkipped = gSteam.movesSkipped;
    stats->geometryCommitMs  = gSteam.commitMs;
    stats->directMs          = gSteam.directMs;
    stats->reflectionMs      = (f32)SDL_GetAtomicInt(&gSteam.reflectionUs) * 0.001f;
    stats->reflectionRuns    = (u32)SDL_GetAtomicInt(&gSteam.runs);
}

// game thread. instances only change under editLock, while the acoustic thread edits the scene nothing is drawn
u32 AudioSteam_DebugGeometry(float3* outMin, float3* outMax, u32 capacity)
{
    if (!gSteam.ready || !SDL_TryLockMutex(gSteam.editLock)) return 0;
    const u32* live = (const u32*)gSteam.bodyMap.values;
    u32 count = Minu32(HMSize(&gSteam.bodyMap), capacity);
    for (u32 i = 0; i < count; i++)
    {
        outMin[i] = gSteam.instances[live[i]].worldMin;
        outMax[i] = gSteam.instances[live[i]].worldMax;
    }
    SDL_UnlockMutex(gSteam.editLock);
    return count;
}
