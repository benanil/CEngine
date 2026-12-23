//------------------------------------------------------------------------
// Particles window: a generated showcase scene for the compute particle system, nothing is saved.
// stations along x: campfire, torch, explosion (repeats), fountain, magic swirl, snow.
// every effect is a small set of ParticleEmitters fed from rates, fire and explosions drive point lights.
#include "../EditorInternal.h"
#include "Include/Particles.h"
#include "Include/Audio.h"
#include "Include/Rendering.h"
#include "Include/Scene.h"
#include "Include/AssetManager.h"
#include "Include/Camera.h"
#include "Include/Platform.h"
#include "Include/Random.h"
#include "Math/Quaternion.h"
#include "Math/Math.h"

#define DEMO_MAX_EMITTERS 24u
#define DEMO_MAX_LIGHTS   8u
#define DEMO_EXPLOSION_PERIOD 3.5f


typedef struct DemoEmitter_
{
    ParticleEmitter emitter;
    f32             rate;        // particles per second
    f32             accumulator;
    u32             station;
} DemoEmitter;

typedef struct DemoLight_
{
    LightHandle light;
    f32    baseIntensity;
    f32    flicker;     // 0 steady, 1 strong
    u32    station;
} DemoLight;

typedef enum DemoStation_
{
    Station_Campfire,
    Station_Torch,
    Station_Explosion,
    Station_Fountain,
    Station_Magic,
    Station_Snow,
    Station_Waterfall,
    Station_Flipbook,
    Station_Soft,
    Station_Count
} DemoStation;

static const char* const stationNames[Station_Count] = {
    "Campfire", "Torch", "Explosion", "Fountain", "Magic", "Snow", "Waterfall", "Flipbook", "Soft test"
};
static const f32 stationX[Station_Count] = { -15.0f, -9.0f, -1.0f, 7.0f, 14.0f, 22.0f, 31.0f, -22.0f, 39.0f };

// one sound per station. gap 0 = looping sound for as long as the station is on, otherwise a one shot every
// minGap..maxGap seconds (the explosion plays from Explode). offset is the height above the station position.
// no water clip ships with the project, so water plinks are the debris clips pitched up
typedef struct StationSound_
{
    const char* event;
    f32 minGap, maxGap;
    f32 height;
    f32 forward; // meters along z from the station position
} StationSound;

static const StationSound stationSounds[Station_Count] = {
    [Station_Campfire]  = { "demo_campfire",  0.0f, 0.0f, 0.6f, 0.0f },
    [Station_Torch]     = { "demo_torch",     0.0f, 0.0f, 1.8f, 0.0f },
    [Station_Explosion] = { NULL,             0.0f, 0.0f, 0.0f, 0.0f },
    [Station_Fountain]  = { "demo_water",     0.08f, 0.3f, 0.7f, 0.0f },
    [Station_Magic]     = { "demo_chime",     0.5f, 1.4f, 1.6f, 0.0f },
    [Station_Snow]      = { "demo_wind",      0.0f, 0.0f, 4.0f, 0.0f },
    [Station_Waterfall] = { "demo_water",     0.05f, 0.2f, 0.5f, 3.0f },
    [Station_Flipbook]  = { "demo_burst",     0.4f, 0.4f, 1.6f, 0.0f },
    [Station_Soft]      = { NULL,             0.0f, 0.0f, 0.0f, 0.0f },
};

static const char gDemoSoundEvents[] =
    "event demo_campfire\nbus ambient\nclip Assets/Audio/Ambient/Fire.ogg\nloop 1\nvolume 1\ndistance 1 35\nfadeIn 0.5\n"
    "event demo_torch\nbus ambient\nclip Assets/Audio/Ambient/Fire.ogg\nloop 1\nvolume 0.5\npitch 1.2 1.2\ndistance 1 18\nfadeIn 0.5\n"
    "event demo_wind\nbus ambient\nclip Assets/Audio/Ambient/ForestAmbience.mp3\nloop 1\nvolume 0.35\ndistance 3 40\nfadeIn 1\n"
    "event demo_water\nbus sfx\nclip Assets/Audio/Kenney/footstep00.ogg\nclip Assets/Audio/Kenney/footstep01.ogg\nclip Assets/Audio/Kenney/footstep02.ogg\n"
    "volume 0.3\npitch 1.7 2.3\ndistance 1 22\nmaxInstances 6\nocclusion 0\n"
    "event demo_chime\nbus sfx\nclip Assets/Audio/Kenney/metalPot1.ogg\nvolume 0.35\npitch 1.6 2.4\ndistance 1 28\nmaxInstances 4\n"
    "event demo_burst\nbus sfx\nclip Assets/Audio/SwordSlash.wav\nvolume 0.35\npitch 0.5 0.7\ndistance 1 30\nmaxInstances 3\nocclusion 0\n"
    "event demo_boom\nbus sfx\nclip Assets/Audio/Kenney/impactSoft_heavy_000.ogg\nclip Assets/Audio/Kenney/impactSoft_heavy_001.ogg\n"
    "clip Assets/Audio/Kenney/impactSoft_heavy_002.ogg\nvolume 1\npitch 0.4 0.5\ndistance 6 140\npriority 220\nmaxInstances 2\n";

static struct
{
    Scene*      scene;
    DemoEmitter emitters[DEMO_MAX_EMITTERS];
    DemoLight   lights[DEMO_MAX_LIGHTS];
    u32         numEmitters;
    u32         numLights;
    bool        stationOn[Station_Count];
    AudioHandle soundHandle[Station_Count];
    f32         soundTimer[Station_Count];
    bool        sound;
    u32         rng;
    f32         time;
    f32         explosionTimer;
    f32         explosionFlash;
    u32         explosionLight;
    bool        active;
    bool        open;
} gDemo;

static f32 Rand01(void)
{
    gDemo.rng = gDemo.rng * 1664525u + 1013904223u;
    return (f32)(gDemo.rng >> 8) / 16777216.0f;
}

