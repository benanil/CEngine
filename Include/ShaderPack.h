#pragma once

#include "Include/Common.h"
#include <SDL3/SDL_gpu.h>

// Shaders/shaders.<format>.pack written by Shaders/CompileShaders.py: every shader blob of one format with its
// SDL resource slot counts and compute thread counts, both read from SPIR-V. names are the script's output names, e.g. "Shadow/SurfaceShadowDepthOnlyVert"

// reads the pack of this platform, call before the first shader or pipeline is created.
// keeps the pack that is loaded when the file can not be read
bool ShaderPackInit(void);
void ShaderPackDestroy(void);

// both return NULL when the pack is missing or does not have the shader
SDL_GPUShader* ShaderPackCreateShader(const char* name, SDL_GPUShaderStage stage, const char* entrypoint);
SDL_GPUComputePipeline* ShaderPackCreateCompute(const char* name);

// hot reload: runs Shaders/CompileShaders.py in the background, desktop only
void ShaderPackCompile(void);
bool ShaderPackCompiling(void);
// call every frame. true once when a compile succeeded and the new pack is loaded, create the pipelines again
bool ShaderPackUpdate(void);

static inline SDL_GPUShader* ShaderPackCreateVertex(const char* name)
{
    return ShaderPackCreateShader(name, SDL_GPU_SHADERSTAGE_VERTEX, "vert");
}

static inline SDL_GPUShader* ShaderPackCreateFragment(const char* name)
{
    return ShaderPackCreateShader(name, SDL_GPU_SHADERSTAGE_FRAGMENT, "frag");
}
