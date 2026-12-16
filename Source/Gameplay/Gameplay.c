
#include "Gameplay.h"
#include "Include/TouchControls.h"
#include "Harvest.h"
#include "HitShake.h"

#include <box3d/box3d.h>
#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_mouse.h>

#include "Include/Scene.h"
#include "Include/SceneBundleCache.h"
#include "Include/Terrain.h"
#include "Include/Camera.h"
#include "Include/BVH.h"
#include "Include/AssetManager.h"
#include "Include/Editor.h"
#include "Debris.h"
#include "Placeables.h"

#define GRASS_DEBRIS_RADIUS    1.0f
#include "Include/Rendering.h" // light

#include "Include/UIWindow.h"
#include "Include/UIRenderer.h"
#include "Include/Graphics.h"
#include "Include/Script.h"

// the tools, then models that are only placed in the world
#define ModelCampfire NumTools
#define NumModels     (NumTools + 1)

static const char* modelPaths[NumModels] = {
    "Assets/Meshes/Biker/Biker.gltf",
    "Assets/Meshes/Axe/scene.gltf",
    "Assets/Meshes/Pickaxe/scene.gltf",
    "Assets/Meshes/Shovel/scene.gltf",
    NULL, // torch, generated
    NULL  // campfire, generated
};

// props built in the engine from existing textures (PropGen.c), NULL loads modelPaths
typedef SceneBundle* (*ModelGenerator)(void);
static const ModelGenerator modelGenerators[NumModels] = {
    [ToolTorch]     = GenerateTorch,
    [ModelCampfire] = GenerateCampfire
};

static const char* toolNames[NumModels] = {
    "Character", "Axe", "Pickaxe", "Shovel", "Torch", "Campfire"
};

typedef struct GameState_
{
    Gameplay game;
    SceneBundleStage* loadedModels[NumModels];
    // generated bundles, freed one scene later when no scene uses them anymore
    SceneBundle* generatedModels[NumModels];
    SceneBundle* retiredModels[NumModels];
    FireState heldTorchFire;
    f32 frameTime;  // seconds of the last Game_Update, torch effects use it
    f32 fireTime;   // flicker phase of the fires
    SDL_AtomicInt pendingLoads; // LoadObjectAsync jobs, a reload waits for them
} GameState;

static GameState* gState;
const ScriptState Gameplay_State = { "Gameplay", (void**)&gState, sizeof(GameState), 1, NULL };

static void UpdateFires(Gameplay* gp, f32 dt);

static void OnObjectLoaded(ToolID modelId)
{
    SceneBundleStage* stage = gState->loadedModels[modelId];
    gState->loadedModels[modelId] = NULL;
    Gameplay* gp = (Gameplay*)&gState->game;
    Character* ch = &gp->character;
    Scene* scene = gp->scene;
    if (!stage) {
        AX_WARN("import to scene failed: %s", toolNames[modelId]);
        return;
    }
    u32 bundleIdx = Scene_PublishBundle(scene, stage);
    DeAllocTLSF(stage);
    if (bundleIdx == INVALID_BUNDLE) {
        AX_WARN("import to scene failed: %s", toolNames[modelId]);
        return;
    }

    if (modelId == ModelCampfire)
    {
        Placeables_SetBundles(INVALID_BUNDLE, bundleIdx); // only spawned when the player sets one down
        return;
    }
    if (modelId == ToolTorch) Placeables_SetBundles(bundleIdx, INVALID_BUNDLE);

    SpawnResult sparseResult = Scene_Spawn(scene, bundleIdx, VecZero(), QIdentity(), VecOne(), EntityFlags_Transient);
    EntityID id = EntityIDFromSparseData(scene, sparseResult.sparse);
    Entity* entity = Scene_GetEntity(scene, id);
    if (modelId == ToolNone)
    { 
        EntityScaleRec(scene, entity, VecSet1(ch->scale), true);
        ch->bundle = scene->bundleRefs[bundleIdx].bundle;
        ch->sparse = sparseResult.sparse;
        ch->numEntities = sparseResult.numEntityAdded;
        ch->entity = id;
        SpawnCharacter(ch, scene, entity, bundleIdx);
        Tools_LoadSockets(gp->tools, ch->bundle, ch->scale);
    }
    else
    {
        Tool* tool = gp->tools + modelId - 1;
        tool->numEntity = sparseResult.numEntityAdded;
        tool->id = id;
    }
}

