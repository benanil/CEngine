// growth of the tlsf heap and the arenas once their budget is used up. built with a 16 MB heap budget
#include "Include/Memory.h"
#include "Include/Platform.h"
#include <SDL3/SDL_thread.h>

#define MB (1024ull * 1024ull)
#define CHECK(cond) do { if (!(cond)) { SDL_Log("FAIL line %d: %s", __LINE__, #cond); gFailures++; } } while (0)

static u32 gFailures;

// Platform.c passes drag and drop on to the ui, which is not part of this test
void DragDrop_OSFile(const char* path)       { (void)path; }
void DragDrop_OSPosition(f32 x, f32 y)       { (void)x; (void)y; }
void DragDrop_OSComplete(void)               {}
bool DragDrop_MouseOverride(f32* x, f32* y)  { (void)x; (void)y; return false; }

static int SDLCALL AllocThread(void* userData)
{
    u8** blocks = (u8**)userData;
    for (u32 i = 0; i < 64u; i++)
    {
        blocks[i] = (u8*)AllocTLSF(MB);
        if (blocks[i]) SDL_memset(blocks[i], (int)i, MB);
    }
    return 0;
}

static void TestHeap(void)
{
    MemoryGrowEvent events[MEMORY_MAX_GROW_EVENTS];
    MemoryStats start = MemoryGetStats();
    CHECK(start.numGrows == 0u && start.heapSize == 16u * MB);

    u8* small = (u8*)AllocTLSF(8u * MB);
    CHECK(((uintptr_t)small & 15u) == 0u);
    CHECK(MemoryTakeGrowEvents(events) == 0u);
    for (u32 i = 0; i < 8u * MB; i += 4096u) small[i] = (u8)(i >> 12);

    small = (u8*)ReAllocTLSF(small, 40u * MB); // does not fit, moves into the new pool
    CHECK(small != NULL);
    bool kept = true;
    for (u32 i = 0; i < 8u * MB; i += 4096u) kept &= small[i] == (u8)(i >> 12);
    CHECK(kept);
    CHECK(MemoryTakeGrowEvents(events) == 1u && events[0].requested == 40u * MB);
    CHECK(events[0].newSize - events[0].oldSize == TLSF_GROW_SIZE);
#ifdef PLATFORM_WINDOWS
    CHECK(events[0].numFrames > 0u);
#endif

    u8* big = (u8*)AllocAligned(600u * MB, 4096u); // bigger than one grow step
    CHECK(big && ((uintptr_t)big & 4095u) == 0u);
    if (big) big[0] = big[600u * MB - 1u] = 1u;
    CHECK(MemoryTakeGrowEvents(events) == 1u);

    FreeAligned(big);
    DeAllocTLSF(small);
    CHECK(MemoryGetStats().heapUsed == start.heapUsed);
    CHECK(MemoryGetStats().heapPeak >= 600u * MB);

    static u8* blocks[4][64];
    SDL_Thread* threads[4];
    for (u32 t = 0; t < 4u; t++) threads[t] = SDL_CreateThread(AllocThread, "alloc", blocks[t]);
    for (u32 t = 0; t < 4u; t++) SDL_WaitThread(threads[t], NULL);
    bool valid = true;
    for (u32 t = 0; t < 4u; t++)
        for (u32 i = 0; i < 64u; i++)
        {
            valid &= blocks[t][i] && blocks[t][i][0] == i && blocks[t][i][MB - 1u] == i;
            DeAllocTLSF(blocks[t][i]);
        }
    CHECK(valid);
    CHECK(MemoryGetStats().heapUsed == start.heapUsed);
}

#ifdef PLATFORM_WINDOWS // arenas only grow there
static void TestArenas(void)
{
    MemoryGrowEvent events[MEMORY_MAX_GROW_EVENTS];
    MemoryTakeGrowEvents(events);

    u8* first = (u8*)ArenaPushGlobal(20u * MB);
    first[0] = 7u;
    u8* second = (u8*)ArenaPushGlobal(20u * MB); // over the 32 MB budget
    CHECK(second == first + 20u * MB && first[0] == 7u);
    second[20u * MB - 1u] = 1u;
    CHECK(MemoryTakeGrowEvents(events) == 1u && events[0].newSize == 64u * MB);
    ArenaPopGlobal(20u * MB);
    ArenaPopGlobal(20u * MB);
    CHECK(MemoryGetStats().arenaUsed == 0u && MemoryGetStats().arenaPeak == 40u * MB);

    Arena arena;
    ArenaInit(&arena, MB);
    u8* a = (u8*)ArenaAlloc(&arena, MB);
    u8* b = (u8*)ArenaAllocZero(&arena, 100u * MB);
    CHECK(b == a + MB && MemoryTakeGrowEvents(events) == 1u);
    ArenaFree(&arena);
}
#endif

int main(int argc, char* argv[])
{
    InitGlobalArena();
    PlatformInit();
    TestHeap();
#ifdef PLATFORM_WINDOWS
    TestArenas();
#endif
    if (argc > 1) // any argument: look at the message box
    {
        ArenaPushGlobal(200u * MB);
        PlatformShowMemoryGrowth();
    }
    (void)argv;
    SDL_Log("MemoryTests: %u failures", gFailures);
    return gFailures ? 1 : 0;
}
