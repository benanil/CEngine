
/******************************************************************************************
*  Purpose:                                                                               *
*    Play Blend and Mix Animations Trigger and Transition Between animations              *
*    Can Play Seperate animations on Upper Body and Lower Body: Sword Slash while Walking *
*    Can Rotate The Head and Spine of humanoid character independently,                   *
*    Allows to look around and turn the body                                              *
*  Good To Know:                                                                          *
*    Stores bone matrices into M33x4Half format and sends to GPU within Textures      *
*    Scale interpolation is disabled for now                                              *
*  Author:                                                                                *
*    Anilcan Gulkaya 2026 anilcangulkaya7@gmail.com github @benanil                       *
*******************************************************************************************/

#include "Include/Animation.h"
#include "Include/Platform.h"
#include "Include/Algorithm.h"
#include "Include/Graphics.h"
#include "Include/GLTFParser.h"
#include "Include/FileSystem.h"
#include "Include/Memory.h"
#include "Include/Random.h"
#include "Include/Bitset.h"
#include "Math/Half.h"


static void StoreHalf4(u32* dst, v128f src)
{
    u64 res;
    Float4ToHalf4V(&res, src);
    dst[0] = (u32)(res & 0xFFFFFFFFull);
    dst[1] = (u32)(res >> 32);
}

static u32 AnimationBundleFrameCount(const SceneBundle* bundle)
{
    u32 frameCount = 0u;
    for (u32 animIdx = 0u; animIdx < (u32)bundle->numAnimations; animIdx++)
        frameCount += (u32)(bundle->animations[animIdx].duration * ANIM_NUM_FRAMES);
    return frameCount;
}

void AnimationSystem_Init(AnimationSystem* anims)
{
    MemsetZero(anims, sizeof(*anims));
    anims->instanceDirtyStart = MAX_ANIM_INSTANCES;
    RangeAlloc_Init(&anims->frameAllocator, anims->freeFrameRanges, MAX_ANIM_COUNT, MAX_GPU_ANIM_FRAMES);
}

void AnimationSystem_Destroy(AnimationSystem* anims)
{
    if (anims->boneBuffer)      SDL_ReleaseGPUBuffer(g_GPUDevice, anims->boneBuffer);
    if (anims->poseBuffer)      SDL_ReleaseGPUBuffer(g_GPUDevice, anims->poseBuffer);
    if (anims->hierarchyBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, anims->hierarchyBuffer);
    if (anims->dataBuffer)      SDL_ReleaseGPUBuffer(g_GPUDevice, anims->dataBuffer);
    if (anims->jointsBuffer)    SDL_ReleaseGPUBuffer(g_GPUDevice, anims->jointsBuffer);
    if (anims->invBindBuffer)   SDL_ReleaseGPUBuffer(g_GPUDevice, anims->invBindBuffer);
    if (anims->instanceBuffer)  SDL_ReleaseGPUBuffer(g_GPUDevice, anims->instanceBuffer);
    if (anims->overrideTransfer) SDL_ReleaseGPUTransferBuffer(g_GPUDevice, anims->overrideTransfer);
    MemsetZero(anims, sizeof(*anims));
}

