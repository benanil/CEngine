#include "Harvest.h"
#include "HitShake.h"
#include "Include/Particles.h"

#include <box3d/box3d.h>

#include "Include/Scene.h"
#include "Debris.h"
#include "Include/Physics.h"
#include "Include/Platform.h"
#include "Include/Audio.h"
#include "Include/Random.h"

#define HARVEST_MAX_DAMAGED  64u
#define HARVEST_MAX_PENDING  16u // delayed debris sounds
#define HARVEST_MIN_DESCENT_SPEED 0.3f // m/s the contact point has to drop to count as a down swing

typedef struct HarvestHit_
{
    FoliageInstance instance; // zeroed for terrain hits
    float3 point;
    float3 dir;
} HarvestHit;

typedef void (*HarvestBreakFn)(const HarvestHit* hit);

typedef struct TargetDef_
{
    HarvestBreakFn onBreak; // NULL: not harvestable yet
    ToolID tool;
    u32    health;          // hits before onBreak, 1 or less: every hit
    bool   downSwing;       // only a descending tool hits
} TargetDef;

typedef struct Damage_
{
    u32 key;
    u32 hits;
} Damage;

typedef struct PendingSound_
{
    AudioEventID event;
    float3 position;
    f32    delay; // seconds left
} PendingSound;

static struct
{
    PendingSound pending[HARVEST_MAX_PENDING];
    u32 numPending;
    PCG pcg;
} gDebrisSound = { .pcg = { 0x853c49e6748fea9bULL, 0xda3e39cb94b95bdbULL } };

static f32 DebrisRandom(f32 min, f32 max)
{
    return RepeatMinMaxF32(PCGNext(&gDebrisSound.pcg), min, max);
}

// chunks hitting the ground after the break: a few quiet clatters at random places, times and pitches
// (pitch comes from the rock_debris event's random range)
static void QueueDebrisSounds(float3 point)
{
    AudioEventID debris = AudioEvent("rock_debris");
    u32 count = 5u + PCGNext(&gDebrisSound.pcg) % 5u;
    f32 time = 0.0f;
    for (u32 i = 0; i < count && gDebrisSound.numPending < HARVEST_MAX_PENDING; i++)
    {
        time += DebrisRandom(0.03f, 0.22f);
        gDebrisSound.pending[gDebrisSound.numPending++] = (PendingSound){
            .event    = debris,
            .position = { point.x + DebrisRandom(-1.2f, 1.2f), point.y, point.z + DebrisRandom(-1.2f, 1.2f) },
            .delay    = time
        };
    }
}

static void UpdateDebrisSounds(f32 dt)
{
    for (u32 i = 0; i < gDebrisSound.numPending;)
    {
        PendingSound* sound = &gDebrisSound.pending[i];
        sound->delay -= dt;
        if (sound->delay > 0.0f) { i++; continue; }
        AudioPlay3D(sound->event, sound->position);
        *sound = gDebrisSound.pending[--gDebrisSound.numPending];
    }
}

