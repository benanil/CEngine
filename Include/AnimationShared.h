#ifndef ANIMATION_SHARED_H
#define ANIMATION_SHARED_H

// The animation pose, written once for Shaders/Animation/AnimationCompute.hlsl and Source/Animation.c.
// Functions and macros only, no operators on vectors and no swizzles, C has neither. No names that are HLSL keywords.
// Include it after GPUStructs.h and after the includer has defined the loaders:
//
//   ANIM_ARG, ANIM_SRC   first parameter and argument of the functions that read animation data, both with the
//                        trailing comma on C, empty on HLSL where the buffers are globals
//   GPUAnimClip AnimClipAt(ANIM_ARG u32 slot)
//   Pose        AnimLoadPose(ANIM_ARG GPUAnimClip clip, u32 slot, u32 frame, u32 node)  one baked fp16 frame
//   u32         AnimParent(ANIM_ARG GPUAnimClip clip, u32 node)                          0xFFFF for a root
//   u32         AnimJointNode(ANIM_ARG GPUAnimClip clip, u32 joint)
//   mat4x4      AnimInvBind(ANIM_ARG GPUAnimClip clip, u32 joint)
//
// HLSL: needs Math.hlsl, Bitpack.hlsl and FLOAT16_SUPPORTED 0, so f16_4 is v128f on both sides

#ifdef __HLSL_VERSION
    #define ANIM_FN
    #define ANIM_M44(mat, row, column) ((mat)[row][column])
    #define AnimAcos(x)              ACos(x)
    #define AnimPackHalf2(a, b)      PackHalf2(f16_2(a, b))
    #define AnimAsU32(x)             asuint(x)
#else
    #define ANIM_FN                  static
    #define ANIM_M44(mat, row, column) ((mat).m[row][column])
    #define AnimAcos(x)              ACosFast(x) // the same formula as ACos of Math.hlsl
    #define AnimPackHalf2(a, b)      PackHalf2((float2){ (a), (b) })
    #define inout
    #define out

    static u32 AnimAsU32(f32 x) { return BitCast(u32, x); }
#endif

// joints past this have no bit in the layer and grip masks
#define ANIM_MASKED_JOINTS 96u

// snorm8, byte 0 is the lowest
ANIM_FN f32 AnimSnorm8(u32 packed, u32 byte)
{
    s32 value = (s32)((packed >> (byte * 8u)) & 255u);
    if (value > 127) value -= 256;
    return Maxf32((f32)value * (1.0f / 127.0f), -1.0f);
}

// +-1 maps to +-BONE_ANGLE_MAX_DEG
ANIM_FN f32 AnimBoneAngle(u32 packed, u32 byte)
{
    return AnimSnorm8(packed, byte) * ((f32)BONE_ANGLE_MAX_DEG * (f32)MATH_DegToRad);
}

// lerp on the shortest way, not normalized: the pose is normalized once after all layers
ANIM_FN v128f AnimQLerp(v128f a, v128f b, f32 t)
{
    if (VecDotf(a, b) < 0.0f) b = VecNeg(b);
    return VecLerp(a, b, t);
}

// the two frames of a clip at a unorm16 phase, x: first frame, y: second, z: share of the second
ANIM_FN float3 AnimFrames(GPUAnimClip clip, u32 ratio)
{
    u32 numFrames = Maxu32(clip.numFrames, 1u);
    f32 frame = ((f32)ratio / 65535.0f) * (f32)numFrames;
    u32 whole = (u32)frame; // never negative
    u32 first = Minu32(whole, numFrames - 1u);
    float3 result;
    result.x = (f32)first;
    result.y = (f32)((first + 1u) % numFrames);
    result.z = frame - (f32)whole;
    return result;
}

ANIM_FN Pose AnimSamplePose(ANIM_ARG GPUAnimClip clip, u32 slot, u32 node, float3 frames)
{
    Pose a = AnimLoadPose(ANIM_SRC clip, slot, (u32)frames.x, node);
    Pose b = AnimLoadPose(ANIM_SRC clip, slot, (u32)frames.y, node);
    Pose result;
    result.translation = VecLerp(a.translation, b.translation, frames.z);
    result.rotation    = AnimQLerp(a.rotation, b.rotation, frames.z);
    return result;
}

// rotates a node by pitch then yaw, skips missing nodes and tiny angles. parentSpace: the turn is in the parent's
// space, so mirrored siblings (the shoulders) turn the same way
ANIM_FN void AnimApplyAngles(inout Pose poses[MAX_BONES], u32 numNodes, u32 node, f32 pitch, f32 yaw, bool parentSpace)
{
    if (node >= numNodes || (Absf32(pitch) <= 0.005f && Absf32(yaw) <= 0.005f)) return;
    v128f turn = QMul(QFromYAngle(yaw), QFromXAngle(pitch));
    v128f rotation = poses[node].rotation;
    if (parentSpace) poses[node].rotation = QMul(rotation, turn);
    else             poses[node].rotation = QMul(turn, rotation);
}

