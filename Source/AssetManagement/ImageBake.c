
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>

#include "Include/GLTFParser.h"
#include "Include/FileSystem.h"
#include "Include/CTex.h"
#include "Include/Algorithm.h"
#include "Include/Graphics.h"
#include "Include/Async.h"
#include "Include/Platform.h"
#include "Include/ParallelFor.h"
#include "Include/BasisBinding.h"
#include "Include/BasisCompressWrapper.h"
#include "Include/Random.h"
#include "Include/ImageBake.h"

#define BDC_FILE_VERSION 1
#define BDC_MAX_IMAGES   (1u << 16)

// one image's basis-compress job: resolved path/type up front (pass 1), compressed in
// parallel (pass 2), metadata written back out in original order (pass 3)
typedef struct SceneImageCompressJob_
{
    char srcPath[2048]; // empty means "no source path", write the placeholder cache entry
    char outPath[2048];
    s32  type;
    s32  maxSide; // the size rule below, 0: as the source
    s32  result; // basis_compress_file return code, filled in by pass 2
} SceneImageCompressJob;

// Caps concurrent image decode+compress, process-wide. basis_compress_file loads the full
// uncompressed source first (stbi_load) - a 4K RGBA8 source alone is 64MB - and this runs
// nested under bundle- and image-level ParallelFor, so an uncapped batch can hold gigabytes
// of source buffers at once and exhaust the TLSF heap (fixed 2GB).
static SDL_Semaphore* gImageCompressSlots;
static SDL_SpinLock    gImageCompressSlotsInitLock;

static bool SharedBasisIsCurrent(const char* src, const char* basisPath, s32 maxSide);

static SDL_Semaphore* GetImageCompressSlots(void)
{
    SDL_LockSpinlock(&gImageCompressSlotsInitLock);
    if (!gImageCompressSlots) {
        // each slot can hold tens of MB, stay  conservative
        u32 cap = Clampu32((u32)SDL_GetNumLogicalCPUCores(), 1u, 8u);
        gImageCompressSlots = SDL_CreateSemaphore(cap);
    }
    SDL_Semaphore* sem = gImageCompressSlots;
    SDL_UnlockSpinlock(&gImageCompressSlotsInitLock);
    return sem;
}

// progress of the compression, index 0: this platform's textures (a load waits for them), 1: mobile variants
// (background). both reset when a new batch starts on an idle counter
static SDL_AtomicInt gBakeDone[2];
static SDL_AtomicInt gBakeTotal[2];
static SDL_SpinLock  gBakeCountLock;

bool ImageBake_Progress(bool mobile, u32* done, u32* total)
{
    *done  = (u32)SDL_GetAtomicInt(&gBakeDone[mobile]);
    *total = (u32)SDL_GetAtomicInt(&gBakeTotal[mobile]);
    return *done < *total;
}

// compresses into a unique temp file and renames, so a reader never sees a half written file and two
// batches that share an image never write into the same file
static void SceneImageCompressRun(SceneImageCompressJob* job)
{
    static SDL_AtomicInt sSerial;
    char tmpPath[2048 + 24];
    s32 outLen = (s32)StringLengthSafe(job->outPath, sizeof(job->outPath));
    SmallMemCpy(tmpPath, job->outPath, outLen);
    char* p = tmpPath + outLen;
    p += IntToString(p, (s64)SDL_AddAtomicInt(&sSerial, 1), 0);
    SmallMemCpy(p, ".tmp", 5);

    const s32 quality = 0; // 100 is max
    SDL_Semaphore* slots = GetImageCompressSlots();
    SDL_WaitSemaphore(slots);
    // multithreaded=false: many images compress at once, each call stays single threaded
    job->result = basis_compress_file(job->srcPath, tmpPath, job->type, 16, quality, -1, false, job->maxSide);
    SDL_SignalSemaphore(slots);

    if (job->result || !RenameFile(tmpPath, job->outPath))
    {
        AX_WARN("basis compress failed: %s (%d)", job->srcPath, job->result);
        if (!job->result) job->result = -1;
        RemoveFile(tmpPath);
    }
}

typedef struct CompressBatch_
{
    SceneImageCompressJob* jobs;
    u32           count;
    bool          background; // owns jobs and itself, the last thread frees them
    SDL_AtomicInt next;
    SDL_AtomicInt threads;
} CompressBatch;

