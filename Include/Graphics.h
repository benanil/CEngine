#ifndef _H_GRAPHICS_
#define _H_GRAPHICS_

#include <SDL3/SDL_gpu.h>
#include "GPUDevice.h"
#include "Math/Half.h"
#include "Math/Matrix.h"
#include "Math/Vector.h"
#include "GLTFParser.h"
#include "RenderLimits.h"
#include "GPUStructs.h"
#include "Texture.h"

#define CHECK_CREATE(var, thing) { if (!(var)) { AX_ERROR("Failed to create %s: %s", thing, SDL_GetError()); /*Quit(2);*/ } }

#define TEXTURE_PAGE_SIZE       (4096 >> SCENE_TEXTURE_MIP_SKIP)
#define TEXTURE_PAGE_LAYERS     64
#define MAX_SCENE_TEXTURES      1024
#define MAX_TEXTURE_DESCRIPTORS 2048
#define MAX_GPU_MATERIALS       2048
#define BLOOM_MAX_MIPS          7    // PostSPDCompute: 7 bloom mips + the DOF half res target fill SDL_GPU's 8 RW storage textures
#define POST_SPD_MAX_GROUPS     4096 // 64x64 px SPD workgroups, covers a 4096x4096 render, sizes the luminance partial sum buffer
#define DOF_MAX_RADIUS          16.0f // half res pixels, matches DOFCommon.hlsl (the gather dilates 2 tiles of 8)
#define DOF_MAX_TILES           (POST_SPD_MAX_GROUPS * 16) // 8x8 half res tiles, 4x4 per PostSPD workgroup

#define BReadRasterBit   SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ
#define BWriteComputeBit SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE
#define BReadCompute     SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ
#define BIndirectBit     SDL_GPU_BUFFERUSAGE_INDIRECT
#define BVertexBit       SDL_GPU_BUFFERUSAGE_VERTEX

#define VFORMAT_F32    SDL_GPU_VERTEXELEMENTFORMAT_FLOAT
#define VFORMAT_FLOAT3 SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3
#define VFORMAT_FLOAT4 SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4
#define VFORMAT_UINT   SDL_GPU_VERTEXELEMENTFORMAT_UINT
#define VFORMAT_UINT2  SDL_GPU_VERTEXELEMENTFORMAT_UINT2
#define VFORMAT_HALF2  SDL_GPU_VERTEXELEMENTFORMAT_HALF2
#define VFORMAT_HALF4  SDL_GPU_VERTEXELEMENTFORMAT_HALF4
#define VFORMAT_UBYTE4 SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4
#define VFORMAT_NBYTE4 SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM

#define TEX_DEPTH_STENCIL  SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET
#define TEX_COMP_READ      SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ
#define TEX_COMP_WRITE     SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE

#define TEX_COLOR_TARGET   SDL_GPU_TEXTUREUSAGE_COLOR_TARGET
#define TEX_SAMPLER        SDL_GPU_TEXTUREUSAGE_SAMPLER
#define TEX_SMP_CNT1       SDL_GPU_SAMPLECOUNT_1

#define TEX_FMT_D32_FLT    SDL_GPU_TEXTUREFORMAT_D32_FLOAT
// MLAA's two 8 bit edge counts in one texel, matches MLAA_COUNT_FORMAT in MLAACommon.hlsl
#if defined(IS_WEB) || defined(IS_MOBILE)
#define TEX_FMT_MLAA_COUNT SDL_GPU_TEXTUREFORMAT_R32_UINT
#else
#define TEX_FMT_MLAA_COUNT SDL_GPU_TEXTUREFORMAT_R16_UINT
#endif
#define TEX_FMT_R32_FLT    SDL_GPU_TEXTUREFORMAT_R32_FLOAT
#define TEX_FMT_HALF4      SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT
#define TEX_FMT_R32_UINT   SDL_GPU_TEXTUREFORMAT_R32_UINT
#define TEX_FMT_8UNORM4    SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM
#define TEX_FMT_8UNORM2    SDL_GPU_TEXTUREFORMAT_R8G8_UNORM
#define TEX_FMT_8UNORM1    SDL_GPU_TEXTUREFORMAT_R8_UNORM
// compute written 8 bit targets. r8/rg8 storage is not core webgpu, the IS_WEB shaders write rgba8
#ifdef IS_WEB
#define TEX_FMT_STORAGE_8UNORM1 TEX_FMT_8UNORM4
#define TEX_FMT_STORAGE_8UNORM2 TEX_FMT_8UNORM4
#else
#define TEX_FMT_STORAGE_8UNORM1 TEX_FMT_8UNORM1
#define TEX_FMT_STORAGE_8UNORM2 TEX_FMT_8UNORM2
#endif

