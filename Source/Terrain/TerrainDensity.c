// procedural density field for the terrain: a 2D fbm carved by a 3D
// noise term so overhangs and caves exist (the transvoxel mesher is fully 3D). pure
// functions of world position and the active gen params, safe to call from worker
// threads: params only change while in flight jobs are already condemned 
// see (Terrain_ApplyGenParams).
#include "TerrainInternal.h"
#include "Include/Terrain.h"
#include "Include/Random.h"
#include "Math/Noise.h"
#include "Math/Noise8.h"

// TERRAIN_BEDROCK_Y is deliberately NOT a multiple of the lod chunk sizes (16/32/64/128):
// if the floor landed on a chunk boundary the surface would fall on the seam with the
// all-solid chunk below it and mesh degenerately, leaving a hole at the bottom of a deep dig.
// extra mountain height toward the island center (island mode only). elevation above the
// base is scaled by up to (1 + this) at the center, tapering to 1 at the coast.
#define TD_CENTER_GAIN  0.75f
#define TD_CELLS          9      // the 3x3 grid cells around a point
#define TD_CELL_JITTER    0.7f
#define TD_CHANCE_DESERT  0.70f  // cells below are temperate
#define TD_CHANCE_MOUNT   0.85f  // cells above are mountains, between is desert
static TerrainGenParams td_Params = {
    .seed            = 1.0f,
    .seaLevel        = -45.0f,
    .baseHeight      = -30.0f,
    .landFreq        = 1.2f,
    .carveAmplitude  = 0.3f,
    .carveFreq       = 0.045f,
    .islandRadius    = 260.0f,
    .islandFalloff   = 100.0f,
    .island          = false,
    .offsetX         = 123.0f,
    .offsetZ         = 434.0f
};

TerrainGenParams Terrain_DefaultGenParams(void) {
    TerrainGenParams defaults = {
        .seed           = 1.0f,
        .seaLevel       = -45.0f,
        .baseHeight     = -30.0f,
        .landFreq       = 1.2f,
        .carveAmplitude = 0.3f,
        .carveFreq      = 0.045f,
        .islandRadius   = 260.0f,
        .islandFalloff  = 100.0f,
        .island         = false
    };
    u32 h = VeciGetX(HashKey(VeciSet1(defaults.seed)));
    defaults.offsetX = (f32)(h & 0xFFFFu) * 0.431f;
    defaults.offsetZ = (f32)((h >> 16) & 0xFFFFu) * 0.517f;
    return defaults;
}

void TD_SetParams(const TerrainGenParams* params) {
    td_Params = *params;
    u32 h = VeciGetX(HashKey(VeciSet1(params->seed)));
    td_Params.offsetX = (f32)(h & 0xFFFFu) * 0.431f;
    td_Params.offsetZ = (f32)((h >> 16) & 0xFFFFu) * 0.517f;
}

static inline v128f Ridge(v128f n)
{
    v128f a = VecFmadd(VecNeg(n), n, VecOne());
    return VecMul(a, a);
}

// https://www.shadertoy.com/view/sXVSWt
static v128f NoiseDensity01V(v128f x, v128f z, v128f frequency)
{
    const TerrainGenParams* p = &td_Params;
    const f32 f = p->landFreq * 0.1f;
    Vec2W pos = (Vec2W) {
        VecMul(VecMulf(VecAddf(x, p->offsetX), f), frequency),
        VecMul(VecMulf(VecAddf(z, p->offsetZ), f), frequency)
    };

    const v128u base = VeciSet1(p->seed ^ 0x687453u);
    const v128u s4 = HashKey(VeciAdd(base, VeciSetR(12, 34, 56, 78)));
    const v128u s5 = HashKey(s4);

    // calls on the same points go in pairs, one 8 lane pass each
    v128f a, b;
    Vec2W qc = Vec2WMulf(pos, 0.01f);
    Perlin2Pair(qc, VeciSplatY(s4), qc, VeciSplatX(s4), &a, &b);
    Vec2W pc = (Vec2W) {
        VecFmadd(a, VecSet1(14.0f), pos.x),
        VecFmadd(b, VecSet1(14.0f), pos.y)
    };

    Perlin2Pair(Vec2WMulf(pc, 0.016f), VeciSplatX(s5), Vec2WMulf(pc, 0.011f), VeciSplatY(s5), &a, &b);
    v128f inland = SmoothstepV(a, -0.3f, 0.4f);
    v128f ridgeLine = Vec1Minus(VecFabs(b));
    v128f chain = VecMul(SmoothstepV(ridgeLine, 0.72f, 0.94f), inland);

    Vec2W q = Vec2WMulf(pos, 0.025f);
    Perlin2Pair(q, VeciSplatX(s4), q, VeciSplatY(s4), &a, &b);
    pos.x = VecFmadd(a, VecSet1(3.5f), pos.x);
    pos.y = VecFmadd(b, VecSet1(3.5f), pos.y);

    v128f r    = Perlin2(Vec2WMulf(pos, 0.035f), VeciSplatZ(s4));
    v128f t    = VecMul(SmoothstepV(r, -0.4f, 0.0f), inland);
    v128f mask = VecMul(SmoothstepV(r, -0.4f, 0.3f), chain);

    Perlin2Pair(Vec2WMulf(pos, 0.25f), VeciSplatX(s4), Vec2WMulf(pos, 0.07f), VeciSplatY(s4), &a, &b);
    v128f fine  = VecFmadd(a, VecSet1(0.4f), VecSet1(0.6f));
    v128f plain = VecFmadd(b, VecSet1(0.275f), VecSet1(0.275f));
    v128f peaks = Ridge(Perlin2FBM2(Vec2WMulf(pos, 0.08f), 0.5f, VeciGetZ(s5)));

    v128f land = VecLerpV(plain, fine, t);
    v128f low  = VecMulf(land, 0.5f);
    v128f mt   = VecFmadd(land, VecSet1(0.15f), VecMulf(peaks, 0.85f));
    v128f high = VecFmadd(mt, VecSet1(0.5f), VecSet1(0.5f));

    return VecLerpV(low, high, mask);
}

v128f TD_IslandFadeV(v128f x, v128f z)
{   
    if (!td_Params.island) return VecZero();
    v128f dist = VecSqrt(VecAdd(VecMul(x, x), VecMul(z, z)));
    v128f t = VecClamp(VecDivf(VecSubf(dist, td_Params.islandRadius), Maxf32(td_Params.islandFalloff, 1.0f)), VecZero(), VecOne());
    return VecMul(VecMul(t, t), VecSub(VecSet1(3.0f), VecMulf(t, 2.0f)));
}

typedef struct BiomeCell_
{
    v128f weight; // of this cell at the point, all cells of a point add up to 1
    v128f desert, mountain;      // 0 or 1
    v128f frequency, height;     // terrain multipliers of the cell
} BiomeCell;

