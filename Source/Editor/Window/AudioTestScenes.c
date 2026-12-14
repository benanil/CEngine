//------------------------------------------------------------------------
// Audio test scenes: procedural layouts built from the unit primitives at runtime, nothing is written to disk.
// the button replaces the active scene, places the sounds and moves the camera to the start.
//   AudioOcclusion  one blocker type per sound: box wall, sphere boulder, doorway, capsule pillars
//   AudioRooms      reverb inside a room with a door, a sealed bunker, a corridor
//   AudioDynamic    dynamic spheres roll down a ramp across a sound, a box stack, falling capsule logs
//   AudioForest     stress: ~2400 static capsule trunks, sphere rocks and crates, 8 campfires
// colliders: boxes are box hulls, spheres/capsules their primitive shape, so the acoustic scene sees exactly
// what physics sees. no object is scaled beyond 10 m: floors and long walls are tiled. walk/fly around with the listener and watch the emitter gizmos (green clear, red blocked).
#include "../EditorInternal.h"
#include "Include/Scene.h"
#include "Include/Physics.h"
#include "Include/AssetManager.h"
#include "Include/Camera.h"
#include "Math/Quaternion.h"
#include "Math/Math.h"
#include "Include/Algorithm.h"

#define TEST_MAX_SOUNDS 32
#define TEST_MAX_SCALE  10.0f // engine limit for an object's scale, larger boxes are tiled

extern Camera g_Camera;

typedef struct TestBuilder_
{
    Scene*          scene;
    u32             cube, sphere, capsule;
    AudioSceneSound sounds[TEST_MAX_SOUNDS];
    u32             numSounds;
    u32             numBodies;
    u32             rng;
} TestBuilder;

static f32 Rand01(TestBuilder* b)
{
    b->rng = b->rng * 1664525u + 1013904223u;
    return (f32)(b->rng >> 8) / 16777216.0f;
}

static f32 RandRange(TestBuilder* b, f32 mn, f32 mx)
{
    return mn + (mx - mn) * Rand01(b);
}

// unit cube: 1 m edge, unit sphere: 1 m radius, unit capsule: radius 1, 1.8 m middle (3.8 m tall)
static void Spawn(TestBuilder* b, u32 bundle, float3 position, v128f rotation, float3 scale, b3ShapeType shape, b3BodyType type)
{
    SpawnResult result = Scene_Spawn(b->scene, bundle, F3toV128(position), rotation, F3toV128(scale), EntityFlags_ColliderEnabled);
    if (!result.sparse) { AX_WARN("audio test scene: spawn failed"); return; }
    Entity* entity = &b->scene->surfaceSet.entities[result.sparse->id];
    if (shape != b3_meshShape) Entity_SetPhysicsShapeAuto(b->scene, entity, shape);
    if (type != b3_staticBody) Entity_SetPhysicsBodyType(b->scene, entity, type);
    b->numBodies++;
}

// axis aligned box, split into equal tiles when an axis exceeds TEST_MAX_SCALE (an 80 m floor is 8x8 tiles)
static u32 TileCount(f32 size) // tiles of at most TEST_MAX_SCALE, 10 -> 1, 12 -> 2, 80 -> 8
{
    return Maxu32(1u, (u32)Floorf32((size - 0.001f) / TEST_MAX_SCALE) + 1u);
}

static void Box(TestBuilder* b, float3 center, float3 size, b3BodyType type)
{
    u32 nx = TileCount(size.x);
    u32 ny = TileCount(size.y);
    u32 nz = TileCount(size.z);
    float3 tile = { size.x / (f32)nx, size.y / (f32)ny, size.z / (f32)nz };
    float3 first = F3Sub(center, F3MulF(F3Sub(size, tile), 0.5f));
    for (u32 x = 0; x < nx; x++)
        for (u32 y = 0; y < ny; y++)
            for (u32 z = 0; z < nz; z++)
            {
                float3 p = { first.x + tile.x * (f32)x, first.y + tile.y * (f32)y, first.z + tile.z * (f32)z };
                Spawn(b, b->cube, p, QIdentity(), tile, b3_hullShape, type);
            }
}