static void SetColor(f32* out, f32 r, f32 g, f32 b, f32 a)
{
    out[0] = r; out[1] = g; out[2] = b; out[3] = a;
}

static DemoEmitter* AddEmitter(DemoStation station, f32 rate, const ParticleEmitter* emitter)
{
    if (gDemo.numEmitters >= DEMO_MAX_EMITTERS) { AX_WARN("particle demo: too many emitters"); return NULL; }
    DemoEmitter* e = &gDemo.emitters[gDemo.numEmitters++];
    *e = (DemoEmitter){ .emitter = *emitter, .rate = rate, .station = station };
    return e;
}

static void AddLight(Scene* scene, DemoStation station, float3 position, f32 radius, f32 intensity, f32 flicker, f32 r, f32 g, f32 b)
{
    if (gDemo.numLights >= DEMO_MAX_LIGHTS) return;
    LightGPU newLight;
    LightGPU* light = &newLight;
    MemsetZero(light, sizeof(*light));
    light->positionRadius[0] = position.x;
    light->positionRadius[1] = position.y;
    light->positionRadius[2] = position.z;
    light->positionRadius[3] = radius;
    f32 color[3] = { r, g, b };
    f32 directionCone[4] = { 0.0f, -1.0f, 0.0f, 0.0f };
    LightGPU_SetDirectionCone(light, directionCone);
    LightGPU_SetColor3(light, color);
    LightGPU_SetIntensity(light, intensity);
    light->type = LightType_Point;
    light->shadowIndex = LIGHT_SHADOW_INDEX_INVALID;
    LightHandle handle = Scene_AddLight(scene, light);
    if (handle) gDemo.lights[gDemo.numLights++] = (DemoLight){ handle, intensity, flicker, station };
}

//------------------------------------------------------------------------
// effects

static void BuildCampfire(float3 p)
{
    ParticleEmitter flame = ParticleEmitterDefault();
    flame.position = (float3){ p.x, p.y + 0.15f, p.z };
    flame.coneAngle = 0.25f;
    flame.speedMin = 0.8f; flame.speedMax = 1.8f;
    flame.lifeMin = 0.5f;  flame.lifeMax = 0.9f;
    flame.sizeStart = 0.55f; flame.sizeEnd = 0.05f;
    flame.sizeJitter = 0.35f;
    flame.radius = 0.25f;
    SetColor(flame.colorStart, 1.0f, 0.55f, 0.12f, 0.9f);
    SetColor(flame.colorEnd, 0.9f, 0.1f, 0.02f, 0.0f);
    flame.gravity = -0.12f; // hot air rises
    flame.drag = 0.8f;
    flame.emissive = 3.0f;
    flame.spin = 2.0f;
    flame.texture = ParticleTex_Dissolve;
    flame.frames = PARTICLE_DISSOLVE_FRAMES;
    flame.flags = PARTICLE_FLAG_ADDITIVE;
    AddEmitter(Station_Campfire, 160.0f, &flame);

    ParticleEmitter core = flame;
    core.sizeStart = 0.3f; core.sizeEnd = 0.02f;
    core.lifeMin = 0.3f; core.lifeMax = 0.5f;
    core.radius = 0.1f;
    SetColor(core.colorStart, 1.0f, 0.9f, 0.5f, 1.0f);
    SetColor(core.colorEnd, 1.0f, 0.45f, 0.1f, 0.0f);
    core.emissive = 4.0f;
    core.texture = ParticleTex_CircleSoft;
    core.frames = 1u; // copied from the flame
    AddEmitter(Station_Campfire, 70.0f, &core);

    ParticleEmitter embers = ParticleEmitterDefault();
    embers.position = (float3){ p.x, p.y + 0.4f, p.z };
    embers.coneAngle = 0.7f;
    embers.speedMin = 0.8f; embers.speedMax = 2.6f;
    embers.lifeMin = 1.2f; embers.lifeMax = 2.8f;
    embers.sizeStart = 0.04f; embers.sizeEnd = 0.01f;
    embers.sizeJitter = 0.5f;
    embers.radius = 0.2f;
    SetColor(embers.colorStart, 1.0f, 0.6f, 0.15f, 1.0f);
    SetColor(embers.colorEnd, 1.0f, 0.15f, 0.02f, 0.0f);
    embers.gravity = -0.15f;
    embers.drag = 0.4f;
    embers.emissive = 5.0f;
    embers.spin = 0.0f;
    embers.texture = ParticleTex_Sparkle;
    embers.flags = PARTICLE_FLAG_ADDITIVE | PARTICLE_FLAG_COLLIDE;
    embers.bounce = 0.3f;
    AddEmitter(Station_Campfire, 14.0f, &embers);

    ParticleEmitter smoke = ParticleEmitterDefault();
    smoke.position = (float3){ p.x, p.y + 1.1f, p.z };
    smoke.coneAngle = 0.3f;
    smoke.speedMin = 0.6f; smoke.speedMax = 1.2f;
    smoke.lifeMin = 3.0f; smoke.lifeMax = 4.5f;
    smoke.sizeStart = 0.5f; smoke.sizeEnd = 3.2f;
    smoke.radius = 0.25f;
    SetColor(smoke.colorStart, 0.22f, 0.21f, 0.2f, 0.35f);
    SetColor(smoke.colorEnd, 0.4f, 0.4f, 0.4f, 0.0f);
    smoke.gravity = -0.08f;
    smoke.drag = 0.5f;
    smoke.spin = 0.6f;
    smoke.texture = ParticleTex_Dissolve;
    smoke.frames = PARTICLE_DISSOLVE_FRAMES;
    AddEmitter(Station_Campfire, 22.0f, &smoke);

    AddLight(gDemo.scene, Station_Campfire, (float3){ p.x, p.y + 1.0f, p.z }, 14.0f, 30.0f, 0.35f, 1.0f, 0.5f, 0.2f);
}

