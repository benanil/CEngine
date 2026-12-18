#include "Include/Profiler.h"
#include "Include/Platform.h"
#include "RenderingInternal.h"
#include "Include/TextureSystem.h"
#include "Include/Terrain.h"
#include "Math/Bitpack.h"

f32 GetSkyHourAngle(void)
{
    if (!g_RenderSettings.enableTimeOfDay) return 0.0f;
    return (g_RenderSettings.timeOfDay - 6.0f) * (15.0f * MATH_DegToRad);
}

float3 GetSkySunDirection(void)
{
    f32 yaw = g_RenderSettings.sunYaw * MATH_DegToRad;
    f32 pitch = g_RenderSettings.sunPitch * MATH_DegToRad;
    // noon direction, the fixed sun when the time of day is off
    float3 noon = { Cos(yaw) * Cos(pitch), Sin(pitch), Sin(yaw) * Cos(pitch) };
    if (!g_RenderSettings.enableTimeOfDay)
        return F3NormSafe(noon);

    // the sun travels the circle spanned by the noon direction and the horizontal east axis
    float3 east = { -Sin(yaw), 0.0f, Cos(yaw) };
    f32 h = GetSkyHourAngle();
    f32 s = Sin(h);
    f32 c = Cos(h);
    float3 direction = {
        noon.x * s + east.x * c,
        noon.y * s + east.y * c,
        noon.z * s + east.z * c
    };
    return F3NormSafe(direction);
}

float3 GetRenderSunDirection(void)
{
    float3 direction = GetSkySunDirection();
    // the moon sits opposite the sun, it takes over lighting and shadows once the sun is down
    if (g_RenderSettings.enableTimeOfDay && direction.y < 0.0f)
        direction = (float3){ -direction.x, -direction.y, -direction.z };
    const f32 minElevation = 0.139f; // sin(8 degrees)
    if (direction.y >= minElevation)
        return direction;

    // keep the azimuth, lift to the minimum elevation
    f32 horizontal = Sqrtf(direction.x * direction.x + direction.z * direction.z);
    f32 hx = horizontal > 1e-4f ? direction.x / horizontal : 1.0f;
    f32 hz = horizontal > 1e-4f ? direction.z / horizontal : 0.0f;
    f32 scale = Sqrtf(1.0f - minElevation * minElevation);
    return (float3){ hx * scale, minElevation, hz * scale };
}

f32  Renderer_GetTimeOfDay(void) { return g_RenderSettings.timeOfDay; }
void Renderer_SetTimeOfDay(f32 hours) { g_RenderSettings.timeOfDay = Clampf32(hours, 0.0f, 24.0f); }
f32  Renderer_GetDayLength(void) { return g_RenderSettings.dayLengthSeconds; }

void UpdateTimeOfDay(f32 deltaTime)
{
    RenderSettings* settings = &g_RenderSettings;
    if (!settings->enableTimeOfDay || settings->dayLengthSeconds <= 0.0f || g_TimePaused) return;
    f32 hours = settings->timeOfDay + Clampf32(deltaTime, 0.0f, 0.1f) * (24.0f / settings->dayLengthSeconds);
    settings->timeOfDay = hours - 24.0f * (f32)((s32)(hours / 24.0f)); // wrap without a stdlib fmod
}

f32 GetDayFactor(void)
{
    return SmoothStep(-0.10f, 0.25f, GetSkySunDirection().y);
}

bool SkyLightingActive(void)
{
#ifdef IS_MOBILE
    return false;
#else
    return g_RenderSettings.enableSkyLighting;
#endif
}

#define NIGHT_AMBIENT_COLOR_R 0.45f // moonlit blue
#define NIGHT_AMBIENT_COLOR_G 0.55f
#define NIGHT_AMBIENT_COLOR_B 0.80f

void GetAmbientFill(f32 out[4], const f32 flatColor[3], f32 boost)
{
    f32 day = GetDayFactor();
    bool sky = SkyLightingActive();
    // the flat ambient as it was before sky lighting: day scale 0.08 at night up to 1 at noon
    f32 flat = sky ? 0.0f : Lerpf32(0.08f, 1.0f, day) * boost;
    f32 night = g_RenderSettings.enableNightAmbient ? Maxf32(g_RenderSettings.nightAmbientIntensity, 0.0f) * (1.0f - day) * boost : 0.0f;
    out[0] = flatColor[0] * flat + NIGHT_AMBIENT_COLOR_R * night;
    out[1] = flatColor[1] * flat + NIGHT_AMBIENT_COLOR_G * night;
    out[2] = flatColor[2] * flat + NIGHT_AMBIENT_COLOR_B * night;
    out[3] = sky ? 1.0f : 0.0f;
}

static const f32 kMeshFlatAmbient[3]    = { 0.10f, 0.10f, 0.10f }; // ApplyPBR's old ambient
static const f32 kTerrainFlatAmbient[3] = { 0.30f, 0.30f, 0.30f }; // its old 2x ambient plus the sky-from-above term
static const f32 kVertexFlatAmbient[3]  = { 0.35f, 0.42f, 0.50f }; // grass' old blue tinted ambient

// share of the direct light that gets through the clouds and fog
static f32 GetWeatherTransmittance(void)
{
    f32 overcast = SmoothStep(0.5f, 1.0f, g_RenderSettings.cloudCoverage);
    return (1.0f - 0.75f * overcast) * (1.0f - 0.5f * Saturatef32(g_RenderSettings.fogginess));
}

#define TERRAIN_SKY_DIFFUSE_BOOST 3.0f // the terrain ambient was ~3x the mesh one before the sky light, keeps its look. grass and particles share it

void GetRenderSunLight(f32 outColor[4])
{
    f32 elevation = GetSkySunDirection().y;
    bool moon = g_RenderSettings.enableTimeOfDay && elevation < 0.0f;
    // fades to zero at the horizon, so the sun / moon direction swap is invisible
    f32 height = g_RenderSettings.enableTimeOfDay ? SmoothStep(0.0f, 0.2f, Absf32(elevation)) : 1.0f;
    f32 strength = height * GetWeatherTransmittance();
    static const f32 bodyColor[2][3] = {
        { 1.0f  , 1.0f  , 1.0f   }, // sun
        { 0.18f, 0.28f, 0.52f }  // moon
    };
    for (u32 i = 0; i < 3u; i++)
        outColor[i] = bodyColor[moon][i] * strength;
    outColor[3] = Lerpf32(0.08f, 1.0f, GetDayFactor());
}

