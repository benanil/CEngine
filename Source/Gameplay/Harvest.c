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
#include "Include/Script.h"

#define HARVEST_MAX_DAMAGED  64u
#define HARVEST_FALLEN_HITS    3u // axe hits that break a fallen trunk into logs
#define HARVEST_STUMP_HITS     3u // axe hits that break a stump, it drops one log
#define HARVEST_PIECES_PER_HIT 2u // wedge pieces of a tree's cut band one axe hit knocks out
#define HARVEST_MAX_PENDING  16u // delayed debris sounds
#define HARVEST_MIN_DESCENT_SPEED 0.3f // m/s the contact point has to drop to count as a down swing
#define HARVEST_HIT_MIXOUT 0.12f // seconds the swing pose takes to blend back to idle after a hit

// terrain voxels are 1m apart, a radius much below this misses them and digs nothing
#define HARVEST_DIG_RADIUS   1.6f
#define HARVEST_DIG_DEPTH    0.6f // meters the surface drops at the center of one dig
#define HARVEST_DIG_SOFTNESS 0.6f

typedef struct HarvestHit_
{
    FoliageInstance instance; // zeroed for terrain hits
    float3 point;
    float3 dir;
    float3 fallDir;  // direction of the first hit on the object, a tree falls this way
} HarvestHit;

typedef void (*HarvestBreakFn)(const HarvestHit* hit);

typedef struct TargetDef_
{
    HarvestBreakFn onBreak; // NULL: not harvestable yet
    ToolID tool;
    u32    health;          // hits before onBreak, 1 or less: every hit
    bool   downSwing;       // only a descending tool hits
} TargetDef;

typedef struct HitFx_
{
    const char* sound;
    f32  dust[3];
    f32  chip[3];
    bool sparks; // flash and hot sparks, stone only
} HitFx;

typedef struct Damage_
{
    u32    key;
    u32    hits;
    float3 dir; // of the first hit
} Damage;

typedef struct PendingSound_
{
    AudioEventID event;
    float3 position;
    f32    delay; // seconds left
} PendingSound;

static const HitFx hitFx[HarvestTarget_Count] = {
    [HarvestTarget_Rock]    = { "rock_hit", { 0.55f, 0.52f, 0.48f }, { 0.60f, 0.57f, 0.50f }, true  },
    [HarvestTarget_Wood]    = { "axe_chop_tree", { 0.50f, 0.40f, 0.28f }, { 0.72f, 0.52f, 0.28f }, false },
    [HarvestTarget_Terrain] = { "dirt_hit", { 0.42f, 0.32f, 0.22f }, { 0.35f, 0.25f, 0.15f }, false }
};

typedef struct DebrisSounds_
{
    PendingSound pending[HARVEST_MAX_PENDING];
    u32 numPending;
    PCG pcg;
} DebrisSounds;

typedef struct Swing_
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
} Swing;

typedef struct HarvestState_
{
    DebrisSounds sounds;
    Swing        swing;
} HarvestState;

static HarvestState* gState;

static void InitState(void* data)
{
    ((HarvestState*)data)->sounds.pcg = (PCG){ 0x853c49e6748fea9bULL, 0xda3e39cb94b95bdbULL };
}
const ScriptState Harvest_State = { "Harvest", (void**)&gState, sizeof(HarvestState), 1, InitState };

static f32 DebrisRandom(f32 min, f32 max)
{
    return RepeatMinMaxF32(PCGNext(&gState->sounds.pcg), min, max);
}