static void AnimationSystem_EnsureBuffers(AnimationSystem* anims)
{
    if (anims->poseBuffer) return;
    // bone matrices are fp16 (AnimMtxNumF32 u32 each) -> ~2.4 MB
    const size_t maxBoneMatrices = (size_t)AnimMtxNumF32 * sizeof(u32) * MAX_BONES * MAX_ANIM_INSTANCES;
    const size_t poseBytes       = (size_t)MAX_BONES * MAX_GPU_ANIM_FRAMES * ANIM_POSE_NUM_INT32 * sizeof(u32);
    const size_t hierarchyBytes  = (size_t)MAX_SKIN_COUNT * ANIM_NODE_COUNT * sizeof(u32);
    const size_t jointBytes      = (size_t)MAX_BONES * MAX_SKIN_COUNT * sizeof(u32);
    const size_t invBindBytes    = (size_t)MAX_BONES * MAX_SKIN_COUNT * INV_BIND_NUM_INT32 * sizeof(u32);
    // zero joint matrices collapse every skinned vertex into one point until the first animation dispatch.
    // start every bone as identity (the bind pose) so an entity is never invisible before it is animated
    const u32 numBoneSlots = (u32)(MAX_BONES * MAX_ANIM_INSTANCES);
    ArenaMark boneMark = ArenaSave(&GlobalArena);
    u32* identityBones = (u32*)ArenaAllocZero(&GlobalArena, maxBoneMatrices);
    const u32 halfOneZero = PackHalf2((float2){ 1.0f, 0.0f });
    for (u32 i = 0; i < numBoneSlots; i++)
    {
        u32* bone = identityBones + (size_t)i * AnimMtxNumF32;
        bone[0] = halfOneZero; // m00, m01
        bone[2] = halfOneZero; // m11, m12
        bone[4] = halfOneZero; // m22
    }
    anims->boneBuffer      = CreateBuffer(identityBones, maxBoneMatrices, BReadRasterBit | BWriteComputeBit, "CPJointMatrices");
    ArenaRestore(&GlobalArena, boneMark);
    anims->poseBuffer      = CreateBuffer(NULL, poseBytes      , BReadCompute, "CPAnimPoses");
    anims->hierarchyBuffer = CreateBuffer(NULL, hierarchyBytes , BReadCompute, "CPAnimHierarchy");
    anims->dataBuffer      = CreateBuffer(NULL, sizeof(anims->animData), BReadCompute, "CPAnimationData");
    anims->jointsBuffer    = CreateBuffer(NULL, jointBytes     , BReadCompute, "CPjointsBuffer ");
    anims->invBindBuffer   = CreateBuffer(NULL, invBindBytes   , BReadCompute, "CPinvBindBuffer");
    anims->instanceBuffer  = CreateBuffer(NULL, MAX_ANIM_INSTANCES * sizeof(GPUAnimationInstance), BReadCompute, "CPAnimationInstances");
}

static int AnimationGetGPUData(AnimationSystem* anims, const SceneBundle* bundle, Pose poses[MAX_BONES], int animIdx,
                               u32 animSlot, u32 frameOffset, u32 jointOffset, u32 invBindOffset, u32 hierarchyOffset)
{
    const AAnimation* animation = &bundle->animations[animIdx];
    const ASkin*      skin      = &bundle->skins[0];
    int numFrames = (int)(animation->duration * ANIM_NUM_FRAMES);

    // bake into transient scratch and upload only this animation's frame range
    size_t bakeBytes = (size_t)numFrames * MAX_BONES * ANIM_POSE_NUM_INT32 * sizeof(u32);
    ArenaMark mark = ArenaSave(&GlobalArena);
    u32* bakedPoses = (u32*)ArenaAllocZero(&GlobalArena, bakeBytes);

    // a clip only writes the nodes it animates: start from the rest pose, else the nodes it leaves alone keep what
    // the clips baked before it wrote into them
    SceneBundleInitAnimations(bundle, poses);

    int numPose = 0;
    for (int i = 0; i < numFrames; i++)
    {
        float norm = (float)i / (float)numFrames;
        SampleSkinnedAnimationPose(bundle, poses, animIdx, norm);
        for (int poseIdx = 0; poseIdx < bundle->numNodes; poseIdx++)
        {
            u32* outPose = bakedPoses + ((numPose + poseIdx) * ANIM_POSE_NUM_INT32);
            StoreHalf4(outPose, poses[poseIdx].translation);
            StoreHalf4(outPose + 2, poses[poseIdx].rotation);
        }
        numPose += MAX_BONES;
    }

    if (numFrames > 0)
        UpdateGPUBuffer(anims->poseBuffer, bakedPoses, bakeBytes,
                        (size_t)frameOffset * MAX_BONES * ANIM_POSE_NUM_INT32 * sizeof(u32));
    ArenaRestore(&GlobalArena, mark);
    anims->animData[animSlot] = (GPUAnimClip){
        .frameOffset     = frameOffset,
        .numFrames       = (u32)numFrames,
        .rootNode        = (u32)bundle->rootNode,
        .numJoints       = (u32)skin->numJoints,
        .duration        = animation->duration,
        .jointOffset     = jointOffset,
        .invBindOffset   = invBindOffset,
        .hierarchyOffset = hierarchyOffset,
        .numNodes        = (u16)bundle->numNodes
    };
    return numFrames;
}

