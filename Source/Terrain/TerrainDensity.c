// procedural density field for the terrain: a 2D fbm carved by a 3D
// noise term so overhangs and caves exist (the transvoxel mesher is fully 3D). pure
// functions of world position and the active gen params, safe to call from worker
// threads: params only change while in flight jobs are already condemned 
// see (Terrain_ApplyGenParams).
#include "TerrainInternal.h"
#include "Include/Terrain.h"
#include "Include/Random.h"
#include "Math/Noise.h"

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
// seed turns into a large noise domain offset, world coords stay near the origin
// so the s8 quantization and chunk keys are unaffected

static f32 td_SeedOffsetX, td_SeedOffsetZ;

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

    Vec2W qc = Vec2WMulf(pos, 0.01f);
    Vec2W pc = (Vec2W) {
        VecFmadd(Perlin2(qc, VeciSplatY(s4)), VecSet1(14.0f), pos.x),
        VecFmadd(Perlin2(qc, VeciSplatX(s4)), VecSet1(14.0f), pos.y)
    };

    v128f inland = SmoothstepV(Perlin2(Vec2WMulf(pc, 0.016f), VeciSplatX(s5)), -0.3f, 0.4f);
    v128f ridgeLine = Vec1Minus(VecFabs(Perlin2(Vec2WMulf(pc, 0.011f), VeciSplatY(s5))));
    v128f chain = VecMul(SmoothstepV(ridgeLine, 0.72f, 0.94f), inland);

    Vec2W q = Vec2WMulf(pos, 0.025f);
    pos.x = VecFmadd(Perlin2(q, VeciSplatX(s4)), VecSet1(3.5f), pos.x);
    pos.y = VecFmadd(Perlin2(q, VeciSplatY(s4)), VecSet1(3.5f), pos.y);

    v128f r    = Perlin2(Vec2WMulf(pos, 0.035f), VeciSplatZ(s4));
    v128f t    = VecMul(SmoothstepV(r, -0.4f, 0.0f), inland);
    v128f mask = VecMul(SmoothstepV(r, -0.4f, 0.3f), chain);

    v128f fine  = VecFmadd(Perlin2(Vec2WMulf(pos, 0.25f), VeciSplatX(s4)), VecSet1(0.4f), VecSet1(0.6f));
    v128f plain = VecFmadd(Perlin2(Vec2WMulf(pos, 0.07f), VeciSplatY(s4)), VecSet1(0.275f), VecSet1(0.275f));
    v128f peaks = Ridge(Perlin2FBM(Vec2WMulf(pos, 0.08f), 2, 0.5f, 2.0f, VeciGetZ(s5)));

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
    v128f desert, mountain, ash; // 0 or 1
    v128f frequency, height;     // terrain multipliers of the cell
} BiomeCell;

static void BiomeCellsV(v128f x, v128f z, BiomeCell cells[TD_CELLS])
{
    const u32 seed = td_Params.seed ^ 0xB103E5u;
    Vec2W wp = (Vec2W){ VecMulf(x, 1.0f / 90.0f), VecMulf(z, 1.0f / 90.0f) };
    v128f gx = VecFmadd(Perlin2(wp, VeciSet1(seed)), VecSet1(T_BIOME_WARP), x);
    v128f gz = VecFmadd(Perlin2(wp, VeciSet1(seed + 1u)), VecSet1(T_BIOME_WARP), z);
    gx = VecMulf(gx, 1.0f / T_BIOME_CELL);
    gz = VecMulf(gz, 1.0f / T_BIOME_CELL);
    Vec2W base = Floor2W((Vec2W){ VecAddf(gx, 0.5f), VecAddf(gz, 0.5f) });

    v128f distance[TD_CELLS];
    v128f nearest = VecSet1(1.0e9f);
    for (s32 k = 0; k < TD_CELLS; k++)
    {
        v128f cx = VecAddf(base.x, (f32)(k % 3 - 1));
        v128f cz = VecAddf(base.y, (f32)(k / 3 - 1));
        iVec2W c = ToiVec2W((Vec2W){ cx, cz });
        v128u h0 = HashFinish(HashPartial(HashKey(c.x), VeciSet1(seed)), HashKey(c.y));
        v128u h1 = HashKey(VeciAddi(h0, 1));
        v128u h2 = HashKey(VeciAddi(h0, 2));
        v128u h3 = HashKey(VeciAddi(h0, 3));
        v128u h4 = HashKey(VeciAddi(h0, 4));
        v128u h5 = HashKey(VeciAddi(h0, 5));
        // the cell the player starts in is temperate and centered on the origin
        v128f origin = VecAnd(VecCmpEq(cx, VecZero()), VecCmpEq(cz, VecZero()));

        v128f px = VecFmadd(VecSubf(HashToF01(h0), 0.5f), VecSet1(TD_CELL_JITTER), cx);
        v128f pz = VecFmadd(VecSubf(HashToF01(h1), 0.5f), VecSet1(TD_CELL_JITTER), cz);
        v128f dx = VecSub(VecSelect(px, VecZero(), origin), gx);
        v128f dz = VecSub(VecSelect(pz, VecZero(), origin), gz);
        distance[k] = VecMulf(VecSqrt(VecAdd(VecMul(dx, dx), VecMul(dz, dz))), T_BIOME_CELL);
        nearest = VecMin(nearest, distance[k]);

        v128f kind = VecSelect(HashToF01(h2), VecZero(), origin);
        BiomeCell* cell = &cells[k];
        cell->mountain = VecSelect(VecZero(), VecOne(), VecCmpGt(kind, VecSet1(TD_CHANCE_MOUNT)));
        cell->desert = VecMul(VecSelect(VecZero(), VecOne(), VecCmpGt(kind, VecSet1(TD_CHANCE_DESERT))), Vec1Minus(cell->mountain));
        v128f temperate = VecMul(Vec1Minus(cell->desert), Vec1Minus(cell->mountain));
        cell->ash = VecMul(temperate, VecSelect(VecZero(), VecOne(), VecCmpGt(HashToF01(h3), VecSet1(0.5f))));
        cell->frequency = VecFmadd(HashToF01(h4), VecSet1(0.6f), VecSet1(0.75f));
        cell->height = VecFmadd(HashToF01(h5), VecSet1(T_BIOME_AMP_MAX - 0.7f), VecSet1(0.7f));
    }

    v128f total = VecZero();
    for (s32 k = 0; k < TD_CELLS; k++)
    {
        v128f w = VecMax(VecSub(VecSet1(T_BIOME_BLEND), VecSub(distance[k], nearest)), VecZero());
        cells[k].weight = VecMul(w, w);
        total = VecAdd(total, cells[k].weight);
    }
    for (s32 k = 0; k < TD_CELLS; k++)
        cells[k].weight = VecDiv(cells[k].weight, total);
}

