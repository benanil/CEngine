// drag and drop of files, see Include/DragDrop.h
#include "Include/DragDrop.h"
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"
#include "Include/FileSystem.h"
#include "Include/Platform.h"
#include "Include/Algorithm.h"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_stdinc.h>

#define DRAG_START_DISTANCE 6.0f

typedef enum DragState_
{
    Drag_Idle,
    Drag_Pressed,  // on a source, not moved far enough yet
    Drag_Dragging,
    Drag_Dropped   // released, targets may take it this frame
} DragState;

typedef struct DragDrop_
{
    u32  state;
    bool taken;
    u32  count;
    f32  startX, startY;
    char paths[DRAG_MAX_PATHS][DRAG_PATH_SIZE];
    // os drop, collected from events until it completes
    u32  osCount;
    bool osReady, osFrame;
    f32  osX, osY;
    char osPaths[DRAG_MAX_PATHS][DRAG_PATH_SIZE];
} DragDrop;

static DragDrop gDrag;

void DragDrop_ProjectPath(const char* path, char* out, u32 capacity)
{
    char normalized[DRAG_PATH_SIZE], base[DRAG_PATH_SIZE];
    NormalizePath(path, normalized, sizeof(normalized));
    char* current = SDL_GetCurrentDirectory();
    NormalizePath(current ? current : "", base, sizeof(base));
    SDL_free(current);
    size_t length = SDL_strlen(base);
    const char* relative = length && SDL_strncasecmp(normalized, base, length) == 0 ? normalized + length : normalized;
    while (*relative == '/' || *relative == '\\') relative++;
    SDL_strlcpy(out, relative, capacity);
}

void DragDrop_Press(const char* const* paths, u32 count)
{
    if (count == 0u || gDrag.state != Drag_Idle) return;
    gDrag.count = Minu32(count, DRAG_MAX_PATHS);
    for (u32 i = 0; i < gDrag.count; i++) SDL_strlcpy(gDrag.paths[i], paths[i], DRAG_PATH_SIZE);
    wGetMouseWindowPos(&gDrag.startX, &gDrag.startY);
    gDrag.taken = false;
    gDrag.state = Drag_Pressed;
}

bool DragDrop_Active(void) { return gDrag.state == Drag_Dragging || gDrag.state == Drag_Dropped; }
u32  DragDrop_Count(void)  { return DragDrop_Active() ? gDrag.count : 0u; }
const char* DragDrop_Path(u32 index) { return index < DragDrop_Count() ? gDrag.paths[index] : NULL; }

static bool HasExtension(const char* path, const char* extensions)
{
    if (!extensions || !extensions[0]) return true;
    size_t pathLength = SDL_strlen(path);
    const char* at = extensions;
    while (*at)
    {
        size_t length = 0;
        while (at[length] && at[length] != ';') length++;
        if (length && pathLength > length && SDL_strncasecmp(path + pathLength - length, at, length) == 0) return true;
        at += length + (at[length] == ';');
    }
    return false;
}

const char* DragDrop_Find(const char* extensions)
{
    for (u32 i = 0; i < DragDrop_Count(); i++)
        if (HasExtension(gDrag.paths[i], extensions)) return gDrag.paths[i];
    return NULL;
}

// the pointer is over the element and no other window covers it there
static bool Over(Clay_ElementId element)
{
    return Clay_PointerOver(element) && UICurrentWindowPointerVisible();
}

bool DragDrop_Hovering(Clay_ElementId element, const char* extensions)
{
    return DragDrop_Active() && !gDrag.taken && DragDrop_Find(extensions) && Over(element);
}

const char* DragDrop_Accept(Clay_ElementId element, const char* extensions)
{
    if (gDrag.state != Drag_Dropped || !Over(element)) return NULL;
    return DragDrop_Take(extensions);
}

const char* DragDrop_Take(const char* extensions)
{
    if (gDrag.state != Drag_Dropped || gDrag.taken) return NULL;
    const char* path = DragDrop_Find(extensions);
    if (path) gDrag.taken = true;
    return path;
}

void DragDrop_OSFile(const char* path)
{
    if (!path || gDrag.osCount >= DRAG_MAX_PATHS) return;
    DragDrop_ProjectPath(path, gDrag.osPaths[gDrag.osCount++], DRAG_PATH_SIZE);
}

void DragDrop_OSPosition(f32 x, f32 y)
{
    gDrag.osX = x;
    gDrag.osY = y;
}

void DragDrop_OSComplete(void) { gDrag.osReady = gDrag.osCount > 0u; }

bool DragDrop_MouseOverride(f32* x, f32* y)
{
    if (!gDrag.osFrame) return false;
    *x = gDrag.osX;
    *y = gDrag.osY;
    return true;
}

void DragDrop_BeginFrame(void)
{
    gDrag.osFrame = false;
    if (gDrag.state == Drag_Dropped) gDrag.state = Drag_Idle;

    if (gDrag.osReady)
    {
        gDrag.count = gDrag.osCount;
        MemCopy(gDrag.paths, gDrag.osPaths, gDrag.count * DRAG_PATH_SIZE);
        gDrag.osCount = 0u;
        gDrag.osReady = false;
        gDrag.osFrame = true;
        gDrag.taken = false;
        gDrag.state = Drag_Dropped;
        return;
    }

    if (gDrag.state == Drag_Idle) return;
    if (GetKeyPressed(SDLK_ESCAPE)) { gDrag.state = Drag_Idle; return; }

    if (gDrag.state == Drag_Pressed)
    {
        f32 x, y;
        wGetMouseWindowPos(&x, &y);
        f32 dx = x - gDrag.startX, dy = y - gDrag.startY;
        if (!GetMouseDown(MouseButton_Left)) gDrag.state = Drag_Idle; // a click
        else if (dx * dx + dy * dy > DRAG_START_DISTANCE * DRAG_START_DISTANCE) gDrag.state = Drag_Dragging;
    }
    if (gDrag.state == Drag_Dragging && !GetMouseDown(MouseButton_Left)) gDrag.state = Drag_Dropped;
}

void DragDrop_DrawGhost(f32 mouseX, f32 mouseY)
{
    if (gDrag.state != Drag_Dragging) return;
    char* text = UIFrameStringAlloc(128u);
    if (!text) return;
    const char* name = GetFileName(gDrag.paths[0]);
    if (gDrag.count > 1u) SDL_snprintf(text, 128u, "%s  +%u", name, gDrag.count - 1u);
    else SDL_snprintf(text, 128u, "%s", name);

    CLAY(CLAY_ID("DragGhost"), {
        .layout = { .padding = { 8, 8, 4, 4 } },
        .backgroundColor = { 45, 45, 45, 235 },
        .cornerRadius = CLAY_CORNER_RADIUS(4.0f),
        .border = { .color = UIGetClayColor(UIColor_SelectedBorder), .width = CLAY_BORDER_OUTSIDE(1) },
        .floating = { .offset = { mouseX + 14.0f, mouseY + 10.0f }, .zIndex = 250, .attachTo = CLAY_ATTACH_TO_ROOT,
                      .pointerCaptureMode = CLAY_POINTER_CAPTURE_MODE_PASSTHROUGH }
    }) {
        CLAY_TEXT(UIStr(text), CLAY_TEXT_CONFIG({ .fontSize = 13, .textColor = UIGetClayColor(UIColor_Text) }));
    }
}