// model space transform of one node from the local poses, before they are flattened
ANIM_FN Pose AnimModelSpace(ANIM_ARG inout Pose poses[MAX_BONES], GPUAnimClip clip, u32 node)
{
    Pose result = poses[node];
    u32 parent = AnimParent(ANIM_SRC clip, node);
    for (u32 depth = 0u; depth < MaxBoneDepth && parent < MAX_BONES; depth++)
    {
        Pose pose = poses[parent];
        result.translation = VecAdd(QMulVec3V(result.translation, pose.rotation), pose.translation);
        result.rotation = QMul(result.rotation, pose.rotation);
        parent = AnimParent(ANIM_SRC clip, parent);
    }
    return result;
}

// two bone IK: bends the knee and swings the hip so the foot moves height units up, the foot keeps its orientation
ANIM_FN void AnimSolveLeg(ANIM_ARG inout Pose poses[MAX_BONES], GPUAnimClip clip, u32 footNode, f32 height)
{
    u32 kneeNode = AnimParent(ANIM_SRC clip, footNode);
    if (kneeNode >= MAX_BONES) return;
    u32 hipNode = AnimParent(ANIM_SRC clip, kneeNode);
    if (hipNode >= MAX_BONES) return;
    Pose hip  = AnimModelSpace(ANIM_SRC poses, clip, hipNode);
    Pose knee = AnimModelSpace(ANIM_SRC poses, clip, kneeNode);
    Pose foot = AnimModelSpace(ANIM_SRC poses, clip, footNode);

    // the w lanes hold nothing here, only the Vec3 functions read these
    v128f a = hip.translation;
    v128f b = knee.translation;
    v128f c = foot.translation;
    v128f target = VecAdd(c, VecSetR(0.0f, height, 0.0f, 0.0f));

    f32 thigh = Maxf32(Vec3LenfV(VecSub(b, a)), 0.0001f);
    f32 shin  = Maxf32(Vec3LenfV(VecSub(c, b)), 0.0001f);
    f32 maxReach = Maxf32((thigh + shin) * 0.999f, Vec3LenfV(VecSub(c, a)));
    f32 reach = Clampf32(Vec3LenfV(VecSub(target, a)), Absf32(thigh - shin) + 0.001f, maxReach);

    v128f u = VecMulf(VecSub(a, b), 1.0f / thigh);
    v128f v = VecMulf(VecSub(c, b), 1.0f / shin);
    // a straight leg has no bend plane, the bias makes the knee go forward
    v128f axis = Vec3NormV(VecAdd(Vec3Cross(u, v), VecSetR(-0.0001f, 0.0f, 0.0f, 0.0f)));
    f32 current = AnimAcos(Clampf32(Vec3DotfV(u, v), -1.0f, 1.0f));
    f32 wanted  = AnimAcos(Clampf32((thigh * thigh + shin * shin - reach * reach) / (2.0f * thigh * shin), -1.0f, 1.0f));
    f32 halfBend = 0.5f * (wanted - current);
    v128f bend = VecMulf(axis, Sin(halfBend));
    VecSetW(bend, Cos(halfBend));

    v128f bentFoot = VecAdd(b, QMulVec3V(VecSub(c, b), bend));
    v128f from = Vec3NormV(VecSub(bentFoot, a));
    v128f to   = Vec3NormV(VecSub(target, a));
    v128f swing = Vec3Cross(from, to);
    VecSetW(swing, 1.0f + Vec3DotfV(from, to));
    swing = QNorm(swing);

    // knee pole: a nearly straight leg has no bend direction of its own, so the knee the IK bends turns over the
    // toes, the more the further it was bent. the toe is the node after the foot, +z is the model's forward
    u32 toeNode = footNode + 1u;
    if (toeNode < clip.numNodes && AnimParent(ANIM_SRC clip, toeNode) == footNode)
    {
        v128f toe = QMulVec3V(poses[toeNode].translation, foot.rotation);
        v128f along = Vec3NormV(VecSub(target, a));
        v128f thighTurned = QMulVec3V(VecSub(b, a), swing);
        v128f kneeSide = VecSub(thighTurned, VecMulf(along, Vec3DotfV(thighTurned, along)));
        v128f flatToe = toe;
        VecSetY(flatToe, 0.0f);
        v128f pole = VecSub(flatToe, VecMulf(along, Vec3DotfV(flatToe, along)));

        if (Vec3LenfV(kneeSide) > 0.001f && Vec3LenfV(pole) > 0.001f)
        {
            kneeSide = Vec3NormV(kneeSide);
            pole = Vec3NormV(pole);
            // a foot that points down or back in a stride says nothing about the knee
            f32 forward = Vec3DotfV(Vec3NormV(toe), VecSetR(0.0f, 0.0f, 1.0f, 0.0f));
            f32 weight = Clampf32((current - wanted) * 2.0f, 0.0f, 1.0f) * Clampf32(forward, 0.0f, 1.0f);
            if (Vec3DotfV(kneeSide, pole) > -0.5f)
            {
                v128f aim = Vec3NormV(VecLerp(kneeSide, pole, weight));
                v128f twist = Vec3Cross(kneeSide, aim);
                VecSetW(twist, 1.0f + Vec3DotfV(kneeSide, aim));
                swing = QMul(swing, QNorm(twist));
            }
        }
    }

    v128f hipParent = QMul(QConjugate(poses[hipNode].rotation), hip.rotation);
    v128f newHip    = QMul(hip.rotation, swing);
    v128f newKnee   = QMul(QMul(knee.rotation, bend), swing);
    poses[hipNode].rotation  = QMul(newHip, QConjugate(hipParent));
    poses[kneeNode].rotation = QMul(newKnee, QConjugate(newHip));
    poses[footNode].rotation = QMul(foot.rotation, QConjugate(newKnee));
}

