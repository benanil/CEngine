// material thumbnails: a sphere shaded on the cpu with the material's images, so no pipeline or scene is
// needed. one worker thread makes them, textures stay in a small cache and file materials also on disk
#include "MaterialPreview.h"
#include "Include/Graphics.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/FileSystem.h"
#include "Include/BasisBinding.h"
#include "Include/DDSTexture.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Math/Math.h"

#include "Extern/stb/stb_image.h"
#include "Extern/stb/stb_image_resize2.h"

#include <SDL3/SDL.h>

#define PREVIEW_SIZE      128
#define PREVIEW_SOURCE    256 // the material images are sampled at this size
#define PREVIEW_SLOTS     256u // a screen of image thumbnails, 64 KB each
#define PREVIEW_SOURCES   6u
#define PREVIEW_FILES     64u
#define PREVIEW_CHECK_MS  1000u
#define PREVIEW_FOLDER    "Cache/MaterialPreviews"
#define PREVIEW_VERSION   2u

typedef enum PreviewState_
{
    Preview_Empty,
    Preview_Wanted,
    Preview_Making,
    Preview_Ready
} PreviewState;

typedef struct Preview_
{
    u64  hash;  // of the material's values
    u64  stamp; // of its image files
    u64  used, checked;
    u32  state;
    bool persist, flat;
    bool hasTexture;
    Texture texture;
    UIImageData image;
    MaterialAsset asset;
} Preview;

// a decoded image at preview size
typedef struct PreviewSource_
{
    char path[MATERIAL_PATH_SIZE];
    s64  time;
    u64  used;
    u8*  pixels;
    int  width, height; // of the file, the pixels are square
} PreviewSource;

typedef struct PreviewJob_
{
    SDL_Thread* thread;
    SDL_AtomicInt done;
    MaterialAsset asset;
    u32  slot;
    u64  hash, stamp;
    bool persist, flat, ok;
    u8   pixels[PREVIEW_SIZE * PREVIEW_SIZE * 4];
} PreviewJob;

typedef struct PreviewFile_
{
    u64  hash; // of the path, 0 empty
    u64  used, checked;
    s64  time;
    bool ok;
    MaterialAsset asset;
} PreviewFile;

static Preview       gPreviews[PREVIEW_SLOTS];
static PreviewSource gSources[PREVIEW_SOURCES]; // the worker's
static PreviewFile   gFiles[PREVIEW_FILES];
static PreviewJob    gJob;

static u64 HashBytes(u64 hash, const void* data, size_t size)
{
    const u8* bytes = (const u8*)data;
    for (size_t i = 0; i < size; i++) hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}

static u64 HashAsset(const MaterialAsset* asset)
{
    u64 hash = 14695981039346656037ull + PREVIEW_VERSION;
    hash = HashBytes(hash, asset->albedo, SDL_strlen(asset->albedo) + 1);
    hash = HashBytes(hash, asset->normal, SDL_strlen(asset->normal) + 1);
    hash = HashBytes(hash, asset->metallicRoughness, SDL_strlen(asset->metallicRoughness) + 1);
    hash = HashBytes(hash, asset->baseColor, sizeof(asset->baseColor));
    hash = HashBytes(hash, &asset->metallic, sizeof(f32));
    hash = HashBytes(hash, &asset->roughness, sizeof(f32));
    hash = HashBytes(hash, &asset->alphaCutoff, sizeof(f32));
    hash = HashBytes(hash, &asset->alphaMode, sizeof(u32));
    return hash | 1u;
}

static s64 FileTime(const char* path)
{
    SDL_PathInfo info;
    return path[0] && SDL_GetPathInfo(path, &info) ? (s64)info.modify_time : 0;
}

static u64 ImageStamp(const MaterialAsset* asset)
{
    s64 times[3] = { FileTime(asset->albedo), FileTime(asset->normal), FileTime(asset->metallicRoughness) };
    return HashBytes(14695981039346656037ull, times, sizeof(times));
}

