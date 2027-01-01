#ifndef CP_RENDERING
#define CP_RENDERING

#include "Graphics.h"

#define MAX_OUTLINE_TARGETS 2048u
#if defined(IS_MOBILE) || defined(IS_WEB)
#define MAX_TERRAIN_CHUNK_DRAWS 8192u
#define MAX_GIZMO_VERTICES (8192u * 2)
#else
#define MAX_GIZMO_VERTICES (8192u * 16)
#define MAX_TERRAIN_CHUNK_DRAWS 65536u
#endif

// VSync_On is 0, so settings that are not filled in yet stay synced
enum { VSync_On, VSync_Half, VSync_Off, VSync_Count };

enum { AOMethod_HBAO, AOMethod_GTAO, AOMethod_Count };
// GTAO slice and step counts: 2x2, 3x3, 9x3
enum { GTAOQuality_Medium, GTAOQuality_High, GTAOQuality_Ultra, GTAOQuality_Count };
#define GTAO_MAX_DENOISE_PASSES 5

typedef struct RenderSettings_
{
    bool enableOcclusion;
    bool enableAO;
    bool enableContactShadows;
    bool enableSSR;          // half res screen space reflections on smooth surfaces, from last frame's HDR scene
    bool enableMLAA;
    bool enableBloom;
    bool enableAutoExposure; // adapts exposure to the scene luminance, the manual exposure slider becomes a multiplier
    bool enableDOF;          // half res depth of field, prefiltered in the bloom/exposure SPD pass
    bool dofAutoFocus;       // focus on the nearest surface around the screen center, else dofFocusDistance
    bool showMLAAEdges;
    bool enableLocalLights;
    bool enableLightFrustumCulling;
    bool enableLightOcclusionCulling;
    bool showLightRects;
    bool enableHeightFog;
    bool enableVolumetricFog; // froxel fog with shadowed sun and local light scattering, replaces the analytic height fog on geometry
    bool enableSoftParticles; // particles fade out near opaque geometry, needs the depth texture. off on low and mobile
    bool enableChromaticAberration; // lens color fringes toward the screen edges, done in the tonemap pass
    u32 msaaSamples;        // requested scene MSAA samples: 1, 2, 4, or 8. UI/post stay single-sample
    u32 shadowMapSize;      // sun cascade and distant shadow map size: SHADOW_MAP_SIZE, or SHADOW_MAP_SIZE_ULTRA on the Ultra preset. recreated on change
    u32 vsyncMode;          // VSync_On, VSync_Half or VSync_Off
    f32 hbaoRadius;
    f32 hbaoBias;
    f32 hbaoIntensity;
    f32 hbaoPower;
    u32 aoMethod;            // AOMethod_
    u32 gtaoQuality;         // GTAOQuality_
    f32 gtaoRadius;          // world space sample radius
    f32 gtaoFalloff;         // fraction of the radius over which the sample weight tapers
    f32 gtaoPower;           // contrast of the final term
    f32 gtaoDenoiseBlurBeta;
    f32 gtaoDenoisePasses;   // 1..GTAO_MAX_DENOISE_PASSES
    f32 SSSBilinearThreshold;
    f32 SSSThickness;
    f32 SSSIntensity;
    f32 SSSContrast;
    f32 ssrMaxDistance;   // world meters a reflection ray travels
    f32 ssrThickness;     // how far behind a surface a hit may land, as a fraction of its view depth
    f32 ssrIntensity;
    f32 skyDiffuseIntensity;  // sky irradiance scale for the diffuse ambient, the engine's sun is far brighter than its sky
    f32 skySpecularIntensity; // sky environment scale for the specular ambient, 1 matches the visible sky and SSR
    bool enableTerrainProbes; // terrain scenes: a grid of reflection probes on the ground follows the camera
    bool enableSkyLighting;   // sky image based lighting and reflection probes, else the old flat ambient. compiled out on mobile
    bool enableNightAmbient;  // a flat moonlit fill added to the ambient at night, shadowed areas keep some light
    f32 nightAmbientIntensity;
    f32 terrainProbeSpacing;  // meters between the grid probes
    f32 mlaaThreshold;
    f32 bloomThreshold;
    f32 bloomKnee;
    f32 bloomClamp;
    f32 bloomIntensity;
    f32 dofFocusDistance;  // meters, manual focus (dofAutoFocus off)
    f32 dofFocalLength;    // lens focal length in mm on a 36x24 sensor, longer = shallower depth of field
    f32 dofFStop;          // aperture f-number, lower = more blur
    f32 dofMaxRadius;      // CoC clamp in half res pixels, <= DOF_MAX_RADIUS
    f32 dofFocusSpeed;     // autofocus adaptation rate, 1/seconds
    u32 dofQuality;        // 0: 2 rings (25 taps), 1: 3 rings (49 taps)
    f32 exposure;
    f32 autoExposureKey;   // average scene luminance mapped to exposure 1 (0.18 = middle gray)
    f32 autoExposureSpeed; // adaptation rate, 1/seconds
    f32 autoExposureMin;
    f32 autoExposureMax;
    f32 gamma;
    f32 chromaticAberration; // max red/blue shift in pixels at the screen corner
    f32 godRayIntensity;
    f32 godRaySamples;    // ray march steps, 0 disables
    f32 fogColor[3];      // fog tint (linear rgb)
    f32 fogDensity;       // overall opacity scale
    f32 fogHeight;        // world-Y base height of the fog layer
    f32 fogFalloff;       // height falloff rate, larger = thins faster with altitude
    f32 fogSunScatter;    // 0..1 sun-direction tint strength
    f32 volumetricAnisotropy; // Henyey-Greenstein g, 0 isotropic, toward 1 forward scattering
    f32 volumetricSunScale;   // sun in-scattering multiplier
    f32 volumetricLightScale; // local light in-scattering multiplier
    f32 volumetricNoiseAmount; // 0 uniform fog, 1 fully broken up wisps
    f32 volumetricNoiseSize;   // meters per noise cell
    f32 volumetricNoiseSpeed;  // drift speed, meters per second
    f32 hbaoDirections;   // horizon sample directions
    f32 lodDistanceModifier;
    f32 renderScale;      // scene resolution multiplier, ui stays native. < 1 cuts gpu memory and shading cost
    bool enableTimeOfDay;   // sun follows timeOfDay instead of the fixed pitch. pitch becomes the noon elevation
    f32 timeOfDay;          // hours 0..24, 6 = sunrise, 12 = noon, 18 = sunset
    f32 dayLengthSeconds;   // real seconds per 24h, 0 freezes the clock
    bool stopClock;         // developer panel: the hour stays, whatever the day length says
    f32 sunYaw;
    f32 sunPitch;
    bool enableWeather;     // cloudCoverage and fogginess follow the weather cycle
    u32  weatherLock;       // 0: the cycle runs, else the state it is held at + 1 (WeatherManager.c)
    f32 weatherSeconds;     // real seconds per weather state
    f32 cloudCoverage;      // 0 clear sky, 1 overcast
    f32 fogginess;          // 0 height fog only, 1 thick distance fog
    f32 shadowMaxDistance;
    bool enableLongShadows; // casters behind the view keep the long shadows of a low sun, costs FPS
    bool enableDistantShadows; // one low resolution sun shadow map past the cascades, redrawn when the camera or sun moved far
    f32 distantShadowDistance; // meters around the camera it covers
    f32 shadowCameraDistance;
    f32 shadowCasterDepthMargin;
    f32 shadowCascadeOverlap;
    f32 shadowSplitNearDistance;
    f32 shadowPSSMLambda;
    f32 maxVisiblePointShadows;
    f32 maxVisibleSpotShadows;
    f32 grassDensity;       // 0..1 share of the placed blades that gets drawn
    f32 grassDistance;      // meters, up to TERRAIN_GRASS_MAX_DISTANCE
    f32 windStrength;       // leaf sway in meters, 0 is still
    f32 terrainLodDistance; // terrain chunk lod 1 distance scale, higher switches sooner (less detail)
    bool terrainWireframe;  // terrain color pass draws triangle edges, debug view of the chunk lods
    f32 terrainParallaxDepth; // meters the height maps sink the terrain surface, 0 turns parallax off. needs TERRAIN_PARALLAX
    f32 terrainDrawDistance; // meters, TERRAIN_DRAW_DISTANCE_MIN..MAX
    f32 caveDrawDistance;    // meters chunks fully under the ground are drawn within, seen from above it
    f32  particleDistance;        // times the distance the game emits fires and smoke from
    bool enableFoliageShadowClip; // leaves cut their textures out of the sun shadow
} RenderSettings;

