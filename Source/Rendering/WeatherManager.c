#include <box3d/box3d.h>

#include "Include/Physics.h"
#include "Include/Platform.h"
#include "Include/Terrain.h"
#include "RenderingInternal.h"

#define NIGHT_VOLUMETRIC_SUN_SCALE 0.25f // share of volumetricSunScale left for the moon shafts
#define TWILIGHT_ELEVATION         0.35f // sun height (y of its direction) where the sunrise / sunset tint is gone
#define TWILIGHT_MIN_FOG_LIGHT     0.45f // keeps the yellow fog from turning brown at the horizon

static const f32 kTwilightFogColor[3] = { 0.95f, 0.74f, 0.42f };

f32 g_Wind[8] = { 0.958f, 0.287f, 0.0f, 0.0f };

#define FOG_THICK   0.15f // density of the height layer in foggy weather
#define DRY_SECONDS 4.0f  // the fog and the rain follow the desert border this slowly
#define SOAK_SECONDS   12.0f // dry to wet in full rain
#define DRYOUT_SECONDS 40.0f // wet to dry after it
#define COVER_SKY      60.0f // the rays down start this far over the camera
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
    #define COVER_RAYS 24u // cells of the roof grid looked at per frame
#else
    #define COVER_RAYS 48u
#endif

static WetUniform gWet;
static u32 gCoverCursor;

#define CAVE_HAZE 0.004f // extinction per meter all the way down, what the sun through an opening shows up in

static f32 gRain; // of the weather cycle, 0 .. 1
static f32 gDry;  // how much desert the camera is over
static f32 gUnder; // how far the camera is down in a cave or a pit, 0 .. 1

f32 Renderer_GetRain(void) { return gRain * (1.0f - gDry); }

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
    if (g_MapCapture) return (float3){ -0.45f, 0.78f, -0.43f }; // high in the north west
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

f32 GetDayFactor(void)
{
    return SmoothStep(-0.10f, 0.25f, GetSkySunDirection().y);
}

// 1 with the sun on the horizon (sunrise, sunset), 0 at noon and at night
static f32 GetTwilightFactor(void)
{
    return 1.0f - SmoothStep(0.0f, TWILIGHT_ELEVATION, Absf32(GetSkySunDirection().y));
}

// share of the direct light that gets through the clouds and fog
static f32 GetWeatherTransmittance(void)
{
    f32 overcast = SmoothStep(0.5f, 1.0f, g_RenderSettings.cloudCoverage);
    f32 fogginess = Saturatef32(g_RenderSettings.fogginess) * (1.0f - gDry);
    return (1.0f - 0.75f * overcast) * (1.0f - 0.5f * fogginess) * (1.0f - 0.4f * Renderer_GetRain());
}

void GetRenderSunLight(f32 outColor[4])
{
    if (g_MapCapture)
    {
        outColor[0] = outColor[1] = outColor[2] = outColor[3] = 1.0f;
        return;
    }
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
    outColor[3] = Lerpf32(0.08f, 1.0f, GetDayFactor()) * (1.0f - 0.3f * Renderer_GetRain());
}

f32 GetVolumetricSunScale(void)
{
    f32 scale = Maxf32(g_RenderSettings.volumetricSunScale, 0.0f);
    return scale * Lerpf32(NIGHT_VOLUMETRIC_SUN_SCALE, 1.0f, GetDayFactor());
}

void GetFogParams(f32 colorDensity[4], f32 params[4], f32 weather[4])
{
    const RenderSettings* settings = &g_RenderSettings;
    f32 day = GetDayFactor();
    f32 twilight = GetTwilightFactor();
    f32 fogginess = Saturatef32(settings->fogginess) * (1.0f - gDry) * (1.0f - gUnder);
    f32 coverage = Saturatef32(settings->cloudCoverage);
    f32 rain = Renderer_GetRain();
    coverage = Lerpf32(coverage, Minf32(coverage, 0.4f), gDry * gRain); // no rain clouds over the sand
    f32 dayLight = Lerpf32(0.025f, 1.0f, day);
    dayLight = Lerpf32(dayLight, Maxf32(dayLight, TWILIGHT_MIN_FOG_LIGHT), twilight);
    f32 light = dayLight * Lerpf32(1.0f, 0.75f, SmoothStep(0.5f, 1.0f, coverage)) * (1.0f - 0.35f * rain);

    // fogColor at noon and at night, yellowish at sunrise and sunset
    f32 color[3];
    for (u32 i = 0; i < 3u; i++)
        color[i] = Lerpf32(settings->fogColor[i], kTwilightFogColor[i], twilight);

    // overcast and thick fog lose the tint
    f32 gray = Maxf32(fogginess, SmoothStep(0.5f, 1.0f, coverage));
    f32 luminance = color[0] * 0.2126f + color[1] * 0.7152f + color[2] * 0.0722f;
    for (u32 i = 0; i < 3u; i++)
        colorDensity[i] = Lerpf32(color[i], luminance, gray * 0.7f) * light;
    // foggy weather thickens the height layer and lifts it up from the valleys
    // none in the desert, nor under the ground: the height layer would grow thicker the deeper a cave goes
    colorDensity[3] = Lerpf32(settings->fogDensity, Maxf32(settings->fogDensity, FOG_THICK), fogginess) * (1.0f - gDry) * (1.0f - gUnder);
    params[0] = settings->fogHeight + 10.0f * fogginess;
    params[1] = Lerpf32(settings->fogFalloff, settings->fogFalloff * 0.8f, fogginess);
    params[2] = settings->fogSunScatter * day * (1.0f - gray);
    params[3] = settings->enableHeightFog ? 1.0f : 0.0f;
    weather[0] = coverage;
    weather[1] = fogginess;
    weather[2] = rain;
    weather[3] = g_MapCapture ? 0.0f : CAVE_HAZE * gUnder; // dust that hangs under the ground, froxel fog only
}

