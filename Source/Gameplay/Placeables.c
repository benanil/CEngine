#include "Placeables.h"

#include <box3d/box3d.h>

#include "Include/Particles.h"
#include "Include/Physics.h"
#include "Include/Platform.h"
#include "Include/Random.h"
#include "Include/Script.h"
#include "Math/Quaternion.h"

#define PLACE_MAX_ITEMS      24u
#define PLACE_MAX_TORCHES    16u
#define PLACE_MAX_CAMPFIRES  8u
#define PLACE_REACH          7.0f   // meters from the character
#define PLACE_RAY_LENGTH     40.0f  // the camera can be behind the character
#define PLACE_PICKUP_RADIUS  2.0f   // meters around the aimed point
#define PLACE_MIN_NORMAL_Y   0.55f  // steeper than this is a wall
#define PLACE_EMIT_DISTANCE  70.0f
#define TORCH_SINK           0.12f  // the butt goes this deep into the ground

typedef struct FireEmitter_
{
    ParticleEmitter emitter;
    f32 rate;
    f32 lift; // emits this far above the fire position
} FireEmitter;

typedef struct FireDef_
{
    FireEmitter emitters[4];
    u32 numEmitters;
    f32 lightRadius, lightIntensity, lightFlicker;
    f32 lightColor[3];
    f32 lightLift;
} FireDef;

typedef struct PlacedItem_
{
    FireState fire;
    Range     sparse;
    float3    position; // where the flame is
    float3    ground;
    u32       serial;   // placement order, the oldest is replaced when the kind is full
    u8        kind;
    bool      active;
} PlacedItem;

static FireDef  gFireDefs[Fire_Count];
static bool     gFireDefsBuilt;

typedef struct PlaceablesState_
{
    PlacedItem items[PLACE_MAX_ITEMS];
    Scene*     scene;
    u32        bundles[Fire_Count];
    u32        nextSerial;
} PlaceablesState;

static PlaceablesState* gState;

static void InitState(void* data)
{
    PlaceablesState* state = data;
    state->bundles[Fire_Torch] = state->bundles[Fire_Campfire] = INVALID_BUNDLE;
}
const ScriptState Placeables_State = { "Placeables", (void**)&gState, sizeof(PlaceablesState), 1, InitState };

static void SetColor(f32* out, f32 r, f32 g, f32 b, f32 a)
{
    out[0] = r; out[1] = g; out[2] = b; out[3] = a;
}

