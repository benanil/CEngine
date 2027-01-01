#include "RenderingInternal.h"
#include "Include/Algorithm.h"
#include "Include/Terrain.h"

typedef struct ShadowCandidate_
{
    u32 lightIndex;
    f32 distanceSq;
} ShadowCandidate;

ShadowData pointShadows;
ShadowData spotShadows;

static inline v128f VCALL TransformPoint(mat4x4 m, v128f p)
{
    return Vec3Transform(p, m.r);
}

static inline v128f VCALL AddScaled(v128f a, v128f b, float scale)
{
    return VecFmadd(b, VecSet1(scale), a);
}

static float CascadeSplitDistance(float shadowNear, float shadowFar, u32 cascade)
{
    float splitNear = Maxf32(shadowNear, Minf32(g_RenderSettings.shadowSplitNearDistance, shadowFar * 0.5f));
    float p = (float)(cascade + 1u) / (float)SHADOW_CASCADE_COUNT;
    float logSplit = splitNear * Powf(shadowFar / splitNear, p);
    float uniformSplit = Lerpf32(splitNear, shadowFar, p);
    return Maxf32(shadowNear, Minf32(shadowFar, Lerpf32(uniformSplit, logSplit, Saturatef32(g_RenderSettings.shadowPSSMLambda))));
}

void UploadShadowCascadeBuffer(const ShadowCascadeData* cascades)
{
    struct {
        mat4x4 lightViewProj[SHADOW_MATRIX_COUNT]; // ShadowCascadeBuffer in Shadow.hlsl
        float  splitDistances[4];
    } gpuCascades;

    for (u32 matrix = 0; matrix < SHADOW_MATRIX_COUNT; matrix++)
        gpuCascades.lightViewProj[matrix] = M44Transpose(cascades->lightViewProj[matrix]);
    for (u32 cascade = 0; cascade < SHADOW_CASCADE_COUNT; cascade++)
        gpuCascades.splitDistances[cascade] = cascades->splitDistances[cascade];
    gpuCascades.splitDistances[3] = cascades->splitDistances[SHADOW_CASCADE_COUNT - 1u];

    UpdateGPUBufferCycle(g_RenderState.shadowCascadeBuffer, &gpuCascades, sizeof(gpuCascades), 0, true);
}

static SDL_GPUColorTargetInfo MakeShadowColorTarget(WindowState* winstate, u32 layer)
{
    SDL_GPUColorTargetInfo target;
    SDL_zero(target);
    target.load_op  = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE;
    target.clear_color.r = 1.0f;
    target.texture = winstate->tex_shadow_color;
    target.mip_level = layer;
    target.cycle = false;
    return target;
}

static SDL_GPUColorTargetInfo MakeLocalShadowColorTarget(SDL_GPUTexture* texture, u32 layer)
{
    SDL_GPUColorTargetInfo target;
    SDL_zero(target);
    target.load_op  = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE;
    target.clear_color.r = 1.0f;
    target.texture = texture;
    target.layer_or_depth_plane = layer;
    target.cycle = false;
    return target;
}

static SDL_GPUDepthStencilTargetInfo MakeShadowDepthTarget(SDL_GPUTexture* texture, u32 layer)
{
    SDL_GPUDepthStencilTargetInfo target = MakeDepthTarget(texture, SDL_GPU_LOADOP_CLEAR);
    target.store_op  = SDL_GPU_STOREOP_DONT_CARE; // only z testing, the sampled depth is the color target
    target.mip_level = layer;
    return target;
}

static SDL_GPUDepthStencilTargetInfo MakeLocalShadowDepthTarget(SDL_GPUTexture* texture)
{
    SDL_GPUDepthStencilTargetInfo target = MakeDepthTarget(texture, SDL_GPU_LOADOP_CLEAR);
    target.store_op = SDL_GPU_STOREOP_DONT_CARE;
    return target;
}

static u32  gShadowMapSize;        // size the sun shadow textures were created with
static bool gShadowCacheValid;     // false: every cascade and the distant map redraw next frame

static u32 RequestedShadowMapSize(void)
{
    return g_RenderSettings.shadowMapSize >= SHADOW_MAP_SIZE_ULTRA ? SHADOW_MAP_SIZE_ULTRA : SHADOW_MAP_SIZE;
}

static void CreateDistantShadowTextures(u32 size)
{
#ifdef IS_MOBILE
    // no distant map on mobile: a 1x1 stand in fills the shaders' declared slot, never written or sampled
    g_RenderState.distantShadowColor = CreateTexture2D(1u, 1u, TEX_FMT_R32_FLT, TEX_COLOR_TARGET | TEX_SAMPLER, TEX_SMP_CNT1, 1u, "Distant Shadow Color");
    g_RenderState.distantShadowDepth = NULL;
    return;
#endif
    g_RenderState.distantShadowColor = CreateTexture2D(size, size, TEX_FMT_R32_FLT, TEX_COLOR_TARGET | TEX_SAMPLER,
                                                       TEX_SMP_CNT1, 1u, "Distant Shadow Color");
    g_RenderState.distantShadowDepth = CreateTexture2D(size, size, g_ShadowDepthFormat, TEX_DEPTH_STENCIL,
                                                       TEX_SMP_CNT1, 1u, "Distant Shadow Depth");
}

