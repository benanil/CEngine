// scene view window. while it is open the 3d scene renders at the window content size,
// picking, gizmos and light icons work in scene view local coordinates
#include "Include/Script.h"
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"
#include "Include/Random.h"
#include "Include/Platform.h"
#include "Include/Camera.h"
#include "Include/Rendering.h"
#include "Include/Algorithm.h"
#include "../EditorInternal.h"

#define SCENE_VIEW_TITLE "Scene View"


typedef struct SceneView_
{
    // content rect from last frame's layout, the renderer sizes the scene to it
    bool        Visible;
    float2      ContentPos;
    float2      ContentSize;
    UIImageData Image;
} SceneView;

static SceneView gSceneView;

bool EditorSceneViewActive(void)
{
    return gSceneView.Visible;
}

float2 EditorSceneViewOrigin(void)
{
    return gSceneView.Visible ? gSceneView.ContentPos : (float2){ 0.0f, 0.0f };
}

// mouse in ui units (window coordinates divided by the dpi scale)
float2 EditorUIMouse(void)
{
    f32 mx, my;
    GetMousePos(&mx, &my);
    if (PlatformCtx.WindowWidth > 0 && PlatformCtx.WindowHeight > 0)
    {
        mx *= UIScreenW() / (f32)PlatformCtx.WindowWidth;
        my *= UIScreenH() / (f32)PlatformCtx.WindowHeight;
    }
    return (float2){ mx, my };
}

// the scene's rect in ui units: the scene view image, or the whole window
static float2 EditorSceneSizeUI(void)
{
    if (gSceneView.Visible) return gSceneView.ContentSize;
    return (float2){ UIScreenW(), UIScreenH() };
}

// through 0..1 over the scene rect, so the dpi scale and the render scale cancel out: the camera
// viewport can be the render resolution while the mouse comes in window points
float2 EditorSceneMouse(void)
{
    float2 mouse = EditorUIMouse(), origin = EditorSceneViewOrigin(), size = EditorSceneSizeUI();
    f32 u = (mouse.x - origin.x) / Maxf32(size.x, 1.0f);
    f32 v = (mouse.y - origin.y) / Maxf32(size.y, 1.0f);
    return (float2){ u * (f32)g_Camera.viewportSize.x, v * (f32)g_Camera.viewportSize.y };
}

bool EditorSceneProject(Camera* camera, v128f world, float2* outUI, f32* outDepth)
{
    if (camera->viewportSize.x <= 0 || camera->viewportSize.y <= 0) return false;
    mat4x4 viewProj = M44Multiply(camera->view, camera->projection);
    v128f clip = Vec4Transform(VecSetW(world, 1.0f), viewProj.r);
    f32 w = VecGetW(clip);
    if (w <= 0.001f) return false;
    f32 u = (VecGetX(clip) / w) * 0.5f + 0.5f;
    f32 v = 0.5f - (VecGetY(clip) / w) * 0.5f;
    if (u < 0.0f || v < 0.0f || u > 1.0f || v > 1.0f) return false;
    float2 origin = EditorSceneViewOrigin(), size = EditorSceneSizeUI();
    *outUI = (float2){ origin.x + u * size.x, origin.y + v * size.y };
    if (outDepth)
        *outDepth = Maxf32(Vec3DotfV(VecSub(world, VecLoad(&camera->position.x)), Vec3NormV(VecLoad(&camera->front.x))), 0.001f);
    return true;
}

bool EditorSceneViewPointVisible(float2 point)
{
    if (!gSceneView.Visible) return true;
    if (point.x < gSceneView.ContentPos.x || point.y < gSceneView.ContentPos.y ||
        point.x > gSceneView.ContentPos.x + gSceneView.ContentSize.x ||
        point.y > gSceneView.ContentPos.y + gSceneView.ContentSize.y) return false;
    Clay_ElementId windowID = { .id = StringToHash(SCENE_VIEW_TITLE, 5381u) };
    return UIWindowPointVisible(windowID, point);
}

bool EditorSceneInteractAllowed(void)
{
    if (Gameplay_Playing()) return false; // the game owns the mouse, no picking, gizmos or terrain brushes
    float2 uiMouse = EditorUIMouse();
    f32 mx = uiMouse.x, my = uiMouse.y;
    // the gameplay hud and screens lie over the scene view
    if (gSceneView.Visible) return EditorSceneViewPointVisible((float2){ mx, my }) && !UIPointInBlockRect((float2){ mx, my });
    if (my < 42.0f) return false; // editor tab bar
    return !UIAnyWindowHovered();
}

void DrawSceneViewWindow(bool* open)
{
    gSceneView.Visible = false;
    Clay_ElementId windowID = { .id = StringToHash(SCENE_VIEW_TITLE, 5381u) };
    if (!UIBeginWindowId(windowID, SCENE_VIEW_TITLE, (float2){ 420.0f, 80.0f }, (float2){ 960.0f, 620.0f }, open, 0u)) return;

    gSceneView.Image = (UIImageData){ .texture = RenderGetFinalTexture() };
    Clay_ElementId imageId = CLAY_ID("SceneViewImage");
    if (gSceneView.Image.texture)
    {
        CLAY(imageId, {
            .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) } },
            .image = { .imageData = &gSceneView.Image }
        }) {}
    }

    // last frame's content rect, next frame's scene renders at this size
    Clay_ElementData imageData = Clay_GetElementData(imageId);
    if (imageData.found && imageData.boundingBox.width >= 1.0f && imageData.boundingBox.height >= 1.0f)
    {
        gSceneView.ContentPos = (float2){ imageData.boundingBox.x, imageData.boundingBox.y };
        gSceneView.ContentSize = (float2){ imageData.boundingBox.width, imageData.boundingBox.height };
        gSceneView.Visible = true;
    }
    UIEndWindow();
}

void EditorSceneViewEndFrame(void)
{
    // the renderer sizes the scene to the view content (0 0 = fullscreen like before)
    if (gSceneView.Visible) SetSceneViewSize((u32)(gSceneView.ContentSize.x * g_UIDpiScale + 0.5f), (u32)(gSceneView.ContentSize.y * g_UIDpiScale + 0.5f));
    else SetSceneViewSize(0u, 0u);

    // appear on top of the scene image, filtered to spots where the view is unobstructed
    if (gSceneView.Visible) DrawSceneLightGizmos(&g_Camera);
}
