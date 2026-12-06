// Steam Audio simulation: acoustic scene mirrored from the static physics geometry, occlusion/transmission
// and real time reflections.
//
// every b3MeshData becomes a steam sub scene with its own bvh, every static body becomes an instanced mesh of a
// sub scene inside the top level scene. primitives become proxy sub scenes: spheres and capsules share one unit
// icosphere (capsule = stretched ellipsoid), boxes share one unit cube, other hulls are triangulated once per
// hull hash.
//
// threads, nobody waits on the slow steam work:
//   physics (any thread)  OnPhysicsGeometry copies new geometry and queues body ops under geoLock. no steam calls,
//                         microseconds per event
//   acoustic thread       owns the steam scene. builds sub scenes for new geometry (no lock held), applies the
//                         body ops in time sliced batches under editLock, commits, rebuilds, runs reflections
//   game thread           occlusion (iplSimulatorRunDirect) under a try lock of editLock: while the acoustic
//                         thread edits the scene the previous occlusion values are kept for that frame
//
// the top level scene uses embree when phonon ships it: steam's own scene type has no top level bvh and tests
// every ray against every instance, which explodes with thousands of rocks/props. embree instances cost ~0.35 ms
// each to create (steam recommits the sub scene), the reason all of this runs on the acoustic thread.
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

#ifndef AX_STEAM_EMBREE
    #define AX_STEAM_EMBREE 1 // 0 forces steam's built-in ray tracer (comparison, platforms without embree)
#endif

#define GEO_MAX_MESHES     4096
#define GEO_MAX_INSTANCES  32768
#define GEO_MAX_OPS        (GEO_MAX_INSTANCES + 4096) // ops coalesce per body, see PushOp
#define GEO_COMMIT_DELAY_MS 100u            // min time between taking two op batches with adds/removes/new meshes
#define GEO_MOVE_DELAY_MS  250u             // same for batches that only move bodies, stale by 250 ms is inaudible
#define GEO_MOVE_EPSILON   0.15f            // meters, smaller moves keep the transform already in the scene
#define GEO_AXIS_EPSILON   0.07f            // relative axis change, ~4 degrees of rotation or 7% of scale
#define GEO_SLICE_MS       6.0f             // editLock hold per batch slice, the game thread skips occlusion meanwhile
#define GEO_POLL_MS        10               // acoustic thread wakeup without a reflection request
#define GEO_GRAVEYARD_MAX  (GEO_MAX_INSTANCES * 2)
#define GEO_REBUILD_COUNT  4096             // removed embree instances before the scene is rebuilt
#define GEO_REBUILD_TRIS   (1u << 20)       // or triangles they keep alive
#define GEO_SLOW_TRACER_INSTANCES 512       // warn above this many objects without embree
#define STEAM_OCCLUSION_SAMPLES 16
#define STEAM_OCCLUSION_RADIUS  0.6f
#define GEO_ICOSPHERE_VERTICES  42
#define GEO_ICOSPHERE_TRIANGLES 80
#define GEO_HULL_MAX_TRIANGLES  512         // hulls have at most 255 vertices

enum GeoOpType_ { GeoOp_Add, GeoOp_Remove, GeoOp_Clear };
enum GeoProxy_  { GeoProxy_Sphere = 1, GeoProxy_Cube, GeoProxy_Hull };

typedef struct GeoMesh_
{
    u64           key;          // meshMap key while live
    IPLScene      subScene;     // acoustic thread, NULL until built (or the build failed)
    IPLStaticMesh staticMesh;
    IPLVector3*   vertices;     // geometry waiting for its build, freed after it when owned
    IPLTriangle*  triangles;
    float3        boundsMin, boundsMax;
    u32           numVertices;
    u32           refs;         // body ops and instances using it
    u32           triangleCount;
    u32           category;
    bool          used;
    bool          live;         // in meshMap: physics mesh not freed yet, or a proxy
    bool          proxy;        // generated from a primitive, released with its last instance
    bool          ownsData;     // vertices/triangles are our copy
    bool          built;        // the acoustic thread tried to build it
} GeoMesh;

typedef struct GeoInstance_
{
    u64              body;
    IPLInstancedMesh instance;
    IPLMatrix4x4     transform;           // kept for scene rebuilds
    float3           worldMin, worldMax;
    u32              mesh;
    bool             used;
} GeoInstance;

typedef struct GeoOp_
{
    u32          type;
    u32          mesh;
    u64          body;
    IPLMatrix4x4 transform;
    float3       worldMin, worldMax;
} GeoOp;

static struct
{
    IPLContext      context;
    IPLEmbreeDevice embree;               // NULL: steam's built-in ray tracer
    IPLSceneType    sceneType;
    IPLScene        scene;
    IPLSimulator    simulator;
    IPLSource       sources[AUDIO_MAX_MIX_VOICES];          // direct (occlusion), one per mixer slot
    IPLSource       reflSources[AUDIO_REFLECTION_SLOTS];    // reverb, assigned to the loudest slots
    s32             reflSlot[AUDIO_REFLECTION_SLOTS];       // acoustic thread: slot of each reverb source, -1 free