// drops pending readbacks so bones of a previous character are never consumed
static void ResetBoneReadback(Gameplay* gp)
{
    for (u32 i = 0; i < BONE_READBACK_COUNT; i++)
    {
        if (gp->boneFence[i]) SDL_ReleaseGPUFence(g_GPUDevice, gp->boneFence[i]);
        gp->boneFence[i] = NULL;
    }
    gp->boneWrite = 0u;
    gp->bonesValid = false;
}

void Game_BeforeDestroyScene(void* ctx, void* scene)
{
    (void)ctx;
    Gameplay* gp = &gState->game;
    Scene_RemoveEntity((Scene*)scene, gp->character.entity);
    for (s32 i = 1; i < NumTools; i++)
        Scene_RemoveEntity((Scene*)scene, gp->tools[i-1].id);
    gp->character.entity = gp->axe.id = gp->pickAxe.id = gp->shovel.id = gp->torch.id = INVALID_ENTITY;
    Placeables_Reset();
    ResetBoneReadback(gp);
}

static s32 LoadObjectAsync(void* userData)
{
    u64 idx = (u64)userData;
    BundleDesc desc = { .path = modelPaths[idx], .transient = true };
    if (modelGenerators[idx])
    {
        // runs on a worker thread: generator scratch must not bump the main thread's GlobalArena
        ArenaScratch genArena;
        if (!ArenaBeginScratch(&genArena, ARENA_SCRATCH_SIZE, toolNames[idx]))
        {
            AX_WARN("model generation failed: scratch arena allocation failed: %s", toolNames[idx]);
            gState->loadedModels[idx] = NULL;
            SDL_AddAtomicInt(&gState->pendingLoads, -1);
            return 0;
        }
        gState->generatedModels[idx] = modelGenerators[idx]();
        ArenaEndScratch(&genArena);
        desc = (BundleDesc){ .path = toolNames[idx], .runtime = gState->generatedModels[idx], .transient = true };
    }
    gState->loadedModels[idx] = Scene_StageBundle(&desc);
    SDL_AddAtomicInt(&gState->pendingLoads, -1);
    return 1;
}

void Game_OpenScene(void* ctx, void* sc)
{
    (void)ctx;
    Gameplay* gp = &gState->game;
    gp->scene = (Scene*)sc;

    for (u32 i = 0; i < NumModels; i++)
    {
        FreeRuntimeBundle(gState->retiredModels[i]);
        gState->retiredModels[i] = gState->generatedModels[i];
        gState->generatedModels[i] = NULL;
    }
    for (u64 i = 0; i < NumModels; i++)
    {
        SDL_AddAtomicInt(&gState->pendingLoads, 1);
        AsyncRun(toolNames[i], LoadObjectAsync, NULL, (void*)i);
    }
}

static mat4x4 GetBone(void* mapped, u32 joint, Character* ch, Entity* character)
{
    ALIGNSIMD u32 buffer[AnimMtxNumF32];
    MemCopy(buffer, (u32*)mapped + (joint * AnimMtxNumF32), sizeof(buffer));
    mat4x4 boneMat = UnpackGPUBone(buffer);
    mat4x4 bindMatrix = M44Inverse(ch->anim.invBind[joint - ch->anim.jointOffset]);
    bindMatrix = M44Multiply(bindMatrix, boneMat);
    return M44Multiply(bindMatrix,
                M44PositionRotationScaleVec(VecZero(), QNorm(EntityGetRotation(character)), VecSet1(ch->scale)));
}