void GetVertexLighting(VertexLighting* out)
{
    *out = (VertexLighting){0};
    float3 sun = GetRenderSunDirection();
    out->sunDirection[0] = sun.x;
    out->sunDirection[1] = sun.y;
    out->sunDirection[2] = sun.z;
    GetRenderSunLight(out->sunColor);
    // grass and particles stand on the terrain, they share its sky light scale
    out->skyLight[0] = g_RenderSettings.skyDiffuseIntensity * TERRAIN_SKY_DIFFUSE_BOOST;
    GetAmbientFill(out->ambientFill, kVertexFlatAmbient, 1.0f);
    if (!g_RenderSettings.enableLocalLights) return;

    const u32 maxLights = IsMobilePlatform() ? VERTEX_LIGHT_COUNT / 4u : VERTEX_LIGHT_COUNT;
    // insertion sort into the closest set, score is the distance from the camera to the light's sphere
    f32 scores[VERTEX_LIGHT_COUNT];
    u32 count = 0u;
    for (u32 i = 0; i < g_RenderState.numLights; i++)
    {
        const f32* positionRadius = (const f32*)&g_RenderLights[i].positionRadius;
        float3 toLight = F3Sub((float3){ positionRadius[0], positionRadius[1], positionRadius[2] }, g_Camera.position);
        f32 radius = positionRadius[3];
        if (F3Dot(toLight, g_Camera.front) < -radius) continue; // fully behind the camera

        f32 score = Sqrtf(F3Dot(toLight, toLight)) - radius;
        if (count == maxLights && score >= scores[count - 1u]) continue;
        u32 slot = count < maxLights ? count++ : count - 1u;
        for (; slot > 0u && scores[slot - 1u] > score; slot--)
        {
            scores[slot] = scores[slot - 1u];
            out->lightIndices[slot] = out->lightIndices[slot - 1u];
        }
        scores[slot] = score;
        out->lightIndices[slot] = i;
    }
    out->lightCount[0] = count;
}

void GetFogParams(f32 colorDensity[4], f32 params[4], f32 weather[4])
{
    const RenderSettings* settings = &g_RenderSettings;
    f32 day = GetDayFactor();
    f32 fogginess = Saturatef32(settings->fogginess);
    f32 coverage = Saturatef32(settings->cloudCoverage);
    f32 light = Lerpf32(0.025f, 1.0f, day) * Lerpf32(1.0f, 0.75f, SmoothStep(0.5f, 1.0f, coverage));
    // overcast and thick fog lose the blue tint
    f32 gray = Maxf32(fogginess, SmoothStep(0.5f, 1.0f, coverage));
    f32 luminance = settings->fogColor[0] * 0.2126f + settings->fogColor[1] * 0.7152f + settings->fogColor[2] * 0.0722f;
    for (u32 i = 0; i < 3u; i++)
        colorDensity[i] = Lerpf32(settings->fogColor[i], luminance, gray * 0.7f) * light;
    // foggy weather thickens the height layer and lifts it up from the valleys
    colorDensity[3] = Lerpf32(settings->fogDensity, Maxf32(settings->fogDensity, 0.6f), fogginess);
    params[0] = settings->fogHeight + 15.0f * fogginess;
    params[1] = Lerpf32(settings->fogFalloff, settings->fogFalloff * 0.8f, fogginess);
    params[2] = settings->fogSunScatter * day * (1.0f - gray);
    params[3] = settings->enableHeightFog ? 1.0f : 0.0f;
    weather[0] = coverage;
    weather[1] = fogginess;
    weather[2] = 0.0f;
    weather[3] = 0.0f;
}

// xy direction, z strength, w time, then the pusher. filled once per frame, the depth and color passes must see the same values
static f32 g_Wind[8] = { 0.958f, 0.287f, 0.0f, 0.0f }; // 4..7: foliage pusher, see Wind.hlsl

void RendererSetFoliagePusher(v128f positionRadius)
{
    positionRadius = VecAdd(positionRadius, VecSetR(0.0f, VecGetW(positionRadius) * 0.5f, 0.0f, 0.0f));
    VecStore(g_Wind + 4, positionRadius);
}

void UpdateWeather(f32 deltaTime)
{
    // every wave frequency is a whole number, so wrapping at a multiple of 2 pi is seamless
    g_Wind[0] = Sin(TimeSinceStartup() * 0.01f);
    g_Wind[1] = Cos(TimeSinceStartup() * 0.01f);
    g_Wind[2] = g_RenderSettings.windStrength;
    g_Wind[3] += Clampf32(deltaTime, 0.0f, 0.1f) * 1.5f;
    if (g_Wind[3] > MATH_PI * 200.0f) g_Wind[3] -= MATH_PI * 200.0f;

    // x cloud coverage, y fogginess
    static const f32 states[][2] = {
        { 0.40f, 0.00f }, // fair
        { 0.65f, 0.00f }, // cloudy
        { 0.20f, 0.00f }, // clear
        { 0.95f, 0.15f }, // overcast
        { 0.60f, 1.00f }, // foggy
        { 0.45f, 0.20f }  // hazy
    };
    static f32 clock = 0.0f; // in states
    RenderSettings* settings = &g_RenderSettings;
    if (!settings->enableWeather || settings->weatherSeconds <= 0.0f || g_TimePaused) return;

    const u32 count = (u32)SDL_arraysize(states);
    clock += Clampf32(deltaTime, 0.0f, 0.1f) / settings->weatherSeconds;
    if (clock >= (f32)count) clock -= (f32)count;
    u32 index = (u32)clock % count;
    u32 next = (index + 1u) % count;
    // hold the state, then blend into the next one
    f32 blend = SmoothStep(0.6f, 1.0f, clock - (f32)(u32)clock);
    settings->cloudCoverage = Lerpf32(states[index][0], states[next][0], blend);
    settings->fogginess = Lerpf32(states[index][1], states[next][1], blend);
}