static void BuildTorch(float3 p)
{
    ParticleEmitter flame = ParticleEmitterDefault();
    flame.position = (float3){ p.x, p.y + 1.75f, p.z };
    flame.coneAngle = 0.15f;
    flame.speedMin = 0.5f; flame.speedMax = 1.0f;
    flame.lifeMin = 0.35f; flame.lifeMax = 0.6f;
    flame.sizeStart = 0.32f; flame.sizeEnd = 0.03f;
    flame.radius = 0.06f;
    SetColor(flame.colorStart, 1.0f, 0.78f, 0.25f, 0.9f);
    SetColor(flame.colorEnd, 0.95f, 0.3f, 0.05f, 0.0f);
    flame.gravity = -0.1f;
    flame.emissive = 3.5f;
    flame.flags = PARTICLE_FLAG_ADDITIVE;
    AddEmitter(Station_Torch, 90.0f, &flame);

    ParticleEmitter smoke = ParticleEmitterDefault();
    smoke.position = (float3){ p.x, p.y + 2.1f, p.z };
    smoke.coneAngle = 0.2f;
    smoke.speedMin = 0.5f; smoke.speedMax = 0.9f;
    smoke.lifeMin = 2.0f; smoke.lifeMax = 3.0f;
    smoke.sizeStart = 0.2f; smoke.sizeEnd = 1.4f;
    SetColor(smoke.colorStart, 0.15f, 0.15f, 0.16f, 0.25f);
    SetColor(smoke.colorEnd, 0.3f, 0.3f, 0.3f, 0.0f);
    smoke.gravity = -0.06f;
    smoke.texture = ParticleTex_Puff;
    AddEmitter(Station_Torch, 10.0f, &smoke);

    AddLight(gDemo.scene, Station_Torch, (float3){ p.x, p.y + 2.0f, p.z }, 9.0f, 16.0f, 0.5f, 1.0f, 0.6f, 0.2f);
}

static void BuildFountain(float3 p)
{
    ParticleEmitter jet = ParticleEmitterDefault();
    jet.position = (float3){ p.x, p.y + 0.9f, p.z };
    jet.coneAngle = 0.18f;
    jet.speedMin = 5.5f; jet.speedMax = 7.5f;
    jet.lifeMin = 1.6f; jet.lifeMax = 2.0f;
    jet.sizeStart = 0.09f; jet.sizeEnd = 0.07f;
    jet.sizeJitter = 0.4f;
    jet.radius = 0.05f;
    SetColor(jet.colorStart, 0.55f, 0.75f, 1.0f, 0.8f);
    SetColor(jet.colorEnd, 0.7f, 0.85f, 1.0f, 0.5f);
    jet.gravity = 1.0f;
    jet.drag = 0.05f;
    jet.emissive = 1.2f;
    jet.spin = 0.0f;
    jet.flags = PARTICLE_FLAG_COLLIDE | PARTICLE_FLAG_STRETCH;
    jet.stretch = 0.02f;
    jet.texture = ParticleTex_Streak;
    jet.bounce = 0.12f;
    jet.friction = 0.9f;
    AddEmitter(Station_Fountain, 500.0f, &jet);

    ParticleEmitter mist = ParticleEmitterDefault();
    mist.position = (float3){ p.x, p.y + 0.9f, p.z };
    mist.direction = (float3){ 0.0f, 1.0f, 0.0f };
    mist.coneAngle = 1.4f;
    mist.speedMin = 0.1f; mist.speedMax = 0.6f;
    mist.lifeMin = 1.0f; mist.lifeMax = 2.0f;
    mist.sizeStart = 0.4f; mist.sizeEnd = 1.6f;
    mist.radius = 0.8f;
    SetColor(mist.colorStart, 0.8f, 0.9f, 1.0f, 0.12f);
    SetColor(mist.colorEnd, 0.8f, 0.9f, 1.0f, 0.0f);
    mist.gravity = 0.0f;
    AddEmitter(Station_Fountain, 18.0f, &mist);
}

static void BuildMagic(float3 p)
{
    ParticleEmitter orb = ParticleEmitterDefault();
    orb.position = (float3){ p.x, p.y + 1.6f, p.z };
    orb.coneAngle = MATH_PI;
    orb.speedMin = 0.2f; orb.speedMax = 1.2f;
    orb.lifeMin = 0.8f; orb.lifeMax = 1.6f;
    orb.sizeStart = 0.14f; orb.sizeEnd = 0.0f;
    orb.sizeJitter = 0.4f;
    orb.radius = 0.5f;
    SetColor(orb.colorStart, 0.7f, 0.3f, 1.0f, 1.0f);
    SetColor(orb.colorEnd, 0.1f, 0.8f, 1.0f, 0.0f);
    orb.gravity = -0.05f;
    orb.drag = 1.2f;
    orb.emissive = 4.0f;
    orb.spin = 3.0f;
    orb.texture = ParticleTex_Star4;
    orb.flags = PARTICLE_FLAG_ADDITIVE;
    AddEmitter(Station_Magic, 120.0f, &orb);

    ParticleEmitter glow = orb;
    glow.speedMin = 0.0f; glow.speedMax = 0.1f;
    glow.lifeMin = 0.6f; glow.lifeMax = 0.9f;
    glow.sizeStart = 1.2f; glow.sizeEnd = 0.8f;
    glow.radius = 0.1f;
    SetColor(glow.colorStart, 0.5f, 0.2f, 1.0f, 0.12f);
    SetColor(glow.colorEnd, 0.2f, 0.5f, 1.0f, 0.0f);
    glow.emissive = 2.0f;
    glow.texture = ParticleTex_RadialGradient;
    AddEmitter(Station_Magic, 14.0f, &glow);

    AddLight(gDemo.scene, Station_Magic, (float3){ p.x, p.y + 1.6f, p.z }, 10.0f, 18.0f, 0.2f, 0.6f, 0.4f, 1.0f);
}