// chunks hitting the ground after the break: a few quiet clatters at random places, times and pitches
// (pitch comes from the rock_debris event's random range)
static void QueueDebrisSounds(float3 point)
{
    AudioEventID debris = AudioEvent("rock_debris");
    u32 count = 5u + PCGNext(&gState->sounds.pcg) % 5u;
    f32 time = 0.0f;
    for (u32 i = 0; i < count && gState->sounds.numPending < HARVEST_MAX_PENDING; i++)
    {
        time += DebrisRandom(0.03f, 0.22f);
        gState->sounds.pending[gState->sounds.numPending++] = (PendingSound){
            .event    = debris,
            .position = { point.x + DebrisRandom(-1.2f, 1.2f), point.y, point.z + DebrisRandom(-1.2f, 1.2f) },
            .delay    = time
        };
    }
}

static void QueueSound(AudioEventID event, float3 position, f32 delay)
{
    if (gState->sounds.numPending >= HARVEST_MAX_PENDING) return;
    gState->sounds.pending[gState->sounds.numPending++] = (PendingSound){ .event = event, .position = position, .delay = delay };
}

static void UpdateDebrisSounds(f32 dt)
{
    for (u32 i = 0; i < gState->sounds.numPending;)
    {
        PendingSound* sound = &gState->sounds.pending[i];
        sound->delay -= dt;
        if (sound->delay > 0.0f) { i++; continue; }
        AudioPlay3D(sound->event, sound->position);
        *sound = gState->sounds.pending[--gState->sounds.numPending];
    }
}

static void SetParticleColor(f32* out, f32 r, f32 g, f32 b, f32 a)
{
    out[0] = r; out[1] = g; out[2] = b; out[3] = a;
}

// leaves shaken out of a crown, square sprites that flutter down
static void EmitLeaves(float3 center, f32 radius, u32 count)
{
    ParticleEmitter leaves = ParticleEmitterDefault();
    leaves.position   = center;
    leaves.direction  = (float3){ 0.0f, 1.0f, 0.0f };
    leaves.count      = count;
    leaves.coneAngle  = 1.5f;
    leaves.speedMin   = 0.2f; leaves.speedMax = 1.6f;
    leaves.lifeMin    = 1.8f; leaves.lifeMax  = 3.5f;
    leaves.sizeStart  = 0.11f; leaves.sizeEnd = 0.09f;
    leaves.sizeJitter = 0.5f;
    leaves.radius     = radius;
    SetParticleColor(leaves.colorStart, 0.22f, 0.36f, 0.09f, 1.0f);
    SetParticleColor(leaves.colorEnd, 0.30f, 0.32f, 0.08f, 0.0f);
    leaves.gravity    = 0.25f;
    leaves.drag       = 1.6f;
    leaves.spin       = 5.0f;
    leaves.texture    = ParticleTex_FadeEdges;
    leaves.flags      = PARTICLE_FLAG_COLLIDE;
    leaves.friction   = 0.9f;
    leaves.bounce     = 0.05f;
    Particles_Emit(&leaves);
}

