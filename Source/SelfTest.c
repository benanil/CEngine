#include "Include/SelfTest.h"
#include "Include/Scene.h"
#include "Include/SceneBundleCache.h"
#include "Include/SceneSerializer.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/AssetManager.h"
#include "Include/Graphics.h"
#include "Include/Terrain.h"
#include "Source/Terrain/TerrainInternal.h"
#include "Include/Script.h"
#include "Include/Physics.h"
#include "Include/Raycast.h"
#include "Include/Animation.h"
#include "Include/Rendering.h"
#include "Include/DynamicMover.h"
#include <box3d/box3d.h>
#include "Include/Particles.h"
#include "Include/FileSystem.h"
#include "Include/Algorithm.h"
#include "Include/Memory.h"
#include "Math/Quaternion.h"
#include "Math/Half.h"
#include "Extern/stb/stb_image.h"

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_timer.h>

#define SELF_TEST_SCENE   "Cache/SelfTest/test.scene"
#define SELF_TEST_TERRAIN "Cache/SelfTest/test.terrain"
#define SELF_TEST_FOLIAGE "Cache/SelfTest/test_params.foliage"
#define SELF_TEST_OLD     "Assets/Scenes/Cubes.scene"
#define SELF_TEST_MESH    "Assets/Meshes/Axe/scene.gltf"
#define SELF_TEST_SKINNED "Assets/Meshes/Paladin/Paladin.gltf"

#define SELF_TEST_DEFAULT_ALBEDO 1u
#define SELF_TEST_MIN_FOLIAGE    150u

#define CHECK(cond) SelfTestCheck((cond), #cond, __LINE__)

typedef struct GeometryCounts_
{
    u32 surface, skinned, indices;
} GeometryCounts;


static u32 gNumChecks;
static u32 gNumFailures;
static Scene gTestScene;

static bool SelfTestCheck(bool ok, const char* expression, int line)
{
    gNumChecks++;
    if (!ok)
    {
        gNumFailures++;
        SDL_Log("SELFTEST FAIL line %d: %s", line, expression);
    }
    return ok;
}

static GeometryCounts CurrentGeometry(void)
{
    GeometryCounts counts = { gGFX.NumSurfaceVertices, gGFX.NumSkinnedVertices, gGFX.NumIndices };
    return counts;
}

static bool GeometryEquals(GeometryCounts a, GeometryCounts b)
{
    return a.surface == b.surface && a.skinned == b.skinned && a.indices == b.indices;
}

static bool WaitForGeometry(GeometryCounts expected)
{
    for (u32 i = 0; i < 400u && !GeometryEquals(CurrentGeometry(), expected); i++)
        SDL_Delay(25);
    GeometryCounts now = CurrentGeometry();
    if (!GeometryEquals(now, expected))
        SDL_Log("SELFTEST geometry surface %u/%u skinned %u/%u indices %u/%u",
                now.surface, expected.surface, now.skinned, expected.skinned, now.indices, expected.indices);
    return GeometryEquals(now, expected);
}

static void OpenTestScene(void)
{
    MemSet(&gTestScene, 0, sizeof(gTestScene));
    Scene_Init(&gTestScene);
}

static bool BundleHasAlbedo(const Scene* scene, u32 bundleIdx)
{
    const SceneBundleRef* ref = Scene_Bundle(scene, bundleIdx);
    if (!ref) return false;
    return scene->textureSystem.materials[ref->materialOffset].albedoDescriptor != SELF_TEST_DEFAULT_ALBEDO;
}

static bool AllRuntimeBundlesHaveAlbedo(const Scene* scene)
{
    for (u32 b = 0; b < scene->numBundles; b++)
        if (scene->bundleRefs[b].bundle && scene->bundleRefs[b].isRuntime && !BundleHasAlbedo(scene, Scene_BundleHandle(scene, b)))
            return false;
    return true;
}

static void TestPrimitives(void)
{
    static const MeshType types[] = { MeshType_Sphere, MeshType_Cylinder, MeshType_Cone, MeshType_Grid, MeshType_Cube, MeshType_Capsule };
    for (u32 t = 0; t < ARRAY_SIZE(types); t++)
    {
        SceneBundle* bundle = GetUnitPrimitive(types[t]);
        const APrimitive* primitive = &bundle->meshes[0].primitives[0];
        CHECK(bundle->numImages == 2); // checker base color and metallic roughness
        CHECK(bundle->numMaterials == 1);
        CHECK(primitive->material == 0);
        CHECK(GetUnitPrimitive(types[t]) == bundle);
    }

    SceneBundle* grid = GenerateGrid(1.0f, 4, 3);
    const APrimitive* primitive = &grid->meshes[0].primitives[0];
    const u32* indices = (const u32*)primitive->indices;
    const float3* positions = (const float3*)primitive->Attributes[AAttribIdx_POSITION];
    u64 used = 0;
    bool facesUp = true;
    for (s32 i = 0; i + 2 < primitive->numIndices; i += 3)
    {
        float3 a = positions[indices[i]];
        float3 b = positions[indices[i + 1]];
        float3 c = positions[indices[i + 2]];
        facesUp &= F3Cross(F3Sub(b, a), F3Sub(c, a)).y > 0.0f;
        for (s32 k = 0; k < 3; k++) used |= 1ull << indices[i + k];
    }
    CHECK(facesUp);
    CHECK(used == (1ull << 20) - 1ull);
}

