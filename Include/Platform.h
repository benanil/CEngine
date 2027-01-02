#ifndef PLATFORM_H
#define PLATFORM_H

#include "Common.h"
#include "Bitset.h"
#include "Math/Vector.h"
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_log.h>

// enables logging no matter what
// #define AX_ENABLE_LOGGING
#ifndef APPLICATION_NAME // a published game: its name, CMake CENGINE_APP_NAME
#define APPLICATION_NAME "Engine"
#endif

#define AX_ANSI_RESET  "\033[0m"
#define AX_ANSI_GREEN  "\033[32m"
#define AX_ANSI_YELLOW "\033[33m"
#define AX_ANSI_RED    "\033[31m"

#define AX_ENABLE_LOGGING

#if defined(AX_ENABLE_LOGGING) || defined(_DEBUG) || defined(DEBUG) || defined(Debug)
    #include <SDL3/SDL_messagebox.h>
    #include <SDL3/SDL_stdinc.h>

    #define AX_LOG(format, ...)  SDL_Log(AX_ANSI_GREEN  "axInfo: %s -line:%i " format AX_ANSI_RESET, GetFileName(__FILE__), __LINE__, ##__VA_ARGS__)
    #define AX_WARN(format, ...) SDL_LogWarn(SDL_LOG_PRIORITY_WARN,  AX_ANSI_YELLOW "%s -line:%i " format AX_ANSI_RESET, GetFileName(__FILE__), __LINE__, ##__VA_ARGS__)
    #define AX_ERROR(format, ...) do { \
        char ax_error_message[2048]; \
        SDL_snprintf(ax_error_message, sizeof(ax_error_message), "%s -line:%i " format, GetFileName(__FILE__), __LINE__, ##__VA_ARGS__); \
        SDL_LogError(SDL_LOG_PRIORITY_ERROR, AX_ANSI_RED "%s" AX_ANSI_RESET, ax_error_message); \
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "AX_ERROR", ax_error_message, NULL); \
    } while (0)
#else
    #define AX_ERROR(format, ...)
    #define AX_LOG(format, ...)
    #define AX_WARN(format, ...)
#endif