// impact: a flash and hot sparks (rock only), a puff of dust, stretched chips and a few chunky tumbling
// pieces. everything leaves along the surface bounce direction, a break adds a shockwave and lingering smoke
static void EmitHitParticles(float3 point, float3 dir, u32 target, bool broke)
{
    float3 up = F3Add(F3MulF(dir, 0.6f), (float3){ 0.0f, 0.8f, 0.0f });
    const HitFx* fx = &hitFx[target];
    const f32* tint = fx->dust;

    // dust puff, an eroding flipbook sprite
    ParticleEmitter dust = ParticleEmitterDefault();
    dust.position   = point;
    dust.direction  = up;
    dust.count      = broke ? 40u : 14u;
    dust.coneAngle  = 0.9f;
    dust.speedMin   = 0.4f; dust.speedMax = broke ? 3.0f : 1.8f;
    dust.lifeMin    = 0.7f; dust.lifeMax  = broke ? 1.8f : 1.2f;
    dust.sizeStart  = 0.25f; dust.sizeEnd = broke ? 1.8f : 1.1f;
    dust.sizeJitter = 0.35f;
    dust.radius     = 0.15f;
    SetParticleColor(dust.colorStart, tint[0], tint[1], tint[2], 0.5f);
    SetParticleColor(dust.colorEnd, tint[0], tint[1], tint[2], 0.0f);
    dust.drag       = 2.0f;
    dust.gravity    = -0.05f; // dust drifts up slowly
    dust.spin       = 0.6f;
    dust.texture    = ParticleTex_Dissolve;
    dust.frames     = PARTICLE_DISSOLVE_FRAMES;
    Particles_Emit(&dust);

    // stretched chips that bounce and slide
    ParticleEmitter chips = ParticleEmitterDefault();
    chips.position   = point;
    chips.direction  = up;
    chips.count      = broke ? 22u : 8u;
    chips.coneAngle  = 1.1f;
    chips.speedMin   = 2.0f; chips.speedMax = 6.5f;
    chips.lifeMin    = 0.5f; chips.lifeMax  = 1.0f;
    chips.sizeStart  = 0.06f; chips.sizeEnd = 0.03f;
    chips.sizeJitter = 0.5f;
    chips.radius     = 0.05f;
    SetParticleColor(chips.colorStart, fx->chip[0], fx->chip[1], fx->chip[2], 1.0f);
    SetParticleColor(chips.colorEnd, fx->chip[0], fx->chip[1], fx->chip[2], 0.0f);
    chips.gravity    = 1.0f;
    chips.flags      = PARTICLE_FLAG_COLLIDE | PARTICLE_FLAG_STRETCH;
    chips.stretch    = 0.02f;
    chips.texture    = ParticleTex_Streak;
    chips.friction   = 0.6f;
    chips.bounce     = 0.35f;
    chips.drag       = 0.3f;
    Particles_Emit(&chips);

    // chunky tumbling pieces, square sprites that spin and settle on the ground
    ParticleEmitter chunks = chips;
    chunks.count     = broke ? 10u : 3u;
    chunks.speedMin  = 1.5f; chunks.speedMax = 4.5f;
    chunks.lifeMin   = 0.8f; chunks.lifeMax  = 1.4f;
    chunks.sizeStart = 0.09f; chunks.sizeEnd = 0.08f;
    chunks.flags     = PARTICLE_FLAG_COLLIDE;
    chunks.spin      = 9.0f;
    chunks.texture   = ParticleTex_FadeEdges;
    chunks.friction  = 0.5f;
    chunks.bounce    = 0.3f;
    Particles_Emit(&chunks);

    if (fx->sparks)
    {
        // hot sparks and a short flash where the pick struck the stone
        ParticleEmitter sparks = ParticleEmitterDefault();
        sparks.position   = point;
        sparks.direction  = up;
        sparks.count      = broke ? 26u : 12u;
        sparks.coneAngle  = 1.2f;
        sparks.speedMin   = 4.0f; sparks.speedMax = 10.0f;
        sparks.lifeMin    = 0.25f; sparks.lifeMax = 0.6f;
        sparks.sizeStart  = 0.045f; sparks.sizeEnd = 0.015f;
        sparks.sizeJitter = 0.5f;
        sparks.radius     = 0.03f;
        SetParticleColor(sparks.colorStart, 1.0f, 0.85f, 0.45f, 1.0f);
        SetParticleColor(sparks.colorEnd, 1.0f, 0.3f, 0.05f, 0.0f);
        sparks.gravity    = 1.0f;
        sparks.drag       = 0.4f;
        sparks.emissive   = 6.0f;
        sparks.spin       = 0.0f;
        sparks.texture    = ParticleTex_Streak;
        sparks.flags      = PARTICLE_FLAG_ADDITIVE | PARTICLE_FLAG_COLLIDE | PARTICLE_FLAG_STRETCH;
        sparks.stretch    = 0.03f;
        sparks.bounce     = 0.4f;
        Particles_Emit(&sparks);

        ParticleEmitter flash = ParticleEmitterDefault();
        flash.position   = point;
        flash.count      = 1u;
        flash.coneAngle  = 0.0f;
        flash.speedMin   = flash.speedMax = 0.0f;
        flash.lifeMin    = flash.lifeMax = 0.12f;
        flash.sizeStart  = broke ? 1.1f : 0.6f; flash.sizeEnd = 0.1f;
        flash.sizeJitter = 0.0f;
        flash.radius     = 0.0f;
        SetParticleColor(flash.colorStart, 1.0f, 0.8f, 0.5f, 0.9f);
        SetParticleColor(flash.colorEnd, 1.0f, 0.5f, 0.2f, 0.0f);
        flash.gravity = 0.0f; flash.drag = 0.0f; flash.spin = 0.0f;
        flash.emissive   = 4.0f;
        flash.texture    = ParticleTex_Star4;
        flash.flags      = PARTICLE_FLAG_ADDITIVE;
        Particles_Emit(&flash);
    }

    if (broke)
    {
        // shockwave ring and slow smoke left behind
        ParticleEmitter ring = ParticleEmitterDefault();
        ring.position   = point;
        ring.count      = 1u;
        ring.coneAngle  = 0.0f;
        ring.speedMin   = ring.speedMax = 0.0f;
        ring.lifeMin    = ring.lifeMax = 0.35f;
        ring.sizeStart  = 0.4f; ring.sizeEnd = 3.5f;
        ring.sizeJitter = 0.0f;
        ring.radius     = 0.0f;
        SetParticleColor(ring.colorStart, tint[0] + 0.2f, tint[1] + 0.2f, tint[2] + 0.2f, 0.4f);
        SetParticleColor(ring.colorEnd, tint[0] + 0.2f, tint[1] + 0.2f, tint[2] + 0.2f, 0.0f);
        ring.gravity = 0.0f; ring.drag = 0.0f; ring.spin = 0.0f;
        ring.texture    = ParticleTex_Ring;
        Particles_Emit(&ring);

        ParticleEmitter smoke = dust;
        smoke.count     = 16u;
        smoke.speedMin  = 0.2f; smoke.speedMax = 1.0f;
        smoke.lifeMin   = 2.0f; smoke.lifeMax = 3.0f;
        smoke.sizeStart = 0.6f; smoke.sizeEnd = 2.6f;
        SetParticleColor(smoke.colorStart, tint[0] * 0.8f, tint[1] * 0.8f, tint[2] * 0.8f, 0.3f);
        SetParticleColor(smoke.colorEnd, tint[0], tint[1], tint[2], 0.0f);
        Particles_Emit(&smoke);
    }
}