static f32 MoverRun(const DynamicMover* mover)
{
    b3Vec3 v = b3Body_GetLinearVelocity(mover->moverId);
    return Sqrtf(v.x * v.x + v.z * v.z);
}

// a sprinting jump loses a part of its speed, does not win it back in the air and lands
static void TestMoverJump(void)
{
    const f32 dt = 1.0f / 60.0f, sprint = 4.0f;
    const b3Vec3 forward = { 0.0f, 0.0f, 1.0f }, right = { 1.0f, 0.0f, 0.0f };
    b3WorldDef worldDef = b3DefaultWorldDef();
    b3WorldId world = b3CreateWorld(&worldDef);
    b3BodyDef groundDef = b3DefaultBodyDef();
    b3ShapeDef shapeDef = b3DefaultShapeDef();
    b3BoxHull box = b3MakeBoxHull(400.0f, 1.0f, 400.0f);
    b3CreateHullShape(b3CreateBody(world, &groundDef), &shapeDef, &box.base);

    DynamicMover mover = { 0 };
    DynamicMoverDef def = DefaultDynamicMoverDef();
    def.position = (b3Vec3){ 0.0f, 2.6f, 0.0f };
    DynamicMover_Init(&mover);
    DynamicMover_Create(&mover, world, &def);
    for (u32 i = 0; i < 120u; i++)
    {
        DynamicMover_Update(&mover, dt, forward, right, (b3Vec2){ 1.0f, 0.0f }, sprint);
        b3World_Step(world, dt, 4);
    }
    f32 run = MoverRun(&mover);
    CHECK(mover.onGround && run > mover.maxSpeed * sprint * 0.8f);

    CHECK(DynamicMover_Jump(&mover));
    f32 fastest = 0.0f;
    u32 airborne = 0u;
    for (u32 i = 0; i < 300u && !(airborne > 5u && mover.onGround); i++)
    {
        DynamicMover_Update(&mover, dt, forward, right, (b3Vec2){ 1.0f, 0.0f }, sprint);
        if (mover.onGround) break;
        b3World_Step(world, dt, 4);
        fastest = Maxf32(fastest, MoverRun(&mover));
        airborne++;
    }
    SDL_Log("SELFTEST mover: run %.2f, in the air at most %.2f for %u steps", run, fastest, airborne);
    CHECK(airborne > 20u && mover.onGround);
    CHECK(fastest < run * (mover.jumpSpeedKeep + 0.1f) && fastest > run * (mover.jumpSpeedKeep - 0.15f));
    DynamicMover_Destroy(&mover);
    b3DestroyWorld(world);
}

static void TestImageMemory(void)
{
    SceneBundle* bundle = GenerateCube(1.0f);
    u32 pixels[16];
    for (u32 i = 0; i < 16u; i++) pixels[i] = 0xFF000000u | (i * 0x000F0B07u);
    TextureRef first = SceneBundle_AddImageMemory(bundle, pixels, 4, 4);
    TextureRef second = SceneBundle_AddImageMemory(bundle, pixels, 4, 4);
    CHECK(first != TEXTURE_REF_NONE);
    CHECK(first == second);
    CHECK(bundle->numImages == 1);
    if (first == TEXTURE_REF_NONE) return;

    int width = 0, height = 0, channels = 0;
    u8* loaded = stbi_load(bundle->images[0].path, &width, &height, &channels, 4);
    if (!CHECK(loaded != NULL)) return;
    CHECK(width == 4 && height == 4);
    bool same = true;
    for (u32 i = 0; i < 16u; i++) same &= ((const u32*)loaded)[i] == pixels[i];
    CHECK(same);
    stbi_image_free(loaded);

    for (u32 i = 0; i < RUNTIME_BUNDLE_MAX_MATERIALS; i++)
    {
        MaterialDesc desc = MaterialDesc_Default();
        CHECK(SceneBundle_AddMaterial(bundle, &desc) == i);
    }
    MaterialDesc desc = MaterialDesc_Default();
    CHECK(SceneBundle_AddMaterial(bundle, &desc) == MATERIAL_INDEX_INVALID);
}

static u32 BundleEntityCount(const Scene* scene, const char* path)
{
    u32 bundleIdx = Scene_BundleFindFromPath(scene, path);
    if (bundleIdx == INVALID_BUNDLE) return 0u;
    const SceneBundleRef* ref = Scene_Bundle(scene, bundleIdx);
    const RenderSet* set = SceneBundleRef_IsSkinned(ref) ? &scene->skinnedSet : &scene->surfaceSet;
    Range range = set->bundlePrimRange[ref->renderIdx];
    u32 count = 0;
    for (u32 g = range.start; g < range.start + range.count; g++)
        count += set->primitiveGroups[g].numEntities;
    return count;
}

static u32 AddTransientBundle(Scene* scene, const char* path)
{
    BundleDesc desc = { .path = path, .transient = true };
    SceneBundleStage* stage = Scene_StageBundle(&desc);
    if (!stage) return INVALID_BUNDLE;
    u32 bundleIdx = Scene_PublishBundle(scene, stage);
    DeAllocTLSF(stage);
    return bundleIdx;
}