static void HandleInputs(Character* ch, Gameplay* gp)
{
    f32 shift = GetKeyDown(SDLK_LSHIFT) ? -1.0f : 1.0f;
    bool playing = ch->active;
    bool touch = TouchControlsEnabled();
    // touch has no cursor to lock, a finger on the screen is never a stray ui click
    bool mouseLocked = SDL_GetWindowRelativeMouseMode(g_SDLWindow) || touch;
    TouchControlsSetPlaying(playing);
    bool rightShoulder = GetGamepadButtonPressed(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    bool rightShoulderHeld = GetGamepadButton(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    bool leftShoulder = GetGamepadButtonPressed(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);

    if (GetKeyPressed(SDLK_SPACE) || GetGamepadButtonPressed(SDL_GAMEPAD_BUTTON_SOUTH))
        ch->anim.jumpRequested = true;

    // the torch is carried, there is nothing to swing it at. holding the button keeps swinging,
    // a swing still running ignores the request so the next one starts when it ends
    if (playing && gp->currentTool != ToolTorch &&
        ((!touch && GetMouseDown(MouseButton_Left)) || rightShoulderHeld)) // a touch left click is a ui tap
        Harvest_Swing(ch, gp->currentTool, Tools_GetAnim(gp->currentTool, &ch->anim));

    if (GetGamepadButtonPressed(SDL_GAMEPAD_BUTTON_DPAD_LEFT))
    {
        if (gp->currentTool == 0) gp->currentTool = NumTools - 1;
        else gp->currentTool--;
    }

    if (GetGamepadButtonPressed(SDL_GAMEPAD_BUTTON_DPAD_RIGHT))
    {
        gp->currentTool = (gp->currentTool + 1) % NumTools;
    }

    if (GetGamepadButtonPressed(SDL_GAMEPAD_BUTTON_START) || (shift == -1.0f && GetKeyPressed(SDLK_RETURN)))
    {
        DynamicMover_Launch(&ch->mover);
        b3Body_SetTransform(ch->mover.moverId, ch->position, b3Quat_identity);
        ch->rotation = QIdentity();
        ch->xRotation = 0.0f;
        ch->yRotation = 0.0f;
        ch->position = (b3Vec3){ 0.0f, 10.0f, 0.0f };
        ch->grounded = false;
        ch->active = !ch->active;
        SDL_SetWindowRelativeMouseMode(g_SDLWindow, ch->active);
        CameraSwitchMode(&g_Camera, CameraMode_TPS);
        
        if (ch->active == false)
        {
            g_Camera.position = F3Sub(g_Camera.position, F3MulF(g_Camera.front, 6.0f));
            CameraSwitchMode(&g_Camera, CameraMode_Fly);
        }
    }
    
    if (GetGamepadButtonPressed(SDL_GAMEPAD_BUTTON_GUIDE))
    {
        CameraMode camMode = g_Camera.mode;
        if (camMode == CameraMode_FPS) CameraSwitchMode(&g_Camera, CameraMode_TPS);
        if (camMode == CameraMode_TPS) CameraSwitchMode(&g_Camera, CameraMode_FPS);
    }

    if (GetKeyPressed(SDLK_F) || GetKeyPressed(SDLK_T))
    {
        CameraSwitchMode(&g_Camera, GetKeyPressed(SDLK_F) ? CameraMode_FPS : CameraMode_TPS);
    }

    if (!touch && GetKeyPressed(SDLK_LALT)) // toggle mouse visibility and lock
    {
        SDL_SetWindowRelativeMouseMode(g_SDLWindow, !mouseLocked);
    }

    // when we are dealing with UI disable tool choosing, non mouse platforms always can change
    // Disable tool selection while interacting with UI.
    bool canChooseTool = !SDL_HasMouse() || mouseLocked;
    if (canChooseTool)
    {
        if (GetKeyPressed(SDLK_0)) gp->currentTool = ToolNone;
        if (GetKeyPressed(SDLK_1)) gp->currentTool = ToolAxe;
        if (GetKeyPressed(SDLK_2)) gp->currentTool = ToolPickaxe;
        if (GetKeyPressed(SDLK_3)) gp->currentTool = ToolShovel;
        if (GetKeyPressed(SDLK_4)) gp->currentTool = ToolTorch;
    }

    // with the torch in hand: E sets a torch down where the camera looks or picks the one there up,
    // C does the same with a campfire
    if (playing && gp->currentTool == ToolTorch && mouseLocked)
    {
        float3 characterPos = B3VecToFloat3(ch->position);
        if (GetKeyPressed(SDLK_E) || rightShoulder) Placeables_Toggle(Fire_Torch, gp->scene, characterPos, g_Camera.position, g_Camera.front);
        if (GetKeyPressed(SDLK_C) || leftShoulder) Placeables_Toggle(Fire_Campfire, gp->scene, characterPos, g_Camera.position, g_Camera.front);
    }
    // const f32 delta = 0.01f;
    // if (GetKeyDown(SDLK_KP_1)) gp->cameraOffset.x  += delta * shift;
    // if (GetKeyDown(SDLK_KP_2)) gp->cameraOffset.y  += delta * shift;
    // if (GetKeyDown(SDLK_KP_3)) gp->cameraOffset.z  += delta * shift;
    // if (GetKeyDown(SDLK_KP_4)) gp->cameraXRotation += delta * shift * MATH_PI;
}

static void CharacterUI(Character* ch, Gameplay* gp)
{
    static bool open = true;
    if (UIBeginWindowId(CLAY_ID("Character"), "Character",
                        (float2) { 1400.0f, 40.0f }, (float2) { 500.0f, 260.0f }, 
                        &open, UIWindowFlags_NoClose))
    {
        UIText("Character Settings");
        UIEditFloatN("cameraOffset", &gp->cameraOffset.x, 3, -4.0f, 4.0f, 3);
        UIEditFloat("cameraXRot", &gp->cameraXRotation, 0.0f, 100.0f, 0.1f, 3);
        UISliderFloatValue("fpsArmRaise", &ch->anim.fpsArmRaise, -45.0f, 45.0f, 1);
        UIReadonlyRow(CLAY_ID("CharVelocityR"), "velocity", UIFmtV3(&ch->velocity.x, 3));
        f32 sqr = b3LengthSquared(ch->velocity);
        UIReadonlyRow(CLAY_ID("CharSpeedR"), "speed", UIFmtF(Sqrtf(sqr + 0.001f), 3));
        u32 toolIdx = gp->currentTool;
        if (toolIdx != ToolNone && gp->tools[toolIdx-1].id != INVALID_ENTITY)
            Tools_EditUI(&gp->tools[toolIdx - 1]);
        UISpacing(CLAY_ID("CharacterMovementDevider"), 10);
        
        // UIEditFloat("density"              , ch->mover.density             , 0.0f, 200.0f  * 4.0f, 200.0f  / 15.0f, 3);
        UIEditFloat("jumpSpeed"            , &ch->mover.jumpSpeed           , 0.0f, 7.0f    * 8.0f, 7.0f    / 15.0f, 3);
        UIEditFloat("maxSpeed"             , &ch->mover.maxSpeed            , 0.0f, 6.0f    * 8.0f, 6.0f    / 15.0f, 3);
        UIEditFloat("minSpeed"             , &ch->mover.minSpeed            , 0.0f, 0.1f    * 8.0f, 0.1f    / 15.0f, 3);
        UIEditFloat("stopSpeed"            , &ch->mover.stopSpeed           , 0.0f, 3.0f    * 8.0f, 3.0f    / 15.0f, 3);
        UIEditFloat("accelerate"           , &ch->mover.accelerate          , 0.0f, 20.0f   * 8.0f, 20.0f   / 15.0f, 3);
        UIEditFloat("airSteer"             , &ch->mover.airSteer            , 0.0f, 0.25f   * 8.0f, 0.25f   / 15.0f, 3);
        UIEditFloat("friction"             , &ch->mover.friction            , 0.0f, 8.0f    * 8.0f, 8.0f    / 15.0f, 3);
        UIEditFloat("gravityScale"         , &ch->mover.gravityScale        , 0.0f, 1.5f    * 8.0f, 1.5f    / 15.0f, 3);
        UIEditFloat("maxGroundForce"       , &ch->mover.maxGroundForce      , 0.0f, 6000.0f * 8.0f, 6000.0f / 15.0f, 3);
        UIEditFloat("maxAirForce"          , &ch->mover.maxAirForce         , 0.0f, 1500.0f * 8.0f, 1500.0f / 15.0f, 3);
        UIEditFloat("pogoRestLength"       , &ch->mover.pogoRestLength      , 0.0f, 0.9f    * 8.0f, 0.9f    / 15.0f, 3);
        UIEditFloat("pogoHertz"            , &ch->mover.pogoHertz           , 0.0f, 3.0f    * 8.0f, 3.0f    / 15.0f, 3);
        UIEditFloat("pogoDampingRatio"     , &ch->mover.pogoDampingRatio    , 0.0f, 0.8f    * 8.0f, 0.8f    / 15.0f, 3);
        UIEditFloat("pogoCompressionScale" , &ch->mover.pogoCompressionScale, 0.0f, 100.0f  * 8.0f, 100.0f  / 15.0f, 3);
        UIEditFloat("pogoTensionScale"     , &ch->mover.pogoTensionScale    , 0.0f, 100.0f  * 8.0f, 100.0f  / 15.0f, 3);

        UIEndWindow();
    }
}

static void DebugLight(Gameplay* gp, Entity* character)
{
    LightGPU light;
    MemsetZero(&light, sizeof(LightGPU));
    Vec3Store(light.positionRadius, character->position);
    light.positionRadius[3] = 7.0f;
    f32 directionCone[4] = { 0.0f, -1.0f, 0.0f, 0.0f };
    f32 color[3] = { 1.0f, 0.9f, 0.75f };
    LightGPU_SetDirectionCone(&light, directionCone);
    LightGPU_SetColor3(&light, color);
    LightGPU_SetIntensity(&light, 16.5f);
    light.type = LightType_Point;
    light.flags = LIGHT_FLAG_SHADOWED;
    light.shadowIndex = 0;
    RendererSetLights(&light, 1);
}

// reads every finished readback oldest first, so the newest one wins
static void ConsumeBoneReadbacks(Gameplay* gp, Entity* character)
{
    Character* ch = &gp->character;
    for (u32 i = 0; i < BONE_READBACK_COUNT; i++)
    {
        u32 slot = (gp->boneWrite + i) % BONE_READBACK_COUNT;
        if (!gp->boneFence[slot]) continue;
        if (!SDL_QueryGPUFence(g_GPUDevice, gp->boneFence[slot])) break; // newer ones are not done either

        void* mapped = SDL_MapGPUTransferBuffer(g_GPUDevice, gp->boneTransfer[slot], false);
        if (mapped)
        {
            gp->headBoneMat    = GetBone(mapped, ch->anim.headJoint, ch, character);
            gp->headTopBoneMat = GetBone(mapped, ch->anim.headTopJoint, ch, character);
            gp->handBoneMat    = GetBone(mapped, ch->anim.rightHandJoint, ch, character);
            gp->bonesValid = true;
            SDL_UnmapGPUTransferBuffer(g_GPUDevice, gp->boneTransfer[slot]);
        }
        SDL_ReleaseGPUFence(g_GPUDevice, gp->boneFence[slot]);
        gp->boneFence[slot] = NULL;
    }
}

void Game_UpdateBones(void)
{
    Gameplay* gp = &gState->game;
    Entity* character = RenderSet_GetEntity(&gp->scene->skinnedSet, gp->character.entity);
    if (character) ConsumeBoneReadbacks(gp, character);

    u32 slot = gp->boneWrite;
    // all slots busy: animate without a readback this frame
    SDL_GPUTransferBuffer* transfer = gp->boneFence[slot] ? NULL : gp->boneTransfer[slot];
    SDL_GPUFence* fence = RendererUploadAnimations(GetActiveScene(), gp->character.sparse, transfer);
    if (!fence) return;

    gp->boneFence[slot] = fence;
    gp->boneWrite = (slot + 1u) % BONE_READBACK_COUNT;
}

void Game_UseBones(void)
{
    Gameplay* gp = &gState->game;
    Character* ch = &gp->character;
    Entity* character = RenderSet_GetEntity(&gp->scene->skinnedSet, gp->character.entity);
    if (!character) return;

    if (ch->active)
    {
        float3 cameraOffset = gp->cameraOffset;
        if (g_Camera.mode != CameraMode_FPS)
        {
            cameraOffset.x = cameraOffset.y = 0;
            // cameraOffset.y = VecGetY(ch->size) * 0.7f;
        }
        float3 base = F3Add(B3VecToFloat3(ch->position), QMulVec3(cameraOffset, ch->rotation));
        v128f eyePos = VecLerp(M44ExtractPositionV(gp->headBoneMat), M44ExtractPositionV(gp->headTopBoneMat), 0.5f);
        g_Camera.position = F3Add(base, Vec3Get(eyePos));
        g_Camera.target = g_Camera.position;
    }

    // only the tool in hand is drawn, the others would stay where they were last held
    for (u32 t = ToolAxe; t < NumTools; t++)
        Tools_SetHidden(gp->tools + t - 1, &gp->scene->surfaceSet, t != gp->currentTool || !gp->bonesValid);

    gp->toolTipValid = false;
    if (gp->currentTool != ToolNone && gp->bonesValid)
    {
        mat4x4 hand = gp->handBoneMat;
        hand.r[0] = VecNorm(hand.r[0]);
        hand.r[1] = VecNorm(hand.r[1]);
        hand.r[2] = VecNorm(hand.r[2]);
        gp->toolTipValid = Tools_Hold(gp->tools + gp->currentTool - 1, &gp->scene->surfaceSet, hand,
                                      Vec3Load(&ch->position.x), gp->toolTouching, &gp->toolTip);
    }

    UpdateFires(gp, gState->frameTime);
}

void Game_AfterPhysics(void* ctx, void* unused)
{
    (void)ctx;
    (void)unused;
    CharacterApplyTransform(&gState->game);
}

void Game_InitDevice(void)
{
    for (u32 i = 0; i < BONE_READBACK_COUNT; i++)
    {
        gState->game.boneTransfer[i] = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
            .size  = sizeof(u32) * AnimMtxNumF32 * MAX_BONES
        });
    }
}

