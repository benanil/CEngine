#include "Include/Scene.h"
#include "Include/Graphics.h"
#include "Include/Rendering.h"
#include "Include/Camera.h"
#include "Include/UIWindow.h"
#include "Include/Platform.h"
#include "Math/Color.h"
#include "EditorInternal.h"

// lights and reflection probes are bare scene owned positions picked by their icons. a light drags
// freely on the camera facing plane through it while the button is held; a probe goes to the
// transform gizmo (EditorGizmoSetPointTarget), which moves it and scales its box
#define SCENE_ICON_RADIUS 9.0f // ui units

extern Camera g_Camera;

s32  sceneSelectedLight  = -1;
static s32  sceneSelectedProbe  = -1;
static bool sceneLightsOpen     = true;
static bool sceneProbesOpen     = true;
static bool sceneLightDragging;
static f32  sceneLightDragDepth; // distance along the camera forward of the dragged light's plane

static void SceneSelectLight(s32 index)
{
    sceneSelectedLight = index;
    sceneSelectedProbe = -1;
    EditorGizmoClear(); // lights move by dragging their icon, no gizmo
}

static void SceneSelectProbe(s32 index)
{
    sceneSelectedProbe = index;
    sceneSelectedLight = -1;
    if (index >= 0) EditorGizmoSetPointTarget(EditorPoint_Probe, (u32)index);
}

bool EditorPointTargetResolve(u32 kind, u32 index, f32** position, f32** halfExtents)
{
    Scene* scene = GetActiveScene();
    if (!scene) return false;
    if (kind == EditorPoint_Light && index < scene->numLights)
    {
        *position = scene->lights[index].positionRadius;
        *halfExtents = NULL;
        return true;
    }
    if (kind == EditorPoint_Probe && index < scene->numProbes)
    {
        *position = scene->probes[index].positionBlend;
        *halfExtents = scene->probes[index].halfExtentsIntensity;
        return true;
    }
    return false;
}

static void SceneAddLight(Scene* scene, u32 type)
{
    if (scene->numLights >= MAX_SCENE_LIGHTS)
    {
        AX_WARN("maximum scene lights reached: %d", MAX_SCENE_LIGHTS);
        return;
    }
    LightGPU* light = &scene->lights[scene->numLights];
    MemsetZero(light, sizeof(*light));
    light->positionRadius[1] = 4.0f;
    light->positionRadius[3] = 12.0f;
    f32 directionCone[4] = { 0.0f, -1.0f, 0.0f, type == LightType_Spot ? 0.72f : 0.0f };
    f32 color[3] = { 1.0f, 1.0f, 1.0f };
    LightGPU_SetDirectionCone(light, directionCone);
    LightGPU_SetColor3(light, color);
    LightGPU_SetIntensity(light, 25.0f);
    light->type = type;
    light->flags = LIGHT_FLAG_SHADOWED;
    light->shadowIndex = LIGHT_SHADOW_INDEX_INVALID;
    SceneSelectLight((s32)scene->numLights++);
}

// a new probe goes a few meters in front of the camera, sized like a small room
static void SceneAddProbe(Scene* scene)
{
    if (scene->numProbes >= MAX_REFLECTION_PROBES)
    {
        AX_WARN("maximum reflection probes reached: %u", MAX_REFLECTION_PROBES);
        return;
    }
    ReflectionProbeGPU* probe = &scene->probes[scene->numProbes];
    probe->positionBlend[0] = g_Camera.position.x + g_Camera.front.x * 5.0f;
    probe->positionBlend[1] = g_Camera.position.y + g_Camera.front.y * 5.0f;
    probe->positionBlend[2] = g_Camera.position.z + g_Camera.front.z * 5.0f;
    probe->positionBlend[3] = 1.0f;
    probe->halfExtentsIntensity[0] = 5.0f;
    probe->halfExtentsIntensity[1] = 3.0f;
    probe->halfExtentsIntensity[2] = 5.0f;
    probe->halfExtentsIntensity[3] = 1.0f;
    SceneSelectProbe((s32)scene->numProbes++);
}

static u32 SceneLightIconColor(const LightGPU* light)
{
    f32 color[3];
    LightGPU_GetColor3(light, color);
    return 0xCC000000u | PackColor3PtrToUint(color);
}