static bool StoreBundleSkinGPUData(AnimationSystem* anims, const SceneBundle* bundle, u32 jointOffset, u32 invBindOffset, u32 hierarchyOffset)
{
    const ASkin* skin = &bundle->skins[0];
    if (jointOffset + (u32)skin->numJoints > MAX_BONES * MAX_SKIN_COUNT ||
        invBindOffset + (u32)skin->numJoints > MAX_BONES * MAX_SKIN_COUNT ||
        hierarchyOffset + (u32)bundle->numNodes > MAX_SKIN_COUNT * ANIM_NODE_COUNT)
    {
        AX_WARN("animation skin GPU data capacity exceeded joints=%d hierarchy=%d", jointOffset, hierarchyOffset);
        return false;
    }

    ArenaMark mark = ArenaSave(&GlobalArena);
    u32* hierarchy = (u32*)ArenaAllocZero(&GlobalArena, (size_t)bundle->numNodes * sizeof(u32));
    u32* joints    = (u32*)ArenaAllocZero(&GlobalArena, (size_t)skin->numJoints * sizeof(u32));
    u32* invBind   = (u32*)ArenaAllocZero(&GlobalArena, (size_t)skin->numJoints * INV_BIND_NUM_INT32 * sizeof(u32));

    for (int i = 0; i < bundle->numNodes; i++)
    {
        const ANode* node = &bundle->nodes[i];
        hierarchy[i] = node->parent >= 0 ? (u32)node->parent : 0xFFFFu;
    }

    for (int i = 0; i < skin->numJoints; i++)
        joints[i] = (u32)skin->joints[i];

    const mat4x4* inv = (const mat4x4*)skin->inverseBindMatrices;
    MemCopy(invBind, inv, sizeof(mat4x4) * skin->numJoints);

    if (bundle->numNodes > 0)
        UpdateGPUBuffer(anims->hierarchyBuffer, hierarchy, (size_t)bundle->numNodes * sizeof(u32),
                        (size_t)hierarchyOffset * sizeof(u32));
    if (skin->numJoints > 0)
    {
        UpdateGPUBuffer(anims->jointsBuffer, joints, (size_t)skin->numJoints * sizeof(u32),
                        (size_t)jointOffset * sizeof(u32));
        UpdateGPUBuffer(anims->invBindBuffer, invBind, (size_t)skin->numJoints * INV_BIND_NUM_INT32 * sizeof(u32),
                        (size_t)invBindOffset * INV_BIND_NUM_INT32 * sizeof(u32));
    }
    ArenaRestore(&GlobalArena, mark);
    return true;
}

void AnimationSystem_UpdateInstances(AnimationSystem* anims, const GPUAnimationInstance* instances, u32 count)
{
    if (!anims || !instances || count == 0) return;
    count = Minu32(count, MAX_ANIM_INSTANCES);
    MemCopy(anims->instances, instances, count * sizeof(GPUAnimationInstance));
    anims->instanceDirtyStart = 0u;
    anims->instanceDirtyEnd = Maxu32(anims->instanceDirtyEnd, count);
}

