#ifndef CHARACTER_ANIM
#define CHARACTER_ANIM
#include "Include/Scene.h"

#define LOCO_DIRECTIONS 8
#define LOCO_SPEED_ROWS 3
#define MAX_FIDGETS     6

typedef enum ActionState_
{
    ActionState_None,
    ActionState_Squeeze,
    ActionState_MixIn,
    ActionState_Play,
    ActionState_MixOut,
    ActionState_Release
} ActionState;

struct Character;

typedef struct ChrAnim_
{
    AnimationBundleAlloc* animAlloc;
    const GPUAnimClip* clips;
    const mat4x4* invBind;

    u16  locomotion[LOCO_SPEED_ROWS][LOCO_DIRECTIONS];
    u16  fidgets[MAX_FIDGETS];
    u32  upperJoints[3];
    u32  actionJoints[3];
    u32  rng;
    u32  numFidgets;

    f32  animSpeed;
    f32  speed;
    f32  dirAngle;
    f32  moveX;
    f32  moveY;
    f32  lookTurn;
    f32  locoPhase;
    f32  idlePhase;

    f32  fidgetTimer;
    f32  fidgetPhase;
    f32  fidgetGate;
    f32  fidgetWeight;
    u16  fidgetClip;
    bool fidgetPlaying;

    ActionState actionState;
    f32  actionWeight;
    f32  actionPhase;
    f32  actionElapsed;
    f32  actionSpeed;
    f32  actionFade;

    f32  squeeze;
    u16  actionClip;

    f32  airWeight;
    f32  fallPhase;
    u16  fall;

    u16  carve, dig, cut; 
    u16  idle, walk, jogRun, jump;
    u16  strafeRight, jogLeft;
    u16  strafeLeft, jogRight;

    u16  headJoint;
    u16  headTopJoint;
    u16  jointOffset;
    u16  rightHandJoint;
    f32  lookYaw;   // smoothed head turn toward the camera in degrees, tps only
    f32  lookPitch; // smoothed camera pitch in degrees, drives spine and neck
    f32  fpsArmRaise; // degrees both shoulders lift in first person so held tools reach the view
    f32  armRaise;    // smoothed shoulder lift in degrees, eases in and out on camera mode change
    bool jumpRequested;
} cAnim;

void cAnimInit(cAnim* an, const Scene* scene, u32 characterId);

struct Character_;
void cAnimate(Scene* scene, struct Character_* ch, f32 dt);

void cPlayOnce(cAnim* an, u16 anim, f32 mixInTime, f32 speed, bool upperLower);
// freezes the pose and blends back to idle/locomotion, used when a tool hits something
void cStopAction(cAnim* an, f32 mixOutTime);

#endif