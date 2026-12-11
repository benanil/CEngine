#include "Include/Particles.h"
// generated per shader slot counts, written by Shaders/CompileShaders.py with the shader headers
#if defined(PLATFORM_MACOSX)
#include "Shaders/msl/ShaderResources.h"
#elif defined(IS_WEB)
#include "Shaders/wgsl/ShaderResources.h"
#else
#include "Shaders/spv/ShaderResources.h"
#endif
#include "Source/Rendering/RenderingInternal.h"
#include "Include/Random.h"
#include "Math/Color.h"
#include "Include/Memory.h"
#include "Extern/SmolAtlas.h"
#include "Extern/stb/stb_image.h"
#include <SDL3/SDL_timer.h>

#if defined(PLATFORM_MACOSX)
    #include "Shaders/msl/ParticleDrawVert.msl.h"
    #include "Shaders/msl/ParticleDrawFrag.msl.h"
    #include "Shaders/msl/Particles/ParticleEmitCompute.msl.h"
    #include "Shaders/msl/Particles/ParticleSimCompute.msl.h"
    #include "Shaders/msl/Particles/ParticleFinalizeCompute.msl.h"
    #define Shaders_ParticleDrawVert_spv Shaders_ParticleDrawVert_msl
    #define Shaders_ParticleDrawFrag_spv Shaders_ParticleDrawFrag_msl
    #define Shaders_ParticleEmitCompute_spv Shaders_Particles_ParticleEmitCompute_msl
    #define Shaders_ParticleSimCompute_spv Shaders_Particles_ParticleSimCompute_msl
    #define Shaders_ParticleFinalizeCompute_spv Shaders_Particles_ParticleFinalizeCompute_msl
#elif defined(IS_WEB)
// generated from the spv block: wgsl headers, the code keeps using the _spv names
    #include "Shaders/wgsl/ParticleDrawVert.wgsl.h"
    #include "Shaders/wgsl/ParticleDrawFrag.wgsl.h"
    #include "Shaders/wgsl/Particles/ParticleEmitCompute.wgsl.h"
    #include "Shaders/wgsl/Particles/ParticleSimCompute.wgsl.h"
    #include "Shaders/wgsl/Particles/ParticleFinalizeCompute.wgsl.h"
    #define Shaders_ParticleEmitCompute_spv Shaders_Particles_ParticleEmitCompute_wgsl
    #define Shaders_ParticleSimCompute_spv Shaders_Particles_ParticleSimCompute_wgsl
    #define Shaders_ParticleFinalizeCompute_spv Shaders_Particles_ParticleFinalizeCompute_wgsl
#define Shaders_ParticleDrawVert_spv Shaders_ParticleDrawVert_wgsl
#define Shaders_ParticleDrawVert_spv_size Shaders_ParticleDrawVert_wgsl_size
#define Shaders_ParticleDrawFrag_spv Shaders_ParticleDrawFrag_wgsl
#define Shaders_ParticleDrawFrag_spv_size Shaders_ParticleDrawFrag_wgsl_size
#define Shaders_Particles_ParticleEmitCompute_spv Shaders_Particles_ParticleEmitCompute_wgsl
#define Shaders_Particles_ParticleEmitCompute_spv_size Shaders_Particles_ParticleEmitCompute_wgsl_size
#define Shaders_Particles_ParticleSimCompute_spv Shaders_Particles_ParticleSimCompute_wgsl
#define Shaders_Particles_ParticleSimCompute_spv_size Shaders_Particles_ParticleSimCompute_wgsl_size
#define Shaders_Particles_ParticleFinalizeCompute_spv Shaders_Particles_ParticleFinalizeCompute_wgsl
#define Shaders_Particles_ParticleFinalizeCompute_spv_size Shaders_Particles_ParticleFinalizeCompute_wgsl_size
#elif defined(PLATFORM_WINDOWS)
    #include "Shaders/spv/ParticleDrawVert.spv.h"
    #include "Shaders/spv/ParticleDrawFrag.spv.h"
    #include "Shaders/spv/Particles/ParticleEmitCompute.spv.h"
    #include "Shaders/spv/Particles/ParticleSimCompute.spv.h"
    #include "Shaders/spv/Particles/ParticleFinalizeCompute.spv.h"
    #define Shaders_ParticleEmitCompute_spv Shaders_Particles_ParticleEmitCompute_spv
    #define Shaders_ParticleSimCompute_spv Shaders_Particles_ParticleSimCompute_spv
    #define Shaders_ParticleFinalizeCompute_spv Shaders_Particles_ParticleFinalizeCompute_spv
#endif

#define PARTICLE_STRIDE      48u
#define PARTICLE_MAX_STEP    (1.0f / 20.0f)
#define PARTICLE_GROUP_SIZE  64u
#define PARTICLE_COLLIDE_THICKNESS 0.5f

// mirrors EmitRequest in Shaders/Particles/ParticleCommon.hlsl, fp16 where the shader uses it as fp16
typedef struct EmitRequest_
{
    f32 position[3];
    u32 count;
    f16 direction[3];
    f16 coneAngle;
    f16 speedMin, speedMax, lifeMin, lifeMax;
    f16 sizeStart, sizeEnd, sizeJitter, radius;
    f16 gravity, drag, emissive, spin;
    u32 colorStart;
    u32 colorEnd;
    u32 flags;
    u32 baseIndex;
    u32 seed;
    u32 pad[3];
} EmitRequest;
STATIC_ASSERT(sizeof(EmitRequest) == 80, "EmitRequest CPU/GPU stride mismatch");

// ---------------------------------------------------------------------------
// mask atlas: r8, packed on the cpu into a static mirror and uploaded by dirty row band.
// every texture has a 1 px replicated gutter so bilinear filtering never reads a neighbour

#define PARTICLE_ATLAS_MAX_TEXEL (PARTICLE_ATLAS_SIZE / 2u)
#define PARTICLE_DEFAULT_SIZE    64u

static u8          gAtlasPixels[PARTICLE_ATLAS_SIZE * PARTICLE_ATLAS_SIZE];
static SmolAtlas*  gAtlas;
static u32         gRects[PARTICLE_MAX_TEXTURES][2]; // u16x4 pixel rect: x | y << 16, w | h << 16
static u32         gNumTextures;
static u32         gDirtyY0 = PARTICLE_ATLAS_SIZE, gDirtyY1;
static bool        gRectsDirty;
static bool        gDefaultsMade;
static u32         gAtlasVersion = 1u; // bumped on every pack, the editor preview refreshes from it

