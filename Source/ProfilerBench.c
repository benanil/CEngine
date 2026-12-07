// miniperf runs a function once on its own pinned thread, so it only suits cpu work that
// does not touch the gpu or the window. kept apart because miniperf pulls in windows.h
#if defined(_WIN32)
    #include "Extern/miniperf.h"
#endif

#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_log.h>

#include "Include/Profiler.h"

#define BENCH_ITERATIONS 64u

#if defined(_WIN32)
static void BenchChunkBuild(void* job)
{
    for (u32 i = 0; i < BENCH_ITERATIONS; i++)
        ProfilerTerrainBuildChunk(job);
}
#endif

void ProfilerRunBenchmarks(void)
{
#if defined(_WIN32)
    u32 indexCount = 0u;
    void* job = ProfilerTerrainAcquireJob(&indexCount);
    if (!job) { SDL_Log("profiler: no built terrain chunk to benchmark"); return; }

    MiniPerfResult r = MiniPerf(BenchChunkBuild, job);

    SDL_IOStream* file = SDL_IOFromFile("profile_bench.csv", "a");
    if (!file) { SDL_Log("profiler: cannot write profile_bench.csv: %s", SDL_GetError()); return; }
    if (SDL_GetIOSize(file) <= 0)
        SDL_IOprintf(file, "name,indices,ms_per_iteration,context_switches,cycles,instructions,"
                           "branch_misses,branches,data_misses,data_accesses\n");

    // counters stay zero without administrator rights
    SDL_IOprintf(file, "terrain_chunk_build,%u,%.4f,%llu", indexCount,
                 r.ElapsedTime * 1000.0 / BENCH_ITERATIONS, (unsigned long long)r.ContextSwitches);
    for (u32 c = 0; c < MP_COUNT; c++)
        SDL_IOprintf(file, ",%llu", (unsigned long long)(r.Counters[c] / BENCH_ITERATIONS));
    SDL_IOprintf(file, "\n");
    SDL_CloseIO(file);
    SDL_Log("profiler: terrain chunk build %.4f ms, written to profile_bench.csv",
            r.ElapsedTime * 1000.0 / BENCH_ITERATIONS);
#else
    SDL_Log("profiler: benchmarks are windows only");
#endif
}