void Game_Init(void)
{
    gState->game.gravity            = -25.0f;
    gState->game.groundMinNormalY   = 0.7f;
    gState->game.moveTolerance      = 0.001f;
    gState->game.cameraOffset       = (float3){ 0.0f, -0.0, 0.3f };
    gState->game.cameraXRotation    = MATH_HalfPI;
    gState->game.character.scale    = 1.8f;
    gState->game.character.rotation = QIdentity();
    gState->game.character.entity   = INVALID_ENTITY;
    gState->game.currentTool  = ToolNone;
    
    Tools_Init(gState->game.tools);
}

// the flame of the torch in the hand and the lights of the torch and the fires set down in the world.
// the particles are emitted every frame so they trail behind a moving torch, the lights are not part of the scene
static void UpdateFires(Gameplay* gp, f32 dt)
{
    LightGPU lights[SCENE_MAX_DYNAMIC_LIGHTS];
    u32 count = 0u;
    float3 viewer = g_Camera.position;
    gState->fireTime += dt;

    if (gp->currentTool == ToolTorch && gp->toolTipValid)
    {
        Fire_Emit(Fire_Torch, gp->toolTip, dt, &gState->heldTorchFire);
        Fire_MakeLight(Fire_Torch, gp->toolTip, gState->fireTime, &lights[count++]);
    }
    Placeables_Update(dt, viewer);
    count += Placeables_Lights(lights + count, SCENE_MAX_DYNAMIC_LIGHTS - count, viewer, gState->fireTime);
    Scene_SetDynamicLights(lights, count);
}

