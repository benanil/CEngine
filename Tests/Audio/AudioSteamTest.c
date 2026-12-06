#include "Include/Audio.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Physics.h"
#include <SDL3/SDL.h>
#include <box3d/box3d.h>
#include <box3d/collision.h>

// physics stubs: the test plays the role of Physics.c and raises geometry events itself
static PhysicsGeometryFn gFn;
static void* gUser;
b3WorldId Physics_GetWorld(void) { return b3_nullWorldId; }
void Physics_SetGeometryListener(PhysicsGeometryFn fn, void* user) { gFn = fn; gUser = user; }

static void Emit(PhysicsGeometryEvent ev, u64 body, const b3MeshData* mesh, float3 pos, u32 category)
{
    PhysicsGeometry g = { .body = body, .shapeType = b3_meshShape, .mesh = mesh, .position = pos, .rotation = { 0, 0, 0, 1 }, .scale = { 1, 1, 1 }, .category = category };
    if (gFn) gFn(ev, &g, gUser);
}

static void Run(float seconds, const char* label, AudioHandle a, AudioHandle b)
{
    for (int i = 0; i < (int)(seconds * 100); i++)
    {
        AudioSetListener((float3){ 0, 1.5f, 0 }, (float3){ 0, 0, -1 }, (float3){ 0, 1, 0 });
        AudioUpdate(0.01f);
        SDL_Delay(10);
    }
    AudioStats s; AudioGetStats(&s);
    AudioDebugVoice v[16]; u32 n = AudioDebugVoices(v, 16);
    SDL_LogWarn(0, "[%s] steam %d mix %u refl %u load %.1f%% inst %u tris %u direct %.3fms reflect %.2fms runs %u",
        label, s.steamAudio, s.mixingVoices, s.reflectionVoices, s.mixerLoad * 100, s.geometryInstances, s.geometryTriangles,
        s.directMs, s.reflectionMs, s.reflectionRuns);
    for (u32 i = 0; i < n; i++)
        SDL_LogWarn(0, "   %-14s slot %2d occ %.2f aud %.4f pos %.1f %.1f %.1f", v[i].event, v[i].slot, v[i].occlusion, v[i].audibility,
                    v[i].position.x, v[i].position.y, v[i].position.z);
    (void)a; (void)b;
}

int main(int argc, char** argv)
{
    InitGlobalArena();
    SDL_SetLogPriorities(SDL_LOG_PRIORITY_WARN);
    if (!SDL_Init(0) || !AudioInit()) return 1;
    AudioSetBusVolume(AudioBus_Master, 0.05f, 0.0f); // quiet test

    b3MeshData* room = b3CreateHollowBoxMesh((b3Vec3){ 0, 3, 0 }, (b3Vec3){ 12, 3, 12 });
    b3MeshData* wall = b3CreateBoxMesh((b3Vec3){ 0, 0, 0 }, (b3Vec3){ 0.3f, 4, 4 }, false);
    Emit(PhysicsGeometry_Add, 1, room, (float3){ 0, 0, 0 }, PhysBit_Surface);
    Emit(PhysicsGeometry_Add, 2, wall, (float3){ 5, 1.5f, 0 }, PhysBit_Terrain);

    AudioHandle music   = AudioPlay(AudioEvent("music_forest"));
    AudioHandle blocked = AudioPlay3D(AudioEvent("campfire"), (float3){ 9, 1.5f, 0 });
    AudioHandle clear   = AudioPlay3D(AudioEvent("campfire"), (float3){ -6, 1.5f, 0 });
    Run(2.0f, "room + wall", blocked, clear);

    Emit(PhysicsGeometry_Move, 2, wall, (float3){ 0, 1.5f, 8 }, PhysBit_Terrain); // wall moves out of the way
    Run(1.5f, "wall moved", blocked, clear);

    Emit(PhysicsGeometry_Remove, 2, NULL, (float3){ 0 }, 0);
    Emit(PhysicsGeometry_MeshFreed, 0, wall, (float3){ 0 }, 0);
    Run(0.5f, "wall removed", blocked, clear);

    AudioSetSpatialMode(AudioSpatialMode_Builtin);
    Emit(PhysicsGeometry_Add, 3, b3CreateBoxMesh((b3Vec3){ 0, 0, 0 }, (b3Vec3){ 0.3f, 4, 4 }, false), (float3){ 5, 1.5f, 0 }, PhysBit_Terrain);
    Run(1.0f, "builtin + new wall", blocked, clear);

    // 40 rock hits at once, voice stealing + virtualization
    for (int i = 0; i < 40; i++) AudioPlay3D(AudioEvent("rock_hit"), (float3){ (float)(i % 8) * 3, 1, (float)(i / 8) * -3 });
    AudioSetSpatialMode(AudioSpatialMode_Binaural);
    Run(0.3f, "burst", blocked, clear);

    SDL_LogWarn(0, "music playing %d", AudioIsPlaying(music));
    AudioDestroy();
    SDL_Quit();
    return 0;
}
