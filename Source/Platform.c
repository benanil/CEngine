#ifndef PLATFORM_C
#define PLATFORM_C

#include "Include/DragDrop.h"
#include "Include/Platform.h"
#include "Include/Bitset.h"
#include "Include/Camera.h"
#include "Include/Memory.h"
#include "Include/TouchControls.h"

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_dialog.h>
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_gamepad.h>
#include <stdlib.h> // _Exit

#define STB_SPRINTF_IMPLEMENTATION
#include "Extern/stb/stb_sprintf.h"

#if defined(_WIN32) || defined(_WIN64)
	#define WIN32_LEAN_AND_MEAN
	#include <Windows.h>
	#include "Windows/PlatformWindows.c"
	
	static void PlatformApplyRoundedWindowRegion(void);
	static void PlatformSetHighPriority(void);
	static LONG WINAPI CrashHandler(EXCEPTION_POINTERS* ep);
#endif

PlatformContext PlatformCtx = {0};
SDL_Window* g_SDLWindow = NULL; // initialized: a tentative definition is not exported to Gameplay.dll
static ALIGNAS(SIMD_NUM_BYTES) u64 DownKeys[8];
static ALIGNAS(SIMD_NUM_BYTES) u64 LastKeys[8]; 
static ALIGNAS(SIMD_NUM_BYTES) u64 PressedKeys[8];
static ALIGNAS(SIMD_NUM_BYTES) u64 ReleasedKeys[8];
static u64 GamepadDown, GamepadLast, GamepadPressed, GamepadReleased;

f32 g_TouchControlsScale = 1.0f;
f32 g_TouchControlsOpacity = 1.0f;

#ifdef TOUCH_CONTROLS
bool UIPointOverUI(float2 windowPoint); // UIWindow.c
// fingers become the virtual gamepad (Include/TouchControls.h): buttons first, then ui windows (a finger there
// is the left mouse button), then the left half move stick and the right half look drag
static TouchControlsState g_Touch;
static SDL_FingerID g_TouchMoveId, g_TouchLookId, g_TouchUIId;
static SDL_FingerID g_TouchButtonId[TouchButton_Count];
static bool g_TouchLookActive;
// a tap shorter than a frame is held until one frame saw it down, so presses are not lost
static bool g_TouchUIActive, g_TouchUIFresh, g_TouchUIReleasePending;
static u32 g_TouchButtonFresh, g_TouchButtonReleasePending;
#define TOUCH_LOOK_SENSITIVITY 0.45f

static void TouchReset(void)
{
    g_Touch.moveActive = g_TouchLookActive = false;
    g_Touch.buttonsDown = 0u;
    g_TouchButtonFresh = g_TouchButtonReleasePending = 0u;
    g_TouchUIActive = g_TouchUIFresh = g_TouchUIReleasePending = false;
}

static void TouchReleaseButton(const TouchButtonLayout* layout, u32 index)
{
    g_Touch.buttonsDown &= ~(1u << index);
    if (layout[index].gamepadButton != TOUCH_NO_GAMEPAD_BUTTON) BitsetReset(&GamepadDown, layout[index].gamepadButton);
}

static bool TouchHitButton(const TouchButtonLayout* b, float2 p)
{
    f32 dx = Maxf32(Absf32(p.x - b->center.x) - (b->halfWidth - b->radius), 0.0f);
    f32 dy = p.y - b->center.y;
    f32 r = b->radius * 1.2f; // fingers are blunt, the hit area is a little bigger than the circle
    return dx * dx + dy * dy <= r * r;
}