static int CompressThread(void* userData)
{
    CompressBatch* batch = (CompressBatch*)userData;
    bool background = batch->background;
    if (background) SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);

    for (;;)
    {
        u32 i = (u32)SDL_AddAtomicInt(&batch->next, 1);
        if (i >= batch->count) break;
        SceneImageCompressJob* job = &batch->jobs[i];
        if (job->srcPath[0] == '\0') continue;

        // mobile variants start after every texture this platform is waiting for
        u32 done, total;
        while (background && ImageBake_Progress(false, &done, &total))
            SDL_Delay(50);

        // another batch can have written it while this one was queued
        if (!background || !SharedBasisIsCurrent(job->srcPath, job->outPath, job->maxSide))
            SceneImageCompressRun(job);
        SDL_AddAtomicInt(&gBakeDone[background], 1);
    }

    if (background && SDL_AddAtomicInt(&batch->threads, -1) == 1)
    {
        AX_LOG("background mobile basis batch done: %d jobs", batch->count);
        SDL_free(batch->jobs);
        SDL_free(batch);
    }
    return 0;
}

static void AddBakeTotal(const SceneImageCompressJob* jobs, u32 count, u32 counter)
{
    u32 numValid = 0u;
    for (u32 i = 0; i < count; i++) numValid += jobs[i].srcPath[0] != '\0';

    SDL_LockSpinlock(&gBakeCountLock);
    if (SDL_GetAtomicInt(&gBakeDone[counter]) >= SDL_GetAtomicInt(&gBakeTotal[counter]))
    {
        SDL_SetAtomicInt(&gBakeDone[counter], 0);
        SDL_SetAtomicInt(&gBakeTotal[counter], 0);
    }
    SDL_AddAtomicInt(&gBakeTotal[counter], (s32)numValid);
    SDL_UnlockSpinlock(&gBakeCountLock);
}

// blocks until every job is compressed. own threads instead of ParallelFor: a main thread ParallelFor runs
// queued pool ranges while it waits, and would pick up a compression that takes seconds
static void CompressNow(SceneImageCompressJob* jobs, u32 count)
{
    if (count == 0u) return;
    AddBakeTotal(jobs, count, 0u);
    CompressBatch batch = { .jobs = jobs, .count = count };

#ifndef IS_WEB
    SDL_Thread* threads[8];
    u32 numThreads = Minu32(Minu32((u32)SDL_GetNumLogicalCPUCores(), 8u), count) - 1u;
    for (u32 i = 0; i < numThreads; i++)
        threads[i] = SDL_CreateThread(CompressThread, "BasisCompress", &batch);
#endif
    CompressThread(&batch);
#ifndef IS_WEB
    for (u32 i = 0; i < numThreads; i++)
        SDL_WaitThread(threads[i], NULL);
#endif
}

// takes ownership of jobs (SDL_malloc'd), compresses them on detached low priority threads. quitting
// midway is fine, the next load bakes what is missing
static void CompressInBackground(SceneImageCompressJob* jobs, u32 count)
{
    if (count == 0u) { SDL_free(jobs); return; }
    AddBakeTotal(jobs, count, 1u);

    CompressBatch* batch = (CompressBatch*)SDL_calloc(1, sizeof(CompressBatch));
    batch->jobs       = jobs;
    batch->count      = count;
    batch->background = true;

#ifdef IS_WEB
    CompressThread(batch);
#else
    u32 numThreads = Clampu32((u32)SDL_GetNumLogicalCPUCores() / 4u, 1u, 4u);
    SDL_SetAtomicInt(&batch->threads, (s32)numThreads);
    for (u32 i = 0; i < numThreads; i++)
    {
        SDL_Thread* thread = SDL_CreateThread(CompressThread, "BasisMobile", batch);
        if (thread) SDL_DetachThread(thread);
        else CompressThread(batch); // run it here, keeps the thread count right
    }
#endif
}

// basis texture type of a scene image from the materials using it: 1 normal, 2 metallic
// roughness, 0 albedo. base color wins, any albedo use makes it neither normal nor MR
static s32 SceneImageType(const SceneBundle* scene, s32 image)
{
    bool isNormal = false;
    bool isMR     = false;
    for (s32 j = 0; j < scene->numMaterials; j++)
    {
        const AMaterial* m = &scene->materials[j];
        if (m->baseColorTexture.index < scene->numTextures &&
            scene->textures[m->baseColorTexture.index].source == image)
            return 0;

        if (m->textures[0].index < scene->numTextures)
            isNormal |= (scene->textures[m->textures[0].index].source == image);

        if (m->metallicRoughnessTexture.index < scene->numTextures)
            isMR |= (scene->textures[m->metallicRoughnessTexture.index].source == image);

        if (m->specularTexture.index < scene->numTextures)
            isMR |= (scene->textures[m->specularTexture.index].source == image);
    }
    return (isNormal ? 1 : 0) | (isMR ? 2 : 0);
}

