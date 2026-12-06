#include "Include/Audio.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Physics.h"
#include <SDL3/SDL.h>
#include <box3d/box3d.h>
#include <box3d/collision.h>

// physics stubs: the test plays Physics.c and raises geometry events itself
static PhysicsGeometryFn gFn;
static void* gUser;
b3WorldId Physics_GetWorld(void) { return b3_nullWorldId; }
void Physics_SetGeometryListener(PhysicsGeometryFn fn, void* user) { gFn = fn; gUser = user; }

static int gFail;
#define CHECK(c, ...) do { if (!(c)) { gFail++; SDL_LogError(0, "FAIL " __VA_ARGS__); } } while (0)

static PhysicsGeometry Base(u64 body, float3 pos, u32 type)
{
    PhysicsGeometry g;
    SDL_memset(&g, 0, sizeof(g));
    g.body = body; g.position = pos; g.rotation[3] = 1.0f; g.scale = (float3){ 1, 1, 1 };
    g.shapeType = type; g.category = PhysBit_Foliage;
    return g;
}
static void AddMesh(u64 body, const b3MeshData* m, float3 pos) { PhysicsGeometry g = Base(body, pos, b3_meshShape); g.mesh = m; g.category = PhysBit_Terrain; gFn(PhysicsGeometry_Add, &g, gUser); }
static void AddHull(u64 body, const b3HullData* h, float3 pos)  { PhysicsGeometry g = Base(body, pos, b3_hullShape); g.hull = h; gFn(PhysicsGeometry_Add, &g, gUser); }
static void AddSphere(u64 body, f32 r, float3 pos) { PhysicsGeometry g = Base(body, pos, b3_sphereShape); g.sphere.radius = r; gFn(PhysicsGeometry_Add, &g, gUser); }
static void AddCapsule(u64 body, f32 r, f32 h, float3 pos)
{
    PhysicsGeometry g = Base(body, pos, b3_capsuleShape);
    g.capsule.center1 = (b3Vec3){ 0, r, 0 }; g.capsule.center2 = (b3Vec3){ 0, h - r, 0 }; g.capsule.radius = r;
    gFn(PhysicsGeometry_Add, &g, gUser);
}
static void Remove(u64 body) { PhysicsGeometry g = Base(body, (float3){ 0 }, 0); gFn(PhysicsGeometry_Remove, &g, gUser); }

static AudioStats Run(int frames)
{
    // geometry is applied on the acoustic thread: wait until every change reached the scene (2 quiet checks)
    for (int w = 0, quiet = 0; w < 4000 && quiet < 2; w++)
    {
        AudioStats p; AudioGetStats(&p);
        quiet = p.geometryPending == 0 ? quiet + 1 : 0;
        AudioSetListener((float3){ 0, 1.5f, 0 }, (float3){ 0, 0, -1 }, (float3){ 0, 1, 0 });
        AudioUpdate(0.02f);
        SDL_Delay(25);
    }
    for (int i = 0; i < frames; i++)
    {
        AudioSetListener((float3){ 0, 1.5f, 0 }, (float3){ 0, 0, -1 }, (float3){ 0, 1, 0 });
        AudioUpdate(0.02f);
        SDL_Delay(20);
    }
    AudioStats s; AudioGetStats(&s);
    return s;
}

static f32 OcclusionOf(AudioHandle h)
{
    AudioDebugVoice v[32];
    u32 n = AudioDebugVoices(v, 32);
    for (u32 i = 0; i < n; i++)
        if (v[i].position.x == 0.0f && v[i].position.z == -10.0f) return v[i].occlusion;
    (void)h;
    return -1.0f;
}

static u32 gRng = 12345u;
static f32 Rand01(void) { gRng = gRng * 1664525u + 1013904223u; return (f32)(gRng >> 8) / 16777216.0f; }

static SDL_AtomicInt gLoaderDone;
static f64 gLoaderMs;

static int SDLCALL LoaderThread(void* user)
{
    (void)user;
    u64 t = SDL_GetPerformanceCounter();
    u32 rng = 777u;
    for (u64 i = 0; i < 300; i++)
    {
        b3Vec3 pts[16];
        for (int k = 0; k < 16; k++)
        {
            rng = rng * 1664525u + 1013904223u; f32 a = (f32)(rng >> 8) / 16777216.0f;
            rng = rng * 1664525u + 1013904223u; f32 b = (f32)(rng >> 8) / 16777216.0f;
            rng = rng * 1664525u + 1013904223u; f32 c = (f32)(rng >> 8) / 16777216.0f;
            pts[k] = (b3Vec3){ a * 2, b * 2, c * 2 };
        }
        b3HullData* hull = b3CreateHull(pts, 16, 32);
        if (hull) { AddHull(50000 + i, hull, (float3){ 200, 0, (f32)i }); b3DestroyHull(hull); }
    }
    gLoaderMs = (f64)(SDL_GetPerformanceCounter() - t) * 1000.0 / (f64)SDL_GetPerformanceFrequency();
    SDL_SetAtomicInt(&gLoaderDone, 1);
    return 0;
}