#define LIGHT_FLAG_SHADOWED (1u << 0)
#define LIGHT_SHADOW_INDEX_INVALID 0xffu

#define MATERIAL_FLAG_ALPHA_MASK       (1u << 0)
#define MATERIAL_FLAG_ALPHA_ALL_LODS   (1u << 1)
#define MATERIAL_ALPHA_CUTOFF_SHIFT    8u
#define MATERIAL_ALPHA_CUTOFF_MASK     (0xffu << MATERIAL_ALPHA_CUTOFF_SHIFT)

// sub allocation of the cpu/gpu mega buffers. tlsf runs directly over the cpu
// mirrors, allocations are over sized and rounded up to the element stride.
// raw is the heap pointer, keep it to shrink or free
#define GEOMETRY_ALLOC_FAIL 0xFFFFFFFFu

#if defined(__cplusplus)
extern "C" {
#endif

enum TexFlags_
{
    TexFlags_None                = 0,
    TexFlags_MipMap              = 1,
    TexFlags_DontDeleteCPUBuffer = 2,

};
typedef s32 TexFlags;

enum GraphicType_
{
    GraphicType_Byte, // -> 0x1400 in opengl 
    GraphicType_UnsignedByte, 
    GraphicType_Short,
    GraphicType_UnsignedShort, 
    GraphicType_i32,
    GraphicType_Unsignedi32,
    GraphicType_Float,
    GraphicType_TwoByte,
    GraphicType_ThreeByte,
    GraphicType_FourByte,
    GraphicType_Double,
    GraphicType_Half, // -> 0x140B in opengl
    GraphicType_XYZ10W2, // GL_i32_2_10_10_10_REV

    GraphicType_Vector2f,
    GraphicType_Vector3f,
    GraphicType_Vector4f,

    GraphicType_Vector2i,
    GraphicType_Vector3i,
    GraphicType_Vector4i,
    // matrix types
    GraphicType_M22,
    GraphicType_M33,
    GraphicType_M44,

    GraphicType_NormalizeBit = 1 << 31
};
typedef s32 GraphicType;

typedef enum GeometryBufferKind_
{
    GeometryBuffer_SkinnedVertex,
    GeometryBuffer_SurfaceVertex,
    GeometryBuffer_Index,
    GeometryBuffer_TerrainVert,
    GeometryBuffer_TerrainIndex,
    GeometryBuffer_Count
} GeometryBufferKind;

// https://www.yosoygames.com.ar/wp/2018/03/vertex-formats-part-1-compression/
typedef struct AVertex_
{
    // xyz unorm16 normalized to the primitive AABB, w stores RGBA5551 vertex color
    u64 position; 
    u32 octTbn;
    u32 texCoord; // half2
} AVertex;

typedef struct ASkinedVertex_
{
    u32 positionXY;
    u32 positionZW;
    u32 octTbn;   // XY11Z10
    u32 texCoord; // half2
    u32 joints;   // rgb8u
    u32 weights;  // rgb8u
} ASkinedVertex;

// terrain geometry heaps, filled by Source/Terrain
#define T_CHUNK_CELLS    16

// these back both the CPU mirrors (Graphics.c) and the GPU mirror (Rendering.c) - keep sane.
// bigger T_CHUNK_CELLS means fewer resident chunks short-circuit as fully empty
// (each spans more height), so real occupancy per view volume goes up - rescale
// this budget when T_CHUNK_CELLS changes, don't just watch the eviction warning.
#if defined(IS_MOBILE) && !defined(IS_WEB)
#define T_MAX_VERTICES        (3u << 20)  // android: 12 MB of 72 were used at the default draw distance, ~3x headroom
#elif defined(IS_WEB) || defined(IS_MOBILE)
#define T_MAX_VERTICES        (6u << 20)  // wasm32 address space and phone memory, see RenderLimits.h
#else
#define T_MAX_VERTICES        (30u << 20) // 360MB at 12B/vertex, 245MB used at TERRAIN_DRAW_DISTANCE_MAX (2000 m)
#endif
// indices are chunk-relative u16 (per-chunk vertex count is capped at
// T_MARCHING_VERTEX_CAP == 65536); sized over the real indices:vertices ratio of an indexed mesh and its lod set
// (~6.2 measured), or the index heap exhausts first and silently caps vertex use
#if defined(IS_MOBILE) || defined(IS_WEB)
#define T_MAX_INDICES          (T_MAX_VERTICES * 5u)
#else
#define T_MAX_INDICES          (T_MAX_VERTICES * 7u) // 420MB at 2B/index, 253MB used at 2000 m
#endif

typedef struct tVertexData_
{
    u32 position;  // u16 fixed x/y/z local to chunk, w unused
    u32 normal;    // packed normal/tangent (PackNormalTangent)
    u32 materials; 
} tVertex;

enum LightType_
{
    LightType_Point = 0,
    LightType_Spot  = 1,
    LightType_Rect  = 2,
};
typedef u32 LightType;

static inline u8 LightGPU_ColorByte(f32 value)
{
    return (u8)(Saturatef32(value) * 255.0f + 0.5f);
}

static inline void LightGPU_SetColor3(LightGPU* light, const f32* color)
{
    light->colorR = LightGPU_ColorByte(color[0]);
    light->colorG = LightGPU_ColorByte(color[1]);
    light->colorB = LightGPU_ColorByte(color[2]);
}

static inline void LightGPU_GetColor3(const LightGPU* light, f32* color)
{
    const f32 scale = 1.0f / 255.0f;
    color[0] = (f32)light->colorR * scale;
    color[1] = (f32)light->colorG * scale;
    color[2] = (f32)light->colorB * scale;
}

static inline void LightGPU_SetIntensity(LightGPU* light, f32 intensity)
{
    light->intensity = FloatToHalf(intensity);
}

static inline f32 LightGPU_GetIntensity(const LightGPU* light)
{
    return HalfToFloat(light->intensity);
}

static inline void LightGPU_SetDirectionCone(LightGPU* light, const f32* directionCone)
{
    Float4ToHalf4(light->directionCone, directionCone);
}

static inline void LightGPU_GetDirectionCone(const LightGPU* light, f32* directionCone)
{
    Half4ToFloat4(directionCone, light->directionCone);
}

typedef struct WindowState
{
    SDL_GPUTexture* tex_depth, *tex_hiz_depth, *tex_color, *tex_color_msaa, *tex_depth_msaa, *tex_post, *tex_hiz;
    // half res 8 bit targets are shared by lifetime within one frame:
    // tex_hbao: AO scratch, then the god ray intensity (marched after the forward pass)
    // tex_contact_shadow: GTAO's packed depth edges during the AO passes, then the contact shadows
    SDL_GPUTexture* tex_hbao, *tex_hbao_blur, *tex_hbao_normal, *tex_contact_shadow;
    SDL_GPUTexture* tex_gtao_depth;        // half res linear depth mips, only while GTAO is selected
    // half res HDR: reflections + SSR_MIP_COUNT-1 blur mips (rgb premultiplied by confidence a) until the forward
    // pass, then mip 0 is the depth of field input, rgb + signed CoC from PostSPD. only while SSR or DOF is on
    SDL_GPUTexture* tex_ssr;
    SDL_GPUTexture* tex_ssr_off;           // 1x1 zero, bound in place of tex_ssr when the pass is skipped. persistent across resizes
    SDL_GPUTexture* tex_bloom_ping, *tex_bloom_pong;
    SDL_GPUTexture* tex_bloom_downsample[BLOOM_MAX_MIPS];
    SDL_GPUTexture* tex_bloom_upsample[BLOOM_MAX_MIPS];
    SDL_GPUBuffer*  buf_bloom_spd_counter; // AMD FFX SPD global atomic counter, zero-initialized once at creation
    SDL_GPUTexture* tex_bloom_spd_dummy[8]; // distinct 1x1 padding targets for SPD UAV slots >= bloom_mip_count (never written; must not alias a real mip texture or SDL_GPU's layout tracker double-transitions it)
    SDL_GPUBuffer*  buf_hiz_spd_counter; // AMD FFX SPD global atomic counter for the Hi-Z downscale chain, zero-initialized once at creation
    SDL_GPUTexture* tex_scene;             // HDR scene with the sky composited in (SkyCompositeCompute), source of bloom, auto exposure and tonemap
    SDL_GPUBuffer*  buf_lum_partial;       // POST_SPD_MAX_GROUPS floats, per PostSPD workgroup sum of log2 luminance, read by the auto exposure adapt pass
#ifdef IS_WEB
    SDL_GPUBuffer*  buf_spd_mip5;          // 64x64 packed half4 mirror of SPD mip 5, rgba16f storage can't be read back on webgpu
#endif
    SDL_GPUBuffer*  buf_dof_tile;          // DOF_MAX_TILES floats, max |CoC| per 8x8 half res tile, written by PostSPDCompute
    // half res gathered layers, composited in the tonemap, only while DOF is on. the far layer reuses bloom downsample
    // mip 0 (dead after the upsample), tex_dof_far exists only when there is no upsample chain
    SDL_GPUTexture* tex_dof_far, *tex_dof_near;
    SDL_GPUTexture* tex_froxel_scatter[2]; // 3D, rgb in-scattered light * scattering, a extinction. ping-pong, the other one is the history
    SDL_GPUTexture* tex_froxel_integrated; // 3D, rgb in-scatter from the camera to the slice, a transmittance. read by the tonemap
    SDL_GPUTexture* tex_hiz_spd_dummy[8]; // distinct 1x1 r32f padding targets for SPD UAV slots with no real tex_hiz mip level (tiny-resolution edge case)
    SDL_GPUTexture* tex_mlaa_edge_mask, *tex_mlaa_edge_count, *tex_mlaa_output;
    SDL_GPUTexture* tex_shadow_depth, *tex_shadow_color;
    SDL_GPUTexture* tex_point_shadow_depth, *tex_point_shadow_color;
    SDL_GPUTexture* tex_spot_shadow_depth, *tex_spot_shadow_color;
    SDL_Window* window;
    u32 prev_width, prev_height;     // swapchain size, the ui renders at this resolution
    u32 render_width, render_height; // scene texture size, prev_* scaled by renderScale
    u32 bloom_width, bloom_height, bloom_mip_count;
    u32 dof_tiles_x, dof_tiles_y;
    u32 hiz_width, hiz_height, hiz_mip_count;
    mat4x4 hiz_view_proj;
    bool hiz_valid;
    mat4x4 froxel_prev_view_proj;     // unjittered view proj the history volume was built with
    f32 froxel_prev_camera[4];        // xyz position of that frame
    f32 froxel_prev_forward[4];       // xyz camera forward of that frame
    u32 froxel_frame;                 // selects the ping-pong volume and the jitter
    bool froxel_history_valid;
    mat4x4 ssr_prev_view_proj;        // view proj tex_scene was rendered with, the reflections reproject their hits into it
    bool ssr_history_valid;           // tex_scene holds a finished frame of the current size
    bool ssr_active;                  // this frame traced into tex_ssr, else the forward pass binds tex_ssr_off
    bool ssr_off_cleared;             // tex_ssr_off was cleared to zero once
} WindowState;

// ui layout space is the swapchain size divided by this (window display scale, phones are 2-3). set every frame by UIBeginFrame
AX_ENGINE_DATA f32 g_UIDpiScale;
AX_ENGINE_DATA f32 g_UIUserScale; // editor DPI setting, multiplies the display scale
void GraphicsUpdateUIScale(void);
void GraphicsLogTexture(const SDL_GPUTextureCreateInfo* info, const char* label); // android: logs big gpu textures with a running total
AX_ENGINE_DATA WindowState g_WindowState;
static inline f32 UIScreenW(void) { return (f32)(g_WindowState.prev_width  > 0u ? g_WindowState.prev_width  : 1u) / g_UIDpiScale; }
static inline f32 UIScreenH(void) { return (f32)(g_WindowState.prev_height > 0u ? g_WindowState.prev_height : 1u) / g_UIDpiScale; }

typedef struct DrawBuffers_
{
    SDL_GPUBuffer* sparseIndices;
    SDL_GPUBuffer* args;
    SDL_GPUBuffer* occludedList; // two phase occlusion: [0..2] late cull dispatch args, [3] count, then Hi-Z rejected entities
    SDL_GPUBuffer* lateArgs;     // args of the late twin (RenderSetBuffers.drawLate), the early reset clears them
    SDL_GPUBuffer* occludedDispatch; // copy of the occludedList header the late pass dispatches from: an indirect source
                                     // can't be a read-write storage binding of the same pass (webgpu rejects it)
} DrawBuffers;

// per scene gpu mirrors of one render set, owned by Scene
typedef struct RenderSetBuffers_
{
    SDL_GPUBuffer* primitiveGroup;
    SDL_GPUBuffer* primitiveGroupLOD;
    SDL_GPUBuffer* entity;
    SDL_GPUBuffer* visibilityMask;
    SDL_GPUBuffer* visibleCount;
    SDL_GPUBuffer* dispatchArgs;
    DrawBuffers draw;
    DrawBuffers drawLate; // two phase occlusion: entities the Hi-Z of last frame hid but this frame's does not
} RenderSetBuffers;

// shared per set type: pipelines and the vertex pools every scene draws from
typedef struct RenderSetShared_
{
    SDL_GPUGraphicsPipeline* forwardPipeline; // Forward+ opaque pass
    SDL_GPUGraphicsPipeline* depthPipeline;
    SDL_GPUGraphicsPipeline* shadowPipeline;
    SDL_GPUGraphicsPipeline* pointShadowPipeline;
    SDL_GPUGraphicsPipeline* spotShadowPipeline;
    SDL_GPUBuffer*           vertexBuffer;
} RenderSetShared;

typedef struct RenderState
{
    SDL_GPUGraphicsPipeline* linePipeline;
    SDL_GPUGraphicsPipeline* slugPipeline;
    SDL_GPUGraphicsPipeline* slug2DPipeline;
    SDL_GPUGraphicsPipeline* slugDepthPipeline;
    SDL_GPUGraphicsPipeline* uiShapePipeline;
    SDL_GPUGraphicsPipeline* uiImagePipeline;
    SDL_GPUGraphicsPipeline* transparentForwardPipeline;
    // surface shaders built with FOLIAGE_SHADING, for scenes with leafShading
    SDL_GPUGraphicsPipeline* leafForwardPipeline;
    SDL_GPUGraphicsPipeline* leafDepthPipeline;
    SDL_GPUGraphicsPipeline* leafShadowPipeline;
    SDL_GPUGraphicsPipeline* leafClipShadowPipeline; // the leaf textures cut out, enableFoliageShadowClip
    SDL_GPUGraphicsPipeline* foliageDepthPipeline;    // msaa only: foliage depth inside the forward pass
    SDL_GPUGraphicsPipeline* foliageForwardPipeline;  // msaa only: shades where the depth is equal
    SDL_GPUSampler*          sampler;
    SDL_GPUBuffer*           exposureBuffer;          // 4 f32 gpu persistent state: adapted exposure, dof focus distance, dof coc scale, dof coc bias
    SDL_GPUSampler*          hiZSampler;
    SDL_GPUSampler*          linearClampSampler;      // bilinear, clamp to edge (post process gathers)
    SDL_GPUSampler*          linearMipClampSampler;   // trilinear, clamp to edge (SSR mip chain, the mip is the blur)
    SDL_GPUSampler*          skyEnvSampler;           // trilinear, u repeats around the azimuth, v clamps at the poles
    SDL_GPUSampler*          shadowSampler;
    SDL_GPUBuffer*           indexBuffer;
    SDL_GPUBuffer*           lineBuffer;
    SDL_GPUBuffer*           lineDrawArgsBuffer;
    SDL_GPUBuffer*           gizmoLineBuffer;
    SDL_GPUBuffer*           terrainVertexBuffer;
    SDL_GPUBuffer*           terrainIndexBuffer; 
    SDL_GPUBuffer*           terrainDrawArgsBuffer;
    SDL_GPUBuffer*           terrainShadowArgsBuffer; // per cascade culled copy of the draw args
    SDL_GPUBuffer*           terrainChunkLocationBuffer;
    SDL_GPUBuffer*           lightBuffer;
    SDL_GPUBuffer*           pointShadowMatrixBuffer;
    SDL_GPUBuffer*           spotShadowMatrixBuffer;
    SDL_GPUBuffer*           cullDummyBuffers[2]; // CullDrawArgs occlusion slots of draw buffers without two phase occlusion
    SDL_GPUBuffer*           lightVisibilityBuffer;
    SDL_GPUBuffer*           lightGridBuffer;     // Forward+: per-tile {offset,count}
    SDL_GPUBuffer*           lightIndexBuffer;    // Forward+: flat per-tile light index list
    SDL_GPUBuffer*           uiShapeBuffer;
    SDL_GPUBuffer*           uiShapeDrawArgsBuffer;
    SDL_GPUBuffer*           shadowCascadeBuffer;
    RenderSetShared          skinned;
    RenderSetShared          surface;
    SDL_GPUTexture*          skyNoise3D;
    SDL_GPUTexture*          skyEnvironment; // SKY_ENV_WIDTH x HEIGHT equirect sky radiance + SKY_ENV_MIP_COUNT-1 blur mips (image based lighting)
    SDL_GPUTexture*          skyIrradiance;  // cosine convolved skyEnvironment, the diffuse ambient
    SDL_GPUTexture*          envFilterSource; // unfiltered equirect + box mips the GGX prefilter samples (sky, then each probe). NULL on mobile
    // reflection probes (ReflectionProbes.c): per probe layers in the sky environment layout, and the capture targets
    SDL_GPUTexture*          probeEnvironment; // 2d array, MAX_REFLECTION_PROBES layers of SKY_ENV size + mips
    SDL_GPUTexture*          probeIrradiance;  // 2d array, SKY_IRRADIANCE size per probe
    SDL_GPUTexture*          probeFaces;       // 2d array of the 6 captured cube faces
    SDL_GPUTexture*          probeFacePrepass; // r32 color target of the capture depth prepass
    SDL_GPUTexture*          probeFaceDepth;   // capture depth, scene sample count
    SDL_GPUTexture*          probeFaceMSAA;    // msaa capture color, resolves into probeFaces. NULL without msaa
    SDL_GPUTexture*          neutralWhite;     // 1x1 r8 = 1, the capture's ao and contact shadow
    SDL_GPUTexture*          distantShadowColor; // shadow map size r32 sun depth past the cascades (Shadow.c), sampled
    SDL_GPUTexture*          distantShadowDepth;
    SDL_GPUTexture*          skyPanorama; // IS_MOBILE: sky and clouds per direction, the composite reads it
    SDL_GPUSampleCount       sceneSampleCount;
    u32                      numLights;
} RenderState;


typedef struct Graphics_
{
    ASkinedVertex* SkinnedVertexBuffer;
    AVertex*       SurfaceVertexBuffer;
    void*          TerrainVertexBuffer;
    u32*           TerrainIndexBuffer;
    u32*           IndexBuffer;
    u32            NumIndices;          // in use stats, not cursors
    u32            NumSkinnedVertices;
    u32            NumSurfaceVertices;
} Graphics;

extern RenderState g_RenderState;
extern Graphics    gGFX; // geometry heap, its cpu mirrors and the other engine wide buffers

static inline s32 GetRootNodeIdx(SceneBundle* bundle)
{
    s32 node = 0;
    if (bundle->numScenes > 0) {
        AScene defaultScene = bundle->scenes[bundle->defaultSceneIndex];
        node = defaultScene.nodes[0];
    }
    return node;
}

// per scene render set gpu buffers, implemented in Rendering.c
void CreateRenderSetBuffers(RenderSetBuffers* buffers, u32 maxEntities, u32 maxGroups, bool lateDraws);
void CreateDrawBuffers(DrawBuffers* draw, u32 maxEntities, u32 maxGroups, bool occlusionLists);
void DestroyRenderSetBuffers(RenderSetBuffers* buffers);
void DestroyDrawBuffers(DrawBuffers* buffers);

// out: element offset of count free elements, GEOMETRY_ALLOC_FAIL when full
u32  GeometryHeapAlloc(GeometryBufferKind kind, u32 count, void** raw);
// logs used / total MB of each CPU geometry heap (their GPU mirrors are the same size), to size the MAX_* limits
void GeometryHeapLogUsage(const char* when);
// shrinks an allocation in place down to newCount elements past offset
void GeometryHeapShrink(GeometryBufferKind kind, void* raw, u32 offset, u32 newCount);
void GeometryHeapFree(GeometryBufferKind kind, void* raw);

// queues an element range of a cpu mega buffer for upload to its gpu mirror,
// flushed by the renderer once per frame (and on init, ranges queued before the
// gpu buffers exist are kept). implemented in Rendering.c
void Rendering_QueueGeometryUpload(GeometryBufferKind kind, u32 begin, u32 end);

void GraphicsInit(bool msaa, SDL_Window* window, s32 width, s32 height);

// Creates or recreates the sun shadow textures (cascades and distant map) at g_RenderSettings.shadowMapSize.
// Returns true when they were recreated, the shadow cache is dropped so every map redraws
bool GraphicsApplyShadowMapSize(void);

// depth attachment format of every shadow pass: D16 when the device renders to it (the sampled depth is the color target,
// the depth buffer is only z tested), else D32. set by GraphicsInit before the pipelines are created
extern SDL_GPUTextureFormat g_ShadowDepthFormat;

// Applies g_RenderSettings.msaaSamples to the scene raster targets. Returns true when
// the active sample count changed and scene pipelines/textures must be recreated.
bool GraphicsApplyMSAASettings(void);
u32  GraphicsGetActiveMSAASamples(void);

// applies g_RenderSettings.vsyncMode to the swapchain, not between acquire and submit
void GraphicsApplyVSync(void);
// once per frame after submit: waits for the frame's slot at half rate, otherwise returns at once
void GraphicsPaceFrame(void);

void CreateWindowBuffers();

// scene texture resolution: the scene view size (window size when no scene view is
// active) scaled by g_RenderSettings.renderScale (clamped)
void GetRenderResolution(u32 windowW, u32 windowH, u32* outW, u32* outH);

// while a scene view window is open the 3d scene renders at its content size and the
// editor shows the texture inside the window instead of the fullscreen blit. 0 0 disables
void SetSceneViewSize(u32 width, u32 height);
// overrides w/h with the scene view size, returns true while one is active
bool GetSceneViewSize(u32* w, u32* h);

void GraphicsDestroy();

Texture Create64pxBitTexture(const u64 rows[64], u32 pixels[64 * 64], u32 color, const char* label);

Texture rImportTexture(const char* path, TexFlags flags, const char* label);

Texture rCreateTexture(int width, int height, const void* data, SDL_GPUTextureFormat format,
                       TexFlags flags, SDL_GPUTextureUsageFlags usage, const char* label);

Texture rCreateTexture2DArray(int width, int height, int layers, const void* data, SDL_GPUTextureFormat format, 
                              TexFlags flags, SDL_GPUTextureUsageFlags usage, const char* label);

SDL_GPUTexture* CreateSceneColorTexture(u32 drawablew, u32 drawableh, SDL_GPUSampleCount sampleCount);

#define GTAO_DEPTH_MIP_COUNT 4u // mirrored by GTAOCommon.hlsl

// frame targets of optional effects: created when first needed, released when the effect is turned off
// (SDL defers the release until the gpu is done with it)
void UpdateOptionalTexture(SDL_GPUTexture** texture, bool needed, u32 width, u32 height, SDL_GPUTextureFormat format,
                           SDL_GPUTextureUsageFlags usage, u32 mipLevels, const char* label);

SDL_GPUTexture* CreateTexture2D(u32 width, u32 height,
                                SDL_GPUTextureFormat format,
                                SDL_GPUTextureUsageFlags usage,
                                SDL_GPUSampleCount sampleCount,
                                u32 mipLevels,
                                const char* label);

SDL_GPUTexture* CreateTexture2DArray(u32 width, u32 height, u32 layers,
                                     SDL_GPUTextureFormat format,
                                     SDL_GPUTextureUsageFlags usage,
                                     const char* label);

SDL_GPUTexture* CreateTexture3D(u32 width, u32 height, u32 depth,
                                SDL_GPUTextureFormat format,
                                SDL_GPUTextureUsageFlags usage,
                                const char* label);

Texture LoadTextureArray(const char* const* paths, u32 count, s32 size, bool srgb,
                         const char* label, const char* errorLabel);

void rDeleteTexture(Texture texture);

void UploadTextureRegion(Texture texture, u32 layer, u32 x, u32 y, u32 width, u32 height, u32 srcWidth, u32 srcHeight, const void* data);

void GenerateTextureMips(Texture texture);

void ReleaseTexture(Texture* texture);

s32 GraphicsTypeToSize(GraphicType type);

SDL_GPUBuffer* CreateBuffer(const void* buffer, size_t bufferSize, SDL_GPUBufferUsageFlags bufferUsage, const char* debugName);

void UpdateGPUBuffer(SDL_GPUBuffer* buffer, const void* data, size_t bufferSize, size_t offset);

void UpdateGPUBufferCycle(SDL_GPUBuffer* buffer, const void* data, size_t bufferSize, size_t offset, bool cycle);

SDL_GPUTexture* CreateHiZDepthTexture(u32 drawablew, u32 drawableh);

SDL_GPUTexture* CreateHBAOTexture(u32 hbaoWidth, u32 hbaoHeight);

SDL_GPUTexture* CreateHiZTexture(u32 drawablew, u32 drawableh, u32* mipCount);

SDL_GPUTexture* CreateNoise3DTexture(u32 size);

#if defined(__cplusplus)
}
#endif

#endif