static bool SceneIconProject(Camera* camera, const f32* position, float2* outUI)
{
    return EditorSceneProject(camera, VecSetR(position[0], position[1], position[2], 1.0f), outUI, NULL);
}

// a click on a light or probe icon selects it and hands it to the gizmo. out: true when the click was used
bool EditorLightGizmoUpdate(Camera* camera)
{
    Scene* scene = GetActiveScene();
    if (!scene || (scene->numLights == 0u && scene->numProbes == 0u))
    {
        sceneLightDragging = false;
        return false;
    }
    if (sceneLightDragging)
    {
        if (!GetMouseDown(MouseButton_Left) || sceneSelectedLight < 0 || sceneSelectedLight >= (s32)scene->numLights)
        {
            sceneLightDragging = false;
            return true;
        }
        // the plane through the light facing the camera, the light stays at its depth
        RayV ray = ScreenPointToRay(camera, EditorSceneMouse());
        v128f normal = Vec3NormV(VecLoad(&camera->front.x));
        v128f planePoint = VecAdd(VecLoad(&camera->position.x), VecMulf(normal, sceneLightDragDepth));
        v128f hit;
        if (RayPlaneHit(ray.origin, ray.dir, planePoint, normal, &hit))
        {
            f32* position = scene->lights[sceneSelectedLight].positionRadius;
            position[0] = VecGetX(hit);
            position[1] = VecGetY(hit);
            position[2] = VecGetZ(hit);
        }
        return true;
    }
    if (!GetMousePressed(MouseButton_Left) || !EditorSceneInteractAllowed()) return false;

    float2 mouse = EditorUIMouse();
    f32 best = SCENE_ICON_RADIUS * SCENE_ICON_RADIUS;
    s32 bestLight = -1, bestProbe = -1;
    // hidden icons can't be clicked, the Scene panel lists still select
    u32 numLights = g_EditorSettings.ShowLightIcons ? scene->numLights : 0u;
    u32 numProbes = g_EditorSettings.ShowProbeIcons ? scene->numProbes : 0u;
    for (u32 i = 0u; i < numLights; i++)
    {
        float2 icon;
        if (!SceneIconProject(camera, scene->lights[i].positionRadius, &icon)) continue;
        f32 dx = mouse.x - icon.x, dy = mouse.y - icon.y;
        if (dx * dx + dy * dy <= best) { best = dx * dx + dy * dy; bestLight = (s32)i; bestProbe = -1; }
    }
    for (u32 i = 0u; i < numProbes; i++)
    {
        float2 icon;
        if (!SceneIconProject(camera, scene->probes[i].positionBlend, &icon)) continue;
        f32 dx = mouse.x - icon.x, dy = mouse.y - icon.y;
        if (dx * dx + dy * dy <= best) { best = dx * dx + dy * dy; bestProbe = (s32)i; bestLight = -1; }
    }
    if (bestLight >= 0)
    {
        SceneSelectLight(bestLight);
        float2 icon;
        const f32* position = scene->lights[bestLight].positionRadius;
        sceneLightDragging = EditorSceneProject(camera, VecSetR(position[0], position[1], position[2], 1.0f), &icon, &sceneLightDragDepth);
    }
    else if (bestProbe >= 0) SceneSelectProbe(bestProbe);
    return bestLight >= 0 || bestProbe >= 0;
}