static void Sound(TestBuilder* b, const char* event, float3 position)
{
    if (b->numSounds >= TEST_MAX_SOUNDS) { AX_WARN("audio test scene: too many sounds"); return; }
    AudioSceneSound* s = &b->sounds[b->numSounds++];
    StringCopy(event, s->event, sizeof(s->event));
    s->position = position;
}

static bool Begin(TestBuilder* b, f32 floorSize)
{
    MemsetZero(b, sizeof(TestBuilder));
    b->rng   = 0x1234567u;
    b->scene = EditorNewScene();
    if (!b->scene) { AX_WARN("audio test scene: no scene"); return false; }
    b->cube    = Scene_AddRuntimeBundle(b->scene, GetUnitCube(), GetPrimitiveName(MeshType_Cube));
    b->sphere  = Scene_AddRuntimeBundle(b->scene, GetUnitSphere(), GetPrimitiveName(MeshType_Sphere));
    b->capsule = Scene_AddRuntimeBundle(b->scene, GetUnitCapsule(), GetPrimitiveName(MeshType_Capsule));
    Box(b, (float3){ 0.0f, -0.5f, 0.0f }, (float3){ floorSize, 1.0f, floorSize }, b3_staticBody);
    return true;
}

// nothing is saved: the scene lives in memory until another one is opened (save it from the editor to keep it)
static void Finish(TestBuilder* b, const char* name, float3 listener, f32 yaw)
{
    AudioSceneSounds_Set(b->sounds, b->numSounds, &listener, yaw, -5.0f);
    AX_LOG("audio test scene %s: %u bodies, %u sounds", name, b->numBodies, b->numSounds);
}

//------------------------------------------------------------------------
// Scenes, listener starts at +z looking at -z

static void BuildOcclusion(void)
{
    TestBuilder b;
    if (!Begin(&b, 80.0f)) return;
    // center: box wall
    Box(&b, (float3){ 0.0f, 2.0f, -4.0f }, (float3){ 8.0f, 4.0f, 0.5f }, b3_staticBody);
    Sound(&b, "campfire", (float3){ 0.0f, 1.0f, -8.0f });
    // left: sphere boulder
    Spawn(&b, b.sphere, (float3){ -12.0f, 2.0f, -4.0f }, QIdentity(), (float3){ 2.0f, 2.0f, 2.0f }, b3_sphereShape, b3_staticBody);
    Sound(&b, "rock_hit", (float3){ -12.0f, 1.0f, -8.0f });
    // right: doorway, 2 m gap at x = 12
    Box(&b, (float3){ 9.0f, 2.0f, -4.0f }, (float3){ 4.0f, 4.0f, 0.5f }, b3_staticBody);
    Box(&b, (float3){ 15.0f, 2.0f, -4.0f }, (float3){ 4.0f, 4.0f, 0.5f }, b3_staticBody);
    Sound(&b, "metal_pot", (float3){ 12.0f, 1.0f, -8.0f });
    // far left: capsule pillars with gaps, partial occlusion
    for (u32 i = 0; i < 5; i++)
        Spawn(&b, b.capsule, (float3){ -26.0f + (f32)i * 1.5f, 1.9f, -4.0f }, QIdentity(), (float3){ 0.4f, 1.0f, 0.4f }, b3_capsuleShape, b3_staticBody);
    Sound(&b, "creak", (float3){ -23.0f, 1.0f, -8.0f });
    // far right: thin vs thick wall side by side
    Box(&b, (float3){ 24.0f, 2.0f, -4.0f }, (float3){ 4.0f, 4.0f, 0.1f }, b3_staticBody);
    Box(&b, (float3){ 29.0f, 2.0f, -4.0f }, (float3){ 4.0f, 4.0f, 2.0f }, b3_staticBody);
    Sound(&b, "wood_hit", (float3){ 24.0f, 1.0f, -8.0f });
    Sound(&b, "wood_hit", (float3){ 29.0f, 1.0f, -8.0f });
    Finish(&b, "AudioOcclusion", (float3){ 0.0f, 1.7f, 14.0f }, -90.0f);
}