static SDL_GPUTexture* gAtlasTexture;
static SDL_GPUBuffer*  gRectBuffer;
static SDL_GPUSampler* gAtlasSampler;

typedef f32 (*MaskFn)(f32 x, f32 y); // x, y in -1..1, y down. out: 0..1

static f32 Sat(f32 v) { return Saturatef32(v); }
static f32 Fade(f32 edge0, f32 edge1, f32 v) { return SmoothStep(edge0, edge1, v); }

static f32 ValueNoise(f32 x, f32 y, u32 seed)
{
    f32 fx = Floorf32(x), fy = Floorf32(y);
    f32 tx = x - fx, ty = y - fy;
    tx = tx * tx * (3.0f - 2.0f * tx);
    ty = ty * ty * (3.0f - 2.0f * ty);
    s32 ix = (s32)fx, iy = (s32)fy;
    f32 c[4];
    for (u32 i = 0; i < 4u; i++)
    {
        u32 h = WangHash(((u32)(ix + (s32)(i & 1u)) * 73856093u) ^ ((u32)(iy + (s32)(i >> 1)) * 19349663u) ^ seed);
        c[i] = (f32)(h >> 8) * (1.0f / 16777216.0f);
    }
    f32 a = c[0] + (c[1] - c[0]) * tx;
    f32 b = c[2] + (c[3] - c[2]) * tx;
    return a + (b - a) * ty;
}

static f32 MaskCircleSoft(f32 x, f32 y)     { f32 s = Sat(1.0f - (x * x + y * y)); return s * s; }
static f32 MaskCircleHard(f32 x, f32 y)     { return 1.0f - Fade(0.86f, 0.96f, Sqrtf(x * x + y * y)); }
static f32 MaskRing(f32 x, f32 y)           { return (1.0f - Fade(0.0f, 0.14f, Absf32(Sqrtf(x * x + y * y) - 0.72f))) * (1.0f - Fade(0.92f, 1.0f, Sqrtf(x * x + y * y))); }
static f32 MaskRingThick(f32 x, f32 y)      { f32 r = Sqrtf(x * x + y * y); return (1.0f - Fade(0.12f, 0.34f, Absf32(r - 0.6f))) * (1.0f - Fade(0.92f, 1.0f, r)); }
static f32 MaskCircleFadeIn(f32 x, f32 y)   { f32 r = Sqrtf(x * x + y * y); return Fade(0.0f, 0.8f, r) * (1.0f - Fade(0.8f, 1.0f, r)); }
static f32 MaskRadialGradient(f32 x, f32 y) { return Sat(1.0f - Sqrtf(x * x + y * y)); }
static f32 MaskGradientX(f32 x, f32 y)      { (void)y; return Sat(x * 0.5f + 0.5f); }
static f32 MaskGradientY(f32 x, f32 y)      { (void)x; return Sat(y * 0.5f + 0.5f); }
static f32 MaskFadeEdges(f32 x, f32 y)      { return (1.0f - Fade(0.55f, 1.0f, Absf32(x))) * (1.0f - Fade(0.55f, 1.0f, Absf32(y))); }
static f32 MaskStreak(f32 x, f32 y)         { f32 s = Sat(1.0f - (x * x + 16.0f * y * y)); return s * s; }
static f32 MaskSquare(f32 x, f32 y)         { return (1.0f - Fade(0.86f, 0.96f, Absf32(x))) * (1.0f - Fade(0.86f, 0.96f, Absf32(y))); }

static f32 MaskStar4(f32 x, f32 y)
{
    f32 f = Sqrtf(Absf32(x)) + Sqrtf(Absf32(y)); // astroid, concave 4 point star
    f32 r = Sqrtf(x * x + y * y);
    return (1.0f - Fade(0.8f, 1.0f, f)) * (1.0f - 0.35f * r);
}

static f32 MaskStar5(f32 x, f32 y)
{
    f32 r = Sqrtf(x * x + y * y);
    f32 angle = ATan2(y, x) + MATH_PI * 0.5f; // one point up
    f32 lobe = Powf(Absf32(Cos(2.5f * angle)), 3.0f);
    f32 edge = 0.42f + 0.58f * lobe;
    return (1.0f - Fade(edge - 0.1f, edge, r)) * (1.0f - 0.25f * r);
}

static f32 MaskSparkle(f32 x, f32 y)
{
    f32 ax = Absf32(x), ay = Absf32(y);
    f32 horizontal = Expf(-ay * 18.0f) * Sat(1.0f - ax);
    f32 vertical   = Expf(-ax * 18.0f) * Sat(1.0f - ay);
    f32 glow = Sat(1.0f - Sqrtf(x * x + y * y) * 2.2f);
    return Sat(Maxf32(horizontal, vertical) + glow * glow);
}

static f32 MaskPuff(f32 x, f32 y)
{
    f32 n = ValueNoise(x * 2.0f + 5.3f, y * 2.0f + 1.7f, 0x51ED270Bu) * 0.6f +
            ValueNoise(x * 4.0f + 2.1f, y * 4.0f + 9.4f, 0x2F6B9A41u) * 0.3f +
            ValueNoise(x * 8.0f + 7.7f, y * 8.0f + 3.2f, 0x6D0F27BDu) * 0.1f;
    f32 s = Sat(1.0f - (x * x + y * y));
    return Sat(s * (0.25f + n * 1.1f));
}

// flipbook frame k of PARTICLE_DISSOLVE_FRAMES: a noisy puff that erodes away, the threshold rises with the frame
static f32 MaskDissolve(f32 x, f32 y, u32 frame)
{
    f32 r = Sqrtf(x * x + y * y);
    f32 n = ValueNoise(x * 2.5f + 3.7f, y * 2.5f + 8.1f, 0x1B873593u) * 0.65f +
            ValueNoise(x * 6.0f + 1.3f, y * 6.0f + 4.9f, 0x85EBCA6Bu) * 0.35f;
    f32 threshold = (f32)frame / (f32)PARTICLE_DISSOLVE_FRAMES * 1.15f;
    f32 body = Sat((n + 0.55f * (1.0f - r) - 0.35f - threshold) * 4.0f);
    return Sat(body * Sat(1.0f - r * r));
}

