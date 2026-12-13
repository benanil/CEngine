#include "Include/ShaderPack.h"
#include "Include/Graphics.h"
#include "Include/FileSystem.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_properties.h>

#if defined(__EMSCRIPTEN__)
    #define SHADER_PACK_FORMAT "wgsl"
#elif defined(PLATFORM_MACOSX)
    #define SHADER_PACK_FORMAT "msl"
#else
    #define SHADER_PACK_FORMAT "spv"
#endif

#if defined(IS_MOBILE)
    #define SHADER_PACK_PATH "Shaders/shaders.mobile." SHADER_PACK_FORMAT ".pack"
#else
    #define SHADER_PACK_PATH "Shaders/shaders." SHADER_PACK_FORMAT ".pack"
#endif

#define SHADER_PACK_MAGIC   0x50535841u // "AXSP"
#define SHADER_PACK_VERSION 2u

// layout mirrored by write_pack in Shaders/CompileShaders.py
typedef struct ShaderPackHeader_
{
    u32 magic, version, count, reserved;
} ShaderPackHeader;

typedef struct ShaderPackEntry_
{
    char name[64];
    u32 offset, size;
    u8 numSamplers;
    u8 numStorageTextures; // read only ones for compute, as the two below
    u8 numStorageBuffers;
    u8 numUniformBuffers;
    u8 numRWStorageTextures;
    u8 numRWStorageBuffers;
    u16 threadCount[3]; // [numthreads] of compute shaders
} ShaderPackEntry;

// compile error when the entry size differs from PACK_ENTRY in CompileShaders.py
typedef char ShaderPackEntrySizeCheck[sizeof(ShaderPackEntry) == 84 ? 1 : -1];

extern SDL_GPUDevice* g_GPUDevice;

static u8* g_ShaderPack;
static u64 g_ShaderPackSize;

static SDL_Process* g_Compiler;
static char g_CompilerOutput[8192]; // the last part of what the compile script printed
static u32 g_CompilerOutputSize;

bool ShaderPackInit(void)
{
    u64 size = FileExist(SHADER_PACK_PATH) ? FileSize(SHADER_PACK_PATH) : 0;
    if (size < sizeof(ShaderPackHeader))
    {
        AX_ERROR("%s is missing, run: python Shaders/CompileShaders.py", SHADER_PACK_PATH);
        return false;
    }

    u8* data = (u8*)AllocTLSF(size);
    const ShaderPackHeader* header = (const ShaderPackHeader*)data;
    if (!ReadAllFile(SHADER_PACK_PATH, (char*)data, size) ||
        header->magic != SHADER_PACK_MAGIC || header->version != SHADER_PACK_VERSION ||
        sizeof(ShaderPackHeader) + (u64)header->count * sizeof(ShaderPackEntry) > size)
    {
        AX_ERROR("%s is not a shader pack of this version, run: python Shaders/CompileShaders.py", SHADER_PACK_PATH);
        DeAllocTLSF(data);
        return false;
    }
    if (g_ShaderPack) DeAllocTLSF(g_ShaderPack);
    g_ShaderPack = data;
    g_ShaderPackSize = size;
    return true;
}

void ShaderPackDestroy(void)
{
    if (g_ShaderPack) DeAllocTLSF(g_ShaderPack);
    g_ShaderPack = NULL;
    g_ShaderPackSize = 0;
}

void ShaderPackCompile(void)
{
    if (g_Compiler)
        return;

#if defined(__ANDROID__)
    AX_WARN("shader hot compile is not available on android, rebuild the shader pack on the desktop");
    return;
#endif

#if defined(PLATFORM_WINDOWS)
    const char* python = "python";
#else
    const char* python = "python3";
#endif
    const char* args[] = {
        python, "-u", "Shaders/CompileShaders.py",
    #if defined(IS_MOBILE)
        "--mobile",
    #endif
        NULL
    };

    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    g_Compiler = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);

    g_CompilerOutputSize = 0;
    if (!g_Compiler)
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "shader compile did not start: %s", SDL_GetError());
    else
        SDL_Log("compiling shaders...");
}

bool ShaderPackCompiling(void)
{
    return g_Compiler != NULL;
}