// the maps of the point and spot lights, the shaders read the size from the textures
static void CreateLocalShadowTextures(u32 size)
{
    WindowState* winstate = &g_WindowState;
    u32 width = size * POINT_SHADOW_FACE_COUNT; // the six faces side by side
    winstate->tex_point_shadow_depth = CreateTexture2D(width, size, g_ShadowDepthFormat, TEX_DEPTH_STENCIL, TEX_SMP_CNT1, 1, "Point Shadow Depth Texture");
    winstate->tex_spot_shadow_depth  = CreateTexture2D(size, size, g_ShadowDepthFormat, TEX_DEPTH_STENCIL, TEX_SMP_CNT1, 1, "Spot Shadow Depth Texture");
    winstate->tex_point_shadow_color = CreateTexture2DArray(width, size, POINT_SHADOW_MAX_LIGHTS, TEX_FMT_R32_FLT, TEX_COLOR_TARGET | TEX_SAMPLER, "Point Shadow Color Texture");
    winstate->tex_spot_shadow_color  = CreateTexture2DArray(size, size, SPOT_SHADOW_MAX_LIGHTS, TEX_FMT_R32_FLT, TEX_COLOR_TARGET | TEX_SAMPLER, "Spot Shadow Color Texture");
}

bool GraphicsApplyShadowMapSize(void)
{
    u32 size = RequestedShadowMapSize();
    if (size == gShadowMapSize) return false;

    WindowState* winstate = &g_WindowState;
    bool recreate = gShadowMapSize != 0u;
    if (recreate)
    {
        SDL_WaitForGPUIdle(g_GPUDevice);
        SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_shadow_depth);
        SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_shadow_color);
        if (g_RenderState.distantShadowColor) SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.distantShadowColor);
        if (g_RenderState.distantShadowDepth) SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.distantShadowDepth);
        g_RenderState.distantShadowColor = g_RenderState.distantShadowDepth = NULL;
        SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_point_shadow_depth);
        SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_point_shadow_color);
        SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_spot_shadow_depth);
        SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_spot_shadow_color);
    }
    winstate->tex_shadow_depth = CreateTexture2D(size, size, g_ShadowDepthFormat, TEX_DEPTH_STENCIL, TEX_SMP_CNT1, SHADOW_CASCADE_COUNT, "Shadow Depth Texture");
    winstate->tex_shadow_color = CreateTexture2D(size, size, TEX_FMT_R32_FLT, TEX_COLOR_TARGET | TEX_SAMPLER, TEX_SMP_CNT1, SHADOW_CASCADE_COUNT, "Shadow Color Texture");
    if (recreate) CreateDistantShadowTextures(size);
    CreateLocalShadowTextures(size >= SHADOW_MAP_SIZE_ULTRA && SHADOW_MAP_SIZE_ULTRA > SHADOW_MAP_SIZE ? LOCAL_SHADOW_SIZE_ULTRA : POINT_SHADOW_SIZE);
    gShadowMapSize     = size;
    gShadowCacheValid  = false;
    return true;
}

#define DISTANT_SHADOW_MOVE_FRACTION 0.125f  // camera travel, as a fraction of the range, that recenters the distant map
#define SHADOW_SUN_STEP_COS          0.99999048f // cos(0.25 degrees)

// what the distant shadow map was last drawn with
static struct
{
    bool   valid;
    float3 center;
    float3 sunDirection;
    f32    range;
} gDistantShadow;

// the sun direction every sun shadow map is drawn with. it moves in steps: a light that turns a bit
// every frame turns the texel grid with it, so snapping does not hold and the edges flicker
static float3 GetShadowSunDirection(void)
{
    static float3 held; // zero until the first call, which always takes the sun
    float3 sun = GetRenderSunDirection();
    if (F3Dot(sun, held) < SHADOW_SUN_STEP_COS) held = sun;
    return held;
}

// one ortho sun view centered on the camera, sized by distantShadowDistance and snapped to its texel grid
static mat4x4 DistantShadowMatrix(float3 center, f32 range)
{
    float3 sun = GetShadowSunDirection();
    v128f lightViewDir = VecMul(Vec3Load(&sun.x), VecSet1(-1.0f));
    v128f upVec = Absf32(sun.y) > 0.999f ? VecSetR(0.0f, 0.0f, 1.0f, 0.0f) : VecSetR(0.0f, 1.0f, 0.0f, 0.0f);
    mat4x4 view = M44LookAtRHVec(VecZero(), lightViewDir, upVec);
    f32 texelSize = range * 2.0f / (f32)gShadowMapSize;
    v128f centerLight = TransformPoint(view, Vec3Load(&center.x));
    f32 centerDepth = -VecGetZ(centerLight);
    centerLight = VecMul(VecFloor(VecAddf(VecDiv(centerLight, VecSet1(texelSize)), 0.5f)), VecSet1(texelSize));
    f32 casterReach = Maxf32(g_RenderSettings.shadowCameraDistance, 1.0f) + Maxf32(g_RenderSettings.shadowCasterDepthMargin, 1.0f);
    mat4x4 proj = M44OrthoRH(VecGetX(centerLight) - range, VecGetX(centerLight) + range,
                             VecGetY(centerLight) - range, VecGetY(centerLight) + range,
                             centerDepth - range - casterReach, centerDepth + range);
    return M44Multiply(view, proj);
}