static void TestTransientSave(void)
{
    GeometryCounts baseline = CurrentGeometry();
    OpenTestScene();
    u32 tool = AddTransientBundle(&gTestScene, SELF_TEST_MESH);
    u32 character = AddTransientBundle(&gTestScene, SELF_TEST_SKINNED);
    u32 cube = Scene_AddRuntimeBundle(&gTestScene, GetUnitCube(), "Cube");
    if (CHECK(tool != INVALID_BUNDLE && character != INVALID_BUNDLE && cube != INVALID_BUNDLE))
    {
        Scene_Spawn(&gTestScene, tool, VecZero(), QIdentity(), VecOne(), EntityFlags_Transient);
        Scene_Spawn(&gTestScene, character, VecZero(), QIdentity(), VecOne(), EntityFlags_Transient);
        Scene_Spawn(&gTestScene, cube, VecZero(), QIdentity(), VecOne(), EntityFlags_None);
        u32 numCube = BundleEntityCount(&gTestScene, "Cube");

        CHECK(SceneSerializer_Save(&gTestScene, SELF_TEST_SCENE));
        Scene_Destroy(&gTestScene);
        OpenTestScene();
        if (CHECK(SceneSerializer_Load(&gTestScene, SELF_TEST_SCENE, NULL)))
        {
            CHECK(Scene_BundleFindFromPath(&gTestScene, SELF_TEST_MESH) == INVALID_BUNDLE);
            CHECK(Scene_BundleFindFromPath(&gTestScene, SELF_TEST_SKINNED) == INVALID_BUNDLE);
            CHECK(gTestScene.skinnedSet.numEntities == 0u);
            CHECK(BundleEntityCount(&gTestScene, "Cube") == numCube);
            CHECK(gTestScene.surfaceSet.numEntities == numCube);
        }
    }
    Scene_Destroy(&gTestScene);
    CHECK(WaitForGeometry(baseline));
}

// removing a light shifts the array, the handles of the others must follow their light
static void TestLightHandles(void)
{
    OpenTestScene();
    LightGPU light;
    MemsetZero(&light, sizeof(light));
    LightHandle handles[3];
    for (u32 i = 0; i < 3u; i++)
    {
        light.positionRadius[0] = (f32)i;
        handles[i] = Scene_AddLight(&gTestScene, &light);
        CHECK(handles[i] != 0u);
    }
    Scene_RemoveLight(&gTestScene, handles[1]);
    CHECK(gTestScene.numLights == 2u);
    CHECK(!Scene_GetLight(&gTestScene, handles[1]));
    CHECK(Scene_GetLight(&gTestScene, handles[0])->positionRadius[0] == 0.0f);
    CHECK(Scene_GetLight(&gTestScene, handles[2])->positionRadius[0] == 2.0f);
    LightHandle added = Scene_AddLight(&gTestScene, &light);
    CHECK(added != handles[1] && !Scene_GetLight(&gTestScene, handles[1]));
    Scene_Destroy(&gTestScene);
}

// picking a skinned mesh: transformed instance, nearest of two, and a miss
static void TestSkinnedRaycast(void)
{
    OpenTestScene();
    u32 character = Scene_AddBundleFromPath(&gTestScene, SELF_TEST_SKINNED);
    if (CHECK(character != INVALID_BUNDLE))
    {
        v128f rotation = QFromAxisAngle((float3){ 0.0f, 1.0f, 0.0f }, 0.7f);
        v128f position = VecSetR(50.0f, 3.0f, 50.0f, 0.0f);
        v128f toCamera = VecSetR(0.0f, 0.0f, 1.0f, 0.0f);
        SpawnResult farSpawn = Scene_Spawn(&gTestScene, character, position, rotation, VecSet1(2.0f), EntityFlags_ColliderEnabled);
        SpawnResult nearSpawn = Scene_Spawn(&gTestScene, character, VecAdd(position, VecMulf(toCamera, 10.0f)), rotation, VecSet1(2.0f), EntityFlags_ColliderEnabled);
        if (CHECK(farSpawn.sparse && nearSpawn.sparse))
        {
            const RenderSet* set = &gTestScene.skinnedSet;
            const u32 firstNear = SparseIDFromSparseData(set, nearSpawn.sparse);
            // skinned entities own no static body, the slot of the same sparse id belongs to a surface entity
            CHECK(B3_IS_NULL(gTestScene.physics.bodies[firstNear]));
            // the triangle below is aimed at in the bind pose: no animation weights, no pose
            const GPUAnimationInstance bindPose = {0};
            for (u32 i = 0; i < farSpawn.numEntityAdded; i++)
                AnimationSystem_SetInstance(&gTestScene.animSystem, SparseIDFromSparseData(set, farSpawn.sparse) + i, bindPose);
            for (u32 i = 0; i < nearSpawn.numEntityAdded; i++)
                AnimationSystem_SetInstance(&gTestScene.animSystem, firstNear + i, bindPose);

            // aim at the first triangle of the far character, both are hit by the same line
            const Entity* entity = &set->entities[farSpawn.sparse->id];
            const PrimitiveGroup* group = &set->primitiveGroups[EntityGetPrimitiveID(entity)];
            const u32* indices = gGFX.IndexBuffer + group->lodIndexOffset[0];
            v128f center = VecZero();
            for (u32 i = 0; i < 3u; i++)
                center = VecAdd(center, Half4ToFloat4Vec(&gGFX.SkinnedVertexBuffer[indices[i]].positionXY));
            center = VecMul(VecMulf(center, 1.0f / 3.0f), EntityGetScaleV(entity));
            v128f target = VecAdd(QMulVec3V(center, EntityGetRotation(entity)), entity->position);
            v128f origin = VecAdd(target, VecMulf(toCamera, 30.0f));

            SceneHit hit;
            u64 start = SDL_GetTicksNS();
            bool found = Scene_Raycast(&gTestScene, origin, VecNeg(toCamera), &hit) != 0;
            SDL_Log("SELFTEST skinned raycast %.3f ms", (double)(SDL_GetTicksNS() - start) * 1.0e-6);
            if (CHECK(found))
            {
                CHECK(EntityIDIsSkinned(hit.entityID) && hit.scene == &gTestScene);
                CHECK(Scene_GetEntity(&gTestScene, hit.entityID) != NULL);
                CHECK(EntityIDSparse(hit.entityID) >= firstNear && EntityIDSparse(hit.entityID) < firstNear + nearSpawn.numEntityAdded);
                CHECK(hit.hit.t > 0.0f && hit.hit.t <= 20.01f);
            }
            // between the two only the far one is left
            origin = VecAdd(target, VecMulf(toCamera, 5.0f));
            CHECK(Scene_Raycast(&gTestScene, origin, VecNeg(toCamera), &hit) && EntityIDSparse(hit.entityID) < firstNear);
            CHECK(!Scene_Raycast(&gTestScene, VecAdd(origin, VecSetR(500.0f, 0.0f, 0.0f, 0.0f)), VecNeg(toCamera), &hit));
            CHECK(hit.entityID == INVALID_ENTITY);
        }
    }
    Scene_Destroy(&gTestScene);
}

