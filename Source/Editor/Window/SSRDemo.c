//------------------------------------------------------------------------
// Screen space reflection test scenes: procedural layouts built from primitives at runtime, nothing is written to disk.
// the buttons in the Graphics window "Reflections" section replace the active scene and move the camera to the start.
//   Gallery   glossy checker floor, metal sphere roughness ramp (fade test), colored dielectric spheres,
//             tall colored pillars (floor reflection), a mirror wall (wall reflection), thin poles (thickness),
//             DamagedHelmet on a pedestal, open sky behind (sky fallback), colored point lights
//   Corridor  long glossy hallway with colored light strips on the walls and pillars along both sides,
//             reflections stretch toward the vanishing point and leave the screen at the edges (edge fade)
// every material is its own runtime bundle (one material per bundle), built once and reused across rebuilds.
#include "../EditorInternal.h"
#include "Include/Scene.h"
#include "Include/AssetManager.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/Camera.h"
#include "Include/Rendering.h"
#include "Include/Algorithm.h"
#include "Math/Quaternion.h"
#include "Math/Math.h"
#include "Math/Color.h"

#define SSR_DEMO_MAX_SCALE 10.0f // engine limit for an object's scale, larger boxes are tiled
#define SSR_DEMO_HELMET    "Assets/Meshes/Helmet/DamagedHelmet.glb"
// Khronos glTF sample models, copied locally into the gitignored Assets/Test: skipped with a warning when missing
#define SSR_DEMO_CHESS     "Assets/Test/ABeautifulGame/ABeautifulGame.gltf" // 0.7 m board, 0.17 m tall
#define SSR_DEMO_SPHERES   "Assets/Test/MetalRoughSpheres.glb"              // 9.6 x 9.3 m sphere grid facing +z, centered near y = -0.3

extern Camera g_Camera;
extern Scene* EditorNewScene(void);

typedef enum SSRDemoMaterial_
{
    SSRMat_FloorDark,
    SSRMat_FloorLight,
    SSRMat_Mirror,
    SSRMat_Gold0, SSRMat_Gold1, SSRMat_Gold2, SSRMat_Gold3, SSRMat_Gold4, SSRMat_Gold5, SSRMat_Gold6,
    SSRMat_Red, SSRMat_Green, SSRMat_Blue, SSRMat_White,
    SSRMat_PillarRed, SSRMat_PillarGreen, SSRMat_PillarBlue, SSRMat_PillarYellow,
    SSRMat_Concrete,
    SSRMat_Chrome,
    SSRMat_Count
} SSRDemoMaterial;

typedef enum SSRDemoShape_ { SSRShape_Cube, SSRShape_Sphere, SSRShape_Count } SSRDemoShape;

typedef struct SSRMaterialDef_
{
    u8  r, g, b;
    f32 metallic;
    f32 roughness;
} SSRMaterialDef;

// roughness ramp: 0.0 .. 0.6 crosses the forward shader's SSR fade (0.25 .. 0.6)
static const SSRMaterialDef kSSRMaterials[SSRMat_Count] = {
    [SSRMat_FloorDark]    = {  20,  22,  26, 0.0f, 0.06f },
    [SSRMat_FloorLight]   = { 170, 168, 160, 0.0f, 0.12f },
    [SSRMat_Mirror]       = { 245, 245, 245, 1.0f, 0.02f },
    [SSRMat_Gold0]        = { 255, 200,  90, 0.5f, 0.00f },
    [SSRMat_Gold1]        = { 255, 200,  90, 0.6f, 0.10f },
    [SSRMat_Gold2]        = { 255, 200,  90, 0.7f, 0.20f },
    [SSRMat_Gold3]        = { 255, 200,  90, 0.8f, 0.30f },
    [SSRMat_Gold4]        = { 255, 200,  90, 0.9f, 0.40f },
    [SSRMat_Gold5]        = { 255, 200,  90, 1.0f, 0.50f },
    [SSRMat_Gold6]        = { 255, 200,  90, 1.0f, 0.60f },
    [SSRMat_Red]          = { 200,  30,  25, 0.0f, 0.08f },
    [SSRMat_Green]        = {  30, 180,  50, 0.0f, 0.08f },
    [SSRMat_Blue]         = {  25,  60, 210, 0.0f, 0.08f },
    [SSRMat_White]        = { 235, 235, 235, 0.0f, 0.08f },
    [SSRMat_PillarRed]    = { 230,  40,  30, 0.0f, 0.70f },
    [SSRMat_PillarGreen]  = {  40, 220,  60, 0.0f, 0.70f },
    [SSRMat_PillarBlue]   = {  40,  80, 240, 0.0f, 0.70f },
    [SSRMat_PillarYellow] = { 240, 210,  40, 0.0f, 0.70f },
    [SSRMat_Concrete]     = { 120, 118, 112, 0.0f, 0.90f },
    [SSRMat_Chrome]       = { 220, 225, 230, 0.8f, 0.08f },
};