// out: true when the distant map has to be drawn this frame, *matrix is what it is drawn and sampled with
static bool UpdateDistantShadow(mat4x4* matrix, bool cacheValid)
{
    bool distantOff = !g_RenderSettings.enableDistantShadows || !g_RenderState.distantShadowColor;
#ifdef IS_MOBILE
    distantOff = true;
#endif
    if (distantOff)
    {
        gDistantShadow.valid = false;
        MemsetZero(matrix, sizeof(*matrix)); // w = 0 in the shaders: off
        return false;
    }
    f32 range = Clampf32(g_RenderSettings.distantShadowDistance, 50.0f, 5000.0f);
    float3 sun = GetShadowSunDirection();
    float3 moved = F3Sub(g_Camera.position, gDistantShadow.center);
    bool redraw = !gDistantShadow.valid || !cacheValid || range != gDistantShadow.range ||
                  F3Dot(moved, moved) > Sqrf(range * DISTANT_SHADOW_MOVE_FRACTION) ||
                  SDL_memcmp(&sun, &gDistantShadow.sunDirection, sizeof(sun)) != 0;
    if (redraw)
    {
        gDistantShadow.valid        = true;
        gDistantShadow.center       = g_Camera.position;
        gDistantShadow.sunDirection = sun;
        gDistantShadow.range        = range;
        *matrix = DistantShadowMatrix(g_Camera.position, range);
    }
    return redraw;
}