static void BuildSnow(float3 p)
{
    ParticleEmitter snow = ParticleEmitterDefault();
    snow.position = (float3){ p.x, p.y + 9.0f, p.z };
    snow.direction = (float3){ 0.0f, -1.0f, 0.0f };
    snow.coneAngle = 0.35f;
    snow.speedMin = 0.1f; snow.speedMax = 0.5f;
    snow.lifeMin = 7.0f; snow.lifeMax = 9.0f;
    snow.sizeStart = 0.07f; snow.sizeEnd = 0.07f;
    snow.sizeJitter = 0.5f;
    snow.radius = 5.0f;
    SetColor(snow.colorStart, 0.95f, 0.97f, 1.0f, 0.0f);
    SetColor(snow.colorEnd, 0.95f, 0.97f, 1.0f, 0.9f);
    snow.gravity = 0.12f;
    snow.drag = 0.6f; // terminal velocity ~ 0.2 g / drag
    snow.emissive = 1.2f;
    snow.spin = 1.5f;
    snow.texture = ParticleTex_Star5;
    snow.flags = PARTICLE_FLAG_COLLIDE;
    snow.bounce = 0.0f;
    AddEmitter(Station_Snow, 180.0f, &snow);
}

// custom flipbook made at runtime and packed with Particles_AddFlipbook: a 16 frame energy burst, an expanding
// ring with a spiky flash that fades. shows both a single play over the life and several loops
#define FLIP_COLUMNS 8u
#define FLIP_ROWS    2u
#define FLIP_FRAME   32u
static u8 gFlipbookId = PARTICLE_TEXTURE_INVALID;

static void MakeBurstFlipbook(void)
{
    if (gFlipbookId != PARTICLE_TEXTURE_INVALID) return; // the atlas keeps it across scene rebuilds
    const u32 sheetWidth = FLIP_COLUMNS * FLIP_FRAME, sheetHeight = FLIP_ROWS * FLIP_FRAME;
    static u8 sheet[FLIP_COLUMNS * FLIP_FRAME * FLIP_ROWS * FLIP_FRAME];
    const u32 frames = FLIP_COLUMNS * FLIP_ROWS;
    for (u32 frame = 0; frame < frames; frame++)
    {
        f32 t = (f32)frame / (f32)(frames - 1u);
        u32 column = frame % FLIP_COLUMNS, row = frame / FLIP_COLUMNS;
        f32 ringRadius = 0.15f + 0.8f * t;
        f32 thickness = 0.03f + 0.14f * (1.0f - 0.6f * t);
        f32 fade = Powf(1.0f - t, 0.8f);
        f32 flashSize = 0.5f * (1.0f - t) + 0.05f;
        for (u32 py = 0; py < FLIP_FRAME; py++)
            for (u32 px = 0; px < FLIP_FRAME; px++)
            {
                f32 x = ((f32)px + 0.5f) * (2.0f / (f32)FLIP_FRAME) - 1.0f;
                f32 y = ((f32)py + 0.5f) * (2.0f / (f32)FLIP_FRAME) - 1.0f;
                f32 r = Sqrtf(x * x + y * y);
                f32 ring = (1.0f - SmoothStep(0.0f, thickness, Absf32(r - ringRadius))) * fade;
                f32 flash = Saturatef32(1.0f - r / flashSize);
                f32 spikes = Powf(Absf32(Cos(4.0f * ATan2(y, x))), 6.0f) * Saturatef32(1.0f - r) * (1.0f - t);
                f32 v = (ring + flash * flash + spikes * 0.7f) * (1.0f - SmoothStep(0.85f, 1.0f, r));
                sheet[(row * FLIP_FRAME + py) * sheetWidth + column * FLIP_FRAME + px] = (u8)(Saturatef32(v) * 255.0f + 0.5f);
            }
    }
    gFlipbookId = Particles_AddFlipbook(sheet, sheetWidth, sheetHeight, FLIP_COLUMNS, FLIP_ROWS);
}

static void BuildFlipbook(float3 p)
{
    MakeBurstFlipbook();
    if (gFlipbookId == PARTICLE_TEXTURE_INVALID) return;

    // plays the sheet once over the particle life, a burst every 0.4 s
    ParticleEmitter burst = ParticleEmitterDefault();
    burst.position = (float3){ p.x, p.y + 1.6f, p.z };
    burst.coneAngle = 0.0f;
    burst.speedMin = burst.speedMax = 0.0f;
    burst.lifeMin = burst.lifeMax = 1.1f;
    burst.sizeStart = 2.4f; burst.sizeEnd = 2.8f;
    burst.sizeJitter = 0.15f;
    burst.radius = 0.2f;
    SetColor(burst.colorStart, 1.0f, 0.75f, 0.4f, 1.0f);
    SetColor(burst.colorEnd, 1.0f, 0.4f, 0.1f, 0.6f);
    burst.gravity = 0.0f; burst.drag = 0.0f; burst.spin = 0.0f;
    burst.emissive = 3.0f;
    burst.texture = gFlipbookId;
    burst.frames = FLIP_COLUMNS * FLIP_ROWS;
    burst.flipbookCycles = 1.0f;
    burst.flags = PARTICLE_FLAG_ADDITIVE;
    AddEmitter(Station_Flipbook, 2.5f, &burst);

    // the same sheet played three times over a longer life, smaller and scattered, drifting up
    ParticleEmitter loop = burst;
    loop.coneAngle = 0.3f;
    loop.speedMin = 0.3f; loop.speedMax = 0.8f;
    loop.lifeMin = loop.lifeMax = 2.4f;
    loop.sizeStart = 1.0f; loop.sizeEnd = 1.2f;
    loop.radius = 1.0f;
    SetColor(loop.colorStart, 0.4f, 0.7f, 1.0f, 1.0f);
    SetColor(loop.colorEnd, 0.6f, 0.4f, 1.0f, 0.5f);
    loop.gravity = -0.05f;
    loop.flipbookCycles = 3.0f;
    AddEmitter(Station_Flipbook, 2.0f, &loop);

    AddLight(gDemo.scene, Station_Flipbook, (float3){ p.x, p.y + 1.6f, p.z }, 10.0f, 14.0f, 0.4f, 1.0f, 0.6f, 0.3f);
}

