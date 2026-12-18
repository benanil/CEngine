
#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_log.h>
#include "Include/Memory.h"
#include "Include/BasisBinding.h"
#include "Include/GPUDevice.h"
#include "Extern/basis_universal/transcoder/basisu_transcoder.h"

static basist::transcoder_texture_format SDLFormatToBasisTranscoderFormat(SDL_GPUTextureFormat format)
{
    switch (format)
    {
        case SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM:   return basist::transcoder_texture_format::cTFBC5_RG;
        case SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM: return basist::transcoder_texture_format::cTFBC7_RGBA;
        case SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM: return basist::transcoder_texture_format::cTFASTC_4x4_RGBA;
        case SDL_GPU_TEXTUREFORMAT_ASTC_8x8_UNORM: return basist::transcoder_texture_format::cTFASTC_LDR_8x8_RGBA;
        case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM: return basist::transcoder_texture_format::cTFRGBA32;
        default: return basist::transcoder_texture_format::cTFTotalTextureFormats;
    }
}

static basist::transcoder_texture_format BasisTexToTranscoderFormat(basist::basis_tex_format fmt, 
                                                                    bool hasAlpha, bool isNormal, bool isMetalicRoughness)
{
    GPUBlockCompression compression = GPUDeviceBlockCompression();
    const bool xuastc8x8 = fmt == basist::basis_tex_format::cXUASTC_LDR_8x8;
    if (compression == GPUBlockCompression_ASTC)
    {
        // XUASTC transcodes to ASTC of its own block size only, ETC1S and UASTC both transcode to ASTC 4x4
        return xuastc8x8 ? basist::transcoder_texture_format::cTFASTC_LDR_8x8_RGBA
                         : basist::transcoder_texture_format::cTFASTC_4x4_RGBA;
    }
    if (compression == GPUBlockCompression_None)
        return basist::transcoder_texture_format::cTFRGBA32;
    if (xuastc8x8) // RGBA keeps every channel, the second channel of normal / metallic roughness lives in G and A
        return basist::transcoder_texture_format::cTFBC7_RGBA;

    if (fmt == basist::basis_tex_format::cETC1S)
        return hasAlpha ? basist::transcoder_texture_format::cTFBC3_RGBA : basist::transcoder_texture_format::cTFBC1_RGB;

    if (fmt != basist::basis_tex_format::cUASTC_LDR_4x4)
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "unexpected basis texture format %d, transcoding to BC7", (int)fmt);
    if (isNormal || isMetalicRoughness)
        return basist::transcoder_texture_format::cTFBC5_RG;
    return basist::transcoder_texture_format::cTFBC7_RGBA;
}

static SDL_GPUTextureFormat BasisToSDLPixelFormat(basist::transcoder_texture_format fmt) 
{
    switch (fmt)
    {
        case basist::transcoder_texture_format::cTFBC1_RGB:   return SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM;
        case basist::transcoder_texture_format::cTFBC3_RGBA:  return SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
        case basist::transcoder_texture_format::cTFBC4_R:     return SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM;
        case basist::transcoder_texture_format::cTFBC5_RG:    return SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM;
        case basist::transcoder_texture_format::cTFBC7_RGBA:  return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM;

        // case basist::transcoder_texture_format::cTFETC2_RGBA: return SDL_GPU_TEXTUREFORMAT_ETC2_RGB8A8_UNORM;
        // case basist::transcoder_texture_format::cTFETC1_RGB:  return SDL_GPU_TEXTUREFORMAT_ETC2_RGB8_UNORM;
        
        case basist::transcoder_texture_format::cTFRGBA32:    return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;

        case basist::transcoder_texture_format::cTFASTC_4x4_RGBA: return SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM;
        case basist::transcoder_texture_format::cTFASTC_LDR_8x8_RGBA: return SDL_GPU_TEXTUREFORMAT_ASTC_8x8_UNORM;

        default: return SDL_GPU_TEXTUREFORMAT_INVALID;
    }
}

static bool IsBlockCompressedSDLFormat(SDL_GPUTextureFormat format)
{
    switch (format)
    {
        case SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM:
        case SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM:
        case SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM:
        case SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM:
        case SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM:
        case SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM:
        case SDL_GPU_TEXTUREFORMAT_ASTC_8x8_UNORM:
            return true;
        default:
            return false;
    }
}