static void DrawRenderBufferDepth(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, bool isSkinned, Scene* scene,
                                  const SDL_GPUBufferBinding vertex_binding,
                                  const SDL_GPUTextureSamplerBinding albedoSampler,
                                  const DepthPassContext* ctx,
                                  SDL_GPUBuffer* const fragmentBuffers[2])
{
    bool useShadow  = ctx->flags & DepthPassFlag_AnyShadow;
    bool alphaClip  = ctx->flags & DepthPassFlag_AlphaClip;
    const SDL_GPUBufferBinding index_binding = { g_RenderState.indexBuffer, 0 };
    
    const RenderSetBuffers*  buffers   = isSkinned ? &scene->skinnedBuffers : &scene->surfaceBuffers;
    const RenderSet*         renderSet = isSkinned ? &scene->skinnedSet     : &scene->surfaceSet;
    SDL_GPUGraphicsPipeline* pipeline  = isSkinned ? ctx->skinnedPipeline   : ctx->surfacePipeline;
    const DrawBuffers*       draw      = (ctx->flags & DepthPassFlag_Late) ? &buffers->drawLate : &buffers->draw;
    if (renderSet->numGroups <= 1 || !draw->args) return; // no late draws for skinned sets
    if (!isSkinned && scene->leafShading) // point and spot shadows stay still
    {
        if (pipeline == g_RenderState.surface.depthPipeline)       pipeline = g_RenderState.leafDepthPipeline;
        else if (pipeline == g_RenderState.surface.shadowPipeline) pipeline = g_RenderState.leafShadowPipeline;
    }

    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_BindGPUVertexBuffers(pass, 0, &vertex_binding, 1);
    SDL_BindGPUIndexBuffer(pass, &index_binding, SDL_GPU_INDEXELEMENTSIZE_32BIT);

    // skinned meshes bind animated vertices ahead of the shadow matrices, so their shadow
    // matrix buffer lands one slot later than the surface layout
    SDL_GPUBuffer* storageBuffers[6];
    u32 count = 0;
    storageBuffers[count++] = buffers->entity;
    storageBuffers[count++] = buffers->primitiveGroup;
    storageBuffers[count++] = draw->sparseIndices;
    if (isSkinned) storageBuffers[count++] = scene->animSystem.boneBuffer;
    if (useShadow) storageBuffers[count++] = ctx->shadowMatrixBuffer;
    if (isSkinned) storageBuffers[count++] = buffers->primitiveGroupLOD;
    else           storageBuffers[count++] = fragmentBuffers[0]; // materials, for leaf wind
    SDL_BindGPUVertexStorageBuffers(pass, 0, storageBuffers, count);
    SDL_PushGPUVertexUniformData(cmd, 1, g_Wind, sizeof(g_Wind));

    if (alphaClip) {
        SDL_BindGPUFragmentSamplers(pass, 0, &albedoSampler, 1);
        SDL_BindGPUFragmentStorageBuffers(pass, 0, fragmentBuffers, 2);
    }
    if (useShadow) SDL_PushGPUVertexUniformData(cmd, 0, &ctx->cascadeIndex, sizeof(u32));
    else
    {
        // camera position drives the near camera dissolve in SurfaceDepthOnly, must match the forward pass
        struct { mat4x4 viewProj; f32 cameraPosition[4]; } depthParams;
        depthParams.viewProj = ctx->viewProj;
        depthParams.cameraPosition[0] = g_Camera.position.x;
        depthParams.cameraPosition[1] = g_Camera.position.y;
        depthParams.cameraPosition[2] = g_Camera.position.z;
        depthParams.cameraPosition[3] = 0.0f;
        SDL_PushGPUVertexUniformData(cmd, 0, &depthParams, sizeof(depthParams));
    }
    SDL_DrawGPUIndexedPrimitivesIndirect(pass, draw->args, 0, renderSet->numGroups * MESH_LOD_COUNT);
}

void RenderDepth(SDL_GPUCommandBuffer* cmd, const DepthPassContext* ctx)
{
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, ctx->colorTarget, ctx->colorTarget ? 1 : 0, ctx->depthTarget);
    if (ctx->viewport) SDL_SetGPUViewport(pass, ctx->viewport);
    if (ctx->scissor) SDL_SetGPUScissor(pass, ctx->scissor);

    Scene* scene = GetActiveScene();
    SDL_GPUTextureSamplerBinding albedoSampler = { .texture = scene->textureSystem.classes[TextureClass_Albedo].pages.handle, .sampler = g_RenderState.sampler };
    SDL_GPUBuffer* fragmentBuffers[2] = {
        scene->textureSystem.materialBuffer,
        scene->textureSystem.descriptorBuffer
    };

    const SDL_GPUBufferBinding skinnedVertex = { g_RenderState.skinned.vertexBuffer, 0 };
    DrawRenderBufferDepth(cmd, pass, true, scene, skinnedVertex, albedoSampler, ctx, fragmentBuffers);

    const SDL_GPUBufferBinding surfaceVertex = { g_RenderState.surface.vertexBuffer, 0 };
    DrawRenderBufferDepth(cmd, pass, false, scene, surfaceVertex, albedoSampler, ctx, fragmentBuffers);

    // foliage: separate scene (own texture system/material buffers), same shared
    // vertex/index geometry heap, drawn as an extra pass in the same render pass
    Scene* foliageScene = Foliage_GetScene();
    if (foliageScene && foliageScene->surfaceSet.numGroups > 1)
    {
        SDL_GPUTextureSamplerBinding foliageAlbedoSampler = {
            .texture = foliageScene->textureSystem.classes[TextureClass_Albedo].pages.handle,
            .sampler = g_RenderState.sampler
        };
        SDL_GPUBuffer* foliageFragmentBuffers[2] = {
            foliageScene->textureSystem.materialBuffer,
            foliageScene->textureSystem.descriptorBuffer
        };
        DrawRenderBufferDepth(cmd, pass, false, foliageScene, surfaceVertex, foliageAlbedoSampler, ctx, foliageFragmentBuffers);
    }

    // terrain casts sun shadows only, local light shadow passes skip it. the late pass only redraws meshes
    if (ctx->flags & DepthPassFlag_Late)
    {
    }
    else if (ctx->flags & DepthPassFlag_ShadowCascades)
    {
        // this cascade's culled list, see RendererCullTerrainShadowDraws
        u32 offset = ctx->cascadeIndex * g_NumTerrainShadowDraws * sizeof(SDL_GPUIndexedIndirectDrawCommand);
        RenderTerrainTrianglesDepth(cmd, pass, g_Pipelines[Pipeline_TerrainTriangleShadow], ctx->viewProj,
                                    g_RenderState.terrainShadowArgsBuffer, offset, g_NumTerrainShadowDraws);
    }
    else if ((ctx->flags & DepthPassFlag_AnyShadow) == 0)
    {
        RenderTerrainTrianglesDepth(cmd, pass, g_Pipelines[Pipeline_TerrainTriangleDepth], ctx->viewProj,
                                    g_RenderState.terrainDrawArgsBuffer, 0, g_NumTerrainChunkDraws);
    }

    SDL_EndGPURenderPass(pass);
}