ShadowCascadeData CascadedShadowmaps(SDL_GPUCommandBuffer* cmd)
{
    static ShadowCascadeData cachedShadowCascades;
    static u32 shadowFrameIndex = 0;
#ifdef IS_MOBILE
    // one bit per frame of an 8 frame loop: cascade 0 every 2nd frame, 1 every 4th, 2 every 8th.
    // exactly one cascade redraws per frame, the shadow pass cost is flat. sampling uses the cached
    // matrix of each cascade so a stale cascade stays consistent, it only lags moving casters a frame
    static const u8 cascadeCadance[] = { 0x55, 0x22, 0x88 };
    // while the camera and sun hold still (a cascade's texel snapped matrix did not change) the rate drops again.
    // only moving casters can change what a cascade shows, they lag a few frames
    static const u8 cascadeCadanceStill[] = { 0x11, 0x44, 0x88 };
#else
    // one bit per frame of an 8 frame loop: cascade 0 every frame, 1 every 2nd, 2 every 4th.
    // the two far cascades never redraw in the same frame
    static const u8 cascadeCadance[] = { 0xFF, 0x55, 0x22 };
    // while the camera and sun hold still (a cascade's texel snapped matrix did not change) the far cascades redraw
    // every 4th and 8th frame. only moving casters can change what they show, they lag a few frames
    static const u8 cascadeCadanceStill[] = { 0xFF, 0x11, 0x80 };
#endif
    SDL_PushGPUDebugGroup(cmd, "cascade_shadows");
    ShadowCascadeData shadowCascades = GetShadowCascades();
    bool updateCascades[SHADOW_MATRIX_COUNT];
    u32 shadowFrame = (shadowFrameIndex++) & 7;
    u8 frameBit = (1u << shadowFrame);

    for (u32 cascade = 0; cascade < SHADOW_CASCADE_COUNT; cascade++)
    {
        bool still = SDL_memcmp(&shadowCascades.lightViewProj[cascade], &cachedShadowCascades.lightViewProj[cascade], sizeof(mat4x4)) == 0;
        u8 cadence = still ? cascadeCadanceStill[cascade] : cascadeCadance[cascade];
        bool updateCascade = !gShadowCacheValid || ((cadence & frameBit) != 0);
        updateCascades[cascade] = updateCascade;
        if (!updateCascade) continue;

        cachedShadowCascades.lightViewProj[cascade] = shadowCascades.lightViewProj[cascade];
        cachedShadowCascades.splitDistances[cascade] = shadowCascades.splitDistances[cascade];
    }

    updateCascades[SHADOW_DISTANT_INDEX] = UpdateDistantShadow(&cachedShadowCascades.lightViewProj[SHADOW_DISTANT_INDEX], gShadowCacheValid);

    UploadShadowCascadeBuffer(&cachedShadowCascades);
    RendererCullTerrainShadowDraws(cachedShadowCascades.lightViewProj, updateCascades);

    for (u32 cascade = 0; cascade < SHADOW_CASCADE_COUNT; cascade++)
    {
        if (!updateCascades[cascade]) continue;

        mat4x4 shadowViewProj = cachedShadowCascades.lightViewProj[cascade];
        FrustumPlanes shadowFrustum = CreateFrustumPlanes(shadowViewProj);
        // planes.planes[4] = planes.planes[5] = VecZero(); // disable near, far plane frustum check
        // we don't want to draw transparent objects so light passes trough them so they don't cast shadow
        CullScene(cmd, shadowFrustum, shadowViewProj, CullDrawFlag_Shadow | CullDrawFlag_ExcludeTransparent);
        CullExtraScenes(cmd, shadowFrustum, shadowViewProj, CullDrawFlag_Shadow, 1u, NULL);

        WindowState* winstate = &g_WindowState;
        SDL_GPUColorTargetInfo shadow_color_target = MakeShadowColorTarget(winstate, cascade);
        SDL_GPUDepthStencilTargetInfo shadow_depth_target = MakeShadowDepthTarget(winstate->tex_shadow_depth, cascade);
        RenderDepth(cmd, &(DepthPassContext){
            .colorTarget       = &shadow_color_target,
            .depthTarget       = &shadow_depth_target,
            .skinnedPipeline   = g_RenderState.skinned.shadowPipeline,
            .surfacePipeline   = g_RenderState.surface.shadowPipeline,
            .viewProj          = shadowViewProj,
            .shadowMatrixBuffer = g_RenderState.shadowCascadeBuffer,
            .cascadeIndex      = cascade,
            .flags             = DepthPassFlag_ShadowCascades
        });
    }

    // the distant map: same casters and pipelines as a cascade, its own targets, drawn only when it moved
    if (updateCascades[SHADOW_DISTANT_INDEX])
    {
        mat4x4 distantViewProj = cachedShadowCascades.lightViewProj[SHADOW_DISTANT_INDEX];
        FrustumPlanes distantFrustum = CreateFrustumPlanes(distantViewProj);
        CullScene(cmd, distantFrustum, distantViewProj, CullDrawFlag_Shadow | CullDrawFlag_ExcludeTransparent);
        CullExtraScenes(cmd, distantFrustum, distantViewProj, CullDrawFlag_Shadow, 1u, NULL);

        SDL_GPUColorTargetInfo distantColor;
        SDL_zero(distantColor);
        distantColor.load_op       = SDL_GPU_LOADOP_CLEAR;
        distantColor.store_op      = SDL_GPU_STOREOP_STORE;
        distantColor.clear_color.r = 1.0f;
        distantColor.texture       = g_RenderState.distantShadowColor;
        SDL_GPUDepthStencilTargetInfo distantDepth = MakeDepthTarget(g_RenderState.distantShadowDepth, SDL_GPU_LOADOP_CLEAR);
        distantDepth.store_op = SDL_GPU_STOREOP_DONT_CARE;
        RenderDepth(cmd, &(DepthPassContext){
            .colorTarget        = &distantColor,
            .depthTarget        = &distantDepth,
            .skinnedPipeline    = g_RenderState.skinned.shadowPipeline,
            .surfacePipeline    = g_RenderState.surface.shadowPipeline,
            .viewProj           = distantViewProj,
            .shadowMatrixBuffer = g_RenderState.shadowCascadeBuffer,
            .cascadeIndex       = SHADOW_DISTANT_INDEX,
            .flags              = DepthPassFlag_ShadowCascades
        });
    }
    gShadowCacheValid = true;
    SDL_PopGPUDebugGroup(cmd);
    return cachedShadowCascades;
}

