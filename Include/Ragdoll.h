#ifndef C_RAGDOLL
#define C_RAGDOLL

#include "Animation.h"
#include <box3d/math_functions.h>
#include <box3d/id.h>

// ragdolls of skinned entities: one box3d capsule body per listed bone, joined by limited joints. the bones are built on
// the cpu from the bodies and override the animation compute (AnimationSystem_SetBoneOverride). the entity itself stays
// with the caller, which places it where Ragdoll_GetState says so culling and shadows follow the body.
// the bodies stay (asleep once at rest) so the player can walk into them, Ragdoll_Interact does that. only when a
// newer one needs its place a ragdoll freezes: no bodies, the last pose stays

#define RAGDOLL_MAX_BONES      16u
#define RAGDOLL_MAX            1023u // ragdolls that exist, frozen ones too
#define RAGDOLL_MAX_SIMULATING 1023u

typedef enum RagdollJoint_
{
    RagdollJoint_Ball,  // cone around the bone's rest direction and a twist limit
    RagdollJoint_Hinge  // one axis, limits measured from the rest pose
} RagdollJoint;

// the first bone of a list is the root (pelvis). the parent of a bone is its nearest ancestor node that is in the list,
// bones that are not in it follow their parent as they were at death
typedef struct RagdollBoneDef_
{
    const char* node;
    const char* tip;        // node the capsule reaches to, NULL: a ball of radius
    f32         radius;     // meters
    u32         joint;      // RagdollJoint
    f32         cone;       // ball: degrees
    f32         minAngle;   // ball: twist limit, hinge: angle limit. degrees
    f32         maxAngle;
    float3      axis;       // hinge axis in entity space: +x left, +y up, +z forward
} RagdollBoneDef;

// sparse ids of the skinned set that show the same skeleton
typedef struct RagdollRange_ { u32 sparse, numEntities; } RagdollRange;
#define RAGDOLL_MAX_EXTRA 4u

typedef struct RagdollDesc_
{
    AnimationSystem*      anims;
    const SceneBundle*    bundle;
    u32                   animOffset;    // first gpu animation slot of the bundle
    u32                   sparse;        // first sparse id of the entity, its primitives follow
    u32                   numEntities;
    // clothes: entities of other bundles with the same joint order and inverse binds, they follow the body
    RagdollRange          extra[RAGDOLL_MAX_EXTRA];
    u32                   numExtra;
    const RagdollBoneDef* bones;
    u32                   numBones;
    v128f                 position;      // of the entity
    v128f                 rotation;      // of the entity
    v128f                 modelRotation; // the part of rotation that only turns the model upright
    f32                   scale;         // of the entity
    f32                   worldPerMeter;
    f32                   gravityScale;
    float3                velocity;      // world units per second, of every body
    float3                push;          // added velocity of the whole body, given at the second bone of the list
} RagdollDesc;

typedef struct RagdollState_
{
    float3 position; // where the entity goes (rotation and scale stay as at the start)
    float3 ground;   // below the root bone
} RagdollState;

// starts from the pose the instance has now. 0 when it failed
u32  Ragdoll_Start(const RagdollDesc* desc);
// once per frame, before the states are read: the bones of every moving ragdoll from its bodies, on the job system
void Ragdoll_UpdateAll(f32 dt);
// where it was at the last Ragdoll_UpdateAll (or its start). false: the handle is not alive
bool Ragdoll_GetState(u32 handle, RagdollState* out);
// once per frame: a player moving through bodies kicks them along. also switches off the bodies far from the player,
// the terrain has colliders only near the camera. feet and height and radius in world units, velocity per second
void Ragdoll_Interact(float3 feet, f32 height, f32 radius, float3 velocity);
// the skin matrix of a joint: bind pose space to the space of the entity. false: the handle is not alive
bool Ragdoll_GetJoint(u32 handle, u32 joint, mat4x4* out);

// the capsules of every ragdoll with bodies, as gizmo lines. once per frame
void Ragdoll_DebugDraw(void);
typedef struct RagdollBoneHit_
{
    u32         ragdoll; // handle
    u32         bone;    // index in the RagdollBoneDef list
    u32         node;    // in the bundle
    const char* name;    // of the node
} RagdollBoneHit;

// which bone a physics shape is, for box3d queries (mask PhysBit_Debris). false: not a ragdoll's shape
bool Ragdoll_FromShape(b3ShapeId shape, RagdollBoneHit* out);

// removes bodies and bone overrides
void Ragdoll_Stop(u32 handle);

#endif // C_RAGDOLL
