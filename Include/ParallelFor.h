#ifndef PARALLEL_FOR_H
#define PARALLEL_FOR_H

#include "Common.h"

#if defined(__cplusplus)
extern "C" {
#endif

typedef void (*ParallelForFn)(u32 begin, u32 end, void* userData);

// Runs fn on item ranges [begin, end). Small workloads run serially.
void ParallelFor(u32 itemCount, u32 minItemsPerWorker, ParallelForFn fn, void* userData);

#ifdef IS_WEB
// web runs ParallelFor on the caller. while loading is on, the main thread hands control back to the
// browser between items (asyncify) so the page keeps painting. never on inside the frame callback
void WebSetLoading(bool loading);
// yields to the browser if loading is on and the last yield was over a frame ago
void WebLoadYield(void);
#endif

#if defined(__cplusplus)
}
#endif

#endif // PARALLEL_FOR_H