static void TouchHandle(const SDL_Event* event)
{
    f32 w = (f32)(PlatformCtx.WindowWidth > 0 ? PlatformCtx.WindowWidth : 1);
    f32 h = (f32)(PlatformCtx.WindowHeight > 0 ? PlatformCtx.WindowHeight : 1);
    float2 p = { event->tfinger.x * w, event->tfinger.y * h };
    SDL_FingerID id = event->tfinger.fingerID;
    TouchButtonLayout layout[TouchButton_Count];
    TouchControlsLayout(layout, w, h);
    g_Touch.enabled = true;

    switch (event->type) {
        case SDL_EVENT_FINGER_DOWN: {
            for (u32 i = 0u; i < TouchButton_Count; i++)
            {
                if (g_Touch.modal || (layout[i].gameplayOnly && !g_Touch.playing)) continue;
                if ((g_Touch.buttonsDown & (1u << i)) || !TouchHitButton(&layout[i], p)) continue;
                if (g_TouchButtonReleasePending & (1u << i)) g_TouchButtonReleasePending &= ~(1u << i);
                g_Touch.buttonsDown |= 1u << i;
                g_TouchButtonFresh |= 1u << i;
                g_TouchButtonId[i] = id;
                if (layout[i].gamepadButton != TOUCH_NO_GAMEPAD_BUTTON) BitsetSet(&GamepadDown, layout[i].gamepadButton);
                return;
            }
            if (!g_TouchUIActive && UIPointOverUI(p)) {
                if (g_TouchUIReleasePending) { PlatformCtx.MouseDown &= ~MouseButton_Left; g_TouchUIReleasePending = false; }
                g_TouchUIActive = true; g_TouchUIFresh = true; g_TouchUIId = id;
                PlatformCtx.MousePosX = p.x; PlatformCtx.MousePosY = p.y;
                PlatformCtx.MouseDown |= MouseButton_Left;
            }
            else if (p.x < w * 0.5f) {
                if (!g_Touch.moveActive) { g_Touch.moveActive = true; g_TouchMoveId = id; g_Touch.moveOrigin = g_Touch.movePos = p; }
            }
            else if (!g_TouchLookActive) { g_TouchLookActive = true; g_TouchLookId = id; }
            break;
        }
        case SDL_EVENT_FINGER_MOTION:
            if (g_TouchUIActive && g_TouchUIId == id) {
                PlatformCtx.MouseMotionX += event->tfinger.dx * w;
                PlatformCtx.MouseMotionY += event->tfinger.dy * h;
                PlatformCtx.MousePosX = p.x; PlatformCtx.MousePosY = p.y;
            }
            else if (g_Touch.moveActive && g_TouchMoveId == id) g_Touch.movePos = p;
            else if (g_TouchLookActive && g_TouchLookId == id) {
                PlatformCtx.MouseMotionX += event->tfinger.dx * w * TOUCH_LOOK_SENSITIVITY;
                PlatformCtx.MouseMotionY += event->tfinger.dy * h * TOUCH_LOOK_SENSITIVITY;
            }
            break;
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
            if (g_TouchUIActive && g_TouchUIId == id) {
                PlatformCtx.MousePosX = p.x; PlatformCtx.MousePosY = p.y;
                g_TouchUIActive = false;
                if (g_TouchUIFresh) g_TouchUIReleasePending = true; // let one frame see the press
                else PlatformCtx.MouseDown &= ~MouseButton_Left;
            }
            if (g_Touch.moveActive && g_TouchMoveId == id) g_Touch.moveActive = false;
            if (g_TouchLookActive && g_TouchLookId == id) g_TouchLookActive = false;
            for (u32 i = 0u; i < TouchButton_Count; i++)
            {
                if (!(g_Touch.buttonsDown & (1u << i)) || g_TouchButtonId[i] != id) continue;
                if (g_TouchButtonFresh & (1u << i)) g_TouchButtonReleasePending |= 1u << i;
                else TouchReleaseButton(layout, i);
            }
            break;
    }
}

// releases taps that one frame saw down, before the pressed and released bits are computed
static void TouchBeginFrame(void)
{
    if (g_TouchUIReleasePending && !g_TouchUIFresh)
    {
        PlatformCtx.MouseDown &= ~MouseButton_Left;
        g_TouchUIReleasePending = false;
    }
    u32 release = g_TouchButtonReleasePending & ~g_TouchButtonFresh;
    if (release)
    {
        TouchButtonLayout layout[TouchButton_Count];
        TouchControlsLayout(layout, (f32)PlatformCtx.WindowWidth, (f32)PlatformCtx.WindowHeight);
        for (u32 i = 0u; i < TouchButton_Count; i++)
            if (release & (1u << i)) TouchReleaseButton(layout, i);
        g_TouchButtonReleasePending &= ~release;
    }
}

