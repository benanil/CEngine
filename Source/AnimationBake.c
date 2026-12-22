#include "Include/AssetManager.h"
#include "Include/Animation.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Math/Matrix.h"


// Mark animation-root descendants that need import-time root-scale compensation.
static void MarkScaledNodes(const SceneBundle* gltf, s32 rootIndex, u8 scaledNodes[MAX_BONES * 2])
{
    s32 stack[MAX_BONES * 2];
    s32 stackIndex = 0;

    if (rootIndex < 0 || rootIndex >= gltf->numNodes)
        return;

    for (s32 i = 0; i < gltf->nodes[rootIndex].numChildren && stackIndex < ARRAY_SIZE(stack); i++)
        stack[stackIndex++] = gltf->nodes[rootIndex].children[i];

    while (stackIndex > 0)
    {
        s32 nodeIndex = stack[--stackIndex];
        if (nodeIndex < 0 || nodeIndex >= gltf->numNodes)
            continue;

        const ANode* node = &gltf->nodes[nodeIndex];
        scaledNodes[nodeIndex] = 1;

        for (s32 i = 0; i < node->numChildren && stackIndex < ARRAY_SIZE(stack); i++)
            stack[stackIndex++] = node->children[i];
    }
}

static bool ShouldScaleTranslationSampler(const AAnimation* animation, const u8 scaledNodes[MAX_BONES * 2], s32 samplerIndex)
{
    for (s32 c = 0; c < animation->numChannels; c++)
    {
        const AAnimChannel* channel = &animation->channels[c];
        if (channel->sampler == samplerIndex &&
            channel->targetPath == AAnimTargetPath_Translation &&
            channel->targetNode >= 0 && channel->targetNode < (MAX_BONES * 2) &&
            scaledNodes[channel->targetNode])
            return true;
    }
    return false;
}