// the bones the animation compute wrote, read back. bones: count instances of MAX_BONES * AnimMtxNumF32 words
static bool ReadBones(const u32* sparse, u32 count, u32* bones)
{
    const u32 bytes = MAX_BONES * AnimMtxNumF32 * (u32)sizeof(u32);
    SDL_GPUTransferBufferCreateInfo info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = bytes * count };
    SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &info);
    if (!transfer) { AX_WARN("bone readback buffer: %s", SDL_GetError()); return false; }
    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(cmd);
    for (u32 i = 0; i < count; i++)
        SDL_DownloadFromGPUBuffer(pass,
            &(SDL_GPUBufferRegion){ .buffer = gTestScene.animSystem.boneBuffer, .offset = sparse[i] * bytes, .size = bytes },
            &(SDL_GPUTransferBufferLocation){ .transfer_buffer = transfer, .offset = i * bytes });
    SDL_EndGPUCopyPass(pass);
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    bool ok = fence && SDL_WaitForGPUFences(g_GPUDevice, true, &fence, 1);
    if (fence) SDL_ReleaseGPUFence(g_GPUDevice, fence);
    const void* mapped = ok ? SDL_MapGPUTransferBuffer(g_GPUDevice, transfer, false) : NULL;
    if (mapped) { MemCopy(bones, mapped, (size_t)bytes * count); SDL_UnmapGPUTransferBuffer(g_GPUDevice, transfer); }
    SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transfer);
    return mapped != NULL;
}

// model space position of a node from local poses
static v128f NodePosition(const SceneBundle* bundle, const Pose* local, s32 node)
{
    v128f position = local[node].translation;
    for (s32 parent = bundle->nodes[node].parent; parent >= 0; parent = bundle->nodes[parent].parent)
        position = VecAdd(QMulVec3V(position, local[parent].rotation), local[parent].translation);
    return position;
}

// the foot lifted by the leg IK (the left one of pose 4) bends its knee the way its toes point
static void CheckKneesOverToes(const SceneBundle* bundle, const Pose* local)
{
    s32 foot = FindANodeFromName(bundle, "LeftFoot");
    if (!CHECK(foot >= 0 && foot + 1 < bundle->numNodes && bundle->nodes[foot + 1].parent == foot)) return;
    s32 knee = bundle->nodes[foot].parent, hip = bundle->nodes[knee].parent;
    v128f a = NodePosition(bundle, local, hip);
    v128f along = Vec3NormV(VecSub(NodePosition(bundle, local, foot), a));
    v128f side = VecSub(NodePosition(bundle, local, knee), a);
    v128f toe = VecSub(NodePosition(bundle, local, foot + 1), NodePosition(bundle, local, foot));
    VecSetY(toe, 0.0f);
    side = Vec3NormV(VecSub(side, VecMulf(along, Vec3DotfV(side, along))));
    toe = Vec3NormV(VecSub(toe, VecMulf(along, Vec3DotfV(toe, along))));
    SDL_Log("SELFTEST knee to toe %.3f", Vec3DotfV(side, toe));
    CHECK(Vec3DotfV(side, toe) > 0.97f); // within 14 degrees
}