// out: the cells that weigh in at any of the four points, returns how many (one to three as a rule)
static s32 BiomeCellsV(v128f x, v128f z, BiomeCell cells[TD_CELLS])
{
    const u32 seed = td_Params.seed ^ 0xB103E5u;
    Vec2W wp = (Vec2W){ VecMulf(x, 1.0f / 90.0f), VecMulf(z, 1.0f / 90.0f) };
    v128f warpX, warpZ;
    Perlin2Pair(wp, VeciSet1(seed), wp, VeciSet1(seed + 1u), &warpX, &warpZ);
    v128f gx = VecFmadd(warpX, VecSet1(T_BIOME_WARP), x);
    v128f gz = VecFmadd(warpZ, VecSet1(T_BIOME_WARP), z);
    gx = VecMulf(gx, 1.0f / T_BIOME_CELL);
    gz = VecMulf(gz, 1.0f / T_BIOME_CELL);
    Vec2W base = Floor2W((Vec2W){ VecAddf(gx, 0.5f), VecAddf(gz, 0.5f) });

    // where the nine cell centers are, two hashes each
    v128u hashes[TD_CELLS];
    v128f origins[TD_CELLS];
    v128f distance[TD_CELLS];
    v128f nearest = VecSet1(1.0e9f);
    for (s32 k = 0; k < TD_CELLS; k++)
    {
        v128f cx = VecAddf(base.x, (f32)(k % 3 - 1));
        v128f cz = VecAddf(base.y, (f32)(k / 3 - 1));
        iVec2W c = ToiVec2W((Vec2W){ cx, cz });
        v128u h0 = HashFinish(HashPartial(HashKey(c.x), VeciSet1(seed)), HashKey(c.y));
        v128u h1 = HashKey(VeciAddi(h0, 1));
        // the cell the player starts in is temperate and centered on the origin
        v128f origin = VecAnd(VecCmpEq(cx, VecZero()), VecCmpEq(cz, VecZero()));

        v128f px = VecFmadd(VecSubf(HashToF01(h0), 0.5f), VecSet1(TD_CELL_JITTER), cx);
        v128f pz = VecFmadd(VecSubf(HashToF01(h1), 0.5f), VecSet1(TD_CELL_JITTER), cz);
        v128f dx = VecSub(VecSelect(px, VecZero(), origin), gx);
        v128f dz = VecSub(VecSelect(pz, VecZero(), origin), gz);
        distance[k] = VecMulf(VecSqrt(VecAdd(VecMul(dx, dx), VecMul(dz, dz))), T_BIOME_CELL);
        nearest = VecMin(nearest, distance[k]);
        hashes[k] = h0;
        origins[k] = origin;
    }

    s32 count = 0;
    v128f total = VecZero();
    for (s32 k = 0; k < TD_CELLS; k++)
    {
        v128f w = VecMax(VecSub(VecSet1(T_BIOME_BLEND), VecSub(distance[k], nearest)), VecZero());
        if (!VecMovemask(VecCmpGt(w, VecZero()))) continue;

        v128u h0 = hashes[k];
        v128f kind = VecSelect(HashToF01(HashKey(VeciAddi(h0, 2))), VecZero(), origins[k]);
        BiomeCell* cell = &cells[count++];
        cell->weight = VecMul(w, w);
        total = VecAdd(total, cell->weight);
        cell->mountain = VecSelect(VecZero(), VecOne(), VecCmpGt(kind, VecSet1(TD_CHANCE_MOUNT)));
        cell->desert = VecMul(VecSelect(VecZero(), VecOne(), VecCmpGt(kind, VecSet1(TD_CHANCE_DESERT))), Vec1Minus(cell->mountain));
        cell->frequency = VecFmadd(HashToF01(HashKey(VeciAddi(h0, 4))), VecSet1(0.6f), VecSet1(0.75f));
        cell->height = VecFmadd(HashToF01(HashKey(VeciAddi(h0, 5))), VecSet1(T_BIOME_AMP_MAX - 0.7f), VecSet1(0.7f));
    }
    for (s32 k = 0; k < count; k++)
        cells[k].weight = VecDiv(cells[k].weight, total);
    return count;
}

TDBiome TD_BiomeV(v128f x, v128f z)
{
    BiomeCell cells[TD_CELLS];
    s32 count = BiomeCellsV(x, z, cells);
    TDBiome biome = { VecZero(), VecZero() };
    for (s32 k = 0; k < count; k++)
    {
        biome.desert   = VecFmadd(cells[k].weight, cells[k].desert, biome.desert);
        biome.mountain = VecFmadd(cells[k].weight, cells[k].mountain, biome.mountain);
    }
    return biome;
}

// the trees of the green land grow in groves: cells like the biome ones but smaller, oak or ash each
v128f TD_AshV(v128f x, v128f z)
{
    const u32 seed = td_Params.seed ^ 0x6A0E5u;
    Vec2W wp = (Vec2W){ VecMulf(x, 1.0f / 40.0f), VecMulf(z, 1.0f / 40.0f) };
    v128f warpX, warpZ;
    Perlin2Pair(wp, VeciSet1(seed), wp, VeciSet1(seed + 1u), &warpX, &warpZ);
    v128f gx = VecFmadd(warpX, VecSet1(T_GROVE_WARP), x);
    v128f gz = VecFmadd(warpZ, VecSet1(T_GROVE_WARP), z);
    gx = VecMulf(gx, 1.0f / T_GROVE_CELL);
    gz = VecMulf(gz, 1.0f / T_GROVE_CELL);
    Vec2W base = Floor2W((Vec2W){ VecAddf(gx, 0.5f), VecAddf(gz, 0.5f) });

    v128f nearestAsh = VecSet1(1.0e9f), nearestOak = VecSet1(1.0e9f);
    for (s32 k = 0; k < TD_CELLS; k++)
    {
        v128f cx = VecAddf(base.x, (f32)(k % 3 - 1));
        v128f cz = VecAddf(base.y, (f32)(k / 3 - 1));
        iVec2W c = ToiVec2W((Vec2W){ cx, cz });
        v128u h0 = HashFinish(HashPartial(HashKey(c.x), VeciSet1(seed)), HashKey(c.y));
        v128u h1 = HashKey(VeciAddi(h0, 1));
        v128f dx = VecSub(VecFmadd(VecSubf(HashToF01(h0), 0.5f), VecSet1(TD_CELL_JITTER), cx), gx);
        v128f dz = VecSub(VecFmadd(VecSubf(HashToF01(h1), 0.5f), VecSet1(TD_CELL_JITTER), cz), gz);
        v128f distance = VecSqrt(VecAdd(VecMul(dx, dx), VecMul(dz, dz)));
        v128f ash = VecCmpGt(HashToF01(HashKey(VeciAddi(h0, 2))), VecSet1(0.5f));
        nearestAsh = VecMin(nearestAsh, VecSelect(nearestAsh, distance, ash));
        nearestOak = VecMin(nearestOak, VecSelect(distance, nearestOak, ash));
    }
    // mixed over T_GROVE_BLEND meters where an oak cell meets an ash one
    v128f lead = VecMulf(VecSub(nearestOak, nearestAsh), T_GROVE_CELL / T_GROVE_BLEND);
    return VecClamp01(VecAddf(lead, 0.5f));
}

// height function of the "Desert Sand" shadertoy (surfFunc and map), in its own units: 1 unit = 1 meter.
// the shader's own look is size 1, height 2
#define TD_DUNE_SIZE    5.0f // horizontal stretch: bigger = lower frequency, wider dunes
#define TD_DUNE_HEIGHT  20.0f // meters from the lowest to the highest point
#define TD_DESERT_FLOOR 22.0f // mean desert elevation above baseHeight

static v128f DesertElevationV(v128f x, v128f z, v128f frequency, v128f height)
{
    const f32 toNoise = 1.0f / (2.5f * TD_DUNE_SIZE);
    Vec2W p = (Vec2W){
        VecMul(VecMulf(VecAddf(x, td_Params.offsetX), toNoise), frequency),
        VecMul(VecMulf(VecAddf(z, td_Params.offsetZ), toNoise), frequency)
    };
    const u32 seed = td_Params.seed ^ 0x5A4Du;

    // broad plateaus with a soft edge
    v128f plateau, n;
    Value2Pair(Vec2WMulf(p, 0.2f), VeciSet1(seed), Vec2WMulf(p, 0.275f), VeciSet1(seed + 1u), &plateau, &n);
    v128f layer1 = VecFmadd(plateau, VecSet1(2.0f), VecSet1(-0.5f));
    layer1 = SmoothstepV(layer1, 0.0f, 1.05f);
    // triangle wave of the noise gives the sharp dune ridges
    v128f ridge = Vec1Minus(VecMulf(VecFabs(VecSubf(n, 0.5f)), 2.0f));
    v128f layer2 = SmoothstepV(VecMul(ridge, ridge), 0.2f, 1.0f);
    v128f layer3 = Value2(Vec2WMulf(p, 1.5f), VeciSet1(seed + 2u));

    v128f surf = VecFmadd(layer1, VecSet1(0.7f), VecMulf(layer3, 0.05f));
    surf = VecFmadd(layer2, VecSet1(0.25f), surf);
    // map(): height = (surf - 0.5) * 2
    return VecFmadd(VecSubf(surf, 0.5f), VecMulf(height, TD_DUNE_HEIGHT), VecSet1(TD_DESERT_FLOOR));
}