static void BreakRock(const HarvestHit* hit)
{
    EmitHitParticles(hit->point, hit->dir, HarvestTarget_Rock, true);
    Foliage_RemoveInstance(&hit->instance);
    Debris_Spawn(hit->instance.debrisSet, &hit->instance.entity, hit->point, hit->dir);
    AudioPlay3D(AudioEvent("rock_break"), hit->point);
    AudioPlay3D(AudioEvent("rock_break_body"), hit->point);
    QueueDebrisSounds(hit->point);
}

void Harvest_LandTree(float3 base, float3 tip)
{
    float3 trunk = F3Sub(tip, base);
    float3 middle = F3Add(base, F3MulF(trunk, 0.5f));
    float3 crown = F3Add(base, F3MulF(trunk, 0.75f));
    EmitHitParticles(middle, (float3){ 0 }, HarvestTarget_Wood, true);
    EmitHitParticles(crown, (float3){ 0 }, HarvestTarget_Terrain, true);
    EmitLeaves(crown, 2.5f, 90u);
    AudioPlay3D(AudioEvent("tree_thud"), middle);
    AudioPlay3D(AudioEvent("leaves_rustle"), crown);
}

// the band of the cut gives way: the rest of the tree tips over, a stump stays
static void FellTree(const HarvestHit* hit)
{
    float3 dir = F3Dot(hit->fallDir, hit->fallDir) > 0.0f ? hit->fallDir : hit->dir;
    EmitHitParticles(hit->point, hit->dir, HarvestTarget_Wood, true);

    // a standing tree felled in one go is split first, the tree being cut is already gone from the foliage
    if (!Debris_IsCutTree(hit->instance.key))
    {
        FoliageTreeCut cut;
        bool cuttable = Foliage_GetTreeCut(&hit->instance, &cut) && Debris_BeginCut(&hit->instance, &cut);
        Foliage_RemoveInstance(&hit->instance);
        if (!cuttable) Debris_Fell(hit->instance.bundleIdx, &hit->instance.entity, dir, DebrisLand_Tree);
    }
    Debris_FellCut(hit->instance.key, dir, DebrisLand_Tree);
    AudioPlay3D(AudioEvent("tree_snap"), hit->point);
    QueueSound(AudioEvent("tree_creak"), hit->point, DEBRIS_FELL_DELAY * 0.4f);
}

