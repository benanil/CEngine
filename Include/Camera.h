#ifndef CAMERA_DEFINED
#define CAMERA_DEFINED

#include "../Math/Matrix.h"
#include "Platform.h"
#include <SDL3/SDL_keycode.h>
#include <SDL3/SDL_mouse.h>


#if defined(__cplusplus)
extern "C" {
#endif

#define TPS_MAX_UP_PITCH        60.0f // degrees the third person camera may swing below the horizon, looking up
#define TPS_UP_DISTANCE_CUT     0.7f  // fraction of orbit distance removed at max up pitch

enum CameraMode_
{
    CameraMode_Fly, // flying camera
    CameraMode_FPS,
    CameraMode_TPS
};
typedef s8 CameraMode;

typedef struct Camera_
{
    mat4x4 projection;
    mat4x4 view;
    
    f32 verticalFOV;
    f32 nearClip;
    f32 farClip;

    int2 viewportSize, monitorSize;
       
    float3 position;
    float2 mouseOld;
    float3 targetPos;
    float3 front, right, up;
    float3 target; // for TPS camera 
    float2 mouseDiff;
    float distance; // for TPS camera
    float maxDistance; // for TPS camera, something is behind it: not further than this. 0: free
    float yawCenter, yawRange; // the look stays within yawRange degrees of yawCenter, range 0: free
    float minPitch;    // degrees, the look goes no further down. 0: the usual limit
    f32 pitch, yaw, sensitivity;
    f32 speed;
    CameraMode mode;
    
    u8 wasPressing;
    u8 lookLocked; // a gameplay screen is open: mouse, stick and wheel leave the fps / tps camera alone

    FrustumPlanes frustumPlanes;

    mat4x4 inverseProjection;
    mat4x4 inverseView;
    f32 roll; // degrees the picture is tilted about the view direction, the photo mode of the game sets it. last: older code does not know it
    f32 projectedFOV; // the verticalFOV the projection was made with, CameraUpdate makes it again when verticalFOV is another
} Camera;

AX_ENGINE_DATA Camera          g_Camera;

static inline f32 Camera_SanitizeF32(f32 value, f32 fallback)
{
    return IsFiniteF32(value) ? value : fallback;
}

static inline void Camera_SanitizeConfig(Camera* camera)
{
    camera->verticalFOV = MCLAMP(Camera_SanitizeF32(camera->verticalFOV, 65.0f), 1.0f, 179.0f);
    camera->nearClip    = MMAX(Camera_SanitizeF32(camera->nearClip, 1.0f), 0.001f);
    camera->farClip     = Camera_SanitizeF32(camera->farClip, 30000.0f);
    if (camera->farClip <= camera->nearClip + 0.001f) camera->farClip = camera->nearClip + 1.0f;
    camera->speed      = MMAX(Camera_SanitizeF32(camera->speed, 1.0f), 0.0f);
    camera->sensitivity = MMAX(Camera_SanitizeF32(camera->sensitivity, 15.0f), 0.0f);
}

static inline void Camera_RecalculateProjection(Camera* camera, s32 width, s32 height)
{
    if (!camera) return;
    Camera_SanitizeConfig(camera);
    width = MMAX(width, 1);
    height = MMAX(height, 1);
    camera->viewportSize.x = width; camera->viewportSize.y = height;
    camera->projectedFOV = camera->verticalFOV;
    camera->projection = PerspectiveFovRH_ReverseZ(camera->verticalFOV * MATH_DegToRad, (f32)width, (f32)height, camera->nearClip, camera->farClip);
    camera->inverseProjection = M44Inverse(camera->projection);
}

static inline void Camera_RecalculateView(Camera* camera)
{
    if (!camera) return;
    camera->view = M44LookAtRH(camera->position, camera->front, camera->up);
    camera->inverseView = M44Inverse(camera->view);
}

static inline void Camera_CalculateLook(Camera* camera) // from yaw pitch
{
    if (!camera) return;
    camera->pitch = MCLAMP(Camera_SanitizeF32(camera->pitch, 0.0f), -89.0f, 89.0f);
    camera->yaw = Camera_SanitizeF32(camera->yaw, 0.0f);
    camera->yaw = FModf(camera->yaw + 180.0f, 360.0f) - 180.0f;

    camera->front.x = Cos(camera->yaw * MATH_DegToRad) * Cos(camera->pitch * MATH_DegToRad);
    camera->front.y = Sin(camera->pitch * MATH_DegToRad);
    camera->front.z = Sin(camera->yaw * MATH_DegToRad) * Cos(camera->pitch * MATH_DegToRad);
    camera->front   = F3NormSafe(camera->front);
    // also re-calculate the Right and Up vector
    // normalize the vectors, because their length gets closer to 0 the more you look up or down which results in slower movement.
    float3 worldUp = { 0.0f, 1.0f, 0.0f };
    camera->right = F3NormSafe(F3Cross(camera->front, worldUp));
    camera->up = F3NormSafe(F3Cross(camera->right, camera->front));
    if (camera->roll != 0.0f)
    {
        f32 c = Cos(camera->roll * MATH_DegToRad), s = Sin(camera->roll * MATH_DegToRad);
        float3 right = F3Add(F3MulF(camera->right, c), F3MulF(camera->up, s));
        camera->up = F3Sub(F3MulF(camera->up, c), F3MulF(camera->right, s));
        camera->right = right;
    }
}

static inline RayV ScreenPointToRay(Camera* camera, float2 pos)
{
    RayV ray;
    if (!camera || camera->viewportSize.x <= 0 || camera->viewportSize.y <= 0)
    {
        ray.origin = VecZero();
        ray.dir = VecSetR(0.0f, 0.0f, 1.0f, 0.0f);
        return ray;
    }

    float2 coord = (float2){ pos.x / (f32)camera->viewportSize.x, pos.y / (f32)camera->viewportSize.y };
    coord.y = 1.0f - coord.y;    // Flip Y to match the NDC coordinate system
    coord = F2SubF(F2MulF(coord, 2.0f), 1.0f); // Map to range [-1, 1]

    v128f clipSpacePos = VecSetR(coord.x, coord.y, 1.0f, 1.0f);
    v128f viewSpacePos = Vec4Transform(clipSpacePos, camera->inverseProjection.r);
    f32 w = VecGetW(viewSpacePos);
    if (w > -MATH_Epsilon && w < MATH_Epsilon)
    {
        ray.origin = VecLoad(&camera->position.x);
        ray.dir = VecLoad(&camera->front.x);
        return ray;
    }
    viewSpacePos = VecDiv(viewSpacePos, VecSet1(w));
         
    v128f worldSpacePos = Vec4Transform(viewSpacePos, camera->inverseView.r);
    v128f toWorld = VecSub(worldSpacePos, VecLoad(&camera->position.x));
    v128f rayDir = Vec3DotfV(toWorld, toWorld) > MATH_Epsilon ? Vec3NormV(toWorld) : VecLoad(&camera->front.x);
         
    ray.origin = VecLoad(&camera->position.x); 
    ray.dir = rayDir;
    return ray;
}

static inline void CameraInit(Camera* camera, int width, int height)
{
    if (!camera) return;
    MemsetZero(camera, sizeof(Camera));
    camera->pitch       = 0.0f;
    camera->yaw         = 0.0f;
    camera->sensitivity = 15.0f;
    camera->verticalFOV = 90.0f;
    camera->nearClip    = .25f;
    camera->farClip     = 2500.0f; // minimum = (sum(cascadeSizes))
    camera->speed       = 3.0f;
    camera->position.x -= 6;
    camera->distance    = 5.0f;
    wGetMonitorSize(&camera->monitorSize.x, &camera->monitorSize.y);

    Camera_CalculateLook(camera);
    Camera_RecalculateView(camera);
    Camera_RecalculateProjection(camera, width, height);
}

static inline float2 InfiniteMouse(float2 point)
{
    int2 monitorSize;
    wGetMonitorSize(&monitorSize.x, &monitorSize.y);
    if (monitorSize.x <= 32 || monitorSize.y <= 32) return point;
    
    if (point.x > monitorSize.x - 2) { point.x = 3.0f;                    SDL_WarpMouseGlobal((int)point.x, (int)point.y); }
    if (point.y > monitorSize.y - 2) { point.y = 3.0f;                    SDL_WarpMouseGlobal((int)point.x, (int)point.y); }
    if (point.x < 2)                 { point.x = (f32)(monitorSize.x - 3); SDL_WarpMouseGlobal((int)point.x, (int)point.y); }
    if (point.y < 2)                 { point.y = (f32)(monitorSize.y - 3); SDL_WarpMouseGlobal((int)point.x, (int)point.y); }
    return point;
}

static inline void CameraHandleYawPitch(Camera* camera)
{
    if (camera->lookLocked && camera->mode != CameraMode_Fly) return;
    if (F2LenSq(camera->mouseDiff) < 130.0f * 130.0f)
    {
        camera->pitch -= camera->mouseDiff.y * 0.01f * camera->sensitivity;
        camera->yaw   += camera->mouseDiff.x * 0.01f * camera->sensitivity;
        camera->yaw   = FModf(camera->yaw + 180.0f, 360.0f) - 180.0f;
        camera->pitch = MCLAMP(camera->pitch, -85.0f, 85.0f);
    }
    if (camera->yawRange > 0.0f)
    {
        float off = FModf(camera->yaw - camera->yawCenter + 540.0f, 360.0f) - 180.0f;
        camera->yaw = FModf(camera->yawCenter + MCLAMP(off, -camera->yawRange, camera->yawRange) + 540.0f, 360.0f) - 180.0f;
    }
    if (camera->minPitch < 0.0f) camera->pitch = MMAX(camera->pitch, camera->minPitch);
}

static inline void CameraUpdateFly(Camera* camera, f32 dt, float2 mousePos)
{
    if (!camera) return;
    
    bool touch = TouchControlsActive(); // the move stick or look drag flies the camera without a right button
    bool pressing = GetMouseDown(MouseButton_Right) || touch;
    f32 speed = dt * (1.0f + GetKeyDown(SDLK_LSHIFT) * 16.0f) * camera->speed;

    if (!pressing)
    {
        wSetCursor(wCursor_Default);
        GetMousePos(&camera->mouseOld.x, &camera->mouseOld.y);
        camera->wasPressing = false;
        return;
    }
  
    wSetCursor(wCursor_Move);
         
    if (touch) camera->mouseDiff = GetLookAxis(); // look drag, there is no cursor position to diff
    CameraHandleYawPitch(camera);

    camera->wasPressing = true;
    float2 moveAxis = GetMovementAxis();
    camera->position = F3Add(camera->position, F3MulF(camera->right, moveAxis.x * speed));
    camera->position = F3Add(camera->position, F3MulF(camera->front, moveAxis.y * speed));
    
    if (GetKeyDown(SDLK_E)) camera->position = F3Add(camera->position, F3MulF(camera->up, speed));
    if (GetKeyDown(SDLK_Q)) camera->position = F3Sub(camera->position, F3MulF(camera->up, speed));

    if (GetKeyReleased(SDLK_R))
    {
        AX_LOG("cam pos: %f, %f, %f", camera->position.x, camera->position.y, camera->position.z);
    }
    camera->mouseOld = touch ? mousePos : InfiniteMouse(mousePos);
}

static inline int2 MoveMouseToCenter(int2 monitorSize)
{
    int2 pos = I2Div(monitorSize, (int2) { 2, 2 });
    SDL_WarpMouseGlobal(pos.x, pos.y);
    return pos;
}

static inline void CameraUpdateFPS(Camera* camera, f32 dt, float2 mousePos)
{
    camera->mouseDiff = GetLookAxis();
    CameraHandleYawPitch(camera);
    camera->mouseOld = mousePos;
}

static inline void CameraUpdateTPS(Camera* camera, f32 dt, float2 mousePos)
{
    camera->mouseDiff = GetLookAxis();
    CameraHandleYawPitch(camera);
    if (!camera->lookLocked) camera->distance = Clampf32(camera->distance - GetMouseWheelDelta(), 1.5f, 50.0f);
    camera->pitch = MCLAMP(camera->pitch, -89.0f, TPS_MAX_UP_PITCH);
    // the orbit position has to use this frame's front: with last frame's one a fast turn leaves the target off center
    Camera_CalculateLook(camera);

    // below the horizon the camera swings under the target and slides in toward the feet
    f32 pitchUp = MMAX(camera->pitch, 0.0f) / TPS_MAX_UP_PITCH;
    f32 distance = camera->distance * (1.0f - TPS_UP_DISTANCE_CUT * pitchUp);
    if (camera->maxDistance > 0.0f) distance = MMIN(distance, camera->maxDistance);
    camera->position = F3Sub(camera->target, F3MulF(camera->front, distance));
    camera->mouseOld = mousePos; // Tof2(MoveMouseToCenter(camera->monitorSize));
}

static inline void CameraSwitchMode(Camera* camera, CameraMode mode)
{
    camera->mode = mode;
}

static inline void CameraUpdate(Camera* camera, f32 dt)
{
    Camera_SanitizeConfig(camera);
    dt = MMAX(Camera_SanitizeF32(dt, 0.0f), 0.0f);

    float2 mousePos;
    GetMousePos(&mousePos.x, &mousePos.y);
    camera->mouseDiff = F2Sub(mousePos, camera->mouseOld);

    switch (camera->mode)
    {
        case CameraMode_Fly: CameraUpdateFly(camera, dt, mousePos); break;
        case CameraMode_FPS: CameraUpdateFPS(camera, dt, mousePos);  break;
        case CameraMode_TPS: CameraUpdateTPS(camera, dt, mousePos);  break;
    }

    Camera_CalculateLook(camera);    
    Camera_RecalculateView(camera);
    // the projection was only made when the window changed: a new field of view (settings, photo mode) did nothing
    if (camera->viewportSize.x > 0 && camera->verticalFOV != camera->projectedFOV)
        Camera_RecalculateProjection(camera, camera->viewportSize.x, camera->viewportSize.y);
    // frustumPlanes updated unconditionally in Rendering.c (Render()) using the RevZ variant
}

#if defined(__cplusplus)
}
#endif

#endif
