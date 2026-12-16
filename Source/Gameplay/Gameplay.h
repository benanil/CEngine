#ifndef GAMEPLAY_H
#define GAMEPLAY_H

#include "CharacterAnim.h"
#include "DynamicMover.h"
#include "Tools.h"

#define BONE_READBACK_COUNT 3 // matches GPU frames in flight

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

// entry points of the module, called through GameplayModule.c. the engine calls Include/Script.h
void Game_Init(void);       // once per run, not after a reload
void Game_InitDevice(void); // gpu resources, once per run
void Game_Update(f32 dt);
void Game_UpdateBones(void);
void Game_UseBones(void);
void Game_Destroy(void);
void Game_OpenScene(void* ctx, void* scene);
void Game_BeforeDestroyScene(void* ctx, void* scene);
void Game_AfterPhysics(void* ctx, void* unused);
void Game_Reload(void);
bool Game_Busy(void);

v128f Gameplay_GetCharacterPivot(Entity* character);

void SpawnCharacter(Character* ch, Scene* scene, Entity* entity, u32 bundleId);

void CharacterMovement(Gameplay* gp, Entity* character, f32 dt);
void CharacterApplyTransform(Gameplay* gp);

void Character_Destroy(Character* ch);

#endif