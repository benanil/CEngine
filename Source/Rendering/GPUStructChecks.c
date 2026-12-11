// Compile time checks: every struct C uploads into a StructuredBuffer must have the stride the shaders read.
// Include/GPUStructLayout.h is generated from the compiled SPIR-V by Shaders/GpuStructLayout.py
// (CompileShaders.py runs it), so changing a struct on one side only fails here instead of on the GPU.
#include "Include/Common.h"
#include "Include/Graphics.h"
#include "Include/Entity.h"
#include "Include/RenderSet.h"
#include "Include/Animation.h"
#include "Include/UIRenderer.h"
#include "Include/GPUStructLayout.h"
#include "Source/Terrain/TerrainInternal.h"

#include <SDL3/SDL_gpu.h>

#define GPU_CHECK(type, hlslName) \
    STATIC_ASSERT(sizeof(type) == GPU_STRIDE_##hlslName, #type " size differs from the HLSL " #hlslName " stride")

GPU_CHECK(Entity,                           Entity_);
GPU_CHECK(LightGPU,                         LightGPU_);
GPU_CHECK(MaterialGPU,                      MaterialGPU_);
GPU_CHECK(TextureDescriptor,                TextureDescriptor_);
GPU_CHECK(PrimitiveGroupGPU,                PrimitiveGroup_);
GPU_CHECK(PrimitiveGroupLOD,                PrimitiveGroupLOD_);
GPU_CHECK(GPUAnimationInstance,             AnimationInstance);
GPU_CHECK(GPUAnimClip,                      AnimationClip);
GPU_CHECK(TerrainGrassChunkInfo,            GrassChunkInfo);
GPU_CHECK(UIShape,                          UIShape);
GPU_CHECK(SDL_GPUIndexedIndirectDrawCommand, IndexedDrawCommand_);
GPU_CHECK(SDL_GPUIndirectDrawCommand,       IndirectDrawCommand_);
GPU_CHECK(SDL_GPUIndirectDispatchCommand,   IndirectDispatchCommand_);
