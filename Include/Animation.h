
#ifndef _ANIMATION_H
#define _ANIMATION_H

#include "Graphics.h"
#include "Memory.h"
#include "../Math/Matrix.h"
#include "RenderLimits.h"

#if defined(__cplusplus)
extern "C" {
#endif

typedef struct DualQuaternionHalf_ {
    f16 real[4];
    f16 dual[4];
} DualQuaternionHalf;

typedef struct Pose_ {
    v128f translation;
    v128f rotation;
} Pose;

typedef struct AnimNode_
{
    uint8_t numChildren;
    uint8_t childrenStartIndex;
} AnimNode;

typedef struct AnimationBundleAlloc_
{
    u32 frameOffset;
    u32 frameCount;
    u16 skinSlot;
    u16 animOffset;
    u16 animCount;
    u16 neckJoint;
    u16 spineJoint;
    u16 numNodes;
} AnimationBundleAlloc;

#define MAX_BONE_OVERRIDES 512u

// bone matrices written by the cpu in place of the compute result (ragdolls). the data is owned by the caller and
// has to stay valid until the override is cleared
typedef struct BoneOverride_
{
    const u32* bones;    // numJoints * AnimMtxNumF32
    u32        sparseIdx;
    u32        numJoints;
} BoneOverride;

// per scene animation state, owned by Scene. gpu buffers are created lazily on the
// first skinned bundle append so surface only scenes don't pay for them
typedef struct AnimationSystem_
{
    GPUAnimClip animData[MAX_ANIM_COUNT];
    u32* frames[MAX_ANIM_COUNT]; // cpu copy of each clip's baked frames, numNodes poses a frame
    u64 usedAnimSlots[(MAX_ANIM_COUNT + 63u) >> 6];
    u64 usedSkinSlots[(MAX_SKIN_COUNT + 63u) >> 6];
    RangeU32 freeFrameRanges[MAX_ANIM_COUNT];
    RangeAllocator frameAllocator; // animation bone frames (not per frame)
    u32 numAnimations;   // active animation slots
    u32 jointOffset;
    u32 invBindOffset;
    u32 hierarchyOffset;

    SDL_GPUBuffer* boneBuffer;      // per instance bone matrices, written by compute
    SDL_GPUBuffer* poseBuffer;      // baked animation poses, per bone * frame
    SDL_GPUBuffer* hierarchyBuffer;
    SDL_GPUBuffer* dataBuffer;
    SDL_GPUBuffer* jointsBuffer;
    SDL_GPUBuffer* invBindBuffer;
    SDL_GPUBuffer* instanceBuffer;
    GPUAnimationInstance instances[MAX_ANIM_INSTANCES];
    u32 instanceDirtyStart;
    u32 instanceDirtyEnd;

    BoneOverride overrides[MAX_BONE_OVERRIDES];
    u32 numOverrides;
    SDL_GPUTransferBuffer* overrideTransfer; // created with the first override
} AnimationSystem;

void AnimationSystem_Init(AnimationSystem* anims);
void AnimationSystem_Destroy(AnimationSystem* anims);

// bakes the bundle's animations and skin data and uploads only the appended ranges.
// creates the gpu buffers on first use. fail return 0
s32 AnimationSystem_AppendBundle(AnimationSystem* anims, const SceneBundle* bundle, AnimationBundleAlloc* outAlloc);
void AnimationSystem_RemoveBundle(AnimationSystem* anims, AnimationBundleAlloc alloc);

// out: GPU animation slot at ordinal among active animations, 0 when no active animation exists
u32 AnimationSystem_GetNthUsedAnim(const AnimationSystem* anims, u32 ordinal);

// uploads instance assignments to the gpu, instances are indexed by the skinned
// render set's sparse entity id. count is clamped to MAX_ANIM_INSTANCES
void AnimationSystem_UpdateInstances(AnimationSystem* anims, const GPUAnimationInstance* instances, u32 count);

// assigns one animation instance slot, indexed by the skinned render set's sparse id
void AnimationSystem_SetInstance(AnimationSystem* anims, u32 sparseIdx, GPUAnimationInstance instance);

// 0xAABBGGRR srgb, multiplies the base color of everything the instance draws. 0: no tint
static inline void AnimationInstance_SetTint(GPUAnimationInstance* instance, u32 rgba)
{
    instance->armSnorm8x4    = (instance->armSnorm8x4 & 0xFFFFu) | (rgba << 16);
    instance->footIkSnorm8x4 = (instance->footIkSnorm8x4 & 0xFFFFu) | (rgba & 0xFFFF0000u);
}

// uploads dirty CPU-owned animation instance assignments once before animation compute
void AnimationSystem_FlushInstances(AnimationSystem* anims);

// replaces the bones of one instance after every animation dispatch, until cleared
void AnimationSystem_SetBoneOverride(AnimationSystem* anims, u32 sparseIdx, const u32* bones, u32 numJoints);
void AnimationSystem_ClearBoneOverride(AnimationSystem* anims, u32 sparseIdx);
// records the copy of the overrides into the bone buffer, after the animation compute
void AnimationSystem_UploadBoneOverrides(AnimationSystem* anims, SDL_GPUCommandBuffer* cmd);

// the pose of AnimationCompute.hlsl on the cpu (ragdoll start, raycasts, pictures), both build it from
// AnimationShared.h
// local node transforms of an instance: clip blend, joint masks, finger grip, neck, spine and arm angles, leg ik.
// skeleton owns the clips the instance plays, animOffset is its first gpu animation slot
void AnimationPose_Local(const AnimationSystem* anims, const SceneBundle* skeleton, u32 animOffset,
                         const GPUAnimationInstance* instance, Pose local[MAX_BONES]);
// skin matrices of the joints from local node transforms: bind pose space to the space of the entity
void AnimationPose_Matrices(const SceneBundle* skeleton, const Pose local[MAX_BONES], mat4x4 bones[MAX_BONES]);
// a skin matrix as the bone buffer holds it, UnpackGPUBone is the inverse
void AnimationPose_Pack(mat4x4 bone, u32 out[AnimMtxNumF32]);
// the bones an override puts on the instance (a ragdoll). false: there is none
bool AnimationSystem_GetOverrideBones(const AnimationSystem* anims, u32 sparseIdx, mat4x4 bones[MAX_BONES]);

// fail return 0
s32 SceneBundleInitAnimations(const SceneBundle* prefab, Pose pose[MAX_BONES]);

// use negative normTime to sample animation reversely
void SampleSkinnedAnimationPose(const SceneBundle* bundle, Pose pose[MAX_BONES], s32 animIdx, f32 normTime);

u16 FindAnimIndex(const SceneBundle* prefab, const char* name);

mat4x4 UnpackGPUBone(u32 buffer[AnimMtxNumF32]);

#if defined(__cplusplus)
}
#endif

#endif // _ANIMATION_H