    // shared with the physics threads, guarded by geoLock. maps are reserved to the max counts, never grow
    SDL_Mutex*   geoLock;
    GeoMesh      meshes[GEO_MAX_MESHES];
    HashMap      meshMap;                 // b3MeshData address or proxy key -> u32 mesh index, live meshes only
    HashMap      pendingMap;              // physics body id -> u32 index of its queued op
    u32          freeMeshes[GEO_MAX_MESHES];
    u32          numFreeMeshes;
    u32          buildQueue[GEO_MAX_MESHES]; // meshes waiting for their sub scene
    u32          numBuildQueue;
    GeoOp        ops[GEO_MAX_OPS];
    u32          numOps;
    u32          droppedOps;
    u32          numMeshes;
    u32          numTriangles;
    u32          numProxies;
    bool         orphans;                 // a mesh may have lost its last reference outside ReleaseMesh
    bool         structural;              // queued ops add/remove bodies (not only moves), short batch delay

    // acoustic thread. instances/bodyMap change only under editLock, the game thread reads them with a try lock
    SDL_Mutex*   editLock;
    GeoInstance  instances[GEO_MAX_INSTANCES];
    HashMap      bodyMap;                 // physics body id -> u32 instance index
    u32          freeInstances[GEO_MAX_INSTANCES];
    u32          numFreeInstances;
    u32          numInstances;
    GeoOp        work[GEO_MAX_OPS];       // batch taken from ops, applied in slices
    u32          numWork;
    u32          workCursor;
    u32          building[GEO_MAX_MESHES];
    u32          numBuilding;
    IPLInstancedMesh graveyard[GEO_GRAVEYARD_MAX]; // removed embree instances, see BuryInstance
    u32          numGraveyard;
    u32          buriedTriangles;
    u32          rebuilds;
    u64          lastTake;                // ticks of the last batch taken
    bool         dirty;
    SDL_AtomicInt sceneInstances;         // committed instance count, read by the game thread
    SDL_AtomicInt queueUs;                // last batch: time from taking the ops to their commit
    SDL_AtomicInt inFlight;               // taken ops/meshes not yet committed, read by the game thread
    f32          commitMs;                // last scene commit
    u32          commits;
    u32          movesSkipped;            // moves below GEO_MOVE_EPSILON / GEO_AXIS_EPSILON
    bool         warnedSlowTracer;

    IPLVector3   sphereVertices[GEO_ICOSPHERE_VERTICES];   // unit icosphere, built at init
    IPLTriangle  sphereTriangles[GEO_ICOSPHERE_TRIANGLES];
    u32          numSphereVertices;

    // occlusion results per slot, game thread
    f32 occlusion[AUDIO_MAX_MIX_VOICES];
    f32 transmission[AUDIO_MAX_MIX_VOICES][AUDIO_NUM_BANDS];
    f32 directMs;
    u32 skippedDirect;                    // frames the scene was being edited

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

// row major, translation in the last column. columns of the 3x3 part are the scaled local axes
static IPLMatrix4x4 MakeMatrix(float3 axisX, float3 axisY, float3 axisZ, float3 t)
{
    IPLMatrix4x4 m = { {
        { axisX.x, axisY.x, axisZ.x, t.x },
        { axisX.y, axisY.y, axisZ.y, t.y },
        { axisX.z, axisY.z, axisZ.z, t.z },
        { 0.0f,    0.0f,    0.0f,    1.0f }
    } };
    return m;
}

static IPLMatrix4x4 MulMatrix(const IPLMatrix4x4* a, const IPLMatrix4x4* b)
{
    IPLMatrix4x4 m;
    for (u32 row = 0; row < 4; row++)
        for (u32 col = 0; col < 4; col++)
            m.elements[row][col] = a->elements[row][0] * b->elements[0][col] + a->elements[row][1] * b->elements[1][col] +
                                   a->elements[row][2] * b->elements[2][col] + a->elements[row][3] * b->elements[3][col];
    return m;
}

// T * R * S of the body, S is the mesh scale (1 for primitives)
static IPLMatrix4x4 MakeTransform(const PhysicsGeometry* g)
{
    f32 x = g->rotation[0], y = g->rotation[1], z = g->rotation[2], w = g->rotation[3];
    f32 r[3][3] = {
        { 1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - w * z),        2.0f * (x * z + w * y)        },
        { 2.0f * (x * y + w * z),        1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - w * x)        },
        { 2.0f * (x * z - w * y),        2.0f * (y * z + w * x),        1.0f - 2.0f * (x * x + y * y) }
    };
    f32 s[3] = { g->scale.x, g->scale.y, g->scale.z };
    f32 t[3] = { g->position.x, g->position.y, g->position.z };
    IPLMatrix4x4 m;
    for (u32 row = 0; row < 3; row++)
    {
        for (u32 col = 0; col < 3; col++) m.elements[row][col] = r[row][col] * s[col];
        m.elements[row][3] = t[row];
    }
    m.elements[3][0] = m.elements[3][1] = m.elements[3][2] = 0.0f;
    m.elements[3][3] = 1.0f;
    return m;
}