// same order as ParticleTexture
static const MaskFn gDefaultMasks[ParticleTex_Dissolve] = {
    MaskCircleSoft, MaskCircleHard, MaskRing, MaskRingThick, MaskCircleFadeIn, MaskRadialGradient,
    MaskGradientX, MaskGradientY, MaskFadeEdges, MaskStreak, MaskStar4, MaskStar5, MaskSparkle, MaskPuff, MaskSquare
};

static u32 ClampIndex(s32 v, s32 count) { return (u32)(v < 0 ? 0 : (v >= count ? count - 1 : v)); }

static u8 AddTextureRaw(const u8* bytes, u32 width, u32 height)
{
    if (!bytes || width == 0u || height == 0u || width > PARTICLE_ATLAS_MAX_TEXEL || height > PARTICLE_ATLAS_MAX_TEXEL) {
        AX_WARN("particle texture rejected, size %ux%u (max %u)", width, height, PARTICLE_ATLAS_MAX_TEXEL);
        return PARTICLE_TEXTURE_INVALID;
    }
    if (gNumTextures >= PARTICLE_MAX_TEXTURES) {
        AX_WARN("particle texture limit reached (%u)", PARTICLE_MAX_TEXTURES);
        return PARTICLE_TEXTURE_INVALID;
    }
    if (!gAtlas) gAtlas = SACreate((int)PARTICLE_ATLAS_SIZE, (int)PARTICLE_ATLAS_SIZE);
    SmolAtlasItem* item = SAPack(gAtlas, (int)width + 2, (int)height + 2);
    if (!item) {
        AX_WARN("particle atlas full, texture %ux%u dropped", width, height);
        return PARTICLE_TEXTURE_INVALID;
    }

    u32 x0 = (u32)SAItemX(item) + 1u, y0 = (u32)SAItemY(item) + 1u;
    for (s32 y = -1; y <= (s32)height; y++)
    {
        u32 sy = ClampIndex(y, (s32)height);
        u8* row = &gAtlasPixels[(y0 + (u32)y) * PARTICLE_ATLAS_SIZE + x0];
        for (s32 x = -1; x <= (s32)width; x++)
            row[x] = bytes[sy * width + ClampIndex(x, (s32)width)];
    }

    u32 id = gNumTextures++;
    gRects[id][0] = x0 | (y0 << 16);
    gRects[id][1] = width | (height << 16);
    gDirtyY0 = Minu32(gDirtyY0, y0 - 1u);
    gDirtyY1 = Maxu32(gDirtyY1, y0 + height + 1u);
    gRectsDirty = true;
    gAtlasVersion++;
    return (u8)id;
}

// the defaults take ids 0.. so they have to be first, any add makes them
static void EnsureDefaultTextures(void)
{
    if (gDefaultsMade) return;
    gDefaultsMade = true;
    u8 mask[PARTICLE_DEFAULT_SIZE * PARTICLE_DEFAULT_SIZE];
    for (u32 t = 0; t < ParticleTex_Dissolve; t++)
    {
        for (u32 py = 0; py < PARTICLE_DEFAULT_SIZE; py++)
            for (u32 px = 0; px < PARTICLE_DEFAULT_SIZE; px++)
            {
                f32 x = ((f32)px + 0.5f) * (2.0f / (f32)PARTICLE_DEFAULT_SIZE) - 1.0f;
                f32 y = ((f32)py + 0.5f) * (2.0f / (f32)PARTICLE_DEFAULT_SIZE) - 1.0f;
                mask[py * PARTICLE_DEFAULT_SIZE + px] = (u8)(Sat(gDefaultMasks[t](x, y)) * 255.0f + 0.5f);
            }
        AddTextureRaw(mask, PARTICLE_DEFAULT_SIZE, PARTICLE_DEFAULT_SIZE);
    }
    for (u32 frame = 0; frame < PARTICLE_DISSOLVE_FRAMES; frame++)
    {
        for (u32 py = 0; py < PARTICLE_DEFAULT_SIZE; py++)
            for (u32 px = 0; px < PARTICLE_DEFAULT_SIZE; px++)
            {
                f32 x = ((f32)px + 0.5f) * (2.0f / (f32)PARTICLE_DEFAULT_SIZE) - 1.0f;
                f32 y = ((f32)py + 0.5f) * (2.0f / (f32)PARTICLE_DEFAULT_SIZE) - 1.0f;
                mask[py * PARTICLE_DEFAULT_SIZE + px] = (u8)(MaskDissolve(x, y, frame) * 255.0f + 0.5f);
            }
        AddTextureRaw(mask, PARTICLE_DEFAULT_SIZE, PARTICLE_DEFAULT_SIZE);
    }
}

u8 Particles_AddTexture(const u8* bytes, u32 width, u32 height)
{
    EnsureDefaultTextures();
    return AddTextureRaw(bytes, width, height);
}

// image file to a mask: alpha when the image has transparency, else luminance. out: arena memory of
// width * height bytes, the caller pops it (ArenaPopGlobal(width * height)). NULL on failure
static u8* LoadMaskImage(const char* path, u32* width, u32* height)
{
    int w = 0, h = 0, channels = 0;
    u8* image = stbi_load(path, &w, &h, &channels, 4);
    if (!image) {
        AX_WARN("particle texture load failed: %s", path);
        return NULL;
    }

    u32 count = (u32)w * (u32)h;
    bool useAlpha = false;
    for (u32 i = 0; i < count && !useAlpha; i++) useAlpha = image[i * 4u + 3u] != 255u;

    u8* mask = ArenaPushGlobal(count);
    for (u32 i = 0; i < count; i++)
    {
        const u8* px = &image[i * 4u];
        mask[i] = useAlpha ? px[3] : (u8)((px[0] * 77u + px[1] * 150u + px[2] * 29u) >> 8);
    }
    stbi_image_free(image);
    *width = (u32)w; *height = (u32)h;
    return mask;
}

u8 Particles_AddTextureFromPath(const char* path)
{
    u32 w, h;
    u8* mask = LoadMaskImage(path, &w, &h);
    if (!mask) return PARTICLE_TEXTURE_INVALID;
    u8 id = Particles_AddTexture(mask, w, h);
    ArenaPopGlobal(w * h);
    return id;
}