int main(int argc, char** argv)
{
    InitGlobalArena();
    SDL_SetLogPriorities(SDL_LOG_PRIORITY_WARN);
    if (!SDL_Init(0) || !AudioInit()) return 1;
    AudioSetBusVolume(AudioBus_Master, 0.02f, 0.0f);
    AudioStats s; AudioGetStats(&s);
    SDL_LogWarn(0, "ray tracer: %s", s.embree ? "embree" : "steam default");

    //---------------- correctness: each primitive blocks a source 10 m ahead
    AudioHandle src = AudioPlay3D(AudioEvent("campfire"), (float3){ 0, 1.5f, -10 });
    s = Run(15);
    if (argc > 1) // isolated shape: 1 capsule, 2 sphere, 3 capsule rotated, 4 rock
    {
        int which = argv[1][0] - '0';
        b3Vec3 pts[24];
        for (int i = 0; i < 24; i++) pts[i] = (b3Vec3){ (Rand01() - 0.5f) * 5, (Rand01() - 0.5f) * 4, (Rand01() - 0.5f) * 3 };
        if (which == 1) AddCapsule(3, 1.5f, 8.0f, (float3){ 0, -2, -5 });
        if (which == 2) AddSphere(3, 2.0f, (float3){ 0, 1.5f, -5 });
        if (which == 3) { PhysicsGeometry g = Base(3, (float3){ 0, 1.5f, -5 }, b3_capsuleShape); g.capsule.center1 = (b3Vec3){ -3, 0, 0 }; g.capsule.center2 = (b3Vec3){ 3, 0, 0 }; g.capsule.radius = 1.5f; gFn(PhysicsGeometry_Add, &g, gUser); }
        if (which == 4) AddHull(3, b3CreateHull(pts, 24, 64), (float3){ 0, 1.5f, -5 });
        s = Run(20);
        SDL_LogWarn(0, "isolated %d occ %.2f inst %u", which, OcclusionOf(src), s.geometryInstances);
        AudioDestroy();
        return 0;
    }
    CHECK(OcclusionOf(src) > 0.95f, "clear path occ %.2f", OcclusionOf(src));

    b3BoxHull wall = b3MakeOffsetBoxHull(4.0f, 3.0f, 0.3f, (b3Vec3){ 0, 1.5f, 0 });
    AddHull(1, &wall.base, (float3){ 0, 0, -5 });
    s = Run(15);
    CHECK(OcclusionOf(src) < 0.05f, "box hull wall occ %.2f", OcclusionOf(src));
    CHECK(s.geometryProxies == 1 && s.geometryInstances == 1, "box proxy %u %u", s.geometryProxies, s.geometryInstances);
    Remove(1);

    AddSphere(2, 2.0f, (float3){ 0, 1.5f, -5 });
    s = Run(15);
    CHECK(OcclusionOf(src) < 0.3f, "sphere occ %.2f", OcclusionOf(src));
    Remove(2);

    AddCapsule(3, 1.5f, 8.0f, (float3){ 0, -2, -5 }); // vertical trunk
    s = Run(15);
    CHECK(OcclusionOf(src) < 0.3f, "capsule occ %.2f", OcclusionOf(src));
    Remove(3);

    b3Vec3 rockPoints[24];
    for (int i = 0; i < 24; i++) rockPoints[i] = (b3Vec3){ (Rand01() - 0.5f) * 5, (Rand01() - 0.5f) * 4, (Rand01() - 0.5f) * 3 };
    b3HullData* rock = b3CreateHull(rockPoints, 24, 64);
    CHECK(rock != NULL, "hull build");
    AddHull(4, rock, (float3){ 0, 1.5f, -5 });
    s = Run(15);
    CHECK(OcclusionOf(src) < 0.3f, "rock hull occ %.2f", OcclusionOf(src));
    Remove(4);
    s = Run(15);
    CHECK(OcclusionOf(src) > 0.95f, "after removals occ %.2f", OcclusionOf(src));
    CHECK(s.geometryInstances == 0 && s.geometryProxies == 0 && s.geometryMeshes == 0, "proxies released %u %u %u", s.geometryInstances, s.geometryProxies, s.geometryMeshes);

    //---------------- dynamic primitive: first seen through a Move event (no Add), rolls into the path, leaves
    {
        PhysicsGeometry g = Base(7, (float3){ 6, 1.5f, -5 }, b3_sphereShape);
        g.sphere.radius = 2.0f;
        gFn(PhysicsGeometry_Move, &g, gUser);
        s = Run(15);
        CHECK(s.geometryInstances == 1 && OcclusionOf(src) > 0.95f, "dynamic sphere aside inst %u occ %.2f", s.geometryInstances, OcclusionOf(src));
        g.position = (float3){ 0, 1.5f, -5 }; // rolled in front of the source
        gFn(PhysicsGeometry_Move, &g, gUser);
        s = Run(15);
        CHECK(OcclusionOf(src) < 0.3f, "dynamic sphere in path occ %.2f", OcclusionOf(src));
        Remove(7);
        s = Run(15);
        CHECK(s.geometryInstances == 0 && OcclusionOf(src) > 0.95f, "dynamic sphere removed inst %u occ %.2f", s.geometryInstances, OcclusionOf(src));
    }

    //---------------- dedupe: 300 spheres + capsules share one icosphere, 300 boxes one cube, 300 copies of a rock one hull
    for (u64 i = 0; i < 300; i++)
    {
        b3BoxHull box = b3MakeOffsetBoxHull(0.5f + (f32)i * 0.01f, 1, 1, (b3Vec3){ 0, 0, 0 });
        AddSphere(100 + i, 0.5f + (f32)i * 0.01f, (float3){ 50, 0, (f32)i });
        AddCapsule(1000 + i, 0.4f, 6, (float3){ 60, 0, (f32)i });
        AddHull(2000 + i, &box.base, (float3){ 70, 0, (f32)i });
        AddHull(3000 + i, rock, (float3){ 80, 0, (f32)i });
    }
    s = Run(10);
    CHECK(s.geometryInstances == 1200 && s.geometryMeshes == 3 && s.geometryProxies == 3, "dedupe inst %u meshes %u proxies %u", s.geometryInstances, s.geometryMeshes, s.geometryProxies);
    for (u64 i = 0; i < 300; i++) { Remove(100 + i); Remove(1000 + i); Remove(2000 + i); Remove(3000 + i); }
    s = Run(10);
    CHECK(s.geometryInstances == 0 && s.geometryMeshes == 0, "dedupe cleanup %u %u", s.geometryInstances, s.geometryMeshes);

    //---------------- churn: 6000 removed instances force a rebuild, the wall toggles must stay correct throughout
    u32 rebuildsBefore = s.geometryRebuilds;
    for (int round = 0; round < 6; round++)
    {
        for (u64 i = 0; i < 1000; i++) AddSphere(5000 + i, 0.5f, (float3){ 100, 0, (f32)i });
        AddHull(1, &wall.base, (float3){ 0, 0, -5 });
        s = Run(12);
        CHECK(OcclusionOf(src) < 0.05f, "churn %d wall occ %.2f", round, OcclusionOf(src));
        for (u64 i = 0; i < 1000; i++) Remove(5000 + i);
        Remove(1);
        s = Run(12);
        CHECK(OcclusionOf(src) > 0.95f, "churn %d clear occ %.2f", round, OcclusionOf(src));
    }
    SDL_LogWarn(0, "churn rebuilds %u", s.geometryRebuilds - rebuildsBefore);
    CHECK(!s.embree || s.geometryRebuilds > rebuildsBefore, "no rebuild after churn");

    //---------------- stall: a loader thread builds 300 unique hulls while the game thread keeps updating
    {
        SDL_Thread* loader = SDL_CreateThread(LoaderThread, "loader", NULL);
        f64 worst = 0.0;
        while (!SDL_GetAtomicInt(&gLoaderDone))
        {
            u64 t = SDL_GetPerformanceCounter();
            AudioSetListener((float3){ 0, 1.5f, 0 }, (float3){ 0, 0, -1 }, (float3){ 0, 1, 0 });
            AudioUpdate(0.016f);
            f64 ms = (f64)(SDL_GetPerformanceCounter() - t) * 1000.0 / (f64)SDL_GetPerformanceFrequency();
            if (ms > worst) worst = ms;
            SDL_Delay(4);
        }
        SDL_WaitThread(loader, NULL);
        s = Run(15);
        SDL_LogWarn(0, "loader: 300 unique hulls in %.1f ms, worst game thread AudioUpdate %.2f ms, inst %u meshes %u",
                    gLoaderMs, worst, s.geometryInstances, s.geometryMeshes);
        CHECK(s.geometryInstances == 300 && s.geometryMeshes == 300, "loader result %u %u", s.geometryInstances, s.geometryMeshes);
        CHECK(worst < 5.0, "game thread stalled %.2f ms", worst);
        for (u64 i = 0; i < 300; i++) Remove(50000 + i);
        s = Run(15);
        CHECK(s.geometryInstances == 0 && s.geometryMeshes == 0, "loader cleanup %u %u", s.geometryInstances, s.geometryMeshes);
    }

    //---------------- benchmark: forest. terrain grid + rocks + trunks + boulders + crates, 16 reflecting sources
    b3MeshData* terrain = b3CreateGridMesh(100, 100, 3.0f, 1, false); // 300 m, 20000 triangles
    AddMesh(5, terrain, (float3){ -150, 0, -150 });
    b3HullData* rocks[16];
    for (int r = 0; r < 16; r++)
    {
        for (int i = 0; i < 24; i++) rockPoints[i] = (b3Vec3){ (Rand01() - 0.5f) * 3, Rand01() * 2, (Rand01() - 0.5f) * 3 };
        rocks[r] = b3CreateHull(rockPoints, 24, 32);
    }
    u64 body = 10000;
    for (int i = 0; i < 3000; i++) AddHull(body++, rocks[i & 15], (float3){ (Rand01() - 0.5f) * 280, 0, (Rand01() - 0.5f) * 280 });
    for (int i = 0; i < 3000; i++) AddCapsule(body++, 0.3f + Rand01() * 0.4f, 12, (float3){ (Rand01() - 0.5f) * 280, 0, (Rand01() - 0.5f) * 280 });
    for (int i = 0; i < 1000; i++) AddSphere(body++, 0.5f + Rand01() * 2, (float3){ (Rand01() - 0.5f) * 280, 0, (Rand01() - 0.5f) * 280 });
    for (int i = 0; i < 1000; i++)
    {
        b3BoxHull box = b3MakeOffsetBoxHull(0.5f + Rand01(), 0.5f + Rand01(), 0.5f + Rand01(), (b3Vec3){ 0, 0.5f, 0 });
        AddHull(body++, &box.base, (float3){ (Rand01() - 0.5f) * 280, 0, (Rand01() - 0.5f) * 280 });
    }
    {
        u64 t0 = SDL_GetPerformanceCounter();
        f64 worst = 0.0;
        for (int w = 0, quiet = 0; w < 4000 && quiet < 2; w++)
        {
            AudioStats p; AudioGetStats(&p);
            quiet = p.geometryPending == 0 ? quiet + 1 : 0;
            u64 t = SDL_GetPerformanceCounter();
            AudioSetListener((float3){ 0, 1.5f, 0 }, (float3){ 0, 0, -1 }, (float3){ 0, 1, 0 });
            AudioUpdate(0.016f);
            f64 ms = (f64)(SDL_GetPerformanceCounter() - t) * 1000.0 / (f64)SDL_GetPerformanceFrequency();
            if (ms > worst) worst = ms;
            SDL_Delay(16);
        }
        f64 total = (f64)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (f64)SDL_GetPerformanceFrequency();
        s = Run(1);
        SDL_LogWarn(0, "forest load: scene complete after %.0f ms, worst game thread AudioUpdate %.2f ms, occlusion frames skipped %u",
                    total, worst, s.directSkipped);
        CHECK(worst < 5.0, "forest load stalled the game thread %.2f ms", worst);
    }
    for (int i = 0; i < 16; i++) AudioPlay3D(AudioEvent("campfire"), (float3){ (Rand01() - 0.5f) * 40, 1, (Rand01() - 0.5f) * 40 });

    u32 rays[5] = { 2048, 1024, 64, 1024, 1024 }, bounces[5] = { 8, 4, 1, 4, 4 }, srcs[5] = { 16, 16, 16, 8, 4 };
    f32 dur[5] = { 1.0f, 1.0f, 1.0f, 0.5f, 0.5f };
    for (int q = 0; q < (s.embree ? 5 : 1); q++)
    {
        AudioSettings* set = AudioGetSettings();
        set->reflectionRays = rays[q]; set->reflectionBounces = bounces[q]; set->reflectionInterval = 0.05f;
        set->reflectionDuration = dur[q]; set->reflectionSources = srcs[q];
        AudioApplySettings();
        Run(10);
        f32 sum = 0, mx = 0; u32 n = 0, lastRuns = 0;
        for (int f = 0; f < 400 && n < (s.embree ? 20u : 3u); f++)
        {
            s = Run(1);
            if (s.reflectionRuns != lastRuns) { lastRuns = s.reflectionRuns; sum += s.reflectionMs; mx = s.reflectionMs > mx ? s.reflectionMs : mx; n++; }
        }
        SDL_LogWarn(0, "forest inst %u | rays %4u bounces %u ir %.1fs sources %2u: reflection avg %6.2f ms max %6.2f ms (%u runs), refl voices %u, direct %.3f ms, mixer %.1f%%",
                    s.geometryInstances, rays[q], bounces[q], (double)dur[q], srcs[q], n ? sum / n : 0.0f, mx, n, s.reflectionVoices, s.directMs, s.mixerLoad * 100.0f);
    }

    AudioDestroy();
    SDL_LogWarn(0, gFail ? "FAILED %d" : "ALL PASSED", gFail);
    SDL_Quit();
    return gFail;
}