static void BuildFireDefs(void)
{
    gFireDefsBuilt = true;

    // torch
    FireDef* torch = &gFireDefs[Fire_Torch];
    ParticleEmitter flame = ParticleEmitterDefault();
    flame.coneAngle = 0.2f;
    flame.speedMin = 0.5f; flame.speedMax = 1.0f;
    flame.lifeMin = 0.3f;  flame.lifeMax = 0.55f;
    flame.sizeStart = 0.22f; flame.sizeEnd = 0.02f;
    flame.sizeJitter = 0.3f;
    flame.radius = 0.035f;
    SetColor(flame.colorStart, 1.0f, 0.7f, 0.2f, 0.9f);
    SetColor(flame.colorEnd, 0.95f, 0.25f, 0.04f, 0.0f);
    flame.gravity = -0.15f; // hot air rises
    flame.drag = 1.0f;
    flame.emissive = 3.5f;
    flame.spin = 2.0f;
    flame.texture = ParticleTex_Dissolve;
    flame.frames = PARTICLE_DISSOLVE_FRAMES;
    flame.flags = PARTICLE_FLAG_ADDITIVE;
    torch->emitters[0] = (FireEmitter){ flame, 110.0f, 0.0f };

    ParticleEmitter core = flame;
    core.sizeStart = 0.12f; core.sizeEnd = 0.01f;
    core.lifeMin = 0.2f; core.lifeMax = 0.35f;
    core.radius = 0.015f;
    SetColor(core.colorStart, 1.0f, 0.92f, 0.55f, 1.0f);
    SetColor(core.colorEnd, 1.0f, 0.5f, 0.12f, 0.0f);
    core.emissive = 4.5f;
    core.texture = ParticleTex_CircleSoft;
    core.frames = 1u;
    torch->emitters[1] = (FireEmitter){ core, 50.0f, 0.0f };

    ParticleEmitter sparks = ParticleEmitterDefault();
    sparks.coneAngle = 0.8f;
    sparks.speedMin = 0.5f; sparks.speedMax = 1.8f;
    sparks.lifeMin = 0.8f; sparks.lifeMax = 1.8f;
    sparks.sizeStart = 0.025f; sparks.sizeEnd = 0.008f;
    sparks.sizeJitter = 0.5f;
    sparks.radius = 0.04f;
    SetColor(sparks.colorStart, 1.0f, 0.6f, 0.15f, 1.0f);
    SetColor(sparks.colorEnd, 1.0f, 0.15f, 0.02f, 0.0f);
    sparks.gravity = -0.1f;
    sparks.drag = 0.5f;
    sparks.emissive = 5.0f;
    sparks.spin = 0.0f;
    sparks.texture = ParticleTex_Sparkle;
    sparks.flags = PARTICLE_FLAG_ADDITIVE;
    torch->emitters[2] = (FireEmitter){ sparks, 7.0f, 0.0f };

    ParticleEmitter smoke = ParticleEmitterDefault();
    smoke.coneAngle = 0.3f;
    smoke.speedMin = 0.4f; smoke.speedMax = 0.9f;
    smoke.lifeMin = 1.5f; smoke.lifeMax = 2.5f;
    smoke.sizeStart = 0.1f; smoke.sizeEnd = 0.7f;
    smoke.radius = 0.04f;
    SetColor(smoke.colorStart, 0.15f, 0.15f, 0.16f, 0.22f);
    SetColor(smoke.colorEnd, 0.3f, 0.3f, 0.3f, 0.0f);
    smoke.gravity = -0.08f;
    smoke.texture = ParticleTex_Puff;
    torch->emitters[3] = (FireEmitter){ smoke, 9.0f, 0.12f };
    torch->numEmitters = 4u;
    torch->lightRadius = 10.0f; torch->lightIntensity = 16.0f; torch->lightFlicker = 0.3f;
    torch->lightColor[0] = 1.0f; torch->lightColor[1] = 0.6f; torch->lightColor[2] = 0.22f;
    torch->lightLift = 0.1f;

    // campfire, the flame is born at the middle of the log pile
    FireDef* camp = &gFireDefs[Fire_Campfire];
    ParticleEmitter cflame = ParticleEmitterDefault();
    cflame.coneAngle = 0.25f;
    cflame.speedMin = 0.8f; cflame.speedMax = 1.8f;
    cflame.lifeMin = 0.5f;  cflame.lifeMax = 0.9f;
    cflame.sizeStart = 0.5f; cflame.sizeEnd = 0.05f;
    cflame.sizeJitter = 0.35f;
    cflame.radius = 0.2f;
    SetColor(cflame.colorStart, 1.0f, 0.55f, 0.12f, 0.9f);
    SetColor(cflame.colorEnd, 0.9f, 0.1f, 0.02f, 0.0f);
    cflame.gravity = -0.12f;
    cflame.drag = 0.8f;
    cflame.emissive = 3.0f;
    cflame.spin = 2.0f;
    cflame.texture = ParticleTex_Dissolve;
    cflame.frames = PARTICLE_DISSOLVE_FRAMES;
    cflame.flags = PARTICLE_FLAG_ADDITIVE;
    camp->emitters[0] = (FireEmitter){ cflame, 160.0f, 0.15f };

    ParticleEmitter ccore = cflame;
    ccore.sizeStart = 0.3f; ccore.sizeEnd = 0.02f;
    ccore.lifeMin = 0.3f; ccore.lifeMax = 0.5f;
    ccore.radius = 0.1f;
    SetColor(ccore.colorStart, 1.0f, 0.9f, 0.5f, 1.0f);
    SetColor(ccore.colorEnd, 1.0f, 0.45f, 0.1f, 0.0f);
    ccore.emissive = 4.0f;
    ccore.texture = ParticleTex_CircleSoft;
    ccore.frames = 1u;
    camp->emitters[1] = (FireEmitter){ ccore, 70.0f, 0.15f };

    ParticleEmitter embers = ParticleEmitterDefault();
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
    camp->emitters[2] = (FireEmitter){ embers, 14.0f, 0.4f };

    ParticleEmitter csmoke = ParticleEmitterDefault();
    csmoke.coneAngle = 0.3f;
    csmoke.speedMin = 0.6f; csmoke.speedMax = 1.2f;
    csmoke.lifeMin = 3.0f; csmoke.lifeMax = 4.5f;
    csmoke.sizeStart = 0.5f; csmoke.sizeEnd = 3.2f;
    csmoke.radius = 0.25f;
    SetColor(csmoke.colorStart, 0.22f, 0.21f, 0.2f, 0.35f);
    SetColor(csmoke.colorEnd, 0.4f, 0.4f, 0.4f, 0.0f);
    csmoke.gravity = -0.08f;
    csmoke.drag = 0.5f;
    csmoke.spin = 0.6f;
    csmoke.texture = ParticleTex_Dissolve;
    csmoke.frames = PARTICLE_DISSOLVE_FRAMES;
    camp->emitters[3] = (FireEmitter){ csmoke, 22.0f, 1.1f };
    camp->numEmitters = 4u;
    camp->lightRadius = 14.0f; camp->lightIntensity = 30.0f; camp->lightFlicker = 0.35f;
    camp->lightColor[0] = 1.0f; camp->lightColor[1] = 0.5f; camp->lightColor[2] = 0.2f;
    camp->lightLift = 0.9f;
}