static float2 TouchMoveAxis(void)
{
    if (!g_Touch.moveActive) return F2Zero();
    f32 radius = TouchControlsMoveRadius((f32)PlatformCtx.WindowWidth, (f32)PlatformCtx.WindowHeight);
    if (radius < 1.0f) return F2Zero();
    float2 d = { (g_Touch.movePos.x - g_Touch.moveOrigin.x) / radius, -(g_Touch.movePos.y - g_Touch.moveOrigin.y) / radius };
    f32 len = F2LenSq(d);
    if (len > 1.0f) d = F2MulF(d, 1.0f / SDL_sqrtf(len));
    return d;
}

const TouchControlsState* TouchControlsGetState(void)
{
    g_Touch.moveRadius = TouchControlsMoveRadius((f32)PlatformCtx.WindowWidth, (f32)PlatformCtx.WindowHeight);
    return &g_Touch;
}

void TouchControlsSetPlaying(bool playing)
{
    if (g_Touch.playing == playing) return;
    g_Touch.playing = playing;
    // buttons that disappear are released, a held run or swing must not stick
    TouchButtonLayout layout[TouchButton_Count];
    TouchControlsLayout(layout, (f32)PlatformCtx.WindowWidth, (f32)PlatformCtx.WindowHeight);
    for (u32 i = 0u; i < TouchButton_Count; i++)
        if (layout[i].gameplayOnly && (g_Touch.buttonsDown & (1u << i))) TouchReleaseButton(layout, i);
}

void TouchControlsSetModal(bool modal)
{
    if (g_Touch.modal == modal) return;
    g_Touch.modal = modal;
    if (!modal) return;
    TouchButtonLayout layout[TouchButton_Count];
    TouchControlsLayout(layout, (f32)PlatformCtx.WindowWidth, (f32)PlatformCtx.WindowHeight);
    for (u32 i = 0u; i < TouchButton_Count; i++)
        if (g_Touch.buttonsDown & (1u << i)) TouchReleaseButton(layout, i);
}

bool TouchControlsActive(void) { return g_Touch.moveActive || g_TouchLookActive; }
bool TouchControlsEnabled(void) { return g_Touch.enabled; }
#else
const TouchControlsState* TouchControlsGetState(void) { static TouchControlsState off; return &off; }
void TouchControlsSetPlaying(bool playing) { (void)playing; }
void TouchControlsSetModal(bool modal) { (void)modal; }
bool TouchControlsActive(void) { return false; }
bool TouchControlsEnabled(void) { return false; }
#endif

static SDL_Cursor* g_Cursors[wCursor_Count];
static wCursor g_CurrentCursor = wCursor_Count;

static void PlatformClearInputState(void)
{
    MemsetZero(DownKeys, sizeof(DownKeys));
    MemsetZero(LastKeys, sizeof(LastKeys));
    MemsetZero(PressedKeys, sizeof(PressedKeys));
    MemsetZero(ReleasedKeys, sizeof(ReleasedKeys));
    GamepadDown = GamepadLast = GamepadPressed = GamepadReleased = 0ull;
    #ifdef TOUCH_CONTROLS
    TouchReset();
    #endif
    PlatformCtx.MouseDown = 0;
    PlatformCtx.MouseLast = 0;
    PlatformCtx.MousePressed = 0;
    PlatformCtx.MouseReleased = 0;
    PlatformCtx.TextInputLength = 0u;
    PlatformCtx.TextInput[0] = 0;
    PlatformCtx.TextKeyEventCount = 0u;
}

inline static s32 GetRealKey(s32 x)
{
    if (x & 0x40000000u) return SDLK_PLUSMINUS + x - 0x40000039u;
    if (x & 0x20000000u) return SDLK_PLUSMINUS + 0x122u + x - 0x20000001u;
    return x;
}