u8 Particles_AddFlipbook(const u8* sheet, u32 sheetWidth, u32 sheetHeight, u32 columns, u32 rows)
{
    EnsureDefaultTextures();
    u32 frames = columns * rows;
    if (!sheet || columns == 0u || rows == 0u || frames < 2u || frames > 255u ||
        sheetWidth % columns != 0u || sheetHeight % rows != 0u) {
        AX_WARN("particle flipbook rejected: %ux%u sheet, %ux%u frames", sheetWidth, sheetHeight, columns, rows);
        return PARTICLE_TEXTURE_INVALID;
    }
    if (gNumTextures + frames > PARTICLE_MAX_TEXTURES) {
        AX_WARN("particle flipbook needs %u textures, only %u left", frames, PARTICLE_MAX_TEXTURES - gNumTextures);
        return PARTICLE_TEXTURE_INVALID;
    }

    u32 frameWidth = sheetWidth / columns, frameHeight = sheetHeight / rows;
    u8* frame = ArenaPushGlobal(frameWidth * frameHeight);
    u8 first = PARTICLE_TEXTURE_INVALID;
    for (u32 row = 0; row < rows; row++)
        for (u32 column = 0; column < columns; column++)
        {
            for (u32 y = 0; y < frameHeight; y++)
                MemCopy(&frame[y * frameWidth], &sheet[(row * frameHeight + y) * sheetWidth + column * frameWidth], frameWidth);
            u8 id = AddTextureRaw(frame, frameWidth, frameHeight);
            if (first == PARTICLE_TEXTURE_INVALID) first = id; // ids are consecutive, a failure leaves a partial flipbook
            if (id == PARTICLE_TEXTURE_INVALID) { ArenaPopGlobal(frameWidth * frameHeight); return PARTICLE_TEXTURE_INVALID; }
        }
    ArenaPopGlobal(frameWidth * frameHeight);
    return first;
}

u8 Particles_AddFlipbookFromPath(const char* path, u32 columns, u32 rows)
{
    u32 w, h;
    u8* mask = LoadMaskImage(path, &w, &h);
    if (!mask) return PARTICLE_TEXTURE_INVALID;
    u8 first = Particles_AddFlipbook(mask, w, h, columns, rows);
    ArenaPopGlobal(w * h);
    return first;
}

u32 Particles_TextureCount(void)
{
    EnsureDefaultTextures();
    return gNumTextures;
}

bool Particles_GetTextureRect(u8 id, u32* x, u32* y, u32* width, u32* height)
{
    EnsureDefaultTextures();
    if (id >= gNumTextures) return false;
    *x = gRects[id][0] & 0xFFFFu; *y = gRects[id][0] >> 16;
    *width = gRects[id][1] & 0xFFFFu; *height = gRects[id][1] >> 16;
    return true;
}

f32 Particles_AtlasUsage(void)
{
    EnsureDefaultTextures();
    u64 used = 0u;
    for (u32 i = 0; i < gNumTextures; i++)
        used += (u64)((gRects[i][1] & 0xFFFFu) + 2u) * (u64)((gRects[i][1] >> 16) + 2u);
    return (f32)used * 100.0f / ((f32)PARTICLE_ATLAS_SIZE * (f32)PARTICLE_ATLAS_SIZE);
}

#define PARTICLE_PREVIEW_SIZE (PARTICLE_ATLAS_SIZE / 2u)
static SDL_GPUTexture* gPreviewTexture;
static u32 gPreviewVersion, gPreviewSelected = 0xFFFFFFFFu;

SDL_GPUTexture* Particles_AtlasPreview(u8 selected)
{
    if (!g_GPUDevice) return NULL;
    EnsureDefaultTextures();
    if (!gPreviewTexture)
        gPreviewTexture = CreateTexture2D(PARTICLE_PREVIEW_SIZE, PARTICLE_PREVIEW_SIZE, TEX_FMT_8UNORM4, TEX_SAMPLER, TEX_SMP_CNT1, 1, "ParticleAtlasPreview");
    if (!gPreviewTexture) return NULL;
    if (gPreviewVersion == gAtlasVersion && gPreviewSelected == selected) return gPreviewTexture;

    const u32 size = PARTICLE_PREVIEW_SIZE;
    const u32 bytes = size * size * 4u;
    SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = bytes });
    u32* out = transfer ? (u32*)SDL_MapGPUTransferBuffer(g_GPUDevice, transfer, false) : NULL;
    if (!out) { if (transfer) SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transfer); return gPreviewTexture; }

    // 2x2 box filter to gray
    for (u32 y = 0; y < size; y++)
        for (u32 x = 0; x < size; x++)
        {
            const u8* p = &gAtlasPixels[(y * 2u) * PARTICLE_ATLAS_SIZE + x * 2u];
            u32 v = ((u32)p[0] + p[1] + p[PARTICLE_ATLAS_SIZE] + p[PARTICLE_ATLAS_SIZE + 1]) >> 2;
            out[y * size + x] = v | (v << 8) | (v << 16) | 0xFF000000u;
        }

    if (selected < gNumTextures)
    {
        u32 x0 = (gRects[selected][0] & 0xFFFFu) / 2u, y0 = (gRects[selected][0] >> 16) / 2u;
        u32 x1 = x0 + Maxu32((gRects[selected][1] & 0xFFFFu) / 2u, 1u), y1 = y0 + Maxu32((gRects[selected][1] >> 16) / 2u, 1u);
        x0 = x0 > 0u ? x0 - 1u : 0u; y0 = y0 > 0u ? y0 - 1u : 0u;
        x1 = Minu32(x1 + 1u, size - 1u); y1 = Minu32(y1 + 1u, size - 1u);
        const u32 red = 0xFF3030FFu; // abgr
        for (u32 x = x0; x <= x1; x++) { out[y0 * size + x] = red; out[y1 * size + x] = red; }
        for (u32 y = y0; y <= y1; y++) { out[y * size + x0] = red; out[y * size + x1] = red; }
    }
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, transfer);

    SDL_GPUCommandBuffer* upload = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    if (upload)
    {
        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(upload);
        SDL_UploadToGPUTexture(copy,
            &(SDL_GPUTextureTransferInfo){ .transfer_buffer = transfer, .offset = 0, .pixels_per_row = size, .rows_per_layer = size },
            &(SDL_GPUTextureRegion){ .texture = gPreviewTexture, .w = size, .h = size, .d = 1 }, false);
        SDL_EndGPUCopyPass(copy);
        SDL_SubmitGPUCommandBuffer(upload);
        gPreviewVersion = gAtlasVersion;
        gPreviewSelected = selected;
    }
    SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transfer);
    return gPreviewTexture;
}