// AnimationShared.h gives the same bones on the cpu and in the animation compute
static void TestAnimationPose(void)
{
    enum { NumPoses = 5 }; // plain clip, masked layer, angles, finger grip, leg ik
    OpenTestScene();
    u32 character = Scene_AddBundleFromPath(&gTestScene, SELF_TEST_SKINNED);
    if (CHECK(character != INVALID_BUNDLE))
    {
        const SceneBundleRef* ref = Scene_Bundle(&gTestScene, character);
        const SceneBundle* bundle = ref->bundle;
        const u32 offset = ref->animAlloc.animOffset;
        const u32 other = offset + (ref->animAlloc.animCount > 1u ? 1u : 0u);

        GPUAnimationInstance instances[NumPoses];
        u32 sparse[NumPoses];
        MemsetZero(instances, sizeof(instances));
        for (u32 i = 0; i < NumPoses; i++)
        {
            instances[i].Idx8x4 = offset | (other << 8) | (offset << 16) | (offset << 24);
            instances[i].ratioUnorm16x4[0] = 24000u | (41000u << 16);
            instances[i].weightsUnorm8x4 = 255u;
        }
        instances[1].weightsUnorm8x4 |= 150u << 8;
        instances[1].activeBoneBitset[0] = 0xFFFFFF00u;
        instances[1].activeBoneBitset[1] = 0x0000FFFFu;
        instances[2].neckSpineSnorm8x4 = 0x30u | (0xC0u << 8) | (0x20u << 16) | (0x50u << 24);
        instances[2].armSnorm8x4 = 0x60u | (0xA0u << 8);
        instances[3].gripClip = other;
        for (u32 i = 0; i < 3u; i++) instances[3].gripJoints[i] = 0xFFFF0000u;
        instances[4].footIkSnorm8x4 = 0x60u | (0xC0u << 8);

        bool spawned = true;
        for (u32 i = 0; i < NumPoses; i++)
        {
            SpawnResult spawn = Scene_Spawn(&gTestScene, character, VecSetR((f32)i * 3.0f, 0.0f, 0.0f, 0.0f),
                                            VecSetR(0.0f, 0.0f, 0.0f, 1.0f), VecSet1(1.0f), 0u);
            spawned = spawned && spawn.sparse;
            if (spawn.sparse) sparse[i] = SparseIDFromSparseData(&gTestScene.skinnedSet, spawn.sparse);
        }
        if (CHECK(spawned))
        {
            for (u32 i = 0; i < NumPoses; i++)
                AnimationSystem_SetInstance(&gTestScene.animSystem, sparse[i], instances[i]);
            RendererDispatchAnimations(&gTestScene);

            ArenaMark mark = ArenaSave(&GlobalArena);
            u32* gpu = (u32*)ArenaAllocZero(&GlobalArena, (size_t)NumPoses * MAX_BONES * AnimMtxNumF32 * sizeof(u32));
            if (CHECK(ReadBones(sparse, NumPoses, gpu)))
            {
                const u32 numJoints = (u32)bundle->skins[0].numJoints;
                mat4x4 plain[MAX_BONES];
                for (u32 i = 0; i < NumPoses; i++)
                {
                    Pose local[MAX_BONES];
                    mat4x4 cpu[MAX_BONES];
                    AnimationPose_Local(&gTestScene.animSystem, bundle, offset, &instances[i], local);
                    AnimationPose_Matrices(bundle, local, cpu);
                    f32 worst = 0.0f, changed = 0.0f;
                    for (u32 j = 0; j < numJoints; j++)
                    {
                        mat4x4 drawn = UnpackGPUBone(gpu + (i * MAX_BONES + j) * AnimMtxNumF32);
                        for (u32 r = 0; r < 4u; r++)
                            for (u32 c = 0; c < 3u; c++)
                            {
                                // the 3x3 is fp16, relative to its size. the position is relative too
                                f32 size = Maxf32(Absf32(cpu[j].m[r][c]), 1.0f);
                                worst = Maxf32(worst, Absf32(drawn.m[r][c] - cpu[j].m[r][c]) / size);
                                if (i > 0u) changed = Maxf32(changed, Absf32(plain[j].m[r][c] - cpu[j].m[r][c]) / size);
                            }
                    }
                    if (i == 0u) MemCopy(plain, cpu, sizeof(plain));
                    SDL_Log("SELFTEST animation pose %u: cpu to gpu %.5f, from the plain clip %.3f", i, worst, changed);
                    CHECK(worst < 0.004f);
                    CHECK(i == 0u || changed > 0.02f); // the feature under test did something
                    if (i == 4u) CheckKneesOverToes(bundle, local);
                }
            }
            ArenaRestore(&GlobalArena, mark);
        }
    }
    Scene_Destroy(&gTestScene);
}