// size rule of the baked textures, the source files stay as they are:
//   color (albedo): the cap of Assets/TextureSizes.txt, unlisted images keep their size
//   metallic roughness: half of the albedo it is used with, after that cap
#define TEXTURE_SIZES_FILE "Assets/TextureSizes.txt"

// "<pixels> <part of the source path>" per line, the first match wins. 0: no cap
static s32 AlbedoCap(const char* src)
{
    char path[2048];
    s32 length = 0;
    for (; src[length] && length < (s32)sizeof(path) - 1; length++) path[length] = src[length] == '\\' ? '/' : src[length];
    path[length] = '\0';

    char* text = (char*)SDL_LoadFile(TEXTURE_SIZES_FILE, NULL);
    if (!text) return 0;
    s32 cap = 0;
    for (char* line = text; line && !cap; )
    {
        char* next = SDL_strchr(line, '\n');
        if (next) *next++ = '\0';
        char* part = NULL;
        long pixels = *line == '#' ? 0 : SDL_strtol(line, &part, 10);
        if (pixels > 0 && part)
        {
            while (*part == ' ') part++;
            char* end = part + SDL_strlen(part);
            while (end > part && (end[-1] == '\r' || end[-1] == ' ')) *--end = '\0';
            if (*part && SDL_strcasestr(path, part)) cap = (s32)pixels;
        }
        line = next;
    }
    SDL_free(text);
    return cap;
}

// longest side the baked image may have, 0: no limit. type: SceneImageType
static s32 SceneImageMaxSide(const SceneBundle* scene, s32 image, s32 type)
{
    const char* src = scene->images[image].path;
    if (!src || src[0] == '\0') return 0;
    if ((type & 3) == 0) return AlbedoCap(src);
    if ((type & 3) != 2) return 0;

    s32 side = 0;
    for (s32 j = 0; j < scene->numMaterials; j++)
    {
        const AMaterial* m = &scene->materials[j];
        bool here = (m->metallicRoughnessTexture.index < scene->numTextures &&
                     scene->textures[m->metallicRoughnessTexture.index].source == image) ||
                    (m->specularTexture.index < scene->numTextures &&
                     scene->textures[m->specularTexture.index].source == image);
        if (!here || m->baseColorTexture.index >= scene->numTextures) continue;
        s32 albedo = scene->textures[m->baseColorTexture.index].source;
        if (albedo < 0 || albedo >= scene->numImages || !scene->images[albedo].path) continue;
        s32 albedoSide = basis_source_longest_side(scene->images[albedo].path);
        s32 cap = AlbedoCap(scene->images[albedo].path);
        if (cap && albedoSide > cap) albedoSide = cap;
        side = Maxs32(side, albedoSide / 2); // shared by materials: the largest of them
    }
    return side;
}

