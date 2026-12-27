#include "Include/JobSystem.h"
#include "Include/Platform.h"

#include <SDL3/SDL_atomic.h>
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_thread.h>

#define JOB_SYSTEM_MAX_THREADS    64u
#define JOB_SYSTEM_QUEUE_CAPACITY 2048u
// every queued job of every priority plus the running ones, so a handle is always free when a queue has room.
// a waiting thread can run a job inside a job, hence more than one running job a thread
#define JOB_SYSTEM_HANDLE_SLOTS   (JOB_SYSTEM_QUEUE_CAPACITY * JobPriority_Count + JOB_SYSTEM_MAX_THREADS * 16u)
#define JOB_SYSTEM_HANDLE_INDEX_MASK 0xFFFFu
#define JOB_SYSTEM_HANDLE_GENERATION_SHIFT 16u

STATIC_ASSERT(JOB_SYSTEM_HANDLE_SLOTS < JOB_SYSTEM_HANDLE_INDEX_MASK, "job handles have 16 bits for the slot");

typedef struct JobSystemTask_
{
    JobSystemFn fn;
    void*       userData;
    JobHandle   handle;
} JobSystemTask;

typedef struct JobSystemQueue_
{
    JobSystemTask tasks[JOB_SYSTEM_QUEUE_CAPACITY];
    u32 head;
    u32 count;
    u32 unfinished; // queued + running
} JobSystemQueue;

// the job of the slot, 0 when it is free. written under the mutex, read without it by JobSystem_IsJobDone
typedef struct JobSystemHandleSlot_
{
    SDL_AtomicU32 active;
    u16 generation;
    u16 priority;
} JobSystemHandleSlot;

struct JobSystem_
{
    // one mutex for everything: jobs are chunk builds, load ranges and solver tasks, few enough to not fight over it
    SDL_Mutex*          mutex;
    SDL_Condition*      workAdded;
    SDL_Condition*      jobFinished;
    JobSystemQueue      queues[JobPriority_Count];
    JobSystemHandleSlot handleSlots[JOB_SYSTEM_HANDLE_SLOTS];
    SDL_Thread*         threads[JOB_SYSTEM_MAX_THREADS];
    u32  nextHandleSlot;
    u32  threadCount;
    u32  numBackground; // workers inside a Normal or Low job
    u32  maxBackground;
    bool alive;
};

static JobSystem*    sShared;
static SDL_InitState sSharedInit;

static JobHandle JobSystem_AllocHandle(JobSystem* jobs, JobPriority priority)
{
    for (u32 i = 0u; i < JOB_SYSTEM_HANDLE_SLOTS; i++)
    {
        u32 slotIndex = jobs->nextHandleSlot;
        jobs->nextHandleSlot = (slotIndex + 1u) % JOB_SYSTEM_HANDLE_SLOTS;
        JobSystemHandleSlot* slot = &jobs->handleSlots[slotIndex];
        if (SDL_GetAtomicU32(&slot->active) != 0u) continue;

        slot->generation++;
        slot->priority = (u16)priority;
        u32 handle = ((u32)slot->generation << JOB_SYSTEM_HANDLE_GENERATION_SHIFT) | (slotIndex + 1u);
        SDL_SetAtomicU32(&slot->active, handle);
        return (JobHandle)handle;
    }
    return 0;
}

// NULL when the job is done or the handle was never valid
static JobSystemHandleSlot* JobSystem_ActiveSlot(const JobSystem* jobs, JobHandle handle)
{
    if (!jobs || handle == 0) return NULL;
    u32 slotIndex = ((u32)handle & JOB_SYSTEM_HANDLE_INDEX_MASK) - 1u;
    if (slotIndex >= JOB_SYSTEM_HANDLE_SLOTS) return NULL;
    JobSystemHandleSlot* slot = (JobSystemHandleSlot*)&jobs->handleSlots[slotIndex];
    return SDL_GetAtomicU32(&slot->active) == (u32)handle ? slot : NULL;
}

