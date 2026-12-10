#ifndef GAMEPLAY_H
#define GAMEPLAY_H

#include "CharacterAnim.h"
#include "DynamicMover.h"

#define BONE_READBACK_COUNT 3 // matches GPU frames in flight

enum {
    ToolNone,
    ToolAxe,
    ToolPickaxe,
    ToolShovel,
    ToolTorch,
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
    // held in the right hand through the character's Socket_<Tool> node (child of the RightHand joint,
    // authored in Biker.blend): tool mesh space -> hand joint space
    v128f socketPos;   // meters, hand joint space
    v128f socketRot;   // quaternion
    // used when the character has no socket for the tool: offset along the tool axes, degrees
    v128f offset;
    float3 euler;
    EntityID id;
    f32 scale;         // mesh units -> meters, the socket's when there is one
    f32 manualScale;
    bool hasSocket;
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
            Tool torch;
        };
        Tool tools[NumTools-1];
    };
    // bone readback ring, a slot is busy while its fence is not NULL
    struct SDL_GPUTransferBuffer* boneTransfer[BONE_READBACK_COUNT];
    struct SDL_GPUFence* boneFence[BONE_READBACK_COUNT];
    u32  boneWrite;
    bool bonesValid; // bone matrices below hold a finished readback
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

// dispatches animation and queues a bone readback, never waits on the GPU
void Gameplay_UpdateBones(void);

void Gameplay_UseBones(void);

v128f Gameplay_GetCharacterPivot(Entity* character);

void SpawnCharacter(Character* ch, Scene* scene, Entity* entity, u32 bundleId);

void CharacterMovement(Gameplay* gp, Entity* character, f32 dt);

void Character_Destroy(Character* ch);

#endif