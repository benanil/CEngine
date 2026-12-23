#ifndef CP_WEATHER_MANAGER
#define CP_WEATHER_MANAGER

#include "Include/Rendering.h"

// time of day, weather cycle, wind and the sun / fog values that follow them

// xy direction, z strength, w time, 4..7 foliage pusher (Wind.hlsl). filled once per frame,
// the depth and color passes must see the same values
extern f32 g_Wind[8];

// advances the clock, the wind and the weather cycle, call once per frame
void UpdateWeatherManager(f32 deltaTime);

// true sun direction (toward the sun) for the sky, god rays and fog tint, goes below the horizon at night
float3 GetSkySunDirection(void);
// direction used for lighting and shadows, the sun by day and the moon by night. never drops far below the
// horizon so the shading does not invert
float3 GetRenderSunDirection(void);
// hour angle in radians, 0 sunrise, pi/2 noon, drives the galaxy rotation
f32 GetSkyHourAngle(void);
// 0 night, 1 day, continuous over twilight
f32 GetDayFactor(void);
// rgb scales the direct light (sun or moon, dimmed by the weather), w scales the ambient light
void GetRenderSunLight(f32 outColor[4]);
// sun / moon in-scattering of the volumetric fog, the setting reduced at night
f32 GetVolumetricSunScale(void);
// fog constants shared by the sky composite and tonemap passes. weather: x cloud coverage, y fogginess
void GetFogParams(f32 colorDensity[4], f32 params[4], f32 weather[4]);

#endif