// lowers the hips to the lower foot, then moves each foot to the ground under it. packed 0 leaves the pose alone
ANIM_FN void AnimApplyFootIK(ANIM_ARG inout Pose poses[MAX_BONES], GPUAnimClip clip, u32 packedHeights)
{
    u32 leftFoot  = CLIP_LEFT_FOOT(clip);
    u32 rightFoot = CLIP_RIGHT_FOOT(clip);
    if (packedHeights == 0u || leftFoot >= clip.numNodes || rightFoot >= clip.numNodes) return;

    f32 left  = AnimSnorm8(packedHeights, 0u) * FOOT_IK_MAX_OFFSET;
    f32 right = AnimSnorm8(packedHeights, 1u) * FOOT_IK_MAX_OFFSET;
    f32 drop = Minf32(0.0f, Minf32(left, right));

    u32 hips = leftFoot;
    for (u32 i = 0u; i < 3u && hips < MAX_BONES; i++)
        hips = AnimParent(ANIM_SRC clip, hips);
    if (hips >= MAX_BONES) return;

    Pose hipsModel = AnimModelSpace(ANIM_SRC poses, clip, hips);
    v128f parentRotation = QMul(QConjugate(poses[hips].rotation), hipsModel.rotation);
    v128f down = QMulVec3V(VecSetR(0.0f, drop, 0.0f, 0.0f), QConjugate(parentRotation));
    VecSetW(down, 0.0f);
    poses[hips].translation = VecAdd(poses[hips].translation, down);

    AnimSolveLeg(ANIM_SRC poses, clip, leftFoot,  left - drop);
    AnimSolveLeg(ANIM_SRC poses, clip, rightFoot, right - drop);
}