static void PlatformPushTextKeyEvent(s32 key, u16 mod)
{
    switch (key)
    {
        case SDLK_LEFT: case SDLK_RIGHT: case SDLK_UP: case SDLK_DOWN:
        case SDLK_HOME: case SDLK_END: case SDLK_BACKSPACE: case SDLK_DELETE:
        case SDLK_RETURN: case SDLK_A: case SDLK_C: case SDLK_V: case SDLK_X:
            break;
        default:
            return;
    }

    if (PlatformCtx.TextKeyEventCount < (u32)ARRAY_SIZE(PlatformCtx.TextKeyEvents))
    {
        PlatformTextKeyEvent* event = &PlatformCtx.TextKeyEvents[PlatformCtx.TextKeyEventCount++];
        event->key = key;
        event->mod = mod;
    }
}

// Sokol event callback
void EventCallback(const SDL_Event* event) 
{
    switch (event->type) {
        case SDL_EVENT_KEY_DOWN: {
            s32 vk_code = GetRealKey(event->key.key);
            
            if (vk_code > 0 && vk_code < 512) BitsetSet(DownKeys, vk_code);
            else SDL_Log("unhandelled key code down: %x", vk_code);

            PlatformPushTextKeyEvent(event->key.key, (u16)event->key.mod);
            break;
        }
        case SDL_EVENT_KEY_UP: {
            s32 vk_code = GetRealKey(event->key.key);
            
            if (vk_code > 0 && vk_code < 512) BitsetReset(DownKeys, vk_code);
            else SDL_Log("unhandelled key code up: %x", vk_code);
            
            break;
        }
        case SDL_EVENT_MOUSE_MOTION:
        #if defined(TOUCH_CONTROLS) && !defined(__ANDROID__)
            // a real mouse on a touch laptop hides the touch controls again, the next finger brings them back
            if (event->motion.which != SDL_TOUCH_MOUSEID && g_Touch.enabled) { g_Touch.enabled = false; TouchReset(); }
        #endif
            PlatformCtx.MousePosX = event->motion.x;
            PlatformCtx.MousePosY = event->motion.y;
            PlatformCtx.MouseMotionX += event->motion.xrel; // many events a frame, cleared at its end
            PlatformCtx.MouseMotionY += event->motion.yrel;
            break;
        case SDL_EVENT_DROP_POSITION:
            DragDrop_OSPosition(event->drop.x, event->drop.y);
            break;
        case SDL_EVENT_DROP_FILE:
            DragDrop_OSPosition(event->drop.x, event->drop.y);
            DragDrop_OSFile(event->drop.data);
            break;
        case SDL_EVENT_DROP_COMPLETE:
            DragDrop_OSComplete();
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            PlatformCtx.MouseWheelDelta += event->wheel.y;
            break;
            
        case SDL_EVENT_MOUSE_BUTTON_DOWN: {
            u32 button_flag = 1u << (event->button.button - 1u);
            PlatformCtx.MouseDown |= button_flag;
            break;
        }
        case SDL_EVENT_TEXT_INPUT:
        {
            u32 len = (u32)SDL_strlen(event->text.text);
            u32 space = (u32)sizeof(PlatformCtx.TextInput) - PlatformCtx.TextInputLength - 1u;
            u32 copy = Minu32(len, space);
            if (copy > 0u)
            {
                MemCopy(PlatformCtx.TextInput + PlatformCtx.TextInputLength, event->text.text, copy);
                PlatformCtx.TextInputLength += copy;
                PlatformCtx.TextInput[PlatformCtx.TextInputLength] = 0;
            }
            break;
        }
        case SDL_EVENT_MOUSE_BUTTON_UP: 
        {
            u32 button_flag = 1u << (event->button.button - 1u);
            // Handle f64 click detection for left button
            if (button_flag == MouseButton_Left) {
                u64 current_time = SDL_GetPerformanceCounter();
                f32 time_diff = (current_time - PlatformCtx.LastClickTime) / (double)PlatformCtx.CPUFrequency;
                PlatformCtx.DoubleClicked = (time_diff < 0.4);
                PlatformCtx.SecondsSinceLastClick = 0.0f;
                PlatformCtx.LastClickTime = current_time;
            }
            PlatformCtx.MouseDown &= ~button_flag;
            
            break;
        }
        case  SDL_EVENT_WINDOW_RESIZED: {
            // if ((event->window.data1 + event->window.data2) != 0)
            //     Camera_RecalculateProjection(&g_Camera, event->window.data1, event->window.data2);
            PlatformCtx.WindowWidth = event->window.data1;
            PlatformCtx.WindowHeight = event->window.data2;
            wApplyWindowShape();
            break;
        }
        case SDL_EVENT_WINDOW_MAXIMIZED:
        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
            wApplyWindowShape();
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            PlatformCtx.WindowFocused = true;
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
        case SDL_EVENT_WINDOW_MINIMIZED:
        case SDL_EVENT_WINDOW_HIDDEN:
            PlatformCtx.WindowFocused = false;
            PlatformClearInputState();
            break;
        case SDL_EVENT_WINDOW_MOVED:
            PlatformCtx.WindowPosX = event->window.data1;
            PlatformCtx.WindowPosY = event->window.data2;
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
            AX_WARN("Gamepad added");
            PlatformCtx.gamepad = SDL_OpenGamepad(event->gdevice.which);
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
            AX_WARN("Gamepad removed");
            PlatformCtx.gamepad = NULL;
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            BitsetSet(&GamepadDown, event->gbutton.button);
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
            BitsetReset(&GamepadDown, event->gbutton.button);
            break;
    #ifdef TOUCH_CONTROLS
        case SDL_EVENT_FINGER_DOWN:
        case SDL_EVENT_FINGER_MOTION:
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
            TouchHandle(event);
            break;
    #endif
    #ifdef __ANDROID__
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
            PlatformCtx.WindowFocused = false;
            PlatformClearInputState();
            break;
        case SDL_EVENT_DID_ENTER_FOREGROUND:
            PlatformCtx.WindowFocused = true;
            break;
    #endif
        case SDL_EVENT_QUIT:
            
            break;
            
        default:
            break;
    }
}

