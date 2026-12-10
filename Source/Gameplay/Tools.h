#ifndef TOOLS_H
#define TOOLS_H

#include "CharacterAnim.h"

// tools the character holds in the right hand: how they attach, which swing they play,
// where their contact point is. Gameplay owns loading, selection and the tool array

enum {
    ToolNone,
    ToolAxe,
    ToolPickaxe,
    ToolShovel,
    ToolTorch,
    NumTools
};
typedef u32 ToolID;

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
    float3 tip;        // contact point on the working part, in mesh units
    f32 tipRadius;     // meters
    f32 hitDelay;      // swing animation phase (0..1) before contacts count, skips the wind up
} Tool;

// manual attach, contact points and swing timing of every tool, indexed by ToolID - 1
void Tools_Init(Tool tools[NumTools - 1]);

// reads Socket_<Tool> nodes of the character, a tool without one keeps its manual attach.
// sockets are authored at the character's own size, characterScale is the scale it spawns with
void Tools_LoadSockets(Tool tools[NumTools - 1], const SceneBundle* character, f32 characterScale);

// swing animation of a tool, the fall clip for tools without a swing
u16 Tools_GetAnim(ToolID tool, const cAnim* anim);

// moves the tool entities to the hand (normalized joint matrix, character space) and draws the contact gizmo.
// out: world position of the contact point. false when the tool is not spawned
bool Tools_Hold(const Tool* tool, RenderSet* surfaceSet, mat4x4 hand, v128f characterPos, bool touching, float3* outTip);

// hides or shows every entity of a tool, tools not in hand are hidden
void Tools_SetHidden(const Tool* tool, RenderSet* surfaceSet, bool hidden);

// rows of the character window for the held tool
void Tools_EditUI(Tool* tool);

#endif // TOOLS_H
