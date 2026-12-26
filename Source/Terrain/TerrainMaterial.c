#include "TerrainInternal.h"
#include "Include/Terrain.h"
#include "Math/Color.h"
#include "Math/Noise.h"

#define T_ROCK_LAYER  2u
#define T_SAND_LAYER  3u
#define T_SAND_TOP    2.0f
#define T_SAND_FADE   2.0f
#define T_GRASS_START 3.0f
#define T_GRASS_FADE  8.0f
// where TerrainChunk.hlsl draws rock, the middle of each of its blends
#define T_HIGH_ROCK_Y       37.0f // temperate, T_HIGH_ROCK_START .. END
#define T_DESERT_ROCK_SLOPE 0.75f // normal y below this
#define T_MOUNT_ROCK_SLOPE  0.77f

static void CalculateProceduralMaterial(Vec3W worldPos, Vec3W normal, v128f weights[4], v128f seaLevel)
{
    v128f slope = normal.y;
    v128f steepRock = Vec1Minus(VecClamp01(VecMulf(VecSubf(slope, 0.55f), 4.0f)));
    v128f highBlend = VecClamp01(VecMulf(VecSubf(VecSub(worldPos.y, TD_RockLineV(worldPos.x, worldPos.z)), 34.0f), 0.08f));
    v128f rockBlend = VecMax(steepRock, highBlend);
    v128f grassHeight = VecClamp01(VecMulf(VecSubf(VecSub(worldPos.y, seaLevel), T_GRASS_START), 1.0f / T_GRASS_FADE));
    v128f grassAmount = VecMul(Vec1Minus(rockBlend), grassHeight);
    
    M44TransposeV(
        VecMul(grassAmount, Vec1Minus(rockBlend)),
        VecMul(Vec1Minus(grassAmount), Vec1Minus(rockBlend)),
        rockBlend,
        VecZero(),
        weights
    );
}

static MaterialBlendW SelectDominantLayers(const v128f weights[4])
{
    MaterialBlendW o = {};
    for (s32 i = 0; i < 4; i++)
    {
        u32 primary = T_GRASS_LAYER;
        u32 secondary = T_DIRT_LAYER;
        const f32* w = (const f32*)&weights[i];
        for (u32 layer = T_DIRT_LAYER; layer <= T_ROCK_LAYER; layer++)
        {
            if (w[layer] > w[primary])
            {
                secondary = primary;
                primary = layer;
            }
            else if (layer != primary && w[layer] > w[secondary])
            {
                secondary = layer;
            }
        }
        f32 total = w[primary] + w[secondary];
        u32 primaryWeight = (u32)Clampf32(w[primary] / Maxf32(total, 1.0e-4f) * 255.0f + 0.5f, 0.0f, 255.0f);
        VeciSetN(&o.primary, i, primary);
        VeciSetN(&o.secondary, i, secondary);
        VeciSetN(&o.primaryWeight, i, primaryWeight);
    }
    return o; 
}

static v128u ApplyMaterialOverrides(Vec3W worldPosSoa, v128f seaLevel, MaterialBlendW* blend)
{
    v128f sandBlend = VecSub(VecAddf(seaLevel, T_SAND_TOP), worldPosSoa.y);
    sandBlend = VecClamp01(VecMulf(sandBlend, (1.0f / T_SAND_FADE)));
    // mat4x4 worldPos = M44TransposeV(worldPosSoa.x, worldPosSoa.y, worldPosSoa.z, VecZero());
    v128u isSand     = VecF32ToU32(VecCmpGt(sandBlend, VecSet1(0.002f)));
    blend->primary   = VeciBlend(blend->primary  , VeciSet1(T_SAND_LAYER), isSand); 
    blend->secondary = VeciBlend(blend->secondary, VeciSet1(T_DIRT_LAYER), isSand);
    blend->primaryWeight = VeciBlend(blend->primaryWeight, VecF32ToU32(VecMulf(sandBlend, 255.0f)), isSand);
    
    return VeciOr(VeciOr(blend->primary, VeciSll32(blend->secondary, 8)), VeciSll32(blend->primaryWeight, 16));
    // TerrainEdit_MaterialWeights(Vec3Get(worldPos.r[i]), matIndex, matWeight);
}