static v128f TemperateElevationV(v128f x, v128f z, v128f frequency, v128f height)
{
    v128f density = NoiseDensity01V(x, z, frequency);
    v128f elev = VecAddf(VecMulf(VecSubf(VecMulf(density, 255.0f), 7.0f), 0.3333333f), 9.666667f);
    // the cell scales the hills around the usual ground level
    return VecFmadd(VecSubf(elev, TD_DESERT_FLOOR), height, VecSet1(TD_DESERT_FLOOR));
}

// a raised massif: never lower than MIN, soft fbm hills on top of it, no creases so the tops stay round
#define TD_MOUNTAIN_MIN     40.0f // lowest mountain ground above baseHeight
#define TD_MOUNTAIN_RISE    110.0f // from that floor to the tallest summits, scaled by the cell
#define TD_MOUNTAIN_SPREAD  0.013f // noise frequency: smaller = wider and gentler mountains
static v128f MountainElevationV(v128f x, v128f z, v128f frequency, v128f height)
{
    const u32 seed = td_Params.seed ^ 0x40C7u;
    const f32 f = td_Params.landFreq * 0.1f * TD_MOUNTAIN_SPREAD;
    Vec2W pos = (Vec2W) {
        VecMul(VecMulf(VecAddf(x, td_Params.offsetX), f), frequency),
        VecMul(VecMulf(VecAddf(z, td_Params.offsetZ), f), frequency)
    };

    v128f hills = PerlinDistinct2FBM8(pos, 4.0f, 0.0f, seed);
    // the noise is 0..1, the smoothstep rounds the floor and the summits
    v128f shape = SmoothstepV(hills, 0.0f, 1.0f);
    return VecFmadd(shape, VecMulf(height, TD_MOUNTAIN_RISE), VecSet1(TD_MOUNTAIN_MIN));
}

// height and the biome weights it was mixed with
static v128f ElevationV(v128f x, v128f z, TDBiome* biome)
{
    *biome = (TDBiome){ VecZero(), VecZero() };
    BiomeCell cells[TD_CELLS];
    s32 count = BiomeCellsV(x, z, cells);
    v128f elev = VecZero();
    for (s32 k = 0; k < count; k++)
    {
        const BiomeCell* cell = &cells[k];
        v128f desert = VecMul(cell->weight, cell->desert);
        v128f mountain = VecMul(cell->weight, cell->mountain);
        v128f temperate = VecSub(cell->weight, VecAdd(desert, mountain));
        biome->desert = VecAdd(biome->desert, desert);
        biome->mountain = VecAdd(biome->mountain, mountain);
        if (VecMovemask(VecCmpGt(temperate, VecZero())))
            elev = VecFmadd(TemperateElevationV(x, z, cell->frequency, cell->height), temperate, elev);
        if (VecMovemask(VecCmpGt(desert, VecZero())))
            elev = VecFmadd(DesertElevationV(x, z, cell->frequency, cell->height), desert, elev);
        if (VecMovemask(VecCmpGt(mountain, VecZero())))
            elev = VecFmadd(MountainElevationV(x, z, cell->frequency, cell->height), mountain, elev);
    }

    if (td_Params.island)
    {
        v128f t = TD_IslandFadeV(x, z);
        elev = VecMul(elev, VecAddf(VecMulf(VecSub(VecOne(), t), TD_CENTER_GAIN), 1.0f));
        v128f height = VecAddf(elev, td_Params.baseHeight);
        return VecFmadd(VecSub(VecSet1(td_Params.seaLevel), height), t, height);
    }
    return VecAddf(elev, td_Params.baseHeight);
}

v128f TD_GroundV(v128f x, v128f z, TDBiome* biome)
{
    return ElevationV(x, z, biome);
}

v128f TD_HeightV(v128f x, v128f z)
{
    TDBiome biome;
    return ElevationV(x, z, &biome);
}

// bare rock is eroded: beds of rock that stick out over recessed ones, and gullies running down the faces. the
// other ground stays smooth. no 3D noise: the beds are a saw wave of the height, the gullies are per column
#define TD_ROCK_BUMP   1.4f  // meters, depth of the beds and gullies on rock of slope 0, steep faces double it
#define TD_ROCK_BED    6.0f  // meters, thickness of a bed
#define TD_ROCK_GULLY  9.0f  // meters between gullies
#define TD_ROCK_HIGH_Y 33.0f // temperate ground turns to rock from this world y, as in TerrainChunk.hlsl
#define TD_ROCK_WALK   0.25f // part of the erosion left on rock that is flat enough to walk on

// meters the temperate rock line moves up or down, so it is not a level contour. value noise with fixed seeds,
// RockLineOffset in TerrainChunk.hlsl is the same function
v128f TD_RockLineV(v128f x, v128f z)
{
    v128f broad, fine;
    Value2Pair((Vec2W){ VecMulf(x, 1.0f / 55.0f), VecMulf(z, 1.0f / 55.0f) }, VeciSet1(0x52C4u),
               (Vec2W){ VecMulf(x, 1.0f / 13.0f), VecMulf(z, 1.0f / 13.0f) }, VeciSet1(0x52C5u), &broad, &fine);
    return VecFmadd(VecSubf(broad, 0.5f), VecSet1(16.0f), VecMulf(VecSubf(fine, 0.5f), 5.0f));
}

// how strongly the column is bumped, 0 where it is not rock. rock is where the smooth heightfield is steep (from
// dx, dz, its slope) or, on temperate ground, above the rock line (lineHeight is height without the line's offset).
// steep faces get more so they move as much along their normal, walkable ones get little
static v128f RockAmountV(v128f lineHeight, v128f dx, v128f dz, const TDBiome* biome)
{
    v128f slopeSq = VecFmadd(dx, dx, VecMul(dz, dz));
    v128f slope = VecSqrt(slopeSq);
    v128f temperate = VecMax(SmoothstepV(slope, 0.8f, 1.3f), SmoothstepV(lineHeight, TD_ROCK_HIGH_Y, TD_ROCK_HIGH_Y + 8.0f));
    v128f rest = VecSub(VecOne(), VecAdd(biome->desert, biome->mountain));
    v128f amount = VecMul(temperate, VecMax(rest, VecZero()));
    amount = VecFmadd(SmoothstepV(slope, 0.6f, 1.1f), biome->desert, amount);
    amount = VecFmadd(SmoothstepV(slope, 0.5f, 1.0f), biome->mountain, amount);
    v128f stretch = VecMin(VecSqrt(VecAddf(slopeSq, 1.0f)), VecSet1(2.0f));
    v128f steep = VecFmadd(SmoothstepV(slope, 0.6f, 1.2f), VecSet1(1.0f - TD_ROCK_WALK), VecSet1(TD_ROCK_WALK));
    return VecMulf(VecMul(VecMul(amount, stretch), steep), TD_ROCK_BUMP);
}

// what the erosion of a column is made of, everything that does not change with y
typedef struct TDRock_
{
    v128f amount; // meters, 0 where there is no rock
    v128f line;   // TD_RockLineV, it also bends the beds so they are not level
    v128f gully;  // signed distance the gullies add to the column
} TDRock;

// 1 on the winding lines where the noise crosses zero, narrow, 0 away from them
static v128f GullyV(v128f noise)
{
    v128f ridge = Vec1Minus(VecMin(VecMulf(VecFabs(noise), 2.0f), VecOne()));
    v128f sq = VecMul(ridge, ridge);
    return VecMul(sq, sq);
}