static void PointLightShadowMaps(SDL_GPUCommandBuffer* cmd)
{
    WindowState* winstate = &g_WindowState;
    if (pointShadows.count == 0u || !winstate->tex_point_shadow_depth || !winstate->tex_point_shadow_color)
        return;

    for (u32 shadow = 0; shadow < pointShadows.count; shadow++)
    {
        LightGPU* light = &g_RenderLights[pointShadows.lightIndices[shadow]];
        u32 baseLayer = light->shadowIndex * POINT_SHADOW_FACE_COUNT;
        f32 cullSphere[4] = { light->positionRadius[0], light->positionRadius[1], light->positionRadius[2], light->positionRadius[3] };
        Scene* scene = GetActiveScene();
        DispatchCullDrawArgsCompute(cmd, &scene->skinnedSet, &scene->skinnedBuffers, &scene->skinnedBuffers.draw,
                                    (FrustumPlanes){0}, pointShadows.lightViewProj[baseLayer], CullDrawFlag_CullSphere,
                                    POINT_SHADOW_FACE_COUNT, cullSphere);
        DispatchCullDrawArgsCompute(cmd, &scene->surfaceSet, &scene->surfaceBuffers, &scene->surfaceBuffers.draw,
                                    (FrustumPlanes){0}, pointShadows.lightViewProj[baseLayer], CullDrawFlag_CullSphere,
                                    POINT_SHADOW_FACE_COUNT, cullSphere);
        CullExtraScenes(cmd, (FrustumPlanes){0}, pointShadows.lightViewProj[baseLayer],
                        CullDrawFlag_CullSphere, POINT_SHADOW_FACE_COUNT, cullSphere);

        SDL_GPUColorTargetInfo shadow_color_target = MakeLocalShadowColorTarget(winstate->tex_point_shadow_color, light->shadowIndex);
        SDL_GPUDepthStencilTargetInfo shadow_depth_target = MakeLocalShadowDepthTarget(winstate->tex_point_shadow_depth);
        RenderDepth(cmd, &(DepthPassContext){
            .colorTarget          = &shadow_color_target,
            .depthTarget          = &shadow_depth_target,
            .skinnedPipeline      = g_RenderState.skinned.pointShadowPipeline,
            .surfacePipeline      = g_RenderState.surface.pointShadowPipeline,
            .viewProj             = pointShadows.lightViewProj[baseLayer],
            .shadowMatrixBuffer   = g_RenderState.pointShadowMatrixBuffer,
            .cascadeIndex         = baseLayer,
            .flags                = DepthPassFlag_PointShadowSides
        });
    }
}

static void SpotLightShadowMaps(SDL_GPUCommandBuffer* cmd)
{
    WindowState* winstate = &g_WindowState;
    if (spotShadows.count == 0u || !winstate->tex_spot_shadow_depth || !winstate->tex_spot_shadow_color)
        return;

    for (u32 shadow = 0; shadow < spotShadows.count; shadow++)
    {
        LightGPU* light = &g_RenderLights[spotShadows.lightIndices[shadow]];
        u32 layer = light->shadowIndex;
        mat4x4 shadowViewProj = spotShadows.lightViewProj[layer];
        const CullDrawFlags flags = CullDrawFlag_Shadow | CullDrawFlag_ExcludeTransparent;
        CullScene(cmd, CreateFrustumPlanes(shadowViewProj), shadowViewProj, flags);
        CullExtraScenes(cmd, CreateFrustumPlanes(shadowViewProj), shadowViewProj, flags, 1u, NULL);

        SDL_GPUColorTargetInfo shadow_color_target = MakeLocalShadowColorTarget(winstate->tex_spot_shadow_color, layer);
        SDL_GPUDepthStencilTargetInfo shadow_depth_target = MakeLocalShadowDepthTarget(winstate->tex_spot_shadow_depth);
            RenderDepth(cmd, &(DepthPassContext){
                .colorTarget          = &shadow_color_target,
                .depthTarget          = &shadow_depth_target,
                .skinnedPipeline      = g_RenderState.skinned.spotShadowPipeline,
                .surfacePipeline      = g_RenderState.surface.spotShadowPipeline,
                .viewProj             = shadowViewProj,
            .shadowMatrixBuffer   = g_RenderState.spotShadowMatrixBuffer,
            .cascadeIndex         = layer,
            .flags                = DepthPassFlag_SpotShadowSides
        });
    }
}

static f32 LightCameraDistanceSq(const LightGPU* light)
{
    v128f l = VecSub(VecLoad(light->positionRadius), VecLoad(&g_Camera.position.x));
    return Vec3DotfV(l, l);
}

static bool LightIntersectsCameraFrustum(const LightGPU* light)
{
    if (!g_RenderSettings.enableLightFrustumCulling)
        return true;

    mat4x4 viewProj = M44Multiply(g_Camera.view, g_Camera.projection);
    FrustumPlanes frustum = CreateFrustumPlanesRevZ(viewProj);
    v128f center = VecLoad(light->positionRadius);
    f32 radius = Maxf32(light->positionRadius[3], 0.001f);

    for (u32 i = 0u; i < 6u; i++)
    {
        v128f plane = frustum.planes[i];
        f32 distance = VecDotf(plane, VecSelect(VecOne(), center, VecSelect1110));
        f32 planeScale = Sqrtf(Vec3DotfV(plane, plane));
        if (distance + planeScale * radius < -0.001f)
            return false;
    }
    return true;
}

static void AssignNearestShadowSlots(LightType type, u32 maxSlots)
{
    ShadowCandidate candidates[POINT_SHADOW_MAX_LIGHTS + 1];
    u32 count = 0u;
    maxSlots = Minu32(maxSlots, POINT_SHADOW_MAX_LIGHTS);
    if (maxSlots == 0u)
        return;

    for (u32 lightIndex = 0; lightIndex < g_RenderState.numLights; lightIndex++)
    {
        LightGPU* light = &g_RenderLights[lightIndex];
        if (light->type != type || (light->flags & LIGHT_FLAG_SHADOWED) == 0u)
            continue;
        if (!LightIntersectsCameraFrustum(light))
            continue;
        // Skip lights the GPU cull found fully occluded last frame: they
        // contribute no light, so their shadow map would never be sampled.
        if (g_LightVisibilityGate && !g_LightVisiblePrev[lightIndex])
            continue;

        f32 distanceSq = LightCameraDistanceSq(light);
        u32 insert = count;
        while (insert > 0u && distanceSq < candidates[insert - 1u].distanceSq)
            insert--;

        if (insert >= maxSlots)
            continue;

        candidates[count] = (ShadowCandidate){ lightIndex, distanceSq };
        XSWAP(ShadowCandidate, candidates[insert], candidates[count]);
        count = Minu32(count + 1u, maxSlots);
    }

    for (u32 i = 0; i < count; i++)
        g_RenderLights[candidates[i].lightIndex].shadowIndex = i;
}

