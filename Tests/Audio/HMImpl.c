#include "Include/Memory.h"
#include <SDL3/SDL_stdinc.h>
#define HMRealloc(mem, size) ReAllocTLSF(mem, size)
#define HMFree(mem) DeAllocTLSF(mem)
#define HMMemset(mem, val, size) SDL_memset(mem, val, size)
#define HMMemcpy(mem, src, size) SDL_memcpy(mem, src, size)
#define HM_HASHMAP_IMPLEMENTATION
#include "Include/DataStructures/HashMap.h"