#if defined(__cplusplus)
extern "C" {
#endif

typedef struct PlatformTextKeyEvent_
{
    s32 key;
    u16 mod;
} PlatformTextKeyEvent;

// Platform context structure
typedef struct PlatformContext_ 
{
    // Mouse state
    f32  MousePosX, MousePosY;
    f32  MouseMotionX, MouseMotionY;
    f32  MouseWheelDelta;
    f32  SecondsSinceLastClick;
    f32  DeltaTime;
    
    s64  LastClickTime;
    s64  CPUFrequency;
    s64  StartupTime;
    s64  LastTime;
    s64  FrameCount;
    
    // Window state
    s32  WindowWidth, WindowHeight;
    s32  WindowPosX, WindowPosY;
    bool WindowFocused;
    
    s32  MouseDown, MouseLast, MousePressed, MouseReleased;
    u32  TextInputLength;
    u32  TextKeyEventCount;
    u8   DoubleClicked;
    char TextInput[256];
    PlatformTextKeyEvent TextKeyEvents[64];
    SDL_Gamepad* gamepad;
} PlatformContext;

// Mouse button flags
typedef enum MouseButton_ {
    MouseButton_Left     = 1 << 0,
    MouseButton_Middle   = 1 << 1, 
    MouseButton_Right    = 1 << 2,
    MouseButton_Backward = 1 << 3,
    MouseButton_Forward  = 1 << 4
} MouseButton;

typedef enum wCursor_
{
    wCursor_Default = 0,
    wCursor_ResizeEW,
    wCursor_ResizeNS,
    wCursor_ResizeNWSE,
    wCursor_ResizeNESW,
    wCursor_Move,
    wCursor_Count
} wCursor;

// memory of the whole process. resident: in ram, committed: what windows promised it (unused budgets too).
// returns false where it is not known (only windows has it)
bool PlatformGetProcessMemory(u64* resident, u64* committed);
// shows a message box for every allocator that ran out of its budget and grew since the last call, in every build.
// main thread, once a frame
void PlatformShowMemoryGrowth(void);

static inline f64 BytesToGB(u64 bytes) { return (f64)bytes / (1024.0 * 1024.0 * 1024.0); }

// free global arena with 4096
const char* ConcatWithTempPath(const char* added, size_t addedLen);
// Mouse
void GetMousePos(f32* x, f32* y);
void SetMousePos(f32 x, f32 y);
void SetMouseWindowPos(f32 x, f32 y);
f32  GetMouseWheelDelta();
u8   GetDoubleClicked();
u8   AnyMouseKeyDown();
u8   GetMouseDown(MouseButton button);
u8   GetMouseReleased(MouseButton button);
u8   GetMousePressed(MouseButton button);

void wGetMouseWindowPos(f32* x, f32* y);
void wGetMonitorSize(s32* width, s32* height);
void wSetCursor(wCursor cursor);

// what the player tuned in the game settings. the defaults are the old fixed values
typedef struct PlatformInputSettings_
{
    f32 gamepadDeadzone;   // of the stick axes, 0..1
    f32 gamepadLookScale;  // multiplies the right stick look
    f32 mouseLookScale;    // multiplies the mouse look
    bool invertY;          // look up and down, mouse and stick
    s32 moveKeys[4];       // SDL_Keycode: forward, back, left, right
} PlatformInputSettings;
AX_ENGINE_DATA PlatformInputSettings g_InputSettings;
// the world stands still (pause menu): physics steps with no time, the gameplay stops its own clocks
AX_ENGINE_DATA bool g_TimePaused;

float2 GetMovementAxis();
float2 GetLookAxis();
f32 GetGamepadAxis(SDL_GamepadAxis axis);
bool TouchControlsActive(void);  // a finger drives the move stick or the look drag (Include/TouchControls.h)
bool TouchControlsEnabled(void); // the on screen touch controls are in use

u8 GetGamepadButtonUp(SDL_GamepadButton button);
u8 GetGamepadButtonPressed(SDL_GamepadButton button);
u8 GetGamepadButton(SDL_GamepadButton button);

// Keyboard
typedef s32 SDLK;
u8   AnyKeyDown();
u8   GetKeyDown(SDLK c);
u8   GetKeyReleased(SDLK c);
u8   GetKeyPressed(SDLK c);

u32  PlatformConsumeTextInput(char* dst, u32 capacity);
u32  PlatformConsumeTextKeyEvents(PlatformTextKeyEvent* dst, u32 capacity);

void SetPressedAndReleasedKeys();
void RecordLastKeys();

// forward declare, for sdl dialog file callback
typedef void (SDLCALL *CP_DialogFileCallback)(void *userdata, const char * const *filelist, s32 filter);

// Window
bool wGetWindowSize(s32* width, s32* height);
void wSetWindowSize(s32 width, s32 height);
void wSetWindowPosition(s32 x, s32 y);
void wApplyWindowShape(void);
void wOpenFolder(const char* folderPath, CP_DialogFileCallback callback);
void wOpenFile(const char* filePath, CP_DialogFileCallback callback);

// Time
f32   GetDeltaTime();
s64   TimeNow();
f32   TimeSinceStartup();

// time is nanoseconds
f32  TimeToSeconds(s64 time);
s64  TimeToMilliseconds(s64 time);
s64  TimeToMicroseconds(s64 time);

void PlatformInit();
void PlatformUpdate();
// ends the process after the engine cleanup. on desktop without the static destructors of the C runtime: a background
// texture bake can still be inside the basis encoder for seconds, and they free the tables it reads
void PlatformExit(s32 code);

extern PlatformContext PlatformCtx;
AX_ENGINE_DATA SDL_Window* g_SDLWindow;

void EventCallback(const SDL_Event* event);

#if defined(__cplusplus)
}
#endif

#endif // PLATFORM_H