static TDRock RockColumnV(v128f x, v128f z, v128f height, v128f dx, v128f dz, const TDBiome* biome)
{
    TDRock rock;
    rock.line = TD_RockLineV(x, z);
    rock.amount = RockAmountV(VecSub(height, rock.line), dx, dz, biome);
    rock.gully = VecZero();
    if (!VecMovemask(VecCmpGt(rock.amount, VecZero()))) return rock;

    const u32 seed = td_Params.seed ^ 0x60C4u;
    const f32 wideScale = 1.0f / TD_ROCK_GULLY, thinScale = 1.0f / (TD_ROCK_GULLY * 0.41f);
    v128f wide, thin;
    Perlin2Pair((Vec2W){ VecMulf(x, wideScale), VecMulf(z, wideScale) }, VeciSet1(seed),
                (Vec2W){ VecMulf(x, thinScale), VecMulf(z, thinScale) }, VeciSet1(seed + 1u), &wide, &thin);
    wide = GullyV(wide);
    thin = GullyV(thin);
    v128f cut = VecFmadd(thin, VecSet1(0.4f), wide);
    rock.gully = VecMul(VecSubf(cut, 0.3f), rock.amount); // 0.3: about the mean, the rock keeps its size
    return rock;
}

// one bed every `thickness` meters of t, -0.5 (sticks out) to 0.5 (recessed): wears in slowly, then a sharp lip
static v128f BedV(v128f t, f32 thickness)
{
    v128f u = VecMulf(t, 1.0f / thickness);
    v128f f = VecSub(u, VecFloor(u));
    return VecMax(VecFmadd(f, VecSet1(-1.25f), VecSet1(0.5f)), VecFmadd(f, VecSet1(5.0f), VecSet1(-4.5f)));
}

// signed distance added to the field, positive carves. the thinner second set of beds breaks up the first
static v128f RockShapeV(v128f y, const TDRock* rock)
{
    v128f t = VecSub(y, rock->line);
    v128f beds = VecFmadd(BedV(t, TD_ROCK_BED * 0.43f), VecSet1(0.25f), BedV(t, TD_ROCK_BED));
    return VecFmadd(beds, rock->amount, rock->gully);
}

// carveAmplitude is the gain of the second octave (the persistence), the first one is always full
static v128f CarveV(v128f x, v128f y, v128f z)
{
    f32 freq = td_Params.carveFreq;
    v128f nx = VecAdd(VecMulf(x, freq), VecMulf(y, freq * 0.37f));
    v128f ny = VecAdd(VecMulf(y, freq), VecMulf(y, freq * 0.37f));
    v128f nz = VecSub(VecMulf(z, freq), VecMulf(y, freq * 0.19f));
    return Perlin3FBM2(Vec3WFromV(nx, ny, nz), td_Params.carveAmplitude, td_Params.seed * 4u);
}

// caves: tunnels along the lines where two 3D fbm fields are both near zero. they are joined to the air of the ground
// with a max, so they can be as wide as they like without moving the surface over them
#define TD_CAVE_FREQ       0.012f // of the noise, one over the size of the bends in meters
#define TD_CAVE_FLAT       1.7f   // tunnels are this much lower than wide, which also keeps them walkable
#define TD_CAVE_METERS     (0.57f / TD_CAVE_FREQ) // noise value to meters, from the mean slope of the noise
#define TD_CAVE_COVER      12.0f  // meters of ground from which on a tunnel has its full width, it closes above that
#define TD_CAVE_START_NEAR 60.0f  // none around the origin, where a new game starts
#define TD_CAVE_START_FAR  110.0f
#define TD_CAVE_CHAMBER    5.0f   // meters a tunnel widens by into a chamber
#define TD_CAVE_PILLAR     9.0f   // meters the middle of a pillar takes from the radius
#define TD_CAVE_LEDGE      1.2f   // depth of the rock beds on the walls

// what the caves of a column are made of, everything that does not change with y
typedef struct TDCave_
{
    v128f radius; // meters, -TERRAIN_SDF_CLAMP where the region has no caves
    v128f cover;  // TD_CAVE_COVER, 0 where tunnels may open to the surface
    v128f room;   // meters added where the tunnel widens into a chamber
    v128f pillar; // meters taken from the radius where a pillar stands
} TDCave;

static TDCave CaveColumnV(v128f x, v128f z)
{
    TDCave cave = { VecSet1(-TERRAIN_SDF_CLAMP), VecZero(), VecZero(), VecZero() };
    if (td_Params.caveRadius <= 0.0f) return cave;

    const u32 seed = td_Params.seed ^ 0xCA7Eu;
    v128f region = Perlin2((Vec2W){ VecMulf(x, 1.0f / 210.0f), VecMulf(z, 1.0f / 210.0f) }, VeciSet1(seed));
    v128f amount = SmoothstepV(region, 0.3f, 0.45f);
    amount = VecMul(amount, SmoothstepV(VecSqrt(VecFmadd(x, x, VecMul(z, z))), TD_CAVE_START_NEAR, TD_CAVE_START_FAR));
    amount = VecMul(amount, Vec1Minus(TD_IslandFadeV(x, z)));
    if (!VecMovemask(VecCmpGt(amount, VecZero()))) return cave; // no caves here, skip the rest of the noise
    cave.radius = VecFmadd(amount, VecSet1(td_Params.caveRadius + TERRAIN_SDF_CLAMP), cave.radius);

    v128f mouth = Perlin2((Vec2W){ VecMulf(x, 1.0f / 47.0f), VecMulf(z, 1.0f / 47.0f) }, VeciSet1(seed + 1u));
    cave.cover = VecMulf(Vec1Minus(SmoothstepV(mouth, -0.2f, 0.0f)), TD_CAVE_COVER);

    // both are per column, so the samples under it pay nothing for them
    v128f wide, stone;
    Value2Pair((Vec2W){ VecMulf(x, 1.0f / 38.0f), VecMulf(z, 1.0f / 38.0f) }, VeciSet1(seed + 2u),
               (Vec2W){ VecMulf(x, 1.0f / 5.0f), VecMulf(z, 1.0f / 5.0f) }, VeciSet1(seed + 3u), &wide, &stone);
    cave.room = VecMulf(SmoothstepV(wide, 0.55f, 0.85f), TD_CAVE_CHAMBER);
    cave.pillar = VecMulf(SmoothstepV(stone, 0.72f, 0.92f), TD_CAVE_PILLAR);
    return cave;
}

// signed distance to the cave walls, positive in the cave
static v128f CaveV(v128f x, v128f y, v128f z, v128f height, const TDCave* cave)
{
    const v128f none = VecSet1(-TERRAIN_SDF_CLAMP);
    if (!VecMovemask(VecCmpGt(cave->radius, none))) return none;
    // narrower near the surface and near the bedrock
    v128f thin = VecMax(VecSub(cave->cover, VecSub(height, y)), VecZero());
    v128f low  = VecMax(VecSub(VecSet1(TERRAIN_BEDROCK_SURFACE_Y + 6.0f), y), VecZero());
    v128f radius = VecSub(VecSub(cave->radius, VecMulf(thin, 0.6f)), low);
    // chambers only deep enough, they would break the surface open
    v128f room = VecMul(cave->room, VecClamp01(Vec1Minus(VecMulf(thin, 1.0f / TD_CAVE_COVER))));
    radius = VecSub(VecAdd(radius, VecAnd(VecCmpGt(cave->radius, VecZero()), room)), cave->pillar);
    if (!VecMovemask(VecCmpGt(radius, none))) return none;

    const u32 seed = td_Params.seed ^ 0x7C4Eu;
    Vec3W p = Vec3WFromV(VecMulf(x, TD_CAVE_FREQ), VecMulf(y, TD_CAVE_FREQ * TD_CAVE_FLAT), VecMulf(z, TD_CAVE_FREQ));
    v128f a = VecMulf(Perlin3FBM2(p, 0.35f, seed), TD_CAVE_METERS);
    if (!VecMovemask(VecCmpGt(VecSub(radius, VecFabs(a)), none))) return none; // the second noise only takes away
    v128f b = VecMulf(Perlin3FBM2(p, 0.35f, seed + 1u), TD_CAVE_METERS);
    v128f wall = VecSub(radius, VecSqrt(VecFmadd(a, a, VecMul(b, b))));
    // the beds of the bare rock show on the walls and make ledges of them
    // only where the wall counts, so a lane gives the same alone as next to others
    v128f ledged = VecFmadd(BedV(VecFmadd(a, VecSet1(0.3f), y), TD_ROCK_BED * 0.5f), VecSet1(TD_CAVE_LEDGE), wall);
    return VecMax(VecSelect(wall, ledged, VecCmpGt(wall, none)), none);
}