void DrawSceneLightGizmos(Camera* camera)
{
    Scene* scene = GetActiveScene();
    if (!scene) return;

    // the gizmo owns the selection, a click elsewhere or escape clears it
    u32 kind = EditorPoint_None, index = 0u;
    EditorGizmoPointTarget(&kind, &index);
    bool sceneView = EditorSceneViewActive();
    u32 numLights = g_EditorSettings.ShowLightIcons ? scene->numLights : 0u;
    u32 numProbes = g_EditorSettings.ShowProbeIcons ? scene->numProbes : 0u;
    for (u32 i = 0u; i < numLights; i++)
    {
        float2 icon;
        if (!SceneIconProject(camera, scene->lights[i].positionRadius, &icon)) continue;
        // in scene view mode the icons draw after the window quads, skip the spots
        // where another window covers the view so they don't bleed over it
        if (sceneView && !EditorSceneViewPointVisible(icon)) continue;
        bool selected = (s32)i == sceneSelectedLight;
        UIPushCircle(icon, selected ? SCENE_ICON_RADIUS + 3.0f : SCENE_ICON_RADIUS, selected ? 0xFFFFFFFFu : 0xAA000000u);
        UIPushCircle(icon, SCENE_ICON_RADIUS - 2.0f, SceneLightIconColor(&scene->lights[i]));
    }
    for (u32 i = 0u; i < numProbes; i++)
    {
        float2 icon;
        if (!SceneIconProject(camera, scene->probes[i].positionBlend, &icon)) continue;
        if (sceneView && !EditorSceneViewPointVisible(icon)) continue;
        bool selected = kind == EditorPoint_Probe && index == i;
        f32 outer = selected ? SCENE_ICON_RADIUS + 3.0f : SCENE_ICON_RADIUS;
        f32 inner = SCENE_ICON_RADIUS - 2.0f;
        UIPushRoundedRect((float2){ icon.x - outer, icon.y - outer }, (float2){ outer * 2.0f, outer * 2.0f }, 3.0f, selected ? 0xFFFFFFFFu : 0xAA000000u);
        UIPushRoundedRect((float2){ icon.x - inner, icon.y - inner }, (float2){ inner * 2.0f, inner * 2.0f }, 2.0f, 0xCCE0C060u); // probe: cyan square
    }
}

static void SceneRemoveLight(Scene* scene, u32 lightIdx)
{
    if (lightIdx >= scene->numLights) return;
    EditorGizmoClear(); // indices shift, the gizmo would hold another light
    for (u32 i = lightIdx + 1; i < scene->numLights; i++)
        scene->lights[i - 1] = scene->lights[i];
    scene->numLights--;
    if (sceneSelectedLight >= (s32)scene->numLights) sceneSelectedLight = (s32)scene->numLights - 1;
    if (scene->numLights == 0u)
        RendererSetLights(NULL, 0u); // clear the renderer's copy, submit skips empty scenes
}

static Clay_String SceneLightLabel(const LightGPU* light, u32 lightIdx)
{
    const char* kind = light->type == LightType_Spot ? "Spot " : "Point ";
    u32 len = (u32)StringLength(kind);
    return (Clay_String) { .isStaticallyAllocated = true, .length = (s32)len, .chars = kind };
}

void SceneLightsUI(Scene* scene)
{
    sceneLightsOpen ^= UICollapsingHeader(CLAY_ID("SceneLightsHeader"), CLAY_STRING("Lights"), sceneLightsOpen);
    if (!sceneLightsOpen) return;
    if (UICheckbox("Show light icons", &g_EditorSettings.ShowLightIcons)) EditorSettingsSave();

    CLAY(CLAY_ID("SceneLightButtons"), {
        .layout = {
            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30.0f) },
            .childGap = 8,
            .layoutDirection = CLAY_LEFT_TO_RIGHT
        }
    }) {
        UIPushFloatAdd(UIFloat_TextScale, -0.15f);
        if (UIButton("Add Point", (Clay_Dimensions){ 100.0f, 26.0f }, false))
            SceneAddLight(scene, LightType_Point);
        if (UIButton("Add Spot", (Clay_Dimensions){ 100.0f, 26.0f }, false))
            SceneAddLight(scene, LightType_Spot);
        if (sceneSelectedLight >= 0 && sceneSelectedLight < (s32)scene->numLights &&
            UIButton("Delete", (Clay_Dimensions){ 90.0f, 26.0f }, false))
            SceneRemoveLight(scene, (u32)sceneSelectedLight);
        UIPopFloat(UIFloat_TextScale);
    }

    for (u32 i = 0u; i < scene->numLights; i++)
    {
        Clay_ElementId id = Clay_GetElementIdWithIndex(CLAY_STRING("SceneLightRow"), i);
        u32 flags = UITreeNodeFlags_Leaf;
        if ((s32)i == sceneSelectedLight) flags |= UITreeNodeFlags_Selected;
        bool selected = false;
        UITreeNode(id, SceneLightLabel(&scene->lights[i], i), 1u, flags, false, &selected);
        if (selected) SceneSelectLight((s32)i);
    }

    if (sceneSelectedLight < 0 || sceneSelectedLight >= (s32)scene->numLights) return;
    LightGPU* light = &scene->lights[sceneSelectedLight];

    UIEditFloatN("Position", light->positionRadius, 3u, -10000.0f, 10000.0f, 2);
    UISliderFloatValue("Radius", &light->positionRadius[3], 0.1f, 200.0f, 1);
    if (light->type == LightType_Spot)
    {
        f32 directionCone[4];
        LightGPU_GetDirectionCone(light, directionCone);
        bool directionChanged = UIEditFloatN("Direction", directionCone, 3u, -1.0f, 1.0f, 2);
        directionChanged |= UISliderFloatValue("Cone", &directionCone[3], 0.0f, 0.99f, 2);
        if (directionChanged) LightGPU_SetDirectionCone(light, directionCone);
    }

    f32 color[3];
    LightGPU_GetColor3(light, color);
    if (UIColorEdit3("Color", color))
        LightGPU_SetColor3(light, color);

    f32 intensity = LightGPU_GetIntensity(light);
    if (UISliderFloatValue("Intensity", &intensity, 0.0f, 200.0f, 1))
        LightGPU_SetIntensity(light, intensity);

    bool shadowed = (light->flags & LIGHT_FLAG_SHADOWED) != 0u;
    UICheckbox("Shadowed", &shadowed);
    light->flags = shadowed ? LIGHT_FLAG_SHADOWED : 0u;
}