extern "C"
{

uint32_t BasisFormatBlockDim(SDL_GPUTextureFormat format)
{
    if (format == SDL_GPU_TEXTUREFORMAT_ASTC_8x8_UNORM) return 8u;
    return IsBlockCompressedSDLFormat(format) ? 4u : 1u;
}

SDL_GPUTextureFormat GPUDeviceASTCFormat(void)
{
#if BASIS_MOBILE_CONTENT
    return SDL_GPU_TEXTUREFORMAT_ASTC_8x8_UNORM;
#else
    return SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM;
#endif
}

static bool DeviceSamples2D(SDL_GPUTextureFormat format)
{
    return SDL_GPUTextureSupportsFormat(g_GPUDevice, format, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
           SDL_GPUTextureSupportsFormat(g_GPUDevice, format, SDL_GPU_TEXTURETYPE_2D_ARRAY, SDL_GPU_TEXTUREUSAGE_SAMPLER);
}

GPUBlockCompression GPUDeviceBlockCompression(void)
{
    // same answer for the whole run, worker threads may race on the first call and store the same value
    static int compression = -1;
    if (compression >= 0)
        return (GPUBlockCompression)compression;

    bool bc = DeviceSamples2D(SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM) && DeviceSamples2D(SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM) &&
              DeviceSamples2D(SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM)   && DeviceSamples2D(SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM);
    bool astc = DeviceSamples2D(SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM);
    static const GPUBlockCompression kChoice[4] = { // index: bc | astc << 1, BC wins when both exist
        GPUBlockCompression_None, GPUBlockCompression_BC, GPUBlockCompression_ASTC, GPUBlockCompression_BC
    };
    static const char* const kNames[3] = { "none (RGBA8)", "BC", "ASTC 4x4" };
    compression = (int)kChoice[(bc ? 1 : 0) | (astc ? 2 : 0)];
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "texture compression: %s", kNames[compression]);
    return (GPUBlockCompression)compression;
}

void BasisuSetup(void)
{
    basist::basisu_transcoder_init();
}

void BasisuShutdown(void) {

}

bool BasisuTranscodeImageLayer(
    const void* basisu_data,
    uint64_t size,
    SDL_GPUTextureFormat targetFormat,
    uint32_t imageIndex,
    BasisuTranscodedImage* outImage)
{
    if (!basisu_data || !size || !outImage) return false;

    SDL_memset(outImage, 0, sizeof(*outImage));

    basist::transcoder_texture_format fmt = SDLFormatToBasisTranscoderFormat(targetFormat);
    if (fmt == basist::transcoder_texture_format::cTFTotalTextureFormats) return false;

    basist::basisu_transcoder transcoder;
    basist::basisu_image_info img_info;
    if (!transcoder.start_transcoding(basisu_data, (uint32_t)size)) return false;
    if (!transcoder.get_image_info(basisu_data, (uint32_t)size, img_info, imageIndex)) return false;

    // the top levels are dropped (BASISU_SCENE_MIP_SKIP), the first kept level becomes level 0 of the result
    uint32_t skip = basisu::minimum(BASISU_SCENE_MIP_SKIP, img_info.m_total_levels - 1u);
    uint32_t mipLevels = basisu::minimum(img_info.m_total_levels - skip, (uint32_t)BASISU_MAX_TRANSCODED_MIPS);
    uint32_t bytesPerBlock = basist::basis_get_bytes_per_block_or_pixel(fmt);
    uint32_t blockDim = BasisFormatBlockDim(targetFormat);
    uint32_t dataSize = 0;

    for (uint32_t i = 0; i < mipLevels; i++)
    {
        BasisuTranscodedLevel* level = &outImage->levels[i];
        uint32_t sourceBlocks = 0; // blocks of the file's own block size, the target can differ (XUASTC 8x8 to BC7)
        transcoder.get_image_level_desc(basisu_data, (uint32_t)size, imageIndex, i + skip,
                                        level->width, level->height, sourceBlocks);
        level->blocks = ((level->width + blockDim - 1u) / blockDim) * ((level->height + blockDim - 1u) / blockDim);
        level->offset = dataSize;
        level->size = level->blocks * bytesPerBlock;
        dataSize += level->size;
    }

    void* data = AllocTLSF(dataSize);
    if (!data) return false;

    uint8_t* ptr = (uint8_t*)data;
    for (uint32_t i = 0; i < mipLevels; i++)
    {
        BasisuTranscodedLevel* level = &outImage->levels[i];
        bool ok = transcoder.transcode_image_level(basisu_data, (uint32_t)size, imageIndex, i + skip,
                                                   ptr + level->offset,
                                                   level->size / bytesPerBlock,
                                                   fmt, 0);
        if (!ok)
        {
            DeAllocTLSF(data);
            SDL_memset(outImage, 0, sizeof(*outImage));
            return false;
        }
    }

    outImage->data = data;
    outImage->dataSize = dataSize;
    outImage->width = outImage->levels[0].width;
    outImage->height = outImage->levels[0].height;
    outImage->mipLevels = mipLevels;
    outImage->bytesPerBlock = bytesPerBlock;
    outImage->blockWidth = blockDim;
    outImage->blockHeight = blockDim;
    outImage->format = targetFormat;
    return true;
}

bool BasisuTranscodeImage(
    const void* basisu_data,
    uint64_t size,
    SDL_GPUTextureFormat targetFormat,
    BasisuTranscodedImage* outImage)
{
    return BasisuTranscodeImageLayer(basisu_data, size, targetFormat, 0, outImage);
}

uint32_t BasisuGetImageCount(const void* basisu_data, uint64_t size)
{
    if (!basisu_data || !size) return 0;
    basist::basisu_transcoder transcoder;
    basist::basisu_file_info file_info;
    if (!transcoder.get_file_info(basisu_data, (uint32_t)size, file_info)) return 0;
    return file_info.m_total_images;
}

void BasisuFreeTranscodedImage(BasisuTranscodedImage* image)
{
    if (!image) return;
    if (image->data) DeAllocTLSF(image->data);
    SDL_memset(image, 0, sizeof(*image));
}


typedef struct ImageLevelDesc_
{
    uint32_t width, height, blocks;
} ImageLevelDesc;

void GPUUploadBatch_Begin(GPUUploadBatch* batch)
{
    batch->cmd          = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    batch->pass         = batch->cmd ? SDL_BeginGPUCopyPass(batch->cmd) : NULL;
    batch->numTransfers = 0u;
    if (!batch->pass) SDL_LogWarn(SDL_LOG_CATEGORY_GPU, "upload batch could not begin: %s", SDL_GetError());
}

void GPUUploadBatch_End(GPUUploadBatch* batch)
{
    if (!batch->cmd) return;
    SDL_EndGPUCopyPass(batch->pass);
    GPUSubmitUpload(batch->cmd);
    for (uint32_t i = 0; i < batch->numTransfers; i++)
        SDL_ReleaseGPUTransferBuffer(g_GPUDevice, batch->transfers[i]);
    batch->cmd = NULL;
    batch->pass = NULL;
    batch->numTransfers = 0u;
}

SDL_GPUTexture* BasisuMakeImage(
    const void* basisu_data, 
    uint64_t size, 
    int* width,
    int* height, 
    SDL_GPUTextureFormat* format,
    uint32_t* mipLevels,
    bool isNormal, 
    bool isMetallicRoughness,
    GPUUploadBatch* batch) 
{
    return BasisuMakeImageSkip(basisu_data, size, width, height, format, mipLevels, isNormal, isMetallicRoughness, batch, 0u);
}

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
    uint32_t skipMips)
{
    basist::basisu_transcoder         transcoder;
    basist::basisu_image_info         img_info;
    basist::basis_tex_format          basisTexFmt;
    basist::transcoder_texture_format fmt;

    SDL_GPUCommandBuffer*           uploadCmdBuf;
    SDL_GPUCopyPass*                copyPass;
    SDL_GPUTexture*                 result;
    SDL_GPUTransferBuffer*          textureTransferBuffer;
    SDL_GPUFence*                   fence;
    SDL_GPUTextureCreateInfo        texDesc;
    SDL_GPUTransferBufferCreateInfo transferBufferCreateInfo;
    SDL_GPUTextureTransferInfo      textureTransferInfo;
    SDL_GPUTextureRegion            textureRegion;
    SDL_GPUDevice* gpuDevice = g_GPUDevice;
    
    Uint8* textureTransferPtr;
    Uint8* ptr;
    
    uint32_t required_size;
    uint32_t bytes_per_block;
    size_t  imageDataLength;

    ImageLevelDesc* levelDesc;
    ImageLevelDesc imageLevelDescriptions[16];
    bool res;
    
    SDL_memset(&transferBufferCreateInfo, 0, sizeof(SDL_GPUTransferBufferCreateInfo));
    SDL_memset(&textureTransferInfo     , 0, sizeof(SDL_GPUTextureTransferInfo));
    SDL_memset(&textureRegion           , 0, sizeof(SDL_GPUTextureRegion));
    SDL_memset(imageLevelDescriptions   , 0, sizeof(imageLevelDescriptions));

    if (!transcoder.start_transcoding(basisu_data, (uint32_t)size))
        return NULL;

    if (!transcoder.get_image_info(basisu_data, (uint32_t)size, img_info, 0))
        return NULL;

    if (img_info.m_width == 0 || img_info.m_height == 0)
        return NULL;
    
    basisTexFmt = transcoder.get_basis_tex_format(basisu_data, (uint32_t)size);
    fmt = BasisTexToTranscoderFormat(basisTexFmt, img_info.m_alpha_flag, isNormal, isMetallicRoughness);
    bytes_per_block = basist::basis_get_bytes_per_block_or_pixel(fmt);
    
    // uncompressed targets (RGBA32) are sized and transcoded in pixels, block formats in 4x4 blocks
    bool uncompressed = basist::basis_transcoder_format_is_uncompressed(fmt);
    // the top skip levels are not transcoded, level 0 below is file level skip
    uint32_t skip = basisu::minimum(skipMips, img_info.m_total_levels - 1u);
    uint32_t keptLevels = img_info.m_total_levels - skip;
    const uint32_t blockDim = BasisFormatBlockDim(BasisToSDLPixelFormat(fmt));
    imageDataLength = 0;
    for (uint32_t i = 0; i < keptLevels && i < 16u; i++)
    {
        levelDesc = &imageLevelDescriptions[i];
        uint32_t sourceBlocks = 0; // the file's own block size, the target can differ (XUASTC 8x8 to BC7)
        transcoder.get_image_level_desc(basisu_data, (uint32_t)size, 0, i + skip,
                                        levelDesc->width, levelDesc->height, sourceBlocks);
        levelDesc->blocks = uncompressed ? levelDesc->width * levelDesc->height
                                         : ((levelDesc->width + blockDim - 1u) / blockDim) * ((levelDesc->height + blockDim - 1u) / blockDim);
        imageDataLength += levelDesc->blocks * bytes_per_block;
    }
    uint32_t baseWidth  = imageLevelDescriptions[0].width;
    uint32_t baseHeight = imageLevelDescriptions[0].height;
    
    texDesc.type                 = SDL_GPU_TEXTURETYPE_2D;
    texDesc.format               = BasisToSDLPixelFormat(fmt);
    texDesc.width                = baseWidth;
    texDesc.height               = baseHeight;
    texDesc.layer_count_or_depth = 1;
    texDesc.num_levels           = (int)basisu::minimum(keptLevels, 8u);
    texDesc.sample_count         = SDL_GPU_SAMPLECOUNT_1;
    texDesc.usage                = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    texDesc.props                = 0;

    GPUUploadBatch ownBatch;
    if (!batch)
    {
        batch = &ownBatch;
        GPUUploadBatch_Begin(batch);
    }
    else if (batch->numTransfers == GPU_UPLOAD_BATCH_MAX)
    {
        GPUUploadBatch_End(batch);
        GPUUploadBatch_Begin(batch);
    }
    if (!batch->pass) return NULL;
    uploadCmdBuf = batch->cmd;
    copyPass     = batch->pass;
    (void)uploadCmdBuf;
    
    result = SDL_CreateGPUTexture(gpuDevice, &texDesc);
    // CHECK_CREATE(result, "Compressed Texture");
    
    transferBufferCreateInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    transferBufferCreateInfo.size  = imageDataLength;
    
    textureTransferBuffer = SDL_CreateGPUTransferBuffer(gpuDevice, &transferBufferCreateInfo);
    textureTransferPtr = (Uint8*)SDL_MapGPUTransferBuffer(gpuDevice, textureTransferBuffer, false);
    ptr = textureTransferPtr;
    
    for (int i = 0; i < texDesc.num_levels; i++) 
    {
        levelDesc = &imageLevelDescriptions[i];
        required_size = levelDesc->blocks * bytes_per_block;
        res = transcoder.transcode_image_level(basisu_data, (uint32_t)size, 0, (uint32_t)i + skip, ptr, required_size / bytes_per_block, fmt, 0);  
        assert(res);
        ptr += required_size;
    }
    
    SDL_UnmapGPUTransferBuffer(gpuDevice, textureTransferBuffer);
    imageDataLength = 0;
    
    for (int i = 0; i < texDesc.num_levels; i++)
    {
        levelDesc = &imageLevelDescriptions[i];
        
        textureTransferInfo.transfer_buffer = textureTransferBuffer;
        textureTransferInfo.offset = imageDataLength;
        uint32_t mipWidth = basisu::maximum(texDesc.width >> i, 1u);
        uint32_t mipHeight = basisu::maximum(texDesc.height >> i, 1u);
        // block compressed: the region covers exactly the level's transcoded blocks, clamped to the mip
        // (a region past the data reads outside the transfer buffer, webgpu rejects that)
        uint32_t blockWidth  = basisu::minimum((levelDesc->width + blockDim - 1u) / blockDim * blockDim, mipWidth);
        uint32_t blockHeight = basisu::minimum((levelDesc->height + blockDim - 1u) / blockDim * blockDim, mipHeight);

        textureRegion.texture = result;
        textureRegion.w = IsBlockCompressedSDLFormat(texDesc.format) ? blockWidth : levelDesc->width;
        textureRegion.h = IsBlockCompressedSDLFormat(texDesc.format) ? blockHeight : levelDesc->height;
        textureRegion.d = 1;
        textureRegion.mip_level = i;
        
        SDL_UploadToGPUTexture(copyPass, &textureTransferInfo, &textureRegion, false);
        imageDataLength += levelDesc->blocks * bytes_per_block;
    }
    
    batch->transfers[batch->numTransfers++] = textureTransferBuffer; // released when the batch ends
    if (batch == &ownBatch) GPUUploadBatch_End(batch);
    (void)fence;
    
    *width  = (int)baseWidth;
    *height = (int)baseHeight;
    *format = texDesc.format;
    if (mipLevels) *mipLevels = texDesc.num_levels;
    return result;
}