void Fire_Emit(FireKind kind, float3 pos, f32 dt, FireState* state)
{
    if (!gFireDefsBuilt) BuildFireDefs();
    const FireDef* def = &gFireDefs[kind];
    for (u32 i = 0; i < def->numEmitters; i++)
    {
        const FireEmitter* e = &def->emitters[i];
        state->acc[i] += e->rate * dt;
        u32 count = (u32)state->acc[i];
        if (count == 0u) continue;
        state->acc[i] -= (f32)count;
        ParticleEmitter burst = e->emitter;
        burst.position = (float3){ pos.x, pos.y + e->lift, pos.z };
        burst.count = count;
        Particles_Emit(&burst);
    }
}

void Fire_MakeLight(FireKind kind, float3 pos, f32 time, LightGPU* out)
{
    if (!gFireDefsBuilt) BuildFireDefs();
    const FireDef* def = &gFireDefs[kind];
    f32 noise = Sin(time * 17.0f) * 0.5f + Sin(time * 29.0f + 1.3f) * 0.3f + Sin(time * 7.1f) * 0.2f;

    MemsetZero(out, sizeof(*out));
    out->positionRadius[0] = pos.x;
    out->positionRadius[1] = pos.y + def->lightLift;
    out->positionRadius[2] = pos.z;
    out->positionRadius[3] = def->lightRadius;
    f32 directionCone[4] = { 0.0f, -1.0f, 0.0f, 0.0f };
    LightGPU_SetDirectionCone(out, directionCone);
    LightGPU_SetColor3(out, def->lightColor);
    LightGPU_SetIntensity(out, def->lightIntensity * (1.0f + def->lightFlicker * noise));
    out->type = LightType_Point;
    out->shadowIndex = LIGHT_SHADOW_INDEX_INVALID;
}

void Placeables_SetBundles(u32 torchBundle, u32 campfireBundle)
{
    if (torchBundle != INVALID_BUNDLE) gState->bundles[Fire_Torch] = torchBundle;
    if (campfireBundle != INVALID_BUNDLE) gState->bundles[Fire_Campfire] = campfireBundle;
}

static void RemoveItem(PlacedItem* item)
{
    if (!item->active || !gState->scene) return;
    RenderSet_RemoveEntityRangeStaged(&gState->scene->surfaceSet, item->sparse);
    RenderSet_CompactEntities(&gState->scene->surfaceSet);
    gState->scene->renderDataDirty = 1;
    item->active = false;
}

// out: the point the camera looks at and the surface normal there, false when it is too far or not ground
static bool AimPoint(float3 characterPos, float3 eye, float3 dir, float3* point, float3* normal)
{
    b3QueryFilter filter = b3DefaultQueryFilter();
    filter.maskBits = PhysBit_Surface | PhysBit_Terrain | PhysBit_Foliage;
    b3RayResult hit = b3World_CastRayClosest(Physics_GetWorld(), Float3ToB3Vec3(eye),
                                             Float3ToB3Vec3(F3MulF(dir, PLACE_RAY_LENGTH)), filter);
    if (!hit.hit) { AX_LOG("nothing to place on"); return false; }

    *point  = B3VecToFloat3(hit.point);
    *normal = (float3){ hit.normal.x, hit.normal.y, hit.normal.z };
    float3 away = F3Sub(*point, characterPos);
    if (F3Dot(away, away) > PLACE_REACH * PLACE_REACH) { AX_LOG("too far to place"); return false; }
    if (normal->y < PLACE_MIN_NORMAL_Y) { AX_LOG("surface is too steep to place on"); return false; }
    return true;
}

// slot for a new item of the kind, the oldest one of the kind is replaced when it is full
static PlacedItem* AcquireItem(FireKind kind)
{
    PlacedItem* free = NULL;
    PlacedItem* oldest = NULL;
    u32 count = 0u;
    for (u32 i = 0; i < PLACE_MAX_ITEMS; i++)
    {
        PlacedItem* item = &gState->items[i];
        if (!item->active) { if (!free) free = item; continue; }
        if (item->kind != kind) continue;
        count++;
        if (!oldest || item->serial < oldest->serial) oldest = item;
    }
    u32 limit = kind == Fire_Torch ? PLACE_MAX_TORCHES : PLACE_MAX_CAMPFIRES;
    if (count >= limit && oldest) { RemoveItem(oldest); return oldest; }
    return free;
}