const char* ConcatWithTempPath(const char* added, size_t addedLen)
{
    char* prefPath = SDL_GetPrefPath("CEngine", APPLICATION_NAME);
    if (!prefPath) { AX_WARN("getting pref path failed!"); return NULL; }
    int len = StringLength(prefPath);
    char* path = ArenaAllocGlobal(4096);
    MemsetZero(path, 4096);
    SmallMemCpy(path, prefPath, len);
    SmallMemCpy(path + len, added, addedLen);
    return path;
}

void GetMousePos(f32* x, f32* y)
{
#ifdef TOUCH_CONTROLS
    if (g_Touch.enabled) { *x = PlatformCtx.MousePosX; *y = PlatformCtx.MousePosY; return; } // last ui touch
#endif
    if (DragDrop_MouseOverride(x, y)) return;
    SDL_GetMouseState(x, y);
}

void SetMousePos(f32 x, f32 y) {  SDL_WarpMouseGlobal(x, y); }

void wGetMouseWindowPos(f32* x, f32* y) {
    GetMousePos(x, y);
}

void wGetMonitorSize(int* width, int* height) 
{
    const SDL_DisplayMode* DM = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
    if (DM) {
        *width  = DM->w;
        *height = DM->h;
    }
    else {
        *width = 1920;
        *height = 1090;
    }
}

void SetMouseWindowPos(f32 x, f32 y)
{
    SDL_WarpMouseInWindow(g_SDLWindow, x, y);
}

u8 AnyKeyDown()           { return PopCount512(DownKeys) > 0; }
u8 GetKeyDown(SDLK c)     { return BitsetGet(DownKeys    , GetRealKey(c) & 511); }
u8 GetKeyReleased(SDLK c) { return BitsetGet(ReleasedKeys, GetRealKey(c) & 511); }
u8 GetKeyPressed(SDLK c)  { return BitsetGet(PressedKeys , GetRealKey(c) & 511); }

u8 GetGamepadButtonUp(SDL_GamepadButton button) {
    return BitsetGet(&GamepadReleased, button);
}

u8 GetGamepadButtonPressed(SDL_GamepadButton button) {
    return BitsetGet(&GamepadPressed, button);
}

u8 GetGamepadButton(SDL_GamepadButton button) {
    return BitsetGet(&GamepadDown, button);
}

PlatformInputSettings g_InputSettings = {
    .gamepadDeadzone = 2400.0f / 32767.0f, .gamepadLookScale = 1.0f, .mouseLookScale = 1.0f, .invertY = false,
    .moveKeys = { SDLK_W, SDLK_S, SDLK_A, SDLK_D }
};
bool g_TimePaused = false;

