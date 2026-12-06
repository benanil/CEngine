#include "Harvest.h"
#include "HitShake.h"

#include <box3d/box3d.h>

#include "Include/Scene.h"
#include "Debris.h"
#include "Include/Physics.h"
#include "Include/Platform.h"
#include "Include/Audio.h"

#define HARVEST_MAX_DAMAGED  64u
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

static void BreakRock(const HarvestHit* hit)
{
    Foliage_RemoveInstance(&hit->instance);
    Debris_Spawn(hit->instance.debrisSet, &hit->instance.entity, hit->point, hit->dir);
    AudioPlay3D(AudioEvent("rock_break"), hit->point);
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
    else if (!terrain)
        HitShake_Start(&hit->instance, hit->dir);
    AudioPlay3D(AudioEvent(terrain ? "dirt_hit" : "rock_hit"), point);
}

void Harvest_Update(Gameplay* gp, f32 dt)
{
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
