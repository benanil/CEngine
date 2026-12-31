// rain: what is open to the sky gets darker and smoother. the roofs come from a grid of heights around the camera
// (WeatherManager.c). define WET_REGISTER to the pixel uniform slot before including
#include "../Include/RenderLimits.h"

cbuffer wet_params : register(WET_REGISTER, space3)
{
    float4 uWet; // x how wet, y and z the middle of the grid in world x and z
    float4 uWetCover[WET_CELLS * WET_CELLS / 4]; // height below which a cell is under cover, the cells wrap around
};

// 1 open to the sky at this height, 0 under cover
float WetOpenCell(int2 cell, float height)
{
    int2 wrapped = (cell % WET_CELLS + WET_CELLS) % WET_CELLS;
    uint index = uint(wrapped.y * WET_CELLS + wrapped.x);
    float cover = uWetCover[index >> 2u][index & 3u];
    return smoothstep(cover - 0.6f, cover - 0.2f, height);
}

void ApplyWetness(float3 worldPos, float3 N, f16 metallic, inout f16_3 albedo, inout f16 roughness)
{
    if (uWet.x <= 0.0f) return;
    float up = saturate(N.y * 0.6f + 0.5f); // the ground fully, walls half, undersides not
    float2 grid = worldPos.xz / WET_CELL_SIZE - 0.5f;
    int2 cell = int2(floor(grid));
    float2 f = grid - float2(cell);
    float open = lerp(lerp(WetOpenCell(cell, worldPos.y), WetOpenCell(cell + int2(1, 0), worldPos.y), f.x),
                      lerp(WetOpenCell(cell + int2(0, 1), worldPos.y), WetOpenCell(cell + int2(1, 1), worldPos.y), f.x), f.y);
    // past the grid everything is outdoors
    float2 away = abs(worldPos.xz - uWet.yz);
    float edge = WET_CELLS * WET_CELL_SIZE * 0.5f;
    open = lerp(open, 1.0f, smoothstep(edge - 5.0f, edge - 2.0f, max(away.x, away.y)));
    float wet = uWet.x * up * open;
    f16 wet16 = f16(wet);
    albedo *= f16(1.0) - f16(0.35) * wet16 * (f16(1.0) - metallic);
    roughness = lerp(roughness, min(roughness, f16(0.2)), f16(0.85) * wet16);
}