f32 TD_Underground(f32 x, f32 y, f32 z)
{
    if (td_Params.caveRadius <= 0.0f) return 0.0f;
    return VecGetX(TD_UndergroundV(VecSet1(x), VecSet1(y), VecSet1(z)));
}

v128f TD_UndergroundV(v128f x, v128f y, v128f z)
{
    if (td_Params.caveRadius <= 0.0f) return VecZero();
    TDCave column = CaveColumnV(x, z);
    if (!VecMovemask(VecCmpGt(column.radius, VecSet1(-TERRAIN_SDF_CLAMP)))) return VecZero();
    v128f height = TD_HeightV(x, z);
    v128f wall = SmoothstepV(CaveV(x, y, z, height, &column), -2.0f, -1.0f); // the ground right at a cave
    return VecMul(wall, SmoothstepV(VecSub(height, y), 1.5f, 4.0f));
}

// raw analytic field: terrain heightfield + rock erosion + 3D carve + caves, no bedrock floor, no sculpt. the
// floor is a min applied by the callers as their final step so sculpt can never defeat it.
static f32 RawAt(f32 x, f32 y, f32 z)
{
    v128f wx = VecSet1(x), wy = VecSet1(y), wz = VecSet1(z);
    TDBiome biome;
    v128f height = ElevationV(wx, wz, &biome);
    v128f islandFade = TD_IslandFadeV(wx, wz);
    v128f sdf = VecFmadd(CarveV(wx, wy, wz), Vec1Minus(islandFade), VecSub(wy, height));
    if (Absf32(y - VecGetX(height)) < TD_ROCK_REACH + TERRAIN_SDF_CLAMP)
    {
        // heights 1 m to either side give the slope
        ALIGNSIMD f32 h[4];
        VecStore(h, TD_HeightV(VecSetR(x - 1.0f, x + 1.0f, x, x), VecSetR(z, z, z - 1.0f, z + 1.0f)));
        TDRock rock = RockColumnV(wx, wz, height, VecSet1((h[1] - h[0]) * 0.5f), VecSet1((h[3] - h[2]) * 0.5f), &biome);
        sdf = VecAdd(sdf, RockShapeV(wy, &rock));
    }
    TDCave cave = CaveColumnV(wx, wz);
    return VecGetX(VecMax(sdf, CaveV(wx, wy, wz, height, &cave)));
}

// RawAt of four points at once
static v128f RawAtV(v128f x, v128f y, v128f z)
{
    TDBiome biome;
    v128f height = ElevationV(x, z, &biome);
    v128f sdf = VecFmadd(CarveV(x, y, z), Vec1Minus(TD_IslandFadeV(x, z)), VecSub(y, height));
    v128f eroded = VecCmpLt(VecFabs(VecSub(y, height)), VecSet1(TD_ROCK_REACH + TERRAIN_SDF_CLAMP));
    TDCave column = CaveColumnV(x, z);
    v128f cave = CaveV(x, y, z, height, &column);
    if (!VecMovemask(eroded)) return VecMax(sdf, cave);

    // heights 1 m to either side give the slope
    v128f dx = VecMulf(VecSub(TD_HeightV(VecAddf(x, 1.0f), z), TD_HeightV(VecSubf(x, 1.0f), z)), 0.5f);
    v128f dz = VecMulf(VecSub(TD_HeightV(x, VecAddf(z, 1.0f)), TD_HeightV(x, VecSubf(z, 1.0f))), 0.5f);
    TDRock rock = RockColumnV(x, z, height, dx, dz, &biome);
    return VecMax(VecAdd(sdf, VecSelect(VecZero(), RockShapeV(y, &rock), eroded)), cave);
}

//------------------------------------------------------------------------
// ore deposits

// ore is in veins all through the ground under the ground line, found by one 3D noise. a deposit (Terrain_MineOfCell)
// is a column where the veins are of its ore and thicker, the rocks standing over it show where
#define TD_ORE_DEPTH      1.5f   // meters under the ground line before any ore
#define TD_ORE_DEPTH_FADE 1.0f
#define TD_ORE_FREQ       (1.0f / 9.0f) // of the noise, one over the size of a vein in meters
#define TD_ORE_LEVEL      0.42f  // noise above this is ore, less gives more
#define TD_ORE_LEVEL_MINE 0.22f  // the same in a deposit

bool Terrain_MineOfCell(s32 cellX, s32 cellZ, TerrainMine* out)
{
    u32 hash = WangHash(td_Params.seed ^ 0x3114E5u);
    hash = WangHash(hash ^ (u32)cellX * 73856093u);
    hash = WangHash(hash ^ (u32)cellZ * 19349663u);
    f32 radius = 8.0f + NextFloat01(WangHash(hash ^ 1u)) * (TERRAIN_MINE_RADIUS - 8.0f);
    f32 room = TERRAIN_MINE_CELL - 2.0f * TERRAIN_MINE_RADIUS;
    f32 x = (f32)cellX * TERRAIN_MINE_CELL + TERRAIN_MINE_RADIUS + NextFloat01(WangHash(hash ^ 2u)) * room;
    f32 z = (f32)cellZ * TERRAIN_MINE_CELL + TERRAIN_MINE_RADIUS + NextFloat01(WangHash(hash ^ 3u)) * room;
    TDBiome biome = TD_BiomeV(VecSet1(x), VecSet1(z));
    f32 desert = VecGetX(biome.desert), mountain = VecGetX(biome.mountain);
    bool high = mountain >= 0.5f, dry = desert >= 0.5f;
    if (NextFloat01(WangHash(hash ^ 4u)) >= (high ? 0.75f : 0.45f)) return false;

    // chance of coal, copper, tin, the rest is iron
    static const f32 chances[3][3] = {
        { 0.55f, 0.35f, 0.10f }, // green
        { 0.00f, 0.40f, 0.60f }, // desert
        { 0.20f, 0.20f, 0.00f }  // mountain
    };
    u32 region = high ? 2u : (u32)dry;
    f32 roll = NextFloat01(WangHash(hash ^ 5u));
    u32 ore = RockOre_Coal;
    while (ore < RockOre_Iron && roll >= chances[region][ore - RockOre_Coal]) roll -= chances[region][ore++ - RockOre_Coal];
    if (ore == RockOre_Iron && !high) ore = RockOre_Copper; // rounding of the sums
    *out = (TerrainMine){ x, z, radius, ore };
    return true;
}