// soft particle test: big stationary quads cut through a wall and the floor. with soft particles off the
// quad shows a hard straight line where it meets the geometry, on it fades out smoothly toward the surface.
// toggle with the checkbox in the window, and walk around the wall: the quads face the camera, so the seam
// changes with the view angle
static void BuildSoft(float3 p)
{
    float3 wall = { p.x, 0.0f, p.z - 1.5f };

    // grey smoke blobs sunk halfway into the wall
    ParticleEmitter smoke = ParticleEmitterDefault();
    smoke.position = (float3){ wall.x - 1.6f, 1.3f, wall.z };
    smoke.coneAngle = 0.0f;
    smoke.speedMin = smoke.speedMax = 0.0f;
    smoke.lifeMin = smoke.lifeMax = 4.0f;
    smoke.sizeStart = 2.6f; smoke.sizeEnd = 2.6f;
    smoke.sizeJitter = 0.0f;
    smoke.radius = 0.0f;
    SetColor(smoke.colorStart, 0.9f, 0.85f, 0.8f, 0.9f);
    SetColor(smoke.colorEnd, 0.9f, 0.85f, 0.8f, 0.9f);
    smoke.gravity = 0.0f; smoke.drag = 0.0f; smoke.spin = 0.0f;
    smoke.texture = ParticleTex_Puff;
    AddEmitter(Station_Soft, 1.0f, &smoke);

    // fully opaque quad: the hardest seam
    ParticleEmitter slab = smoke;
    slab.position = (float3){ wall.x + 1.6f, 1.3f, wall.z };
    slab.texture = ParticleTex_Square;
    slab.sizeStart = slab.sizeEnd = 2.0f;
    SetColor(slab.colorStart, 0.9f, 0.3f, 0.2f, 0.9f);
    SetColor(slab.colorEnd, 0.9f, 0.3f, 0.2f, 0.9f);
    AddEmitter(Station_Soft, 1.0f, &slab);

    // additive glow disc lying half under the floor
    ParticleEmitter glow = smoke;
    glow.position = (float3){ p.x, 0.0f, p.z + 1.2f };
    glow.texture = ParticleTex_RadialGradient;
    glow.sizeStart = glow.sizeEnd = 3.6f;
    glow.emissive = 2.0f;
    glow.flags = PARTICLE_FLAG_ADDITIVE;
    SetColor(glow.colorStart, 0.2f, 0.8f, 1.0f, 1.0f);
    SetColor(glow.colorEnd, 0.2f, 0.8f, 1.0f, 1.0f);
    AddEmitter(Station_Soft, 1.0f, &glow);
}

// water poured onto a staircase: every step is geometry the droplets have to bounce off
// of through the depth buffer, a good check of normals, thickness and the resting threshold
static void BuildWaterfall(float3 p)
{
    ParticleEmitter pour = ParticleEmitterDefault();
    pour.position = (float3){ p.x, 3.5f, p.z + 0.3f };
    pour.direction = (float3){ 0.0f, 0.1f, 1.0f };
    pour.coneAngle = 0.28f;
    pour.speedMin = 2.0f; pour.speedMax = 3.2f;
    pour.lifeMin = 6.0f; pour.lifeMax = 9.0f;
    pour.sizeStart = 0.09f; pour.sizeEnd = 0.07f;
    pour.sizeJitter = 0.4f;
    pour.radius = 0.04f;
    SetColor(pour.colorStart, 0.5f, 0.72f, 1.0f, 0.85f);
    SetColor(pour.colorEnd, 0.7f, 0.85f, 1.0f, 0.4f);
    pour.gravity = 0.75f;
    pour.drag = 0.05f;
    pour.emissive = 1.3f;
    pour.spin = 0.0f;
    pour.flags = PARTICLE_FLAG_COLLIDE | PARTICLE_FLAG_STRETCH;
    pour.stretch = 0.025f;
    pour.texture = ParticleTex_Streak;
    pour.bounce = 0.3f;
    pour.friction = 0.985f; // water keeps sliding along the steps
    AddEmitter(Station_Waterfall, 420.0f, &pour);

    // wide sheet from the lip, spread across the step width
    ParticleEmitter sheet = pour;
    sheet.radius = 0.9f;
    sheet.speedMin = 0.6f; sheet.speedMax = 1.2f;
    sheet.sizeStart = 0.06f; sheet.sizeEnd = 0.05f;
    sheet.bounce = 0.2f;
    AddEmitter(Station_Waterfall, 260.0f, &sheet);

    ParticleEmitter mist = ParticleEmitterDefault();
    mist.position = (float3){ p.x, 0.5f, p.z + 6.2f };
    mist.coneAngle = 1.2f;
    mist.speedMin = 0.1f; mist.speedMax = 0.5f;
    mist.lifeMin = 1.0f; mist.lifeMax = 2.0f;
    mist.sizeStart = 0.4f; mist.sizeEnd = 1.5f;
    mist.radius = 1.2f;
    SetColor(mist.colorStart, 0.85f, 0.92f, 1.0f, 0.1f);
    SetColor(mist.colorEnd, 0.85f, 0.92f, 1.0f, 0.0f);
    mist.gravity = -0.02f;
    AddEmitter(Station_Waterfall, 12.0f, &mist);
}