// the character first, loose debris takes the remaining slots
static void UpdateGrassPushers(const Character* ch)
{
    v128f pushers[TERRAIN_GRASS_MAX_PUSHERS];
    u32 count = 0u;
    v128f character = Vec3Load(&g_Camera.position.x);
    VecSetW(character, 4.5f); // if character inactive push by camera
    if (ch && ch->active)
    {
        character = VecSetR(ch->position.x, ch->position.y, ch->position.z, VecGetY(ch->size));
        pushers[count++] = character;
    }
    RendererSetFoliagePusher(character); // mesh foliage only bends around the character
    count += Debris_GetPushers(pushers + count, TERRAIN_GRASS_MAX_PUSHERS - count, GRASS_DEBRIS_RADIUS,
                               Vec3Get(character));
    tSetGrassPushers(pushers, count);
}

void Game_Update(f32 dt)
{
    gState->frameTime = Minf32(dt, 0.1f);
    Foliage_UpdateTreeCuts();
    Debris_Update(dt);
    HitShake_Update(dt);
    for (s32 i = 0; i < NumModels; i++)
        if (gState->loadedModels[i]) OnObjectLoaded(i);
    
    Gameplay* gp = &gState->game;
    Entity* character = RenderSet_GetEntity(&gp->scene->skinnedSet, gp->character.entity);
    if (character == NULL) { UpdateGrassPushers(NULL); return; }
    Character* ch = &gp->character;
    
    CharacterUI(ch, &gState->game);
    HandleInputs(ch, &gState->game);
    
    CharacterMovement(&gState->game, character, dt);
    Harvest_Update(&gState->game, dt);
    UpdateGrassPushers(ch);

    // DynamicMover_Draw(&ch->mover);
    // GizmoSetLineWidth(0.02f);
    // GizmoDrawCapsuleAt(B3VecTov128f(ch->position), VecGetY(ch->size), VecGetZ(ch->size), 0xFF0000FFu);
    // DebugLight(&gState->game, character);
}

