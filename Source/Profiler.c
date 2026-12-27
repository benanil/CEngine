#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_timer.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "Include/Platform.h"
#include "Include/Profiler.h"
#include "Include/Graphics.h"

#define PROFILER_CPU_FRAMES 2048u
#define PROFILER_GPU_FRAMES 64u
#define PROFILER_MAX_COLUMNS ((u32)CpuZone_Count > (u32)GpuZone_Count ? (u32)CpuZone_Count : (u32)GpuZone_Count)

enum { ProfilerMode_Off, ProfilerMode_Cpu, ProfilerMode_Gpu, ProfilerMode_Count };


static const char* s_CpuNames[CpuZone_Count] = {
    "frame", "editor", "gameplay", "physics", "animation", "editor_ui",
    "terrain_integrate", "foliage", "terrain_residency", "terrain_submit", "grass", "terrain_physics",
    "audio", "gizmo_lights", "swapchain_wait", "render_upload", "render_record", "render_submit", "probes",
    "foliage_remove", "foliage_make_space", "foliage_add", "foliage_collider", "foliage_validate"
};

static const char* s_GpuNames[GpuZone_Count] = {
    "animation", "local_shadows", "cascade_shadows", "probe_faces", "probe_filter", "cull_depth", "normals", "screen_space",
    "terrain", "grass", "skinned", "meshes", "foliage", "transparent", "particles", "hiz", "fog", "sky", "post_spd", "postfx", "overlays", "blit_ui", "empty_submit"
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

    // average per zone in the log, so a device run (adb logcat -s SDL/APP) needs no file pull
    {
        char line[512];
        int len = SDL_snprintf(line, sizeof(line), "profiler %s avg ms over %u frames:", s_Mode == ProfilerMode_Cpu ? "cpu" : "gpu", s_NumFrames);
        for (u32 c = 0; c < numColumns && len < (int)sizeof(line) - 40; c++)
        {
            f32 sum = 0.0f;
            for (u32 f = 0; f < s_NumFrames; f++) sum += s_Samples[f][c];
            if (sum > 0.0f) len += SDL_snprintf(line + len, sizeof(line) - len, " %s=%.2f", names[c], sum / (f32)s_NumFrames);
        }
        SDL_Log("%s", line);
    }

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

static u32  s_RequestFrames; // frames left before a requested capture, 0 = none pending
static u32  s_RequestMode;
static bool s_RequestActive;
static bool s_RequestDone;

static void ProfilerStop(void)
{
    if (s_NumFrames > 0u) ProfilerWrite();
    if (s_RequestActive && s_Mode == s_RequestMode) s_RequestDone = true;
    s_Mode = ProfilerMode_Off;
}

static void ProfilerRequest(u32 mode, u32 afterFrames)
{
    s_RequestMode   = mode;
    s_RequestFrames = afterFrames + 1u;
    s_RequestActive = true;
}

void ProfilerRequestGpuCapture(u32 afterFrames) { ProfilerRequest(ProfilerMode_Gpu, afterFrames); }
void ProfilerRequestCpuCapture(u32 afterFrames) { ProfilerRequest(ProfilerMode_Cpu, afterFrames); }

bool ProfilerRequestedCaptureDone(void)
{
    return s_RequestDone;
}

#ifdef __ANDROID__
// adb shell setprop debug.cengine.autoprofile 1   (read once at startup)
// runs one cpu then one gpu capture after the scene settled and logs the averages
static u32 s_AutoFrame;
static u32 s_AutoState; // 0 unchecked, 1 off, 2 waiting cpu, 3 cpu running, 4 waiting gpu, 5 done
static u32 s_CpuFrameLimit = PROFILER_CPU_FRAMES;

static void ProfilerAutoAndroid(void)
{
    if (s_AutoState == 0u)
    {
        char value[PROP_VALUE_MAX] = {0};
        bool on = __system_property_get("debug.cengine.autoprofile", value) > 0 && value[0] == '1';
        s_AutoState = on ? 2u : 1u;
        SDL_Log("profiler: auto profile %s", on ? "on" : "off");
    }
    if (s_AutoState < 2u || s_AutoState == 5u) return;
    s_AutoFrame++;
    if (s_AutoState == 2u && s_AutoFrame == 500u)  { s_CpuFrameLimit = 240u; ProfilerStart(ProfilerMode_Cpu); s_AutoState = 3u; }
    if (s_AutoState == 3u && s_Mode == ProfilerMode_Off) { s_AutoState = 4u; s_AutoFrame = 0u; }
    if (s_AutoState == 4u && s_AutoFrame == 60u)   { ProfilerStart(ProfilerMode_Gpu); s_AutoState = 5u; }
}
#endif

void ProfilerFrame(void)
{
    u64 now = SDL_GetPerformanceCounter();
    #ifdef __ANDROID__
    ProfilerAutoAndroid();
    #endif
    if (s_Mode != ProfilerMode_Off)
    {
        if (s_Mode == ProfilerMode_Cpu) s_Ticks[CpuZone_Frame] = now - s_FrameBegin;
        f64 toMs = 1000.0 / (f64)SDL_GetPerformanceFrequency();
        for (u32 c = 0; c < PROFILER_MAX_COLUMNS; c++)
            s_Samples[s_NumFrames][c] = (f32)((f64)s_Ticks[c] * toMs);
        MemsetZero(s_Ticks, sizeof(s_Ticks));

        #ifdef __ANDROID__
        u32 limit = s_Mode == ProfilerMode_Cpu ? s_CpuFrameLimit : PROFILER_GPU_FRAMES;
        #else
        u32 limit = s_Mode == ProfilerMode_Cpu ? PROFILER_CPU_FRAMES : PROFILER_GPU_FRAMES;
        #endif
        if (++s_NumFrames == limit) ProfilerStop();
    }

    if (GetKeyPressed(SDLK_F9))
    {
        if (s_Mode == ProfilerMode_Cpu) ProfilerStop();
        else if (s_Mode == ProfilerMode_Off) ProfilerStart(ProfilerMode_Cpu);
    }
    if (GetKeyPressed(SDLK_F10) && s_Mode == ProfilerMode_Off) ProfilerStart(ProfilerMode_Gpu);
    if (s_RequestFrames > 0u && --s_RequestFrames == 0u && s_Mode == ProfilerMode_Off) ProfilerStart(s_RequestMode);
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
    GPUFlushUploads(); // the passes in cmd read them
    u64 begin = ProfilerGpuBegin();
    SDL_SubmitGPUCommandBuffer(*cmd);
    ProfilerGpuEnd(gpuZone, begin);
    *cmd = next;
}