// the pipe is non blocking, it has to be emptied while the script runs or the script stalls on a full pipe
static void ShaderPackReadCompilerOutput(void)
{
    SDL_IOStream* output = SDL_GetProcessOutput(g_Compiler);
    char chunk[1024];
    size_t count;

    while (output && (count = SDL_ReadIO(output, chunk, sizeof(chunk))) > 0)
    {
        const u32 capacity = sizeof(g_CompilerOutput) - 1u;
        if (g_CompilerOutputSize + (u32)count > capacity)
        {
            const u32 keep = capacity / 2u;
            SDL_memmove(g_CompilerOutput, g_CompilerOutput + g_CompilerOutputSize - keep, keep);
            g_CompilerOutputSize = keep;
        }
        SDL_memcpy(g_CompilerOutput + g_CompilerOutputSize, chunk, count);
        g_CompilerOutputSize += (u32)count;
    }
}

// one log per line, the editor console shows them as separate entries
static void ShaderPackLogCompilerOutput(void)
{
    g_CompilerOutput[g_CompilerOutputSize] = '\0';
    char* state = NULL;

    for (char* line = SDL_strtok_r(g_CompilerOutput, "\r\n", &state); line; line = SDL_strtok_r(NULL, "\r\n", &state))
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "%s", line);
}

bool ShaderPackUpdate(void)
{
    if (!g_Compiler)
        return false;

    ShaderPackReadCompilerOutput();

    int exitCode = 0;
    if (!SDL_WaitProcess(g_Compiler, false, &exitCode))
        return false;

    ShaderPackReadCompilerOutput();
    SDL_DestroyProcess(g_Compiler);
    g_Compiler = NULL;

    if (exitCode != 0)
    {
        ShaderPackLogCompilerOutput();
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "shader compile failed, the old shaders stay");
        return false;
    }
    SDL_Log("shaders compiled, reloading");
    return ShaderPackInit();
}

static const ShaderPackEntry* ShaderPackFind(const char* name)
{
    if (!g_ShaderPack)
        return NULL;

    const ShaderPackHeader* header = (const ShaderPackHeader*)g_ShaderPack;
    const ShaderPackEntry* entries = (const ShaderPackEntry*)(header + 1);

    for (u32 i = 0; i < header->count; i++)
    {
        const ShaderPackEntry* entry = entries + i;
        if (SDL_strncmp(entry->name, name, sizeof(entry->name)) == 0 && (u64)entry->offset + entry->size <= g_ShaderPackSize)
            return entry;
    }
    AX_WARN("shader is not in %s: %s", SHADER_PACK_PATH, name);
    return NULL;
}

SDL_GPUShader* ShaderPackCreateShader(const char* name, SDL_GPUShaderStage stage, const char* entrypoint)
{
    const ShaderPackEntry* entry = ShaderPackFind(name);
    if (!entry)
        return NULL;

    SDL_GPUShader* shader = SDL_CreateGPUShader(g_GPUDevice, &(SDL_GPUShaderCreateInfo){
        .code                 = g_ShaderPack + entry->offset,
        .code_size            = entry->size,
        .entrypoint           = entrypoint,
        .format               = AX_GPU_SHADER_FORMAT,
        .stage                = stage,
        .num_samplers         = entry->numSamplers,
        .num_storage_textures = entry->numStorageTextures,
        .num_storage_buffers  = entry->numStorageBuffers,
        .num_uniform_buffers  = entry->numUniformBuffers,
    });
    if (!shader)
        AX_ERROR("failed to create shader %s from %s: %s", name, SHADER_PACK_PATH, SDL_GetError());
    return shader;
}

SDL_GPUComputePipeline* ShaderPackCreateCompute(const char* name)
{
    const ShaderPackEntry* entry = ShaderPackFind(name);
    if (!entry)
        return NULL;

    SDL_GPUComputePipeline* pipeline = SDL_CreateGPUComputePipeline(g_GPUDevice, &(SDL_GPUComputePipelineCreateInfo){
        .code                           = g_ShaderPack + entry->offset,
        .code_size                      = entry->size,
        .entrypoint                     = AX_GPU_COMPUTE_ENTRYPOINT,
        .format                         = AX_GPU_SHADER_FORMAT,
        .num_samplers                   = entry->numSamplers,
        .num_readonly_storage_textures  = entry->numStorageTextures,
        .num_readonly_storage_buffers   = entry->numStorageBuffers,
        .num_readwrite_storage_textures = entry->numRWStorageTextures,
        .num_readwrite_storage_buffers  = entry->numRWStorageBuffers,
        .num_uniform_buffers            = entry->numUniformBuffers,
        .threadcount_x                  = entry->threadCount[0],
        .threadcount_y                  = entry->threadCount[1],
        .threadcount_z                  = entry->threadCount[2],
    });
    if (!pipeline)
        AX_ERROR("failed to create compute pipeline %s from %s: %s", name, SHADER_PACK_PATH, SDL_GetError());
    return pipeline;
}