// uploads the dirty row band of the atlas and the rect table, own command buffer like UpdateGPUBuffer
static void FlushAtlas(void)
{
    if (gDirtyY1 > gDirtyY0)
    {
        u32 rows = gDirtyY1 - gDirtyY0;
        u32 bytes = rows * PARTICLE_ATLAS_SIZE;
        SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = bytes });
        void* mapped = transfer ? SDL_MapGPUTransferBuffer(g_GPUDevice, transfer, false) : NULL;
        SDL_GPUCommandBuffer* upload = mapped ? SDL_AcquireGPUCommandBuffer(g_GPUDevice) : NULL;
        if (!upload) {
            AX_WARN("particle atlas upload failed: %s", SDL_GetError());
            if (mapped) SDL_UnmapGPUTransferBuffer(g_GPUDevice, transfer);
            if (transfer) SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transfer);
            return;
        }
        MemCopy(mapped, &gAtlasPixels[gDirtyY0 * PARTICLE_ATLAS_SIZE], bytes);
        SDL_UnmapGPUTransferBuffer(g_GPUDevice, transfer);
        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(upload);
        SDL_UploadToGPUTexture(copy,
            &(SDL_GPUTextureTransferInfo){ .transfer_buffer = transfer, .offset = 0, .pixels_per_row = PARTICLE_ATLAS_SIZE, .rows_per_layer = rows },
            &(SDL_GPUTextureRegion){ .texture = gAtlasTexture, .x = 0, .y = gDirtyY0, .w = PARTICLE_ATLAS_SIZE, .h = rows, .d = 1 },
            false);
        SDL_EndGPUCopyPass(copy);
        SDL_SubmitGPUCommandBuffer(upload);
        SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transfer);
        gDirtyY0 = PARTICLE_ATLAS_SIZE;
        gDirtyY1 = 0u;
    }
    if (gRectsDirty)
    {
        UpdateGPUBufferCycle(gRectBuffer, gRects, sizeof(gRects), 0, true);
        gRectsDirty = false;
    }
}

typedef struct ParticleViewParams_
{
    mat4x4 view;
    mat4x4 proj;
} ParticleViewParams;

static f32 gSoftness = 1.0f; // soft particle fade distance scale, 0 = hard edges
static SDL_GPUGraphicsPipeline* gDrawPipeline;
static SDL_GPUComputePipeline*  gEmitPipeline;
static SDL_GPUComputePipeline*  gSimPipeline;
static SDL_GPUComputePipeline*  gFinalizePipeline;

static SDL_GPUBuffer* gPoolBuffer;
static SDL_GPUBuffer* gAliveBuffer;
static SDL_GPUBuffer* gCounterBuffer;
static SDL_GPUBuffer* gArgsBuffer;
static SDL_GPUBuffer* gRequestBuffer;

static EmitRequest gRequests[PARTICLE_MAX_EMITS];
static u32 gNumRequests;
static u32 gFrameTotal;  // particles queued this frame
static u32 gHead;        // next free ring slot
static u32 gSeed = 0x9E3779B9u;
static u64 gTotalEmitted;
static u64 gLastTicks;

ParticleEmitter ParticleEmitterDefault(void)
{
    return (ParticleEmitter){
        .direction  = { 0.0f, 1.0f, 0.0f },
        .count      = 16u,
        .coneAngle  = 0.5f,
        .speedMin   = 0.5f, .speedMax = 1.5f,
        .lifeMin    = 1.0f, .lifeMax  = 2.0f,
        .sizeStart  = 0.3f, .sizeEnd  = 1.0f,
        .sizeJitter = 0.3f,
        .colorStart = { 0.8f, 0.8f, 0.8f, 0.6f },
        .colorEnd   = { 0.8f, 0.8f, 0.8f, 0.0f },
        .drag       = 1.0f,
        .emissive   = 1.0f,
        .spin       = 1.0f,
        .frames     = 1u,
        .flipbookCycles = 1.0f,
        .friction   = 0.7f
    };
}

void Particles_Emit(const ParticleEmitter* e)
{
    u32 count = Minu32(e->count, PARTICLE_MAX);
    if (count == 0u) return;
    if (gNumRequests >= PARTICLE_MAX_EMITS || gFrameTotal + count > PARTICLE_MAX) {
        AX_WARN("particle emit dropped, frame budget full");
        return;
    }

    EmitRequest* r = &gRequests[gNumRequests++];
    float3 dir = F3NormSafe(e->direction);
    if (dir.x == 0.0f && dir.y == 0.0f && dir.z == 0.0f) dir.y = 1.0f;
    r->position[0] = e->position.x; r->position[1] = e->position.y; r->position[2] = e->position.z;
    r->count       = count;
    r->direction[0] = FloatToHalf(dir.x); r->direction[1] = FloatToHalf(dir.y); r->direction[2] = FloatToHalf(dir.z);
    r->coneAngle   = FloatToHalf(e->coneAngle);
    r->speedMin    = FloatToHalf(e->speedMin);  r->speedMax   = FloatToHalf(e->speedMax);
    r->lifeMin     = FloatToHalf(e->lifeMin);   r->lifeMax    = FloatToHalf(e->lifeMax);
    r->sizeStart   = FloatToHalf(e->sizeStart); r->sizeEnd    = FloatToHalf(e->sizeEnd);
    r->sizeJitter  = FloatToHalf(e->sizeJitter);
    r->radius      = FloatToHalf(e->radius);
    r->colorStart  = PackColor4PtrToUint(e->colorStart);
    r->colorEnd    = PackColor4PtrToUint(e->colorEnd);
    r->gravity     = FloatToHalf(e->gravity);
    r->drag        = FloatToHalf(e->drag);
    r->emissive    = FloatToHalf(e->emissive);
    r->spin        = FloatToHalf((e->flags & PARTICLE_FLAG_STRETCH) ? e->stretch : e->spin); // stretch replaces spin
    r->flags       = (e->flags & 0xFFu) | ((u32)(Saturatef32(e->bounce) * 255.0f + 0.5f) << 8) | ((u32)e->texture << 16) |
                     ((u32)(Saturatef32(e->friction) * 255.0f + 0.5f) << 24);
    r->baseIndex   = (gHead + gFrameTotal) % PARTICLE_MAX;
    gSeed          = WangHash(gSeed + 0x9E3779B9u);
    r->seed        = gSeed;
    {
        u32 frames = e->frames > 1u ? e->frames : 1u;
        u32 cycles = (u32)(Clampf32(e->flipbookCycles, 0.0f, 31.0f) * 8.0f + 0.5f);
        r->pad[0] = frames | (cycles << 8);
    }
    r->pad[1] = r->pad[2] = 0u;

    gFrameTotal   += count;
    gTotalEmitted += count;
}