TDBiome TD_BiomeV(v128f x, v128f z)
{
    BiomeCell cells[TD_CELLS];
    BiomeCellsV(x, z, cells);
    TDBiome biome = { VecZero(), VecZero(), VecZero() };
    for (s32 k = 0; k < TD_CELLS; k++)
    {
        biome.desert   = VecFmadd(cells[k].weight, cells[k].desert, biome.desert);
        biome.mountain = VecFmadd(cells[k].weight, cells[k].mountain, biome.mountain);
        biome.ash      = VecFmadd(cells[k].weight, cells[k].ash, biome.ash);
    }
    return biome;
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
    v128f layer1 = VecFmadd(Value2(Vec2WMulf(p, 0.2f), VeciSet1(seed)), VecSet1(2.0f), VecSet1(-0.5f));
    layer1 = SmoothstepV(layer1, 0.0f, 1.05f);
    // triangle wave of the noise gives the sharp dune ridges
    v128f n = Value2(Vec2WMulf(p, 0.275f), VeciSet1(seed + 1u));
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
#define TD_MOUNTAIN_MIN     35.0f // lowest mountain ground above baseHeight
#define TD_MOUNTAIN_RISE    40.0f // from that floor to the tallest summits, scaled by the cell
#define TD_MOUNTAIN_SPREAD  0.05f // noise frequency: smaller = wider and gentler mountains
static v128f MountainElevationV(v128f x, v128f z, v128f frequency, v128f height)
{
    const u32 seed = td_Params.seed ^ 0x40C7u;
    const f32 f = td_Params.landFreq * 0.1f * TD_MOUNTAIN_SPREAD;
    Vec2W pos = (Vec2W) {
        VecMul(VecMulf(VecAddf(x, td_Params.offsetX), f), frequency),
        VecMul(VecMulf(VecAddf(z, td_Params.offsetZ), f), frequency)
    };

    v128f hills = Perlin2FBM(pos, 4, 0.45f, 2.0f, seed);
    // most of the noise stays near zero, the smoothstep spreads it from the floor to the summits
    v128f shape = SmoothstepV(hills, -0.6f, 0.7f);
    return VecFmadd(shape, VecMulf(height, TD_MOUNTAIN_RISE), VecSet1(TD_MOUNTAIN_MIN));
}

v128f TD_HeightV(v128f x, v128f z)
{
    BiomeCell cells[TD_CELLS];
    BiomeCellsV(x, z, cells);
    v128f elev = VecZero();
    for (s32 k = 0; k < TD_CELLS; k++)
    {
        const BiomeCell* cell = &cells[k];
        if (!VecMovemask(VecCmpGt(cell->weight, VecZero()))) continue;

        v128f desert = VecMul(cell->weight, cell->desert);
        v128f mountain = VecMul(cell->weight, cell->mountain);
        v128f temperate = VecSub(cell->weight, VecAdd(desert, mountain));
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

static v128f CarveV(v128f x, v128f y, v128f z)
{
    f32 freq = td_Params.carveFreq;
    v128f nx = VecAdd(VecMulf(VecAddf(x, td_SeedOffsetX), freq), VecMulf(y, freq * 0.37f));
    v128f ny = VecAdd(VecMulf(VecAddf(y, td_SeedOffsetX), freq), VecMulf(y, freq * 0.37f));
    v128f nz = VecSub(VecMulf(VecAddf(z, td_SeedOffsetZ), freq), VecMulf(y, freq * 0.19f));
    return Perlin3FBM(Vec3WFromV(nx, ny, nz), 2, td_Params.carveAmplitude, 2.0f, td_Params.seed * 4u);
}

// raw analytic field: terrain heightfield + 3D carve, no bedrock floor, no sculpt. the
// floor is a min applied by the callers as their final step so sculpt can never defeat it.
static v128f VCALL RawV(v128f x, v128f y, v128f z)
{
    v128f islandFade = TD_IslandFadeV(x, z);
    v128f carve = VecMul(CarveV(x, y, z), Vec1Minus(islandFade));
    return VecAdd(VecSub(y, TD_HeightV(x, z)), carve);
}

f32 TD_At(f32 x, f32 y, f32 z)
{
    f32 density = VecGetX(RawV(VecSet1(x), VecSet1(y), VecSet1(z)));
    // sculpt edits raise/lower the field so raycasts follow the sculpted terrain, added
    // BEFORE the floor min so a dig can never punch through the bedrock (floor always wins).
    // skip the map probe when nothing is edited.
    if (TerrainEdit_NumChunks() != 0u)
        density += TerrainEdit_DeltaAt((s32)Floorf32(x + 0.5f), (s32)Floorf32(y + 0.5f), (s32)Floorf32(z + 0.5f));
    return Minf32(density, y - TERRAIN_BEDROCK_SURFACE_Y);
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
    f32 lo = td_Params.baseHeight + minElev - td_Params.carveAmplitude - 2.0f;
    f32 hi = td_Params.baseHeight + maxElev + td_Params.carveAmplitude + 2.0f;
    // stream a chunk past the bedrock floor so the solid floor itself always meshes
    lo = Minf32(lo, TERRAIN_BEDROCK_Y - (f32)T_CHUNK_CELLS);
    if (td_Params.island)
    {
        lo = Minf32(lo, td_Params.seaLevel - td_Params.carveAmplitude - 2.0f);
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
    const f32 carveSkip = TERRAIN_SDF_CLAMP + td_Params.carveAmplitude;

    // the heightfield part only depends on the column, evaluate it once per (x,z)
    f32 heights[T_SAMPLES_AXIS * T_SAMPLES_AXIS];
    for (s32 z = 0; z < T_SAMPLES_AXIS; z++)
    for (s32 x = 0; x < T_SAMPLES_AXIS; x += 4)
    {
        v128f wx = VecAdd(VecSet1(ox + (f32)(x - 1) * voxel), VecMulf(Vec0123(), voxel));
        v128f wz = VecSet1(oz + (f32)(z - 1) * voxel);
        f32 h[4];
        VecStore(h, TD_HeightV(wx, wz));
        u32 n = Minu32(4u, (u32)(T_SAMPLES_AXIS - x));
        for (u32 i = 0; i < n; i++) heights[z * T_SAMPLES_AXIS + x + i] = h[i];
    }

    s8* dst = out;
    for (s32 z = 0; z < T_SAMPLES_AXIS; z++)
    for (s32 y = 0; y < T_SAMPLES_AXIS; y++)
    for (s32 x = 0; x < T_SAMPLES_AXIS; x += 4)
    {
        v128f wx = VecAdd(VecSet1(ox + (f32)(x - 1) * voxel), VecMulf(Vec0123(), voxel));
        v128f wy = VecSet1(oy + (f32)(y - 1) * voxel);
        v128f wz = VecSet1(oz + (f32)(z - 1) * voxel);
        f32 h[4] = {0};
        u32 n = Minu32(4u, (u32)(T_SAMPLES_AXIS - x));
        for (u32 i = 0; i < n; i++) h[i] = heights[z * T_SAMPLES_AXIS + x + i];
        v128f sdf = VecSub(wy, VecLoad(h));
        // the carve term only matters near the surface, skip the 3D noise when the
        // column distance alone saturates the s8 range
        v128f carveMask = VecAnd(VecCmpGt(sdf, VecSet1(-carveSkip)), VecCmpLt(sdf, VecSet1(carveSkip)));
        if (VecMovemask(carveMask))
        {
            v128f carve = VecMul(CarveV(wx, wy, wz), VecSub(VecOne(), TD_IslandFadeV(wx, wz)));
            sdf = VecAdd(sdf, VecSelect(VecZero(), carve, carveMask));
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