static void Explode(float3 p)
{
    float3 up = { 0.0f, 1.0f, 0.0f };

    ParticleEmitter fire = ParticleEmitterDefault();
    fire.position = (float3){ p.x, p.y + 0.8f, p.z };
    fire.direction = up;
    fire.count = 260u;
    fire.coneAngle = MATH_PI;
    fire.speedMin = 1.0f; fire.speedMax = 7.0f;
    fire.lifeMin = 0.5f; fire.lifeMax = 1.1f;
    fire.sizeStart = 0.9f; fire.sizeEnd = 0.2f;
    fire.sizeJitter = 0.4f;
    fire.radius = 0.4f;
    SetColor(fire.colorStart, 1.0f, 0.65f, 0.2f, 1.0f);
    SetColor(fire.colorEnd, 0.8f, 0.1f, 0.02f, 0.0f);
    fire.gravity = -0.1f;
    fire.drag = 3.0f;
    fire.emissive = 4.0f;
    fire.texture = ParticleTex_Dissolve;
    fire.frames = PARTICLE_DISSOLVE_FRAMES;
    fire.flags = PARTICLE_FLAG_ADDITIVE;
    Particles_Emit(&fire);

    ParticleEmitter sparks = ParticleEmitterDefault();
    sparks.position = fire.position;
    sparks.direction = up;
    sparks.count = 400u;
    sparks.coneAngle = 1.3f;
    sparks.speedMin = 6.0f; sparks.speedMax = 16.0f;
    sparks.lifeMin = 0.8f; sparks.lifeMax = 2.0f;
    sparks.sizeStart = 0.07f; sparks.sizeEnd = 0.02f;
    sparks.sizeJitter = 0.5f;
    sparks.radius = 0.2f;
    SetColor(sparks.colorStart, 1.0f, 0.85f, 0.4f, 1.0f);
    SetColor(sparks.colorEnd, 1.0f, 0.25f, 0.05f, 0.0f);
    sparks.gravity = 1.0f;
    sparks.drag = 0.4f;
    sparks.emissive = 6.0f;
    sparks.spin = 0.0f;
    sparks.texture = ParticleTex_Streak;
    sparks.flags = PARTICLE_FLAG_ADDITIVE | PARTICLE_FLAG_COLLIDE | PARTICLE_FLAG_STRETCH;
    sparks.stretch = 0.03f;
    sparks.bounce = 0.45f;
    Particles_Emit(&sparks);

    ParticleEmitter smoke = ParticleEmitterDefault();
    smoke.position = (float3){ p.x, p.y + 1.2f, p.z };
    smoke.direction = up;
    smoke.count = 140u;
    smoke.coneAngle = 1.0f;
    smoke.speedMin = 0.8f; smoke.speedMax = 4.0f;
    smoke.lifeMin = 3.0f; smoke.lifeMax = 5.0f;
    smoke.sizeStart = 1.0f; smoke.sizeEnd = 5.0f;
    smoke.radius = 0.6f;
    SetColor(smoke.colorStart, 0.12f, 0.11f, 0.1f, 0.6f);
    SetColor(smoke.colorEnd, 0.35f, 0.35f, 0.35f, 0.0f);
    smoke.gravity = -0.15f;
    smoke.drag = 1.2f;
    smoke.spin = 0.8f;
    smoke.texture = ParticleTex_Dissolve;
    smoke.frames = PARTICLE_DISSOLVE_FRAMES;
    Particles_Emit(&smoke);

    // dust ring spreading along the ground
    ParticleEmitter dust = ParticleEmitterDefault();
    dust.position = (float3){ p.x, p.y + 0.2f, p.z };
    dust.direction = up;
    dust.count = 120u;
    dust.coneAngle = 1.55f;
    dust.speedMin = 4.0f; dust.speedMax = 9.0f;
    dust.lifeMin = 1.2f; dust.lifeMax = 2.2f;
    dust.sizeStart = 0.6f; dust.sizeEnd = 2.4f;
    dust.radius = 0.3f;
    SetColor(dust.colorStart, 0.5f, 0.45f, 0.38f, 0.35f);
    SetColor(dust.colorEnd, 0.5f, 0.45f, 0.38f, 0.0f);
    dust.gravity = 0.0f;
    dust.drag = 2.5f;
    dust.texture = ParticleTex_Puff;
    Particles_Emit(&dust);

    // expanding shockwave ring, one particle that grows
    ParticleEmitter ring = ParticleEmitterDefault();
    ring.position = (float3){ p.x, p.y + 0.6f, p.z };
    ring.count = 1u;
    ring.coneAngle = 0.0f;
    ring.speedMin = ring.speedMax = 0.0f;
    ring.lifeMin = ring.lifeMax = 0.45f;
    ring.sizeStart = 0.5f; ring.sizeEnd = 11.0f;
    ring.sizeJitter = 0.0f;
    ring.radius = 0.0f;
    SetColor(ring.colorStart, 1.0f, 0.8f, 0.5f, 0.9f);
    SetColor(ring.colorEnd, 1.0f, 0.5f, 0.2f, 0.0f);
    ring.gravity = 0.0f; ring.drag = 0.0f; ring.spin = 0.0f;
    ring.emissive = 2.5f;
    ring.texture = ParticleTex_Ring;
    ring.flags = PARTICLE_FLAG_ADDITIVE;
    Particles_Emit(&ring);

    if (gDemo.sound)
    {
        AudioPlay3D(AudioEvent("rock_break"), fire.position);
        AudioPlay3D(AudioEvent("demo_boom"), fire.position);
    }
    gDemo.explosionFlash = 1.0f;
}

static void StopSounds(void)
{
    for (u32 i = 0; i < Station_Count; i++)
    {
        if (gDemo.soundHandle[i]) AudioStop(gDemo.soundHandle[i], 0.2f);
        gDemo.soundHandle[i] = AUDIO_INVALID_HANDLE;
        gDemo.soundTimer[i] = 0.0f;
    }
}

static float3 StationPosition(DemoStation s)
{
    return (float3){ stationX[s], 0.0f, -4.0f };
}

//------------------------------------------------------------------------
// scene

static void Spawn(u32 bundle, float3 position, float3 scale)
{
    SpawnResult result = Scene_Spawn(gDemo.scene, bundle, F3toV128(position), QIdentity(), F3toV128(scale), EntityFlags_None);
    if (!result.sparse) AX_WARN("particle demo: spawn failed");
}