void RendererSetFoliagePusher(v128f positionRadius)
{
    positionRadius = VecAdd(positionRadius, VecSetR(0.0f, VecGetW(positionRadius) * 0.5f, 0.0f, 0.0f));
    VecStore(g_Wind + 4, positionRadius);
}

static void UpdateTimeOfDay(f32 deltaTime)
{
    RenderSettings* settings = &g_RenderSettings;
    if (!settings->enableTimeOfDay || settings->dayLengthSeconds <= 0.0f || settings->stopClock || g_TimePaused) return;
    f32 hours = settings->timeOfDay + Clampf32(deltaTime, 0.0f, 0.1f) * (24.0f / settings->dayLengthSeconds);
    settings->timeOfDay = hours - 24.0f * (f32)((s32)(hours / 24.0f)); // wrap without a stdlib fmod
}

static void UpdateWind(f32 deltaTime)
{
    // every wave frequency is a whole number, so wrapping at a multiple of 2 pi is seamless
    g_Wind[0] = Sin(TimeSinceStartup() * 0.01f);
    g_Wind[1] = Cos(TimeSinceStartup() * 0.01f);
    g_Wind[2] = g_RenderSettings.windStrength;
    g_Wind[3] += Clampf32(deltaTime, 0.0f, 0.1f) * 1.5f;
    if (g_Wind[3] > MATH_PI * 200.0f) g_Wind[3] -= MATH_PI * 200.0f;
}

// x cloud coverage, y fogginess, z rain
static const f32 kWeatherStates[][3] = {
    { 0.40f, 0.00f, 0.0f }, // fair
    { 0.65f, 0.00f, 0.0f }, // cloudy
    { 0.20f, 0.00f, 0.0f }, // clear
    { 0.95f, 0.10f, 0.0f }, // overcast
    { 1.00f, 0.15f, 1.0f }, // rain
    { 0.65f, 0.05f, 0.0f }, // cloudy
    { 0.60f, 0.60f, 0.0f }, // foggy
    { 0.45f, 0.10f, 0.0f }, // hazy
    // a second round without rain: it falls in one state of twelve
    { 0.40f, 0.00f, 0.0f }, // fair
    { 0.65f, 0.00f, 0.0f }, // cloudy
    { 0.20f, 0.00f, 0.0f }, // clear
    { 0.45f, 0.10f, 0.0f }  // hazy
};
static f32 gWeatherClock; // in states

void Renderer_SetWeather(u32 state)
{
    gWeatherClock = (f32)(state % (u32)SDL_arraysize(kWeatherStates));
    if (g_RenderSettings.weatherLock) g_RenderSettings.weatherLock = (state % (u32)SDL_arraysize(kWeatherStates)) + 1u;
}

static void UpdateDesert(f32 deltaTime)
{
    f32 desert = tGetEnabled() ? Terrain_BiomeAt(g_Camera.position.x, g_Camera.position.z).desert : 0.0f;
    gDry += (Saturatef32(desert) - gDry) * Saturatef32(deltaTime / DRY_SECONDS);
    f32 depth = tGetEnabled() ? Terrain_FieldHeight(g_Camera.position.x, g_Camera.position.z) - g_Camera.position.y : 0.0f;
    gUnder += (SmoothStep(1.5f, 6.0f, depth) - gUnder) * Saturatef32(deltaTime * 2.0f);
}