void AnimationSystem_SetInstance(AnimationSystem* anims, u32 sparseIdx, GPUAnimationInstance instance)
{
    if (!anims || sparseIdx >= MAX_ANIM_INSTANCES) return;
    anims->instances[sparseIdx] = instance;
    anims->instanceDirtyStart = Minu32(anims->instanceDirtyStart, sparseIdx);
    anims->instanceDirtyEnd = Maxu32(anims->instanceDirtyEnd, sparseIdx + 1u);
}

void AnimationSystem_FlushInstances(AnimationSystem* anims)
{
    if (!anims || !anims->instanceBuffer || anims->instanceDirtyStart >= anims->instanceDirtyEnd) return;
    u32 count = anims->instanceDirtyEnd - anims->instanceDirtyStart;
    UpdateGPUBufferCycle(anims->instanceBuffer,
                    anims->instances + anims->instanceDirtyStart,
                    count * sizeof(GPUAnimationInstance),
                    anims->instanceDirtyStart * sizeof(GPUAnimationInstance), true);
    anims->instanceDirtyStart = MAX_ANIM_INSTANCES;
    anims->instanceDirtyEnd = 0u;
}

// bytes of override bones uploaded in one frame
#define BONE_OVERRIDE_UPLOAD_BYTES (1u << 20)

void AnimationSystem_SetBoneOverride(AnimationSystem* anims, u32 sparseIdx, const u32* bones, u32 numJoints)
{
    if (!anims || !bones || sparseIdx >= MAX_ANIM_INSTANCES) return;
    u32 i = 0;
    while (i < anims->numOverrides && anims->overrides[i].sparseIdx != sparseIdx) i++;
    if (i == MAX_BONE_OVERRIDES) { AX_WARN("too many bone overrides"); return; }
    if (i == anims->numOverrides) anims->numOverrides++;
    anims->overrides[i] = (BoneOverride){ .bones = bones, .sparseIdx = sparseIdx, .numJoints = Minu32(numJoints, MAX_BONES) };
}

void AnimationSystem_ClearBoneOverride(AnimationSystem* anims, u32 sparseIdx)
{
    if (!anims) return;
    for (u32 i = 0; i < anims->numOverrides; i++)
    {
        if (anims->overrides[i].sparseIdx != sparseIdx) continue;
        anims->overrides[i] = anims->overrides[--anims->numOverrides];
        return;
    }
}

void AnimationSystem_UploadBoneOverrides(AnimationSystem* anims, SDL_GPUCommandBuffer* cmd)
{
    if (anims->numOverrides == 0u || !anims->boneBuffer) return;
    if (!anims->overrideTransfer)
    {
        SDL_GPUTransferBufferCreateInfo info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = BONE_OVERRIDE_UPLOAD_BYTES };
        anims->overrideTransfer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &info);
        if (!anims->overrideTransfer) { AX_WARN("bone override transfer buffer: %s", SDL_GetError()); return; }
    }
    u8* mapped = (u8*)SDL_MapGPUTransferBuffer(g_GPUDevice, anims->overrideTransfer, true);
    if (!mapped) { AX_WARN("bone override map: %s", SDL_GetError()); return; }

    // the primitives of one model share their bones, those are copied once
    u32 offsets[MAX_BONE_OVERRIDES];
    u32 used = 0u, count = 0u;
    for (; count < anims->numOverrides; count++)
    {
        const BoneOverride* o = &anims->overrides[count];
        u32 bytes = o->numJoints * AnimMtxNumF32 * (u32)sizeof(u32);
        if (count > 0u && anims->overrides[count - 1u].bones == o->bones) { offsets[count] = offsets[count - 1u]; continue; }
        if (used + bytes > BONE_OVERRIDE_UPLOAD_BYTES) { AX_WARN("bone override upload buffer is full"); break; }
        MemCopy(mapped + used, o->bones, bytes);
        offsets[count] = used;
        used += bytes;
    }
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, anims->overrideTransfer);

    SDL_GPUCopyPass* copyPass = SDL_BeginGPUCopyPass(cmd);
    for (u32 i = 0; i < count; i++)
    {
        const BoneOverride* o = &anims->overrides[i];
        if (o->numJoints == 0u) continue;
        SDL_UploadToGPUBuffer(copyPass,
            &(SDL_GPUTransferBufferLocation){ .transfer_buffer = anims->overrideTransfer, .offset = offsets[i] },
            &(SDL_GPUBufferRegion){ .buffer = anims->boneBuffer,
                                    .offset = o->sparseIdx * MAX_BONES * AnimMtxNumF32 * (u32)sizeof(u32),
                                    .size   = o->numJoints * AnimMtxNumF32 * (u32)sizeof(u32) },
            false);
    }
    SDL_EndGPUCopyPass(copyPass);
}