void SaveSceneImages(SceneBundle* scene, const char* savePath, bool deleteRemaining)
{
    char baseDir[2048], name[512], bdcPath[2048];
    u32 numImages = scene->numImages > 0 ? (u32)scene->numImages : 0u;
    if (numImages == 0) return;
    // .bdc path
    s32 len = StringLengthSafe(savePath, sizeof(bdcPath));
    SmallMemCpy(bdcPath, savePath, len);
    bdcPath[len] = '\0';
    ChangeExtension(bdcPath, len, "bdc");

    GetBaseDir(savePath, baseDir);

    basis_encoder_init();
    AX_LOG("save scene images start: %s images:%d", savePath, numImages);
    MemoryLogUsage("save scene images start");

    SceneImageCompressJob* jobs = // the second half holds the mobile variant of each image
        (SceneImageCompressJob*)SDL_calloc(Maxu32(numImages, 1u) * 2u, sizeof(SceneImageCompressJob));

    // Pass 1 (serial, cheap): resolve each image's source/output path and normal/MR type -
    // just string building and material scans, no compression happens here yet.
    for (s32 i = 0; i < scene->numImages; i++)
    {
        SceneImageCompressJob* job = &jobs[i];
        const char* src = scene->images[i].path;
        if (src == NULL || src[0] == '\0')
        {
            job->srcPath[0] = '\0';
            continue;
        }

        s32 srcLen = (s32)StringLengthSafe(src, sizeof(job->srcPath) - 1);
        SmallMemCpy(job->srcPath, src, srcLen);
        job->srcPath[srcLen] = '\0';

        // build output path = baseDir + name + ".basis"
        s32 baseLen = (s32)StringLengthSafe(baseDir, sizeof(baseDir));
        SmallMemCpy(job->outPath, baseDir, baseLen);

        s32 nameLen = GetFileNameNoExt(job->srcPath, name);
        SmallMemCpy(job->outPath + baseLen, name, nameLen);
        SmallMemCpy(job->outPath + baseLen + nameLen, BASIS_EXT_DESKTOP, sizeof(BASIS_EXT_DESKTOP));

        job->type = SceneImageType(scene, i);
        job->maxSide = SceneImageMaxSide(scene, i, job->type);
        AX_LOG("output path: %s", job->outPath);

        // the mobile variant of the same image (XUASTC 8x8), name.m.basis
        SceneImageCompressJob* mobile = &jobs[numImages + (u32)i];
        SmallMemCpy(mobile->srcPath, job->srcPath, srcLen + 1);
        SmallMemCpy(mobile->outPath, baseDir, baseLen);
        SmallMemCpy(mobile->outPath + baseLen, name, nameLen);
        SmallMemCpy(mobile->outPath + baseLen + nameLen, BASIS_EXT_MOBILE, sizeof(BASIS_EXT_MOBILE));
        mobile->type = job->type | BASIS_TEXTURE_FLAG_MOBILE;
        mobile->maxSide = job->maxSide;
    }

    // Pass 2 (parallel): desktop variants block the load, mobile variants follow in the background
    AX_LOG("save scene images compress: %d images", numImages);
    u64 compressTicks = SDL_GetTicks();
    // a caller that deletes the sources needs both variants before that
    CompressNow(jobs, deleteRemaining ? numImages * 2u : numImages);
    AX_LOG("save scene images compress finished ms:%llu", (unsigned long long)(SDL_GetTicks() - compressTicks));
    MemoryLogUsage("save scene images compressed");

    if (!deleteRemaining)
    {
        SceneImageCompressJob* mobileJobs = (SceneImageCompressJob*)SDL_malloc(numImages * sizeof(SceneImageCompressJob));
        MemCopy(mobileJobs, jobs + numImages, numImages * sizeof(SceneImageCompressJob));
        CompressInBackground(mobileJobs, numImages);
    }

    // Pass 3 (serial): write the .bdc metadata in original order
    CTexWriter w;
    CTexWriterBegin(&w, bdcPath, "bdc", BDC_FILE_VERSION);
    CTexPushKey(&w, "images");
    CTexPushInt(&w, (s64)numImages);
    for (u32 i = 0; i < numImages; i++)
    {
        SceneImageCompressJob* job = &jobs[i];
        if (job->srcPath[0] == '\0') AX_WARN("scene image has no path, writing empty cache entry index:%d", i);
        else if (job->result)        AX_WARN("Failed: %s (%d)", job->srcPath, job->result);

        CTexPushKey(&w, "image");
        CTexPushStr(&w, job->srcPath);
        CTexPushInt(&w, job->srcPath[0] ? (s64)job->type : 0);

        if (deleteRemaining && job->srcPath[0]) RemoveFile(job->srcPath);
    }
    CTexWriterEnd(&w);
    SDL_free(jobs);
}

typedef struct ScaneImgCompTaskData_
{
    SceneBundle* scene; 
    char* savePath; 
    bool deleteRemaining;
} ScaneImgCompTaskData;

static s32 SaveSceneImagesTask(void* userData)
{
    ScaneImgCompTaskData* taskData = (ScaneImgCompTaskData*)userData;
    SaveSceneImages(taskData->scene, taskData->savePath, taskData->deleteRemaining);
    SDL_free(taskData->savePath);
    SDL_free(taskData);
    return 1;
}

// unusded for now 
void SaveSceneImagesAsync(SceneBundle* scene, const char* path, bool deleteRemaining, AsyncCallback callback)
{
    if (!scene || !path || path[0] == '\0')
    {
        AX_WARN("Texture compress task invalid arguments");
        return;
    }

    ScaneImgCompTaskData* taskData = (ScaneImgCompTaskData*)SDL_malloc(sizeof(ScaneImgCompTaskData));
    if (!taskData)
    {
        AX_WARN("Texture compress task allocation failed");
        return;
    }

    int newLen = StringLength(path);
    char* savePath = (char*)SDL_malloc(newLen + 1);
    if (!savePath)
    {
        SDL_free(taskData);
        AX_WARN("Texture compress path allocation failed");
        return;
    }
    MemCopy(savePath, path, newLen + 1);
    *taskData = (ScaneImgCompTaskData){
        .scene = scene,
        .savePath = savePath,
        .deleteRemaining = deleteRemaining
    };
    AsyncRun("SaveSceneImages", SaveSceneImagesTask, callback, taskData);
}