// one outlined render set entity of the active scene
typedef struct OutlineTarget_
{
    u32 skinned;
    u32 groupIdx;
    u32 entityID; // EntityID, scene wide, resolved with Scene_GetEntity
} OutlineTarget;

typedef struct RenderLightDebugInfo_
{
    u32 totalLights;
    u32 submittedLights;
    u32 maxLights;
} RenderLightDebugInfo;

// static terrain chunk meshes resident in the tVertexData geometry heap: each draw is an
// index range into the terrain index heap referencing vertices at baseVertex, drawn
// straight from the heaps' GPU mirrors, no per-frame copy. the ranges convert to indexed
// indirect draw commands so every chunk renders in one
// SDL_DrawGPUIndexedPrimitivesIndirect. count 0 hides the terrain.
typedef struct TerrainChunkDraw_
{
    u32 firstIndex;  // element offset into the terrain index heap
    u32 indexCount;
    s32 baseVertex;  // vertex heap element offset, added to each (chunk-local) index
    u32 chunkXY;     // s16 chunk x | s16 chunk y, in this draw's lod grid
    u32 chunkZ;      // s16 chunk z
    u32 shadowFirstIndex; // sun shadow cascades draw this range: the chunk's lod 1 set, or the full set without one
    u32 shadowIndexCount;
} TerrainChunkDraw;