static struct
{
    SceneBundle* bundles[SSRShape_Count][SSRMat_Count]; // built once, a new scene only republishes them
    u32          slots[SSRShape_Count][SSRMat_Count];   // scene bundle slot per scene, INVALID_BUNDLE until used
    Scene*       scene;
    u32          numEntities;
    u32          numLights;
} gSSRDemo;


static SceneBundle* MaterialBundle(SSRDemoShape shape, SSRDemoMaterial material)
{
    SceneBundle** cached = &gSSRDemo.bundles[shape][material];
    if (*cached) return *cached;
    SceneBundle* bundle = shape == SSRShape_Sphere ? GenerateSphere(1.0f, 32, 32) : GenerateCube(1.0f);
    const SSRMaterialDef* def = &kSSRMaterials[material];
    MaterialDesc desc = MaterialDesc_Default();
    desc.baseColor = PackColorToUint(def->r, def->g, def->b, 255);
    desc.metallic  = def->metallic;
    desc.roughness = def->roughness;
    u32 index = SceneBundle_AddMaterial(bundle, &desc);
    if (index != MATERIAL_INDEX_INVALID) SceneBundle_SetMaterial(bundle, index);
    else AX_WARN("ssr demo: material add failed");
    *cached = bundle;
    return bundle;
}

static u32 BundleSlot(SSRDemoShape shape, SSRDemoMaterial material)
{
    u32* slot = &gSSRDemo.slots[shape][material];
    if (*slot == INVALID_BUNDLE)
        *slot = Scene_AddRuntimeBundle(gSSRDemo.scene, MaterialBundle(shape, material), "SSRDemoPrimitive");
    return *slot;
}

static void Spawn(u32 bundle, float3 position, v128f rotation, float3 scale)
{
    if (bundle == INVALID_BUNDLE) { AX_WARN("ssr demo: invalid bundle"); return; }
    SpawnResult result = Scene_Spawn(gSSRDemo.scene, bundle, F3toV128(position), rotation, F3toV128(scale), EntityFlags_None);
    if (!result.sparse) { AX_WARN("ssr demo: spawn failed"); return; }
    gSSRDemo.numEntities++;
}

// unit cube is 1 m edge, unit sphere 1 m radius
static void Box(SSRDemoMaterial material, float3 center, float3 size)
{
    Spawn(BundleSlot(SSRShape_Cube, material), center, QIdentity(), size);
}

static void Sphere(SSRDemoMaterial material, float3 center, f32 radius)
{
    Spawn(BundleSlot(SSRShape_Sphere, material), center, QIdentity(), (float3){ radius, radius, radius });
}

// checker floor of 10 m tiles centered on center, top face at y = 0
static void CheckerFloor(float3 center, u32 tilesX, u32 tilesZ)
{
    f32 startX = center.x - (f32)tilesX * SSR_DEMO_MAX_SCALE * 0.5f + SSR_DEMO_MAX_SCALE * 0.5f;
    f32 startZ = center.z - (f32)tilesZ * SSR_DEMO_MAX_SCALE * 0.5f + SSR_DEMO_MAX_SCALE * 0.5f;
    for (u32 x = 0; x < tilesX; x++)
        for (u32 z = 0; z < tilesZ; z++)
        {
            SSRDemoMaterial material = ((x + z) & 1u) ? SSRMat_FloorLight : SSRMat_FloorDark;
            Box(material, (float3){ startX + (f32)x * SSR_DEMO_MAX_SCALE, -0.5f, startZ + (f32)z * SSR_DEMO_MAX_SCALE },
                (float3){ SSR_DEMO_MAX_SCALE, 1.0f, SSR_DEMO_MAX_SCALE });
        }
}

static void AddLight(float3 position, f32 radius, f32 intensity, f32 r, f32 g, f32 b)
{
    Scene* scene = gSSRDemo.scene;
    if (scene->numLights >= MAX_SCENE_LIGHTS) { AX_WARN("ssr demo: too many lights"); return; }
    LightGPU* light = &scene->lights[scene->numLights++];
    MemsetZero(light, sizeof(*light));
    light->positionRadius[0] = position.x;
    light->positionRadius[1] = position.y;
    light->positionRadius[2] = position.z;
    light->positionRadius[3] = radius;
    f32 color[3] = { r, g, b };
    f32 directionCone[4] = { 0.0f, -1.0f, 0.0f, 0.0f };
    LightGPU_SetDirectionCone(light, directionCone);
    LightGPU_SetColor3(light, color);
    LightGPU_SetIntensity(light, intensity);
    light->type = LightType_Point;
    light->shadowIndex = LIGHT_SHADOW_INDEX_INVALID;
    gSSRDemo.numLights++;
}

