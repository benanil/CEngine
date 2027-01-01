#ifndef CP_UI_RENDERER_H
#define CP_UI_RENDERER_H

#include "Graphics.h"
#include "Extern/clay/clay.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define UI_MAX_SHAPES 8192u
#define UI_MAX_IMAGES 1024u
#define UI_MAX_TEXTS  4096u
#define UI_MAX_BATCHES (UI_MAX_IMAGES + UI_MAX_TEXTS)


typedef enum UICustomType_
{
    UICustomType_TextArea = 1
} UICustomType;

typedef enum UITextAreaFlagBits_
{
    UITextAreaFlags_CenterX     = 1u << 0,
    UITextAreaFlags_CenterY     = 1u << 1,
    UITextAreaFlags_NoWrap      = 1u << 2,
    UITextAreaFlags_Clip        = 1u << 3,
    // shift+drag scrubs the value instead of placing a caret / selecting text.
    // consumer (UIEditFloat/UIEditInt) reads back the accumulated pixel delta
    // from UITextAreaCustomData.dragDeltaX next frame
    UITextAreaFlags_NumericDrag = 1u << 4,
    // focus follows the buffer pointer instead of the order of the widgets in the frame
    UITextAreaFlags_StableID    = 1u << 5,
    UITextAreaFlags_NoFrame     = 1u << 6  // no box or border, the caller draws its own
} UITextAreaFlagBits;

typedef enum UITreeNodeFlags_
{
    UITreeNodeFlags_Leaf     = 1u << 0, // no expand arrow, never reports a toggle
    UITreeNodeFlags_Selected = 1u << 1
} UITreeNodeFlags;

typedef enum UIButtonFlagBits_
{
    UIButtonFlag_None    = 0,
    UIButtonFlag_FitText = 1u << 0
} UIButtonFlagBits;

typedef enum UIColor_
{
    UIColor_Text = 0,
    UIColor_Quad,
    UIColor_Hovered,
    UIColor_Line,
    UIColor_Border,
    UIColor_CheckboxBG,
    UIColor_TextBoxBG,
    UIColor_SliderInside,
    UIColor_TextBoxCursor,
    UIColor_SelectedBorder,
    UIColor_SubText ,
    UIColor_Count
} UIColor;

typedef enum UIFloat_
{
    UIFloat_BorderWidth = 0,
    UIFloat_ContentStart,
    UIFloat_ButtonSize,
    UIFloat_TextScale,
    UIFloat_TextBoxWidth,
    UIFloat_SliderHeight,
    UIFloat_Depth,
    UIFloat_FieldWidth,
    UIFloat_TextWrapWidth,
    UIFloat_ScrollWidth,
    UIFloat_CornerRadius,
    UIFloat_Count
} UIFloat;

typedef enum UIShapeType_
{
    UIShapeType_Rect = 0,
    UIShapeType_RoundedRect,
    UIShapeType_Circle,
    UIShapeType_Capsule
} UIShapeType;

typedef enum UIEffectBits_
{
    UIEffect_Gradient = 1u << 0, // background color at the top, color2 at the bottom
    UIEffect_Bevel    = 1u << 1, // light top edge, dark bottom edge
    UIEffect_Wood     = 1u << 2, // procedural grain
    UIEffect_Paper    = 1u << 3, // procedural mottling
    UIEffect_Inset    = 1u << 4, // sunken: shadow inside the top and the edges
    UIEffect_Gloss    = 1u << 5, // bright upper half
    UIEffect_Bold     = 1u << 6, // text: thicker strokes
    UIEffect_FadeX    = 1u << 7  // background color at the left, color2 at the right, eased and dithered
} UIEffectBits;

// optional look of a clay element, passed as its .userData (text: in the text config). NULL: flat.
// the pointer has to stay valid until the frame is drawn, static const presets do
typedef struct UIStyle_
{
    u32 color2;         // packed like UIPackClayColor, UIEffect_Gradient
    u32 shadowColor;    // alpha 0: no shadow. text: only shadowColor and shadowOffset are used
    u32 effect;         // UIEffectBits
    f32 shadowOffset;   // ui units, downwards
    f32 shadowSoftness; // ui units, 1: a hard lip
    f32 grow;           // ui units the drawn rect is larger than the layout rect
} UIStyle;

typedef struct UIImageData_
{
    SDL_GPUTexture* texture;
    SDL_GPUSampler* sampler;
    f32 uv[4]; // x, y, width, height. Zero width/height means full image.
} UIImageData;