// walls of an axis aligned box room, door: gap of doorWidth in the +z wall (0 = sealed)
static void Room(TestBuilder* b, float3 center, float3 size, f32 doorWidth)
{
    const f32 t = 0.5f;
    f32 hx = size.x * 0.5f, hy = size.y * 0.5f, hz = size.z * 0.5f;
    Box(b, (float3){ center.x, center.y, center.z - hz }, (float3){ size.x, size.y, t }, b3_staticBody);              // back
    Box(b, (float3){ center.x - hx, center.y, center.z }, (float3){ t, size.y, size.z }, b3_staticBody);              // left
    Box(b, (float3){ center.x + hx, center.y, center.z }, (float3){ t, size.y, size.z }, b3_staticBody);              // right
    Box(b, (float3){ center.x, center.y + hy + t * 0.5f, center.z }, (float3){ size.x + t, t, size.z + t }, b3_staticBody); // ceiling
    if (doorWidth <= 0.0f)
    {
        Box(b, (float3){ center.x, center.y, center.z + hz }, (float3){ size.x, size.y, t }, b3_staticBody);
        return;
    }
    f32 piece = (size.x - doorWidth) * 0.5f;
    Box(b, (float3){ center.x - hx + piece * 0.5f, center.y, center.z + hz }, (float3){ piece, size.y, t }, b3_staticBody);
    Box(b, (float3){ center.x + hx - piece * 0.5f, center.y, center.z + hz }, (float3){ piece, size.y, t }, b3_staticBody);
}

static void BuildRooms(void)
{
    TestBuilder b;
    if (!Begin(&b, 80.0f)) return;
    // big room with a 2 m door facing the listener: reverb inside, sound leaks through the door
    Room(&b, (float3){ 0.0f, 2.5f, 0.0f }, (float3){ 12.0f, 5.0f, 12.0f }, 2.0f);
    Sound(&b, "campfire", (float3){ 0.0f, 1.0f, -2.0f });
    // sealed bunker: transmission through walls only
    Room(&b, (float3){ 18.0f, 2.0f, 0.0f }, (float3){ 6.0f, 4.0f, 6.0f }, 0.0f);
    Sound(&b, "creak", (float3){ 18.0f, 1.0f, 0.0f });
    // corridor, sound at the far end
    Box(&b, (float3){ -12.0f, 2.0f, -2.0f }, (float3){ 0.5f, 4.0f, 24.0f }, b3_staticBody);
    Box(&b, (float3){ -16.0f, 2.0f, -2.0f }, (float3){ 0.5f, 4.0f, 24.0f }, b3_staticBody);
    Sound(&b, "metal_pot", (float3){ -14.0f, 1.0f, -12.0f });
    // open field reference, no geometry around it
    Sound(&b, "wood_hit", (float3){ 30.0f, 1.0f, -10.0f });
    Finish(&b, "AudioRooms", (float3){ 0.0f, 1.7f, 16.0f }, -90.0f);
}

static void BuildDynamic(void)
{
    TestBuilder b;
    if (!Begin(&b, 80.0f)) return;
    // ramp sloping down toward +x, spheres roll across the line between listener and campfire (x = 0)
    // two 8 m segments along the slope, one 16 m box would exceed the 10 m scale limit
    const f32 slope = -12.0f * MATH_DegToRad;
    v128f ramp = QFromAxisAngle((float3){ 0.0f, 0.0f, 1.0f }, slope);
    float3 along = { Cos(slope) * 4.0f, Sin(slope) * 4.0f, 0.0f };
    float3 rampCenter = { -12.0f, 2.0f, -5.0f };
    Spawn(&b, b.cube, F3Sub(rampCenter, along), ramp, (float3){ 8.0f, 0.5f, 4.0f }, b3_hullShape, b3_staticBody);
    Spawn(&b, b.cube, F3Add(rampCenter, along), ramp, (float3){ 8.0f, 0.5f, 4.0f }, b3_hullShape, b3_staticBody);
    for (u32 i = 0; i < 5; i++)
        Spawn(&b, b.sphere, (float3){ -18.0f + (f32)i * 2.2f, 6.0f + (f32)i * 0.5f, -5.0f }, QIdentity(),
              (float3){ 1.0f, 1.0f, 1.0f }, b3_sphereShape, b3_dynamicBody);
    Sound(&b, "campfire", (float3){ 0.0f, 1.0f, -10.0f });
    // stack of dynamic boxes in front of a sound: a wall while asleep
    for (u32 y = 0; y < 3; y++)
        for (u32 x = 0; x < 3; x++)
            Box(&b, (float3){ 9.0f + (f32)x * 1.05f, 0.5f + (f32)y * 1.02f, -6.0f }, (float3){ 1.0f, 1.0f, 1.0f }, b3_dynamicBody);
    Sound(&b, "wood_hit", (float3){ 10.0f, 1.0f, -10.0f });
    // capsule logs dropped across the path of a third sound
    v128f lying = QFromAxisAngle((float3){ 0.0f, 0.0f, 1.0f }, 90.0f * MATH_DegToRad);
    for (u32 i = 0; i < 3; i++)
        Spawn(&b, b.capsule, (float3){ -8.0f, 4.0f + (f32)i * 1.5f, 4.0f }, lying, (float3){ 0.4f, 1.0f, 0.4f }, b3_capsuleShape, b3_dynamicBody);
    Sound(&b, "creak", (float3){ -8.0f, 1.0f, 0.0f });
    Finish(&b, "AudioDynamic", (float3){ 0.0f, 1.7f, 12.0f }, -90.0f);
}