typedef struct SceneImageLoadJob_
{
    Texture* dst;
    char     basisPath[2048];
    s32      textureType;
    u8       failed; // set by SceneImageLoadJobRun; index-owned, safe to read back without a race
} SceneImageLoadJob;

// worker thread: the actual slow part - its own SDL_GPU command buffer/create/submit/fence-wait,
// which is exactly the multithreading model SDL_GPU supports (each thread its own command buffer)
static void SceneImageLoadJobRun(void* userData, GPUUploadBatch* batch)
{
    SceneImageLoadJob* job = (SceneImageLoadJob*)userData;

    u64 size = FileSize(job->basisPath);
    void* mem = SDL_malloc(size);
    if (!mem || size == 0)
    {
        const char* reason = size == 0 ? "BasisFileNotExist" : "OSAllocFailed";
        AX_WARN("%s fileSize:%llu, path:%s", reason, size, job->basisPath);
        *job->dst = rCreateTexture(32, 32, NULL, TEX_FMT_8UNORM1, 0, TEX_SAMPLER, "BasisNotFound");
        job->failed = 1;
        return;
    }

    void* basisData = ReadAllFile(job->basisPath, mem, size);
    s32 isNormal           = job->textureType & 1;
    s32 isMetallicRoughness = (job->textureType >> 1) & 1;

    job->dst->buffer     = basisData;
    job->dst->bufferSize = size;
    job->dst->handle = BasisuMakeImageSkip(basisData, size, &job->dst->width, &job->dst->height, &job->dst->format,
                                           &job->dst->mipLevels, (u8)isNormal, (u8)isMetallicRoughness, batch, BASISU_SCENE_MIP_SKIP);

    if (!job->dst->handle)
    {
        AX_WARN("basis gpu texture creation failed size:%llu dimensions:%dx%d path:%s",
                size, job->dst->width, job->dst->height, job->basisPath);
        SDL_free(mem);
        *job->dst = rCreateTexture(32, 32, NULL, TEX_FMT_8UNORM1, 0, TEX_SAMPLER, "BasisNotFound");
        job->failed = 1;
    }
}

static void SceneImageLoadRange(u32 begin, u32 end, void* userData)
{
    SceneImageLoadJob* jobs = (SceneImageLoadJob*)userData;
    // one command buffer and fence for the whole range instead of one per texture
    GPUUploadBatch batch;
    GPUUploadBatch_Begin(&batch);
    for (u32 j = begin; j < end; j++)
        SceneImageLoadJobRun(&jobs[j], &batch);
    GPUUploadBatch_End(&batch);
}