static void PlaceItem(FireKind kind, float3 ground)
{
    u32 bundle = gState->bundles[kind];
    if (bundle == INVALID_BUNDLE) { AX_WARN("model of the placed item is not loaded yet"); return; }
    PlacedItem* item = AcquireItem(kind);
    if (!item) { AX_WARN("no free slot for the placed item"); return; }

    v128f rotation;
    v128f scale;
    float3 origin = ground;
    float3 flame = ground;
    if (kind == Fire_Torch)
    {
        // the model hangs the flame down, turn it over and push the butt into the ground
        rotation = QFromAxisAngle((float3){ 1.0f, 0.0f, 0.0f }, MATH_PI);
        scale = VecSet1(TORCH_SCALE);
        origin.y = ground.y + TORCH_BUTT_Y * TORCH_SCALE - TORCH_SINK;
        flame.y = origin.y + TORCH_FLAME_Y * TORCH_SCALE;
    }
    else
    {
        rotation = QFromAxisAngle(F3Up(), RepeatMinMaxF32(WangHash(gState->nextSerial * 2654435761u + 7u), 0.0f, MATH_PI * 2.0f));
        scale = VecSet1(1.0f);
    }

    SpawnResult spawned = Scene_Spawn(gState->scene, bundle, VecSetR(origin.x, origin.y, origin.z, 0.0f), rotation, scale,
                                      EntityFlags_Transient);
    if (!spawned.sparse) { AX_WARN("placed item spawn failed"); return; }

    *item = (PlacedItem){
        .sparse   = { SparseIDFromSparseData(&gState->scene->surfaceSet, spawned.sparse), spawned.numEntityAdded },
        .position = flame,
        .ground   = ground,
        .serial   = ++gState->nextSerial,
        .kind     = (u8)kind,
        .active   = true
    };
    gState->scene->renderDataDirty = 1;
}

bool Placeables_Toggle(FireKind kind, Scene* scene, float3 characterPos, float3 eye, float3 dir)
{
    if (!scene || kind >= Fire_Count) return false;
    gState->scene = scene;

    float3 point, normal;
    if (!AimPoint(characterPos, eye, dir, &point, &normal)) return false;

    // aiming at one of the kind picks it up
    PlacedItem* nearest = NULL;
    f32 best = PLACE_PICKUP_RADIUS * PLACE_PICKUP_RADIUS;
    for (u32 i = 0; i < PLACE_MAX_ITEMS; i++)
    {
        PlacedItem* item = &gState->items[i];
        if (!item->active || item->kind != kind) continue;
        float3 d = F3Sub(item->ground, point);
        f32 d2 = F3Dot(d, d);
        if (d2 < best) { best = d2; nearest = item; }
    }
    if (nearest) { RemoveItem(nearest); return true; }

    PlaceItem(kind, point);
    return true;
}

void Placeables_Update(f32 dt, float3 viewer)
{
    for (u32 i = 0; i < PLACE_MAX_ITEMS; i++)
    {
        PlacedItem* item = &gState->items[i];
        if (!item->active) continue;
        float3 d = F3Sub(item->position, viewer);
        if (F3Dot(d, d) > PLACE_EMIT_DISTANCE * PLACE_EMIT_DISTANCE) continue;
        Fire_Emit((FireKind)item->kind, item->position, dt, &item->fire);
    }
}

u32 Placeables_Lights(LightGPU* out, u32 capacity, float3 viewer, f32 time)
{
    typedef struct Candidate_ { u32 index; f32 distance; } Candidate;
    Candidate list[PLACE_MAX_ITEMS];
    u32 total = 0u;
    for (u32 i = 0; i < PLACE_MAX_ITEMS; i++)
    {
        if (!gState->items[i].active) continue;
        float3 d = F3Sub(gState->items[i].position, viewer);
        list[total++] = (Candidate){ i, F3Dot(d, d) };
    }

    u32 count = Minu32(capacity, total);
    for (u32 pick = 0; pick < count; pick++)
    {
        u32 best = pick;
        for (u32 i = pick + 1u; i < total; i++)
            if (list[i].distance < list[best].distance) best = i;
        Candidate chosen = list[best];
        list[best] = list[pick];
        const PlacedItem* item = &gState->items[chosen.index];
        Fire_MakeLight((FireKind)item->kind, item->position, time + (f32)chosen.index * 1.7f, &out[pick]);
    }
    return count;
}

void Placeables_Reset(void)
{
    MemSet(gState->items, 0, sizeof(gState->items));
    gState->scene = NULL;
}