u64 Particles_TotalEmitted(void)
{
    return gTotalEmitted;
}

static bool EnsureBuffers(void)
{
    if (gPoolBuffer) return true;
    if (!g_GPUDevice) return false;

    // zeroed pool: life 0 means dead, zeroed args draw nothing until the first finalize
    u64 poolBytes = (u64)PARTICLE_MAX * PARTICLE_STRIDE;
    void* zeros = ArenaPushGlobal(poolBytes);
    MemSet(zeros, 0, poolBytes);
    gPoolBuffer    = CreateBuffer(zeros, poolBytes, BWriteComputeBit | BReadRasterBit, "ParticlePool");
    gAliveBuffer   = CreateBuffer(zeros, sizeof(u32) * PARTICLE_MAX, BWriteComputeBit | BReadRasterBit, "ParticleAlive");
    gCounterBuffer = CreateBuffer(zeros, sizeof(u32), BWriteComputeBit, "ParticleCounter");
    gArgsBuffer    = CreateBuffer(zeros, sizeof(u32) * 4u, BWriteComputeBit | BIndirectBit, "ParticleArgs");
    ArenaPopGlobal(poolBytes);
    gRequestBuffer = CreateBuffer(NULL, sizeof(gRequests), BReadCompute, "ParticleRequests");

    EnsureDefaultTextures();
    gRectBuffer   = CreateBuffer(gRects, sizeof(gRects), BReadRasterBit, "ParticleAtlasRects");
    gAtlasTexture = CreateTexture2D(PARTICLE_ATLAS_SIZE, PARTICLE_ATLAS_SIZE, TEX_FMT_8UNORM1, TEX_SAMPLER, TEX_SMP_CNT1, 1, "ParticleAtlas");
    gAtlasSampler = SDL_CreateGPUSampler(g_GPUDevice, &(SDL_GPUSamplerCreateInfo){
        .min_filter = SDL_GPU_FILTER_LINEAR, .mag_filter = SDL_GPU_FILTER_LINEAR,
        .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
        .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE
    });
    CHECK_CREATE(gAtlasSampler, "Particle Atlas Sampler");
    gDirtyY0 = 0u; gDirtyY1 = PARTICLE_ATLAS_SIZE; // everything packed so far is new to the gpu
    gRectsDirty = false;
    return gPoolBuffer && gAliveBuffer && gCounterBuffer && gArgsBuffer && gRequestBuffer && gRectBuffer && gAtlasTexture && gAtlasSampler;
}

void Particles_CreatePipelines(void)
{
    SDL_GPUShaderFormat shaderformat = AX_GPU_SHADER_FORMAT;

    gEmitPipeline = SDL_CreateGPUComputePipeline(g_GPUDevice, &(SDL_GPUComputePipelineCreateInfo){
        .code = Shaders_ParticleEmitCompute_spv, SHADER_RESOURCES_Particles_ParticleEmitCompute, .code_size = sizeof(Shaders_ParticleEmitCompute_spv),
        .entrypoint = AX_GPU_COMPUTE_ENTRYPOINT, .format = shaderformat,
        .threadcount_x = PARTICLE_GROUP_SIZE, .threadcount_y = 1, .threadcount_z = 1
    }); CHECK_CREATE(gEmitPipeline, "Particle Emit Compute Pipeline");

    gSimPipeline = SDL_CreateGPUComputePipeline(g_GPUDevice, &(SDL_GPUComputePipelineCreateInfo){
        .code = Shaders_ParticleSimCompute_spv, SHADER_RESOURCES_Particles_ParticleSimCompute, .code_size = sizeof(Shaders_ParticleSimCompute_spv),
        .entrypoint = AX_GPU_COMPUTE_ENTRYPOINT, .format = shaderformat,
        .threadcount_x = PARTICLE_GROUP_SIZE, .threadcount_y = 1, .threadcount_z = 1
    }); CHECK_CREATE(gSimPipeline, "Particle Sim Compute Pipeline");

    gFinalizePipeline = SDL_CreateGPUComputePipeline(g_GPUDevice, &(SDL_GPUComputePipelineCreateInfo){
        .code = Shaders_ParticleFinalizeCompute_spv, SHADER_RESOURCES_Particles_ParticleFinalizeCompute, .code_size = sizeof(Shaders_ParticleFinalizeCompute_spv),
        .entrypoint = AX_GPU_COMPUTE_ENTRYPOINT, .format = shaderformat,
        .threadcount_x = 1, .threadcount_y = 1, .threadcount_z = 1
    }); CHECK_CREATE(gFinalizePipeline, "Particle Finalize Compute Pipeline");

    SDL_GPUShader* vert = SDL_CreateGPUShader(g_GPUDevice, &(SDL_GPUShaderCreateInfo){
        .code = Shaders_ParticleDrawVert_spv, SHADER_RESOURCES_ParticleDrawVert, .code_size = sizeof(Shaders_ParticleDrawVert_spv),
        .format = shaderformat, .stage = SDL_GPU_SHADERSTAGE_VERTEX, .entrypoint = "vert",
    });
    SDL_GPUShader* frag = SDL_CreateGPUShader(g_GPUDevice, &(SDL_GPUShaderCreateInfo){
        .code = Shaders_ParticleDrawFrag_spv, SHADER_RESOURCES_ParticleDrawFrag, .code_size = sizeof(Shaders_ParticleDrawFrag_spv),
        .format = shaderformat, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT, .entrypoint = "frag",
    });
    CHECK_CREATE(vert, "Particle Vertex Shader");
    CHECK_CREATE(frag, "Particle Fragment Shader");

    // premultiplied alpha, additive particles write alpha 0
    SDL_GPUColorTargetDescription colorTarget = {
        .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        .blend_state = {
            .enable_blend = true,
            .color_write_mask = 0xF,
            .color_blend_op = SDL_GPU_BLENDOP_ADD,
            .alpha_blend_op = SDL_GPU_BLENDOP_ADD,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA
        }
    };
    gDrawPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &(SDL_GPUGraphicsPipelineCreateInfo){
        .vertex_shader = vert,
        .fragment_shader = frag,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets = 1,
            .color_target_descriptions = &colorTarget,
            .depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .has_depth_stencil_target = true
        },
        .rasterizer_state = (SDL_GPURasterizerState){ .cull_mode = SDL_GPU_CULLMODE_NONE },
        .depth_stencil_state = (SDL_GPUDepthStencilState){
            .enable_depth_test = true,
            .enable_depth_write = false,
            .compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL
        },
        .multisample_state = (SDL_GPUMultisampleState){ .sample_count = g_RenderState.sceneSampleCount }
    });
    CHECK_CREATE(gDrawPipeline, "Particle Pipeline");
    SDL_ReleaseGPUShader(g_GPUDevice, vert);
    SDL_ReleaseGPUShader(g_GPUDevice, frag);
}