static void DigTerrain(const HarvestHit* hit)
{
    EmitHitParticles(hit->point, hit->dir, HarvestTarget_Terrain, false);
    Terrain_SculptSphere(hit->point, HARVEST_DIG_RADIUS, -HARVEST_DIG_DEPTH, HARVEST_DIG_SOFTNESS);
}

static const TargetDef targetDefs[HarvestTarget_Count] = {
    [HarvestTarget_Rock]    = { .tool = ToolPickaxe, .health = 3, .onBreak = BreakRock, .downSwing = true },
    [HarvestTarget_Wood]    = { .tool = ToolAxe,     .health = 4, .onBreak = FellTree },
    [HarvestTarget_Terrain] = { .tool = ToolShovel,  .health = 1, .onBreak = DigTerrain, .downSwing = true }
};

void Harvest_Swing(Character* ch, ToolID tool, u16 anim)
{
    if (gState->swing.active) return;
    cPlayOnce(&ch->anim, anim, 0.35f, 2.0f, true);
    AudioPlay3D(AudioEvent("tool_swing"), B3VecToFloat3(ch->position));
    gState->swing.tool     = tool;
    gState->swing.clip     = anim;
    gState->swing.active   = true;
    gState->swing.resolved = false;
}

// out: true when this hit used up the object's health. state is the damage including this hit
static bool ApplyDamage(u32 key, u32 health, float3 dir, Damage* state)
{
    if (health <= 1u)
    {
        *state = (Damage){ key, 1u, dir };
        return true;
    }

    Damage* damage = NULL;
    for (u32 i = 0; i < HARVEST_MAX_DAMAGED && !damage; i++)
        if (gState->swing.damaged[i].key == key) damage = &gState->swing.damaged[i];

    if (!damage)
    {
        damage = &gState->swing.damaged[gState->swing.nextDamaged++ % HARVEST_MAX_DAMAGED];
        *damage = (Damage){ key, 0u, dir };
    }
    damage->hits++;
    *state = *damage;
    if (damage->hits < health) return false;
    *damage = (Damage){ 0 };
    return true;
}

// out: the first touched target this tool works on, with the instance filled for foliage.
// fxTarget: the first touched surface with hit effects whatever the tool, HarvestTarget_None if nothing
static const TargetDef* FindTarget(const PhysTouch* touch, ToolID tool, HarvestHit* hit, u32* fxTarget)
{
    *fxTarget = HarvestTarget_None;
    const RenderSet* set = &Foliage_GetScene()->surfaceSet;
    for (u32 i = 0; i < touch->numFoliage; i++)
    {
        u32 sparseIdx = EntityIDSparse(touch->foliage[i]);
        sparseIdx -= set->sparseData[sparseIdx].parent;
        HitShake_Stop(sparseIdx); // read and break the object at its rest transform
        if (!Foliage_FindInstance(sparseIdx, &hit->instance) && !Debris_FindCutTree(sparseIdx, &hit->instance)) continue;
        u32 target = hit->instance.target;
        if (*fxTarget == HarvestTarget_None && hitFx[target].sound) *fxTarget = target;
        const TargetDef* def = &targetDefs[target];
        if (def->onBreak && def->tool == tool) return def;
    }
    if (touch->terrain && *fxTarget == HarvestTarget_None) *fxTarget = HarvestTarget_Terrain;
    const TargetDef* terrain = &targetDefs[HarvestTarget_Terrain];
    hit->instance = (FoliageInstance){ .target = HarvestTarget_Terrain };
    return touch->terrain && terrain->onBreak && terrain->tool == tool ? terrain : NULL;
}