//------------------------------------------------------------------------
// worker

// rgba8 pixels of any image the engine reads, freed with FreeImage
static u8* DecodeImage(const char* path, int* width, int* height)
{
    size_t length = SDL_strlen(path);
    if (length > 4u && SDL_strcasecmp(path + length - 4u, ".dds") == 0)
    {
        DDSImage image = {0};
        if (!DDSLoadDecompressImage(path, &image)) return NULL;
        *width = (int)image.width;
        *height = (int)image.height;
        return image.pixels;
    }
    if (length > 6u && SDL_strcasecmp(path + length - 6u, ".basis") == 0)
    {
        size_t size = 0;
        void* file = SDL_LoadFile(path, &size);
        if (!file) return NULL;
        // the smallest mip that still fills the thumbnail, a level past the last one decodes nothing
        u8* pixels = NULL;
        for (s32 level = 6; level >= 0 && !pixels; level--)
        {
            pixels = (u8*)BasisuDecodeLevelRGBA(file, size, 0u, (u32)level, width, height);
            if (pixels && level > 0 && *width < PREVIEW_SIZE && *height < PREVIEW_SIZE)
            {
                DeAllocTLSF(pixels);
                pixels = NULL;
            }
        }
        SDL_free(file);
        return pixels;
    }
    int channels;
    return stbi_load(path, width, height, &channels, 4);
}

static void FreeImage(const char* path, u8* pixels)
{
    size_t length = SDL_strlen(path);
    bool engine = (length > 4u && SDL_strcasecmp(path + length - 4u, ".dds") == 0) ||
                  (length > 6u && SDL_strcasecmp(path + length - 6u, ".basis") == 0);
    if (engine) DeAllocTLSF(pixels);
    else stbi_image_free(pixels);
}

static const PreviewSource* LoadSourceEntry(const char* path)
{
    if (!path[0]) return NULL;
    s64 time = FileTime(path);
    if (!time) return NULL;

    PreviewSource* oldest = &gSources[0];
    for (u32 i = 0; i < PREVIEW_SOURCES; i++)
    {
        PreviewSource* source = &gSources[i];
        if (source->pixels && source->time == time && SDL_strcmp(source->path, path) == 0)
        {
            source->used = SDL_GetTicks();
            return source;
        }
        if (source->used < oldest->used) oldest = source;
    }

    int width = 0, height = 0;
    u8* full = DecodeImage(path, &width, &height);
    if (!full) { AX_WARN("material preview can't read %s", path); return NULL; }
    if (!oldest->pixels) oldest->pixels = (u8*)SDL_malloc(PREVIEW_SOURCE * PREVIEW_SOURCE * 4);
    if (oldest->pixels)
    {
        stbir_resize_uint8_linear(full, width, height, 0, oldest->pixels, PREVIEW_SOURCE, PREVIEW_SOURCE, 0, STBIR_RGBA);
        SDL_strlcpy(oldest->path, path, sizeof(oldest->path));
        oldest->time = time;
        oldest->used = SDL_GetTicks();
        oldest->width = width;
        oldest->height = height;
    }
    FreeImage(path, full);
    return oldest->pixels ? oldest : NULL;
}

static const u8* LoadSource(const char* path)
{
    const PreviewSource* source = LoadSourceEntry(path);
    return source ? source->pixels : NULL;
}

static void Sample(const u8* pixels, f32 u, f32 v, f32 out[4])
{
    if (!pixels) return; // out keeps the default
    s32 x = (s32)(u * PREVIEW_SOURCE) & (PREVIEW_SOURCE - 1);
    s32 y = (s32)(v * PREVIEW_SOURCE) & (PREVIEW_SOURCE - 1);
    const u8* texel = pixels + (y * PREVIEW_SOURCE + x) * 4;
    for (u32 i = 0; i < 4u; i++) out[i] = (f32)texel[i] * (1.0f / 255.0f);
}