f32 GetGamepadAxis(SDL_GamepadAxis axis)
{
#ifdef TOUCH_CONTROLS
    if (axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER && (g_Touch.buttonsDown & (1u << TouchButton_Run))) return 1.0f;
#endif
    s32 val = SDL_GetGamepadAxis(PlatformCtx.gamepad, axis);
    s32 mag = val < 0 ? -val : val;
    if ((f32)mag <= g_InputSettings.gamepadDeadzone * 32767.0f) return 0.0f;
    f32 result = (f32)val / 32767.0f;
    return result < -1.0f ? -1.0f : result;
}

float2 GetMovementAxis()
{
    float2 g = F2Zero();
    if (PlatformCtx.gamepad) {
        g.x =  GetGamepadAxis(SDL_GAMEPAD_AXIS_LEFTX);
        g.y = -GetGamepadAxis(SDL_GAMEPAD_AXIS_LEFTY);
    }
    #ifdef TOUCH_CONTROLS
    if (g_Touch.moveActive) g = TouchMoveAxis();
    #endif
    float2 k = {
        GetKeyDown(g_InputSettings.moveKeys[3]) ? 1.0f : GetKeyDown(g_InputSettings.moveKeys[2]) ? -1.0f : 0.0f,
        GetKeyDown(g_InputSettings.moveKeys[0]) ? 1.0f : GetKeyDown(g_InputSettings.moveKeys[1]) ? -1.0f : 0.0f
    };
    return F2LenSq(g) > F2LenSq(k) ? g : k;
}

float2 GetLookAxis()
{
    float2 g = F2Zero();
    if (PlatformCtx.gamepad) {
        g.x = GetGamepadAxis(SDL_GAMEPAD_AXIS_RIGHTX);
        g.y = GetGamepadAxis(SDL_GAMEPAD_AXIS_RIGHTY);
    }
    float2 m = F2MulF((float2) { PlatformCtx.MouseMotionX, PlatformCtx.MouseMotionY }, g_InputSettings.mouseLookScale);
    float2 look = F2LenSq(g) > F2LenSq(m) ? F2MulF(g, 10.0f * g_InputSettings.gamepadLookScale) : m;
    if (g_InputSettings.invertY) look.y = -look.y;
    return look;
}

// Mouse
f32 GetMouseWheelDelta()  { return PlatformCtx.MouseWheelDelta; }
u8 GetDoubleClicked()     { return PlatformCtx.DoubleClicked; }
u8 AnyMouseKeyDown()      { return PlatformCtx.MouseDown > 0; }
u8 GetMouseDown(MouseButton button)     { return !!(PlatformCtx.MouseDown     & button); }
u8 GetMouseReleased(MouseButton button) { return !!(PlatformCtx.MouseReleased & button); }
u8 GetMousePressed(MouseButton button)  { return !!(PlatformCtx.MousePressed  & button); }

void wSetCursor(wCursor cursor)
{
    if ((u32)cursor >= (u32)wCursor_Count) cursor = wCursor_Default;
    if (g_CurrentCursor == cursor) return;

    SDL_SystemCursor systemCursor = SDL_SYSTEM_CURSOR_DEFAULT;
    switch (cursor)
    {
        case wCursor_ResizeEW:   systemCursor = SDL_SYSTEM_CURSOR_EW_RESIZE; break;
        case wCursor_ResizeNS:   systemCursor = SDL_SYSTEM_CURSOR_NS_RESIZE; break;
        case wCursor_ResizeNWSE: systemCursor = SDL_SYSTEM_CURSOR_NWSE_RESIZE; break;
        case wCursor_ResizeNESW: systemCursor = SDL_SYSTEM_CURSOR_NESW_RESIZE; break;
        case wCursor_Move:       systemCursor = SDL_SYSTEM_CURSOR_MOVE; break;
        case wCursor_Default:
        default:                 systemCursor = SDL_SYSTEM_CURSOR_DEFAULT; break;
    }

    if (!g_Cursors[cursor]) g_Cursors[cursor] = SDL_CreateSystemCursor(systemCursor);
    if (g_Cursors[cursor]) SDL_SetCursor(g_Cursors[cursor]);
    g_CurrentCursor = cursor;
}

