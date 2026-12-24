#ifndef CP_UI_WINDOW_H
#define CP_UI_WINDOW_H

#include "UIRenderer.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define UI_MAX_WINDOWS 32u

enum UIWindowFlags_
{
    UIWindowFlags_None              = 0u << 0,
    UIWindowFlags_NoMove            = 1u << 0,
    UIWindowFlags_NoResize          = 1u << 1,
    UIWindowFlags_FixedElementStart = 1u << 2,
    UIWindowFlags_NoTabBar          = 1u << 3,
    UIWindowFlags_RightClickable    = 1u << 4,
    UIWindowFlags_NoClose           = 1u << 5,
    UIWindowFlags_OpenByCaller      = 1u << 6  // made on demand: the saved layout restores its rect, not whether it is open
};
typedef u32 UIWindowFlags;

typedef struct UIWindow_
{
    float2 position;
    float2 scale;
    float2 minScale;
    float2 elementPos;
    bool* isOpenPtr;

    f32 elementOffsetY;
    f32 lastElementsTotalHeight;
    f32 elementsTotalHeight;
    f32 scrollPercent;
    f32 topHeight;

    UIWindowFlags flags;
    u32 hash;
    u32 tabGroup; // windows sharing a group id occupy the same rect as switchable tabs, 0 = ungrouped
    s32 currElement;
    s32 selectedElement;
    s32 numElements;

    u8 depth;
    bool started;
    bool isCollapsed;
    bool isFocused;
    bool tabActive; // the group member currently shown
    bool openLast;  // false after being closed, the next build raises the window
    char tabTitle[24];
} UIWindow;

void UIWindowBeginFrame(void);
void UIWindowEndFrame(void);

// reserves screen space at the top (e.g. the editor tab bar). snapping, docking,
// dragging and the resize remap all keep windows inside the remaining work area.
// persists across frames, call once or whenever the reserved height changes
void UIWindowSetTopInset(f32 inset);

// call after turning several closed windows back on: they return at their old depth instead of
// each being raised like a newly opened one
void UIWindowKeepDepthOnReopen(void);

// status panel at the bottom right: running tasks and short messages. report every frame
// while a task runs, progress01 < 0 when the amount of work is unknown
void UIStatusTask(const char* label, f32 progress01);
void UIStatusMessage(const char* text, f32 seconds);
void UIStatusDraw(void); // once per frame, after the windows

// window layout persistence. the file is line separated text, one "window <hash>" line
// per window followed by tab indented properties (rect, depth, collapsed, open, tabgroup,
// tabactive). loaded placements are applied when their window is next built, including its open state
bool UIWindowSaveLayout(const char* path);
bool UIWindowLoadLayout(const char* path);

// the changed flag is set when a window is moved, resized, docked, snapped, collapsed,
// closed or remapped after an application window resize. consume it to know when to save
void UIWindowMarkLayoutChanged(void);
bool UIWindowConsumeLayoutChanged(void);
bool UIBeginWindowId(Clay_ElementId id, const char* title, float2 position, float2 scale, bool* open, u32 flags);
bool UIBeginWindow(const char* title, float2 position, float2 scale, bool* open, u32 flags);
void UIEndWindow(void);

// popups: centered, fixed size windows closed by escape. when UIBeginPopup returns true,
// draw the content, end with UIPopupButtons and then UIEndWindow
typedef enum UIPopupResult_
{
    UIPopupResult_None,
    UIPopupResult_Confirm, // confirm button or enter
    UIPopupResult_Alt,     // optional middle button
    UIPopupResult_Cancel   // cancel button or escape
} UIPopupResult;

bool UIBeginPopup(const char* title, float2 size, bool* open);
// detail may be NULL. strings must stay alive until UIEndLayout
void UIPopupText(const char* message, const char* detail);
// single line "Name:" input, one per popup
void UIPopupNameInput(char* buffer, u32 capacity);
// altLabel may be NULL. enter and escape only work while the popup is the active window
UIPopupResult UIPopupButtons(const char* confirmLabel, const char* altLabel, const char* cancelLabel);
bool UIAnyWindowHovered(void);
bool UIPointOverUI(float2 windowPoint); // touch hit test in window coordinates
// ui that is not a window (gameplay hud and screens) reports its rect every frame, in ui units, so
// UIAnyWindowHovered and UIPointOverUI see it
void UIBlockRect(float2 position, float2 size);
bool UIPointInBlockRect(float2 point);
UIWindow* UIGetWindow(Clay_ElementId id);

// true when point hits this window and no other window covers it there
bool UIWindowPointVisible(Clay_ElementId id, float2 point);

// inside a window: the pointer is over it and no other window covers it there
bool UICurrentWindowPointerVisible(void);

// pixel height left for elementId inside the window content, measured from last
// frame's layout. reserveBelow keeps space for elements drawn after it.
// out: small fallback before the element's first layout
f32 UIWindowRemainingHeight(Clay_ElementId windowId, Clay_ElementId elementId, f32 reserveBelow);

typedef void (*UIRightClickEventFn)(void* data);

// registers a context menu entry for the window currently being built. call every
// frame between UIBeginWindow and UIEndWindow, the menu opens on right click when
// the window was created with UIWindowFlags_RightClickable. label must outlive the frame
void UIRightClickAddEvent(const char* label, UIRightClickEventFn fn, void* data);

#if defined(__cplusplus)
}
#endif

#endif
