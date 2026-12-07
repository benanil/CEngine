#ifndef GAMEPLAY_H
#define GAMEPLAY_H

#include "CharacterAnim.h"
#include "DynamicMover.h"

enum {
    ToolNone,
    ToolAxe,
    ToolPickaxe,
    ToolShovel,
    NumTools
};
typedef u32 ToolID;

typedef struct Character_
{
    v128f         size;
    v128f         rotation;
    SceneBundle*  bundle;
    SparseData*   sparse;
    cAnim anim;
    DynamicMover mover;

    b3Vec3 groundNormal;
    b3Vec3 position;
    b3Vec3 velocity;

    f32 currentSpeed;
    f32 scale;

    EntityID entity;
    f32  xRotation;
    f32  yRotation;
    u32  numEntities;
    bool grounded;
    bool groundClose; // 2x longer ray check to ground than grounded
    bool active;
    bool jumped;
} Character;

typedef struct Tool_
{
    v128f offset; // VecSetR(-0.05, 0.4f, -0.176f, 0.0f)
    float3 euler; // -142.0f, 91, 140
    EntityID id;
    f32 scale;
    u32 numEntity;
    float3 tip;    // contact point on the working part, in mesh units
    f32 tipRadius; // meters
    f32 hitDelay;  // swing animation phase (0..1) before contacts count, skips the wind up
} Tool;

typedef struct Gameplay_
{
    union {
        struct {
            Tool axe;
            Tool pickAxe;
            Tool shovel;
        };
        Tool tools[NumTools-1];
    };
    struct SDL_GPUTransferBuffer* boneTransfer;
    Scene* scene;
    mat4x4 headBoneMat;
    mat4x4 headTopBoneMat;
    mat4x4 handBoneMat;

    float3 toolTip;          // world position of the held tool's contact point
    bool   toolTipValid;
    bool   toolTouching;     // contact point overlaps foliage or terrain, tints the gizmo
    float3 cameraOffset;     // { 0.0f, -1.33, 0.3f };
    float  gravity;          // -25.0f;
    float  groundMinNormalY; // 0.7f;
    float  moveTolerance;    // 0.001f;
    float  cameraXRotation;  // MATH_HalfPI;
    
    ToolID  currentTool;
    float    padd[3];

    Character character;
} Gameplay;

void Gameplay_Init();

void Gameplay_InitEvents();

void Gameplay_Update(f32 dt);

void Gameplay_Destroy();

void Gameplay_UseBones(SDL_GPUFence* fence);

v128f Gameplay_GetCharacterPivot(Entity* character);

void SpawnCharacter(Character* ch, Scene* scene, Entity* entity, u32 bundleId);

void CharacterMovement(Gameplay* gp, Entity* character, f32 dt);

void Character_Destroy(Character* ch);

#endif