#define FORWARD_FRAGMENT_SAMPLERS 14u // SurfaceForward/SkinnedForward.hlsl t0..t13 in space2: ..., tex_ssr, sky environment, sky irradiance, probe environment, probe irradiance, distant shadow

static ReflectionProbeUniform gForwardProbes; // filled by RenderSceneForward, pushed with every forward draw (b1, space3)

// the main camera's screen space textures, or their neutral stand ins while a reflection probe face renders
static SDL_GPUTexture* ForwardAOTexture(void)      { return g_ReflectionProbeCapture ? g_RenderState.neutralWhite : g_WindowState.tex_hbao_blur; }
static SDL_GPUTexture* ForwardContactTexture(void) { return g_ReflectionProbeCapture ? g_RenderState.neutralWhite : g_WindowState.tex_contact_shadow; }
static SDL_GPUTexture* ForwardSSRTexture(void)     { return (g_WindowState.ssr_active && !g_ReflectionProbeCapture) ? g_WindowState.tex_ssr : g_WindowState.tex_ssr_off; }

// Forward+ opaque draw: same geometry/instancing, binds the forward
// pipeline (single HDR target, depth test only) and the extra fragment resources the
// forward shader needs (shadow atlases, AO, light buffer + tile grid/index).
static void DrawRenderBufferForward(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, bool isSkinned, Scene* scene,
                                    const RenderSet* renderSet, 
                                    const RenderSetBuffers* buffers, 
                                    const DrawBuffers* drawBuffers,
                                    SDL_GPUGraphicsPipeline* pipeline,
                                    const SDL_GPUBufferBinding vertex_binding,
                                    const SDL_GPUTextureSamplerBinding fragmentSamplers[FORWARD_FRAGMENT_SAMPLERS],
                                    SDL_GPUBuffer* const fragmentBuffers[8],
                                    const void* vertexParams, u32 vertexParamsSize,
                                    const void* fragmentParams, u32 fragmentParamsSize)
{
    const SDL_GPUBufferBinding index_binding = { g_RenderState.indexBuffer, 0 };

    if (renderSet->numGroups <= 1 || !pipeline) return;
    if (scene->leafShading && pipeline == g_RenderState.surface.forwardPipeline) pipeline = g_RenderState.leafForwardPipeline;
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_BindGPUVertexBuffers(pass, 0, &vertex_binding, 1);
    SDL_BindGPUIndexBuffer(pass, &index_binding, SDL_GPU_INDEXELEMENTSIZE_32BIT);

    SDL_GPUBuffer* storageBuffers[7];
    u32 count = 0;
    storageBuffers[count++] = buffers->entity;
    storageBuffers[count++] = buffers->primitiveGroup;
    storageBuffers[count++] = drawBuffers->sparseIndices;
    if (isSkinned) storageBuffers[count++] = scene->animSystem.boneBuffer;
    if (isSkinned)
    {
        storageBuffers[count++] = g_RenderState.shadowCascadeBuffer;
        storageBuffers[count++] = buffers->primitiveGroupLOD;
    }
    else storageBuffers[count++] = fragmentBuffers[0]; // materials, for leaf wind
    SDL_BindGPUVertexStorageBuffers(pass, 0, storageBuffers, count);

    SDL_BindGPUFragmentSamplers(pass, 0, fragmentSamplers, FORWARD_FRAGMENT_SAMPLERS);
    SDL_BindGPUFragmentStorageBuffers(pass, 0, fragmentBuffers, 8); // skinned only reads the first 7
    SDL_PushGPUVertexUniformData(cmd, 0, vertexParams, vertexParamsSize);
    SDL_PushGPUVertexUniformData(cmd, 1, g_Wind, sizeof(g_Wind));
    SDL_PushGPUFragmentUniformData(cmd, 0, fragmentParams, fragmentParamsSize);
    SDL_PushGPUFragmentUniformData(cmd, 1, &gForwardProbes, sizeof(gForwardProbes));
    SDL_DrawGPUIndexedPrimitivesIndirect(pass, drawBuffers->args, 0, renderSet->numGroups * MESH_LOD_COUNT);
}

// gpu capture only: times what the pass drew so far and reopens it on the same targets
static void SplitForwardPass(SDL_GPUCommandBuffer** cmd, SDL_GPURenderPass** pass, SDL_GPUColorTargetInfo* color,
                             SDL_GPUDepthStencilTargetInfo* depth, u32 gpuZone)
{
    if (!ProfilerGpuCapturing()) return;
    SDL_EndGPURenderPass(*pass);
    ProfilerGpuSplit(cmd, gpuZone);
    color->load_op = SDL_GPU_LOADOP_LOAD;
    color->cycle = color->cycle_resolve_texture = false;
    depth->load_op = SDL_GPU_LOADOP_LOAD;
    depth->cycle = false;
    *pass = SDL_BeginGPURenderPass(*cmd, color, 1u, depth);
}