// optional asset, the scene still builds without it
static void SpawnAsset(const char* path, float3 position, float3 scale)
{
    u32 bundle = Scene_AddBundleFromPath(gSSRDemo.scene, path);
    if (bundle == INVALID_BUNDLE) { AX_WARN("ssr demo: %s missing", path); return; }
    Spawn(bundle, position, QIdentity(), scale);
}

static bool Begin(void)
{
    gSSRDemo.scene = EditorNewScene();
    if (!gSSRDemo.scene) { AX_WARN("ssr demo: no scene"); return false; }
    for (u32 shape = 0; shape < SSRShape_Count; shape++)
        for (u32 material = 0; material < SSRMat_Count; material++)
            gSSRDemo.slots[shape][material] = INVALID_BUNDLE;
    gSSRDemo.numEntities = 0u;
    gSSRDemo.numLights = 0u;
    g_RenderSettings.enableSSR = true;
    return true;
}

static void Finish(const char* name, float3 camera, f32 yaw, f32 pitch)
{
    g_Camera.position = camera;
    g_Camera.yaw      = yaw;
    g_Camera.pitch    = pitch;
    Camera_CalculateLook(&g_Camera);
    AX_LOG("ssr demo %s: %u entities, %u lights", name, gSSRDemo.numEntities, gSSRDemo.numLights);
}

//------------------------------------------------------------------------
// Scenes, camera starts at +z looking at -z

static void BuildGallery(void)
{
    if (!Begin()) return;
    CheckerFloor((float3){ 0.0f, 0.0f, -10.0f }, 4u, 4u); // 40 x 40 m, open toward -z so the floor shows the sky

    // roughness ramp: the reflection should sharpen left to right and be gone on the last two
    for (u32 i = 0; i < 7u; i++)
        Sphere((SSRDemoMaterial)(SSRMat_Gold6 - i), (float3){ -6.0f + (f32)i * 2.0f, 0.7f, -2.0f }, 0.7f);

    // glossy dielectrics: weak reflection head on, strong at grazing angles (fresnel)
    static const SSRDemoMaterial dielectrics[4] = { SSRMat_Red, SSRMat_Green, SSRMat_Blue, SSRMat_White };
    for (u32 i = 0; i < 4u; i++)
        Sphere(dielectrics[i], (float3){ -4.5f + (f32)i * 3.0f, 1.0f, -6.0f }, 1.0f);

    // tall rough pillars: strong colored streaks in the glossy floor
    static const SSRDemoMaterial pillars[4] = { SSRMat_PillarRed, SSRMat_PillarGreen, SSRMat_PillarBlue, SSRMat_PillarYellow };
    for (u32 i = 0; i < 4u; i++)
        Box(pillars[i], (float3){ -7.5f + (f32)i * 5.0f, 3.0f, -12.0f }, (float3){ 1.0f, 6.0f, 1.0f });

    // thin poles: thickness test, reflections should not smear behind them
    for (u32 i = 0; i < 6u; i++)
        Box(SSRMat_Chrome, (float3){ 6.0f + (f32)(i & 1u) * 0.6f, 1.5f, -1.0f - (f32)i * 1.2f }, (float3){ 0.08f, 3.0f, 0.08f });

    // mirror wall on the left, a vertical reflector next to the floor
    Box(SSRMat_Mirror,   (float3){ -11.0f, 2.5f, -6.0f }, (float3){ 0.2f, 5.0f, 10.0f });
    Box(SSRMat_Concrete, (float3){ -11.3f, 2.5f, -6.0f }, (float3){ 0.4f, 5.4f, 10.4f });

    // helmet: normal mapped pbr asset next to the ramp
    Box(SSRMat_Concrete, (float3){ 3.0f, 0.5f, 2.0f }, (float3){ 1.2f, 1.0f, 1.2f });
    SpawnAsset(SSR_DEMO_HELMET, (float3){ 3.0f, 1.6f, 2.0f }, (float3){ 0.6f, 0.6f, 0.6f });

    // chess set scaled 5x (3.5 m board): glossy board under glossy pieces, small scale contact reflections
    SpawnAsset(SSR_DEMO_CHESS, (float3){ -5.5f, 0.0f, 3.0f }, (float3){ 5.0f, 5.0f, 5.0f });
    // metal x roughness sphere grid scaled to 3.8 m, standing on the floor to the right: compare the floor's
    // reflection of each sphere with the roughness the sphere itself shows
    SpawnAsset(SSR_DEMO_SPHERES, (float3){ 13.0f, 2.1f, -6.0f }, (float3){ 0.4f, 0.4f, 0.4f });

    // colored lights above the pillars, their lit spots show up mirrored in the floor
    AddLight((float3){ -7.5f, 1.5f, -10.5f }, 8.0f, 25.0f, 1.0f, 0.2f, 0.1f);
    AddLight((float3){ -2.5f, 1.5f, -10.5f }, 8.0f, 25.0f, 0.2f, 1.0f, 0.3f);
    AddLight((float3){  2.5f, 1.5f, -10.5f }, 8.0f, 25.0f, 0.2f, 0.4f, 1.0f);
    AddLight((float3){  7.5f, 1.5f, -10.5f }, 8.0f, 25.0f, 1.0f, 0.9f, 0.2f);

    Finish("gallery", (float3){ 0.0f, 2.0f, 10.0f }, -90.0f, -8.0f);
}