static void SceneRemoveProbe(Scene* scene, u32 probeIdx)
{
    if (probeIdx >= scene->numProbes) return;
    EditorGizmoClear(); // indices shift, the gizmo would hold another probe
    for (u32 i = probeIdx + 1; i < scene->numProbes; i++)
        scene->probes[i - 1] = scene->probes[i];
    scene->numProbes--;
    sceneSelectedProbe = -1;
}

void SceneProbesUI(Scene* scene)
{
    sceneProbesOpen ^= UICollapsingHeader(CLAY_ID("SceneProbesHeader"), CLAY_STRING("Reflection Probes"), sceneProbesOpen);
    if (!sceneProbesOpen) return;
    if (UICheckbox("Show probe icons", &g_EditorSettings.ShowProbeIcons)) EditorSettingsSave();

    // the gizmo selection may have moved to something else
    u32 kind = EditorPoint_None, index = 0u;
    if (EditorGizmoPointTarget(&kind, &index) && kind == EditorPoint_Probe) sceneSelectedProbe = (s32)index;
    if (sceneSelectedProbe >= (s32)scene->numProbes) sceneSelectedProbe = -1;

    CLAY(CLAY_ID("SceneProbeButtons"), {
        .layout = {
            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30.0f) },
            .childGap = 8,
            .layoutDirection = CLAY_LEFT_TO_RIGHT
        }
    }) {
        UIPushFloatAdd(UIFloat_TextScale, -0.15f);
        if (UIButton("Add Probe", (Clay_Dimensions){ 100.0f, 26.0f }, false))
            SceneAddProbe(scene);
        if (UIButton("Recapture", (Clay_Dimensions){ 100.0f, 26.0f }, false))
            RendererInvalidateReflectionProbes();
        if (sceneSelectedProbe >= 0 && UIButton("Delete", (Clay_Dimensions){ 90.0f, 26.0f }, false))
            SceneRemoveProbe(scene, (u32)sceneSelectedProbe);
        UIPopFloat(UIFloat_TextScale);
    }

    for (u32 i = 0u; i < scene->numProbes; i++)
    {
        Clay_ElementId id = Clay_GetElementIdWithIndex(CLAY_STRING("SceneProbeRow"), i);
        u32 flags = UITreeNodeFlags_Leaf;
        if ((s32)i == sceneSelectedProbe) flags |= UITreeNodeFlags_Selected;
        bool selected = false;
        UITreeNode(id, CLAY_STRING("Probe"), 1u, flags, false, &selected);
        if (selected) SceneSelectProbe((s32)i);
    }

    if (sceneSelectedProbe < 0) return;
    ReflectionProbeGPU* probe = &scene->probes[sceneSelectedProbe];
    UIEditFloatN("Position", probe->positionBlend, 3u, -10000.0f, 10000.0f, 2);
    UIEditFloatN("Half extents", probe->halfExtentsIntensity, 3u, 0.05f, 1000.0f, 2);
    UISliderFloatValue("Blend distance", &probe->positionBlend[3], 0.0f, 10.0f, 2);
    UISliderFloatValue("Intensity", &probe->halfExtentsIntensity[3], 0.0f, 4.0f, 2);
}
