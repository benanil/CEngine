#ifndef TOUCH_CONTROLS_H
#define TOUCH_CONTROLS_H

// On screen touch controls, shared by the android and web builds: Platform.c turns fingers into the virtual
// gamepad the gameplay already reads (buttons, run trigger, move stick, look drag), TouchControls.c draws them.
// left half of the screen is a floating move stick, the right half drags the camera, the circles are buttons.

#include "Common.h"
#include "Math/Vector.h"
#include <SDL3/SDL_gamepad.h>

#if defined(__ANDROID__) || defined(IS_WEB)
#define TOUCH_CONTROLS 1
#endif

typedef enum TouchButton_
{
    TouchButton_Jump,
    TouchButton_Swing,
    TouchButton_Run,
    TouchButton_Fire,
    TouchButton_Prev,
    TouchButton_Next,
    TouchButton_Camera,
    TouchButton_Play,
    TouchButton_Bag,
    TouchButton_Crouch,
    TouchButton_Lock,
    TouchButton_Block,
    TouchButton_Roll,
    TouchButton_Count
} TouchButton;

#define TOUCH_NO_GAMEPAD_BUTTON 0xFFu

// player settings: the cluster and the stick scale with the first, the second fades everything
AX_ENGINE_DATA f32 g_TouchControlsScale;   // 1 by default
AX_ENGINE_DATA f32 g_TouchControlsOpacity; // 1 by default

typedef struct TouchButtonLayout_
{
    float2 center;    // window coordinates
    f32 radius;       // circle radius, capsule half height
    f32 halfWidth;    // capsule half width, equal to radius for circles
    const char* label;
    u32 gamepadButton; // SDL_GamepadButton, TOUCH_NO_GAMEPAD_BUTTON for the run trigger
    bool gameplayOnly; // hidden while the editor fly camera is active
} TouchButtonLayout;

typedef struct TouchControlsState_
{
    bool enabled;     // a finger touched the screen (always on android), a real mouse turns it off on the web
    bool playing;     // gameplay buttons visible
    bool modal;       // a gameplay screen covers everything: no buttons or stick, fingers are ui taps
    bool moveActive;
    float2 moveOrigin, movePos; // window coordinates
    f32 moveRadius;
    u32 buttonsDown;  // 1 << TouchButton
} TouchControlsState;

// bottom right cluster sized by the short screen side, so it is the same physical size on phones and tablets
static inline void TouchControlsLayout(TouchButtonLayout out[TouchButton_Count], f32 w, f32 h)
{
    f32 s  = (w < h ? w : h) * g_TouchControlsScale;
    f32 r  = 0.085f * s;
    f32 sr = 0.7f * r;
    f32 bx = w - 0.05f * s, by = h - 0.05f * s;
    f32 top = 0.17f * h; // below the editor tab bar
    out[TouchButton_Jump]   = (TouchButtonLayout){ { bx - 3.7f * r, by - 1.1f * r }, r,  r,  "Jump",  SDL_GAMEPAD_BUTTON_SOUTH,          true };
    out[TouchButton_Swing]  = (TouchButtonLayout){ { bx - 1.1f * r, by - 3.6f * r }, r,  r,  "Swing", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true };
    out[TouchButton_Run]    = (TouchButtonLayout){ { bx - 1.1f * r, by - 1.1f * r }, r,  r,  "Run",   TOUCH_NO_GAMEPAD_BUTTON,           true };
    out[TouchButton_Fire]   = (TouchButtonLayout){ { bx - 3.5f * r, by - 3.6f * r }, sr, sr, "Fire",  SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,  true };
    out[TouchButton_Prev]   = (TouchButtonLayout){ { bx - 6.0f * r, by - 1.1f * r }, sr, sr, "<",     SDL_GAMEPAD_BUTTON_DPAD_LEFT,      true };
    out[TouchButton_Next]   = (TouchButtonLayout){ { bx - 6.0f * r, by - 2.9f * r }, sr, sr, ">",     SDL_GAMEPAD_BUTTON_DPAD_RIGHT,     true };
    out[TouchButton_Camera] = (TouchButtonLayout){ { bx - 1.8f * r, top },  0.5f * r, 1.8f * r, "Camera", SDL_GAMEPAD_BUTTON_GUIDE,     true };
    out[TouchButton_Play]   = (TouchButtonLayout){ { 0.5f * w, top },       0.5f * r, 2.0f * r, "Play / Stop", SDL_GAMEPAD_BUTTON_START, false };
    out[TouchButton_Bag]    = (TouchButtonLayout){ { bx - 6.0f * r, by - 4.6f * r }, sr, sr, "Bag",  SDL_GAMEPAD_BUTTON_NORTH,          true };
    out[TouchButton_Crouch] = (TouchButtonLayout){ { bx - 3.5f * r, by - 5.3f * r }, sr, sr, "Crouch", SDL_GAMEPAD_BUTTON_RIGHT_STICK,  true };
    out[TouchButton_Lock]   = (TouchButtonLayout){ { bx - 1.1f * r, by - 5.7f * r }, sr, sr, "Lock",  SDL_GAMEPAD_BUTTON_LEFT_STICK,     true };
    out[TouchButton_Block]  = (TouchButtonLayout){ { bx - 3.5f * r, by - 7.0f * r }, sr, sr, "Block", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,  true };
    out[TouchButton_Roll]   = (TouchButtonLayout){ { bx - 6.0f * r, by - 6.3f * r }, sr, sr, "Roll",  SDL_GAMEPAD_BUTTON_EAST,           true };
}

static inline f32 TouchControlsMoveRadius(f32 w, f32 h) { return 0.12f * (w < h ? w : h) * g_TouchControlsScale; }

const TouchControlsState* TouchControlsGetState(void); // Platform.c
void TouchControlsSetPlaying(bool playing);           // Platform.c, gameplay calls it every frame
void TouchControlsSetModal(bool modal);               // Platform.c, the gameplay ui while a screen is open
void TouchControlsDraw(void);                         // TouchControls.c, inside the ui frame

#endif
