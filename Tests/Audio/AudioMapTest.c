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

static void Emit(PhysicsGeometryEvent ev, u64 body, const b3MeshData* mesh, float3 pos)
{
    PhysicsGeometry g = { .body = body, .shapeType = b3_meshShape, .mesh = mesh, .position = pos, .rotation = { 0, 0, 0, 1 }, .scale = { 1, 1, 1 }, .category = PhysBit_Surface };
    if (gFn) gFn(ev, &g, gUser);
}

static float3 gMin[40000], gMax[40000];

// lowest bound of the acoustic geometry, retries while the acoustic thread holds the scene
static f32 MinBoundY(const AudioStats* s)
{
    (void)s;
    for (int attempt = 0; attempt < 100; attempt++)
    {
        u32 n = AudioDebugGeometry(gMin, gMax, 40000);
        if (n == 0) { SDL_Delay(2); continue; }
        f32 lowest = 1e30f;
        for (u32 i = 0; i < n; i++) lowest = gMin[i].y < lowest ? gMin[i].y : lowest;
        return lowest;
    }
    return 1e30f;
}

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

int main(int argc, char** argv)
{
    InitGlobalArena();
    SDL_SetLogPriorities(SDL_LOG_PRIORITY_WARN);
    if (!SDL_Init(0) || !AudioInit()) return 1;
    AudioSetBusVolume(AudioBus_Master, 0.05f, 0.0f);
    AudioSetSpatialMode(AudioSpatialMode_Builtin);

    //---------------- runtime events
    u32 fileEvents = AudioNumEvents();
    CHECK(AudioHasEvent(AudioEvent("rock_hit")), "file event missing");

    AudioEventDesc d = AudioDefaultEventDesc();
    d.clips[0] = "Assets/Audio/Kenney/metalPot1.ogg";
    d.clips[1] = "Assets/Audio/Kenney/creak1.ogg";
    d.numClips = 2;
    d.volume = 0.8f; d.pitchMin = 1.2f; d.pitchMax = 0.5f; // inverted range gets fixed
    AudioEventID pot = AudioRegisterEvent("runtime_pot", &d);
    CHECK(pot == AudioEvent("runtime_pot"), "register id");
    CHECK(AudioNumEvents() == fileEvents + 1, "count after register");
    AudioHandle h = AudioPlay3D(pot, (float3){ 2, 1.5f, -3 });
    CHECK(h != AUDIO_INVALID_HANDLE, "play runtime event");

    // redefine in place: id and count stay, playing handle survives
    d.volume = 0.3f; d.numClips = 1; d.loop = true;
    CHECK(AudioRegisterEvent("runtime_pot", &d) == pot, "redefine id");
    CHECK(AudioNumEvents() == fileEvents + 1, "count after redefine");
    CHECK(AudioIsPlaying(h), "handle after redefine");

    u32 n = AudioRegisterEventsText(
        "# mod sounds\n"
        "event mod_click\nbus ui\nclip Assets/Audio/button-click.wav\nspatial 0\n"
        "event rock_hit\nclip Assets/Audio/Kenney/impactMining_000.ogg\nvolume 0.2\n" // overrides a file event
        "event mod_empty\n");
    CHECK(n == 3, "text count %u", n);
    CHECK(AudioNumEvents() == fileEvents + 3, "count after text %u", AudioNumEvents());
    CHECK(AudioPlay(AudioEvent("mod_click")) != AUDIO_INVALID_HANDLE, "play text event");
    CHECK(AudioPlay(AudioEvent("mod_empty")) == AUDIO_INVALID_HANDLE, "empty event plays nothing");
    CHECK(AudioPlay(AudioEvent("does_not_exist")) == AUDIO_INVALID_HANDLE, "missing event");
    CHECK(AudioRegisterEvent("", &d) == 0u, "empty name rejected");

    Run(10);
    AudioReloadEvents(); // file events redefined in place, runtime ones kept, loop keeps playing
    CHECK(AudioNumEvents() == fileEvents + 3, "count after reload %u", AudioNumEvents());
    CHECK(AudioIsPlaying(h), "loop survives reload");
    AudioStop(h, 0.0f);

    //---------------- geometry maps: 30000 bodies over 200 meshes
    enum { MESHES = 200, BODIES = 30000 };
    static b3MeshData* meshes[MESHES];
    for (int i = 0; i < MESHES; i++) meshes[i] = b3CreateBoxMesh((b3Vec3){ 0, 0, 0 }, (b3Vec3){ 0.5f, 0.5f, 0.5f }, false);
    u64 t0 = SDL_GetPerformanceCounter();
    for (u64 b = 1; b <= BODIES; b++) Emit(PhysicsGeometry_Add, b * 7919u, meshes[b % MESHES], (float3){ (float)(b % 200) * 3.0f, 0, (float)(b / 200) * 3.0f });
    f64 addMs = (f64)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (f64)SDL_GetPerformanceFrequency();
    AudioStats s = Run(10);
    SDL_LogWarn(0, "add %d bodies: events %.2f ms, inst %u meshes %u", BODIES, addMs, s.geometryInstances, s.geometryMeshes);
    CHECK(s.geometryInstances == BODIES && s.geometryMeshes == MESHES, "after add");
    CHECK(AudioDebugGeometry(gMin, gMax, 40000) == BODIES, "debug geometry count");

    // 90000 events in one burst coalesce to 30000 ops, nothing dropped
    t0 = SDL_GetPerformanceCounter();
    for (int pass = 0; pass < 3; pass++)
        for (u64 b = 1; b <= BODIES; b++) Emit(PhysicsGeometry_Move, b * 7919u, meshes[b % MESHES], (float3){ (float)pass, 1, (float)b });
    f64 moveMs = (f64)(SDL_GetPerformanceCounter() - t0) * 1000.0 / (f64)SDL_GetPerformanceFrequency();
    s = Run(10);
    SDL_LogWarn(0, "3x move burst: events %.2f ms", moveMs);
    CHECK(s.geometryInstances == BODIES && s.geometryMeshes == MESHES, "after move burst %u", s.geometryInstances);
    AudioDebugGeometry(gMin, gMax, 40000);
    CHECK(gMin[0].x > 1.0f && gMin[0].x < 3.0f, "latest transform wins %.2f", gMin[0].x);

    // move every other body (in place transform update), remove a third
    for (u64 b = 2; b <= BODIES; b += 2) Emit(PhysicsGeometry_Move, b * 7919u, meshes[b % MESHES], (float3){ 0, 5, 0 });
    for (u64 b = 3; b <= BODIES; b += 3) Emit(PhysicsGeometry_Remove, b * 7919u, NULL, (float3){ 0 });
    s = Run(10);
    u32 expect = BODIES - BODIES / 3;
    CHECK(s.geometryInstances == expect, "after move/remove %u vs %u", s.geometryInstances, expect);
    CHECK(s.geometryMeshes == MESHES, "meshes after move/remove");

    // release mesh 0 while instances use it: audio keeps it alive until the last one is gone, then destroys it
    Emit(PhysicsGeometry_MeshReleased, 0, meshes[0], (float3){ 0 });
    for (u64 b = 1; b <= BODIES; b++) if (b % MESHES == 0) Emit(PhysicsGeometry_Remove, b * 7919u, NULL, (float3){ 0 });
    s = Run(10);
    CHECK(s.geometryMeshes == MESHES - 1, "released mesh destroyed %u", s.geometryMeshes);
    meshes[0] = b3CreateBoxMesh((b3Vec3){ 0, 0, 0 }, (b3Vec3){ 0.5f, 0.5f, 0.5f }, false); // may reuse the address
    Emit(PhysicsGeometry_Add, 99999999u, meshes[0], (float3){ 0 });
    s = Run(10);
    CHECK(s.geometryMeshes == MESHES, "reused address rebuilt %u", s.geometryMeshes);

    Emit(PhysicsGeometry_Clear, 0, NULL, (float3){ 0 });
    s = Run(10);
    CHECK(s.geometryInstances == 0 && s.geometryMeshes == MESHES, "after clear %u %u", s.geometryInstances, s.geometryMeshes);

    // usable again after a clear
    for (u64 b = 1; b <= 100; b++) Emit(PhysicsGeometry_Add, b, meshes[1 + b % 10], (float3){ (float)b, 0, 0 });
    s = Run(10);
    CHECK(s.geometryInstances == 100 && s.geometryMeshes == MESHES, "after re-add %u %u", s.geometryInstances, s.geometryMeshes);

    //---------------- moving bodies: small moves are skipped, continuous moves commit at most every 250 ms
    {
        // 1. jitter below 5 cm: nothing reaches the scene
        u32 skippedBefore = s.geometryMovesSkipped, commitsBefore = s.geometryCommits;
        for (int f = 0; f < 20; f++)
        {
            for (u64 b = 1; b <= 100; b++) Emit(PhysicsGeometry_Move, b, meshes[1 + b % 10], (float3){ (float)b, (f & 1) * 0.01f, 0 });
            Run(1);
        }
        s = Run(5);
        f32 lowest = MinBoundY(&s);
        SDL_LogWarn(0, "jitter: moves skipped %u, commits %u, lowest y %.3f", s.geometryMovesSkipped - skippedBefore,
                    s.geometryCommits - commitsBefore, lowest);
        CHECK(s.geometryMovesSkipped > skippedBefore && s.geometryCommits == commitsBefore, "jitter committed %u", s.geometryCommits - commitsBefore);
        CHECK(lowest > -0.51f && lowest < -0.49f, "jitter moved the scene %.3f", lowest);

        // 2. 100 bodies moving every frame for 2 s: about 8 commits instead of 20 at the old 100 ms pacing
        commitsBefore = s.geometryCommits;
        u64 t0 = SDL_GetTicks();
        f32 y = 0.0f;
        while (SDL_GetTicks() - t0 < 2000)
        {
            y += 0.1f;
            for (u64 b = 1; b <= 100; b++) Emit(PhysicsGeometry_Move, b, meshes[1 + b % 10], (float3){ (float)b, y, 0 });
            AudioSetListener((float3){ 0, 1.5f, 0 }, (float3){ 0, 0, -1 }, (float3){ 0, 1, 0 });
            AudioUpdate(0.016f);
            SDL_Delay(16);
        }
        u32 commits = 0;
        { AudioStats m; AudioGetStats(&m); commits = m.geometryCommits - commitsBefore; }
        s = Run(5);
        lowest = MinBoundY(&s);
        SDL_LogWarn(0, "continuous moves: %u commits in 2 s, last commit %.2f ms, final lowest y %.2f (expected %.2f)",
                    commits, s.geometryCommitMs, lowest, y - 0.5f);
        CHECK(commits >= 4 && commits <= 10, "continuous move commits %u", commits);
        CHECK(lowest > y - 0.51f && lowest < y - 0.49f, "final position not applied %.2f", lowest);
    }

    // everything released after a clear: nothing stays behind
    Emit(PhysicsGeometry_Clear, 0, NULL, (float3){ 0 });
    Run(10);
    for (int i = 0; i < MESHES; i++) Emit(PhysicsGeometry_MeshReleased, 0, meshes[i], (float3){ 0 });
    s = Run(5);
    CHECK(s.geometryMeshes == 0 && s.geometryTriangles == 0, "after release %u %u", s.geometryMeshes, s.geometryTriangles);

    AudioDestroy();
    SDL_LogWarn(0, gFail ? "FAILED %d" : "ALL PASSED", gFail);
    SDL_Quit();
    return gFail;
}