v128f VCALL TD_OreV(v128f x, v128f y, v128f z, v128f depth, v128u* ores)
{
    *ores = VeciZero();
    v128f deep = VecClamp01(VecMulf(VecSubf(depth, TD_ORE_DEPTH), 1.0f / TD_ORE_DEPTH_FADE));
    if (!VecMovemask(VecCmpGt(deep, VecZero()))) return VecZero();

    Vec3W p = Vec3WFromV(VecMulf(x, TD_ORE_FREQ), VecMulf(y, TD_ORE_FREQ), VecMulf(z, TD_ORE_FREQ));
    v128f noise = Perlin3(p, VeciSet1(td_Params.seed ^ 0x0E5u));
    if (!VecMovemask(VecCmpGt(noise, VecSet1(TD_ORE_LEVEL_MINE)))) return VecZero();

    ALIGNSIMD f32 px[4], pz[4];
    VecStore(px, x);
    VecStore(pz, z);

    // the deposit of each point's square, points that share one look it up once
    ALIGNSIMD f32 mineX[4] = { 0 }, mineZ[4] = { 0 }, radius[4] = { 0 };
    ALIGNSIMD u32 mineOre[4] = { 0 };
    TerrainMine mine = { 0 };
    s32 lastX = INT32_MIN, lastZ = INT32_MIN;
    bool has = false;
    for (u32 i = 0; i < 4u; i++)
    {
        s32 cellX = (s32)Floorf32(px[i] / TERRAIN_MINE_CELL), cellZ = (s32)Floorf32(pz[i] / TERRAIN_MINE_CELL);
        if (cellX != lastX || cellZ != lastZ) has = Terrain_MineOfCell(cellX, cellZ, &mine);
        lastX = cellX; lastZ = cellZ;
        if (!has) continue;
        mineX[i] = mine.x; mineZ[i] = mine.z; radius[i] = mine.radius; mineOre[i] = mine.ore;
    }
    v128f dx = VecSub(x, VecLoad(mineX));
    v128f dz = VecSub(z, VecLoad(mineZ));
    v128f inMine = VecCmpLt(VecFmadd(dx, dx, VecMul(dz, dz)), VecMul(VecLoad(radius), VecLoad(radius)));

    v128f level = VecSelect(VecSet1(TD_ORE_LEVEL), VecSet1(TD_ORE_LEVEL_MINE), inMine);
    v128f amount = VecMul(VecClamp01(VecMulf(VecSub(noise, level), 1.0f / 0.1f)), deep);
    u32 mask = (u32)VecMovemask(VecCmpGt(amount, VecZero()));
    if (!mask) return VecZero();

    // elsewhere every ore is found, blocks of the ground have one each
    iVec2W cell = ToiVec2W(Floor2W((Vec2W){ VecMulf(x, 1.0f / 24.0f), VecMulf(z, 1.0f / 24.0f) }));
    iVec2W level3 = ToiVec2W(Floor2W((Vec2W){ VecMulf(y, 1.0f / 16.0f), VecZero() }));
    v128u hash = HashFinish(HashPartial(HashKey(cell.x), VeciSet1(td_Params.seed ^ 0x0E51u)), HashKey(cell.y));
    ALIGNSIMD f32 roll[4];
    VecStore(roll, HashToF01(HashKey(VeciAdd(hash, level3.x))));

    ALIGNSIMD u32 kind[4] = { 0 };
    u32 inside = (u32)VecMovemask(inMine);
    for (u32 i = 0; i < 4u; i++)
    {
        if (!(mask & (1u << i))) continue;
        u32 any = RockOre_Coal + (roll[i] > 0.34f) + (roll[i] > 0.60f) + (roll[i] > 0.77f);
        kind[i] = inside & (1u << i) ? mineOre[i] : any;
    }
    *ores = VeciLoad(kind);
    return amount;
}

v128f VCALL Terrain_OreAt(v128f x, v128f y, v128f z, v128u* ores)
{
    return TD_OreV(x, y, z, VecSub(TD_HeightV(x, z), y), ores);
}

f32 TD_At(f32 x, f32 y, f32 z)
{
    f32 density = RawAt(x, y, z);
    // sculpt edits raise/lower the field so raycasts follow the sculpted terrain, added
    // BEFORE the floor min so a dig can never punch through the bedrock (floor always wins).
    // skip the map probe when nothing is edited.
    if (TerrainEdit_NumChunks() != 0u)
        density += TerrainEdit_DeltaAt((s32)Floorf32(x + 0.5f), (s32)Floorf32(y + 0.5f), (s32)Floorf32(z + 0.5f));
    return Minf32(density, y - TERRAIN_BEDROCK_SURFACE_Y);
}

bool TD_CaveFloor(f32 x, f32 z, float3* outFloor)
{
    if (td_Params.caveRadius <= 0.0f) return false;
    v128f wx = VecSet1(x), wz = VecSet1(z);
    TDCave column = CaveColumnV(wx, wz);
    if (VecGetX(column.radius) < 2.0f) return false; // too narrow at its best
    v128f height = TD_HeightV(wx, wz);
    for (f32 y = VecGetX(height) - 8.0f; y > TERRAIN_BEDROCK_SURFACE_Y; y -= 1.0f)
    {
        if (VecGetX(CaveV(wx, VecSet1(y), wz, height, &column)) < 1.8f) continue;
        f32 floor;
        if (TD_At(x, y, z) <= 0.0f || !TD_GroundHeight(x, z, y, 20.0f, &floor)) continue;
        if (TD_At(x, floor + 1.0f, z) <= 0.0f || TD_At(x, floor + 2.6f, z) <= 0.0f) continue;
        *outFloor = (float3){ x, floor, z };
        return true;
    }
    return false;
}

// TD_At of the four lattice corners around a column in one SIMD pass, lanes x0z0, x1z0, x0z1, x1z1. everything that
// does not change with y is made once
typedef struct TDColumn_
{
    v128f x, z, height, land;
    TDRock rock;
    TDCave cave;
    s32 ix, iz;
} TDColumn;

static TDColumn ColumnBegin(f32 x, f32 z)
{
    TDColumn c;
    c.ix = (s32)Floorf32(x);
    c.iz = (s32)Floorf32(z);
    f32 x0 = (f32)c.ix, z0 = (f32)c.iz;
    c.x = VecSetR(x0, x0 + 1.0f, x0, x0 + 1.0f);
    c.z = VecSetR(z0, z0, z0 + 1.0f, z0 + 1.0f);
    TDBiome biome;
    c.height = ElevationV(c.x, c.z, &biome);
    c.land = Vec1Minus(TD_IslandFadeV(c.x, c.z));
    // heights 1 m to either side give the slope
    v128f dx = VecMulf(VecSub(TD_HeightV(VecAddf(c.x, 1.0f), c.z), TD_HeightV(VecSubf(c.x, 1.0f), c.z)), 0.5f);
    v128f dz = VecMulf(VecSub(TD_HeightV(c.x, VecAddf(c.z, 1.0f)), TD_HeightV(c.x, VecSubf(c.z, 1.0f))), 0.5f);
    c.rock = RockColumnV(c.x, c.z, c.height, dx, dz, &biome);
    c.cave = CaveColumnV(c.x, c.z);
    return c;
}

// the column's field at lattice level y, bilinear at fx, fz. clamped: the value the mesher sees, which places the
// surface. out: the unclamped one, the distance a march may skip by
static f32 ColumnAt(const TDColumn* c, s32 y, f32 fx, f32 fz, f32* clamped)
{
    v128f wy = VecSet1((f32)y);
    v128f sdf = VecFmadd(CarveV(c->x, wy, c->z), c->land, VecSub(wy, c->height));

    v128f eroded = VecCmpLt(VecFabs(VecSub(wy, c->height)), VecSet1(TD_ROCK_REACH + TERRAIN_SDF_CLAMP));
    sdf = VecAdd(sdf, VecSelect(VecZero(), RockShapeV(wy, &c->rock), eroded));
    sdf = VecMax(sdf, CaveV(c->x, wy, c->z, c->height, &c->cave));
    ALIGNSIMD f32 v[4];
    VecStore(v, sdf);

    f32 raw[4], cut[4];
    for (u32 i = 0; i < 4u; i++)
    {
        f32 value = v[i];
        if (TerrainEdit_NumChunks() != 0u)
            value += TerrainEdit_DeltaAt(c->ix + (s32)(i & 1u), y, c->iz + (s32)(i >> 1u));
        raw[i] = Minf32(value, (f32)y - TERRAIN_BEDROCK_SURFACE_Y);
        cut[i] = Clampf32(raw[i], -TERRAIN_SDF_CLAMP, TERRAIN_SDF_CLAMP);
    }
    *clamped = Lerpf32(Lerpf32(cut[0], cut[2], fz), Lerpf32(cut[1], cut[3], fz), fx);
    return Lerpf32(Lerpf32(raw[0], raw[2], fz), Lerpf32(raw[1], raw[3], fz), fx);
}

bool TD_GroundHeight(f32 x, f32 z, f32 startY, f32 depth, f32* outY)
{
    TDColumn column = ColumnBegin(x, z);
    f32 fx = x - (f32)column.ix, fz = z - (f32)column.iz;
    s32 level = (s32)Floorf32(startY) + 1;
    s32 bottom = level - (s32)depth - 1;

    f32 above;
    f32 distance = ColumnAt(&column, level, fx, fz, &above);
    if (above < 0.0f) return false; // buried

    s32 step = 1;
    while (level > bottom)
    {
        f32 below;
        f32 next = ColumnAt(&column, level - step, fx, fz, &below);
        if (below < 0.0f)
        {
            if (step > 1) { step = 1; continue; } // walk up to the crossing, it is linear between two levels
            *outY = (f32)(level - 1) + below / (below - above);
            return true;
        }
        level -= step;
        above = below;
        distance = next;
        step = Maxs32((s32)(distance * 0.5f), 1); // far above the ground: skip, as the ray marches do
    }
    return false;
}

