#include "Harvest.h"

#include <box3d/box3d.h>

#include "Include/Scene.h"
#include "Include/Camera.h"
#include "Include/BVH.h"
#include "Include/Debris.h"
#include "Include/Platform.h"
#include "Math/Quaternion.h"

#define HARVEST_MAX_DAMAGED     64u
#define HARVEST_FPS_REACH_BONUS 0.5f
#define HARVEST_RAY_OVERSHOOT   1.25f // continue a bit past the ground point
#define HARVEST_MIN_HEAD_HEIGHT 0.5f  // below this the bone readback is not valid yet

extern Camera g_Camera;

typedef struct HarvestHit_
{
    FoliageInstance instance; // zeroed for terrain hits
    float3 point;
    float3 dir;
} HarvestHit;

typedef void (*HarvestBreakFn)(const HarvestHit* hit);

typedef struct ToolDef_
{
    f32 impactPhase;
    f32 reach; // horizontal distance of the ground point in front of the character, 0: tool can't hit
} ToolDef;

typedef struct TargetDef_
{
    HarvestBreakFn onBreak; // NULL: not harvestable yet
    ToolID tool;
    u32    health;          // hits before onBreak, 1 or less: every hit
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
}

static ToolDef gTools[NumTools] = {
    [ToolAxe]     = { .impactPhase = 0.45f, .reach = 2.5f },
    [ToolPickaxe] = { .impactPhase = 0.45f, .reach = 2.5f },
    [ToolShovel]  = { .impactPhase = 0.50f, .reach = 2.0f }
};

static const TargetDef targetDefs[HarvestTarget_Count] = {
    [HarvestTarget_Rock]    = { .tool = ToolPickaxe, .health = 3, .onBreak = BreakRock },
    [HarvestTarget_Wood]    = { .tool = ToolAxe,     .health = 3, .onBreak = NULL },
    [HarvestTarget_Terrain] = { .tool = ToolShovel,  .health = 1, .onBreak = NULL }
};

static struct
{
    Damage damaged[HARVEST_MAX_DAMAGED]; // ring, oldest half broken object forgets its damage
    u32    nextDamaged;
    ToolID tool;
    u16    clip;
    bool   active;
    bool   resolved;
} gHarvest;

f32* Harvest_ImpactPhase(ToolID tool)
{
    return &gTools[tool].impactPhase;
}

void Harvest_Swing(Character* ch, ToolID tool, u16 anim)
{
    if (gHarvest.active) return;
    cPlayOnce(&ch->anim, anim, 0.35f, 1.0f, true);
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

// TPS: from the character's head down to the ground in front of it, FPS: along the view
static float3 SwingRay(const Gameplay* gp, f32 reach, float3* origin)
{
    const Character* ch = &gp->character;
    if (g_Camera.mode == CameraMode_FPS)
    {
        *origin = g_Camera.position;
        return F3MulF(F3Norm(g_Camera.front), reach + HARVEST_FPS_REACH_BONUS);
    }

    float3 feet = B3VecToFloat3(ch->position);
    float3 head = Vec3Get(M44ExtractPositionV(gp->headBoneMat));
    if (head.y < HARVEST_MIN_HEAD_HEIGHT) head = (float3){ 0.0f, VecGetY(ch->size), 0.0f };

    float3 forward = QMulVec3((float3){ 0.0f, 0.0f, 1.0f }, ch->rotation);
    forward.y = 0.0f;
    forward = F3NormSafe(forward);

    *origin = F3Add(feet, head);
    float3 ground = F3Add(feet, F3MulF(forward, reach));
    return F3MulF(F3Sub(ground, *origin), HARVEST_RAY_OVERSHOOT);
}

static void ResolveHit(const Gameplay* gp, ToolID tool)
{
    f32 reach = gTools[tool].reach;
    if (reach <= 0.0f) return;

    float3 origin;
    float3 ray = SwingRay(gp, reach, &origin);
    f32 length = Sqrtf(F3Dot(ray, ray));
    float3 dir = F3NormSafe(ray);

    BVHHit rayHit = {0};
    rayHit.hit.t = FLT_MAX;
    // terrain is in the mask so it occludes objects behind it
    if (!Physics_PhysicsRaycastPick(Vec3Load(&origin.x), Vec3Load(&dir.x), length, &rayHit,
                                    PhysBit_Foliage | PhysBit_Terrain))
        return;

    HarvestHit hit = {0};
    hit.point = F3Add(origin, F3MulF(dir, rayHit.hit.t));
    hit.dir   = dir;

    u32 target = HarvestTarget_Terrain;
    u32 key = 0u;
    if (rayHit.skinnedSet != 0xFFFFFFFFu)
    {
        if (rayHit.scene != Foliage_GetScene()) return;
        const RenderSet* set = &Foliage_GetScene()->surfaceSet;
        u32 sparseIdx = EntityIDSparse(rayHit.entityID);
        sparseIdx -= set->sparseData[sparseIdx].parent;
        if (!Foliage_FindInstance(sparseIdx, &hit.instance)) return;
        target = hit.instance.target;
        key = hit.instance.key;
    }

    const TargetDef* def = &targetDefs[target];
    if (!def->onBreak || def->tool != tool) return;
    if (ApplyDamage(key, def->health))
        def->onBreak(&hit);
}

void Harvest_Update(Gameplay* gp)
{
    if (!gHarvest.active) return;
    const cAnim* an = &gp->character.anim;

    // another action (jump) took over the swing, or it finished
    if (!gp->character.active || an->actionClip != gHarvest.clip || an->actionState == ActionState_None)
    {
        gHarvest.active = false;
        return;
    }
    if (gHarvest.resolved || an->actionState < ActionState_Play) return;
    if (an->actionState == ActionState_Play && an->actionPhase < gTools[gHarvest.tool].impactPhase) return;

    gHarvest.resolved = true;
    ResolveHit(gp, gHarvest.tool);
}
