#include "Include/ParallelFor.h"

#include "Include/JobSystem.h"
#include "Include/Platform.h"

#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_init.h>
#ifdef IS_WEB
#include <SDL3/SDL_timer.h>
#include <emscripten/emscripten.h>
#include <emscripten/threading.h>
#endif

// one pool for every ParallelFor call, made on first use: a thread per range per call cost a thread create and
// join each time. waiting runs other queued ranges (JobSystem_WaitJob), so nested ParallelFor calls can't stall
#define PARALLEL_FOR_MAX_WORKERS 64u

typedef struct ParallelForTask_
{
    ParallelForFn fn;
    void* userData;
    u32 begin;
    u32 end;
} ParallelForTask;

#ifdef IS_WEB
// hands control to the browser once. not emscripten_sleep: browsers stretch its timer to a second while the tab is hidden
EM_ASYNC_JS(void, WebYield, (void), {
    await new Promise((resolve) => {
        const channel = new MessageChannel();
        channel.port1.onmessage = () => { channel.port1.close(); resolve(); };
        channel.port2.postMessage(0);
    });
});

static bool sWebLoading;
static u64  sWebLastYield;

void WebSetLoading(bool loading)
{
    sWebLoading   = loading;
    sWebLastYield = SDL_GetTicks();
}

void WebLoadYield(void)
{
    if (!sWebLoading || !emscripten_is_main_browser_thread()) return;
    u64 now = SDL_GetTicks();
    if (now - sWebLastYield < 16u) return;
    WebYield();
    sWebLastYield = SDL_GetTicks();
}
#endif

static JobSystem*   sPool;
static SDL_InitState sPoolInit;

static JobSystem* ParallelForPool(void)
{
    if (SDL_ShouldInit(&sPoolInit))
    {
        s32 cores = SDL_GetNumLogicalCPUCores();
        sPool = JobSystem_Create(cores > 1 ? (u32)(cores - 1) : 1u, 0u); // the caller runs a range too
        if (!sPool) AX_WARN("ParallelFor pool creation failed, ranges run on the caller");
        SDL_SetInitialized(&sPoolInit, true);
    }
    return sPool;
}

static void ParallelForRun(void* userData)
{
    ParallelForTask* task = (ParallelForTask*)userData;
    task->fn(task->begin, task->end, task->userData);
}

void ParallelFor(u32 itemCount, u32 minItemsPerWorker, ParallelForFn fn, void* userData)
{
    ParallelForTask tasks[PARALLEL_FOR_MAX_WORKERS];
    JobHandle handles[PARALLEL_FOR_MAX_WORKERS];

    if (!fn || itemCount == 0u) return;
    if (minItemsPerWorker == 0u) minItemsPerWorker = 1u;
#ifdef IS_WEB
    // webgpu objects belong to the thread that created the device, the ranges here upload
    // textures and bundles, so they run on the caller. the job systems stay threaded
    for (u32 i = 0; i < itemCount; i++)
    {
        fn(i, i + 1u, userData);
        WebLoadYield();
    }
    return;
#endif

    JobSystem* pool = ParallelForPool();
    u32 workerCount = pool ? JobSystem_GetThreadCount(pool) + 1u : 1u;
    workerCount = Minu32(workerCount, itemCount / minItemsPerWorker);
    workerCount = Minu32(workerCount, PARALLEL_FOR_MAX_WORKERS);
    if (workerCount < 2u)
    {
        fn(0u, itemCount, userData);
        return;
    }

    u32 itemsPerWorker = (itemCount + workerCount - 1u) / workerCount;
    u32 taskCount = 0u;
    for (u32 begin = 0u; begin < itemCount; begin += itemsPerWorker)
    {
        tasks[taskCount] = (ParallelForTask){ fn, userData, begin, Minu32(begin + itemsPerWorker, itemCount) };
        taskCount++;
    }

    for (u32 i = 1u; i < taskCount; i++)
    {
        handles[i] = JobSystem_Execute(pool, ParallelForRun, &tasks[i]);
        if (handles[i] == 0) ParallelForRun(&tasks[i]); // queues full
    }
    ParallelForRun(&tasks[0]);
    for (u32 i = 1u; i < taskCount; i++)
        JobSystem_WaitJob(pool, handles[i]);
}