static void BuildForest(void)
{
    TestBuilder b;
    if (!Begin(&b, 160.0f)) return;
    const f32 half = 75.0f;
    for (u32 i = 0; i < 1500; i++)
    {
        f32 x = RandRange(&b, -half, half), z = RandRange(&b, -half, half);
        if (x * x + z * z < 16.0f) continue; // keep the start clear
        f32 radius = RandRange(&b, 0.25f, 0.5f), height = RandRange(&b, 1.5f, 2.6f); // y scale, unit capsule is 3.8 m: 5.7-9.9 m
        Spawn(&b, b.capsule, (float3){ x, 1.9f * height, z }, QIdentity(), (float3){ radius, height, radius }, b3_capsuleShape, b3_staticBody);
    }
    for (u32 i = 0; i < 600; i++)
    {
        f32 x = RandRange(&b, -half, half), z = RandRange(&b, -half, half);
        if (x * x + z * z < 16.0f) continue;
        f32 radius = RandRange(&b, 0.4f, 1.6f);
        Spawn(&b, b.sphere, (float3){ x, radius * 0.6f, z }, QIdentity(), (float3){ radius, radius, radius }, b3_sphereShape, b3_staticBody);
    }
    for (u32 i = 0; i < 300; i++)
    {
        f32 x = RandRange(&b, -half, half), z = RandRange(&b, -half, half);
        if (x * x + z * z < 16.0f) continue;
        f32 s = RandRange(&b, 0.6f, 1.5f);
        v128f rot = QFromAxisAngle((float3){ 0.0f, 1.0f, 0.0f }, RandRange(&b, 0.0f, MATH_TwoPI));
        Spawn(&b, b.cube, (float3){ x, s * 0.5f, z }, rot, (float3){ s, s, s }, b3_hullShape, b3_staticBody);
    }
    for (u32 i = 0; i < 8; i++)
    {
        f32 angle = (f32)i * (MATH_TwoPI / 8.0f);
        f32 distance = 12.0f + (f32)i * 6.0f;
        Sound(&b, "campfire", (float3){ Cos(angle) * distance, 1.0f, Sin(angle) * distance });
    }
    Finish(&b, "AudioForest", (float3){ 0.0f, 1.7f, 0.0f }, -90.0f);
}

//------------------------------------------------------------------------
// UI, Audio window Tests section

void AudioTestScenesUI(void)
{
    UIText("Replaces the active scene with a generated one, not saved (unsaved changes are lost).");
    Clay_Dimensions size = { 200.0f, 26.0f };
    CLAY(CLAY_ID("AudioTestScenesRow0"), {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30.0f) }, .childGap = 8, .layoutDirection = CLAY_LEFT_TO_RIGHT }
    }) {
        if (UIButton("Occlusion", size, false)) BuildOcclusion();
        if (UIButton("Rooms / reverb", size, false)) BuildRooms();
    }
    CLAY(CLAY_ID("AudioTestScenesRow1"), {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30.0f) }, .childGap = 8, .layoutDirection = CLAY_LEFT_TO_RIGHT }
    }) {
        if (UIButton("Dynamic bodies", size, false)) BuildDynamic();
        if (UIButton("Forest (stress)", size, false)) BuildForest();
    }
}