u32 PlatformConsumeTextInput(char* dst, u32 capacity)
{
    if (!dst || capacity == 0u) return 0u;
    u32 count = Minu32(PlatformCtx.TextInputLength, capacity - 1u);
    if (count > 0u) MemCopy(dst, PlatformCtx.TextInput, count);
    dst[count] = 0;
    PlatformCtx.TextInputLength = 0u;
    PlatformCtx.TextInput[0] = 0;
    return count;
}

u32 PlatformConsumeTextKeyEvents(PlatformTextKeyEvent* dst, u32 capacity)
{
    u32 count = Minu32(PlatformCtx.TextKeyEventCount, capacity);
    if (dst && count > 0u) MemCopy(dst, PlatformCtx.TextKeyEvents, (size_t)count * sizeof(PlatformTextKeyEvent));
    PlatformCtx.TextKeyEventCount = 0u;
    return count;
}

void SetPressedAndReleasedKeys()
{
    #ifdef TOUCH_CONTROLS
    TouchBeginFrame();
    #endif
    AndNot512(ReleasedKeys, LastKeys, DownKeys);
    AndNot512(PressedKeys , DownKeys, LastKeys);

    // Mouse
    PlatformCtx.MouseReleased =  PlatformCtx.MouseLast & ~PlatformCtx.MouseDown;
    PlatformCtx.MousePressed  = ~PlatformCtx.MouseLast &  PlatformCtx.MouseDown;
    GamepadReleased =  GamepadLast & ~GamepadDown;
    GamepadPressed  = ~GamepadLast &  GamepadDown;
}

void RecordLastKeys()
{
    MemCopy(LastKeys, DownKeys, sizeof(u64) * 8);
    #ifdef TOUCH_CONTROLS
    // this frame saw the touches down. here, not in SetPressedAndReleasedKeys: that runs twice a frame
    // (MainLoopTick and PlatformUpdate) and the second run would release a tap before it was seen
    g_TouchUIFresh = false;
    g_TouchButtonFresh = 0u;
    #endif
    // PlatformCtx.LastKeys  = PlatformCtx.DownKeys;
    PlatformCtx.MouseLast = PlatformCtx.MouseDown;
    GamepadLast = GamepadDown;
}

bool wGetWindowSize(s32* width, s32* height)
{
    return SDL_GetWindowSize(g_SDLWindow, width, height);
}

void wSetWindowSize(s32 width, s32 height)
{
    SDL_SetWindowSize(g_SDLWindow, width, height);
    PlatformCtx.WindowWidth = width;
    PlatformCtx.WindowHeight = height;
    wApplyWindowShape();
}

void wSetWindowPosition(s32 x, s32 y)
{
    SDL_SetWindowPosition(g_SDLWindow, x, y);
    PlatformCtx.WindowPosX = x;
    PlatformCtx.WindowPosY = y;
}

//  void FolderCallback(void *userdata, const char * const *filelist, int filter)
void wOpenFolder(const char* folderPath, SDL_DialogFileCallback callback)
{
    SDL_ShowOpenFolderDialog(callback, NULL, NULL, folderPath, false);
}

void wOpenFile(const char* filePath, SDL_DialogFileCallback callback)
{
    SDL_ShowOpenFileDialog(callback, NULL, NULL, NULL, 0, filePath, false);
}

void wApplyWindowShape(void)
{
    #ifdef PLATFORM_WINDOWS
    PlatformApplyRoundedWindowRegion();
    #endif
}