void RenderSceneForward(SDL_GPUCommandBuffer** cmdInOut, const ScenePassContext* ctx, u32 width, u32 height, u32 tilesX, u32 tileSize)
{   
    SDL_GPUCommandBuffer* cmd = *cmdInOut;
    Scene* scene = GetActiveScene();
    u32 totalGroups = scene->skinnedSet.numGroups + scene->surfaceSet.numGroups;
    if (totalGroups == 0 && g_NumTerrainChunkDraws == 0)
        return;
    
    struct {
        mat4x4 viewProj;
        float cameraPosition[4];
        float cameraForward[4];
    } vertexParams;
    vertexParams.viewProj = ctx->viewProj;
    vertexParams.cameraPosition[0] = g_Camera.position.x;
    vertexParams.cameraPosition[1] = g_Camera.position.y;
    vertexParams.cameraPosition[2] = g_Camera.position.z;
    vertexParams.cameraPosition[3] = 0.0f;
    vertexParams.cameraForward[0] = g_Camera.front.x;
    vertexParams.cameraForward[1] = g_Camera.front.y;
    vertexParams.cameraForward[2] = g_Camera.front.z;
    vertexParams.cameraForward[3] = 0.0f;

    float3 sunDirection = GetRenderSunDirection();
    struct {
        f32 sunDirection[4];
        f32 cameraPosition[4];
        u32 outputSize[2];
        u32 tilesX;
        u32 tileSize;
        f32 sunColor[4];
        f32 skyLight[4]; // x sky diffuse scale with the ambient boost, y sky specular scale
        f32 ambientFill[4]; // rgb flat fill, w 1 = sky lighting
    } fragmentParams = {0};
    GetRenderSunLight(fragmentParams.sunColor);
    const f32 ambient = fragmentParams.sunColor[3];
    fragmentParams.sunColor[3] = ambient * scene->ambientBoost;
    fragmentParams.skyLight[0] = g_RenderSettings.skyDiffuseIntensity * scene->ambientBoost;
    fragmentParams.skyLight[1] = g_RenderSettings.skySpecularIntensity;
    fragmentParams.skyLight[2] = g_ReflectionProbeCapture ? 1.0f : 0.0f;
    GetAmbientFill(fragmentParams.ambientFill, kMeshFlatAmbient, scene->ambientBoost);
    GetReflectionProbeUniform(&gForwardProbes);
    fragmentParams.sunDirection[0] = sunDirection.x;
    fragmentParams.sunDirection[1] = sunDirection.y;
    fragmentParams.sunDirection[2] = sunDirection.z;
    fragmentParams.cameraPosition[0] = g_Camera.position.x;
    fragmentParams.cameraPosition[1] = g_Camera.position.y;
    fragmentParams.cameraPosition[2] = g_Camera.position.z;
    fragmentParams.outputSize[0] = width;
    fragmentParams.outputSize[1] = height;
    fragmentParams.tilesX = tilesX;
    fragmentParams.tileSize = tileSize;

    SDL_GPUTextureSamplerBinding fragmentSamplers[FORWARD_FRAGMENT_SAMPLERS] = {
        { .texture = scene->textureSystem.classes[TextureClass_Albedo].pages.handle, .sampler = g_RenderState.sampler },
        { .texture = scene->textureSystem.classes[TextureClass_Normal].pages.handle, .sampler = g_RenderState.sampler },
        { .texture = scene->textureSystem.classes[TextureClass_MetallicRoughness].pages.handle, .sampler = g_RenderState.sampler },
        { .texture = g_WindowState.tex_shadow_color, .sampler = g_RenderState.shadowSampler },
        { .texture = g_WindowState.tex_point_shadow_color, .sampler = g_RenderState.shadowSampler },
        { .texture = g_WindowState.tex_spot_shadow_color, .sampler = g_RenderState.shadowSampler },
        { .texture = ForwardAOTexture(), .sampler = g_RenderState.sampler },
        { .texture = ForwardContactTexture(), .sampler = g_RenderState.sampler },
        { .texture = ForwardSSRTexture(), .sampler = g_RenderState.linearMipClampSampler },
        { .texture = g_RenderState.skyEnvironment,   .sampler = g_RenderState.skyEnvSampler },
        { .texture = g_RenderState.skyIrradiance,    .sampler = g_RenderState.skyEnvSampler },
        { .texture = g_RenderState.probeEnvironment, .sampler = g_RenderState.skyEnvSampler },
        { .texture = g_RenderState.probeIrradiance,  .sampler = g_RenderState.skyEnvSampler },
        { .texture = g_RenderState.distantShadowColor, .sampler = g_RenderState.shadowSampler }
    };
    SDL_GPUBuffer* fragmentBuffers[8] = {
        scene->textureSystem.materialBuffer,
        scene->textureSystem.descriptorBuffer,
        g_RenderState.lightBuffer,
        g_RenderState.lightGridBuffer,
        g_RenderState.lightIndexBuffer,
        g_RenderState.pointShadowMatrixBuffer,
        g_RenderState.spotShadowMatrixBuffer,
        g_RenderState.shadowCascadeBuffer
    };

    SDL_GPUColorTargetInfo        color = ctx->colorTargets[0]; // the forward pass has a single color target
    SDL_GPUDepthStencilTargetInfo depth = *ctx->depthTarget;
    if (ProfilerGpuCapturing()) // keep the contents between the pieces, resolve only in the last one
    {
        color.store_op = SDL_GPU_STOREOP_STORE;
        // SDL's vulkan framebuffer cache keys on the resolve view but not the store op: leaving it set
        // reuses the resolving framebuffer for a pass without resolve, which crashes the gpu
        color.resolve_texture = NULL;
        depth.store_op = SDL_GPU_STOREOP_STORE;
    }
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &color, 1u, &depth);

    SDL_PushGPUDebugGroup(cmd, "terrain");
    RenderTerrain(cmd, pass, ctx->viewProj, width, height, tilesX, tileSize);
    SDL_PopGPUDebugGroup(cmd);
    SplitForwardPass(&cmd, &pass, &color, &depth, GpuZone_Terrain);
    SDL_PushGPUDebugGroup(cmd, "grass");
    if (!g_ReflectionProbeCapture) tRenderGrass(cmd, pass); // its instances are culled for the main camera
    SDL_PopGPUDebugGroup(cmd);
    SplitForwardPass(&cmd, &pass, &color, &depth, GpuZone_Grass);

    SDL_PushGPUDebugGroup(cmd, "skinned");
    const SDL_GPUBufferBinding skinnedVertex = { g_RenderState.skinned.vertexBuffer, 0 };
    DrawRenderBufferForward(cmd, pass, true, scene, &scene->skinnedSet, &scene->skinnedBuffers, &scene->skinnedBuffers.draw,
                            g_RenderState.skinned.forwardPipeline, skinnedVertex, fragmentSamplers, fragmentBuffers,
                            &vertexParams, sizeof(vertexParams), &fragmentParams, sizeof(fragmentParams));

    SDL_PopGPUDebugGroup(cmd);
    SplitForwardPass(&cmd, &pass, &color, &depth, GpuZone_Skinned);

    SDL_PushGPUDebugGroup(cmd, "meshes");
    const SDL_GPUBufferBinding surfaceVertex = { g_RenderState.surface.vertexBuffer, 0 };
    DrawRenderBufferForward(cmd, pass, false, scene, &scene->surfaceSet, &scene->surfaceBuffers, &scene->surfaceBuffers.draw,
                            g_RenderState.surface.forwardPipeline, surfaceVertex, fragmentSamplers, fragmentBuffers,
                            &vertexParams, sizeof(vertexParams), &fragmentParams, sizeof(fragmentParams));
    if (g_LateDrawsActive)
        DrawRenderBufferForward(cmd, pass, false, scene, &scene->surfaceSet, &scene->surfaceBuffers, &scene->surfaceBuffers.drawLate,
                                g_RenderState.surface.forwardPipeline, surfaceVertex, fragmentSamplers, fragmentBuffers,
                                &vertexParams, sizeof(vertexParams), &fragmentParams, sizeof(fragmentParams));

    SDL_PopGPUDebugGroup(cmd);
    SplitForwardPass(&cmd, &pass, &color, &depth, GpuZone_Meshes);

    SDL_PushGPUDebugGroup(cmd, "foliage");
    // foliage: separate scene (own texture system/material buffers, shares everything
    // else - shadows/AO/lights are global), same shared geometry heap
    Scene* foliageScene = Foliage_GetScene();
    if (foliageScene && foliageScene->surfaceSet.numGroups > 1)
    {
        SDL_GPUTextureSamplerBinding foliageFragmentSamplers[FORWARD_FRAGMENT_SAMPLERS];
        MemCopy(foliageFragmentSamplers, fragmentSamplers, sizeof(fragmentSamplers));
        foliageFragmentSamplers[0].texture = foliageScene->textureSystem.classes[TextureClass_Albedo].pages.handle;
        foliageFragmentSamplers[1].texture = foliageScene->textureSystem.classes[TextureClass_Normal].pages.handle;
        foliageFragmentSamplers[2].texture = foliageScene->textureSystem.classes[TextureClass_MetallicRoughness].pages.handle;

        SDL_GPUBuffer* foliageFragmentBuffers[8];
        MemCopy(foliageFragmentBuffers, fragmentBuffers, sizeof(fragmentBuffers));
        foliageFragmentBuffers[0] = foliageScene->textureSystem.materialBuffer;
        foliageFragmentBuffers[1] = foliageScene->textureSystem.descriptorBuffer;
        fragmentParams.sunColor[3] = ambient * foliageScene->ambientBoost;
        fragmentParams.skyLight[0] = g_RenderSettings.skyDiffuseIntensity * foliageScene->ambientBoost;
        GetAmbientFill(fragmentParams.ambientFill, kMeshFlatAmbient, foliageScene->ambientBoost);

        SDL_GPUGraphicsPipeline* foliagePipeline = g_RenderState.surface.forwardPipeline;
        if (g_RenderState.foliageDepthPipeline) // msaa, see InitForwardPipelines
        {
            SDL_PushGPUDebugGroup(cmd, "foliage_depth");
            DrawRenderBufferDepth(cmd, pass, false, foliageScene, surfaceVertex, foliageFragmentSamplers[0],
                                  &(DepthPassContext){
                                      .surfacePipeline = g_RenderState.foliageDepthPipeline,
                                      .viewProj        = ctx->viewProj,
                                      .flags           = DepthPassFlag_AlphaClip
                                  }, foliageFragmentBuffers);
            if (g_LateDrawsActive)
                DrawRenderBufferDepth(cmd, pass, false, foliageScene, surfaceVertex, foliageFragmentSamplers[0],
                                      &(DepthPassContext){
                                          .surfacePipeline = g_RenderState.foliageDepthPipeline,
                                          .viewProj        = ctx->viewProj,
                                          .flags           = DepthPassFlag_AlphaClip | DepthPassFlag_Late
                                      }, foliageFragmentBuffers);
            SDL_PopGPUDebugGroup(cmd);
            foliagePipeline = g_RenderState.foliageForwardPipeline;
        }

        DrawRenderBufferForward(cmd, pass, false, foliageScene, &foliageScene->surfaceSet, &foliageScene->surfaceBuffers, &foliageScene->surfaceBuffers.draw,
                                foliagePipeline, surfaceVertex, foliageFragmentSamplers, foliageFragmentBuffers,
                                &vertexParams, sizeof(vertexParams), &fragmentParams, sizeof(fragmentParams));
        if (g_LateDrawsActive)
            DrawRenderBufferForward(cmd, pass, false, foliageScene, &foliageScene->surfaceSet, &foliageScene->surfaceBuffers, &foliageScene->surfaceBuffers.drawLate,
                                    foliagePipeline, surfaceVertex, foliageFragmentSamplers, foliageFragmentBuffers,
                                    &vertexParams, sizeof(vertexParams), &fragmentParams, sizeof(fragmentParams));
    }

    SDL_PopGPUDebugGroup(cmd);
    SplitForwardPass(&cmd, &pass, &color, &depth, GpuZone_Foliage);

    fragmentParams.sunColor[3] = ambient * scene->ambientBoost;
    fragmentParams.skyLight[0] = g_RenderSettings.skyDiffuseIntensity * scene->ambientBoost;
    GetAmbientFill(fragmentParams.ambientFill, kMeshFlatAmbient, scene->ambientBoost);
    SDL_PushGPUDebugGroup(cmd, "transparent");
    DrawRenderBufferForward(cmd, pass, false, scene, &scene->surfaceSet, &scene->surfaceBuffers, &scene->transparentDrawBuffers,
                            g_RenderState.transparentForwardPipeline, surfaceVertex, fragmentSamplers, fragmentBuffers,
                            &vertexParams, sizeof(vertexParams), &fragmentParams, sizeof(fragmentParams));

    SDL_PopGPUDebugGroup(cmd);

    if (ProfilerGpuCapturing())
    {
        color.store_op = ctx->colorTargets[0].store_op; // the last piece resolves like the normal pass
        color.resolve_texture = ctx->colorTargets[0].resolve_texture;
        depth.store_op = ctx->depthTarget->store_op;
    }
    SplitForwardPass(&cmd, &pass, &color, &depth, GpuZone_Transparent);

    SDL_PushGPUDebugGroup(cmd, "particles");
    if (!g_ReflectionProbeCapture) Particles_Render(cmd, pass); // camera facing, and they change every frame
    SDL_PopGPUDebugGroup(cmd);
    SDL_EndGPURenderPass(pass);
    *cmdInOut = cmd;
}