typedef struct UITextAreaCustomData_
{
    u32 type;
    char* buffer;
    u32 capacity;
    u32 flags;
    u32 edited;
    f32 dragDeltaX; // UITextAreaFlags_NumericDrag: pixel delta accumulated this frame
    f32 fontSize;        // pixels, 0: the default
    const char* allowed; // ascii characters that can be entered, NULL: any
} UITextAreaCustomData;

void UIInit(void);
void UIReloadShaders(void); // creates the UI compute pipelines again after a shader hot reload
void UIDestroy(void);
void UIBeginFrame(void);
void UIEndFrame(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget);
void UIClear(void);
char* UIFrameStringAlloc(u32 size);
void UIBeginBatch(void);
void UIEndBatch(void);

bool UIPushRect(float2 pos, float2 size, u32 color);
bool UIPushRoundedRect(float2 pos, float2 size, f32 radius, u32 color);
bool UIPushCircle(float2 center, f32 radius, u32 color);
bool UIPushCapsule(float2 pos, float2 size, u32 color);
void UIPushBorder(f32 thickness, u32 color);

void UIPushClipRect(float2 pos, float2 size);
void UIPopClipRect(void);
void UIGetClipRect(f32 outClip[4]);

void UISetColor(UIColor what, u32 color);
u32  UIGetColor(UIColor what);
Clay_Color UIGetClayColor(UIColor what);
void UIPushColor(UIColor what, u32 color);
void UIPopColor(UIColor what);
void UISetFloat(UIFloat what, f32 value);
f32  UIGetFloat(UIFloat what);
void UIPushFloat(UIFloat what, f32 value);
void UIPushFloatAdd(UIFloat what, f32 value);
void UIPopFloat(UIFloat what);
bool UIFloatStackZero(UIFloat what);

void UIButtonPushColors(u32 hovered, u32 selected, u32 color);
void UIButtonPopColors();

Clay_Color UIPanelColor(void);

bool   UITextArea(const char* label, float2 pos, char* buffer, u32 capacity, float2 size);
// outDragDelta, when non-null, receives this frame's shift+drag pixel delta while
// UITextAreaFlags_NumericDrag is set (0 otherwise); callers not scrubbing pass NULL
bool   UITextAreaFlags(const char* label, float2 pos, char* buffer, u32 capacity, float2 size, u32 flags, f32* outDragDelta);
// keyboard focus of the text areas. buffer based calls need UITextAreaFlags_StableID
bool   UITextFocused(const char* buffer);      // NULL: any text area has the focus
void   UITextFocus(const char* buffer);        // caret at the end, keeps it when the buffer is focused already
void   UITextBlur(void);
void   UIRender(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget);
UIImageData UIImageFromTexture(Texture* texture);

Clay_RenderCommandArray UIEndLayout(void);
void UIRenderCommands(Clay_RenderCommandArray* commands);
// fades everything of the layout with minZ <= zIndex <= maxZ, for this frame only
void UISetLayerFade(s16 minZ, s16 maxZ, f32 alpha);
bool UIClicked(void);
bool UIButton(const char* label, Clay_Dimensions size, bool selected);
bool UIButtonID(const char* labelS, s32 id, Clay_Dimensions size, bool selected);
bool UIButtonFlags(const char* label, Clay_Dimensions size, bool selected, u32 flags);
bool UIButtonFlagsID(const char* labelS, s32 index, Clay_Dimensions size, bool selected, u32 flags);
bool UICheckbox(const char* label, bool* value);
bool UICheckboxID(const char* labelS, s32 index, bool* value);
bool UICheckboxS32(const char* label, s32* value);
bool UICheckboxS32ID(const char* label, s32 id, s32* value);
void UIProgressBar(const char* label, f32 value01);
bool UISliderFloat(const char* label, f32* value, f32 minValue, f32 maxValue);
bool UISliderFloatID(const char* labelS, s32 index, f32* value, f32 minValue, f32 maxValue);
bool UISliderFloatValue(const char* label, f32* value, f32 minValue, f32 maxValue, int decimals);
bool UISliderFloatValueId(const char* labelS, s32 index, f32* value, f32 minValue, f32 maxValue, int decimals);