// result: 1 fine, 2 some file is not exist, 3 not enough images for scene
s32 LoadSceneImages(const char* texturePath, Texture* textures, s32 numImages)
{
    if (numImages <= 0)
        return 1;

    CTexReader r;
    if (!CTexReaderOpen(&r, texturePath, "bdc", BDC_FILE_VERSION))
    {
        CTexReaderClose(&r);
        return 0;
    }

    char buffer[2048];
    char baseDir[2048];
    char fileName[512];
    GetBaseDir(texturePath, baseDir);
    s32 baseLen = (s32)StringLengthSafe(baseDir, sizeof(baseDir));

    s32 result = 1;
    s32 fileNumImages = (s32)CTexReadCount(&r, "images", BDC_MAX_IMAGES);
    if (fileNumImages != numImages)
    {
        AX_WARN("basis file num images not equal to requested numImages. file: %d, requested: %d", fileNumImages, numImages);
        numImages = Mins32(fileNumImages, numImages); // textures holds the requested count
        result = 3;
    }

    // Pass 1 (serial - metadata is one sequential text stream): resolve each image's basis path.
    // SDL_malloc'd, not arena - this can run on a worker thread, arenas are a per-thread bump pointer.
    SceneImageLoadJob* jobs = (SceneImageLoadJob*)SDL_malloc((size_t)numImages * sizeof(SceneImageLoadJob));
    u32 numJobs = 0u;

    for (s32 i = 0; i < numImages; i++)
    {
        s32 pathLen = 0, textureType = 0;
        if (CTexReadLine(&r, "image"))
        {
            pathLen     = CTexReadStr(&r, buffer, sizeof(buffer));
            textureType = (s32)CTexReadInt(&r);
        }
        textures[i].type     = (u32)textureType;
        textures[i].channels = (textureType & 3u) ? 2u : 4u;

        if (r.failed || pathLen <= 0)
        {
            AX_WARN("basis metadata ended early index:%d, file:%s", i, texturePath);
            textures[i] = rCreateTexture(32, 32, NULL, TEX_FMT_8UNORM1, 0, TEX_SAMPLER, "BasisNoMetadata");
            result = 3;
            continue;
        }

        GetFileNameNoExt(buffer, fileName);
        s32 nameLen = (s32)StringLengthSafe(fileName, sizeof(fileName));
        if (nameLen <= 0)
        {
            AX_WARN("basis metadata has empty image path index:%d, file:%s", i, texturePath);
            textures[i] = rCreateTexture(32, 32, NULL, TEX_FMT_8UNORM1, 0, TEX_SAMPLER, "BasisNoMetadata");
            result = 3;
            continue;
        }

        SceneImageLoadJob* job = &jobs[numJobs];
        if (baseLen + nameLen + (s32)sizeof(BASIS_EXT_RUNTIME) > (s32)sizeof(job->basisPath))
        {
            AX_WARN("basis path too long index:%d, file:%s", i, texturePath);
            textures[i] = rCreateTexture(32, 32, NULL, TEX_FMT_8UNORM1, 0, TEX_SAMPLER, "BasisNoMetadata");
            result = 2;
            continue;
        }

        SmallMemCpy(job->basisPath, baseDir, baseLen);
        SmallMemCpy(job->basisPath + baseLen, fileName, nameLen);
        SmallMemCpy(job->basisPath + baseLen + nameLen, BASIS_EXT_RUNTIME, sizeof(BASIS_EXT_RUNTIME));
        job->dst         = &textures[i];
        job->textureType = textureType;
        job->failed      = 0;
        numJobs++;
    }
    CTexReaderClose(&r);

    // Pass 2 (parallel): fan every resolved image out via ParallelFor.
    ParallelFor(numJobs, 1u, SceneImageLoadRange, jobs);

    u32 failedCount = 0u;
    for (u32 j = 0; j < numJobs; j++)
        if (jobs[j].failed) { result = 2; failedCount++; }

        // Direct "this bundle will show placeholders" signal - one line per bundle instead of
        // hunting through the per-image warnings above for how many actually failed.
        u32 skippedInMetadata = (u32)numImages - numJobs;
        if (failedCount > 0 || skippedInMetadata > 0)
            AX_WARN("LoadSceneImages: %s -> %d/%d images failed to load (%d bad metadata, %d decode/GPU failures)",
                    texturePath, failedCount + skippedInMetadata, numImages, skippedInMetadata, failedCount);

        SDL_free(jobs);
        return result;
}

#ifndef BAKE_ASSETS
// a bundle with a .bdc bakes again what is missing or out of date: a changed source, the size rule, a .m.basis that
// was never written. desktop files are waited for, mobile ones follow in the background. an image whose source was
// deleted after its bake stays as it is
static void BakeBundleStaleImages(SceneBundle* scene, const char* bdcPath)
{
    u32 numImages = scene->numImages > 0 ? (u32)scene->numImages : 0u;
    if (numImages == 0u) return;

    char baseDir[2048], name[512];
    GetBaseDir(bdcPath, baseDir);
    s32 baseLen = (s32)StringLengthSafe(baseDir, sizeof(baseDir));
    SceneImageCompressJob* jobs = (SceneImageCompressJob*)SDL_calloc(numImages, sizeof(SceneImageCompressJob));
    SceneImageCompressJob* desktop = (SceneImageCompressJob*)SDL_calloc(numImages, sizeof(SceneImageCompressJob));
    u32 numJobs = 0u, numDesktop = 0u;
    for (u32 i = 0; i < numImages; i++)
    {
        const char* src = scene->images[i].path;
        if (!src || src[0] == '\0' || !FileExist(src)) continue;

        s32 nameLen = GetFileNameNoExt(src, name);
        if (baseLen + nameLen + (s32)sizeof(BASIS_EXT_MOBILE) > (s32)sizeof(jobs->outPath)) continue;
        s32 type = SceneImageType(scene, (s32)i);
        s32 maxSide = SceneImageMaxSide(scene, (s32)i, type);
        s32 srcLen = (s32)StringLengthSafe(src, sizeof(jobs->srcPath) - 1);
        for (u32 variant = 0; variant < 2u; variant++)
        {
            bool mobile = variant == 1u;
            SceneImageCompressJob* job = mobile ? &jobs[numJobs] : &desktop[numDesktop];
            const char* extension = mobile ? BASIS_EXT_MOBILE : BASIS_EXT_DESKTOP;
            SmallMemCpy(job->outPath, baseDir, baseLen);
            SmallMemCpy(job->outPath + baseLen, name, nameLen);
            SmallMemCpy(job->outPath + baseLen + nameLen, extension, (s32)StringLength(extension) + 1);
            if (SharedBasisIsCurrent(src, job->outPath, maxSide)) continue;

            SmallMemCpy(job->srcPath, src, srcLen);
            job->srcPath[srcLen] = '\0';
            job->type = mobile ? (type | BASIS_TEXTURE_FLAG_MOBILE) : type;
            job->maxSide = maxSide;
            if (mobile) numJobs++;
            else numDesktop++;
        }
    }
    if (numJobs + numDesktop > 0u)
    {
        basis_encoder_init();
        AX_LOG("basis images out of date: %d desktop, %d mobile of %d images (%s)", numDesktop, numJobs, numImages, bdcPath);
    }
    CompressNow(desktop, numDesktop);
    SDL_free(desktop);
    CompressInBackground(jobs, numJobs);
}
#endif

