#ifndef JOB_SYSTEM_H
#define JOB_SYSTEM_H

#include "Common.h"

#if defined(__cplusplus)
extern "C" {
#endif

typedef s32 JobHandle;
typedef void (*JobSystemFn)(void* userData);

// Opaque handle, the queues, workers and handle slots live in JobSystem.c.
typedef struct JobSystem_ JobSystem;

// free workers take the highest priority first. a running job is never interrupted, so some workers stay
// reserved for High: a frame never finds every worker inside a long load or chunk build
typedef enum JobPriority_
{
    JobPriority_High,   // the frame waits for it: the physics step
    JobPriority_Normal, // ParallelFor ranges, mostly loading. a range can take seconds
    JobPriority_Low,    // streaming nobody waits for: terrain meshes, grass and foliage placement
    JobPriority_Count
} JobPriority;

// the one pool of the engine, made on first use by any thread and never destroyed. one worker less than there are
// cores, the thread that waits works too
JobSystem* JobSystem_Shared(void);

// a separate pool, for tests. threadCount 0: as many as the shared pool has
JobSystem* JobSystem_Create(u32 threadCount);
// queued jobs that did not start are dropped
void JobSystem_Destroy(JobSystem* jobs);

// Enqueues one task. Returns 0 if jobs/fn is NULL, the system is shutting down or the queue of the priority is full.
JobHandle JobSystem_Execute(JobSystem* jobs, JobPriority priority, JobSystemFn fn, void* userData);

// Waits until this specific job has finished. Invalid/stale handles return immediately. The caller meanwhile runs
// queued jobs of the same priority only, a physics step must not get stuck in a load.
void JobSystem_WaitJob(JobSystem* jobs, JobHandle handle);
// Nonblocking status query. Invalid/stale handles are considered done.
s32 JobSystem_IsJobDone(const JobSystem* jobs, JobHandle handle);

// Runs queued jobs of this priority on the calling thread until none is queued or running.
// not from inside a job of the same priority, it would wait for itself
void JobSystem_WaitPriority(JobSystem* jobs, JobPriority priority);

u32 JobSystem_GetThreadCount(const JobSystem* jobs);

#if defined(__cplusplus)
}
#endif

#endif // JOB_SYSTEM_H