static void TestBundleLifetime(void)
{
    GeometryCounts baseline = CurrentGeometry();
    OpenTestScene();
    u32 cube = Scene_AddRuntimeBundle(&gTestScene, GetUnitCube(), "Cube");
    u32 sphere = Scene_AddRuntimeBundle(&gTestScene, GetUnitSphere(), "Sphere");
    u32 mesh = Scene_AddBundleFromPath(&gTestScene, SELF_TEST_MESH);
    u32 skinned = Scene_AddBundleFromPath(&gTestScene, SELF_TEST_SKINNED);
    CHECK(cube != INVALID_BUNDLE && sphere != INVALID_BUNDLE && mesh != INVALID_BUNDLE && skinned != INVALID_BUNDLE);
    CHECK(Scene_AddBundleFromPath(&gTestScene, SELF_TEST_MESH) == mesh);
    CHECK(Scene_AddRuntimeBundle(&gTestScene, GetUnitCube(), "Cube") == cube);
    CHECK(BundleHasAlbedo(&gTestScene, cube));
    CHECK(BundleHasAlbedo(&gTestScene, sphere));

    u32 reAddIndices[3] = { 0 };
    for (u32 i = 0; i < 3u; i++)
    {
        BundleHandle removed = cube;
        Scene_RemoveBundle(&gTestScene, cube);
        cube = Scene_AddRuntimeBundle(&gTestScene, GetUnitCube(), "Cube");
        if (!CHECK(cube != INVALID_BUNDLE)) break;
        // the slot is reused, the old handle must not reach the new bundle
        CHECK(Handle_Slot(cube) == Handle_Slot(removed) && cube != removed);
        CHECK(!Scene_Bundle(&gTestScene, removed));
        CHECK(Scene_Spawn(&gTestScene, removed, VecZero(), QIdentity(), VecOne(), EntityFlags_None).numEntityAdded == 0);
        CHECK(Scene_RemoveBundle(&gTestScene, removed) == 0 && Scene_Bundle(&gTestScene, cube));
        reAddIndices[i] = (u32)GetUnitCube()->totalIndices;
        CHECK(BundleHasAlbedo(&gTestScene, cube));
    }
    CHECK(reAddIndices[0] == reAddIndices[2]);

    Scene_RemoveBundle(&gTestScene, skinned);
    skinned = Scene_AddBundleFromPath(&gTestScene, SELF_TEST_SKINNED);
    CHECK(skinned != INVALID_BUNDLE);

    CHECK(Scene_Spawn(&gTestScene, cube, VecZero(), QIdentity(), VecOne(), EntityFlags_None).numEntityAdded > 0);
    CHECK(Scene_Spawn(&gTestScene, mesh, VecZero(), QIdentity(), VecOne(), EntityFlags_None).numEntityAdded > 0);
    CHECK(Scene_Spawn(&gTestScene, sphere, VecZero(), QIdentity(), VecOne(), EntityFlags_None).numEntityAdded > 0);
    u32 numSurface = gTestScene.surfaceSet.numEntities;
    u32 numCube = BundleEntityCount(&gTestScene, "Cube");
    u32 numMesh = BundleEntityCount(&gTestScene, SELF_TEST_MESH);

    EnsurePath(SELF_TEST_SCENE);
    CHECK(SceneSerializer_Save(&gTestScene, SELF_TEST_SCENE));
    Scene_Destroy(&gTestScene);
    CHECK(WaitForGeometry(baseline));

    OpenTestScene();
    if (CHECK(SceneSerializer_Load(&gTestScene, SELF_TEST_SCENE, NULL)))
    {
        CHECK(gTestScene.surfaceSet.numEntities == numSurface);
        CHECK(BundleEntityCount(&gTestScene, "Cube") == numCube);
        CHECK(BundleEntityCount(&gTestScene, SELF_TEST_MESH) == numMesh);
        CHECK(AllRuntimeBundlesHaveAlbedo(&gTestScene));
        bool baked = gTestScene.texturesBaked != 0;
        SDL_Log("SELFTEST reloaded scene baked=%d", baked);
        u32 added = Scene_AddRuntimeBundle(&gTestScene, GetUnitCone(), "Cone");
        CHECK(added != INVALID_BUNDLE);
        CHECK(AllRuntimeBundlesHaveAlbedo(&gTestScene));
    }
    Scene_Destroy(&gTestScene);
    CHECK(WaitForGeometry(baseline));

    OpenTestScene();
    if (CHECK(SceneSerializer_Load(&gTestScene, SELF_TEST_OLD, NULL)))
        CHECK(AllRuntimeBundlesHaveAlbedo(&gTestScene));
    Scene_Destroy(&gTestScene);
    CHECK(WaitForGeometry(baseline));
}

static void TestFoliageParams(void)
{
    if (!CHECK(Foliage_NumTypes() >= 2u)) return;

    FoliageParams base, other;
    Foliage_GetParams(0, &base);
    Foliage_GetParams(1, &other);
    base.groupIndex = other.groupIndex = 0;
    base.density = 7.0f;
    Foliage_SetParams(1, &other);
    Foliage_SetParams(0, &base);

    Foliage_GetParams(1, &other);
    CHECK(other.density == 7.0f);
    other.density = 3.0f;
    Foliage_SetParams(1, &other);
    Foliage_GetParams(0, &base);
    CHECK(base.density == 7.0f);

    // rock variants register as ProcRock0..3, before the procedural trees
    u32 rock = 0u;
    while (rock < Foliage_NumTypes() && !StringEqual(Foliage_TypeName(rock), "ProcRock", 8)) rock++;
    if (!CHECK(rock < Foliage_NumTypes())) return;
    FoliageParams params;
    Foliage_GetParams(rock, &params);
    params.colliderRadius = 0.5f;
    params.density = 4.5f;
    Foliage_SetParams(rock, &params);
    EnsurePath(SELF_TEST_FOLIAGE);
    Foliage_Save(SELF_TEST_FOLIAGE);
    params.colliderRadius = 2.0f;
    params.density = 9.0f;
    Foliage_SetParams(rock, &params);
    Foliage_Load(SELF_TEST_FOLIAGE);
    Foliage_GetParams(rock, &params);
    CHECK(Absf32(params.colliderRadius - 0.5f) < 0.001f);
    CHECK(Absf32(params.density - 4.5f) < 0.001f);
}

static bool FindRock(FoliageInstance* out)
{
    const RenderSet* set = &Foliage_GetScene()->surfaceSet;
    for (u32 i = 0; i < set->numEntities; i++)
        if (Foliage_FindInstance(EntityGetSparseID(&set->entities[i]), out) && out->target == HarvestTarget_Rock)
            return true;
    return false;
}

static u32 CountRocks(u32 key, u32* numWithKey)
{
    const RenderSet* set = &Foliage_GetScene()->surfaceSet;
    u32 count = 0;
    *numWithKey = 0;
    for (u32 i = 0; i < set->numEntities; i++)
    {
        FoliageInstance instance;
        if (!Foliage_FindInstance(EntityGetSparseID(&set->entities[i]), &instance)) continue;
        if (instance.target != HarvestTarget_Rock) continue;
        count++;
        *numWithKey += instance.key == key;
    }
    return count;
}