// objects get pushed away from the character, steadier than the tool's own velocity
static float3 PushDirection(const Gameplay* gp, float3 point)
{
    float3 dir = F3Sub(point, B3VecToFloat3(gp->character.position));
    dir.y = 0.0f;
    return F3NormSafe(dir);
}

// the wrong tool bounces off: a metal clank and the surface's particles, no damage
static void GlanceHit(const Gameplay* gp, u32 target, float3 point)
{
    EmitHitParticles(point, PushDirection(gp, point), target, false);
    AudioPlay3D(AudioEvent("tool_clank"), point);
}

// the fallen trunk of a cut tree: a few axe hits and it breaks into logs. its damage is kept under another key than
// the standing tree's
static void HitFallenTree(const Gameplay* gp, u32 treeKey, float3 point)
{
    float3 dir = PushDirection(gp, point);
    Damage damage;
    bool split = ApplyDamage(WangHash(treeKey ^ 0xFA11E7u) | 1u, HARVEST_FALLEN_HITS, dir, &damage);
    EmitHitParticles(point, dir, HarvestTarget_Wood, split);
    AudioPlay3D(AudioEvent(hitFx[HarvestTarget_Wood].sound), point);

    float3 middle;
    if (split && Debris_SplitFallen(treeKey, &middle))
    {
        EmitLeaves(middle, 3.0f, 60u);
        AudioPlay3D(AudioEvent("tree_snap"), middle);
    }
    else EmitLeaves(point, 1.0f, 8u);
}

// the stump of a felled tree, its damage is kept under another key than the tree's and the fallen trunk's
static void HitStump(const Gameplay* gp, u32 treeKey, float3 point)
{
    float3 dir = PushDirection(gp, point);
    Damage damage;
    bool broke = ApplyDamage(WangHash(treeKey ^ 0x57B0BBu) | 1u, HARVEST_STUMP_HITS, dir, &damage);
    EmitHitParticles(point, dir, HarvestTarget_Wood, broke);
    AudioPlay3D(AudioEvent(hitFx[HarvestTarget_Wood].sound), point);

    float3 top;
    if (broke && Debris_BreakStump(treeKey, &top))
    {
        EmitLeaves(top, 1.5f, 20u);
        AudioPlay3D(AudioEvent("tree_snap"), top);
    }
}

static void ApplyHit(const Gameplay* gp, const TargetDef* def, HarvestHit* hit, float3 point)
{
    hit->point = point;
    hit->dir   = PushDirection(gp, point);
    u32 target = hit->instance.target;
    Damage damage;
    bool broke = ApplyDamage(hit->instance.key, def->health, hit->dir, &damage);
    hit->fallDir = damage.dir;
    if (broke)
        def->onBreak(hit);
    else {
        EmitHitParticles(point, hit->dir, target, false);
        bool cutting = false;
        if (target == HarvestTarget_Wood)
        {
            // the first hit swaps the tree for its cut version, every hit knocks wedge pieces out where the axe lands
            cutting = Debris_IsCutTree(hit->instance.key);
            FoliageTreeCut cut;
            if (!cutting && Foliage_GetTreeCut(&hit->instance, &cut) && Debris_BeginCut(&hit->instance, &cut))
            {
                Foliage_RemoveInstance(&hit->instance);
                cutting = true;
            }
            if (cutting) Debris_CutHit(hit->instance.key, point, HARVEST_PIECES_PER_HIT);
        }
        if (target != HarvestTarget_Terrain && !cutting) HitShake_Start(&hit->instance, hit->dir);
        if (target == HarvestTarget_Wood)
        {
            float3 crown = EntityGetPos(&hit->instance.entity);
            crown.y += Debris_ObjectHeight(&hit->instance.entity) * 0.7f;
            EmitLeaves(crown, 2.0f, 18u);
        }
    }
    AudioPlay3D(AudioEvent(hitFx[target].sound), point);
}

