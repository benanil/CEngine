#ifndef BASIS_BINDING
#define BASIS_BINDING

#include <stdint.h>
#include <stdbool.h>
#include <SDL3/SDL_gpu.h>

// mips dropped from the top of every scene texture (the images packed into the texture pages), a phone keeps
// width and height / 2^skip (RenderLimits.h SCENE_TEXTURE_MIP_SKIP, 2 = quarter resolution, a sixteenth of the memory).
// UI and icon images are untouched.
// the effective skip never leaves less than one level
#include "RenderLimits.h"
#define BASISU_SCENE_MIP_SKIP ((uint32_t)SCENE_TEXTURE_MIP_SKIP)

#ifndef BASISU_MAX_TRANSCODED_MIPS
#define BASISU_MAX_TRANSCODED_MIPS 16
#endif

typedef struct BasisuTranscodedLevel_
{
    uint32_t width;
    uint32_t height;
    uint32_t blocks;
    uint32_t offset;
    uint32_t size;
} BasisuTranscodedLevel;

typedef struct BasisuTranscodedImage_
{
    void* data;
    uint32_t dataSize;
    uint32_t width;
    uint32_t height;
    uint32_t mipLevels;
    uint32_t bytesPerBlock;
    uint32_t blockWidth;  // texels per block of the target format: 4 for BC / ASTC 4x4, 8 for ASTC 8x8
    uint32_t blockHeight;
    SDL_GPUTextureFormat format;
    BasisuTranscodedLevel levels[BASISU_MAX_TRANSCODED_MIPS];
} BasisuTranscodedImage;

#ifdef __cplusplus
extern "C" {
#endif

void BasisuSetup(void);
void BasisuShutdown(void);

// block compression the GPU device can sample, decided from the device (not the platform: a phone browser
// runs WebGPU without BC, Apple GPUs differ per model). every basis transcode picks its target from this
typedef enum GPUBlockCompression_
{
    GPUBlockCompression_None, // RGBA8
    GPUBlockCompression_BC,   // BC1/BC3/BC5/BC7, desktop GPUs
    GPUBlockCompression_ASTC  // ASTC 4x4, mobile GPUs
} GPUBlockCompression;

GPUBlockCompression GPUDeviceBlockCompression(void);

// android and web ship their basis files as XUASTC LDR 8x8 (BakeSharedBasisImages and friends write the
// "mobile" variant next to the desktop UASTC one, BasisVariantSuffix names it). the ASTC page / array format
// of those builds is ASTC 8x8, a desktop build keeps ASTC 4x4. BC devices transcode XUASTC to BC7
#if defined(__ANDROID__) || defined(IS_WEB) || defined(__EMSCRIPTEN__)
#define BASIS_MOBILE_CONTENT 1
#else
#define BASIS_MOBILE_CONTENT 0
#endif
SDL_GPUTextureFormat GPUDeviceASTCFormat(void);

// file name endings: the desktop variant (UASTC / ETC1S) and the mobile one (XUASTC 8x8) sit side by side, the
// engine of a build only ever opens its own. only the desktop engine encodes: it writes both, a phone ships .m.basis
#define BASIS_EXT_DESKTOP ".basis"
#define BASIS_EXT_MOBILE  ".m.basis"
#if BASIS_MOBILE_CONTENT
#define BASIS_EXT_RUNTIME BASIS_EXT_MOBILE
#else
#define BASIS_EXT_RUNTIME BASIS_EXT_DESKTOP
#endif
// texels per block side of a block compressed format, 1 for uncompressed
uint32_t BasisFormatBlockDim(SDL_GPUTextureFormat format);

// many uploads in one command buffer and one fence wait, instead of a submit and wait per texture.
// a batch belongs to one thread. transfer buffers are released when it ends, a full batch flushes itself
#define GPU_UPLOAD_BATCH_MAX 64
typedef struct GPUUploadBatch_
{
    SDL_GPUCommandBuffer*  cmd;
    SDL_GPUCopyPass*       pass;
    SDL_GPUTransferBuffer* transfers[GPU_UPLOAD_BATCH_MAX];
    uint32_t               numTransfers;
} GPUUploadBatch;

void GPUUploadBatch_Begin(GPUUploadBatch* batch);
// submits, waits for the copies and releases the transfer buffers
void GPUUploadBatch_End(GPUUploadBatch* batch);

// batch NULL: uploads on its own command buffer and waits for it. skipMips levels are dropped from the top,
// width and height report the remaining first level
SDL_GPUTexture* BasisuMakeImageSkip(
    const void* basisu_data,
    uint64_t size,
    int* width,
    int* height,
    SDL_GPUTextureFormat* format,
    uint32_t* mipLevels,
    bool isNormal,
    bool isMetallicRoughness,
    GPUUploadBatch* batch,
    uint32_t skipMips);

SDL_GPUTexture* BasisuMakeImage(
    const void* basisu_data, 
    uint64_t size, 
    int* width,
    int* height, 
    SDL_GPUTextureFormat* format,
    uint32_t* mipLevels,
    bool isNormal, 
    bool isMetallicRoughness,
    GPUUploadBatch* batch);

void* BasisuDecodeImageRGBA(
    const void* basisu_data,
    uint64_t size,
    int* width,
    int* height);

// decodes one mip level of one image of a basis file to rgba32, caller frees with
// DeAllocateTLSFGlobal. out: NULL on failure
void* BasisuDecodeLevelRGBA(
    const void* basisu_data,
    uint64_t size,
    uint32_t imageIndex,
    uint32_t level,
    int* width,
    int* height);

// number of images (texture array layers) stored in the basis file, 0 on failure
uint32_t BasisuGetImageCount(const void* basisu_data, uint64_t size);

bool BasisuTranscodeImage(
    const void* basisu_data,
    uint64_t size,
    SDL_GPUTextureFormat targetFormat,
    BasisuTranscodedImage* outImage);

// same as BasisuTranscodeImage for one image (layer) of a texture array basis file
bool BasisuTranscodeImageLayer(
    const void* basisu_data,
    uint64_t size,
    SDL_GPUTextureFormat targetFormat,
    uint32_t imageIndex,
    BasisuTranscodedImage* outImage);

void BasisuFreeTranscodedImage(BasisuTranscodedImage* image);


#ifdef __cplusplus
}
#endif

#endif