s32 SceneBundleInitAnimations(const SceneBundle* gltfScene, Pose result[MAX_BONES])
{
    const ASkin* skin = &gltfScene->skins[0];
    if (skin == NULL) {
        AX_WARN("skin is null"); 
        return 0;
    }
    if (gltfScene->numNodes >= MAX_BONES) {
        AX_WARN("number of joints is greater than max capacity"); 
        return 0; 
    }
    
    ASSERT(gltfScene->rootNode < MAX_BONES);
    if (gltfScene->nodes[gltfScene->rootNode].numChildren <= 0) // an old .abm of a flat skeleton: delete it, it bakes again
        AX_WARN("animation root node %d has no children: %s", gltfScene->rootNode, gltfScene->nodes[gltfScene->rootNode].name);

    for (s32 i = 0; i < gltfScene->numNodes; i++)
    {
        ANode inputNode = gltfScene->nodes[i];
        result[i] = (Pose){
            .translation = VecLoad(inputNode.translation),
            .rotation    = QNorm(VecLoad(inputNode.rotation))
        };
    }
    return 1;
}

s32 AnimationSystem_AppendBundle(AnimationSystem* anims, const SceneBundle* bundle, AnimationBundleAlloc* outAlloc)
{
    if (outAlloc) MemsetZero(outAlloc, sizeof(*outAlloc));
    Pose poses[MAX_BONES];
    if (!SceneBundleInitAnimations(bundle, poses))
        return 0;

    AnimationSystem_EnsureBuffers(anims);

    u32 animCount = (u32)bundle->numAnimations;
    u32 frameCount = AnimationBundleFrameCount(bundle);
    s32 animOffset = BitsetFindEmptyRange(anims->usedAnimSlots, MAX_ANIM_COUNT, animCount);
    s32 skinSlot = BitsetFindFirstEmpty(anims->usedSkinSlots, MAX_SKIN_COUNT);
    u32 frameOffset = 0u;

    if (animOffset < 0) {
        AX_WARN("animation GPU data capacity exceeded anims=%d count=%d", anims->numAnimations, animCount);
        return 0;
    }
    if (skinSlot < 0) {
        AX_WARN("animation skin slot capacity exceeded");
        return 0;
    }
    if (!RangeAlloc(&anims->frameAllocator, frameCount, &frameOffset)) {
        AX_WARN("animation frame capacity exceeded count=%d max=%d", frameCount, MAX_GPU_ANIM_FRAMES);
        return 0;
    }

    BitsetSetRange(anims->usedAnimSlots, (u32)animOffset, animCount, true);
    BitsetSet(anims->usedSkinSlots, skinSlot);

    u32 jointOffset = (u32)skinSlot * MAX_BONES;
    u32 invBindOffset = (u32)skinSlot * MAX_BONES;
    u32 hierarchyOffset = (u32)skinSlot * ANIM_NODE_COUNT;
    if (!StoreBundleSkinGPUData(anims, bundle, jointOffset, invBindOffset, hierarchyOffset))
    {
        BitsetSetRange(anims->usedAnimSlots, (u32)animOffset, animCount, false);
        BitsetReset(anims->usedSkinSlots, skinSlot);
        RangeAlloc_Free(&anims->frameAllocator, frameOffset, frameCount);
        return 0;
    }

    u16* nodeToJoint = bundle->skins[0].nodeToJoint;
    s32 neckNode  = FindANodeFromName(bundle, "Neck"); if (neckNode == -1)  AX_WARN("neck node null");
    s32 spineNode = FindANodeFromName(bundle, "Spine"); if (spineNode == -1) AX_WARN("spine node null");
    s32 leftShoulderNode  = FindANodeFromName(bundle, "LeftShoulder");  if (leftShoulderNode == -1)  AX_WARN("left shoulder node null");
    s32 rightShoulderNode = FindANodeFromName(bundle, "RightShoulder"); if (rightShoulderNode == -1) AX_WARN("right shoulder node null");
    s32 leftFootNode  = FindANodeFromName(bundle, "LeftFoot");  if (leftFootNode == -1)  AX_WARN("left foot node null");
    s32 rightFootNode = FindANodeFromName(bundle, "RightFoot"); if (rightFootNode == -1) AX_WARN("right foot node null");
    u32 frameCursor = frameOffset;
    for (u32 animIdx = 0; animIdx < bundle->numAnimations; animIdx++)
    {
        s32 numFrames = (s32)(bundle->animations[animIdx].duration * ANIM_NUM_FRAMES);
        numFrames = AnimationGetGPUData(anims, bundle, poses, (int)animIdx,
                                        (u32)animOffset + animIdx, frameCursor,
                                        jointOffset, invBindOffset, hierarchyOffset);
        GPUAnimClip* clip = &anims->animData[(u32)animOffset + animIdx];
        clip->neckNode      = (u16)neckNode;
        clip->spineNode     = (u16)spineNode;
        clip->leftShoulderNode  = (u16)leftShoulderNode; // -1 wraps past numNodes, shader skips it
        clip->rightShoulderNode = (u16)rightShoulderNode;
        clip->leftFootNode      = (u16)leftFootNode;
        clip->rightFootNode     = (u16)rightFootNode;

        if (numFrames == 0)
        {
            AnimationSystem_RemoveBundle(anims, (AnimationBundleAlloc){ (u32)animOffset, animCount, frameOffset, frameCount, (u32)skinSlot });
            return 0;
        }
        frameCursor += (u32)numFrames;
    }

    if (animCount > 0u)
        UpdateGPUBuffer(anims->dataBuffer, anims->animData + animOffset,
                        animCount * sizeof(GPUAnimClip),
                        (u32)animOffset * sizeof(GPUAnimClip));


    anims->numAnimations += animCount;
    
    *outAlloc = (AnimationBundleAlloc){
        .animOffset  = (u32)animOffset,
        .animCount   = animCount,
        .frameOffset = frameOffset,
        .frameCount  = frameCount,
        .skinSlot    = (u16)skinSlot,
        .neckJoint   = (u16)nodeToJoint[Maxs32(neckNode , 0)],
        .spineJoint  = (u16)nodeToJoint[Maxs32(spineNode, 0)],
        .numNodes    = (u32)bundle->numNodes
    };
    AX_LOG("num animation: %d", anims->numAnimations);
    return 1;
}