// local node transforms of an instance: clip blend with the joint masks, finger grip, neck, spine and arm angles,
// leg IK
ANIM_FN void AnimPoseLocal(ANIM_ARG GPUAnimationInstance anim, inout Pose poses[MAX_BONES])
{
    u32 baseSlot = anim.Idx8x4 & 0xFFu;
    GPUAnimClip data = AnimClipAt(ANIM_SRC baseSlot);
    u32 numNodes = Minu32(data.numNodes, MAX_BONES);
    float3 frames = AnimFrames(data, anim.ratioUnorm16x4[0] & 0xFFFFu);

    for (u32 i = 0u; i < numNodes; i++)
        poses[i] = AnimSamplePose(ANIM_SRC data, baseSlot, i, frames);

    for (u32 a = 1u; a < 4u; a++)
    {
        f32 weight = (f32)((anim.weightsUnorm8x4 >> (a * 8u)) & 0xFFu) / 255.0f;
        if (weight < 0.005f) continue;

        u32 slot = (anim.Idx8x4 >> (a * 8u)) & 0xFFu;
        GPUAnimClip layer = AnimClipAt(ANIM_SRC slot);
        frames = AnimFrames(layer, (anim.ratioUnorm16x4[a >> 1u] >> ((a & 1u) * 16u)) & 0xFFFFu);

        // a layer only moves the joints of its mask (an upper body action)
        for (u32 i = 0u; i < Minu32(Minu32(numNodes, layer.numNodes), ANIM_MASKED_JOINTS); i++)
        {
            if (((anim.activeBoneBitset[(a - 1u) * 3u + (i >> 5u)] >> (i & 31u)) & 1u) == 0u) continue;
            Pose pose = AnimSamplePose(ANIM_SRC layer, slot, i, frames);
            poses[i].translation = VecLerp(poses[i].translation, pose.translation, weight);
            poses[i].rotation = AnimQLerp(poses[i].rotation, pose.rotation, weight);
        }
    }

    // the fingers that hold a tool take the first key of the grip clip over every layer
    if ((anim.gripJoints[0] | anim.gripJoints[1] | anim.gripJoints[2]) != 0u)
    {
        u32 slot = anim.gripClip & 0xFFu;
        GPUAnimClip grip = AnimClipAt(ANIM_SRC slot);
        for (u32 i = 0u; i < Minu32(Minu32(numNodes, grip.numNodes), ANIM_MASKED_JOINTS); i++)
            if (((anim.gripJoints[i >> 5u] >> (i & 31u)) & 1u) != 0u)
                poses[i] = AnimLoadPose(ANIM_SRC grip, slot, 0u, i);
    }

    for (u32 i = 0u; i < numNodes; i++) // normalize only once
        poses[i].rotation = QNorm(poses[i].rotation);

    // procedural offsets, each packed value holds two bones: x = pitch, y = yaw
    u32 neckSpine = anim.neckSpineSnorm8x4;
    AnimApplyAngles(poses, numNodes, CLIP_NECK_NODE(data),  AnimBoneAngle(neckSpine, 0u), AnimBoneAngle(neckSpine, 1u), false);
    AnimApplyAngles(poses, numNodes, CLIP_SPINE_NODE(data), AnimBoneAngle(neckSpine, 2u), AnimBoneAngle(neckSpine, 3u), false);

    // arm raise: rotate both shoulders around their parent's axes so the two sides move the same way
    f32 armPitch = AnimBoneAngle(anim.armSnorm8x4, 0u);
    f32 armYaw   = AnimBoneAngle(anim.armSnorm8x4, 1u);
    AnimApplyAngles(poses, numNodes, CLIP_LEFT_SHOULDER(data),  armPitch, armYaw, true);
    AnimApplyAngles(poses, numNodes, CLIP_RIGHT_SHOULDER(data), armPitch, armYaw, true);

    AnimApplyFootIK(ANIM_SRC poses, data, anim.footIkSnorm8x4 & 0xFFFFu);
}

// local to model space in place. parents come first, the import sorts the nodes
ANIM_FN void AnimFlatten(ANIM_ARG inout Pose poses[MAX_BONES], GPUAnimClip clip)
{
    u32 numNodes = Minu32(clip.numNodes, MAX_BONES);
    for (u32 i = 1u; i < numNodes; i++) // 0 is the root node
    {
        u32 parentIndex = AnimParent(ANIM_SRC clip, i);
        if (parentIndex >= i) continue;
        Pose parent = poses[parentIndex];
        Pose pose = poses[i];
        pose.translation = VecAdd(QMulVec3V(pose.translation, parent.rotation), parent.translation);
        pose.rotation = QMul(pose.rotation, parent.rotation);
        poses[i] = pose;
    }
}

// skin matrix of one joint from flattened poses: bind pose space to the space of the entity
ANIM_FN mat4x4 AnimJointMatrix(ANIM_ARG inout Pose poses[MAX_BONES], GPUAnimClip clip, u32 joint)
{
    Pose pose = poses[AnimJointNode(ANIM_SRC clip, joint)];
    mat4x4 node = M44PositionRotationVec(pose.translation, pose.rotation);
    return M44Multiply(AnimInvBind(ANIM_SRC clip, joint), node);
}

// a skin matrix as the bone buffer holds it: fp16 3x3 and fp32 position
ANIM_FN void AnimPackBone(mat4x4 bone, out u32 words[AnimMtxNumF32])
{
    words[0] = AnimPackHalf2(ANIM_M44(bone, 0, 0), ANIM_M44(bone, 0, 1));
    words[1] = AnimPackHalf2(ANIM_M44(bone, 0, 2), ANIM_M44(bone, 1, 0));
    words[2] = AnimPackHalf2(ANIM_M44(bone, 1, 1), ANIM_M44(bone, 1, 2));
    words[3] = AnimPackHalf2(ANIM_M44(bone, 2, 0), ANIM_M44(bone, 2, 1));
    words[4] = AnimPackHalf2(ANIM_M44(bone, 2, 2), 0.0f);
    words[5] = AnimAsU32(ANIM_M44(bone, 3, 0));
    words[6] = AnimAsU32(ANIM_M44(bone, 3, 1));
    words[7] = AnimAsU32(ANIM_M44(bone, 3, 2));
}

#ifndef __HLSL_VERSION
    #undef inout
    #undef out
#endif

#endif // ANIMATION_SHARED_H