static void AssignVisibleShadowSlots(void)
{
    for (u32 i = 0; i < g_RenderState.numLights; i++)
        g_RenderLights[i].shadowIndex = LIGHT_SHADOW_INDEX_INVALID;

    u32 maxPointShadows = Minu32((u32)(g_RenderSettings.maxVisiblePointShadows + 0.5f), POINT_SHADOW_MAX_LIGHTS);
    u32 maxSpotShadows  = Minu32((u32)(g_RenderSettings.maxVisibleSpotShadows + 0.5f), SPOT_SHADOW_MAX_LIGHTS);
    AssignNearestShadowSlots(LightType_Point, maxPointShadows);
    AssignNearestShadowSlots(LightType_Spot, maxSpotShadows);
}

static void BuildPointShadowData(ShadowData* data)
{
    static const f32 faceDirs[POINT_SHADOW_FACE_COUNT][4] = {
        {  1.0f,  0.0f,  0.0f, 0.0f }, { -1.0f,  0.0f,  0.0f, 0.0f },
        {  0.0f,  1.0f,  0.0f, 0.0f }, {  0.0f, -1.0f,  0.0f, 0.0f },
        {  0.0f,  0.0f,  1.0f, 0.0f }, {  0.0f,  0.0f, -1.0f, 0.0f }
    };
    static const f32 faceUps[POINT_SHADOW_FACE_COUNT][4] = {
        { 0.0f, -1.0f,  0.0f, 0.0f }, { 0.0f, -1.0f,  0.0f, 0.0f },
        { 0.0f,  0.0f,  1.0f, 0.0f }, { 0.0f,  0.0f, -1.0f, 0.0f },
        { 0.0f, -1.0f,  0.0f, 0.0f }, { 0.0f, -1.0f,  0.0f, 0.0f }
    };

    SDL_zero(*data);
    for (u32 lightIndex = 0; lightIndex < g_RenderState.numLights; lightIndex++)
    {
        LightGPU* light = &g_RenderLights[lightIndex];
        if (light->type != LightType_Point || (light->flags & LIGHT_FLAG_SHADOWED) == 0u || light->shadowIndex >= POINT_SHADOW_MAX_LIGHTS)
            continue;

        u32 shadowIndex = light->shadowIndex;
        data->lightIndices[data->count++] = lightIndex;
        float radius = Maxf32(light->positionRadius[3], POINT_SHADOW_NEAR_PLANE + 0.1f);
        mat4x4 proj = PerspectiveFovRH(90.0f * MATH_DegToRad, 1.0f, 1.0f, POINT_SHADOW_NEAR_PLANE, radius);
        v128f eye = VecLoad(light->positionRadius);

        for (u32 face = 0; face < POINT_SHADOW_FACE_COUNT; face++)
        {
            mat4x4 view = M44LookAtRHVec(eye, VecLoad(faceDirs[face]), VecLoad(faceUps[face]));
            u32 layer = shadowIndex * POINT_SHADOW_FACE_COUNT + face;
            data->lightViewProj[layer] = M44Multiply(view, proj);
        }
    }
}

static void UploadPointShadowMatrixBuffer(const ShadowData* data)
{
    if (!g_RenderState.pointShadowMatrixBuffer || data->count == 0u) return;
    u32 layerCount = data->count * POINT_SHADOW_FACE_COUNT;
    mat4x4 gpuMatrices[POINT_SHADOW_LAYER_COUNT];
    for (u32 layer = 0; layer < layerCount; layer++)
        gpuMatrices[layer] = M44Transpose(data->lightViewProj[layer]);
    UpdateGPUBufferCycle(g_RenderState.pointShadowMatrixBuffer, gpuMatrices, sizeof(mat4x4) * layerCount, 0, true);
}