mat4x4 UnpackGPUBone(u32 buffer[8])
{
    float2 a0 = UnpackHalf2(buffer[0]);
    float2 a1 = UnpackHalf2(buffer[1]);
    float2 a2 = UnpackHalf2(buffer[2]);
    float2 a3 = UnpackHalf2(buffer[3]);
    float2 a4 = UnpackHalf2(buffer[4]);
    return (mat4x4) {
        VecSetR(a0.x, a0.y, a1.x, 0.0f),
        VecSetR(a1.y, a2.x, a2.y, 0.0f),
        VecSetR(a3.x, a3.y, a4.x, 0.0f),
        VecSetR(BitCast(float, buffer[5]), BitCast(float, buffer[6]), BitCast(float, buffer[7]), 1.0f)
    };
}

void AnimationSystem_RemoveBundle(AnimationSystem* anims, AnimationBundleAlloc alloc)
{
    if (!anims || alloc.skinSlot >= MAX_SKIN_COUNT) return;
    BitsetSetRange(anims->usedAnimSlots, alloc.animOffset, (u32)alloc.animCount, false);
    BitsetReset(anims->usedSkinSlots, (s32)alloc.skinSlot);
    RangeAlloc_Free(&anims->frameAllocator, alloc.frameOffset, alloc.frameCount);
    if (alloc.animCount > 0u)
    {
        MemsetZero(anims->animData + alloc.animOffset, alloc.animCount * sizeof(GPUAnimClip));
        if (anims->dataBuffer)
            UpdateGPUBuffer(anims->dataBuffer, anims->animData + alloc.animOffset,
                            sizeof(GPUAnimClip) * (size_t)alloc.animCount ,
                            sizeof(GPUAnimClip) * (size_t)alloc.animOffset);
        anims->numAnimations = anims->numAnimations >= alloc.animCount ? anims->numAnimations - alloc.animCount : 0u;
    }
}