void RenderLines(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, SDL_GPUDepthStencilTargetInfo* depthTarget, mat4x4 viewProj)
{
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, colorTarget, 1, depthTarget);
    SDL_GPUBufferBinding vertex_binding = { g_RenderState.lineBuffer, 0 };
    SDL_BindGPUGraphicsPipeline(pass, g_RenderState.linePipeline);
    SDL_BindGPUVertexBuffers(pass, 0, &vertex_binding, 1);
    SDL_PushGPUVertexUniformData(cmd, 0, &viewProj, sizeof(viewProj));
    SDL_DrawGPUPrimitivesIndirect(pass, g_RenderState.lineDrawArgsBuffer, sizeof(int) * 4, 1);
    SDL_EndGPURenderPass(pass);
}

// editor gizmo overlay, draws the lines the editor submitted this frame on top of
// everything (no depth target)
void RenderGizmo(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, mat4x4 viewProj)
{
    if (g_NumGizmoVertices == 0 || !g_Pipelines[Pipeline_GizmoLine]) return;

    UpdateGPUBufferCycle(g_RenderState.gizmoLineBuffer, g_GizmoVertices, g_NumGizmoVertices * sizeof(LineVertex), 0, true);

    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, colorTarget, 1, NULL);
    SDL_GPUBufferBinding vertex_binding = { g_RenderState.gizmoLineBuffer, 0 };
    SDL_BindGPUGraphicsPipeline(pass, g_Pipelines[Pipeline_GizmoLine]);
    SDL_BindGPUVertexBuffers(pass, 0, &vertex_binding, 1);
    SDL_PushGPUVertexUniformData(cmd, 0, &viewProj, sizeof(viewProj));
    SDL_DrawGPUPrimitives(pass, g_NumGizmoVertices, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

// every visible chunk in one indirect multidraw straight from the geometry heap's GPU
// mirror; the caller has already bound the terrain pipeline and pushed its uniforms
static void RenderTerrainChunkRanges(SDL_GPURenderPass* pass, SDL_GPUBuffer* drawArgs, u32 drawArgsOffset, u32 drawCount)
{
    if (drawCount == 0 || !g_RenderState.terrainVertexBuffer ||
        !g_RenderState.terrainIndexBuffer || !drawArgs ||
        !g_RenderState.terrainChunkLocationBuffer) return;

    SDL_GPUBufferBinding heapBinding = { g_RenderState.terrainVertexBuffer, 0 };
    SDL_BindGPUVertexBuffers(pass, 0, &heapBinding, 1);
    SDL_GPUBuffer* storageBuffers[2] = { g_RenderState.terrainChunkLocationBuffer, g_RenderState.shadowCascadeBuffer };
    SDL_BindGPUVertexStorageBuffers(pass, 0, storageBuffers, 2u);
    SDL_GPUBufferBinding indexBinding = { g_RenderState.terrainIndexBuffer, 0 };
    SDL_BindGPUIndexBuffer(pass, &indexBinding, SDL_GPU_INDEXELEMENTSIZE_16BIT);
    SDL_DrawGPUIndexedPrimitivesIndirect(pass, drawArgs, drawArgsOffset, drawCount);
}

void RenderTerrain(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, mat4x4 viewProj,
                   u32 width, u32 height, u32 tilesX, u32 tileSize)
{
    if (g_NumTerrainChunkDraws == 0 || !g_Pipelines[Pipeline_TerrainTriangle]) return;
    SDL_GPUTexture* albedo = NULL;
    SDL_GPUTexture* normal = NULL;
    SDL_GPUTexture* arm = NULL;
    if (!tGetMaterialTextures(&albedo, &normal, &arm)) return;

    bool wireframe = g_RenderSettings.terrainWireframe && g_Pipelines[Pipeline_TerrainTriangleWire];
    SDL_BindGPUGraphicsPipeline(pass, wireframe ? g_Pipelines[Pipeline_TerrainTriangleWire] : g_Pipelines[Pipeline_TerrainTriangle]);
    SDL_GPUTextureSamplerBinding samplers[11] = {
        { .texture = albedo, .sampler = g_RenderState.sampler },
        { .texture = normal, .sampler = g_RenderState.sampler },
        { .texture = arm,    .sampler = g_RenderState.sampler },
        { .texture = g_WindowState.tex_shadow_color, .sampler = g_RenderState.shadowSampler },
        { .texture = g_WindowState.tex_point_shadow_color, .sampler = g_RenderState.shadowSampler },
        { .texture = g_WindowState.tex_spot_shadow_color, .sampler = g_RenderState.shadowSampler },
        { .texture = ForwardAOTexture(), .sampler = g_RenderState.sampler },
        { .texture = ForwardContactTexture(), .sampler = g_RenderState.sampler },
        { .texture = g_RenderState.skyEnvironment, .sampler = g_RenderState.skyEnvSampler },
        { .texture = g_RenderState.skyIrradiance,  .sampler = g_RenderState.skyEnvSampler },
        { .texture = g_RenderState.distantShadowColor, .sampler = g_RenderState.shadowSampler }
    };
    SDL_BindGPUFragmentSamplers(pass, 0, samplers, SDL_arraysize(samplers));

    SDL_GPUBuffer* fragmentStorage[5] = {
        g_RenderState.lightBuffer,
        g_RenderState.lightGridBuffer,
        g_RenderState.lightIndexBuffer,
        g_RenderState.pointShadowMatrixBuffer,
        g_RenderState.spotShadowMatrixBuffer
    };
    SDL_BindGPUFragmentStorageBuffers(pass, 0, fragmentStorage, SDL_arraysize(fragmentStorage));

    struct {
        mat4x4 viewProj;
        f32 cameraPosition[4];
        f32 cameraForward[4];
    } vertexParams = {0};
    vertexParams.viewProj = viewProj;
    vertexParams.cameraPosition[0] = g_Camera.position.x;
    vertexParams.cameraPosition[1] = g_Camera.position.y;
    vertexParams.cameraPosition[2] = g_Camera.position.z;
    vertexParams.cameraForward[0] = g_Camera.front.x;
    vertexParams.cameraForward[1] = g_Camera.front.y;
    vertexParams.cameraForward[2] = g_Camera.front.z;
    SDL_PushGPUVertexUniformData(cmd, 0, &vertexParams, sizeof(vertexParams));

    float3 sunDirection = GetRenderSunDirection();
    struct {
        f32 brushPosRadius[4];
        f32 sunDirection[4];
        f32 cameraPosition[4];
        u32 outputSize[2];
        u32 tilesX;
        u32 tileSize;
        f32 sunColor[4];
        f32 skyLight[4]; // x sky diffuse scale, y sky specular scale
        f32 ambientFill[4]; // rgb flat fill, w 1 = sky lighting
    } fragmentParams = {0};
    GetRenderSunLight(fragmentParams.sunColor);
    fragmentParams.skyLight[0] = g_RenderSettings.skyDiffuseIntensity * TERRAIN_SKY_DIFFUSE_BOOST;
    fragmentParams.skyLight[1] = g_RenderSettings.skySpecularIntensity;
    fragmentParams.skyLight[2] = g_ReflectionProbeCapture ? 1.0f : 0.0f;
    GetAmbientFill(fragmentParams.ambientFill, kTerrainFlatAmbient, 1.0f);
    fragmentParams.brushPosRadius[0] = g_TerrainBrushPosRadius[0];
    fragmentParams.brushPosRadius[1] = g_TerrainBrushPosRadius[1];
    fragmentParams.brushPosRadius[2] = g_TerrainBrushPosRadius[2];
    fragmentParams.brushPosRadius[3] = g_TerrainBrushPosRadius[3];
    fragmentParams.sunDirection[0] = sunDirection.x;
    fragmentParams.sunDirection[1] = sunDirection.y;
    fragmentParams.sunDirection[2] = sunDirection.z;
    fragmentParams.cameraPosition[0] = g_Camera.position.x;
    fragmentParams.cameraPosition[1] = g_Camera.position.y;
    fragmentParams.cameraPosition[2] = g_Camera.position.z;
    fragmentParams.outputSize[0] = width;
    fragmentParams.outputSize[1] = height;
    fragmentParams.tilesX = tilesX;
    fragmentParams.tileSize = tileSize;
    SDL_PushGPUFragmentUniformData(cmd, 0, &fragmentParams, sizeof(fragmentParams));
    RenderTerrainChunkRanges(pass, g_RenderState.terrainDrawArgsBuffer, 0, g_NumTerrainChunkDraws);
}

void RenderTerrainTrianglesDepth(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, SDL_GPUGraphicsPipeline* pipeline,
                                 mat4x4 viewProj, SDL_GPUBuffer* drawArgs, u32 drawArgsOffset, u32 drawCount)
{
    if (drawCount == 0 || !pipeline) return;

    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_PushGPUVertexUniformData(cmd, 0, &viewProj, sizeof(viewProj));
    RenderTerrainChunkRanges(pass, drawArgs, drawArgsOffset, drawCount);
}

// re-draws every selected primitive as a grown inverted hull on top of the lit scene
void RenderOutline(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, SDL_GPUDepthStencilTargetInfo* depthTarget, mat4x4 viewProj)
{
    if (g_NumOutlineTargets == 0 || !g_Pipelines[Pipeline_Outline]) return;
    Scene* scene = GetActiveScene();
    if (!scene) return;

    SDL_GPURenderPass* pass = NULL;
    for (u32 t = 0; t < g_NumOutlineTargets; t++)
    {
        const OutlineTarget* target = &g_OutlineTargets[t];
        if (target->skinned) continue; // skinned hull needs the animated vertices, not supported yet

        const RenderSet* set = &scene->surfaceSet;
        if (target->groupIdx >= set->numGroups) continue;
        const PrimitiveGroup* group = &set->primitiveGroups[target->groupIdx];
        if (group->lodNumIndices[0] == 0) continue;

        const Entity* entity = Scene_GetEntity(scene, target->entityID);
        if (entity == NULL) continue; // deleted since the selection was captured
        v128f rotation = VecNorm(UnpackQuaternionS16Norm1(entity->rotation));
        v128f scale = EntityGetScaleV(entity);

        struct { mat4x4 viewProj; float position[4]; float rotationQ[4]; float scaleBias[4]; float aabbMin[4]; float aabbMax[4]; } params;
        params.viewProj = viewProj;
        VecStore(params.position, entity->position);
        VecStore(params.rotationQ, rotation);
        params.scaleBias[0] = VecGetX(scale);
        params.scaleBias[1] = VecGetY(scale);
        params.scaleBias[2] = VecGetZ(scale);
        // constant world thickness like the old engine's 0.04 normal bias
        params.scaleBias[3] = 0.04f / Maxf32(VecGetX(scale), 1.0e-4f);
        // primitive AABB to de-quantize the unorm16 vertex position in the shader
        VecStore(params.aabbMin, group->aabbMin);
        VecStore(params.aabbMax, group->aabbMax);

        if (!pass)
        {
            pass = SDL_BeginGPURenderPass(cmd, colorTarget, 1, depthTarget);
            SDL_GPUBufferBinding vertex_binding = { g_RenderState.surface.vertexBuffer, 0 };
            SDL_GPUBufferBinding index_binding = { g_RenderState.indexBuffer, 0 };
            SDL_BindGPUGraphicsPipeline(pass, g_Pipelines[Pipeline_Outline]);
            SDL_BindGPUVertexBuffers(pass, 0, &vertex_binding, 1);
            SDL_BindGPUIndexBuffer(pass, &index_binding, SDL_GPU_INDEXELEMENTSIZE_32BIT);
        }
        SDL_PushGPUVertexUniformData(cmd, 0, &params, sizeof(params));
        SDL_DrawGPUIndexedPrimitives(pass, group->lodNumIndices[0], 1, group->lodIndexOffset[0], 0, 0);
    }
    if (pass) SDL_EndGPURenderPass(pass);
}