// an exporter can leave the unit scale above the skeleton root (the deer's 93x armature node): the root node then has
// scale 1 but the inverse bind matrices carry the inverse of it, and the joint translations are in another unit than the
// vertices. the scale is read from the outermost joint whose inverse bind translation matches its distance from the root
// (a joint the skin really uses, end bones have none). returns 1 when the skin is consistent
static f32 DeriveRootScaleFromSkin(const SceneBundle* gltf, s32 rootIndex)
{
    const ASkin* skin = &gltf->skins[0];
    if (skin->inverseBindMatrices == NULL) return 1.0f;

    f32 bestDistance = 0.0f;
    f32 bestScale = 1.0f;
    for (s32 k = 0; k < skin->numJoints; k++)
    {
        s32 node = skin->joints[k];
        if (node < 0 || node >= gltf->numNodes || node == rootIndex) continue;

        f32 distance = 0.0f;
        bool reachesRoot = false;
        for (s32 cur = node, guard = gltf->numNodes; cur >= 0 && guard-- > 0; cur = gltf->nodes[cur].parent)
        {
            if (cur == rootIndex) { reachesRoot = true; break; }
            const f32* t = gltf->nodes[cur].translation;
            distance += Sqrtf(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
        }
        if (!reachesRoot || distance <= bestDistance) continue;

        const f32* m = skin->inverseBindMatrices + (size_t)k * 16u;
        f32 scale = Sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
        f32 translation = Sqrtf(m[12] * m[12] + m[13] * m[13] + m[14] * m[14]);
        if (scale < 1.0e-5f || translation < 0.3f * distance || translation > 3.0f * distance) continue;
        bestDistance = distance;
        bestScale = scale;
    }
    f32 delta = bestScale - 1.0f;
    return (delta > 0.02f || delta < -0.02f) ? 1.0f / bestScale : 1.0f;
}

void BakeGLTFAnimations(SceneBundle* gltf)
{
    if (gltf == NULL || gltf->numSkins <= 0 || gltf->skins == NULL ||
        gltf->nodes == NULL || gltf->numNodes <= 0)
        return;

    s32 rootIndex = Prefab_FindAnimRootNodeIndex(gltf);
    if (rootIndex < 0 || rootIndex >= gltf->numNodes)
    {
        AX_WARN("animation root index out of bounds %d", rootIndex);
        return;
    }

    f32 rootScale = gltf->nodes[rootIndex].scale[1];
    if (rootScale > 0.9999f && rootScale < 1.0001f)
    {
        rootScale = DeriveRootScaleFromSkin(gltf, rootIndex);
        if (rootScale < 0.9999f || rootScale > 1.0001f)
        {
            // the joints and inverse binds are in the vertices' unit now (cm), so the armature scale above the skeleton
            // root that made up for it must go, else the entity is rootScale times too large. cm to meters instead
            for (s32 a = gltf->nodes[rootIndex].parent, guard = gltf->numNodes; a >= 0 && guard-- > 0; a = gltf->nodes[a].parent)
            {
                f32 s = gltf->nodes[a].scale[1];
                if (s < rootScale * 0.98f || s > rootScale * 1.02f) continue;
                gltf->nodes[a].scale[0] = gltf->nodes[a].scale[1] = gltf->nodes[a].scale[2] = 0.01f;
                AX_LOG("animation bake: armature node %d scale %f replaced by 0.01 (skin unit compensation %f)", a, s, rootScale);
                break;
            }
        }
    }
    v128f rootScaleMul = VecSetR(rootScale, rootScale, rootScale, 1.0f);
    u8 scaledNodes[MAX_BONES * 2] = {0};
    AX_LOG("animation bake: root=%d rootScale=%f skins=%d animations=%d", rootIndex, rootScale, gltf->numSkins, gltf->numAnimations);

    MarkScaledNodes(gltf, rootIndex, scaledNodes);

    // Import-time root-scale compensation keeps runtime animation shaders free of asset-specific scale hacks.
    for (s32 i = 0; i < gltf->numNodes; i++)
    {
        if (!scaledNodes[i]) continue;
        v128f translation = VecMulf(VecLoad(gltf->nodes[i].translation), rootScale);
        VecStore(gltf->nodes[i].translation, translation);
    }

    gltf->nodes[rootIndex].scale[0] = 1.0f;
    gltf->nodes[rootIndex].scale[1] = 1.0f;
    gltf->nodes[rootIndex].scale[2] = 1.0f;

    for (s32 s = 0; s < gltf->numSkins; s++)
    {
        ASkin* skin = &gltf->skins[s];
        if (skin->numJoints <= 0 || skin->joints == NULL || skin->inverseBindMatrices == NULL)
        {
            AX_WARN("skin %d invalid for animation bake joints=%d", s, skin->numJoints);
            continue;
        }
        if (skin->numJoints > MAX_BONES)
            AX_WARN("skin %d has %d joints, max GPU bone count is %d", s, skin->numJoints, MAX_BONES);

        mat4x4* inverseBindMatrices = AllocTLSF(skin->numJoints * sizeof(mat4x4));
        SmallMemCpy(inverseBindMatrices, skin->inverseBindMatrices, sizeof(mat4x4) * skin->numJoints);
        skin->inverseBindMatrices = (f32*)inverseBindMatrices;

        for (s32 i = 0; i < skin->numJoints; i++)
        {
            if (skin->joints[i] == rootIndex) continue;
            mat4x4 inv = inverseBindMatrices[i];
            inv.r[0] = VecNorm(inv.r[0]);
            inv.r[1] = VecNorm(inv.r[1]);
            inv.r[2] = VecNorm(inv.r[2]);
            inv.r[3] = VecMul(inv.r[3], rootScaleMul);
            inverseBindMatrices[i] = inv;
        }
    }

    if (gltf->numAnimations <= 0)
        return;

    s32 totalSamplerInput = 0;
    for (s32 a = 0; a < gltf->numAnimations; a++)
        for (s32 s = 0; s < gltf->animations[a].numSamplers; s++)
            totalSamplerInput += gltf->animations[a].samplers[s].count;

    f32* currSampler = (f32*)AllocZeroTLSF(totalSamplerInput, 4);
    v128f* currOutput = (v128f*)AllocZeroTLSF(totalSamplerInput, sizeof(v128f));

    s32 numInvalidComponents = 0;
    s32 numNonFloatsIn = 0;
    s32 numNonFloatOut = 0;
    s32 numCubic = 0;
    for (s32 a = 0; a < gltf->numAnimations; a++)
    {
        for (s32 s = 0; s < gltf->animations[a].numSamplers; s++)
        {
            const bool scaleTranslation = ShouldScaleTranslationSampler(&gltf->animations[a], scaledNodes, s);
            AAnimSampler* sampler = &gltf->animations[a].samplers[s];
            if (sampler->count <= 0)
            {
                AX_WARN("animation %d sampler %d has no keys", a, s);
                continue;
            }

            SmallMemCpy(currSampler, sampler->input, sampler->count * sizeof(f32));
            sampler->input = currSampler;
            currSampler += sampler->count;

            numCubic += (sampler->interpolation == ASamplerInterpolation_CubicSpline);
            numNonFloatsIn += (sampler->inputType != AComponentType_FLOAT);
            numNonFloatOut += (sampler->outputType != AComponentType_FLOAT);
            numInvalidComponents += (sampler->numComponent != 4 && sampler->numComponent != 3);

            for (s32 i = 0; i < sampler->count; i++)
            {
                SmallMemCpy(currOutput + i, sampler->output + (i * sampler->numComponent), sizeof(f32) * sampler->numComponent);
                currOutput[i] = VecLoad(sampler->output + (i * sampler->numComponent));
                if (sampler->numComponent == 3) currOutput[i] = VecSetW(currOutput[i], 0.0f);
                if (scaleTranslation)
                    currOutput[i] = VecMulf(currOutput[i], rootScale);
            }

            sampler->output = (f32*)currOutput;
            currOutput += sampler->count;
        }

    }
    if (numCubic)       AX_WARN("sampler cubic spline not supported numCubic: %d", numCubic);
    if (numNonFloatsIn) AX_WARN("unsupported sampler input type: %d", numNonFloatsIn);
    if (numNonFloatOut) AX_WARN("unsupported sampler output type: %d", numNonFloatOut);
    if (numInvalidComponents) AX_WARN("anim sampler num components has to be 4 or 3 numInvalid: %d", numInvalidComponents);
}