static void BuildSpotShadowData(ShadowData* data)
{
    SDL_zero(*data);
    for (u32 lightIndex = 0; lightIndex < g_RenderState.numLights; lightIndex++)
    {
        LightGPU* light = &g_RenderLights[lightIndex];
        if (light->type != LightType_Spot || (light->flags & LIGHT_FLAG_SHADOWED) == 0u || light->shadowIndex >= SPOT_SHADOW_MAX_LIGHTS)
            continue;

        u32 shadowIndex = light->shadowIndex;
        data->lightIndices[data->count++] = lightIndex;
        float radius = Maxf32(light->positionRadius[3], SPOT_SHADOW_NEAR_PLANE + 0.1f);
        f32 directionCone[4];
        LightGPU_GetDirectionCone(light, directionCone);
        float coneCos = Clampf32(directionCone[3], -0.95f, 0.995f);
        float fov = 2.0f * ACos(coneCos);
        mat4x4 proj = PerspectiveFovRH(fov, 1.0f, 1.0f, SPOT_SHADOW_NEAR_PLANE, radius);
        v128f eye = VecLoad(light->positionRadius);
        v128f dir = VecLoad(directionCone);
        dir  = VecNorm(dir);
        v128f up = VecSetR(0.0f, 1.0f, 0.0f, 0.0f);
        if (Absf32(directionCone[1]) > 0.999f) up = VecSetR(0.0f, 0.0f, 1.0f, 0.0f);
        data->lightViewProj[shadowIndex] = M44Multiply(M44LookAtRHVec(eye, dir, up), proj);
    }
}

static void UploadSpotShadowMatrixBuffer(const ShadowData* data)
{
    if (!g_RenderState.spotShadowMatrixBuffer || data->count == 0u) return;
    mat4x4 gpuMatrices[SPOT_SHADOW_MAX_LIGHTS];
    for (u32 i = 0; i < data->count; i++)
        gpuMatrices[i] = M44Transpose(data->lightViewProj[i]);
    UpdateGPUBufferCycle(g_RenderState.spotShadowMatrixBuffer, gpuMatrices, sizeof(mat4x4) * data->count, 0, true);
}


void InitShadows()
{
    g_RenderState.shadowCascadeBuffer = CreateBuffer(NULL, sizeof(mat4x4) * SHADOW_MATRIX_COUNT + sizeof(float) * 4,
                                                     BReadRasterBit | BReadCompute | BWriteComputeBit, "ShadowCascadeBuffer");
    g_RenderState.pointShadowMatrixBuffer = CreateBuffer(NULL, sizeof(mat4x4) * POINT_SHADOW_LAYER_COUNT,
                                                         BReadRasterBit | BReadCompute | BWriteComputeBit, "PointShadowMatrixBuffer");
    g_RenderState.spotShadowMatrixBuffer = CreateBuffer(NULL, sizeof(mat4x4) * SPOT_SHADOW_MAX_LIGHTS,
                                                        BReadRasterBit | BReadCompute | BWriteComputeBit, "SpotShadowMatrixBuffer");
    CreateDistantShadowTextures(gShadowMapSize);
    gDistantShadow.valid = false;
    gShadowCacheValid    = false;
}

void RenderShadows(SDL_GPUCommandBuffer* cmd)
{
    if (!g_RenderSettings.enableLocalLights) return;
    SDL_PushGPUDebugGroup(cmd, "local_shadows");
    PointLightShadowMaps(cmd);
    SpotLightShadowMaps(cmd);
    SDL_PopGPUDebugGroup(cmd);
}

void UpdateLightShadows()
{
    SDL_zero(pointShadows);
    SDL_zero(spotShadows);
    if (g_RenderSettings.enableLocalLights)
    {
        AssignVisibleShadowSlots();
        BuildPointShadowData(&pointShadows);
        BuildSpotShadowData(&spotShadows);
        UploadPointShadowMatrixBuffer(&pointShadows);
        UploadSpotShadowMatrixBuffer(&spotShadows);
    }
    else
    {
        for (u32 i = 0; i < g_RenderState.numLights; i++)
            g_RenderLights[i].shadowIndex = LIGHT_SHADOW_INDEX_INVALID;
    }
}