// the layers stay the temperate ones, the top byte adds the desert and mountain amounts (4 bits each). the
// shader interpolates them between the vertices and picks the biome textures by slope per pixel
static v128u ApplyBiomes(Vec3W worldPos, v128u materials)
{
    TDBiome biome = TD_BiomeV(worldPos.x, worldPos.z);
    ALIGNSIMD f32 desert[4];
    ALIGNSIMD f32 mountain[4];
    VecStore(desert, biome.desert);
    VecStore(mountain, biome.mountain);
    for (s32 i = 0; i < 4; i++)
    {
        u32 d = (u32)(Clampf32(desert[i], 0.0f, 1.0f) * 15.0f + 0.5f);
        u32 m = (u32)(Clampf32(mountain[i], 0.0f, 1.0f) * 15.0f + 0.5f);
        VeciSetN(&materials, i, VeciGetN(materials, i) | (d << 24) | (m << 28));
    }
    return materials;
}

// ore of the deposits: what it is goes into the high bits of layer a's byte, how much into those of layer b's. only the
// vertices inside a deposit's circle pay for the depth
static v128u ApplyOre(Vec3W worldPos, v128u materials)
{
    ALIGNSIMD f32 x[4];
    ALIGNSIMD f32 y[4];
    ALIGNSIMD f32 z[4];
    VecStore(x, worldPos.x);
    VecStore(y, worldPos.y);
    VecStore(z, worldPos.z);
    TerrainMine mine = { 0 };
    s32 lastX = INT32_MIN, lastZ = INT32_MIN;
    bool has = false;
    for (s32 i = 0; i < 4; i++)
    {
        s32 cellX = (s32)Floorf32(x[i] / TERRAIN_MINE_CELL), cellZ = (s32)Floorf32(z[i] / TERRAIN_MINE_CELL);
        if (cellX != lastX || cellZ != lastZ) has = Terrain_MineOfCell(cellX, cellZ, &mine);
        lastX = cellX; lastZ = cellZ;
        f32 dx = x[i] - mine.x, dz = z[i] - mine.z;
        if (!has || dx * dx + dz * dz >= mine.radius * mine.radius) continue;
        u32 ore;
        f32 amount = Terrain_OreAt((float3){ x[i], y[i], z[i] }, &ore);
        u32 bits = (ore << 4) | ((u32)(amount * 15.0f + 0.5f) << 12);
        VeciSetN(&materials, i, VeciGetN(materials, i) | bits);
    }
    return materials;
}

v128f VCALL tTerrainSeaLevelNoise(v128f x, v128f z)
{
    return PerlinDistinct2(Vec2WFromV(x, z), 1.0f / 32.0f, 0.1f, 0x623ECCu);
}

// material layers without the biome amounts of the top byte
static v128u ProceduralLayers(Vec3W worldPos, Vec3W normal, v128f seaLevelNoise)
{
    const TerrainGenParams* params = Terrain_GetGenParams();
    v128f weights[4];
    v128f seaLevel = VecFmadd(seaLevelNoise, VecSet1(15.0f), VecSet1(params->seaLevel)); 
    CalculateProceduralMaterial(worldPos, normal, weights, seaLevel);
    MaterialBlendW material = SelectDominantLayers(weights);
    return ApplyMaterialOverrides(worldPos, seaLevel, &material);
}

v128u VCALL tTerrainMaterial(Vec3W worldPos, Vec3W normal, v128f oreNoise, v128f seaLevelNoise)
{
    return ApplyOre(worldPos, ApplyBiomes(worldPos, ProceduralLayers(worldPos, normal, seaLevelNoise)));
}

bool tTerrainIsRock(float3 position, float3 normal, f32 desert, f32 mountain)
{
    if (desert   >= 0.5f) return normal.y < T_DESERT_ROCK_SLOPE;
    if (mountain >= 0.5f) return normal.y < T_MOUNT_ROCK_SLOPE;
    v128f x = VecSet1(position.x), z = VecSet1(position.z);
    if (position.y - VecGetX(TD_RockLineV(x, z)) > T_HIGH_ROCK_Y) return true;

    Vec3W worldPos = { x, VecSet1(position.y), z };
    Vec3W worldNormal = { VecSet1(normal.x), VecSet1(normal.y), VecSet1(normal.z) };
    v128u material = ProceduralLayers(worldPos, worldNormal, tTerrainSeaLevelNoise(x, z));
    return (VeciGetN(material, 0) & T_LAYER_MASK) == T_ROCK_LAYER;
}
