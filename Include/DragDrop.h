// drag and drop of files: from inside the ui (a source calls DragDrop_Press) and from the os file manager.
// a target asks once a frame whether a payload was released over it
#ifndef CENGINE_DRAG_DROP_H
#define CENGINE_DRAG_DROP_H

#include "Common.h"
#include "Extern/clay/clay.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define DRAG_MAX_PATHS 64u
#define DRAG_PATH_SIZE 512u

// the left button went down on something draggable: it becomes a drag once the mouse moves
void DragDrop_Press(const char* const* paths, u32 count);
// a payload is being dragged, or was released this frame
bool DragDrop_Active(void);
u32  DragDrop_Count(void);
const char* DragDrop_Path(u32 index);
// first path ending in one of the ';' separated extensions, NULL when there is none. NULL accepts any
const char* DragDrop_Find(const char* extensions);

// inside a window, for one of its elements: a payload that fits hangs over it, draw it highlighted
bool DragDrop_Hovering(Clay_ElementId element, const char* extensions);
// a fitting payload was released over the element: returns its first fitting path, else NULL. taken once
const char* DragDrop_Accept(Clay_ElementId element, const char* extensions);
// for targets that are not ui elements (the 3d scene): released this frame and not taken yet. the caller
// has checked that the mouse is over it
const char* DragDrop_Take(const char* extensions);

// relative to the working directory when the file is under it, so references move with the project
void DragDrop_ProjectPath(const char* path, char* out, u32 capacity);

// --- the engine's side ---
// os drop events, from the platform event loop
void DragDrop_OSFile(const char* path);
void DragDrop_OSPosition(f32 x, f32 y); // window coordinates
void DragDrop_OSComplete(void);
// true on the frame os files arrive: the mouse state is stale then, this is where they were dropped
bool DragDrop_MouseOverride(f32* x, f32* y);
// once a frame before the ui is built, and after it (draws the dragged label)
void DragDrop_BeginFrame(void);
void DragDrop_DrawGhost(f32 mouseX, f32 mouseY);

#if defined(__cplusplus)
}
#endif

#endif // CENGINE_DRAG_DROP_H