// full terrain generation is slow, these tests only need enough chunks to hold some foliage.
// numEntities counts render nodes and multi node foliage reaches the minimum from a few
// chunks, so also pump until a rock is placed (rocks are rare, the rock tests need one)
static void PumpTerrain(void)
{
    const RenderSet* set = &Foliage_GetScene()->surfaceSet;
    FoliageInstance rock;
    for (u32 i = 0; i < 400 && (set->numEntities < SELF_TEST_MIN_FOLIAGE || !FindRock(&rock)); i++)
    {
        tUpdate();
        SDL_Delay(2);
    }
}

static void TestRockBreaking(void)
{
    Scene* scene = GetActiveScene();
    FoliageInstance rock;
    if (!CHECK(FindRock(&rock))) return;

    const RenderSet* set = &Foliage_GetScene()->surfaceSet;
    u32 withKey;
    u32 numRocks = CountRocks(rock.key, &withKey);
    CHECK(withKey == 1u);
    // the tool contact query finds the rock at its center and nothing far above it
    float3 center = EntityGetPos(&rock.entity);
    float3 above = { center.x, center.y + 50.0f, center.z };
    PhysTouch touch;
    Physics_OverlapCapsule(center, center, 0.1f, PhysBit_Foliage, &touch);
    bool found = false;
    for (u32 i = 0; i < touch.numFoliage; i++)
        found |= EntityIDSparse(touch.foliage[i]) == rock.sparseIdx;
    CHECK(found);
    Physics_OverlapCapsule(above, above, 0.1f, PhysBit_Foliage, &touch);
    CHECK(touch.numFoliage == 0u);
    Physics_OverlapCapsule(above, center, 0.1f, PhysBit_Foliage, &touch); // swept
    CHECK(touch.numFoliage > 0u);

    Foliage_RemoveInstance(&rock);
    CHECK(CountRocks(rock.key, &withKey) == numRocks - 1u && withKey == 0u);
    CHECK(RenderSet_Validate(set, "breaking"));

    // a full foliage rebuild must not bring the broken rock back
    for (u32 i = 0; i < Foliage_NumTypes(); i++)
    {
        FoliageParams foliage;
        Foliage_GetParams(i, &foliage);
        Foliage_SetParams(i, &foliage);
    }
    // dirty chunks are rebuilt in worker batches over several frames
    for (u32 i = 0; i < 1200; i++)
    {
        tUpdate();
        SDL_Delay(2);
    }
    CHECK(CountRocks(rock.key, &withKey) > 0u && withKey == 0u);
}

// anything that moves dense entities has to request a gpu upload by itself, otherwise the
// stale copy gets culled with the new counts (rocks popping while chunks stream out)
static void TestFoliageUploadRequest(void)
{
    RenderSet* set = &Foliage_GetScene()->surfaceSet;
    FoliageInstance rock;
    if (!CHECK(FindRock(&rock))) return;

    set->layoutDirty = 0;
    Foliage_RemoveInstance(&rock); // stages the removal and compacts
    CHECK(set->layoutDirty != 0);
    set->layoutDirty = 0;
    RenderSet_CompactEntities(set); // nothing left to compact, so no gpu upload is requested
    CHECK(set->layoutDirty == 0);
}

// every placed object has to be found back from nothing but its sparse id and position
static void TestFoliageLookup(void)
{
    u32 total = 0, missed = 0;
    IterateSetBits(tGetOccupiedChunksBitset(), T_CHUNK_BITSET_WORDS * 64,
    {
        const tChunk* chunk = tGetChunkByIndex(bitId);
        for (u32 j = 0; chunk && j < chunk->foliageCount; j++)
        {
            FoliageInstance instance;
            total++;
            if (!Foliage_FindInstance(chunk->foliageEntities[j].range.start, &instance) ||
                instance.key != chunk->foliageEntities[j].key ||
                instance.chunkMin.x != chunk->min.x || instance.chunkMin.y != chunk->min.y || instance.chunkMin.z != chunk->min.z)
                missed++;
        }
    });
    SDL_Log("SELFTEST foliage lookup: %u objects, %u missed", total, missed);
    CHECK(total > 0u);
    CHECK(missed == 0u);
}

// generating terrain dominates the run time, these share one world
static void TestFoliageWorld(void)
{
    if (!CHECK(Scene_NewActive() != NULL)) return;
    TerrainGenParams params = Terrain_DefaultGenParams();
    Terrain_CreateWorld(&params);
    PumpTerrain();

    SDL_Log("SELFTEST foliage lookup");
    TestFoliageLookup();
    SDL_Log("SELFTEST gameplay");
    Gameplay_SelfTest(SelfTestCheck); // first, it needs the rocks the tests below remove
    SDL_Log("SELFTEST rock breaking");
    TestRockBreaking();
    SDL_Log("SELFTEST foliage upload request");
    TestFoliageUploadRequest();

    Terrain_DeleteWorld();
}