void* BasisuDecodeImageRGBA(
    const void* basisu_data,
    uint64_t size,
    int* width,
    int* height)
{
    basist::basisu_transcoder transcoder;
    basist::basisu_image_info img_info;
    transcoder.start_transcoding(basisu_data, (uint32_t)size);
    transcoder.get_image_info(basisu_data, (uint32_t)size, img_info, 0);

    uint32_t levelWidth = 0, levelHeight = 0, levelBlocks = 0;
    transcoder.get_image_level_desc(basisu_data, (uint32_t)size, 0, 0, levelWidth, levelHeight, levelBlocks);

    size_t outputSize = (size_t)levelWidth * (size_t)levelHeight * 4u;
    void* output = AllocTLSF(outputSize);
    if (!output)
        return nullptr;

    bool ok = transcoder.transcode_image_level(basisu_data, (uint32_t)size, 0, 0, output,
                                               (uint32_t)(outputSize / 4u),
                                               basist::transcoder_texture_format::cTFRGBA32, 0);
    if (!ok)
        return nullptr;

    *width = (int)levelWidth;
    *height = (int)levelHeight;
    return output;
}

void* BasisuDecodeLevelRGBA(
    const void* basisu_data,
    uint64_t size,
    uint32_t imageIndex,
    uint32_t level,
    int* width,
    int* height)
{
    basist::basisu_transcoder transcoder;
    basist::basisu_image_info img_info;
    if (!transcoder.start_transcoding(basisu_data, (uint32_t)size)) return nullptr;
    if (!transcoder.get_image_info(basisu_data, (uint32_t)size, img_info, imageIndex)) return nullptr;
    if (level >= img_info.m_total_levels) return nullptr;

    uint32_t levelWidth = 0, levelHeight = 0, levelBlocks = 0;
    transcoder.get_image_level_desc(basisu_data, (uint32_t)size, imageIndex, level, levelWidth, levelHeight, levelBlocks);
    if (levelWidth == 0 || levelHeight == 0) return nullptr;

    size_t outputSize = (size_t)levelWidth * (size_t)levelHeight * 4u;
    void* output = AllocTLSF(outputSize);
    if (!output) return nullptr;

    bool ok = transcoder.transcode_image_level(basisu_data, (uint32_t)size, imageIndex, level, output,
                                               (uint32_t)(outputSize / 4u),
                                               basist::transcoder_texture_format::cTFRGBA32, 0);
    if (!ok)
    {
        DeAllocTLSF(output);
        return nullptr;
    }

    *width = (int)levelWidth;
    *height = (int)levelHeight;
    return output;
}

} // extern c