// first in, first out: box3d wants its first solver task to start first. the mutex is held
static bool JobSystem_Pop(JobSystem* jobs, JobPriority priority, JobSystemTask* task)
{
    JobSystemQueue* queue = &jobs->queues[priority];
    if (queue->count == 0u) return false;
    *task = queue->tasks[queue->head];
    queue->head = (queue->head + 1u) % JOB_SYSTEM_QUEUE_CAPACITY;
    queue->count--;
    return true;
}

// the mutex is held, it is released while the job runs
static void JobSystem_Run(JobSystem* jobs, JobPriority priority, const JobSystemTask* task)
{
    SDL_UnlockMutex(jobs->mutex);
    task->fn(task->userData);
    SDL_LockMutex(jobs->mutex);

    SDL_SetAtomicU32(&JobSystem_ActiveSlot(jobs, task->handle)->active, 0u);
    jobs->queues[priority].unfinished--;
    SDL_BroadcastCondition(jobs->jobFinished);
}

static int JobSystemThreadMain(void* userData)
{
    JobSystem* jobs = (JobSystem*)userData;
    JobSystemTask task;

    SDL_LockMutex(jobs->mutex);
    while (jobs->alive)
    {
        if (JobSystem_Pop(jobs, JobPriority_High, &task))
        {
            JobSystem_Run(jobs, JobPriority_High, &task);
            continue;
        }

        // at the limit a wake up is not lost: the background workers look at the queues again when they finish
        bool ran = false;
        for (u32 priority = JobPriority_Normal; priority < JobPriority_Count && jobs->numBackground < jobs->maxBackground; priority++)
        {
            if (!JobSystem_Pop(jobs, (JobPriority)priority, &task)) continue;
            jobs->numBackground++;
            JobSystem_Run(jobs, (JobPriority)priority, &task);
            jobs->numBackground--;
            ran = true;
            break; // from the top, High may have work again
        }
        if (!ran) SDL_WaitCondition(jobs->workAdded, jobs->mutex);
    }
    SDL_UnlockMutex(jobs->mutex);
    return 0;
}

JobHandle JobSystem_Execute(JobSystem* jobs, JobPriority priority, JobSystemFn fn, void* userData)
{
    if (!jobs || !fn || (u32)priority >= JobPriority_Count) {
        AX_WARN("job execute invalid arguments");
        return 0;
    }

    JobHandle handle = 0;
    SDL_LockMutex(jobs->mutex);
    JobSystemQueue* queue = &jobs->queues[priority];
    if (jobs->alive && queue->count < JOB_SYSTEM_QUEUE_CAPACITY)
        handle = JobSystem_AllocHandle(jobs, priority);
    if (handle != 0)
    {
        u32 tail = (queue->head + queue->count) % JOB_SYSTEM_QUEUE_CAPACITY;
        queue->tasks[tail] = (JobSystemTask){ fn, userData, handle };
        queue->count++;
        queue->unfinished++;
        SDL_SignalCondition(jobs->workAdded);
    }
    SDL_UnlockMutex(jobs->mutex);

    if (handle == 0) AX_WARN("job queue %d is full or shutting down", (int)priority);
    return handle;
}

void JobSystem_WaitJob(JobSystem* jobs, JobHandle handle)
{
    if (!JobSystem_ActiveSlot(jobs, handle)) return;

    JobSystemTask task;
    SDL_LockMutex(jobs->mutex);
    for (;;)
    {
        const JobSystemHandleSlot* slot = JobSystem_ActiveSlot(jobs, handle);
        if (!slot) break;
        JobPriority priority = (JobPriority)slot->priority;
        // nothing queued: the job is already running on another thread
        if (JobSystem_Pop(jobs, priority, &task)) JobSystem_Run(jobs, priority, &task);
        else SDL_WaitCondition(jobs->jobFinished, jobs->mutex);
    }
    SDL_UnlockMutex(jobs->mutex);
}