bool UIEditInt(const char* label, f32* value, s32 minValue, s32 maxValue);
bool UIEditFloat(const char* label, f32* value, f32 minValue, f32 maxValue, f32 step, int decimals);
bool UIEditIntID(const char* labelS, int index, f32* value, s32 minValue, s32 maxValue);
bool UIEditFloatID(const char* labelS, int index, f32* value, f32 minValue, f32 maxValue, f32 step, int decimals);
// bool UIEditFloatInstancedIndexedIndirect(); // lololololololol

// multi component numeric edit rows for vectors, 1..4 text boxes side by side.
// out: true when any component changed
bool UIEditFloatN(const char* label, f32* values, u32 numComponents, f32 minValue, f32 maxValue, int decimals);
bool UIEditIntN(const char* label, s32* values, u32 numComponents, s32 minValue, s32 maxValue);
bool UIEditFloatNID(const char* label, s32 index, f32* values, u32 numComponents, f32 minValue, f32 maxValue, int decimals);
bool UIEditIntNID(const char* label, s32 index, s32* values, u32 numComponents, s32 minValue, s32 maxValue);

// color swatch row that opens a floating hsv picker (sv field, hue bar, rgb boxes).
// rgb is 3 floats 0..1. out: true while the color is being edited
bool UIColorEdit3(const char* label, f32* rgb);

// wraps a null terminated c string, the string must stay alive until UIEndLayout
Clay_String UIStr(const char* chars);
Clay_String UIStrLn(const char* chars, s32 ln);

void UISectionHeader(const char* title);
void UIText(const char* text);
void UITextU32(const char* label, u32 value);
void UIDivider(Clay_ElementId id);
void UISpacing(Clay_ElementId id, f32 pixels);
void UIReadonlyRow(Clay_ElementId id, const char* label, const char* value);

const char* UIFmtF (f32  v, s32 decimals);
const char* UIFmtV3(f32* x, s32 decimals);

// vertical scrollable panel, height <= 0 grows to fill the remaining space.
// must be evaluated inside the CLAY() macro of the panel element, the scroll
// offset binds to the element that is open at call time.
// warning: inside a window content (itself a clip element) grow inflates to the
// panel's own content and scrolling breaks, use UIWindowRemainingHeight instead
Clay_ElementDeclaration UIScrollPanelDeclaration(f32 height, u16 childGap);

// one tree row at the given indent depth, the open state is owned by the caller:
//   open[i] ^= UITreeNode(id, label, depth, flags, open[i], &selected);
// out: true when the expand arrow was clicked. outSelected (optional) reports a
// click on the row body for selection
bool UITreeNode(Clay_ElementId id, Clay_String label, u32 depth, u32 flags, bool open, bool* outSelected);

// full width section header, the open state is owned by the caller.
// out: true when clicked, flip your open flag with it
bool UICollapsingHeader(Clay_ElementId id, Clay_String label, bool open);

// labeled selection box that opens a floating option list under it, only one
// dropdown is open at a time. options must outlive the frame.
// out: true when the selection changed
bool UIDropdown(const char* labelS, const char** options, u32 numOptions, u32* selectedIndex);
bool UIDropdownID(const char* labelS, s32 index, const char** options, u32 numOptions, u32* selectedIndex);

typedef struct UIMenuItem_ { const char* label; bool checked; } UIMenuItem;

// a button that drops a checklist menu. each click toggles an item and the menu stays open
// (only one menu button is open at a time). returns the index clicked this frame, or -1; the
// caller updates its own state and item->checked for the highlight shown next frame.
s32  UIMenuButton(Clay_ElementId id, Clay_String label, Clay_Dimensions size, const UIMenuItem* items, u32 count);
bool UIMenuButtonIsOpen(Clay_ElementId id);

u64 UIAutoID(const void* ptr);

static inline Clay_Color UIColorToClay(u32 color)
{
    v128u lanes = VeciSrl(VeciSet1(color), VeciSetR(0, 8, 16, 24));
    lanes = VeciAnd(lanes, VeciSet1(0xFFu));
    Clay_Color result;
    VecStore(&result.r, VecI32ToF32(lanes));
    return result;
}

static inline u32 UIPackClayColor(Clay_Color color)
{
    v128f v = VecLoad(&color.r);
    v = VecClamp(v, VecZero(), VecSet1(255.0f));
    v128u i = VecF32ToU32(v);
    i = VeciSll(i, VeciSetR(0, 8, 16, 24));
    i = VeciOr(i, VecSwapHalvesU(i));
    i = VeciOr(i, VecSwapPairsU(i));
    return VeciGetX(i);
}

#if defined(__cplusplus)
}
#endif

#endif