u32 AnimationSystem_GetNthUsedAnim(const AnimationSystem* anims, u32 ordinal)
{
    if (!anims || anims->numAnimations == 0u) return 0u;
    for (u32 i = 0u; i < MAX_ANIM_COUNT; i++)
    {
        if (!BitsetGet(anims->usedAnimSlots, (s32)i)) continue;
        if (ordinal == 0u) return i;
        ordinal--;
    }
    return 0u;
}

u16 FindAnimIndex(const SceneBundle* prefab, const char* name)
{
    s32 len = StringLength(name);
    for (u16 i = 0; i < prefab->numAnimations; i++)
        if (StringEqual(prefab->animations[i].name, name, len))
            return i;
    AX_WARN("couldn't find animation from name %s", name);
    return 0;
}

void SampleSkinnedAnimationPose(const SceneBundle* bundle, Pose pose[MAX_BONES], s32 animIdx, f32 normTime)
{
    const AAnimation* animation = &bundle->animations[animIdx];
    const bool reverse = normTime < 0.0f;

    normTime = Minf32(Absf32(normTime), 1.0f);
    if (reverse) normTime = MMAX(1.0f - normTime, 0.0f);

    f32 realTime = normTime * animation->duration;
    
    for (s32 c = 0; c < animation->numChannels; c++)
    {
        const AAnimChannel* channel = &animation->channels[c];
        const AAnimSampler* sampler = &animation->samplers[channel->sampler];
        // morph targets are not supported
        // if (channel->targetPath == AAnimTargetPath_Weight || sampler->interpolation == ASamplerInterpolation_CubicSpline || sampler->inputType  != AComponentType_FLOAT || sampler->outputType != AComponentType_FLOAT)
        //     continue;
        // binary search
        s32 beginIdx = 0;
        s32 endIdx   = sampler->count - 1;

        while (beginIdx + 1 < endIdx)
        {
            s32 mid = (beginIdx + endIdx) >> 1;
            if (realTime < sampler->input[mid])
                endIdx = mid;
            else
                beginIdx = mid;
        }

        if (reverse) XSWAP(int, beginIdx, endIdx);

        const v128f begin = ((v128f*)sampler->output)[beginIdx];
        const v128f end   = ((v128f*)sampler->output)[endIdx];

        float beginTime = Maxf32(0.0001f, realTime - sampler->input[beginIdx]);
        float endTime   = Maxf32(0.0001f, sampler->input[endIdx] - sampler->input[beginIdx]);
        
        if (reverse) XSWAP(float, beginTime, endTime);
        
        const float t = Saturatef32(beginTime / endTime);

        switch (channel->targetPath)
        {
            case AAnimTargetPath_Translation:
                pose[channel->targetNode].translation = VecLerp(begin, end, t);
                break;
            case AAnimTargetPath_Rotation:
                pose[channel->targetNode].rotation = QNorm(QSlerp(begin, end, t));
                break;
        }
    }
}