// dust puff and chips thrown away from the character, bigger when the object breaks
static void EmitHitParticles(float3 point, float3 dir, bool terrain, bool broke)
{
    float3 up = F3Add(F3MulF(dir, 0.6f), (float3){ 0.0f, 0.8f, 0.0f });

    ParticleEmitter dust = ParticleEmitterDefault();
    dust.position   = point;
    dust.direction  = up;
    dust.count      = broke ? 48u : 20u;
    dust.coneAngle  = 0.9f;
    dust.speedMin   = 0.4f; dust.speedMax = broke ? 3.0f : 1.8f;
    dust.lifeMin    = 0.8f; dust.lifeMax  = 1.6f;
    dust.sizeStart  = 0.25f; dust.sizeEnd = broke ? 1.6f : 1.0f;
    dust.radius     = 0.15f;
    f32 tint[3]     = { terrain ? 0.42f : 0.55f, terrain ? 0.32f : 0.52f, terrain ? 0.22f : 0.48f };
    for (u32 i = 0; i < 3; i++) dust.colorStart[i] = dust.colorEnd[i] = tint[i];
    dust.colorStart[3] = 0.55f;
    dust.colorEnd[3]   = 0.0f;
    dust.drag          = 2.0f;
    dust.gravity       = -0.05f; // dust drifts up slowly
    Particles_Emit(&dust);

    ParticleEmitter chips = ParticleEmitterDefault();
    chips.position   = point;
    chips.direction  = up;
    chips.count      = broke ? 24u : 8u;
    chips.coneAngle  = 1.1f;
    chips.speedMin   = 2.0f; chips.speedMax = 6.0f;
    chips.lifeMin    = 0.4f; chips.lifeMax  = 0.9f;
    chips.sizeStart  = 0.06f; chips.sizeEnd = 0.02f;
    chips.sizeJitter = 0.5f;
    chips.radius     = 0.05f;
    f32 chipColor[4] = { terrain ? 0.35f : 0.6f, terrain ? 0.25f : 0.57f, terrain ? 0.15f : 0.5f, 1.0f };
    for (u32 i = 0; i < 4; i++) chips.colorStart[i] = chips.colorEnd[i] = chipColor[i];
    chips.gravity    = 1.0f;
    chips.flags      = PARTICLE_FLAG_COLLIDE | PARTICLE_FLAG_STRETCH;
    chips.stretch    = 0.02f;
    chips.texture    = ParticleTex_Streak;
    chips.friction   = 0.6f;
    chips.bounce     = 0.35f;
    chips.drag       = 0.3f;
    Particles_Emit(&chips);
}

static void BreakRock(const HarvestHit* hit)
{
    EmitHitParticles(hit->point, hit->dir, false, true);
    Foliage_RemoveInstance(&hit->instance);
    Debris_Spawn(hit->instance.debrisSet, &hit->instance.entity, hit->point, hit->dir);
    AudioPlay3D(AudioEvent("rock_break"), hit->point);
    AudioPlay3D(AudioEvent("rock_break_body"), hit->point);
    QueueDebrisSounds(hit->point);
}

static const TargetDef targetDefs[HarvestTarget_Count] = {
    [HarvestTarget_Rock]    = { .tool = ToolPickaxe, .health = 3, .onBreak = BreakRock, .downSwing = true },
    [HarvestTarget_Wood]    = { .tool = ToolAxe,     .health = 3, .onBreak = NULL },
    [HarvestTarget_Terrain] = { .tool = ToolShovel,  .health = 1, .onBreak = NULL, .downSwing = true }
};

static struct
{
    Damage damaged[HARVEST_MAX_DAMAGED]; // ring, oldest half broken object forgets its damage
    u32    nextDamaged;
    float3 prevTip;
    f32    prevTipHeight; // above the character, so walking downhill is not a down swing
    ToolID tool;
    u16    clip;
    bool   active;
    bool   resolved;
    bool   hasPrevTip;
} gHarvest;

void Harvest_Swing(Character* ch, ToolID tool, u16 anim)
{
    if (gHarvest.active) return;
    cPlayOnce(&ch->anim, anim, 0.35f, 1.0f, true);
    AudioPlay3D(AudioEvent("tool_swing"), B3VecToFloat3(ch->position));
    gHarvest.tool     = tool;
    gHarvest.clip     = anim;
    gHarvest.active   = true;
    gHarvest.resolved = false;
}

// out: true when this hit used up the object's health
static bool ApplyDamage(u32 key, u32 health)
{
    if (health <= 1u) return true;

    Damage* damage = NULL;
    for (u32 i = 0; i < HARVEST_MAX_DAMAGED && !damage; i++)
        if (gHarvest.damaged[i].key == key) damage = &gHarvest.damaged[i];

    if (!damage)
    {
        damage = &gHarvest.damaged[gHarvest.nextDamaged++ % HARVEST_MAX_DAMAGED];
        *damage = (Damage){ key, 0u };
    }
    if (++damage->hits < health) return false;
    *damage = (Damage){ 0 };
    return true;
}

