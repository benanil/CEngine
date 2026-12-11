#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_timer.h>

#include "Include/Platform.h"
#include "Include/Profiler.h"

#define PROFILER_CPU_FRAMES 2048u
#define PROFILER_GPU_FRAMES 64u
#define PROFILER_MAX_COLUMNS ((u32)CpuZone_Count > (u32)GpuZone_Count ? (u32)CpuZone_Count : (u32)GpuZone_Count)

enum { ProfilerMode_Off, ProfilerMode_Cpu, ProfilerMode_Gpu, ProfilerMode_Count };

extern SDL_GPUDevice* g_GPUDevice;

static const char* s_CpuNames[CpuZone_Count] = {
    "frame", "editor", "gameplay", "physics", "animation", "editor_ui",
    "terrain_integrate", "foliage", "terrain_residency", "terrain_submit", "grass", "terrain_physics",
    "audio", "gizmo_lights", "swapchain_wait", "render_upload", "render_record", "render_submit",
    "foliage_remove", "foliage_make_space", "foliage_add", "foliage_collider", "foliage_validate"
};

static const char* s_GpuNames[GpuZone_Count] = {
    "animation", "local_shadows", "cascade_shadows", "cull_depth", "screen_space",
    "terrain", "grass", "skinned", "meshes", "foliage", "transparent", "particles", "hiz", "postfx", "overlays", "blit_ui", "empty_submit"
};

static f32 s_Samples[PROFILER_CPU_FRAMES][PROFILER_MAX_COLUMNS]; // milliseconds
static u64 s_Ticks[PROFILER_MAX_COLUMNS];
static u64 s_Begin[CpuZone_Count];
static u64 s_FrameBegin;
static u32 s_NumFrames;
static u32 s_Mode;

static void ProfilerWrite(void)
{
    const char* paths[ProfilerMode_Count] = { NULL, "profile_cpu.csv", "profile_gpu.csv" };
    const char** names = s_Mode == ProfilerMode_Cpu ? s_CpuNames : s_GpuNames;
    u32 numColumns     = s_Mode == ProfilerMode_Cpu ? CpuZone_Count : GpuZone_Count;

    SDL_IOStream* file = SDL_IOFromFile(paths[s_Mode], "w");
    if (!file) { SDL_Log("profiler: cannot write %s: %s", paths[s_Mode], SDL_GetError()); return; }

    SDL_IOprintf(file, "frame_index");
    for (u32 c = 0; c < numColumns; c++) SDL_IOprintf(file, ",%s", names[c]);
    SDL_IOprintf(file, "\n");
    for (u32 f = 0; f < s_NumFrames; f++)
    {
        SDL_IOprintf(file, "%u", f);
        for (u32 c = 0; c < numColumns; c++) SDL_IOprintf(file, ",%.4f", s_Samples[f][c]);
        SDL_IOprintf(file, "\n");
    }
    SDL_CloseIO(file);
    // SDL_Log because AX_LOG is compiled out in release
    SDL_Log("profiler: wrote %u frames to %s", s_NumFrames, paths[s_Mode]);
}

static void ProfilerStart(u32 mode)
{
    s_Mode = mode;
    s_NumFrames = 0u;
    MemsetZero(s_Ticks, sizeof(s_Ticks));
    MemsetZero(s_Begin, sizeof(s_Begin));
    SDL_Log("profiler: %s capture started", mode == ProfilerMode_Cpu ? "cpu" : "gpu");
}

static u32  s_RequestFrames; // frames left before a requested gpu capture, 0 = none pending
static bool s_RequestActive;
static bool s_RequestDone;

static void ProfilerStop(void)
{
    if (s_NumFrames > 0u) ProfilerWrite();
    if (s_RequestActive && s_Mode == ProfilerMode_Gpu) s_RequestDone = true;
    s_Mode = ProfilerMode_Off;
}

void ProfilerRequestGpuCapture(u32 afterFrames)
{
    s_RequestFrames = afterFrames + 1u;
    s_RequestActive = true;
}

bool ProfilerRequestedCaptureDone(void)
{
    return s_RequestDone;
}

void ProfilerFrame(void)
{
    u64 now = SDL_GetPerformanceCounter();
    if (s_Mode != ProfilerMode_Off)
    {
        if (s_Mode == ProfilerMode_Cpu) s_Ticks[CpuZone_Frame] = now - s_FrameBegin;
        f64 toMs = 1000.0 / (f64)SDL_GetPerformanceFrequency();
        for (u32 c = 0; c < PROFILER_MAX_COLUMNS; c++)
            s_Samples[s_NumFrames][c] = (f32)((f64)s_Ticks[c] * toMs);
        MemsetZero(s_Ticks, sizeof(s_Ticks));

        u32 limit = s_Mode == ProfilerMode_Cpu ? PROFILER_CPU_FRAMES : PROFILER_GPU_FRAMES;
        if (++s_NumFrames == limit) ProfilerStop();
    }

    if (GetKeyPressed(SDLK_F9))
    {
        if (s_Mode == ProfilerMode_Cpu) ProfilerStop();
        else if (s_Mode == ProfilerMode_Off) ProfilerStart(ProfilerMode_Cpu);
    }
    if (GetKeyPressed(SDLK_F10) && s_Mode == ProfilerMode_Off) ProfilerStart(ProfilerMode_Gpu);
    if (s_RequestFrames > 0u && --s_RequestFrames == 0u && s_Mode == ProfilerMode_Off) ProfilerStart(ProfilerMode_Gpu);
    if (GetKeyPressed(SDLK_F8) && s_Mode == ProfilerMode_Off) ProfilerRunBenchmarks();

    if (s_Mode == ProfilerMode_Gpu)
    {
        SDL_WaitForGPUIdle(g_GPUDevice); // nothing queued may leak into the first zone
        SDL_GPUCommandBuffer* empty = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
        u64 begin = ProfilerGpuBegin();
        if (empty) SDL_SubmitGPUCommandBuffer(empty);
        ProfilerGpuEnd(GpuZone_EmptySubmit, begin);
    }
    s_FrameBegin = SDL_GetPerformanceCounter();
}

void ProfilerBegin(u32 cpuZone)
{
    if (s_Mode == ProfilerMode_Cpu) s_Begin[cpuZone] = SDL_GetPerformanceCounter();
}

void ProfilerEnd(u32 cpuZone)
{
    if (s_Mode != ProfilerMode_Cpu || s_Begin[cpuZone] == 0u) return;
    s_Ticks[cpuZone] += SDL_GetPerformanceCounter() - s_Begin[cpuZone];
    s_Begin[cpuZone] = 0u;
}

bool ProfilerGpuCapturing(void)
{
    return s_Mode == ProfilerMode_Gpu;
}

u64 ProfilerGpuBegin(void)
{
    return SDL_GetPerformanceCounter();
}

void ProfilerGpuEnd(u32 gpuZone, u64 begin)
{
    if (s_Mode != ProfilerMode_Gpu) return;
    SDL_WaitForGPUIdle(g_GPUDevice);
    s_Ticks[gpuZone] += SDL_GetPerformanceCounter() - begin;
}

void ProfilerGpuSplit(SDL_GPUCommandBuffer** cmd, u32 gpuZone)
{
    if (s_Mode != ProfilerMode_Gpu) return;
    SDL_GPUCommandBuffer* next = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    if (!next) { AX_WARN("profiler: no command buffer: %s", SDL_GetError()); return; }
    u64 begin = ProfilerGpuBegin();
    SDL_SubmitGPUCommandBuffer(*cmd);
    ProfilerGpuEnd(gpuZone, begin);
    *cmd = next;
}