static void TestTerrainFiles(void)
{
    TerrainGenParams params = Terrain_DefaultGenParams();
    params.carveFreq = 0.0123f;
    params.caveRadius = 3.25f;
    Terrain_CreateWorld(&params);
    Terrain_SculptSphere((float3){ 0.0f, 0.0f, 0.0f }, 6.0f, 4.0f, 0.5f);
    u32 numEdited = Terrain_NumEditedRegions();
    CHECK(numEdited > 0u);

    EnsurePath(SELF_TEST_TERRAIN);
    CHECK(Terrain_SaveWorld(SELF_TEST_TERRAIN));
    char* text = ReadAllFileAlloc(SELF_TEST_TERRAIN);
    if (CHECK(text != NULL))
    {
        CHECK(StringEqual(text, "terrain 1", 9));
        FreeAllText(text);
    }

    Terrain_DeleteWorld();
    CHECK(Terrain_NumEditedRegions() == 0u);
    Terrain_LoadWorld(SELF_TEST_TERRAIN);
    CHECK(Terrain_NumEditedRegions() == numEdited);
    CHECK(Absf32(Terrain_GetGenParams()->carveFreq - 0.0123f) < 0.00001f);
    CHECK(Absf32(Terrain_GetGenParams()->caveRadius - 3.25f) < 0.00001f);
    Terrain_DeleteWorld();
}

// edit deltas are 8 bit in files: exact up to 127 field steps, off by at most one step above, and a second round
// trip changes nothing
#define QUANT_RADIUS 8
#define QUANT_SIDE   (2 * QUANT_RADIUS + 1)
#define QUANT_VALUES (2 * QUANT_SIDE * QUANT_SIDE * QUANT_SIDE) // two places: x 0 and x 40

// out: the deltas now. reference: compared against them, NULL to only read. returns the largest difference
static f32 QuantScan(f32* values, const f32* reference)
{
    f32 maxError = 0.0f;
    u32 at = 0u;
    for (s32 place = 0; place < 2; place++)
    for (s32 z = -QUANT_RADIUS; z <= QUANT_RADIUS; z++)
    for (s32 y = -QUANT_RADIUS; y <= QUANT_RADIUS; y++)
    for (s32 x = -QUANT_RADIUS; x <= QUANT_RADIUS; x++, at++)
    {
        values[at] = TerrainEdit_DeltaAt(x + place * 40, y, z);
        if (reference) maxError = Maxf32(maxError, Absf32(values[at] - reference[at]));
    }
    return maxError;
}

static void TestTerrainEditQuantization(void)
{
    static f32 reference[QUANT_VALUES], loaded[QUANT_VALUES];
    TerrainGenParams params = Terrain_DefaultGenParams();
    Terrain_CreateWorld(&params);
    Terrain_DeleteWorld();
    Terrain_CreateWorld(&params);

    // a shallow dig stays under 127 steps, a deep pile of strokes goes over and gets the scale of 2
    Terrain_SculptSphere((float3){ 0.0f, 0.0f, 0.0f }, 5.0f, -0.55f, 0.5f);
    for (u32 i = 0; i < 2u; i++) Terrain_SculptSphere((float3){ 40.0f, 0.0f, 0.0f }, 5.0f, 3.9f, 0.5f); // 2 * 124 steps
    for (u32 i = 0; i < 6u; i++) Terrain_Flatten((float3){ 0.0f, 0.0f, 0.0f }, 4.0f, 2.0f, 0.7f, 0.6f);

    u32 numEdited = Terrain_NumEditedRegions();
    for (u32 pass = 0; pass < 2u; pass++)
    {
        QuantScan(reference, NULL);

        u64 capacity = Terrain_EditsBound();
        void* image = SDL_malloc((size_t)capacity);
        if (!CHECK(image != NULL)) break;
        u64 size = Terrain_SerializeEdits(image, capacity);
        CHECK(size > 0u);
        CHECK(Terrain_DeserializeEdits(image, size));
        SDL_free(image);
        CHECK(Terrain_NumEditedRegions() == numEdited);

        f32 error = QuantScan(loaded, reference);
        SDL_Log("SELFTEST terrain edit 8 bit round trip %u: max error %.5f m (field step %.5f)", pass, error, T_SDF_DECODE);
        if (pass == 0u) CHECK(error <= T_SDF_DECODE * 1.001f);
        else CHECK(error == 0.0f); // already on the 8 bit grid, saving again changes nothing
    }
    Terrain_DeleteWorld();
}

bool SelfTest_Requested(int argc, char* argv[])
{
    for (int i = 1; i < argc; i++)
        if (StringLength(argv[i]) == 10 && StringEqual(argv[i], "--selftest", 10))
            return true;
    return false;
}

bool SelfTest_Run(void)
{
    gNumChecks = gNumFailures = 0;
    tSetEnabled(false);

    SDL_Log("SELFTEST primitives");
    TestMoverJump();
    TestPrimitives();
    SDL_Log("SELFTEST image memory");
    TestImageMemory();
    SDL_Log("SELFTEST bundle lifetime");
    TestLightHandles();
    TestBundleLifetime();
    SDL_Log("SELFTEST skinned raycast");
    TestSkinnedRaycast();
    SDL_Log("SELFTEST animation pose");
    TestAnimationPose();
    SDL_Log("SELFTEST transient save");
    TestTransientSave();
    SDL_Log("SELFTEST foliage params");
    TestFoliageParams();
    TestFoliageWorld();
    SDL_Log("SELFTEST particles");
    CHECK(Particles_SelfTest());
    SDL_Log("SELFTEST terrain files");
    TestTerrainFiles();
    SDL_Log("SELFTEST terrain edit quantization");
    TestTerrainEditQuantization();

    SDL_Log("SELFTEST done: %u checks, %u failures", gNumChecks, gNumFailures);
    return gNumFailures == 0u;
}