// trilinear read of a chunk's cached density grid at a chunk local point, in meters of sdf
// (positive is air). much cheaper than TD_At, which evaluates the noise field
f32 TD_SampleDensity(const s8* density, float3 localPos)
{
    const s32 strideY = T_SAMPLES_AXIS;
    const s32 strideX = T_SAMPLES_AXIS * T_SAMPLES_AXIS;
    f32 px = Clampf32(localPos.x, 0.0f, (f32)T_CHUNK_CELLS);
    f32 py = Clampf32(localPos.y, 0.0f, (f32)T_CHUNK_CELLS);
    f32 pz = Clampf32(localPos.z, 0.0f, (f32)T_CHUNK_CELLS);
    s32 ix = (s32)px, iy = (s32)py, iz = (s32)pz;
    f32 fx = px - (f32)ix, fy = py - (f32)iy, fz = pz - (f32)iz;
    // sample (1,1,1) is chunk corner (0,0,0), see tBuildDensity
    const s8* lo = density + (ix + 1) * strideX + (iy + 1) * strideY + (iz + 1);
    const s8* hi = lo + strideY;
    f32 bottom = Lerpf32(Lerpf32(lo[0], lo[1], fz), Lerpf32(lo[strideX], lo[strideX + 1], fz), fx);
    f32 top    = Lerpf32(Lerpf32(hi[0], hi[1], fz), Lerpf32(hi[strideX], hi[strideX + 1], fz), fx);
    return Lerpf32(bottom, top, fy) * T_SDF_DECODE;
}

// topmost air to solid crossing of a chunk's cached density column at a chunk local point
// (x,z in 0..T_CHUNK_CELLS). false when the column is buried or the surface is not in this
// chunk. density is linear in y between two levels, so 1 m steps cannot skip a crossing
bool TD_ColumnFloor(const s8* density, f32 x, f32 z, f32 fromY, f32* outY)
{
    const s32 strideY = T_SAMPLES_AXIS;
    const s32 strideX = T_SAMPLES_AXIS * T_SAMPLES_AXIS;
    s32 ix = (s32)x, iz = (s32)z;
    f32 fx = x - (f32)ix, fz = z - (f32)iz;
    const s8* level = density + (ix + 1) * strideX + (T_CHUNK_CELLS + 1) * strideY + (iz + 1);
    f32 above = Lerpf32(Lerpf32(level[0], level[1], fz), Lerpf32(level[strideX], level[strideX + 1], fz), fx);
    // unlike TD_ColumnSurface a solid top does not end it, there may be a floor under a ceiling
    for (s32 y = T_CHUNK_CELLS - 1; y >= 0; y--)
    {
        level -= strideY;
        f32 below = Lerpf32(Lerpf32(level[0], level[1], fz), Lerpf32(level[strideX], level[strideX + 1], fz), fx);
        if (below < 0.0f && above >= 0.0f)
        {
            f32 height = (f32)y + below / (below - above);
            if (height <= fromY) { *outY = height; return true; }
        }
        above = below;
    }
    return false;
}

bool TD_ColumnSurface(const s8* density, f32 x, f32 z, f32* outY, float3* outNormal)
{
    const s32 strideY = T_SAMPLES_AXIS;
    const s32 strideX = T_SAMPLES_AXIS * T_SAMPLES_AXIS;
    s32 ix = (s32)x, iz = (s32)z;
    f32 fx = x - (f32)ix, fz = z - (f32)iz;
    // sample (1,1,1) is chunk corner (0,0,0), see tBuildDensity
    const s8* level = density + (ix + 1) * strideX + (T_CHUNK_CELLS + 1) * strideY + (iz + 1);
    // the four corners of the level above, named a<x><z>, each sample is read once
    f32 a00 = level[0], a01 = level[1], a10 = level[strideX], a11 = level[strideX + 1];
    f32 above = Lerpf32(Lerpf32(a00, a01, fz), Lerpf32(a10, a11, fz), fx);
    if (above < 0.0f) return false; // positive is air

    for (s32 y = T_CHUNK_CELLS - 1; y >= 0; y--)
    {
        level -= strideY;
        f32 b00 = level[0], b01 = level[1], b10 = level[strideX], b11 = level[strideX + 1];
        f32 below = Lerpf32(Lerpf32(b00, b01, fz), Lerpf32(b10, b11, fz), fx);
        if (below < 0.0f)
        {
            f32 t = below / (below - above);
            f32 dx = Lerpf32(Lerpf32(b10 - b00, b11 - b01, fz), Lerpf32(a10 - a00, a11 - a01, fz), t);
            f32 dz = Lerpf32(Lerpf32(b01 - b00, b11 - b10, fx), Lerpf32(a01 - a00, a11 - a10, fx), t);
            *outY = (f32)y + t;
            *outNormal = F3NormSafe((float3){ dx, above - below, dz });
            return true;
        }
        above = below;
        a00 = b00; a01 = b01; a10 = b10; a11 = b11;
    }
    return false;
}

bool TD_SurfaceReach(f32* outReach)
{
    *outReach = TD_CarveReach(td_Params.carveAmplitude) + TD_ROCK_REACH + 8.0f; // the ground between the sampled corners
    return !td_Params.island; // the sea is above the ground line
}

void TD_GetYRange(f32* outMin, f32* outMax)
{
    // Ported algorithm maps density 0.04..1.0 through the original y formula.
    f32 minElev = ((0.04f * 255.0f - 7.0f) * 0.3333333f + 9.666667f);
    f32 maxElev = ((1.00f * 255.0f - 7.0f) * 0.3333333f + 9.666667f);
    // biome cells scale the hills, mountains have their own peaks
    minElev = TD_DESERT_FLOOR + (minElev - TD_DESERT_FLOOR) * T_BIOME_AMP_MAX;
    maxElev = TD_DESERT_FLOOR + (maxElev - TD_DESERT_FLOOR) * T_BIOME_AMP_MAX;
    maxElev = Maxf32(maxElev, TD_MOUNTAIN_MIN + TD_MOUNTAIN_RISE * T_BIOME_AMP_MAX);
    if (td_Params.island) maxElev *= 1.0f + TD_CENTER_GAIN; // center peaks are the tallest
    f32 carveReach = TD_CarveReach(td_Params.carveAmplitude);
    f32 lo = td_Params.baseHeight + minElev - carveReach - TD_ROCK_REACH - 2.0f;
    f32 hi = td_Params.baseHeight + maxElev + carveReach + TD_ROCK_REACH + 2.0f;
    // stream a chunk past the bedrock floor so the solid floor itself always meshes
    lo = Minf32(lo, TERRAIN_BEDROCK_Y - (f32)T_CHUNK_CELLS);
    if (td_Params.island)
    {
        lo = Minf32(lo, td_Params.seaLevel - carveReach - 2.0f);
        hi = Maxf32(hi, td_Params.seaLevel + 2.0f);
    }
    *outMin = lo;
    *outMax = hi;
}

// quantize a signed distance in meters to s8. the scale is world fixed so a coarse
// sample bit-matches the fine sample at the same position (see TERRAIN_SDF_CLAMP)
static s8 TD_Quantize(f32 sdf)
{
    f32 q = Clampf32(sdf * T_SDF_ENCODE, -127.0f, 127.0f);
    s32 v = (s32)(q >= 0.0f ? q + 0.5f : q - 0.5f);
    return v == 0 ? (s8)Signf(q) : (s8)v;
}

