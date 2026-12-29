#ifndef PROFILER_H
#define PROFILER_H

#include <stdbool.h>
#include "IntFloat.h"

// F9 : capture cpu zones to profile_cpu.csv, press again to stop early
// F10: capture approximate gpu time per pass group to profile_gpu.csv, the engine stalls while it runs
// F8 : miniperf benchmark of the terrain chunk build, appended to profile_bench.csv

enum {
    CpuZone_Frame, // whole frame, includes the swapchain wait
    CpuZone_Editor,
    CpuZone_Gameplay,
    CpuZone_Physics,
    CpuZone_Animation,
    CpuZone_EditorUI,
    CpuZone_TerrainIntegrate,
    CpuZone_Foliage,
    CpuZone_TerrainResidency,
    CpuZone_TerrainSubmit,
    CpuZone_Grass,
    CpuZone_TerrainPhysics,
    CpuZone_Audio,
    CpuZone_GizmoLights,
    CpuZone_SwapchainWait,
    CpuZone_RenderUpload,
    CpuZone_RenderRecord,
    CpuZone_RenderSubmit,
    CpuZone_Probes, // reflection probe captures, also counted inside record
    // parts of CpuZone_Foliage. colliders are also counted inside add
    CpuZone_FoliageRemove,
    CpuZone_FoliageMakeSpace,
    CpuZone_FoliageAdd,
    CpuZone_FoliageCollider,
    CpuZone_FoliageValidate,
    CpuZone_Count
};

enum {
    GpuZone_Animation,
    GpuZone_LocalShadows,
    GpuZone_CascadeShadows,
    GpuZone_ProbeFaces,  // one cube face of a reflection probe, zero while every probe is up to date
    GpuZone_ProbeFilter, // after the last face
    GpuZone_CullDepth,
    GpuZone_Normals,     // reconstruct normals
    GpuZone_ScreenSpace, // particles, HBAO, contact shadows, light grid
    // parts of the forward pass, in draw order
    GpuZone_Terrain,
    GpuZone_Grass,
    GpuZone_Skinned,
    GpuZone_Meshes,
    GpuZone_Foliage,
    GpuZone_Transparent,
    GpuZone_Particles,   // includes the MSAA resolve
    GpuZone_HiZ,
    GpuZone_Fog,         // volumetric fog, first part of postfx
    GpuZone_Sky,         // sky composite
    GpuZone_PostSPD,     // auto exposure, bloom, dof
    GpuZone_PostFX,      // god rays, tonemap
    GpuZone_Overlays,    // MLAA, outline, gizmos
    GpuZone_BlitUI,
    GpuZone_EmptySubmit, // cost of the measurement itself, subtract it from the others
    GpuZone_Count
};

struct SDL_GPUCommandBuffer;

// once per frame after input is polled: finishes the previous row and reads the capture keys
void ProfilerFrame(void);

// --bench --profile-gpu or --profile-cpu: starts the F10 or F9 capture after this many frames, no keypress needed
void ProfilerRequestGpuCapture(u32 afterFrames);
void ProfilerRequestCpuCapture(u32 afterFrames);
// true once a requested capture wrote its csv, the bench then quits
bool ProfilerRequestedCaptureDone(void);

// main thread only, a zone may run several times per frame
void ProfilerBegin(u32 cpuZone);
void ProfilerEnd(u32 cpuZone);

bool ProfilerGpuCapturing(void);
u64  ProfilerGpuBegin(void);
// waits for the gpu to drain and adds the time since begin to the zone
void ProfilerGpuEnd(u32 gpuZone, u64 begin);
// while capturing: submits cmd, times it and replaces it with a new one. otherwise does nothing
void ProfilerGpuSplit(struct SDL_GPUCommandBuffer** cmd, u32 gpuZone);

void ProfilerRunBenchmarks(void);

// terrain hooks of the benchmark (MarchingTerrain.c). acquire returns NULL without a built chunk
void* ProfilerTerrainAcquireJob(u32* outIndexCount);
void  ProfilerTerrainBuildChunk(void* job);

#endif