#define UNDERGROUND_AMBIENT_CUT 0.7f // of the sky and fill ambient, all the way down

// share of the sky's ambient that reaches the camera's surroundings. nothing occludes the sky light under the
// ground, so a cave would be as bright as a clearing
f32 GetSkyOpenness(void)
{
    return g_MapCapture || g_ReflectionProbeCapture ? 1.0f : 1.0f - UNDERGROUND_AMBIENT_CUT * gUnder;
}

static void UpdateWeatherCycle(f32 deltaTime)
{
    RenderSettings* settings = &g_RenderSettings;
    if (!settings->enableWeather || settings->weatherSeconds <= 0.0f || g_TimePaused) return;

    const u32 count = (u32)SDL_arraysize(kWeatherStates);
    if (settings->weatherLock) gWeatherClock = (f32)((settings->weatherLock - 1u) % count); // held, no blend
    else gWeatherClock += Clampf32(deltaTime, 0.0f, 0.1f) / settings->weatherSeconds;
    if (gWeatherClock >= (f32)count) gWeatherClock -= (f32)count;
    u32 index = (u32)gWeatherClock % count;
    u32 next = (index + 1u) % count;
    // hold the state, then blend into the next one
    f32 blend = SmoothStep(0.6f, 1.0f, gWeatherClock - (f32)(u32)gWeatherClock);
    settings->cloudCoverage = Lerpf32(kWeatherStates[index][0], kWeatherStates[next][0], blend);
    settings->fogginess = Lerpf32(kWeatherStates[index][1], kWeatherStates[next][1], blend);
    gRain = Lerpf32(kWeatherStates[index][2], kWeatherStates[next][2], blend);
}

// below this height the spot is under cover: the top of what stands there, else a bit under the natural ground, so
// caves and mines stay dry
static f32 CoverHeight(f32 x, f32 z)
{
    b3WorldId world = Physics_GetWorld();
    if (b3World_IsValid(world))
    {
        b3QueryFilter filter = b3DefaultQueryFilter();
        filter.maskBits = PhysBit_Surface;
        float3 from = { x, g_Camera.position.y + COVER_SKY, z };
        b3RayResult hit = b3World_CastRayClosest(world, Float3ToB3Vec3(from), Float3ToB3Vec3((float3){ 0.0f, -2.0f * COVER_SKY, 0.0f }), filter);
        // bodies that move are no roof
        if (hit.hit && b3Body_GetType(b3Shape_GetBody(hit.shapeId)) == b3_staticBody) return B3VecToFloat3(hit.point).y;
    }
    return tGetEnabled() ? Terrain_FieldHeight(x, z) - 1.5f : -10000.0f;
}

static void UpdateWetness(f32 deltaTime)
{
    f32 target = Saturatef32(Renderer_GetRain() * 1.5f);
    f32 seconds = target > gWet.wet[0] ? SOAK_SECONDS : DRYOUT_SECONDS;
    gWet.wet[0] = MoveTowards(gWet.wet[0], target, Clampf32(deltaTime, 0.0f, 0.1f) / seconds);
    if (gWet.wet[0] <= 0.0f) return;
    gWet.wet[1] = g_Camera.position.x;
    gWet.wet[2] = g_Camera.position.z;
    s32 baseX = (s32)Floorf32(g_Camera.position.x / WET_CELL_SIZE) - WET_CELLS / 2;
    s32 baseZ = (s32)Floorf32(g_Camera.position.z / WET_CELL_SIZE) - WET_CELLS / 2;
    for (u32 i = 0; i < COVER_RAYS; i++)
    {
        u32 index = gCoverCursor;
        gCoverCursor = (gCoverCursor + 1u) % (WET_CELLS * WET_CELLS);
        // the cell of the window around the camera that wraps to this place
        s32 x = baseX + (((s32)(index % WET_CELLS) - baseX) % WET_CELLS + WET_CELLS) % WET_CELLS;
        s32 z = baseZ + (((s32)(index / WET_CELLS) - baseZ) % WET_CELLS + WET_CELLS) % WET_CELLS;
        gWet.cover[index] = CoverHeight(((f32)x + 0.5f) * WET_CELL_SIZE, ((f32)z + 0.5f) * WET_CELL_SIZE);
    }
}

const WetUniform* GetWetUniform(void)
{
    static const WetUniform dry;
    return g_ReflectionProbeCapture ? &dry : &gWet;
}

void UpdateWeatherManager(f32 deltaTime)
{
    UpdateTimeOfDay(deltaTime);
    UpdateWind(deltaTime);
    UpdateDesert(deltaTime);
    UpdateWeatherCycle(deltaTime);
    UpdateWetness(deltaTime);
}