// out: the first touched target this tool works on, with the instance filled for foliage
static const TargetDef* FindTarget(const PhysTouch* touch, ToolID tool, HarvestHit* hit)
{
    const RenderSet* set = &Foliage_GetScene()->surfaceSet;
    for (u32 i = 0; i < touch->numFoliage; i++)
    {
        u32 sparseIdx = EntityIDSparse(touch->foliage[i]);
        sparseIdx -= set->sparseData[sparseIdx].parent;
        HitShake_Stop(sparseIdx); // read and break the object at its rest transform
        if (!Foliage_FindInstance(sparseIdx, &hit->instance)) continue;
        const TargetDef* def = &targetDefs[hit->instance.target];
        if (def->onBreak && def->tool == tool) return def;
    }
    const TargetDef* terrain = &targetDefs[HarvestTarget_Terrain];
    hit->instance = (FoliageInstance){ 0 };
    return touch->terrain && terrain->onBreak && terrain->tool == tool ? terrain : NULL;
}

// objects get pushed away from the character, steadier than the tool's own velocity
static float3 PushDirection(const Gameplay* gp, float3 point)
{
    float3 dir = F3Sub(point, B3VecToFloat3(gp->character.position));
    dir.y = 0.0f;
    return F3NormSafe(dir);
}

static void ApplyHit(const Gameplay* gp, const TargetDef* def, HarvestHit* hit, float3 point)
{
    hit->point = point;
    hit->dir   = PushDirection(gp, point);
    bool terrain = def == &targetDefs[HarvestTarget_Terrain];
    if (ApplyDamage(hit->instance.key, def->health))
        def->onBreak(hit);
    else {
        EmitHitParticles(point, hit->dir, terrain, false);
        if (!terrain) HitShake_Start(&hit->instance, hit->dir);
    }
    AudioPlay3D(AudioEvent(terrain ? "dirt_hit" : "rock_hit"), point);
}

void Harvest_Update(Gameplay* gp, f32 dt)
{
    UpdateDebrisSounds(dt);
    const cAnim* an = &gp->character.anim;
    // another action (jump) or tool took over the swing, or it finished
    if (gHarvest.active && (!gp->character.active || gp->currentTool != gHarvest.tool ||
                            an->actionClip != gHarvest.clip || an->actionState == ActionState_None))
        gHarvest.active = false;

    gp->toolTouching = false;
    if (!gp->toolTipValid || gp->currentTool == ToolNone) {
        gHarvest.hasPrevTip = false;
        return;
    }

    // sweep from last frame so a fast swing can't skip over a target
    float3 tip = gp->toolTip;
    f32 height = tip.y - gp->character.position.y;
    float3 from = gHarvest.hasPrevTip ? gHarvest.prevTip : tip;
    // a speed, not a per frame distance, so every frame rate judges the same swing alike
    bool descending = gHarvest.hasPrevTip && gHarvest.prevTipHeight - height > HARVEST_MIN_DESCENT_SPEED * dt;
    gHarvest.prevTip = tip;
    gHarvest.prevTipHeight = height;
    gHarvest.hasPrevTip = true;

    const Tool* tool = &gp->tools[gp->currentTool - 1];
    PhysTouch touch;
    Physics_OverlapCapsule(from, tip, tool->tipRadius, PhysBit_Foliage | PhysBit_Terrain, &touch);
    gp->toolTouching = touch.numFoliage > 0u;
    if (!gHarvest.active || gHarvest.resolved) return;
    if (an->actionState != ActionState_Play || an->actionPhase < tool->hitDelay) return;
    // looking up a target stops its shake, only do it when a hit can happen
    if (touch.numFoliage == 0u && !touch.terrain) return;

    HarvestHit hit = {0};
    const TargetDef* def = FindTarget(&touch, gHarvest.tool, &hit);
    if (!def || (def->downSwing && !descending)) return;

    gHarvest.resolved = true;
    ApplyHit(gp, def, &hit, tip);
}