static void BuildScene(void)
{
    MemsetZero(&gDemo.emitters, sizeof(gDemo.emitters));
    MemsetZero(&gDemo.lights, sizeof(gDemo.lights));
    gDemo.numEmitters = gDemo.numLights = 0u;
    gDemo.rng = 0xC0FFEEu;
    gDemo.time = 0.0f;
    gDemo.explosionTimer = 1.0f;
    StopSounds();
    gDemo.sound = true;
    AudioRegisterEventsText(gDemoSoundEvents);
    gDemo.explosionFlash = 0.0f;

    Scene* scene = EditorNewScene();
    if (!scene) { AX_WARN("particle demo: no scene"); return; }
    gDemo.scene = scene;
    u32 cube = Scene_AddRuntimeBundle(scene, GetUnitCube(), GetPrimitiveName(MeshType_Cube));

    // 70 x 40 m floor in 10 m tiles, the engine caps object scale at 10 m
    for (u32 x = 0; x < 7u; x++)
        for (u32 z = 0; z < 4u; z++)
            Spawn(cube, (float3){ -25.0f + (f32)x * 10.0f + 5.0f - 3.0f, -0.5f, -24.0f + (f32)z * 10.0f + 5.0f }, (float3){ 10.0f, 1.0f, 10.0f });

    // campfire: ring of stones, torch: pole, explosion: scorch pad, fountain: basin, magic: pedestal
    float3 fire = StationPosition(Station_Campfire);
    for (u32 i = 0; i < 8u; i++)
    {
        f32 a = (f32)i * (MATH_TwoPI / 8.0f);
        Spawn(cube, (float3){ fire.x + Cos(a) * 0.9f, 0.18f, fire.z + Sin(a) * 0.9f }, (float3){ 0.35f, 0.35f, 0.35f });
    }
    float3 torch = StationPosition(Station_Torch);
    Spawn(cube, (float3){ torch.x, 0.9f, torch.z }, (float3){ 0.12f, 1.8f, 0.12f });
    float3 boom = StationPosition(Station_Explosion);
    Spawn(cube, (float3){ boom.x, 0.02f, boom.z }, (float3){ 3.0f, 0.04f, 3.0f });
    float3 fountain = StationPosition(Station_Fountain);
    Spawn(cube, (float3){ fountain.x, 0.3f, fountain.z }, (float3){ 2.2f, 0.6f, 2.2f });
    Spawn(cube, (float3){ fountain.x, 0.75f, fountain.z }, (float3){ 0.3f, 0.3f, 0.3f });
    float3 magic = StationPosition(Station_Magic);
    Spawn(cube, (float3){ magic.x, 0.5f, magic.z }, (float3){ 0.7f, 1.0f, 0.7f });

    BuildCampfire(fire);
    BuildTorch(torch);
    BuildFountain(fountain);
    BuildMagic((float3){ magic.x, 0.5f, magic.z });
    BuildSnow(StationPosition(Station_Snow));

    // staircase falling toward the camera, 3 m wide, steps of 1.5 m deep and 0.75 m rise
    float3 fall = StationPosition(Station_Waterfall);
    for (u32 i = 0; i < 4u; i++)
    {
        f32 height = 3.0f - (f32)i * 0.75f;
        Spawn(cube, (float3){ fall.x, height * 0.5f, fall.z + (f32)i * 1.5f }, (float3){ 3.0f, height, 1.5f });
    }
    BuildWaterfall(fall);

    float3 flip = StationPosition(Station_Flipbook);
    Spawn(cube, (float3){ flip.x, 0.4f, flip.z }, (float3){ 1.2f, 0.8f, 1.2f });
    BuildFlipbook((float3){ flip.x, 0.8f, flip.z });

    // wall for the soft particle test, the quads sink into it and into the floor
    float3 soft = StationPosition(Station_Soft);
    Spawn(cube, (float3){ soft.x, 1.5f, soft.z - 1.5f }, (float3){ 6.0f, 3.0f, 0.3f });
    BuildSoft(soft);
    AddLight(scene, Station_Explosion, (float3){ boom.x, 2.0f, boom.z }, 24.0f, 0.0f, 0.0f, 1.0f, 0.6f, 0.25f);
    gDemo.explosionLight = gDemo.numLights ? gDemo.numLights - 1u : 0u;

    for (u32 i = 0; i < Station_Count; i++) gDemo.stationOn[i] = true;

    g_Camera.position = (float3){ 3.0f, 2.2f, 14.0f };
    g_Camera.yaw      = -90.0f;
    g_Camera.pitch    = -4.0f;
    Camera_CalculateLook(&g_Camera);
    gDemo.active = true;
    AX_LOG("particle demo: %u emitters, %u lights", gDemo.numEmitters, gDemo.numLights);
}

//------------------------------------------------------------------------
// update

// loops follow the station checkboxes and the master toggle, one shots fire on a random timer
static void UpdateSounds(f32 dt)
{
    for (u32 i = 0; i < Station_Count; i++)
    {
        const StationSound* s = &stationSounds[i];
        if (!s->event) continue;
        bool wanted = gDemo.sound && gDemo.stationOn[i];
        AudioEventID id = AudioEvent(s->event);
        float3 at = StationPosition((DemoStation)i);
        at.y = s->height;
        at.z += s->forward;

        if (s->maxGap == 0.0f)
        {
            if (wanted && !AudioIsPlaying(gDemo.soundHandle[i])) gDemo.soundHandle[i] = AudioPlay3D(id, at);
            else if (!wanted && gDemo.soundHandle[i]) { AudioStop(gDemo.soundHandle[i], 0.3f); gDemo.soundHandle[i] = AUDIO_INVALID_HANDLE; }
            continue;
        }
        if (!wanted) continue;
        gDemo.soundTimer[i] -= dt;
        if (gDemo.soundTimer[i] > 0.0f) continue;
        gDemo.soundTimer[i] = s->minGap + (s->maxGap - s->minGap) * Rand01();
        at.x += (Rand01() - 0.5f) * 1.5f;
        AudioPlay3D(id, at);
    }
}