ShadowCascadeData GetShadowCascades(void)
{
    ShadowCascadeData result;
    float shadowNear = Maxf32(g_Camera.nearClip, 0.01f);
    float shadowFar  = Minf32(g_Camera.farClip, Maxf32(g_RenderSettings.shadowMaxDistance, g_Camera.nearClip + 1.0f));
    float aspect     = (float)Maxs32(g_Camera.viewportSize.x, 1) / (float)Maxs32(g_Camera.viewportSize.y, 1);
    float tanHalfFov = Tan(g_Camera.verticalFOV * MATH_DegToRad * 0.5f);

    float3 sunLightDir   = GetShadowSunDirection();
    v128f lightDir       = Vec3Load(&sunLightDir.x);
    v128f lightViewDir   = VecMul(lightDir, VecSet1(-1.0f));
    v128f cameraPosition = Vec3Load(&g_Camera.position.x);

    v128f cameraFront    = Vec3Load(&g_Camera.front.x);
    v128f cameraRight    = Vec3Load(&g_Camera.right.x);
    v128f cameraUp       = Vec3Load(&g_Camera.up.x);
    float previousSplit = shadowNear;

    for (u32 cascade = 0; cascade < SHADOW_CASCADE_COUNT; cascade++)
    {
        float split = CascadeSplitDistance(shadowNear, shadowFar, cascade);
        result.splitDistances[cascade] = split;
        // the cascade has to reach back over the range the shader cross fades from the previous one
        float overlap = Maxf32(g_RenderSettings.shadowCascadeOverlap, previousSplit * SHADOW_CASCADE_BLEND);
        float nearDist = cascade > 0 ? Maxf32(shadowNear, previousSplit - overlap) : previousSplit;
        float farDist  = cascade + 1u < SHADOW_CASCADE_COUNT ? Minf32(shadowFar, split + overlap) : split;
        previousSplit  = split;

        float nearH = tanHalfFov * nearDist;
        float nearW = nearH * aspect;
        float farH  = tanHalfFov * farDist;
        float farW  = farH * aspect;
        v128f nearCenter = AddScaled(cameraPosition, cameraFront, nearDist);
        v128f farCenter  = AddScaled(cameraPosition, cameraFront, farDist);
        v128f corners[8] = {
            AddScaled(AddScaled(nearCenter, cameraUp,  nearH), cameraRight, -nearW),
            AddScaled(AddScaled(nearCenter, cameraUp,  nearH), cameraRight,  nearW),
            AddScaled(AddScaled(nearCenter, cameraUp, -nearH), cameraRight, -nearW),
            AddScaled(AddScaled(nearCenter, cameraUp, -nearH), cameraRight,  nearW),
            AddScaled(AddScaled(farCenter,  cameraUp,  farH),  cameraRight, -farW),
            AddScaled(AddScaled(farCenter,  cameraUp,  farH),  cameraRight,  farW),
            AddScaled(AddScaled(farCenter,  cameraUp, -farH),  cameraRight, -farW),
            AddScaled(AddScaled(farCenter,  cameraUp, -farH),  cameraRight,  farW)
        };

        v128f center = VecAdd(VecAdd(corners[0], corners[1]), VecAdd(corners[2], corners[3]));
        center = VecAdd(center, VecAdd(VecAdd(corners[4], corners[5]), VecAdd(corners[6], corners[7])));
        center = VecMul(center, VecSet1(1.0f / 8.0f));

        v128f radiusSq = VecZero();
        for (u32 i = 0; i < 8u; i++)
        {
            v128f toCorner = VecSub(corners[i], center);
            radiusSq = VecMax(radiusSq, Vec3DotV(toCorner, toCorner));
        }
        float radius = Ceilf(Maxf32(Sqrtf(VecGetX(radiusSq)), 1.0f));
        // how far toward the sun from the cascade a caster can be
        float casterReach = Maxf32(g_RenderSettings.shadowCameraDistance, 1.0f) + Maxf32(g_RenderSettings.shadowCasterDepthMargin, 1.0f);

        // prevent LookAt NaN failures if the sun points straight down (e.g. at noon)
        v128f upVec = VecSetR(0.0f, 1.0f, 0.0f, 0.0f);
        if (Absf32(sunLightDir.y) > 0.999f) {
            upVec = VecSetR(0.0f, 0.0f, 1.0f, 0.0f);
        }
        // rotation only view anchored at the world origin, so the texel grid does not move with the camera
        mat4x4 view = M44LookAtRHVec(VecZero(), lightViewDir, upVec);
        // fit the bounding sphere, so the texel size does not change when the camera rotates
        float extent = radius * 2.0f + 2.0f;
        float halfExtent = extent * 0.5f;
        float texelSize = extent / (float)Maxu32(gShadowMapSize >> cascade, 1u);
        v128f centerLight = TransformPoint(view, center);
        float centerDepth = -VecGetZ(centerLight);
        centerLight = VecMul(VecFloor(VecAddf(VecDiv(centerLight, VecSet1(texelSize)), 0.5f)), VecSet1(texelSize));

        mat4x4 proj = M44OrthoRH(VecGetX(centerLight) - halfExtent, VecGetX(centerLight) + halfExtent,
                                 VecGetY(centerLight) - halfExtent, VecGetY(centerLight) + halfExtent,
                                 centerDepth - radius - casterReach, centerDepth + radius);
        result.lightViewProj[cascade] = M44Multiply(view, proj);
    }

    return result;
}


void DestroyShadows()
{
    if (g_RenderState.shadowCascadeBuffer)     SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.shadowCascadeBuffer);
    if (g_RenderState.pointShadowMatrixBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.pointShadowMatrixBuffer);
    if (g_RenderState.spotShadowMatrixBuffer)  SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.spotShadowMatrixBuffer);
    if (g_RenderState.distantShadowColor)      SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.distantShadowColor);
    if (g_RenderState.distantShadowDepth)      SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.distantShadowDepth);
    g_RenderState.distantShadowColor = g_RenderState.distantShadowDepth = NULL;
    g_RenderState.shadowCascadeBuffer = NULL;
    g_RenderState.pointShadowMatrixBuffer = NULL;
    g_RenderState.spotShadowMatrixBuffer = NULL;
}
