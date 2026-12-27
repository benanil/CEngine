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

struct AnimNode {
    u16 childrenStartIndex;
    u16 numChildren;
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

void WriteBone(mat4x4 bone, uint idx)
{
    uint base = AnimMtxNumF32 * idx;
    outBoneMtx[base + 0] = PackHalf2(f16_2(bone[0][0], bone[0][1]));
    outBoneMtx[base + 1] = PackHalf2(f16_2(bone[0][2], bone[1][0]));
    outBoneMtx[base + 2] = PackHalf2(f16_2(bone[1][1], bone[1][2]));
    outBoneMtx[base + 3] = PackHalf2(f16_2(bone[2][0], bone[2][1]));
    outBoneMtx[base + 4] = PackHalf2(f16_2(bone[2][2], 0.0));
    outBoneMtx[base + 5] = asuint(bone[3].x);
    outBoneMtx[base + 6] = asuint(bone[3].y);
    outBoneMtx[base + 7] = asuint(bone[3].z);
}

f16_4 GetHalf4(StructuredBuffer<uint> buffer, uint idx)
{
    return VecCombine(UnpackHalf2(buffer[idx]), UnpackHalf2(buffer[idx + 1]));
}

bool IsJointActive(in uint activeBoneBitset[9], uint animSlot, uint joint)
{
    if (animSlot == 0) return true;
    if (joint >= 96u) return false;
    uint idx = (animSlot - 1u) * 3u + (joint >> 5u);
    return (activeBoneBitset[idx] >> (joint & 31u)) & 1u;
}

mat4x4 LoadInvBind(uint idx, uint invBindOffset)
{
    return (inverseBindMatrices[invBindOffset + idx]);
}

f16_2x4 LoadPose(uint i, uint frameOffset, uint frame)
{
    const uint AnimPoseSize = 4u;
    uint pose = ((frameOffset + frame) * MAX_BONES + i) * AnimPoseSize;
    f16_2x4 result;
    result[0] = GetHalf4(animPoses, pose + 0);
    result[1] = GetHalf4(animPoses, pose + 2);
    return result;
}

Pose SampleLocal(uint i, GPUAnimClip d, uint2 ab, f16 t)
{
    f16_2x4 a = LoadPose(i, d.frameOffset, ab.x);
    f16_2x4 b = LoadPose(i, d.frameOffset, ab.y);
    Pose res;
    res.translation = VecLerp(a[0], b[0], t);
    res.rotation    = QNlerp(a[1], b[1], t);
    return res;
}

u16 GetParentIndex(u16 idx, uint hierarchyOffset) { 
    return (u16)(animHierarchy[hierarchyOffset + idx] & 0xFFFF); 
}

void FlattenBoneMatrices(uint numNodes, uint hierarchyOffset, inout Pose poses[MAX_BONES])
{
    // 0 is root node
    for (uint idx = 1; idx < numNodes; idx++)
    {
        // if (parentIdx == 0xFFFFu) continue;
        Pose parent = poses[GetParentIndex(idx, hierarchyOffset)];
        Pose pose = poses[idx];
        f16_4 t = QMulVec3V(parent.rotation, pose.translation);
        pose.translation = VecAdd(t, parent.translation);
        pose.rotation = QMul(pose.rotation, parent.rotation);
        poses[idx] = pose;
    }
}

// +-1 maps to +-45 degree
static const f32 MaxBoneAngle = 0.78539816f;

// four snorm8, low byte first
float4 UnpackSnorm8x4(uint packedValue)
{
    int4 v = int4(int(packedValue << 24u), int(packedValue << 16u),
                  int(packedValue << 8u),  int(packedValue)) >> 24;
    return max(float4(v) * (1.0f / 127.0f), -1.0f);
}

// four snorm8 angles (radians)
float4 UnpackSnorm8x4Angles(uint packedValue)
{
    return UnpackSnorm8x4(packedValue) * MaxBoneAngle;
}

// rotates a node by pitch (angles.x, around pitchAxis) then yaw (angles.y) in its local space,
// skips missing nodes and tiny angles
void ApplyBoneAngles(inout Pose poses[MAX_BONES], uint numNodes, uint node, float2 angles)
{
    if (node >= numNodes || all(abs(angles) <= 0.005f)) return;
    f16_4 pitch = QFromXAngle(angles.x);
    f16_4 q = QMul(QFromYAngle(angles.y), pitch);
    poses[node].rotation = QMul(q, poses[node].rotation);
}

// same as ApplyBoneAngles but the rotation is in the parent's space, so mirrored siblings
// (left and right shoulder) turn the same direction
void ApplyParentBoneAngles(inout Pose poses[MAX_BONES], uint numNodes, uint node, float2 angles)
{
    if (node >= numNodes || all(abs(angles) <= 0.005f)) return;
    f16_4 pitch = QFromXAngle(angles.x);
    f16_4 q = QMul(QFromYAngle(angles.y), pitch);
    poses[node].rotation = QMul(poses[node].rotation, q);
}

// model space transform of one node from the local poses, before they are flattened
Pose ModelSpacePose(inout Pose poses[MAX_BONES], uint node, uint hierarchyOffset)
{
    Pose result = poses[node];
    uint parent = GetParentIndex(node, hierarchyOffset);
    for (uint depth = 0; depth < MaxBoneDepth && parent < MAX_BONES; depth++)
    {
        Pose pose = poses[parent];
        result.translation = VecAdd(QMulVec3V(pose.rotation, result.translation), pose.translation);
        result.rotation = QMul(result.rotation, pose.rotation);
        parent = GetParentIndex(parent, hierarchyOffset);
    }
    return result;
}

f16_4 QInverseUnit(f16_4 q)
{
    return q * f16_4(-1.0f, -1.0f, -1.0f, 1.0f);
}

// two bone IK: bends the knee and swings the hip so the foot moves height units up, the foot keeps its orientation
void SolveLeg(inout Pose poses[MAX_BONES], uint footNode, uint hierarchyOffset, float height)
{
    uint kneeNode = GetParentIndex(footNode, hierarchyOffset);
    uint hipNode  = GetParentIndex(kneeNode, hierarchyOffset);
    Pose hip  = ModelSpacePose(poses, hipNode, hierarchyOffset);
    Pose knee = ModelSpacePose(poses, kneeNode, hierarchyOffset);
    Pose foot = ModelSpacePose(poses, footNode, hierarchyOffset);

    float3 a = hip.translation.xyz;
    float3 b = knee.translation.xyz;
    float3 c = foot.translation.xyz;
    float3 target = c + float3(0.0f, height, 0.0f);

    float thigh = max(length(b - a), 0.0001f);
    float shin  = max(length(c - b), 0.0001f);
    float maxReach = max((thigh + shin) * 0.999f, length(c - a));
    float reach = clamp(length(target - a), abs(thigh - shin) + 0.001f, maxReach);

    float3 u = (a - b) / thigh;
    float3 v = (c - b) / shin;
    // a straight leg has no bend plane, the bias makes the knee go forward
    float3 axis = normalize(cross(u, v) + float3(-0.0001f, 0.0f, 0.0f));
    float current = acos(clamp(dot(u, v), -1.0f, 1.0f));
    float wanted  = acos(clamp((thigh * thigh + shin * shin - reach * reach) / (2.0f * thigh * shin), -1.0f, 1.0f));
    float halfBend = 0.5f * (wanted - current);
    f16_4 bend = f16_4(axis * sin(halfBend), cos(halfBend));

    float3 bentFoot = b + QMulVec3(bend, c - b);
    float3 from = normalize(bentFoot - a);
    float3 to   = normalize(target - a);
    f16_4 swing = normalize(f16_4(cross(from, to), 1.0f + dot(from, to)));

    f16_4 hipParent = QMul(QInverseUnit(poses[hipNode].rotation), hip.rotation);
    f16_4 newHip    = QMul(hip.rotation, swing);
    f16_4 newKnee   = QMul(QMul(knee.rotation, bend), swing);
    poses[hipNode].rotation  = QMul(newHip, QInverseUnit(hipParent));
    poses[kneeNode].rotation = QMul(newKnee, QInverseUnit(newHip));
    poses[footNode].rotation = QMul(foot.rotation, QInverseUnit(newKnee));
}

// lowers the hips to the lower foot, then moves each foot to the ground under it. packed 0 leaves the pose alone
void ApplyFootIK(inout Pose poses[MAX_BONES], GPUAnimClip data, uint packedHeights)
{
    uint leftFoot  = data.footNodes & 0xFFFFu;
    uint rightFoot = data.footNodes >> 16u;
    if (packedHeights == 0u || leftFoot >= data.numNodes || rightFoot >= data.numNodes) return;

    float2 height = UnpackSnorm8x4(packedHeights).xy * FOOT_IK_MAX_OFFSET;
    float drop = min(0.0f, min(height.x, height.y));

    uint leftKnee = GetParentIndex(leftFoot, data.hierarchyOffset);
    uint leftHip  = GetParentIndex(leftKnee, data.hierarchyOffset);
    uint hips     = GetParentIndex(leftHip, data.hierarchyOffset);
    Pose hipsModel = ModelSpacePose(poses, hips, data.hierarchyOffset);
    f16_4 parentRotation = QMul(QInverseUnit(poses[hips].rotation), hipsModel.rotation);
    poses[hips].translation.xyz += QMulVec3(QInverseUnit(parentRotation), float3(0.0f, drop, 0.0f));

    SolveLeg(poses, leftFoot,  data.hierarchyOffset, height.x - drop);
    SolveLeg(poses, rightFoot, data.hierarchyOffset, height.y - drop);
}

[numthreads(32, 1, 1)]
void main(uint3 GlobalInvocationID : SV_DispatchThreadID)
{ 
    uint instanceIdx = GlobalInvocationID.x;
    if (instanceIdx >= numInstances) return;
    
    GPUAnimationInstance anim = animInstances[instanceIdx];
    if (anim.weightsUnorm8x4 == 0u) return; // a hidden part or a free slot
    Pose poses[MAX_BONES];
    GPUAnimClip data = animData[anim.Idx8x4 & 0xFFu];

    uint ratio = anim.ratioUnorm16x4[0] & 0xFFFFu;
    f32 animT = UnpackUnorm16(ratio) * float(data.numFrames);
    uint fa = min(uint(Floorf(animT)), data.numFrames - 1u);
    uint2 frameABIdx = uint2(fa, (fa + 1u) % data.numFrames);
    f16 progress = f16(Fractf(animT));

    for (uint i = 0; i < data.numNodes; i++)
        poses[i] = SampleLocal(i, data, frameABIdx, progress);

    for (uint a = 1; a < 4; a++)
    {
        f32 weight = f32((anim.weightsUnorm8x4 >> (a * 8u)) & 0xFFu) / 255.0f;
        if (weight < 0.005f) continue;

        GPUAnimClip layer = animData[(anim.Idx8x4 >> (a * 8u)) & 0xFFu];
        uint packed = (anim.ratioUnorm16x4[a >> 1u] >> ((a & 1u) * 16u)) & 0xFFFFu;
        animT = UnpackUnorm16(packed) * float(layer.numFrames);

        fa = min(uint(Floorf(animT)), layer.numFrames - 1u);
        frameABIdx = uint2(fa, (fa + 1u) % layer.numFrames);
        progress = f16(Fractf(animT));

        for (uint i = 0; i < min(data.numNodes, layer.numNodes); i++)
        {
            if (!IsJointActive(anim.activeBoneBitset, a, i)) continue;
            Pose pose = SampleLocal(i, layer, frameABIdx, progress);
            poses[i].translation = VecLerp(poses[i].translation, pose.translation, weight);
            poses[i].rotation = QNlerp(poses[i].rotation, pose.rotation, weight);
        }
    }

    if (anim.gripJoints[0] | anim.gripJoints[1] | anim.gripJoints[2])
    {
        GPUAnimClip grip = animData[anim.gripClip & 0xFFu];
        for (uint i = 0; i < min(min(data.numNodes, grip.numNodes), 96u); i++)
            if ((anim.gripJoints[i >> 5u] >> (i & 31u)) & 1u)
                poses[i] = SampleLocal(i, grip, uint2(0, 0), f16(0.0f));
    }
    
    for (int i = 0; i < data.numNodes; i++) // normalize only once
        poses[i].rotation = normalize(poses[i].rotation);
    
    // procedural offsets, each packed value holds two bones: x = pitch, y = yaw
    u32 neckNode  =  data.neckSpineNodes & 0xFFFFu;
    u32 spineNode = (data.neckSpineNodes >> 16u) & 0xFFFFu;
    float4 neckSpine = UnpackSnorm8x4Angles(anim.neckSpineSnorm8x4);
    ApplyBoneAngles(poses, data.numNodes, neckNode,  neckSpine.xy);
    ApplyBoneAngles(poses, data.numNodes, spineNode, neckSpine.zw);

    // arm raise: rotate both shoulders around their parent's axes so the two sides move the same way
    float2 arm = UnpackSnorm8x4Angles(anim.armSnorm8x4).xy;
    ApplyParentBoneAngles(poses, data.numNodes,  data.shoulderNodes & 0xFFFFu, arm);
    ApplyParentBoneAngles(poses, data.numNodes, (data.shoulderNodes >> 16u) & 0xFFFFu, arm);

    ApplyFootIK(poses, data, anim.footIkSnorm8x4 & 0xFFFFu);

    FlattenBoneMatrices(data.numNodes, data.hierarchyOffset, poses);

    int numJoints = int(data.numJoints);
    for (u32 i = 0; i < numJoints; i++)
    {
        Pose pose = poses[joints[data.jointOffset + i]];
        mat4x4 mat = (mat4x4)M44PositionRotationVec(pose.translation, pose.rotation);
        mat = M44Multiply(LoadInvBind(i, data.invBindOffset), mat);
        uint outIdx = instanceIdx * MAX_BONES + i;
        WriteBone(mat, outIdx);
    }
    // the last bone slot is never a joint, it carries the tint to SkinnedForward.hlsl
    outBoneMtx[AnimMtxNumF32 * (instanceIdx * MAX_BONES + INSTANCE_TINT_BONE)] =
        (anim.armSnorm8x4 >> 16u) | (anim.footIkSnorm8x4 & 0xFFFF0000u);
}