s32 JobSystem_IsJobDone(const JobSystem* jobs, JobHandle handle)
{
    return JobSystem_ActiveSlot(jobs, handle) == NULL;
}

void JobSystem_WaitPriority(JobSystem* jobs, JobPriority priority)
{
    if (!jobs) return;

    JobSystemTask task;
    SDL_LockMutex(jobs->mutex);
    while (jobs->queues[priority].unfinished > 0u)
    {
        if (JobSystem_Pop(jobs, priority, &task)) JobSystem_Run(jobs, priority, &task);
        else SDL_WaitCondition(jobs->jobFinished, jobs->mutex);
    }
    SDL_UnlockMutex(jobs->mutex);
}

u32 JobSystem_GetThreadCount(const JobSystem* jobs)
{
    return jobs ? jobs->threadCount : 0u;
}

JobSystem* JobSystem_Create(u32 threadCount)
{
    if (threadCount == 0u) threadCount = (u32)Maxs32(SDL_GetNumLogicalCPUCores() - 1, 1);
    threadCount = Minu32(threadCount, JOB_SYSTEM_MAX_THREADS);
#ifdef IS_WEB
    // web threads come from a fixed pthread pool (AX_WEB_THREADS) shared with Async, audio and SDL. a spawn past
    // the pool needs the main thread to yield, which never happens
    threadCount = Minu32(threadCount, 6u);
#endif

    JobSystem* jobs = (JobSystem*)SDL_calloc(1, sizeof(JobSystem));
    if (!jobs) { AX_WARN("job alloc fail"); return NULL; }

    jobs->mutex       = SDL_CreateMutex();
    jobs->workAdded   = SDL_CreateCondition();
    jobs->jobFinished = SDL_CreateCondition();
    jobs->alive       = true;
    if (!jobs->mutex || !jobs->workAdded || !jobs->jobFinished)
    {
        AX_WARN("job system synchronization allocation failed: %s", SDL_GetError());
        JobSystem_Destroy(jobs);
        return NULL;
    }

    SDL_LockMutex(jobs->mutex); // the workers start with the final counts
    for (u32 i = 0u; i < threadCount; i++)
    {
        SDL_Thread* thread = SDL_CreateThread(JobSystemThreadMain, "JobSystem", jobs);
        if (thread) jobs->threads[jobs->threadCount++] = thread;
        else AX_WARN("job worker thread creation failed: %s", SDL_GetError());
    }
    u32 reserved = jobs->threadCount > 1u ? Maxu32(jobs->threadCount / 8u, 1u) : 0u;
    jobs->maxBackground = jobs->threadCount - reserved;
    SDL_UnlockMutex(jobs->mutex);

    if (jobs->threadCount == 0u) // jobs that are only polled would never run
    {
        JobSystem_Destroy(jobs);
        return NULL;
    }
    return jobs;
}

JobSystem* JobSystem_Shared(void)
{
    if (SDL_ShouldInit(&sSharedInit))
    {
        sShared = JobSystem_Create(0u);
        if (!sShared) AX_WARN("the shared job system could not be made");
        SDL_SetInitialized(&sSharedInit, true);
    }
    return sShared;
}

void JobSystem_Destroy(JobSystem* jobs)
{
    if (!jobs) return;

    if (jobs->threadCount > 0u)
    {
        SDL_LockMutex(jobs->mutex);
        jobs->alive = false;
        SDL_BroadcastCondition(jobs->workAdded);
        SDL_UnlockMutex(jobs->mutex);
        for (u32 i = 0u; i < jobs->threadCount; i++) SDL_WaitThread(jobs->threads[i], NULL);
    }

    if (jobs->jobFinished) SDL_DestroyCondition(jobs->jobFinished);
    if (jobs->workAdded)   SDL_DestroyCondition(jobs->workAdded);
    if (jobs->mutex)       SDL_DestroyMutex(jobs->mutex);
    SDL_free(jobs);
}
