#define INT16_SUPPORTED   0
#define FLOAT16_SUPPORTED 0
#pragma pack_matrix(row_major)

#include "../../Include/RenderLimits.h"
#include "../Bitpack.hlsl"
#include "../Math.hlsl"
#include "../CommonStructs.hlsl"

struct Pose {
    f16_4 translation;
    f16_4 rotation;
};

StructuredBuffer<uint>               animPoses             : register(t0); // per bone * frame
StructuredBuffer<uint>               animHierarchy         : register(t1); // per skin * bone
StructuredBuffer<GPUAnimClip>      animData              : register(t2); // per animation
StructuredBuffer<uint>               joints                : register(t3); // per instance * bone
StructuredBuffer<mat4x4>             inverseBindMatrices   : register(t4); // per skin * bone
StructuredBuffer<GPUAnimationInstance>  animInstances         : register(t5); // per instance 

RWStructuredBuffer<uint> outBoneMtx : register(u0, space1); // per instance * bone

cbuffer params : register(b0, space2)
{
    int numInstances;
};

// the loaders of Include/AnimationShared.h
#define ANIM_ARG
#define ANIM_SRC

f16_4 GetHalf4(uint idx)
{
    return VecCombine(UnpackHalf2(animPoses[idx]), UnpackHalf2(animPoses[idx + 1]));
}

GPUAnimClip AnimClipAt(uint slot)
{
    return animData[slot];
}

Pose AnimLoadPose(GPUAnimClip clip, uint slot, uint frame, uint node)
{
    const uint AnimPoseSize = 4u;
    uint base = ((clip.frameOffset + frame) * MAX_BONES + node) * AnimPoseSize;
    Pose result;
    result.translation = GetHalf4(base + 0);
    result.rotation    = GetHalf4(base + 2);
    return result;
}

uint AnimParent(GPUAnimClip clip, uint node)
{
    return animHierarchy[clip.hierarchyOffset + node] & 0xFFFF;
}

uint AnimJointNode(GPUAnimClip clip, uint joint)
{
    return joints[clip.jointOffset + joint];
}

mat4x4 AnimInvBind(GPUAnimClip clip, uint joint)
{
    return inverseBindMatrices[clip.invBindOffset + joint];
}

#include "../../Include/AnimationShared.h"

[numthreads(32, 1, 1)]
void main(uint3 GlobalInvocationID : SV_DispatchThreadID)
{
    uint instanceIdx = GlobalInvocationID.x;
    if (instanceIdx >= numInstances) return;

    GPUAnimationInstance anim = animInstances[instanceIdx];
    if (anim.weightsUnorm8x4 == 0u) return; // a hidden part or a free slot

    Pose poses[MAX_BONES];
    AnimPoseLocal(anim, poses);
    GPUAnimClip data = animData[anim.Idx8x4 & 0xFFu];
    AnimFlatten(poses, data);

    for (uint i = 0; i < min(data.numJoints, MAX_BONES); i++)
    {
        uint words[AnimMtxNumF32];
        AnimPackBone(AnimJointMatrix(poses, data, i), words);
        uint base = AnimMtxNumF32 * (instanceIdx * MAX_BONES + i);
        for (uint w = 0; w < AnimMtxNumF32; w++)
            outBoneMtx[base + w] = words[w];
    }
    // the last bone slot is never a joint, it carries the tint to SkinnedForward.hlsl
    outBoneMtx[AnimMtxNumF32 * (instanceIdx * MAX_BONES + INSTANCE_TINT_BONE)] =
        (anim.armSnorm8x4 >> 16u) | (anim.footIkSnorm8x4 & 0xFFFF0000u);
}