static void UpdateDemo(f32 dt)
{
    if (!gDemo.active) return;
    if (GetActiveScene() != gDemo.scene) { gDemo.active = false; StopSounds(); return; } // another scene was opened
    UpdateSounds(dt);
    dt = Minf32(dt, 0.1f);
    gDemo.time += dt;

    for (u32 i = 0; i < gDemo.numEmitters; i++)
    {
        DemoEmitter* e = &gDemo.emitters[i];
        if (!gDemo.stationOn[e->station]) continue;
        e->accumulator += e->rate * dt;
        u32 n = (u32)e->accumulator;
        if (n == 0u) continue;
        e->accumulator -= (f32)n;
        ParticleEmitter burst = e->emitter;
        burst.count = n;
        Particles_Emit(&burst);
    }

    if (gDemo.stationOn[Station_Explosion])
    {
        gDemo.explosionTimer -= dt;
        if (gDemo.explosionTimer <= 0.0f)
        {
            gDemo.explosionTimer = DEMO_EXPLOSION_PERIOD;
            Explode(StationPosition(Station_Explosion));
        }
    }
    gDemo.explosionFlash = Maxf32(gDemo.explosionFlash - dt * 2.5f, 0.0f);

    for (u32 i = 0; i < gDemo.numLights; i++)
    {
        DemoLight* l = &gDemo.lights[i];
        LightGPU* light = Scene_GetLight(gDemo.scene, l->light);
        if (!light) continue; // deleted in the editor
        f32 intensity = 0.0f;
        if (l->station == Station_Explosion) {
            intensity = 220.0f * gDemo.explosionFlash * gDemo.explosionFlash;
        } else if (gDemo.stationOn[l->station]) {
            f32 noise = Sin(gDemo.time * 17.0f + (f32)i * 3.1f) * 0.5f + Sin(gDemo.time * 29.0f + (f32)i) * 0.3f + (Rand01() - 0.5f) * 0.6f;
            intensity = l->baseIntensity * (1.0f + l->flicker * noise);
        }
        LightGPU_SetIntensity(light, Maxf32(intensity, 0.0f));
    }
}

// atlas inspector: grayscale view of the shared mask atlas with the selected texture outlined
static bool gAtlasOpen = true;
static u32  gAtlasSelected;
static UIImageData gAtlasImage;

static void DrawAtlasView(Clay_ElementId windowID)
{
    gAtlasOpen ^= UICollapsingHeader(CLAY_ID("ParticleAtlasHeader"), CLAY_STRING("Texture atlas"), gAtlasOpen);
    if (!gAtlasOpen) return;

    u32 count = Particles_TextureCount();
    if (gAtlasSelected >= count) gAtlasSelected = 0u;
    u32 x, y, w, h;
    Particles_GetTextureRect((u8)gAtlasSelected, &x, &y, &w, &h);

    CLAY(CLAY_ID("ParticleAtlasInfo"), {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .padding = { 6, 0, 0, 0 }, .childGap = 4, .layoutDirection = CLAY_TOP_TO_BOTTOM }
    }) {
        UITextU32("Textures", count);
        UITextU32("Max textures", PARTICLE_MAX_TEXTURES);
        UITextU32("Atlas size", PARTICLE_ATLAS_SIZE);
        UITextU32("Atlas used (%)", (u32)(Particles_AtlasUsage() + 0.5f));
        UITextU32("Selected id", gAtlasSelected);
        UITextU32("Rect x", x); UITextU32("Rect y", y);
        UITextU32("Rect width", w); UITextU32("Rect height", h);
    }

    CLAY(CLAY_ID("ParticleAtlasButtons"), {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(28.0f) }, .childGap = 6, .layoutDirection = CLAY_LEFT_TO_RIGHT }
    }) {
        if (UIButton("Prev", (Clay_Dimensions){ 70.0f, 26.0f }, false)) gAtlasSelected = (gAtlasSelected + count - 1u) % count;
        if (UIButton("Next", (Clay_Dimensions){ 70.0f, 26.0f }, false)) gAtlasSelected = (gAtlasSelected + 1u) % count;
    }

    gAtlasImage = (UIImageData){ .texture = Particles_AtlasPreview((u8)gAtlasSelected) };
    if (!gAtlasImage.texture) return;
    UIWindow* window = UIGetWindow(windowID);
    f32 side = window ? window->scale.x - 48.0f : 256.0f;
    side = Maxf32(Minf32(side, UIWindowRemainingHeight(windowID, CLAY_ID("ParticleAtlasPreview"), 0.0f)), 64.0f);
    CLAY(CLAY_ID("ParticleAtlasPreview"), {
        .layout = { .sizing = { CLAY_SIZING_FIXED(side), CLAY_SIZING_FIXED(side) } },
        .image = { .imageData = &gAtlasImage },
        .border = { .color = UIGetClayColor(UIColor_Border), .width = CLAY_BORDER_ALL(1) }
    }) {}
}

void DrawParticlesWindow(bool* open)
{
    UpdateDemo(PlatformCtx.DeltaTime);

    Clay_ElementId windowID = (Clay_ElementId){ .id = StringToHash("ParticlesWindow", 5381u) };
    if (!UIBeginWindowId(windowID, "Particles", (float2){ 560.0f, 18.0f }, (float2){ 420.0f, 700.0f }, open, 0u)) return;

    UIText("Replaces the active scene with a generated showcase, not saved (unsaved changes are lost).");
    Clay_Dimensions size = { 200.0f, 26.0f };
    if (UIButton(gDemo.active ? "Rebuild demo scene" : "Create demo scene", size, false)) BuildScene();
    UIDivider(CLAY_ID("ParticlesDivider"));
    if (gDemo.active)
    {
        for (u32 i = 0; i < Station_Count; i++)
            UICheckboxID(stationNames[i], (s32)i, &gDemo.stationOn[i]);
        UIDivider(CLAY_ID("ParticlesDivider2"));
        UICheckboxID("Sound", 100, &gDemo.sound);
        UICheckboxID("Soft particles", 101, &g_RenderSettings.enableSoftParticles);
        UIText("Fly with the camera, effects emit while this scene is active.");
    }
    UIDivider(CLAY_ID("ParticlesDivider3"));
    DrawAtlasView(windowID);
    UIEndWindow();
}