static void EnableConsoleColors(void)
{
    #if defined(_WIN32)
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD dwMode = 0;
    GetConsoleMode(hOut, &dwMode);
    SetConsoleMode(hOut, dwMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    #endif
}

f32 GetDeltaTime() 
{ 
    return PlatformCtx.DeltaTime; 
}

s64 TimeNow()
{
    return SDL_GetPerformanceCounter();
}

// time is nanoseconds
f32  TimeToSeconds(s64 t)     { return (double)t / (double)PlatformCtx.CPUFrequency; }
s64 TimeToMilliseconds(s64 t) { return Int64MulDiv(t, 1000, PlatformCtx.CPUFrequency); }
s64 TimeToMicroseconds(s64 t) { return Int64MulDiv(t, 1000000, PlatformCtx.CPUFrequency); }

bool PlatformGetProcessMemory(u64* resident, u64* committed)
{
    *resident = *committed = 0u;
    #ifdef PLATFORM_WINDOWS
    PROCESS_MEMORY_COUNTERS_EX counters = { .cb = sizeof(counters) };
    if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&counters, sizeof(counters))) return false;
    *resident  = counters.WorkingSetSize;
    *committed = counters.PrivateUsage;
    return true;
    #else
    return false;
    #endif
}

void PlatformShowMemoryGrowth(void)
{
    MemoryGrowEvent events[MEMORY_MAX_GROW_EVENTS];
    u32 count = MemoryTakeGrowEvents(events);
    if (count == 0u) return;

    MemoryStats stats = MemoryGetStats();
    u64 resident, committed;
    PlatformGetProcessMemory(&resident, &committed);
    for (u32 i = 0; i < count; i++)
    {
        const MemoryGrowEvent* event = &events[i];
        char stack[3072] = "";
        #ifdef PLATFORM_WINDOWS
        PlatformDescribeFrames(event->frames, event->numFrames, stack, sizeof(stack));
        #endif
        char message[4096];
        SDL_snprintf(message, sizeof(message),
                     "%s ran out of memory and grew.\n\n"
                     "Grew from %.2f GB to %.2f GB (+%.0f MB)\n"
                     "Allocation that did not fit: %.2f MB\n\n"
                     "Heap in use: %.2f GB of %.2f GB, peak %.2f GB\n"
                     "Process: %.2f GB in ram, %.2f GB committed\n"
                     "Grown %u times since the start, +%.2f GB\n\n"
                     "Where:\n%s",
                     event->name, BytesToGB(event->oldSize), BytesToGB(event->newSize),
                     (f64)(event->newSize - event->oldSize) / (1024.0 * 1024.0), (f64)event->requested / (1024.0 * 1024.0),
                     BytesToGB(stats.heapUsed), BytesToGB(stats.heapSize), BytesToGB(stats.heapPeak),
                     BytesToGB(resident), BytesToGB(committed), stats.numGrows, BytesToGB(stats.grownBytes), stack);
        AX_WARN("%s", message);
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Memory budget exceeded", message, g_SDLWindow);
    }
    PlatformCtx.LastTime = TimeNow(); // the time the box was open is not a frame
}

void PlatformInit()
{
    #ifdef PLATFORM_WINDOWS
    SetUnhandledExceptionFilter(CrashHandler);
    PlatformSetHighPriority();
    #endif
   
    EnableConsoleColors();
    SDL_SetLogPriorities(2); //SDL_LOG_PRIORITY_VERBOSE);
    PlatformCtx.SecondsSinceLastClick = 0.0f;
    PlatformCtx.CPUFrequency          = SDL_GetPerformanceFrequency();
    PlatformCtx.StartupTime           = SDL_GetPerformanceCounter();
    PlatformCtx.LastTime              = PlatformCtx.StartupTime;
    PlatformCtx.FrameCount            = 0;
    PlatformCtx.WindowFocused         = true;
    wApplyWindowShape();
}

void PlatformUpdate()
{
    s64 now = TimeNow();
    s64 elapsed = now - PlatformCtx.LastTime;
    PlatformCtx.DeltaTime = Clampf64((double)(elapsed) / (double)PlatformCtx.CPUFrequency, 0.0, 1.0);
    PlatformCtx.LastTime  = now;
    SetPressedAndReleasedKeys();
    RecordLastKeys();
}

f32 TimeSinceStartup()
{
    return (double)(TimeNow() - PlatformCtx.StartupTime) / (double)PlatformCtx.CPUFrequency;
}

void PlatformExit(s32 code)
{
#if defined(__ANDROID__) || defined(IS_WEB)
    exit(code);
#else
    _Exit(code); // the os stops the worker threads, a bake cut off here leaves at most a .tmp file
#endif
}

#endif // PLATFORM_C