void TD_SampleChunk(s32 cx, s32 cy, s32 cz, s8* out)
{
    const f32 voxel = T_VOXEL_SIZE;
    const f32 ox = (f32)cx * (T_CHUNK_CELLS * voxel);
    const f32 oy = (f32)cy * (T_CHUNK_CELLS * voxel);
    const f32 oz = (f32)cz * (T_CHUNK_CELLS * voxel);
    const f32 carveSkip = TERRAIN_SDF_CLAMP + TD_CarveReach(td_Params.carveAmplitude) + TD_ROCK_REACH;

    // the heightfield part only depends on the column, evaluate it once per (x,z). one extra column on every
    // side for the slope
    enum { Pad = T_SAMPLES_AXIS + 2 };
    f32 padded[Pad * Pad], desert[Pad * Pad], mountain[Pad * Pad];
    for (s32 z = 0; z < Pad; z++)
    for (s32 x = 0; x < Pad; x += 4)
    {
        v128f wx = VecAdd(VecSet1(ox + (f32)(x - 2) * voxel), VecMulf(Vec0123(), voxel));
        v128f wz = VecSet1(oz + (f32)(z - 2) * voxel);
        TDBiome biome;
        ALIGNSIMD f32 h[4], d[4], m[4];
        VecStore(h, ElevationV(wx, wz, &biome));
        VecStore(d, biome.desert);
        VecStore(m, biome.mountain);
        u32 n = Minu32(4u, (u32)(Pad - x));
        for (u32 i = 0; i < n; i++)
        {
            padded[z * Pad + x + i] = h[i];
            desert[z * Pad + x + i] = d[i];
            mountain[z * Pad + x + i] = m[i];
        }
    }

    f32 heights[T_SAMPLES_AXIS * T_SAMPLES_AXIS];
    f32 amount[T_SAMPLES_AXIS * T_SAMPLES_AXIS];
    f32 line[T_SAMPLES_AXIS * T_SAMPLES_AXIS];
    f32 gully[T_SAMPLES_AXIS * T_SAMPLES_AXIS];
    f32 caveRadius[T_SAMPLES_AXIS * T_SAMPLES_AXIS];
    f32 caveCover[T_SAMPLES_AXIS * T_SAMPLES_AXIS];
    f32 caveRoom[T_SAMPLES_AXIS * T_SAMPLES_AXIS];
    f32 cavePillar[T_SAMPLES_AXIS * T_SAMPLES_AXIS];
    for (s32 z = 0; z < T_SAMPLES_AXIS; z++)
    for (s32 x = 0; x < T_SAMPLES_AXIS; x += 4)
    {
        u32 n = Minu32(4u, (u32)(T_SAMPLES_AXIS - x));
        ALIGNSIMD f32 h[4] = {0}, dx[4] = {0}, dz[4] = {0}, d[4] = {0}, m[4] = {0};
        for (u32 k = 0; k < n; k++)
        {
            s32 i = (z + 1) * Pad + x + (s32)k + 1;
            h[k] = padded[i];
            dx[k] = (padded[i + 1] - padded[i - 1]) * (0.5f / voxel);
            dz[k] = (padded[i + Pad] - padded[i - Pad]) * (0.5f / voxel);
            d[k] = desert[i];
            m[k] = mountain[i];
        }
        TDBiome biome = { VecLoad(d), VecLoad(m) };
        v128f wx = VecAdd(VecSet1(ox + (f32)(x - 1) * voxel), VecMulf(Vec0123(), voxel));
        v128f wz = VecSet1(oz + (f32)(z - 1) * voxel);
        TDRock rock = RockColumnV(wx, wz, VecLoad(h), VecLoad(dx), VecLoad(dz), &biome);
        TDCave cave = CaveColumnV(wx, wz);
        ALIGNSIMD f32 a[4], l[4], g[4], r[4], c[4], o[4], q[4];
        VecStore(o, cave.room);
        VecStore(q, cave.pillar);
        VecStore(r, cave.radius);
        VecStore(c, cave.cover);
        VecStore(a, rock.amount);
        VecStore(l, rock.line);
        VecStore(g, rock.gully);
        for (u32 k = 0; k < n; k++)
        {
            u32 column = (u32)(z * T_SAMPLES_AXIS + x) + k;
            heights[column] = h[k];
            amount[column] = a[k];
            line[column] = l[k];
            gully[column] = g[k];
            caveRadius[column] = r[k];
            caveCover[column] = c[k];
            caveRoom[column] = o[k];
            cavePillar[column] = q[k];
        }
    }

    s8* dst = out;
    for (s32 z = 0; z < T_SAMPLES_AXIS; z++)
    for (s32 y = 0; y < T_SAMPLES_AXIS; y++)
    for (s32 x = 0; x < T_SAMPLES_AXIS; x += 4)
    {
        v128f wx = VecAdd(VecSet1(ox + (f32)(x - 1) * voxel), VecMulf(Vec0123(), voxel));
        v128f wy = VecSet1(oy + (f32)(y - 1) * voxel);
        v128f wz = VecSet1(oz + (f32)(z - 1) * voxel);
        ALIGNSIMD f32 h[4] = {0}, a[4] = {0}, l[4] = {0}, g[4] = {0}, c[4] = {0}, o[4] = {0}, q[4] = {0};
        ALIGNSIMD f32 r[4] = { -TERRAIN_SDF_CLAMP, -TERRAIN_SDF_CLAMP, -TERRAIN_SDF_CLAMP, -TERRAIN_SDF_CLAMP };
        u32 n = Minu32(4u, (u32)(T_SAMPLES_AXIS - x));
        for (u32 i = 0; i < n; i++)
        {
            h[i] = heights[z * T_SAMPLES_AXIS + x + i];
            a[i] = amount[z * T_SAMPLES_AXIS + x + i];
            l[i] = line[z * T_SAMPLES_AXIS + x + i];
            g[i] = gully[z * T_SAMPLES_AXIS + x + i];
            r[i] = caveRadius[z * T_SAMPLES_AXIS + x + i];
            c[i] = caveCover[z * T_SAMPLES_AXIS + x + i];
            o[i] = caveRoom[z * T_SAMPLES_AXIS + x + i];
            q[i] = cavePillar[z * T_SAMPLES_AXIS + x + i];
        }
        v128f sdf = VecSub(wy, VecLoad(h));
        // the carve term only matters near the surface, skip the 3D noise when the
        // column distance alone saturates the s8 range
        v128f carveMask = VecAnd(VecCmpGt(sdf, VecSet1(-carveSkip)), VecCmpLt(sdf, VecSet1(carveSkip)));
        if (VecMovemask(carveMask))
        {
            v128f carve = VecMul(CarveV(wx, wy, wz), VecSub(VecOne(), TD_IslandFadeV(wx, wz)));
            TDRock rock = { VecLoad(a), VecLoad(l), VecLoad(g) };
            carve = VecAdd(carve, RockShapeV(wy, &rock));
            sdf = VecAdd(sdf, VecSelect(VecZero(), carve, carveMask));
        }
        if (VecMovemask(VecCmpLt(sdf, VecSet1(TERRAIN_SDF_CLAMP)))) // not only air
        {
            TDCave cave = { VecLoad(r), VecLoad(c), VecLoad(o), VecLoad(q) };
            sdf = VecMax(sdf, CaveV(wx, wy, wz, VecLoad(h), &cave));
        }
        f32 s[4];
        VecStore(s, sdf);
        for (u32 i = 0; i < n; i++) *dst++ = TD_Quantize(s[i]);
    }

    TerrainEdit_OverlayChunk(cx, cy, cz, out);

    // bedrock floor, applied last so sculpt can never dig through it. each y-plane clamps
    // its samples toward solid by the quantized (worldY - floor): above the floor that
    // threshold saturates to +127 and the min is a no-op, below it drives samples solid.
    for (s32 y = 0; y < T_SAMPLES_AXIS; y++)
    {
        s32 floorQ = TD_Quantize(oy + (f32)(y - 1) * voxel - TERRAIN_BEDROCK_SURFACE_Y);
        for (s32 z = 0; z < T_SAMPLES_AXIS; z++)
        for (s32 x = 0; x < T_SAMPLES_AXIS; x++)
        {
            s8* p = &out[(z * T_SAMPLES_AXIS + y) * T_SAMPLES_AXIS + x];
            *p = (s8)Mins32(*p, floorQ);
        }
    }
}