void Particles_DestroyPipelines(void)
{
    if (gDrawPipeline)     SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, gDrawPipeline);
    if (gEmitPipeline)     SDL_ReleaseGPUComputePipeline(g_GPUDevice, gEmitPipeline);
    if (gSimPipeline)      SDL_ReleaseGPUComputePipeline(g_GPUDevice, gSimPipeline);
    if (gFinalizePipeline) SDL_ReleaseGPUComputePipeline(g_GPUDevice, gFinalizePipeline);
    gDrawPipeline = NULL;
    gEmitPipeline = gSimPipeline = gFinalizePipeline = NULL;
}

void Particles_DestroyBuffers(void)
{
    if (gPoolBuffer)    SDL_ReleaseGPUBuffer(g_GPUDevice, gPoolBuffer);
    if (gAliveBuffer)   SDL_ReleaseGPUBuffer(g_GPUDevice, gAliveBuffer);
    if (gCounterBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, gCounterBuffer);
    if (gArgsBuffer)    SDL_ReleaseGPUBuffer(g_GPUDevice, gArgsBuffer);
    if (gRequestBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, gRequestBuffer);
    if (gRectBuffer)    SDL_ReleaseGPUBuffer(g_GPUDevice, gRectBuffer);
    if (gAtlasTexture)  SDL_ReleaseGPUTexture(g_GPUDevice, gAtlasTexture);
    if (gAtlasSampler)  SDL_ReleaseGPUSampler(g_GPUDevice, gAtlasSampler);
    if (gPreviewTexture) SDL_ReleaseGPUTexture(g_GPUDevice, gPreviewTexture);
    gPreviewTexture = NULL; gPreviewVersion = 0u; gPreviewSelected = 0xFFFFFFFFu;
    if (gAtlas)         SADestroy(gAtlas);
    gPoolBuffer = gAliveBuffer = gCounterBuffer = gArgsBuffer = gRequestBuffer = gRectBuffer = NULL;
    gAtlasTexture = NULL; gAtlasSampler = NULL; gAtlas = NULL;
    gNumTextures = 0u; gDefaultsMade = false; gRectsDirty = false;
    gNumRequests = gFrameTotal = gHead = 0u;
}

// each stage is its own pass, SDL_GPU does not synchronize dispatches inside one pass
void Particles_Update(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj, bool useDepth)
{
    if (!EnsureBuffers() || !gSimPipeline) return;
    WindowState* ws = &g_WindowState;
    if (!ws->tex_hiz_depth || !ws->tex_hbao_normal) return;
    useDepth = useDepth && ws->hiz_valid;

    FlushAtlas();

    u64 now = SDL_GetTicksNS();
    f32 dt = gLastTicks ? Minf32((f32)(now - gLastTicks) * 1e-9f, PARTICLE_MAX_STEP) : 0.0f;
    gLastTicks = now;

    if (gNumRequests > 0u)
    {
        UpdateGPUBufferCycle(gRequestBuffer, gRequests, gNumRequests * sizeof(EmitRequest), 0, true);
        struct { u32 poolSize, numRequests, pad[2]; } params = { PARTICLE_MAX, gNumRequests, { 0u, 0u } };
        SDL_GPUStorageBufferReadWriteBinding rw = { .buffer = gPoolBuffer };
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, NULL, 0, &rw, 1);
        SDL_BindGPUComputePipeline(pass, gEmitPipeline);
        SDL_BindGPUComputeStorageBuffers(pass, 0, &gRequestBuffer, 1);
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, gNumRequests, 1, 1);
        SDL_EndGPUComputePass(pass);

        gHead = (gHead + gFrameTotal) % PARTICLE_MAX;
        gNumRequests = 0u;
        gFrameTotal  = 0u;
    }

    {
        struct { mat4x4 viewProj, invViewProj; f32 dt; u32 poolSize, useDepth; f32 thickness; } params = {
            viewProj, M44Inverse(viewProj), dt, PARTICLE_MAX, useDepth ? 1u : 0u, PARTICLE_COLLIDE_THICKNESS
        };
        SDL_GPUTextureSamplerBinding samplers[2] = {
            { .texture = ws->tex_hiz_depth,    .sampler = g_RenderState.hiZSampler },
            { .texture = ws->tex_hbao_normal,  .sampler = g_RenderState.hiZSampler }
        };
        SDL_GPUStorageBufferReadWriteBinding rw[3] = {
            { .buffer = gPoolBuffer }, { .buffer = gAliveBuffer }, { .buffer = gCounterBuffer }
        };
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, NULL, 0, rw, 3);
        SDL_BindGPUComputePipeline(pass, gSimPipeline);
        SDL_BindGPUComputeSamplers(pass, 0, samplers, 2);
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (PARTICLE_MAX + PARTICLE_GROUP_SIZE - 1u) / PARTICLE_GROUP_SIZE, 1, 1);
        SDL_EndGPUComputePass(pass);
    }

    {
        SDL_GPUStorageBufferReadWriteBinding rw[2] = { { .buffer = gArgsBuffer }, { .buffer = gCounterBuffer } };
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, NULL, 0, rw, 2);
        SDL_BindGPUComputePipeline(pass, gFinalizePipeline);
        SDL_DispatchGPUCompute(pass, 1, 1, 1);
        SDL_EndGPUComputePass(pass);
    }
}

void Particles_SetSoftness(f32 scale) { gSoftness = Maxf32(scale, 0.0f); }
f32  Particles_GetSoftness(void)      { return gSoftness; }

