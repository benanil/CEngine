#ifndef MEMORY_INCLUDED
#define MEMORY_INCLUDED

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifndef TLSF_MEMORY_SIZE
    #if defined(__ANDROID__)
        // phones kill the app well below desktop budgets, the gameplay scene stays under 1GB
        #define TLSF_MEMORY_SIZE (1024ull * 1024ull * 1024ull)
    #elif defined(IS_WEB)
        // the web scene peaks at ~325MB (MemoryLogUsage), phones kill a tab well before the 1.9GB a 1GB pool gave
        #define TLSF_MEMORY_SIZE (512ull * 1024ull * 1024ull)
    #else
        #define TLSF_MEMORY_SIZE (2048ull * 1024ull * 1024ull)
    #endif
#endif

#ifndef ARENA_MEMORY_SIZE
    // small transient work only: what grows with content (mesh baking, saves, textures) is allocated from TLSF.
    // measured peak of a desktop game load: 8 MB of bone matrices or 6 MB of particle zeros and a few MB of tree generation
    #define ARENA_MEMORY_SIZE (32 * 1024 * 1024) /* 32 mb */
#endif

// the sizes above are budgets, not limits: what does not fit grows, is logged and shown in a message box
// (PlatformShowMemoryGrowth, release builds too) so the budget can be raised. tlsf gets another pool of this size
// (or bigger for a big request). arenas are bump pointers that must stay in one piece: on windows they reserve
// ARENA_RESERVE_SIZE of address space and commit more of it, elsewhere they can't grow
#ifndef TLSF_GROW_SIZE
    #if defined(__ANDROID__) || defined(IS_WEB)
        #define TLSF_GROW_SIZE (64ull * 1024ull * 1024ull)
    #else
        #define TLSF_GROW_SIZE (256ull * 1024ull * 1024ull)
    #endif
#endif
#define TLSF_MAX_GROWS     32u // a leak fails at some point instead of eating the whole machine
#define ARENA_GROW_SIZE    (32ull * 1024ull * 1024ull)
#define ARENA_RESERVE_SIZE (1024ull * 1024ull * 1024ull)

#ifndef DEFAULT_ALIGN
    #define DEFAULT_ALIGN (2 * sizeof(void*))
#endif

#define DEFER(_end_) for(int (_defer_##__LINE__) = 0; (_defer_##__LINE__) < 1; (_defer_##__LINE__)++, _end_)

