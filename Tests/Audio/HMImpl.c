#include "Include/Memory.h"
#include <SDL3/SDL_stdinc.h>
#define HMRealloc(mem, size) ReAllocTLSF(mem, size)
#define HMFree(mem) DeAllocTLSF(mem)
#define HMMemset(mem, val, size) SDL_memset(mem, val, size)
#define HMMemcpy(mem, src, size) SDL_memcpy(mem, src, size)
#define HM_HASHMAP_IMPLEMENTATION
#include "Include/DataStructures/HashMap.h"

// UI stubs, Platform.c calls into drag and drop
#include "Include/DragDrop.h"
void DragDrop_OSFile(const char* path) { (void)path; }
void DragDrop_OSPosition(f32 x, f32 y) { (void)x; (void)y; }
void DragDrop_OSComplete(void) {}
bool DragDrop_MouseOverride(f32* x, f32* y) { (void)x; (void)y; return false; }