// an image as it is, for the texture boxes
static bool RenderFlat(const MaterialAsset* asset, u8* pixels)
{
    const PreviewSource* source = LoadSourceEntry(asset->albedo);
    if (!source) return false;
    s32 longest = Maxs32(Maxs32(source->width, source->height), 1);
    s32 width = Maxs32(source->width * PREVIEW_SIZE / longest, 1), height = Maxs32(source->height * PREVIEW_SIZE / longest, 1);
    s32 left = (PREVIEW_SIZE - width) / 2, top = (PREVIEW_SIZE - height) / 2;
    MemSet(pixels, 0, PREVIEW_SIZE * PREVIEW_SIZE * 4);
    for (s32 y = 0; y < height; y++)
    for (s32 x = 0; x < width; x++)
    {
        const u8* texel = source->pixels + ((y * PREVIEW_SOURCE / height) * PREVIEW_SOURCE + x * PREVIEW_SOURCE / width) * 4;
        u8* out = pixels + ((y + top) * PREVIEW_SIZE + x + left) * 4;
        out[0] = texel[0]; out[1] = texel[1]; out[2] = texel[2];
        out[3] = 255;
    }
    return true;
}

static void RenderSphere(const MaterialAsset* asset, u8* pixels)
{
    const u8* albedoMap = LoadSource(asset->albedo);
    const u8* normalMap = LoadSource(asset->normal);
    const u8* mrMap = LoadSource(asset->metallicRoughness);

    const float3 light = F3NormSafe((float3){ -0.55f, 0.6f, 0.6f });
    const float3 view = { 0.0f, 0.0f, 1.0f };
    const float3 half = F3NormSafe(F3Add(light, view));
    const f32 radius = PREVIEW_SIZE * 0.5f - 2.0f;

    for (s32 py = 0; py < PREVIEW_SIZE; py++)
    for (s32 px = 0; px < PREVIEW_SIZE; px++)
    {
        u8* out = pixels + (py * PREVIEW_SIZE + px) * 4;
        f32 x = ((f32)px + 0.5f - PREVIEW_SIZE * 0.5f) / radius;
        f32 y = (PREVIEW_SIZE * 0.5f - (f32)py - 0.5f) / radius;
        f32 r2 = x * x + y * y;
        f32 coverage = Saturatef32((1.0f - Sqrtf(r2)) * radius + 0.5f);
        if (coverage <= 0.0f) { out[0] = out[1] = out[2] = out[3] = 0; continue; }

        float3 n = F3NormSafe((float3){ x, y, Sqrtf(Maxf32(1.0f - r2, 0.0f)) });
        f32 u = ATan2(n.x, n.z) * (1.0f / (2.0f * MATH_PI)) + 0.5f;
        f32 v = ACos(Clampf32(n.y, -1.0f, 1.0f)) * (1.0f / MATH_PI);

        f32 base[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        f32 mr[4] = { 1.0f, 1.0f, 1.0f, 1.0f }; // g roughness, b metallic
        Sample(albedoMap, u, v, base);
        Sample(mrMap, u, v, mr);
        f32 alpha = base[3] * asset->baseColor[3];
        if (asset->alphaMode != MaterialAlpha_Opaque && alpha < asset->alphaCutoff)
        {
            out[0] = out[1] = out[2] = out[3] = 0;
            continue;
        }

        if (normalMap)
        {
            f32 texel[4] = { 0.5f, 0.5f, 1.0f, 1.0f };
            Sample(normalMap, u, v, texel);
            f32 tx = texel[0] * 2.0f - 1.0f, ty = texel[1] * 2.0f - 1.0f;
            f32 tz = Sqrtf(Maxf32(1.0f - tx * tx - ty * ty, 0.0f));
            float3 tangent = F3NormSafe((float3){ n.z, 0.0f, -n.x });
            float3 bitangent = F3Cross(n, tangent);
            n = F3NormSafe(F3Add(F3Add(F3MulF(tangent, tx), F3MulF(bitangent, ty)), F3MulF(n, tz)));
        }

        f32 metallic = Saturatef32(asset->metallic * mr[2]);
        f32 roughness = Clampf32(asset->roughness * mr[1], 0.06f, 1.0f);
        f32 ndl = Saturatef32(F3Dot(n, light));
        f32 ndh = Saturatef32(F3Dot(n, half));
        f32 ndv = Maxf32(F3Dot(n, view), 0.05f);
        f32 a = roughness * roughness, a2 = a * a;
        f32 d = ndh * ndh * (a2 - 1.0f) + 1.0f;
        f32 specular = a2 / Maxf32(d * d, 1.0e-4f) * 0.25f / (ndv * (1.0f - a) + a);

        // a sky to ground gradient stands in for the environment, sharper the smoother the surface
        float3 reflected = F3Sub(F3MulF(n, 2.0f * F3Dot(n, view)), view);
        f32 sky = Saturatef32(reflected.y * Lerpf32(2.5f, 0.6f, roughness) + 0.5f);
        f32 ambient = Lerpf32(0.12f, 0.55f, n.y * 0.5f + 0.5f);

        for (u32 c = 0; c < 3u; c++)
        {
            f32 albedo = Powf(Maxf32(base[c], 0.0f), 2.2f) * asset->baseColor[c];
            f32 f0 = Lerpf32(0.04f, albedo, metallic);
            f32 diffuse = albedo * (1.0f - metallic);
            f32 color = diffuse * (ndl * 2.2f + ambient) + f0 * (specular * ndl * 2.2f + Lerpf32(0.1f, 1.1f, sky));
            color = color / (1.0f + color * 0.35f);
            out[c] = (u8)(Saturatef32(Powf(Maxf32(color, 0.0f), 1.0f / 2.2f)) * 255.0f + 0.5f);
        }
        out[3] = (u8)(coverage * 255.0f + 0.5f);
    }
}

static int PreviewThread(void* userData)
{
    PreviewJob* job = (PreviewJob*)userData;
    char path[256];
    SDL_snprintf(path, sizeof(path), PREVIEW_FOLDER "/%016llx.png", (unsigned long long)(job->hash ^ job->stamp));

    u8* cached = NULL;
    bool ok = true;
    int width = 0, height = 0, channels = 0;
    if (job->persist && FileExist(path)) cached = stbi_load(path, &width, &height, &channels, 4);
    if (cached && width == PREVIEW_SIZE && height == PREVIEW_SIZE) MemCopy(job->pixels, cached, sizeof(job->pixels));
    else
    {
        if (job->flat) ok = RenderFlat(&job->asset, job->pixels);
        else RenderSphere(&job->asset, job->pixels);
        if (ok && job->persist)
        {
            EnsurePath(path);
            SavePNG(path, job->pixels, PREVIEW_SIZE, PREVIEW_SIZE);
        }
    }
    if (cached) stbi_image_free(cached);
    job->ok = ok;
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

//------------------------------------------------------------------------
// main thread

// collects the finished image and starts the most recently asked one
static void Pump(void)
{
    if (gJob.thread)
    {
        if (!SDL_GetAtomicInt(&gJob.done)) return;
        SDL_WaitThread(gJob.thread, NULL);
        gJob.thread = NULL;

        Preview* preview = &gPreviews[gJob.slot];
        // the slot may have gone to another material while this one was made
        if (preview->hash == gJob.hash && gJob.ok)
        {
            if (preview->hasTexture) ReleaseTexture(&preview->texture);
            preview->texture = rCreateTexture(PREVIEW_SIZE, PREVIEW_SIZE, gJob.pixels, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                              TexFlags_DontDeleteCPUBuffer, SDL_GPU_TEXTUREUSAGE_SAMPLER, "MaterialThumbnail");
            preview->image = UIImageFromTexture(&preview->texture);
            preview->hasTexture = true;
            preview->state = preview->stamp == gJob.stamp ? Preview_Ready : Preview_Wanted;
        }
        else if (preview->hash == gJob.hash) preview->state = Preview_Ready; // failed, not tried again until the file changes
    }

    // only what is still on screen: a slider drag leaves a trail of values nobody looks at any more
    Preview* next = NULL;
    u64 now = SDL_GetTicks();
    for (u32 i = 0; i < PREVIEW_SLOTS; i++)
        if (gPreviews[i].state == Preview_Wanted && gPreviews[i].used + 500u > now && (!next || gPreviews[i].used > next->used))
            next = &gPreviews[i];
    if (!next) return;

    gJob.asset = next->asset;
    gJob.slot = (u32)(next - gPreviews);
    gJob.hash = next->hash;
    gJob.stamp = next->stamp;
    gJob.persist = next->persist;
    gJob.flat = next->flat;
    gJob.ok = false;
    SDL_SetAtomicInt(&gJob.done, 0);
    next->state = Preview_Making;
    gJob.thread = SDL_CreateThread(PreviewThread, "MaterialPreview", &gJob);
    if (!gJob.thread) { AX_WARN("material preview thread failed"); next->state = Preview_Empty; }
}

static UIImageData* GetPreview(const MaterialAsset* asset, bool persist, bool flat)
{
    Pump();
    u64 now = SDL_GetTicks();
    u64 hash = HashAsset(asset) ^ (flat ? 0x9E3779B97F4A7C15ull : 0ull);
    Preview* preview = NULL;
    Preview* oldest = NULL;
    for (u32 i = 0; i < PREVIEW_SLOTS && !preview; i++)
    {
        Preview* slot = &gPreviews[i];
        if (slot->hash == hash) preview = slot;
        else if (slot->used + 500u < now && slot->state != Preview_Making && (!oldest || slot->used < oldest->used)) oldest = slot;
    }

    if (!preview)
    {
        if (!oldest) return NULL; // every slot is on screen
        if (oldest->hasTexture) ReleaseTexture(&oldest->texture);
        MemSet(oldest, 0, sizeof(*oldest));
        preview = oldest;
        preview->hash = hash;
        preview->asset = *asset;
        preview->stamp = ImageStamp(asset);
        preview->checked = now;
        preview->persist = persist;
        preview->flat = flat;
        preview->state = Preview_Wanted;
    }
    else if (now - preview->checked > PREVIEW_CHECK_MS)
    {
        preview->checked = now;
        u64 stamp = ImageStamp(asset);
        if (stamp != preview->stamp)
        {
            preview->stamp = stamp;
            if (preview->state == Preview_Ready) preview->state = Preview_Wanted;
        }
    }
    preview->used = now;
    return preview->hasTexture ? &preview->image : NULL;
}

UIImageData* MaterialPreview_Get(const MaterialAsset* asset, bool persist)
{
    return GetPreview(asset, persist, false);
}

UIImageData* MaterialPreview_Image(const char* path)
{
    MaterialAsset asset = Material_Default();
    SDL_strlcpy(asset.albedo, path, sizeof(asset.albedo));
    return GetPreview(&asset, true, true);
}

UIImageData* MaterialPreview_File(const char* path)
{
    u64 now = SDL_GetTicks();
    u64 hash = HashBytes(14695981039346656037ull, path, SDL_strlen(path)) | 1u;
    PreviewFile* file = NULL;
    PreviewFile* oldest = &gFiles[0];
    for (u32 i = 0; i < PREVIEW_FILES && !file; i++)
    {
        if (gFiles[i].hash == hash) file = &gFiles[i];
        else if (gFiles[i].used < oldest->used) oldest = &gFiles[i];
    }
    if (!file)
    {
        file = oldest;
        MemSet(file, 0, sizeof(*file));
        file->hash = hash;
    }
    file->used = now;
    if (!file->checked || now - file->checked > PREVIEW_CHECK_MS)
    {
        file->checked = now;
        s64 time = FileTime(path);
        if (time != file->time)
        {
            file->time = time;
            file->ok = Material_Load(&file->asset, path);
        }
    }
    return file->ok ? MaterialPreview_Get(&file->asset, true) : NULL;
}