extern TerrainChunkDraw g_TerrainChunkDraws[MAX_TERRAIN_CHUNK_DRAWS];
extern u32              g_NumTerrainChunkDraws;  // camera visible, first in the draw list

extern RenderSettings g_RenderSettings;
// the same, for the gameplay dll (the data symbol is not exported)
RenderSettings* Renderer_Settings(void);

// the clock of the sun, hours 0..24, 6 = sunrise. gameplay (save games) reads and sets it
f32  Renderer_GetTimeOfDay(void);
void Renderer_SetTimeOfDay(f32 hours);
f32  Renderer_GetDayLength(void); // real seconds per 24h, 0: the clock stands still
// rain falling at the camera, 0 .. 1. none over the desert
f32  Renderer_GetRain(void);
// jumps the weather cycle to a state: 3 overcast, 4 rain, 6 foggy (WeatherManager.c)
void Renderer_SetWeather(u32 state);

// post processed scene texture of the current frame, displayed by the editor scene view
SDL_GPUTexture* RenderGetFinalTexture(void);

// quality is 0 - 3
void ApplyQualityPreset(u32 quality);

RenderSettings RenderSettingsDefaults();

void DestroyPipeline();

void Quit(int rc);

void Render();

void InitBuffers();

void RendererInit();
// a whole frame with a title and a bar, between the blocking steps of the startup. after InitBuffers
void Renderer_LoadingScreen(const char* status, f32 progress);

void RendererSetLights(const LightGPU* lights, u32 count);
// authored reflection probes of the active scene, every frame. a probe whose data changed recaptures, one cube face a frame
void RendererSetReflectionProbes(const ReflectionProbeGPU* probes, u32 count);
// recapture every probe, e.g. after the scene's lighting or geometry changed
void RendererInvalidateReflectionProbes(void);

// editor selection outlines, the gizmo submits every entity of the selection each frame
void RendererSetOutlineTargets(const OutlineTarget* targets, u32 count);

void RendererClearOutlineTarget(void);

// world space line overlay drawn on top of everything (no depth), the editor gizmo
// submits its lines every frame, count 0 hides it
void RendererSetGizmoLines(const LineVertex* vertices, u32 count);

// first visibleCount draws are camera visible, the rest only cast shadows
void RendererSetTerrainChunkDraws(const TerrainChunkDraw* draws, u32 visibleCount, u32 count);

// editor brush highlight, applied in the terrain fragment shader around the cursor.
// radius <= 0 disables it
void RendererSetTerrainBrush(float3 position, f32 radius);

// xyz world position, w radius. mesh foliage bends away from it, zero radius turns it off
void RendererSetFoliagePusher(v128f positionRadius);

u32 RendererGetLightCount(void);

RenderLightDebugInfo RendererGetLightDebugInfo(void);
struct Scene_;
struct SparseData_;
// scenes drawn with the active one every frame: only their surface sets, with their own textures and ambient boost.
// they share the lights and shadows of the active scene. remove a scene before it is destroyed
#define MAX_EXTRA_SCENES 4u
void RendererAddExtraScene(struct Scene_* scene);
void RendererRemoveExtraScene(const struct Scene_* scene);
// animation compute for the scene without a bone readback, for the editor when no game runs it
void RendererDispatchAnimations(struct Scene_* scene);

#endif