static void BuildCorridor(void)
{
    if (!Begin()) return;
    const f32 length = 60.0f;
    const f32 width  = 6.0f;
    const f32 height = 5.0f;
    CheckerFloor((float3){ 0.0f, 0.0f, -length * 0.5f + 5.0f }, 1u, 6u);

    // walls and ceiling in 10 m pieces, rough so only the floor mirrors
    for (u32 i = 0; i < 6u; i++)
    {
        f32 z = -(f32)i * 10.0f; // same 10 m pieces as the floor tiles
        Box(SSRMat_Concrete, (float3){ -width * 0.5f - 0.25f, height * 0.5f, z }, (float3){ 0.5f, height, 10.0f });
        Box(SSRMat_Concrete, (float3){  width * 0.5f + 0.25f, height * 0.5f, z }, (float3){ 0.5f, height, 10.0f });
        Box(SSRMat_Concrete, (float3){ 0.0f, height + 0.25f, z }, (float3){ width + 1.0f, 0.5f, 10.0f });
    }

    // pillars along both walls with colored light strips between them
    static const SSRDemoMaterial strips[4] = { SSRMat_PillarRed, SSRMat_PillarBlue, SSRMat_PillarGreen, SSRMat_PillarYellow };
    static const f32 stripLight[4][3] = { { 1.0f, 0.2f, 0.1f }, { 0.2f, 0.4f, 1.0f }, { 0.2f, 1.0f, 0.3f }, { 1.0f, 0.9f, 0.2f } };
    for (u32 i = 0; i < 12u; i++)
    {
        f32 z = -(f32)i * 5.0f;
        Box(SSRMat_Chrome, (float3){ -width * 0.5f + 0.3f, height * 0.5f, z }, (float3){ 0.6f, height, 0.6f });
        Box(SSRMat_Chrome, (float3){  width * 0.5f - 0.3f, height * 0.5f, z }, (float3){ 0.6f, height, 0.6f });
        u32 c = i & 3u;
        f32 side = (i & 1u) ? 1.0f : -1.0f;
        Box(strips[c], (float3){ side * (width * 0.5f - 0.05f), 2.0f, z - 2.5f }, (float3){ 0.1f, 3.0f, 0.3f });
        AddLight((float3){ side * (width * 0.5f - 0.8f), 2.0f, z - 2.5f }, 6.0f, 18.0f, stripLight[c][0], stripLight[c][1], stripLight[c][2]);
    }

    // objects down the middle: their reflections stretch toward the vanishing point
    Sphere(SSRMat_Gold0, (float3){ 0.0f, 0.8f, -12.0f }, 0.8f);
    Sphere(SSRMat_White, (float3){ -1.2f, 0.5f, -22.0f }, 0.5f);
    Sphere(SSRMat_Red,   (float3){ 1.2f, 0.5f, -30.0f }, 0.5f);
    Box(SSRMat_Mirror,   (float3){ 0.0f, 2.0f, -length + 5.5f }, (float3){ width, 4.0f, 0.2f }); // mirror at the end

    Finish("corridor", (float3){ 0.0f, 1.7f, 4.0f }, -90.0f, -4.0f);
}

void SSRDemoUI(void)
{
    UIText("Replaces the active scene with a generated reflection test, not saved.");
    Clay_Dimensions size = { 200.0f, 26.0f };
    CLAY(CLAY_ID("SSRDemoRow0"), {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30.0f) }, .childGap = 8, .layoutDirection = CLAY_LEFT_TO_RIGHT }
    }) {
        if (UIButton("SSR gallery", size, false)) BuildGallery();
        if (UIButton("SSR corridor", size, false)) BuildCorridor();
    }
}