bool Game_Busy(void)
{
    return SDL_GetAtomicInt(&gState->pendingLoads) != 0;
}

// the tool table is code, apply it again and keep what is spawned
void Game_Reload(void)
{
    Gameplay* gp = &gState->game;
    EntityID ids[NumTools - 1];
    u32 numEntity[NumTools - 1];
    for (u32 i = 0; i < NumTools - 1; i++)
    {
        ids[i] = gp->tools[i].id;
        numEntity[i] = gp->tools[i].numEntity;
    }
    Tools_Init(gp->tools);
    for (u32 i = 0; i < NumTools - 1; i++)
    {
        gp->tools[i].id = ids[i];
        gp->tools[i].numEntity = numEntity[i];
    }
    if (gp->character.entity != INVALID_ENTITY && gp->character.bundle)
        Tools_LoadSockets(gp->tools, gp->character.bundle, gp->character.scale);
}

void Game_Destroy(void)
{
    ResetBoneReadback(&gState->game);
    for (u32 i = 0; i < BONE_READBACK_COUNT; i++)
    {
        if (gState->game.boneTransfer[i]) SDL_ReleaseGPUTransferBuffer(g_GPUDevice, gState->game.boneTransfer[i]);
        gState->game.boneTransfer[i] = NULL;
    }
}