// loads the cached basis images of a gltf into a bundle local staging array
s32 LoadBundleImagesFromCache(const char* gltfPath, SceneBundle* bundle, Texture* staging)
{
    char path[1024];
    int pathLen = StringLength(gltfPath);
    MemCopy(path, gltfPath, pathLen + 1);
    ChangeExtension(path, pathLen, "bdc");
#ifndef BAKE_ASSETS
    if (!FileExist(path)) SaveSceneImages(bundle, path, false);
    else                  BakeBundleStaleImages(bundle, path);
#endif
    if (!FileExist(path))
    {
        AX_WARN("bundle has no baked images: %s", path);
        return 1;
    }
    return LoadSceneImages(path, staging, bundle->numImages);
}
/*//////////////////////////////////////////////////////////////////////////*/
/*                         Shared Per Image Basis Cache                     */
/*//////////////////////////////////////////////////////////////////////////*/

// cacheDir/<key>.basis, key = normalized source path (case and slash insensitive) and texture type.
// same source used by many bundles compresses once. the key leaves out file size and time so the web build
// finds the files the desktop baked (Web/assets.txt ships the cache, its sources are halved there):
// BakeSharedBasisImages compresses again when the source is newer than its entry. out: false for path-less images
static bool BuildSharedBasisPath(const char* src, s32 type, const char* cacheDir, bool mobile, char out[2048])
{
    if (!src || src[0] == '\0') return false;

    u64 hash = 14695981039346656037ull;
    for (const char* p = src; *p; p++)
    {
        char c = *p == '\\' ? '/' : ToLower(*p);
        hash = (hash ^ (u64)(unsigned char)c) * 1099511628211ull;
    }
    hash = MurmurHash(hash ^ (u64)type);

    s32 dirLen = StringLengthSafe(cacheDir, 1900);
    SmallMemCpy(out, cacheDir, dirLen);
    char* p = out + dirLen;
    *p++ = '/';
    p += IntToString(p, (s64)(hash >> 1), 0);
    if (mobile) SmallMemCpy(p, BASIS_EXT_MOBILE, sizeof(BASIS_EXT_MOBILE));
    else        SmallMemCpy(p, BASIS_EXT_DESKTOP, sizeof(BASIS_EXT_DESKTOP));
    return true;
}

// the entry this build loads: the mobile variant on android and web, the desktop one elsewhere
bool SharedBasisImagePath(const char* imagePath, int type, const char* cacheDir, char out[2048])
{
    return BuildSharedBasisPath(imagePath, type, cacheDir, BASIS_MOBILE_CONTENT != 0, out);
}

// a cache entry is current when it exists, is not older than its source and has the size the rule asks for
static bool SharedBasisIsCurrent(const char* src, const char* basisPath, s32 maxSide)
{
    SDL_PathInfo srcInfo, basisInfo;
    if (!SDL_GetPathInfo(basisPath, &basisInfo)) return false;
    if (!SDL_GetPathInfo(src, &srcInfo)) return true;
    if (basisInfo.modify_time < srcInfo.modify_time) return false;
    s32 want = basis_source_longest_side(src);
    if (!want) return true; // not a format whose size is known (dds)
    if (maxSide && want > maxSide) want = maxSide;
    s32 have = basis_file_longest_side(basisPath);
    return !have || have == want;
}

