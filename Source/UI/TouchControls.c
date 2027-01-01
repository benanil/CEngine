// draws the on screen touch controls of Include/TouchControls.h, Platform.c owns the input side

#include "Include/TouchControls.h"
#include "Include/Language.h"
#include "Include/Platform.h"
#include "Include/Graphics.h"
#include "Include/UIRenderer.h"
#include "Include/Slug.h"

static u32 Fade(u32 color)
{
    u32 alpha = (u32)((f32)(color >> 24) * Clampf32(g_TouchControlsOpacity, 0.0f, 1.0f) + 0.5f);
    return (color & 0x00FFFFFFu) | (Minu32(alpha, 255u) << 24);
}

#define TOUCH_COLOR_FILL   Fade(0x8C141418u)
#define TOUCH_COLOR_DOWN   Fade(0x9986A4B0u)
#define TOUCH_COLOR_BORDER Fade(0x66FFFFFFu)
#define TOUCH_COLOR_STICK  Fade(0x24FFFFFFu)
#define TOUCH_COLOR_KNOB   Fade(0x66FFFFFFu)
#define TOUCH_COLOR_TEXT   Fade(0xFFFFFFFFu)

void TouchControlsDraw(void)
{
    const TouchControlsState* touch = TouchControlsGetState();
    if (!touch->enabled || touch->modal || PlatformCtx.WindowWidth <= 0 || PlatformCtx.WindowHeight <= 0) return;

    f32 w = (f32)PlatformCtx.WindowWidth, h = (f32)PlatformCtx.WindowHeight;
    // layout is in window coordinates, the ui draws in ui units
    f32 sx = UIScreenW() / w, sy = UIScreenH() / h;
    f32 scale = Minf32(sx, sy);

    TouchButtonLayout layout[TouchButton_Count];
    TouchControlsLayout(layout, w, h);

    UIBeginBatch();

    // move stick: rests faded in the lower left, follows the finger that grabbed it
    f32 stickRadius = touch->moveRadius;
    float2 rest = { 0.06f * Minf32(w, h) + stickRadius, h - 0.06f * Minf32(w, h) - stickRadius };
    float2 origin = touch->moveActive ? touch->moveOrigin : rest;
    float2 knob = origin;
    if (touch->moveActive)
    {
        float2 d = F2Sub(touch->movePos, origin);
        f32 len = Sqrtf(F2LenSq(d));
        if (len > stickRadius) d = F2MulF(d, stickRadius / len);
        knob = F2Add(origin, d);
    }
    UIPushCircle((float2){ origin.x * sx, origin.y * sy }, stickRadius * scale, TOUCH_COLOR_STICK);
    UIPushBorder(2.0f, TOUCH_COLOR_BORDER);
    UIPushCircle((float2){ knob.x * sx, knob.y * sy }, stickRadius * 0.38f * scale, TOUCH_COLOR_KNOB);

    for (u32 i = 0u; i < TouchButton_Count; i++)
    {
        const TouchButtonLayout* b = &layout[i];
        if (b->gameplayOnly && !touch->playing) continue;
        u32 color = (touch->buttonsDown & (1u << i)) ? TOUCH_COLOR_DOWN : TOUCH_COLOR_FILL;
        float2 center = { b->center.x * sx, b->center.y * sy };
        f32 r = b->radius * scale, hw = b->halfWidth * scale;
        if (b->halfWidth > b->radius) UIPushCapsule((float2){ center.x - hw, center.y - r }, (float2){ hw * 2.0f, r * 2.0f }, color);
        else UIPushCircle(center, r, color);
        UIPushBorder(2.0f, TOUCH_COLOR_BORDER);

        const char* label = Tr(b->label);
        u32 len = (u32)StringLength(label);
        f32 textSize = Minf32(r * 0.62f, 26.0f);
        float2 size = SlugCalcTextSizeN(NULL, label, len, textSize);
        SlugAppendText2DN(NULL, label, len, (float2){ center.x - size.x * 0.5f, center.y + size.y * 0.35f }, textSize, TOUCH_COLOR_TEXT);
    }

    UIEndBatch();
}