void Particles_Render(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass)
{
    if (!gDrawPipeline || !gPoolBuffer || !gAtlasTexture || !g_WindowState.tex_hiz_depth) return;

    ParticleViewParams params = { .view = g_Camera.view, .proj = g_Camera.projection };
    mat4x4 invProj = M44Inverse(g_Camera.projection);
    SDL_GPUBuffer* storage[5] = { gPoolBuffer, gAliveBuffer, gRectBuffer, g_RenderState.shadowCascadeBuffer, g_RenderState.lightBuffer };
    SDL_GPUTextureSamplerBinding shadowMap = { .texture = g_WindowState.tex_shadow_color, .sampler = g_RenderState.shadowSampler };
    SDL_GPUTextureSamplerBinding samplers[2] = {
        { .texture = gAtlasTexture,                .sampler = gAtlasSampler },
        { .texture = g_WindowState.tex_hiz_depth,  .sampler = g_RenderState.hiZSampler }
    };
    SDL_BindGPUGraphicsPipeline(pass, gDrawPipeline);
    SDL_BindGPUVertexSamplers(pass, 0, &shadowMap, 1);
    SDL_BindGPUVertexStorageBuffers(pass, 0, storage, 5);
    SDL_BindGPUFragmentSamplers(pass, 0, samplers, 2);
    SDL_PushGPUVertexUniformData(cmd, 0, &params, sizeof(params));
    VertexLighting lighting;
    GetVertexLighting(&lighting);
    SDL_PushGPUVertexUniformData(cmd, 1, &lighting, sizeof(lighting));
    struct { mat4x4 invProj; f32 soft[4]; } fragParams = { invProj, { g_RenderSettings.enableSoftParticles ? gSoftness : 0.0f, 0.0f, 0.0f, 0.0f } };
    SDL_PushGPUFragmentUniformData(cmd, 0, &fragParams, sizeof(fragParams));
    SDL_DrawGPUPrimitivesIndirect(pass, gArgsBuffer, 0, 1);
}

// emits a straight up burst, runs the real emit + sim passes and reads the pool and draw args back
bool Particles_SelfTest(void)
{
    if (!g_GPUDevice || !g_WindowState.tex_hiz_depth) { AX_WARN("particle self test skipped, no gpu targets"); return true; }

    const u32 count = 64u;
    u32 base = gHead;
    ParticleEmitter e = ParticleEmitterDefault();
    e.position = (float3){ 1.0f, 2.0f, 3.0f };
    e.direction = (float3){ 0.0f, 1.0f, 0.0f };
    e.coneAngle = 0.0f; e.count = count;
    e.speedMin = e.speedMax = 2.0f;
    e.lifeMin = e.lifeMax = 5.0f;
    e.sizeStart = e.sizeEnd = 1.0f; e.sizeJitter = 0.0f; e.radius = 0.0f;
    e.gravity = 0.0f; e.drag = 0.0f; e.emissive = 1.0f; e.spin = 0.0f;
    Particles_Emit(&e);
    {
        // what the cpu is about to upload, to tell a bad request from a bad shader read
        const u32* q = (const u32*)&gRequests[gNumRequests - 1u];
        SDL_Log("PARTICLE request %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x | %08x  (stride %u)",
                q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9], q[10], q[11], q[12], q[13], q[14], q[15], q[16], (u32)sizeof(EmitRequest));
        SDL_Log("PARTICLE half(1.0)=%04x half(2.0)=%04x half(5.0)=%04x back %.3f", FloatToHalf(1.0f), FloatToHalf(2.0f), FloatToHalf(5.0f), HalfToFloat(FloatToHalf(5.0f)));
    }

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    Particles_Update(cmd, M44Identity(), false);
    const u32 poolBytes = count * PARTICLE_STRIDE;
    SDL_GPUTransferBuffer* download = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = poolBytes + 16u });
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    SDL_DownloadFromGPUBuffer(copy, &(SDL_GPUBufferRegion){ gPoolBuffer, base * PARTICLE_STRIDE, poolBytes },
                              &(SDL_GPUTransferBufferLocation){ download, 0 });
    SDL_DownloadFromGPUBuffer(copy, &(SDL_GPUBufferRegion){ gArgsBuffer, 0, 16u },
                              &(SDL_GPUTransferBufferLocation){ download, poolBytes });
    SDL_EndGPUCopyPass(copy);
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    SDL_WaitForGPUFences(g_GPUDevice, true, &fence, 1);
    SDL_ReleaseGPUFence(g_GPUDevice, fence);

    bool ok = true;
    const u32* words = (const u32*)SDL_MapGPUTransferBuffer(g_GPUDevice, download, false);
    const u32* args = words + poolBytes / 4u;
    SDL_Log("PARTICLE args: vertices %u instances %u first %u %u", args[0], args[1], args[2], args[3]);
    ok &= args[0] == 6u && args[1] >= count;

    for (u32 i = 0; i < count; i++)
    {
        const u32* w = words + i * (PARTICLE_STRIDE / 4u);
        f32 pos[3]; MemCopy(pos, w, sizeof(pos));
        f32 vy = HalfToFloat((f16)(w[4] >> 16)), vx = HalfToFloat((f16)(w[4] & 0xFFFFu)), vz = HalfToFloat((f16)(w[5] & 0xFFFFu));
        f32 age = HalfToFloat((f16)(w[5] >> 16));
        f32 life = HalfToFloat((f16)(w[6] & 0xFFFFu));
        f32 size0 = HalfToFloat((f16)(w[8] >> 16)); // spinSize: x spin | y size start << 16
        bool good = Absf32(pos[0] - 1.0f) < 0.01f && Absf32(pos[1] - 2.0f) < 0.01f && Absf32(pos[2] - 3.0f) < 0.01f &&
                    Absf32(vy - 2.0f) < 0.01f && Absf32(vx) < 0.01f && Absf32(vz) < 0.01f &&
                    Absf32(life - 5.0f) < 0.01f && Absf32(age) < 0.01f && Absf32(size0 - 1.0f) < 0.01f;
        if (i == 0u)
            SDL_Log("PARTICLE raw %08x %08x %08x %08x | %08x %08x | %08x %08x | %08x %08x | %08x %08x",
                    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11]);
        if (i == 0u || !good)
            SDL_Log("PARTICLE %u pos %.3f %.3f %.3f vel %.3f %.3f %.3f age %.3f life %.3f size %.3f flags %08x%s",
                    i, pos[0], pos[1], pos[2], vx, vy, vz, age, life, size0, w[3], good ? "" : "  BAD");
        if (!good) { ok = false; if (i > 3u) break; }
    }
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, download);
    SDL_ReleaseGPUTransferBuffer(g_GPUDevice, download);
    return ok;
}
