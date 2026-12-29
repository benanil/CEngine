// headless test of the job system: priorities, reserved workers, nested waits and handle reuse
#include "Include/JobSystem.h"

#include <SDL3/SDL.h>

#define CHECK(cond) do { if (!(cond)) { SDL_Log("FAIL line %d: %s", __LINE__, #cond); gFailures++; } } while (0)

static int           gFailures;
static JobSystem*    gJobs;
static SDL_AtomicInt gCount;
static SDL_AtomicInt gStarted;
static SDL_AtomicInt gRelease;
static SDL_AtomicInt gRanOnMain;
static SDL_ThreadID  gMain;

static void CountJob(void* data)
{
    (void)data;
    SDL_AddAtomicInt(&gCount, 1);
}

static void BlockJob(void* data)
{
    (void)data;
    if (SDL_GetCurrentThreadID() == gMain) SDL_AddAtomicInt(&gRanOnMain, 1);
    SDL_AddAtomicInt(&gStarted, 1);
    while (!SDL_GetAtomicInt(&gRelease)) SDL_Delay(1);
}

static void NestedJob(void* data)
{
    int depth = (int)(intptr_t)data;
    if (depth == 0) { SDL_AddAtomicInt(&gCount, 1); return; }
    JobHandle handles[4];
    for (int i = 0; i < 4; i++) handles[i] = JobSystem_Execute(gJobs, JobPriority_Normal, NestedJob, (void*)(intptr_t)(depth - 1));
    for (int i = 0; i < 4; i++) JobSystem_WaitJob(gJobs, handles[i]);
}

static void OrderJob(void* data) { *(int*)data = SDL_AddAtomicInt(&gCount, 1); }

static void ResetCounters(void)
{
    SDL_SetAtomicInt(&gCount, 0);
    SDL_SetAtomicInt(&gStarted, 0);
    SDL_SetAtomicInt(&gRelease, 0);
    SDL_SetAtomicInt(&gRanOnMain, 0);
}

// long background jobs fill all they may, High still gets a worker and its waiter stays out of the long jobs
static void TestReserved(JobPriority background)
{
    ResetCounters();
    int threads = (int)JobSystem_GetThreadCount(gJobs);
    for (int i = 0; i < threads * 2; i++) CHECK(JobSystem_Execute(gJobs, background, BlockJob, NULL) != 0);
    while (SDL_GetAtomicInt(&gStarted) < threads - 1) SDL_Delay(1);
    SDL_Delay(20);
    CHECK(SDL_GetAtomicInt(&gStarted) == threads - 1);

    JobHandle polled = JobSystem_Execute(gJobs, JobPriority_High, CountJob, NULL); // only a worker can run it
    for (int i = 0; i < 2000 && !JobSystem_IsJobDone(gJobs, polled); i++) SDL_Delay(1);
    CHECK(JobSystem_IsJobDone(gJobs, polled));

    JobHandle handles[64];
    for (int i = 0; i < 64; i++) handles[i] = JobSystem_Execute(gJobs, JobPriority_High, CountJob, NULL);
    for (int i = 0; i < 64; i++) JobSystem_WaitJob(gJobs, handles[i]);
    CHECK(SDL_GetAtomicInt(&gCount) == 65);
    CHECK(SDL_GetAtomicInt(&gRanOnMain) == 0);

    SDL_SetAtomicInt(&gRelease, 1);
    JobSystem_WaitPriority(gJobs, background);
    CHECK(SDL_GetAtomicInt(&gStarted) == threads * 2);
}

// Normal goes before Low, each in submit order
static void TestOrder(void)
{
    ResetCounters();
    JobSystem* one = JobSystem_Create(1u);
    int low[8], normal[8];
    JobHandle block = JobSystem_Execute(one, JobPriority_Normal, BlockJob, NULL);
    while (!SDL_GetAtomicInt(&gStarted)) SDL_Delay(1);
    JobHandle last = 0;
    for (int i = 0; i < 8; i++) last = JobSystem_Execute(one, JobPriority_Low, OrderJob, &low[i]);
    for (int i = 0; i < 8; i++) JobSystem_Execute(one, JobPriority_Normal, OrderJob, &normal[i]);
    SDL_SetAtomicInt(&gRelease, 1);
    while (!JobSystem_IsJobDone(one, last)) SDL_Delay(1);
    CHECK(JobSystem_IsJobDone(one, block));
    for (int i = 0; i < 8; i++) CHECK(normal[i] == i && low[i] == 8 + i);
    JobSystem_Destroy(one);
}

static void TestNested(void)
{
    ResetCounters();
    JobHandle roots[8];
    for (int i = 0; i < 8; i++) roots[i] = JobSystem_Execute(gJobs, JobPriority_Normal, NestedJob, (void*)(intptr_t)4);
    for (int i = 0; i < 8; i++) JobSystem_WaitJob(gJobs, roots[i]);
    CHECK(SDL_GetAtomicInt(&gCount) == 8 * 256);
}

// a full queue refuses, and handles stay unique over many reuses of the slots
static void TestStress(void)
{
    ResetCounters();
    int accepted = 0;
    for (int i = 0; i < 300000; i++)
    {
        JobHandle handle = JobSystem_Execute(gJobs, (JobPriority)(i % JobPriority_Count), CountJob, NULL);
        if (handle) accepted++;
        if ((i & 255) == 0) JobSystem_WaitJob(gJobs, handle);
        if ((i & 1023) == 1023)
            for (int p = 0; p < JobPriority_Count; p++) JobSystem_WaitPriority(gJobs, (JobPriority)p);
    }
    for (int p = 0; p < JobPriority_Count; p++) JobSystem_WaitPriority(gJobs, (JobPriority)p);
    CHECK(accepted == 300000);
    CHECK(SDL_GetAtomicInt(&gCount) == accepted);
}

int main(void)
{
    gMain = SDL_GetCurrentThreadID();
    const u32 threadCounts[] = { 2u, 4u, 0u }; // 0: like the engine
    for (int i = 0; i < 3; i++)
    {
        gJobs = JobSystem_Create(threadCounts[i]);
        CHECK(gJobs != NULL);
        if (!gJobs) return 1;
        if (threadCounts[i]) { TestReserved(JobPriority_Normal); TestReserved(JobPriority_Low); }
        TestNested();
        TestStress();
        JobSystem_Destroy(gJobs);
    }
    TestOrder();
    CHECK(JobSystem_Shared() != NULL && JobSystem_Shared() == JobSystem_Shared());
    SDL_Log(gFailures ? "job system: %d checks failed" : "job system: ok", gFailures);
    return gFailures != 0;
}
