// the world map as shown: one triangle over the map target. the tiles are renders of the scene from straight above
// (TerrainMap.c) without sun shadows, their alpha is the height. satellite look: hillshade, a short drop shadow
// toward the south east for hills, trees and buildings, a soft grade, and drifting fog clouds where no tile is

Texture2D<float4> Atlas  : register(t0, space2);
Texture2D<float4> Lookup : register(t1, space2);
SamplerState AtlasSampler  : register(s0, space2);
SamplerState LookupSampler : register(s1, space2);

cbuffer params : register(b0, space3)
{
    float4 uView;   // x, z world position in the middle, meters per pixel, time
    float4 uSize;   // target width, height, atlas tiles a side, meters per height step
    float4 uLookup; // x, z first tile of the lookup, meters per tile, lookup texels a side
    float4 uTile;   // x pixels a side of a tile in the atlas
};

static const float2 SUN = float2(-0.7071, -0.7071); // toward the light, north west

float4 vert(uint vertexID : SV_VertexID) : SV_Position
{
    float2 corner = float2((vertexID << 1) & 2, vertexID & 2);
    return float4(corner * 2.0 - 1.0, 0.0, 1.0);
}

// x: atlas slot, y: 1 when the tile exists
float2 TileAt(float2 tile)
{
    float2 cell = tile - uLookup.xy;
    if (any(cell < 0.0) || any(cell >= uLookup.w)) return float2(0.0, 0.0);
    float4 texel = Lookup.SampleLevel(LookupSampler, (cell + 0.5) / uLookup.w, 0.0);
    return float2(floor(texel.r * 255.0 + 0.5) + floor(texel.g * 255.0 + 0.5) * 256.0, step(0.5, texel.a));
}

// rgb color, a height in steps (0: nothing there)
float4 Sample(float2 world)
{
    float2 tile = floor(world / uLookup.z);
    float2 slot = TileAt(tile);
    if (slot.y < 0.5) return float4(0.0, 0.0, 0.0, 0.0);
    // half a texel in, the filter must not reach the next tile of the atlas
    float2 inside = clamp((world / uLookup.z - tile) * uTile.x, 0.5, uTile.x - 0.5);
    float2 corner = float2(fmod(slot.x, uSize.z), floor(slot.x / uSize.z)) * uTile.x;
    return Atlas.SampleLevel(AtlasSampler, (corner + inside) / (uSize.z * uTile.x), 0.0);
}

// meters, the fallback where there is no data so tile borders against the unknown stay flat
float HeightAt(float2 world, float fallback)
{
    float a = Sample(world).a;
    return a > 0.0 ? a * 255.0 * uSize.w : fallback;
}

float Hash(float2 p)
{
    float3 q = frac(float3(p.xyx) * 0.1031);
    q += dot(q, q.yzx + 33.33);
    return frac((q.x + q.y) * q.z);
}

float Noise(float2 p)
{
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(Hash(i), Hash(i + float2(1.0, 0.0)), f.x),
                lerp(Hash(i + float2(0.0, 1.0)), Hash(i + float2(1.0, 1.0)), f.x), f.y);
}

float Fbm(float2 p)
{
    float sum = 0.0, amplitude = 0.5;
    for (int i = 0; i < 4; i++)
    {
        sum += Noise(p) * amplitude;
        p = p * 2.03 + 17.1;
        amplitude *= 0.5;
    }
    return sum / 0.9375;
}

// 0 clear, 1 covered. a smooth "explored" field between the tile centers, its edge bent by noise into cloud shapes
float FogAt(float2 world, float time)
{
    float2 bend = float2(Fbm(world / 37.0 + time * 0.03), Fbm(world / 37.0 + 9.2 - time * 0.02)) - 0.5;
    float2 p = (world + bend * 26.0) / uLookup.z - 0.5;
    float2 i = floor(p), f = p - i;
    float seen = lerp(lerp(TileAt(i).y, TileAt(i + float2(1.0, 0.0)).y, f.x),
                      lerp(TileAt(i + float2(0.0, 1.0)).y, TileAt(i + float2(1.0, 1.0)).y, f.x), f.y);
    float puff = Fbm(world / 24.0 - time * 0.04) - 0.5;
    float fog = 1.0 - smoothstep(0.5, 0.85, seen + puff * 0.35);
    return TileAt(floor(world / uLookup.z)).y < 0.5 ? 1.0 : fog; // nothing to show there
}

float4 frag(float4 position : SV_Position) : SV_Target0
{
    float mpp = uView.z, time = uView.w;
    float2 world = uView.xy + (position.xy - uSize.xy * 0.5) * mpp;

    // four taps: the atlas has no mips, zoomed out one tap would sparkle
    float2 o = float2(0.25, -0.25) * mpp;
    float4 center = Sample(world);
    float3 color = (Sample(world + o.xx).rgb + Sample(world + o.xy).rgb +
                    Sample(world + o.yx).rgb + Sample(world + o.yy).rgb) * 0.25;

    float fog = FogAt(world, time);
    if (fog < 1.0)
    {
        float h = center.a * 255.0 * uSize.w;
        // wide enough to smooth the height steps
        float d = max(2.0, mpp);
        float3 normal = normalize(float3(HeightAt(world - float2(d, 0.0), h) - HeightAt(world + float2(d, 0.0), h), 2.0 * d,
                                         HeightAt(world - float2(0.0, d), h) - HeightAt(world + float2(0.0, d), h)));
        float3 light = normalize(float3(SUN.x, 1.1, SUN.y));
        color *= clamp(1.0 + (dot(normal, light) - light.y) * 0.75, 0.55, 1.35);

        // anything toward the sun that rises above the sun's ray shades this point
        float blocked = 0.0;
        for (int s = 1; s <= 6; s++)
        {
            float along = float(s) * 1.4;
            blocked = max(blocked, saturate((HeightAt(world + SUN * along, h) - h - along * 0.8) * 0.6));
        }
        color *= lerp(float3(1.0, 1.0, 1.0), float3(0.55, 0.6, 0.72), blocked); // cool shadows

        // grade: a bit less saturated, warm, more contrast
        float luma = dot(color, float3(0.299, 0.587, 0.114));
        color = lerp(float3(luma, luma, luma), color, 0.9) * float3(1.05, 1.02, 0.95);
        color = saturate((color - 0.45) * 1.08 + 0.47);
        // the clouds throw a shadow on the explored edge
        color *= 1.0 - 0.35 * FogAt(world + SUN * 9.0, time);
    }

    if (fog > 0.0)
    {
        float2 drift = float2(time * 1.6, time * 0.7);
        float body = Fbm((world + drift) / 95.0);
        float detail = Fbm((world - drift * 0.6) / 31.0);
        float lit = saturate(body * 0.75 + detail * 0.45 - 0.1);
        float3 cloud = lerp(float3(0.56, 0.62, 0.69), float3(0.90, 0.92, 0.94), smoothstep(0.25, 0.8, lit));
        color = lerp(color, cloud, fog);
    }

    float2 edge = position.xy / uSize.xy - 0.5;
    color *= 1.0 - 0.28 * smoothstep(0.35, 0.72, length(edge)); // soft vignette
    return float4(saturate(color), 1.0);
}
