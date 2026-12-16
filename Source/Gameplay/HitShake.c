#include "HitShake.h"

#include "Include/Scene.h"
#include "Include/Platform.h"
#include "Include/Script.h"

#define HIT_SHAKE_OFFSET     0.12f  // meters along the hit direction
#define HIT_SHAKE_SIDE       0.05f  // meters sideways
#define HIT_SHAKE_PUNCH      0.10f  // scale lost on impact
#define HIT_SHAKE_FREQUENCY  55.0f  // radians per second
#define HIT_SHAKE_SIDE_RATIO 1.37f  // keeps the two axes out of phase
#define HIT_SHAKE_TREE       0.4f   // offset multiplier of trees, they are too tall to punch

typedef struct Shake_
{
    FoliageInstance instance; // entity holds the rest transform
    float3 dir;               // horizontal
    f32    age;
    bool   active;
} Shake;

typedef struct HitShakeState_
{
    Shake shakes[HIT_SHAKE_MAX];
} HitShakeState;

static HitShakeState* gState;
const ScriptState HitShake_State = { "HitShake", (void**)&gState, sizeof(HitShakeState), 1, NULL };

static void Finish(Shake* shake)
{
    const Entity* rest = &shake->instance.entity;
    Foliage_SetInstanceTransform(&shake->instance, rest->position, EntityGetScaleV(rest));
    shake->active = false;
}

void HitShake_Stop(u32 sparseIdx)
{
    for (u32 i = 0; i < HIT_SHAKE_MAX; i++)
        if (gState->shakes[i].active && gState->shakes[i].instance.sparseIdx == sparseIdx)
            Finish(&gState->shakes[i]);
}

void HitShake_Start(const FoliageInstance* instance, float3 dir)
{
    // the caller may have read the instance mid shake, keep the original rest transform
    Shake* slot = NULL;
    for (u32 i = 0; i < HIT_SHAKE_MAX; i++)
    {
        Shake* shake = &gState->shakes[i];
        if (shake->active && shake->instance.key == instance->key) {
            shake->age = 0.0f;
            return;
        }
        if (!slot || (slot->active && (!shake->active || shake->age > slot->age)))
            slot = shake;
    }
    if (slot->active) Finish(slot); // all busy, recycle the oldest

    dir.y = 0.0f;
    *slot = (Shake){ .instance = *instance, .dir = F3NormSafe(dir), .active = true };
}

void HitShake_Update(f32 dt)
{
    for (u32 i = 0; i < HIT_SHAKE_MAX; i++)
    {
        Shake* shake = &gState->shakes[i];
        if (!shake->active) continue;
        shake->age += dt;
        if (shake->age >= HIT_SHAKE_DURATION) {
            Finish(shake);
            continue;
        }
        f32 remaining = 1.0f - shake->age / HIT_SHAKE_DURATION;
        f32 envelope = remaining * remaining;
        f32 phase = shake->age * HIT_SHAKE_FREQUENCY;
        float3 side = { -shake->dir.z, 0.0f, shake->dir.x };
        bool tree = shake->instance.target == HarvestTarget_Wood;
        float3 offset = F3Add(F3MulF(shake->dir, Cos(phase) * HIT_SHAKE_OFFSET * envelope),
                              F3MulF(side, Sin(phase * HIT_SHAKE_SIDE_RATIO) * HIT_SHAKE_SIDE * envelope));
        if (tree) offset = F3MulF(offset, HIT_SHAKE_TREE);
        f32 punch = tree ? 0.0f : HIT_SHAKE_PUNCH;

        const Entity* rest = &shake->instance.entity;
        v128f position = VecAdd(rest->position, VecSetR(offset.x, offset.y, offset.z, 0.0f));
        v128f scale = VecMulf(EntityGetScaleV(rest), 1.0f - punch * envelope);
        // the object can vanish while shaking (chunk streamed out or rebuilt)
        shake->active = Foliage_SetInstanceTransform(&shake->instance, position, scale);
    }
}