void Harvest_Update(Gameplay* gp, f32 dt)
{
    UpdateDebrisSounds(dt);
    const cAnim* an = &gp->character.anim;
    // another action (jump) or tool took over the swing, or it finished
    if (gState->swing.active && (!gp->character.active || gp->currentTool != gState->swing.tool ||
                            an->actionClip != gState->swing.clip || an->actionState == ActionState_None))
        gState->swing.active = false;

    gp->toolTouching = false;
    if (!gp->toolTipValid || gp->currentTool == ToolNone) {
        gState->swing.hasPrevTip = false;
        return;
    }

    // sweep from last frame so a fast swing can't skip over a target
    float3 tip = gp->toolTip;
    f32 height = tip.y - gp->character.position.y;
    float3 from = gState->swing.hasPrevTip ? gState->swing.prevTip : tip;
    // a speed, not a per frame distance, so every frame rate judges the same swing alike
    bool descending = gState->swing.hasPrevTip && gState->swing.prevTipHeight - height > HARVEST_MIN_DESCENT_SPEED * dt;
    gState->swing.prevTip = tip;
    gState->swing.prevTipHeight = height;
    gState->swing.hasPrevTip = true;

    const Tool* tool = &gp->tools[gp->currentTool - 1];
    PhysTouch touch;
    Physics_OverlapCapsule(from, tip, tool->tipRadius, PhysBit_Foliage | PhysBit_Terrain, &touch);
    gp->toolTouching = touch.numFoliage > 0u || touch.terrain;
    if (!gState->swing.active || gState->swing.resolved) return;
    if (an->actionState != ActionState_Play || an->actionPhase < tool->hitDelay) return;
    // a fallen trunk is not a physics collider of the foliage, the tool is tested against it directly
    u32 fallenKey;
    if (gState->swing.tool == ToolAxe && Debris_FindFallen(from, tip, tool->tipRadius, &fallenKey))
    {
        gState->swing.resolved = true;
        cStopAction(&gp->character.anim, HARVEST_HIT_MIXOUT);
        HitFallenTree(gp, fallenKey, tip);
        return;
    }
    u32 stumpKey;
    if (gState->swing.tool == ToolAxe && Debris_FindStump(from, tip, tool->tipRadius, &stumpKey))
    {
        gState->swing.resolved = true;
        HitStump(gp, stumpKey, tip);
        return;
    }
    // looking up a target stops its shake, only do it when a hit can happen
    if (touch.numFoliage == 0u && !touch.terrain) return;

    HarvestHit hit = {0};
    u32 fxTarget;
    const TargetDef* def = FindTarget(&touch, gState->swing.tool, &hit, &fxTarget);
    if (!def)
    {
        if (fxTarget == HarvestTarget_None) return;
        gState->swing.resolved = true;
        cStopAction(&gp->character.anim, HARVEST_HIT_MIXOUT);
        GlanceHit(gp, fxTarget, tip);
        return;
    }
    if (def->downSwing && !descending) return;

    gState->swing.resolved = true;
    cStopAction(&gp->character.anim, HARVEST_HIT_MIXOUT);
    ApplyHit(gp, def, &hit, tip);
}