void BakeSharedBasisImages(SceneBundle* bundle, const char* cacheDir)
{
    u32 numImages = bundle->numImages > 0 ? (u32)bundle->numImages : 0u;
    if (numImages == 0u) return;
#ifdef BAKE_ASSETS
    (void)cacheDir; // prebaked assets (web): the cache ships with the build, LoadSharedBasisImages warns about missing entries
    return;
#endif

    // SDL_calloc, not arena: this can run on a worker thread. two jobs per image: the desktop and the mobile variant
    SceneImageCompressJob* jobs = (SceneImageCompressJob*)SDL_calloc(numImages * 2u, sizeof(SceneImageCompressJob));
    u32 numJobs = 0u;
    for (u32 i = 0; i < numImages; i++)
    {
        const char* src = bundle->images[i].path;
        s32 type = SceneImageType(bundle, (s32)i);
        s32 maxSide = SceneImageMaxSide(bundle, (s32)i, type);
        for (u32 variant = 0; variant < 2u; variant++)
        {
            SceneImageCompressJob* job = &jobs[numJobs];
            bool mobile = variant == 1u;
            job->type = mobile ? (type | BASIS_TEXTURE_FLAG_MOBILE) : type;
            job->maxSide = maxSide;
            if (!BuildSharedBasisPath(src, type, cacheDir, mobile, job->outPath) || SharedBasisIsCurrent(src, job->outPath, maxSide))
                continue;

            s32 srcLen = StringLengthSafe(src, sizeof(job->srcPath) - 1);
            SmallMemCpy(job->srcPath, src, srcLen);
            job->srcPath[srcLen] = '\0';
            numJobs++;
        }
    }

    if (numJobs == 0u)
    {
        SDL_free(jobs);
        return;
    }

    EnsurePath(jobs[0].outPath);
    basis_encoder_init();

    // move this platform's jobs to the front, the other variant follows in the background
    u32 numNow = 0u;
    SceneImageCompressJob* laterJobs = (SceneImageCompressJob*)SDL_malloc(numJobs * sizeof(SceneImageCompressJob));
    u32 numLater = 0u;
    for (u32 i = 0; i < numJobs; i++)
    {
        bool mobile = (jobs[i].type & BASIS_TEXTURE_FLAG_MOBILE) != 0;
        if (mobile == (BASIS_MOBILE_CONTENT != 0)) jobs[numNow++] = jobs[i];
        else laterJobs[numLater++] = jobs[i];
    }
    CompressNow(jobs, numNow);
    CompressInBackground(laterJobs, numLater);
    AX_LOG("shared basis cache compressed %d image files, %d mobile queued", numNow, numLater);
    SDL_free(jobs);
}

s32 LoadSharedBasisImages(SceneBundle* bundle, const char* cacheDir, Texture* textures)
{
    u32 numImages = bundle->numImages > 0 ? (u32)bundle->numImages : 0u;
    if (numImages == 0u) return 1;

    SceneImageLoadJob* jobs = (SceneImageLoadJob*)SDL_malloc(numImages * sizeof(SceneImageLoadJob));
    u32 numJobs = 0u;
    s32 result = 1;
    for (u32 i = 0; i < numImages; i++)
    {
        s32 type = SceneImageType(bundle, (s32)i);
        textures[i].type     = (u32)type;
        textures[i].channels = (type & 3) ? 2u : 4u;

        SceneImageLoadJob* job = &jobs[numJobs];
        if (!BuildSharedBasisPath(bundle->images[i].path, type, cacheDir, BASIS_MOBILE_CONTENT != 0, job->basisPath))
        {
            AX_WARN("shared basis image has no source path index:%d", i);
            textures[i] = rCreateTexture(32, 32, NULL, TEX_FMT_8UNORM1, 0, TEX_SAMPLER, "BasisNoMetadata");
            result = 2;
            continue;
        }
        job->dst         = &textures[i];
        job->textureType = type;
        job->failed      = 0;
        numJobs++;
    }

    ParallelFor(numJobs, 1u, SceneImageLoadRange, jobs);
    for (u32 j = 0; j < numJobs; j++)
        if (jobs[j].failed) result = 2;

    SDL_free(jobs);
    return result;
}