static void TransformBounds(const IPLMatrix4x4* m, float3 lmin, float3 lmax, float3* outMin, float3* outMax)
{
    float3 mn = { FLT_MAX, FLT_MAX, FLT_MAX }, mx = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
    for (u32 c = 0; c < 8; c++)
    {
        f32 p[3] = { (c & 1) ? lmax.x : lmin.x, (c & 2) ? lmax.y : lmin.y, (c & 4) ? lmax.z : lmin.z };
        f32 w[3];
        for (u32 row = 0; row < 3; row++)
            w[row] = m->elements[row][0] * p[0] + m->elements[row][1] * p[1] + m->elements[row][2] * p[2] + m->elements[row][3];
        mn = F3Min(mn, (float3){ w[0], w[1], w[2] });
        mx = F3Max(mx, (float3){ w[0], w[1], w[2] });
    }
    *outMin = mn;
    *outMax = mx;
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
// Meshes, physics side (geoLock held): lookup or copy, the sub scene is built later on the acoustic thread

static u64 MeshKey(const void* mesh) { return (u64)(uintptr_t)mesh; } // aligned, low bit 0

// odd so it never equals a b3MeshData address, the material depends on the category
static u64 ProxyKey(u32 kind, u64 hash, u32 category)
{
    u64 k = hash ^ ((u64)kind * 0x9E3779B97F4A7C15ull) ^ ((u64)category * 0xC2B2AE3D27D4EB4Full);
    k ^= k >> 29; k *= 0xBF58476D1CE4E5B9ull; k ^= k >> 32;
    return k | 1ull;
}

// physics freed the mesh: forget the address now, a new mesh may reuse it. our copy lives on with its instances
static void ForgetMeshKey(const void* key)
{
    u32 index = MapFind(&gSteam.meshMap, MeshKey(key));
    if (index == UINT32_MAX) return;
    HMErase(&gSteam.meshMap, MeshKey(key));
    gSteam.meshes[index].live = false;
    gSteam.orphans = true;
}

// takes a reference on an existing mesh, UINT32_MAX if there is none
static u32 RefMesh(u64 key)
{
    u32 index = MapFind(&gSteam.meshMap, key);
    if (index != UINT32_MAX) gSteam.meshes[index].refs++;
    return index;
}

// out: mesh index with one reference taken, UINT32_MAX on failure. copy: the data is only valid during the
// physics callback, static proxy data is referenced as is
static u32 CreateMesh(u64 key, const IPLVector3* vertices, u32 numVertices, const IPLTriangle* triangles, u32 numTriangles,
                      u32 category, bool proxy, bool copy)
{
    if (gSteam.numFreeMeshes == 0) { AX_WARN("audio geometry mesh limit reached"); return UINT32_MAX; }
    if (!vertices || !triangles || numTriangles == 0 || numVertices == 0) { AX_WARN("audio geometry mesh has no triangles"); return UINT32_MAX; }

    u32 index = gSteam.freeMeshes[--gSteam.numFreeMeshes];
    GeoMesh* m = &gSteam.meshes[index];
    MemsetZero(m, sizeof(GeoMesh));
    m->vertices  = (IPLVector3*)vertices;
    m->triangles = (IPLTriangle*)triangles;
    if (copy)
    {
        m->vertices  = AllocTLSFArray(IPLVector3, numVertices);
        m->triangles = AllocTLSFArray(IPLTriangle, numTriangles);
        MemCopy(m->vertices, vertices, numVertices * sizeof(IPLVector3));
        MemCopy(m->triangles, triangles, numTriangles * sizeof(IPLTriangle));
    }
    float3 mn = { FLT_MAX, FLT_MAX, FLT_MAX }, mx = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
    for (u32 i = 0; i < numVertices; i++)
    {
        float3 p = { vertices[i].x, vertices[i].y, vertices[i].z };
        mn = F3Min(mn, p);
        mx = F3Max(mx, p);
    }
    m->key           = key;
    m->refs          = 1u;
    m->used          = true;
    m->live          = true;
    m->proxy         = proxy;
    m->ownsData      = copy;
    m->category      = category;
    m->numVertices   = numVertices;
    m->triangleCount = numTriangles;
    m->boundsMin     = mn;
    m->boundsMax     = mx;
    gSteam.numMeshes++;
    gSteam.numProxies   += proxy;
    gSteam.numTriangles += numTriangles;
    gSteam.buildQueue[gSteam.numBuildQueue++] = index;
    HMInsert(&gSteam.meshMap, key, &index);
    return index;
}

static u32 AcquireMesh(const b3MeshData* data, u32 category)
{
    u32 index = RefMesh(MeshKey(data));
    if (index != UINT32_MAX) return index;
    STATIC_ASSERT(sizeof(b3Vec3) == sizeof(IPLVector3), "vertex layout");
    STATIC_ASSERT(sizeof(b3MeshTriangle) == sizeof(IPLTriangle), "triangle layout");
    return CreateMesh(MeshKey(data), (const IPLVector3*)b3GetMeshVertices(data), (u32)Maxs32(data->vertexCount, 0),
                      (const IPLTriangle*)b3GetMeshTriangles(data), (u32)Maxs32(data->triangleCount, 0), category, false, true);
}

// unit icosphere, radius 1. spheres scale it uniformly, capsules stretch it along their axis
static u32 AcquireSphere(u32 category)
{
    u64 key = ProxyKey(GeoProxy_Sphere, 0u, category);
    u32 index = RefMesh(key);
    if (index != UINT32_MAX) return index;
    return CreateMesh(key, gSteam.sphereVertices, gSteam.numSphereVertices, gSteam.sphereTriangles, GEO_ICOSPHERE_TRIANGLES, category, true, false);
}

// cube [-1, 1], boxes scale it by their half extents
static u32 AcquireCube(u32 category)
{
    static const IPLVector3 vertices[8] = {
        { -1, -1, -1 }, { 1, -1, -1 }, { -1, 1, -1 }, { 1, 1, -1 }, { -1, -1, 1 }, { 1, -1, 1 }, { -1, 1, 1 }, { 1, 1, 1 }
    };
    static const IPLTriangle triangles[12] = {
        { { 0, 2, 1 } }, { { 1, 2, 3 } }, { { 4, 5, 6 } }, { { 5, 7, 6 } }, // -z +z
        { { 0, 1, 4 } }, { { 1, 5, 4 } }, { { 2, 6, 3 } }, { { 3, 6, 7 } }, // -y +y
        { { 0, 4, 2 } }, { { 2, 4, 6 } }, { { 1, 3, 5 } }, { { 3, 7, 5 } }  // -x +x
    };
    u64 key = ProxyKey(GeoProxy_Cube, 0u, category);
    u32 index = RefMesh(key);
    if (index != UINT32_MAX) return index;
    return CreateMesh(key, vertices, 8u, triangles, 12u, category, true, false);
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

// general hulls: faces are convex polygons on a half edge structure, fan triangulated. deduplicated by
// box3d's content hash so identical rock hulls share one sub scene
static u32 AcquireHull(const b3HullData* hull, u32 category)
{
    u64 key = ProxyKey(GeoProxy_Hull, hull->hash, category);
    u32 index = RefMesh(key);
    if (index != UINT32_MAX) return index;

    const b3Vec3* points = b3GetHullPoints(hull);
    const b3HullHalfEdge* edges = b3GetHullEdges(hull);
    const b3HullFace* faces = b3GetHullFaces(hull);
    if (!points || !edges || !faces) { AX_WARN("audio geometry hull without topology"); return UINT32_MAX; }

    IPLTriangle triangles[GEO_HULL_MAX_TRIANGLES];
    u32 numTriangles = 0;
    for (s32 f = 0; f < hull->faceCount; f++)
    {
        u32 first = faces[f].edge;
        u32 v0 = edges[first].origin;
        u32 e  = edges[first].next;
        u32 v1 = edges[e].origin;
        for (e = edges[e].next; e != first && numTriangles < GEO_HULL_MAX_TRIANGLES; e = edges[e].next)
        {
            u32 v2 = edges[e].origin;
            triangles[numTriangles++] = (IPLTriangle){ { (IPLint32)v0, (IPLint32)v1, (IPLint32)v2 } };
            v1 = v2;
        }
    }
    return CreateMesh(key, (const IPLVector3*)points, (u32)hull->vertexCount, triangles, numTriangles, category, true, true);
}

// out: mesh index (reference taken) and the shape's local transform inside the body
static u32 AcquireShape(const PhysicsGeometry* g, IPLMatrix4x4* outLocal)
{
    float3 x = { 1, 0, 0 }, y = { 0, 1, 0 }, z = { 0, 0, 1 };
    *outLocal = MakeMatrix(x, y, z, (float3){ 0, 0, 0 });
    switch (g->shapeType)
    {
        case b3_meshShape:
            if (!g->mesh) { AX_WARN("audio geometry mesh shape without data"); return UINT32_MAX; }
            return AcquireMesh(g->mesh, g->category);
        case b3_hullShape:
        {
            if (!g->hull) { AX_WARN("audio geometry hull shape without data"); return UINT32_MAX; }
            if (!IsAxisAlignedBox(g->hull)) return AcquireHull(g->hull, g->category);
            b3Vec3 lo = g->hull->aabb.lowerBound, hi = g->hull->aabb.upperBound;
            float3 half   = { (hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f };
            float3 center = { (hi.x + lo.x) * 0.5f, (hi.y + lo.y) * 0.5f, (hi.z + lo.z) * 0.5f };
            *outLocal = MakeMatrix(F3MulF(x, half.x), F3MulF(y, half.y), F3MulF(z, half.z), center);
            return AcquireCube(g->category);
        }
        case b3_sphereShape:
        {
            f32 r = g->sphere.radius;
            float3 center = { g->sphere.center.x, g->sphere.center.y, g->sphere.center.z };
            *outLocal = MakeMatrix(F3MulF(x, r), F3MulF(y, r), F3MulF(z, r), center);
            return AcquireSphere(g->category);
        }
        case b3_capsuleShape:
        {
            // ellipsoid through the capsule tips: radius r around the axis, half length + r along it
            float3 a = { g->capsule.center1.x, g->capsule.center1.y, g->capsule.center1.z };
            float3 b = { g->capsule.center2.x, g->capsule.center2.y, g->capsule.center2.z };
            f32 r = g->capsule.radius;
            float3 axis = F3Sub(b, a);
            f32 halfLength = F3Len(axis) * 0.5f;
            float3 up = halfLength > 1e-5f ? F3MulF(axis, 0.5f / halfLength) : y;
            float3 side = Absf32(up.y) < 0.9f ? F3NormSafe(F3Cross(up, y)) : F3NormSafe(F3Cross(up, x));
            float3 front = F3Cross(side, up);
            *outLocal = MakeMatrix(F3MulF(side, r), F3MulF(up, halfLength + r), F3MulF(front, r), F3MulF(F3Add(a, b), 0.5f));
            return AcquireSphere(g->category);
        }
        default:
            AX_WARN("audio geometry unsupported shape %u", g->shapeType);
            return UINT32_MAX;
    }
}

// physics meshes stay cached while physics keeps them (bodies are often recreated with the same mesh),
// proxies and freed meshes go away with their last reference
static bool MeshUnused(const GeoMesh* m)
{
    return m->used && m->refs == 0 && (m->proxy || !m->live);
}

// geoLock held. a mesh still in the build queue is not freed, the acoustic thread frees it after its build
static void FreeMesh(u32 index)
{
    GeoMesh* m = &gSteam.meshes[index];
    if (!m->built) return;
    if (m->live) HMErase(&gSteam.meshMap, m->key);
    if (m->staticMesh)
    {
        iplStaticMeshRemove(m->staticMesh, m->subScene);
        iplStaticMeshRelease(&m->staticMesh);
    }
    if (m->subScene) iplSceneRelease(&m->subScene);
    if (m->ownsData && m->vertices)
    {
        DeAllocTLSF(m->vertices);
        DeAllocTLSF(m->triangles);
    }
    gSteam.numTriangles -= m->triangleCount;
    gSteam.numProxies   -= m->proxy;
    gSteam.numMeshes--;
    MemsetZero(m, sizeof(GeoMesh));
    gSteam.freeMeshes[gSteam.numFreeMeshes++] = index;
}

// physics thread, the queued op that held the reference was replaced or dropped
static void DropMeshRef(const GeoOp* op)
{
    if (op->type != GeoOp_Add) return;
    GeoMesh* m = &gSteam.meshes[op->mesh];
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
    gSteam.structural |= event != PhysicsGeometry_Move && event != PhysicsGeometry_MeshFreed;
    switch (event)
    {
        case PhysicsGeometry_Add:
        case PhysicsGeometry_Move:
        {
            IPLMatrix4x4 local;
            u32 mesh = AcquireShape(g, &local);
            if (mesh == UINT32_MAX)
            {
                PushOp(&(GeoOp){ .type = GeoOp_Remove, .body = g->body }); // drop a stale entry of the body
                break;
            }
            IPLMatrix4x4 body = MakeTransform(g);
            GeoOp op = { .type = GeoOp_Add, .mesh = mesh, .body = g->body, .transform = MulMatrix(&body, &local) };
            TransformBounds(&op.transform, gSteam.meshes[mesh].boundsMin, gSteam.meshes[mesh].boundsMax, &op.worldMin, &op.worldMax);
            PushOp(&op);
            break;
        }
        case PhysicsGeometry_Remove:
            PushOp(&(GeoOp){ .type = GeoOp_Remove, .body = g->body });
            break;
        case PhysicsGeometry_MeshFreed:
            ForgetMeshKey(g->mesh); // our copy is released with its last instance
            break;
        case PhysicsGeometry_Clear:
            PushOp(&(GeoOp){ .type = GeoOp_Clear });
            break;
    }
    SDL_UnlockMutex(gSteam.geoLock);
}

//------------------------------------------------------------------------
// Acoustic thread: sub scenes

// no lock held while steam/embree build the bvh (~0.2-1 ms per mesh with embree). the slot's geometry fields
// are immutable until built is set, the physics threads only touch refs/live meanwhile
static void BuildMesh(u32 index)
{
    GeoMesh* m = &gSteam.meshes[index];
    IPLScene subScene = NULL;
    IPLStaticMesh staticMesh = NULL;
    IPLSceneSettings sceneSettings = { .type = gSteam.sceneType, .embreeDevice = gSteam.embree };
    if (iplSceneCreate(gSteam.context, &sceneSettings, &subScene) == IPL_STATUS_SUCCESS)
    {
        s32* materialIndices = CAllocTLSFArray(s32, m->triangleCount); // zeroed, every triangle uses material 0
        IPLMaterial material = *CategoryMaterial(m->category);
        IPLStaticMeshSettings meshSettings;
        meshSettings.numVertices     = (IPLint32)m->numVertices;
        meshSettings.numTriangles    = (IPLint32)m->triangleCount;
        meshSettings.numMaterials    = 1;
        meshSettings.vertices        = m->vertices;
        meshSettings.triangles       = m->triangles;
        meshSettings.materialIndices = materialIndices;
        meshSettings.materials       = &material;
        if (iplStaticMeshCreate(subScene, &meshSettings, &staticMesh) == IPL_STATUS_SUCCESS)
        {
            iplStaticMeshAdd(staticMesh, subScene);
            iplSceneCommit(subScene);
        }
        else
        {
            iplSceneRelease(&subScene);
            AX_WARN("audio geometry static mesh creation failed");
        }
        DeAllocTLSF(materialIndices);
    }
    else AX_WARN("audio geometry sub scene creation failed");

    SDL_LockMutex(gSteam.geoLock);
    m->subScene   = subScene;
    m->staticMesh = staticMesh;
    m->built      = true;
    if (m->ownsData) // steam copied it
    {
        DeAllocTLSF(m->vertices);
        DeAllocTLSF(m->triangles);
    }
    m->vertices  = NULL;
    m->triangles = NULL;
    if (MeshUnused(m)) FreeMesh(index); // every user went away while it was building
    SDL_UnlockMutex(gSteam.geoLock);
}

static void ReleaseMesh(u32 index)
{
    SDL_LockMutex(gSteam.geoLock);
    GeoMesh* m = &gSteam.meshes[index];
    if (m->refs) m->refs--;
    if (MeshUnused(m)) FreeMesh(index);
    SDL_UnlockMutex(gSteam.geoLock);
}

//------------------------------------------------------------------------
// Acoustic thread: instances, editLock held

// steam audio 4.8.1 bug (ValveSoftware/steam-audio#598): embree instances return their geometry id to the scene's
// free list when destroyed but never detach the geometry, so the next instance reuses an occupied id, fails to
// attach and is invisible to rays. removed instances are kept alive here (ids never recycle) until the scene is
// rebuilt from scratch.
static void BuryInstance(IPLInstancedMesh* instance, u32 triangles)
{
    if (!gSteam.embree) { iplInstancedMeshRelease(instance); return; }
    if (gSteam.numGraveyard >= GEO_GRAVEYARD_MAX)
    {
        AX_WARN("audio geometry graveyard full, a later instance may be invisible until the next rebuild");
        iplInstancedMeshRelease(instance);
        return;
    }
    gSteam.graveyard[gSteam.numGraveyard++] = *instance;
    gSteam.buriedTriangles += triangles;
    *instance = NULL;
}

static void EmptyGraveyard(void)
{
    for (u32 i = 0; i < gSteam.numGraveyard; i++) iplInstancedMeshRelease(&gSteam.graveyard[i]);
    gSteam.numGraveyard    = 0;
    gSteam.buriedTriangles = 0;
}

// new top level scene with fresh instances of the live geometry, then the old scene and graveyard go away
static void RebuildScene(void)
{
    u64 begin = SDL_GetPerformanceCounter();
    IPLSceneSettings sceneSettings = { .type = gSteam.sceneType, .embreeDevice = gSteam.embree };
    IPLScene scene = NULL;
    if (iplSceneCreate(gSteam.context, &sceneSettings, &scene) != IPL_STATUS_SUCCESS)
    {
        AX_WARN("audio geometry scene rebuild failed, graveyard kept");
        return;
    }
    const u32* live = (const u32*)gSteam.bodyMap.values;
    for (u32 i = 0; i < HMSize(&gSteam.bodyMap); i++)
    {
        GeoInstance* inst = &gSteam.instances[live[i]];
        IPLInstancedMeshSettings settings = { gSteam.meshes[inst->mesh].subScene, inst->transform };
        IPLInstancedMesh instance = NULL;
        if (iplInstancedMeshCreate(scene, &settings, &instance) != IPL_STATUS_SUCCESS)
        {
            AX_WARN("audio geometry instance recreation failed");
            continue; // keeps the old handle, it is released with the old scene below
        }
        iplInstancedMeshAdd(instance, scene);
        iplInstancedMeshRelease(&inst->instance);
        inst->instance = instance;
    }
    iplSceneCommit(scene);
    iplSimulatorSetScene(gSteam.simulator, scene);
    iplSimulatorCommit(gSteam.simulator);
    EmptyGraveyard();
    iplSceneRelease(&gSteam.scene);
    gSteam.scene = scene;
    gSteam.rebuilds++;
    AX_LOG("audio geometry scene rebuilt, %u instances in %.2f ms", HMSize(&gSteam.bodyMap), ElapsedMs(begin));
}

static void RemoveInstance(u32 index)
{
    GeoInstance* inst = &gSteam.instances[index];
    iplInstancedMeshRemove(inst->instance, gSteam.scene);
    BuryInstance(&inst->instance, gSteam.meshes[inst->mesh].triangleCount);
    HMErase(&gSteam.bodyMap, inst->body);
    ReleaseMesh(inst->mesh);
    inst->used = false;
    gSteam.freeInstances[gSteam.numFreeInstances++] = index;
    gSteam.numInstances--;
    gSteam.dirty = true;
}

// acoustically identical: translation within GEO_MOVE_EPSILON, every scaled axis (column) within GEO_AXIS_EPSILON
// of its length. compared with the transform in the scene, so slow drift is applied once it adds up
static bool TransformNearlyEqual(const IPLMatrix4x4* a, const IPLMatrix4x4* b)
{
    f32 dx = a->elements[0][3] - b->elements[0][3];
    f32 dy = a->elements[1][3] - b->elements[1][3];
    f32 dz = a->elements[2][3] - b->elements[2][3];
    if (dx * dx + dy * dy + dz * dz > GEO_MOVE_EPSILON * GEO_MOVE_EPSILON) return false;
    for (u32 col = 0; col < 3; col++)
    {
        f32 ex = a->elements[0][col] - b->elements[0][col];
        f32 ey = a->elements[1][col] - b->elements[1][col];
        f32 ez = a->elements[2][col] - b->elements[2][col];
        f32 lengthSq = a->elements[0][col] * a->elements[0][col] + a->elements[1][col] * a->elements[1][col] +
                       a->elements[2][col] * a->elements[2][col];
        if (ex * ex + ey * ey + ez * ez > GEO_AXIS_EPSILON * GEO_AXIS_EPSILON * lengthSq) return false;
    }
    return true;
}

static void ApplyAdd(const GeoOp* op)
{
    u32 index = MapFind(&gSteam.bodyMap, op->body);
    if (index != UINT32_MAX && gSteam.instances[index].mesh == op->mesh)
    {
        GeoInstance* inst = &gSteam.instances[index];
        if (TransformNearlyEqual(&inst->transform, &op->transform))
        {
            ReleaseMesh(op->mesh); // the instance keeps its reference, nothing to commit
            gSteam.movesSkipped++;
            return;
        }
        iplInstancedMeshUpdateTransform(inst->instance, gSteam.scene, op->transform);
        inst->transform = op->transform;
        inst->worldMin  = op->worldMin;
        inst->worldMax  = op->worldMax;
        ReleaseMesh(op->mesh); // the instance already holds a reference
        gSteam.dirty = true;
        return;
    }
    if (index != UINT32_MAX) RemoveInstance(index);
    IPLScene subScene = gSteam.meshes[op->mesh].subScene;
    if (!subScene) { ReleaseMesh(op->mesh); return; } // build failed, already warned
    if (gSteam.numFreeInstances == 0) { AX_WARN("audio geometry instance limit reached"); ReleaseMesh(op->mesh); return; }

    IPLInstancedMeshSettings settings = { subScene, op->transform };
    IPLInstancedMesh instance = NULL;
    if (iplInstancedMeshCreate(gSteam.scene, &settings, &instance) != IPL_STATUS_SUCCESS)
    {
        AX_WARN("audio geometry instance creation failed");
        ReleaseMesh(op->mesh);
        return;
    }
    iplInstancedMeshAdd(instance, gSteam.scene);

    index = gSteam.freeInstances[--gSteam.numFreeInstances];
    gSteam.instances[index] = (GeoInstance){ op->body, instance, op->transform, op->worldMin, op->worldMax, op->mesh, true };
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
            // every mesh is forgotten, ops queued after the clear keep theirs alive by reference
            SDL_LockMutex(gSteam.geoLock);
            HMClear(&gSteam.meshMap);
            for (u32 k = 0; k < GEO_MAX_MESHES; k++)
            {
                gSteam.meshes[k].live = false;
                if (MeshUnused(&gSteam.meshes[k])) FreeMesh(k);
            }
            SDL_UnlockMutex(gSteam.geoLock);
            break;
        }
    }
}

//------------------------------------------------------------------------
// Acoustic thread: geometry step

// takes the queued ops and new meshes as one batch (meshes first, so every op finds its sub scene built), then
// applies the ops in slices of GEO_SLICE_MS with a commit after each slice. force: shutdown, no pacing
static void GeometryStep(bool force)
{
    if (gSteam.workCursor >= gSteam.numWork)
    {
        // continuous moves are taken (and committed) at most every GEO_MOVE_DELAY_MS, steam's commit walks every
        // instance whatever moved. an isolated change after a quiet period is taken right away
        u64 now = SDL_GetTicks();
        if (!force && now - gSteam.lastTake < GEO_COMMIT_DELAY_MS) return;
        bool orphans = false;
        SDL_LockMutex(gSteam.geoLock);
        bool structural = gSteam.structural || gSteam.numBuildQueue > 0 || gSteam.orphans;
        bool tooSoon = !force && !structural && now - gSteam.lastTake < GEO_MOVE_DELAY_MS;
        if ((gSteam.numOps == 0 && !structural) || tooSoon)
        {
            SDL_UnlockMutex(gSteam.geoLock);
            return;
        }
        gSteam.structural = false;
        MemCopy(gSteam.work, gSteam.ops, gSteam.numOps * sizeof(GeoOp));
        MemCopy(gSteam.building, gSteam.buildQueue, gSteam.numBuildQueue * sizeof(u32));
        gSteam.numWork       = gSteam.numOps;
        gSteam.numBuilding   = gSteam.numBuildQueue;
        SDL_SetAtomicInt(&gSteam.inFlight, (int)(gSteam.numOps + gSteam.numBuildQueue)); // pending never reads 0 meanwhile
        gSteam.workCursor    = 0;
        gSteam.numOps        = 0;
        gSteam.numBuildQueue = 0;
        HMClear(&gSteam.pendingMap);
        if (gSteam.droppedOps) AX_WARN("audio geometry op queue full, %u changes dropped", gSteam.droppedOps);
        gSteam.droppedOps = 0;
        orphans = gSteam.orphans;
        gSteam.orphans = false;
        SDL_UnlockMutex(gSteam.geoLock);
        gSteam.lastTake = now;

        for (u32 i = 0; i < gSteam.numBuilding; i++) BuildMesh(gSteam.building[i]);
        gSteam.numBuilding = 0;
        if (orphans) // meshes whose last reference went away outside ReleaseMesh (freed by physics, dropped ops)
        {
            SDL_LockMutex(gSteam.geoLock);
            for (u32 k = 0; k < GEO_MAX_MESHES; k++)
                if (MeshUnused(&gSteam.meshes[k])) FreeMesh(k);
            SDL_UnlockMutex(gSteam.geoLock);
        }
    }

    bool rebuild = gSteam.numGraveyard >= GEO_REBUILD_COUNT || gSteam.buriedTriangles >= GEO_REBUILD_TRIS;
    if (gSteam.workCursor >= gSteam.numWork && !rebuild)
    {
        SDL_SetAtomicInt(&gSteam.inFlight, 0); // only meshes were built
        return;
    }

    // steam's commit walks every instance, so it gets slower as the scene grows. the slice is kept at least
    // twice the last commit so a bulk load (world streaming) spends most of the lock time adding instances
    f32 slice = Maxf32(GEO_SLICE_MS, gSteam.commitMs * 2.0f);
    SDL_LockMutex(gSteam.editLock);
    u64 begin = SDL_GetPerformanceCounter();
    while (gSteam.workCursor < gSteam.numWork && (force || ElapsedMs(begin) < slice))
    {
        ApplyOp(&gSteam.work[gSteam.workCursor]);
        gSteam.workCursor++;
    }
    if (rebuild)
    {
        RebuildScene(); // commits the new scene
        gSteam.dirty = false;
    }
    if (gSteam.dirty)
    {
        u64 commitBegin = SDL_GetPerformanceCounter();
        iplSceneCommit(gSteam.scene);
        iplSimulatorCommit(gSteam.simulator);
        gSteam.commitMs = ElapsedMs(commitBegin);
        gSteam.commits++;
        gSteam.dirty = false;
    }
    SDL_SetAtomicInt(&gSteam.sceneInstances, (int)gSteam.numInstances);
    SDL_SetAtomicInt(&gSteam.inFlight, (int)(gSteam.numWork - gSteam.workCursor));
    if (!gSteam.embree && gSteam.numInstances >= GEO_SLOW_TRACER_INSTANCES && !gSteam.warnedSlowTracer)
    {
        // measured: 8000 instances cost ~3 s per reflection run and ~340 ms per occlusion update
        AX_WARN("steam audio without embree: %u acoustic objects, every ray tests every object. expect slow occlusion and reverb",
                gSteam.numInstances);
        gSteam.warnedSlowTracer = true;
    }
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

// unit icosphere: icosahedron subdivided once, 42 vertices 80 triangles
static void BuildIcosphere(void)
{
    const f32 t = 1.618034f;
    float3 base[12] = {
        { -1, t, 0 }, { 1, t, 0 }, { -1, -t, 0 }, { 1, -t, 0 }, { 0, -1, t }, { 0, 1, t },
        { 0, -1, -t }, { 0, 1, -t }, { t, 0, -1 }, { t, 0, 1 }, { -t, 0, -1 }, { -t, 0, 1 }
    };
    static const u8 faces[20][3] = {
        { 0, 11, 5 }, { 0, 5, 1 }, { 0, 1, 7 }, { 0, 7, 10 }, { 0, 10, 11 }, { 1, 5, 9 }, { 5, 11, 4 },
        { 11, 10, 2 }, { 10, 7, 6 }, { 7, 1, 8 }, { 3, 9, 4 }, { 3, 4, 2 }, { 3, 2, 6 }, { 3, 6, 8 },
        { 3, 8, 9 }, { 4, 9, 5 }, { 2, 4, 11 }, { 6, 2, 10 }, { 8, 6, 7 }, { 9, 8, 1 }
    };
    u32 count = 0;
    for (u32 i = 0; i < 12; i++)
    {
        float3 p = F3NormSafe(base[i]);
        gSteam.sphereVertices[count++] = (IPLVector3){ p.x, p.y, p.z };
    }
    u32 numTriangles = 0;
    for (u32 f = 0; f < 20; f++)
    {
        u32 corner[3] = { faces[f][0], faces[f][1], faces[f][2] };
        u32 mid[3];
        for (u32 e = 0; e < 3; e++)
        {
            IPLVector3 a = gSteam.sphereVertices[corner[e]], b = gSteam.sphereVertices[corner[(e + 1) % 3]];
            float3 p = F3NormSafe((float3){ a.x + b.x, a.y + b.y, a.z + b.z }); // commutative, shared edges match exactly
            u32 found = count;
            for (u32 v = 12; v < count; v++)
            {
                IPLVector3 q = gSteam.sphereVertices[v];
                if (q.x == p.x && q.y == p.y && q.z == p.z) { found = v; break; }
            }
            if (found == count) gSteam.sphereVertices[count++] = (IPLVector3){ p.x, p.y, p.z };
            mid[e] = found;
        }
        gSteam.sphereTriangles[numTriangles++] = (IPLTriangle){ { (IPLint32)corner[0], (IPLint32)mid[0], (IPLint32)mid[2] } };
        gSteam.sphereTriangles[numTriangles++] = (IPLTriangle){ { (IPLint32)corner[1], (IPLint32)mid[1], (IPLint32)mid[0] } };
        gSteam.sphereTriangles[numTriangles++] = (IPLTriangle){ { (IPLint32)corner[2], (IPLint32)mid[2], (IPLint32)mid[1] } };
        gSteam.sphereTriangles[numTriangles++] = (IPLTriangle){ { (IPLint32)mid[0], (IPLint32)mid[1], (IPLint32)mid[2] } };
    }
    gSteam.numSphereVertices = count;
}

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
    BuildIcosphere();

    // embree ships inside phonon on x64 desktop builds, everything else falls back to steam's ray tracer
    gSteam.sceneType = IPL_SCENETYPE_DEFAULT;
#if AX_STEAM_EMBREE
    if (iplEmbreeDeviceCreate(context, NULL, &gSteam.embree) == IPL_STATUS_SUCCESS) gSteam.sceneType = IPL_SCENETYPE_EMBREE;
    else { gSteam.embree = NULL; AX_WARN("steam audio: embree unavailable, reflections cost grows with instance count"); }
#endif

    IPLSceneSettings sceneSettings = { .type = gSteam.sceneType, .embreeDevice = gSteam.embree };
    if (iplSceneCreate(context, &sceneSettings, &gSteam.scene) != IPL_STATUS_SUCCESS) {
        AX_WARN("steam audio scene creation failed");
        return false;
    }
    iplSceneCommit(gSteam.scene);

    IPLSimulationSettings sim;
    MemsetZero(&sim, sizeof(sim));
    sim.flags                  = IPL_SIMULATIONFLAGS_DIRECT | IPL_SIMULATIONFLAGS_REFLECTIONS;
    sim.sceneType              = gSteam.sceneType;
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
    EmptyGraveyard();
    if (gSteam.scene)     iplSceneRelease(&gSteam.scene);
    if (gSteam.embree)    iplEmbreeDeviceRelease(&gSteam.embree);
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

    // 1. occlusion and transmission, cheap enough for every frame
    gSteam.directMs = 0.0f;
    if (hasGeometry && frame->occlusion)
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
            SDL_UnlockMutex(gSteam.editLock);

            for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
            {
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
    stats->geometryProxies   = gSteam.numProxies;
    stats->geometryRebuilds  = gSteam.rebuilds;
    stats->geometryPending   = gSteam.numOps + (u32)SDL_GetAtomicInt(&gSteam.inFlight);
    stats->geometryLatencyMs = (f32)SDL_GetAtomicInt(&gSteam.queueUs) * 0.001f;
    stats->directSkipped     = gSteam.skippedDirect;
    stats->geometryCommits   = gSteam.commits;
    stats->geometryMovesSkipped = gSteam.movesSkipped;
    stats->geometryCommitMs  = gSteam.commitMs;
    stats->embree            = gSteam.embree != NULL;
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