#if defined(__cplusplus)
extern "C" {
#endif

typedef struct Arena_ {
    char*  buf;
    size_t buffLen;
    size_t currOffset;
    size_t reserved; // address space buffLen can grow into, 0: fixed size
    size_t peak;     // highest currOffset so far
} Arena;

typedef struct ArenaMark_ {
    size_t offset;
} ArenaMark;

// Per-import bump buffer; allocations larger than what's left spill to TLSF instead of forcing a
// huge fixed arena. Sized so the common small import/bake scratch never spills.
#ifndef ARENA_SCRATCH_SIZE
    #define ARENA_SCRATCH_SIZE (32 * 1024 * 1024) /* 32 mb */
#endif
// Max simultaneously-live TLSF spill allocations. Bounded by code nesting depth (a handful), not by
// data size, so a small fixed count is safe.
#define ARENA_SCRATCH_MAX_SPILLS 24

typedef struct ArenaScratchSpill_ {
    size_t offset;   // bump offset when this spill was made; lets pop/restore tell spill from bump
    void*  ptr;      // TLSF allocation
} ArenaScratchSpill;

// A scratch arena that temporarily replaces the calling thread's "current" arena (the one
// ArenaPushGlobal/ArenaPopGlobal operate on). Small bump buffer + TLSF spill. Lives on the caller's stack.
typedef struct ArenaScratch_ {
    struct ArenaScratch_* previous;
    const char* name;
    char*    buf;
    size_t   buffLen;
    size_t   currOffset;
    uint32_t spillCount;
    ArenaScratchSpill spills[ARENA_SCRATCH_MAX_SPILLS];
} ArenaScratch;

typedef struct FixedFragment_ {
    struct FixedFragment_* next;
    char*  ptr;
    size_t size;
} FixedFragment;

typedef struct FixedPow2Allocator_ {
    size_t         currentCapacity;
    FixedFragment* base;
    FixedFragment* current;
} Pow2Allocator;

typedef struct RangeU32_
{
    uint32_t offset;
    uint32_t count;
} RangeU32;

typedef struct RangeAllocator_
{
    RangeU32* freeRanges;
    uint32_t  numFreeRanges;
    uint32_t  maxFreeRanges;
    uint32_t  watermark;
    uint32_t  capacity;
} RangeAllocator;

extern Arena GlobalArena;

uint64_t  AlignAddress(uint64_t addr, uint64_t align);
void*     AlignPointer(void* ptr, uint64_t align);
void*     AllocAligned(uint64_t bytes, uint64_t align);
void*     OSAllocAligned(uint64_t bytes, uint64_t align);
void      OSFreeAligned(void* pMem, size_t size);
void      FreeAligned(void* pMem);

void      ArenaInit(Arena* a, size_t backing_buffer_length);
void      ArenaFree(Arena* a);
void      ArenaReset(Arena* a);
void*     ArenaAllocAlign(Arena* a, size_t size, size_t align);
void      ArenaPopAligned(Arena* a, void* ptr, size_t size, size_t align);
void*     ArenaAlloc(Arena* a, size_t size);
void*     ArenaAllocZero(Arena* a, size_t size);
size_t    ArenaRemaining(Arena* a);
ArenaMark ArenaSave(Arena* a);
void      ArenaRestore(Arena* a, ArenaMark mark);

void      InitGlobalArena();
Arena*    GetGlobalArena();
void*     ArenaPushGlobal(uint64_t size);
void      ArenaPopGlobal(uint64_t size);

// Installs a fresh TLSF-backed scratch arena as the calling thread's current arena: every
// ArenaPushGlobal/ArenaPopGlobal until the matching ArenaEndScratch comes from it instead of
// the shared GlobalArena. This lets a worker thread run the import/bake scratch allocations
// without racing the main thread's GlobalArena. Nestable. out: false on allocation failure
// (current arena is left unchanged).
bool      ArenaBeginScratch(ArenaScratch* scratch, size_t size, const char* name);
void      ArenaEndScratch(ArenaScratch* scratch);
bool      ArenaScratchCreate(ArenaScratch* scratch, size_t size, const char* name);
void      ArenaScratchDestroy(ArenaScratch* scratch);
void      ArenaScratchBegin(ArenaScratch* scratch);
void      ArenaScratchEnd(ArenaScratch* scratch);
uint64_t  ArenaRemainingCurrent(void);
uint64_t  ArenaGetCurrentOffset(void);
void      ArenaSetCurrentOffset(size_t offset);

size_t OSGetPageSize(void);
size_t OSRoundToPage(size_t size);
void*  OSAlloc(size_t size);
int    OSFree(void *ptr, size_t size);

#define ArenaStruct(arena, type)     ((type*)ArenaAllocAlign(arena, sizeof(type), _Alignof(type)))
#define ArenaArray(arena, type, cnt) ((type*)ArenaAllocAlign(arena, sizeof(type) * (cnt), _Alignof(type)))
#define ArenaAllocGlobal(cnt)        (ArenaAllocAlign(&GlobalArena, (cnt), DEFAULT_ALIGN))

// logs how much of the TLSF pool is in use (and on web how much malloc holds), to size the memory budgets
void  MemoryLogUsage(const char* when);

typedef struct MemoryStats_ {
    size_t   heapUsed, heapPeak, heapSize; // tlsf, all pools
    size_t   arenaUsed, arenaPeak, arenaSize; // GlobalArena
    size_t   grownBytes; // added to the budgets since the start, every allocator
    uint32_t numGrows;
} MemoryStats;

MemoryStats MemoryGetStats(void);

#define MEMORY_GROW_FRAMES     12
#define MEMORY_MAX_GROW_EVENTS 8

typedef struct MemoryGrowEvent_ {
    const char* name;      // allocator that ran out
    size_t      requested; // the allocation that did not fit
    size_t      oldSize, newSize;
    uint32_t    numFrames;
    void*       frames[MEMORY_GROW_FRAMES]; // return addresses, windows only
} MemoryGrowEvent;

// moves the growths since the last call to events (MEMORY_MAX_GROW_EVENTS of them), returns how many. any thread
uint32_t MemoryTakeGrowEvents(MemoryGrowEvent* events);

void* AllocTLSF(size_t size);
void* CAllocTLSF(size_t size);
void* CDAllocTLSF(size_t size);

#define AllocTLSFArray(Type, Cnt) ((Type*)AllocTLSF((Cnt) * sizeof(Type)))
#define CAllocTLSFArray(Type, Cnt) ((Type*)CAllocTLSF((Cnt) * sizeof(Type)))

void* ReAllocTLSF(void* ptr, size_t size);
void  DeAllocTLSF(void* ptr);
void* AllocZeroTLSF(size_t count, size_t size);

void RangeAlloc_Init(RangeAllocator* alloc, RangeU32* freeRanges, uint32_t maxFreeRanges, uint32_t capacity);
int  RangeAlloc(RangeAllocator* alloc, uint32_t count, uint32_t* outOffset);
void RangeAlloc_Free(RangeAllocator* alloc, uint32_t offset, uint32_t count);

// FixedPow2Allocator
void  Pow2Alloc_Init(Pow2Allocator* alloc, size_t initialSize);
void  Pow2Alloc_CheckFixGrow(Pow2Allocator* alloc, size_t countBytes);
void* Pow2Alloc(Pow2Allocator* alloc, size_t countBytes);
#define Pow2AllocArray(alloc, Type, Cnt) ((Type*)Pow2Alloc(alloc, (Cnt) * sizeof(Type)))
void* Pow2Alloc_Uninitialized(Pow2Allocator* alloc, size_t countBytes);
void  Pow2Alloc_Copy(Pow2Allocator* alloc, const Pow2Allocator* other);
void* Pow2Alloc_TakeOwnership(Pow2Allocator* alloc);
void  Pow2Alloc_Destroy(Pow2Allocator* alloc);
    
#if defined(__cplusplus)
}
#endif
#endif

