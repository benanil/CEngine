#include "TerrainInternal.h"
#include "Include/Terrain.h"
#include "Math/Color.h"
#include "Math/Noise.h"

#define T_ROCK_LAYER  2u
#define T_MEADOW_SLOT 3u // of the weights, its layer is T_MEADOW_LAYER
#define T_SAND_LAYER  3u
#define T_SAND_TOP    2.0f
#define T_SAND_FADE   2.0f
#define T_GRASS_START 3.0f
#define T_GRASS_FADE  8.0f
#define T_MUD_SHARE   0.6f  // of the grass ground in the middle of a patch of mud and leaves
#define T_ROCKY_SHARE 0.85f // the same for the green rocky patches, they win over the mud
// where TerrainChunk.hlsl draws rock, the middle of each of its blends
#define T_HIGH_ROCK_Y       37.0f // temperate, T_HIGH_ROCK_START .. END
#define T_DESERT_ROCK_SLOPE 0.75f // normal y below this
#define T_MOUNT_ROCK_SLOPE  0.77f

// two sizes of value noise, 0 outside the patches and 1 inside them
static v128f PatchV(Vec3W worldPos, f32 wide, f32 fine, u32 seed)
{
    v128f a = Value2((Vec2W){ VecMulf(worldPos.x, 1.0f / wide), VecMulf(worldPos.z, 1.0f / wide) }, VeciSet1(seed));
    v128f b = Value2((Vec2W){ VecMulf(worldPos.x, 1.0f / fine), VecMulf(worldPos.z, 1.0f / fine) }, VeciSet1(seed + 1u));
    v128f patch = VecFmadd(a, VecSet1(0.6f), VecMulf(b, 0.4f));
    return VecClamp01(VecMulf(VecSubf(patch, 0.45f), 5.0f));
}

// under: how far the ground is under the ground line, 0..1. there it is dirt and underRock of rock, no grass
static void CalculateProceduralMaterial(Vec3W worldPos, Vec3W normal, v128f weights[4], v128f seaLevel, v128f under, v128f underRock)
{
    v128f slope = normal.y;
    v128f steepRock = Vec1Minus(VecClamp01(VecMulf(VecSubf(slope, 0.55f), 4.0f)));
    v128f highBlend = VecClamp01(VecMulf(VecSubf(VecSub(worldPos.y, TD_RockLineV(worldPos.x, worldPos.z)), 34.0f), 0.08f));
    v128f rockBlend = VecMax(steepRock, highBlend);
    v128f grassHeight = VecClamp01(VecMulf(VecSubf(VecSub(worldPos.y, seaLevel), T_GRASS_START), 1.0f / T_GRASS_FADE));
    rockBlend = VecLerpV(rockBlend, underRock, under);
    v128f grassAmount = VecMul(VecMul(Vec1Minus(rockBlend), grassHeight), Vec1Minus(under));

    // patches through the grass ground, so a meadow is not one texture: green rocky ones, and mud and leaves
    v128f rocky = VecMulf(PatchV(worldPos, 34.0f, 11.0f, 0x51Au), T_ROCKY_SHARE);
    v128f mud = VecMulf(PatchV(worldPos, 27.0f, 8.0f, 0x3D7u), T_MUD_SHARE);
    v128f meadow = VecMul(grassAmount, rocky);
    v128f muddy = VecMul(VecSub(grassAmount, meadow), mud);
    v128f grass = VecSub(VecSub(grassAmount, meadow), muddy);
    v128f open = Vec1Minus(rockBlend);

    M44TransposeV(
        VecMul(grass, open),
        VecMul(VecAdd(Vec1Minus(grassAmount), muddy), open),
        rockBlend,
        VecMul(meadow, open),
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
        for (u32 layer = T_DIRT_LAYER; layer <= T_MEADOW_SLOT; layer++)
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
        VeciSetN(&o.primary, i, primary == T_MEADOW_SLOT ? T_MEADOW_LAYER : primary);
        VeciSetN(&o.secondary, i, secondary == T_MEADOW_SLOT ? T_MEADOW_LAYER : secondary);
        VeciSetN(&o.primaryWeight, i, primaryWeight);
    }
    return o; 
}

static v128u ApplyMaterialOverrides(Vec3W worldPosSoa, v128f seaLevel, v128f under, MaterialBlendW* blend)
{
    v128f sandBlend = VecSub(VecAddf(seaLevel, T_SAND_TOP), worldPosSoa.y);
    sandBlend = VecMul(VecClamp01(VecMulf(sandBlend, (1.0f / T_SAND_FADE))), Vec1Minus(under));
    // mat4x4 worldPos = M44TransposeV(worldPosSoa.x, worldPosSoa.y, worldPosSoa.z, VecZero());
    v128u isSand     = VecBitcastU32(VecCmpGt(sandBlend, VecSet1(0.002f))); // the mask bits, not the number
    blend->primary   = VeciBlend(blend->primary  , VeciSet1(T_SAND_LAYER), isSand); 
    blend->secondary = VeciBlend(blend->secondary, VeciSet1(T_DIRT_LAYER), isSand);
    blend->primaryWeight = VeciBlend(blend->primaryWeight, VecF32ToU32(VecMulf(sandBlend, 255.0f)), isSand);
    
    return VeciOr(VeciOr(blend->primary, VeciSll32(blend->secondary, 8)), VeciSll32(blend->primaryWeight, 16));
    // TerrainEdit_MaterialWeights(Vec3Get(worldPos.r[i]), matIndex, matWeight);
}

v128f VCALL tTerrainSeaLevelNoise(v128f x, v128f z)
{
    return PerlinDistinct2(Vec2WFromV(x, z), 1.0f / 32.0f, 0.1f, 0x623ECCu);
}

// material layers without the biome amounts of the top byte
static v128u ProceduralLayers(Vec3W worldPos, Vec3W normal, v128f seaLevelNoise, v128f under, v128f underRock)
{
    const TerrainGenParams* params = Terrain_GetGenParams();
    v128f weights[4];
    v128f seaLevel = VecFmadd(seaLevelNoise, VecSet1(15.0f), VecSet1(params->seaLevel)); 
    CalculateProceduralMaterial(worldPos, normal, weights, seaLevel, under, underRock);
    MaterialBlendW material = SelectDominantLayers(weights);
    return ApplyMaterialOverrides(worldPos, seaLevel, under, &material);
}

v128u VCALL tTerrainLayers(Vec3W worldPos, Vec3W normal, v128f seaLevelNoise)
{
    return ProceduralLayers(worldPos, normal, seaLevelNoise, VecZero(), VecZero());
}

// the layers stay the temperate ones, the top byte adds the desert and mountain amounts (4 bits each). the
// shader interpolates them between the vertices and picks the biome textures by slope per pixel.
// under the ground line every biome is dirt and rock with veins of ore in them
v128u VCALL tTerrainMaterial(Vec3W worldPos, Vec3W normal, v128f seaLevelNoise)
{
    TDBiome biome;
    v128f depth = VecSub(TD_GroundV(worldPos.x, worldPos.z, &biome), worldPos.y);
    // rock faces are worn meters into the hill and stay what they are, only deeper down they count
    v128f steep = VecClamp01(VecMulf(VecSub(VecSet1(0.75f), normal.y), 4.0f));
    v128f under = VecClamp01(VecMulf(VecSub(depth, VecFmadd(steep, VecSet1(4.0f), VecSet1(1.6f))), 1.0f / 1.2f));

    // what was dug open is bare ground too, however shallow
    if (TerrainEdit_NumChunks() != 0u)
    {
        ALIGNSIMD f32 px[4], py[4], pz[4], dug[4];
        VecStore(px, worldPos.x);
        VecStore(py, worldPos.y);
        VecStore(pz, worldPos.z);
        // a vertex lies on a voxel edge and the digging may have changed only the far end of it, both ends count
        for (u32 i = 0; i < 4u; i++)
            dug[i] = Maxf32(TerrainEdit_DeltaAt((s32)Floorf32(px[i] + 0.01f), (s32)Floorf32(py[i] + 0.01f), (s32)Floorf32(pz[i] + 0.01f)),
                            TerrainEdit_DeltaAt((s32)Floorf32(px[i] + 0.99f), (s32)Floorf32(py[i] + 0.99f), (s32)Floorf32(pz[i] + 0.99f)));
        under = VecMax(under, VecClamp01(VecMulf(VecSubf(VecLoad(dug), 0.02f), 1.0f / 0.1f)));
    }

    v128f underRock = VecZero();
    if (VecMovemask(VecCmpGt(under, VecZero())))
    {
        // patches of rock in the dirt, more of it the deeper
        Vec2W p = (Vec2W){ VecMulf(VecFmadd(worldPos.y, VecSet1(0.7f), worldPos.x), 1.0f / 7.0f),
                           VecMulf(VecFmadd(worldPos.y, VecSet1(-0.7f), worldPos.z), 1.0f / 7.0f) };
        v128f patch = VecSubf(Value2(p, VeciSet1(0x0D127u)), 0.5f);
        underRock = VecClamp01(VecFmadd(patch, VecSet1(5.0f), VecFmadd(VecSubf(depth, 7.0f), VecSet1(0.07f), VecSet1(0.5f))));
    }
    v128u materials = ProceduralLayers(worldPos, normal, seaLevelNoise, under, underRock);

    v128u ores;
    v128f amount = TD_OreV(worldPos.x, worldPos.y, worldPos.z, depth, &ores);
    v128u level = VecF32ToU32(VecFmadd(amount, VecSet1(15.0f), VecSet1(0.5f)));
    materials = VeciOr(materials, VeciOr(VeciSll32(ores, 4), VeciSll32(level, 12)));

    // what the surface layers are under the ground: sandy soil, and the stone of the mountain tops
    static const u8 buriedLayer[T_LAYER_COUNT] = { [T_GRASS_LAYER] = T_SAND_LAYER, [T_DIRT_LAYER] = T_SAND_LAYER,
        [T_ROCK_LAYER] = T_MOUNTAIN_ROCK_LAYER, [T_SAND_LAYER] = T_SAND_LAYER, [T_MEADOW_LAYER] = T_SAND_LAYER };
    ALIGNSIMD f32 desert[4], mountain[4], buried[4];
    VecStore(desert, VecMul(biome.desert, Vec1Minus(under)));
    VecStore(mountain, VecMul(biome.mountain, Vec1Minus(under)));
    VecStore(buried, under);
    for (s32 i = 0; i < 4; i++)
    {
        u32 d = (u32)(Clampf32(desert[i], 0.0f, 1.0f) * 15.0f + 0.5f);
        u32 m = (u32)(Clampf32(mountain[i], 0.0f, 1.0f) * 15.0f + 0.5f);
        u32 material = VeciGetN(materials, i);
        if (buried[i] >= 0.5f)
        {
            u32 a = buriedLayer[material & T_LAYER_MASK], b = buriedLayer[(material >> 8) & T_LAYER_MASK];
            material = (material & ~(T_LAYER_MASK | (T_LAYER_MASK << 8))) | a | (b << 8) | T_UNDERGROUND_BIT;
        }
        VeciSetN(&materials, i, material | (d << 24) | (m << 28));
    }
    return materials;
}

bool tTerrainIsRock(float3 position, float3 normal, f32 desert, f32 mountain)
{
    if (desert   >= 0.5f) return normal.y < T_DESERT_ROCK_SLOPE;
    if (mountain >= 0.5f) return normal.y < T_MOUNT_ROCK_SLOPE;
    v128f x = VecSet1(position.x), z = VecSet1(position.z);
    if (position.y - VecGetX(TD_RockLineV(x, z)) > T_HIGH_ROCK_Y) return true;

    Vec3W worldPos = { x, VecSet1(position.y), z };
    Vec3W worldNormal = { VecSet1(normal.x), VecSet1(normal.y), VecSet1(normal.z) };
    v128u material = tTerrainLayers(worldPos, worldNormal, tTerrainSeaLevelNoise(x, z));
    return (VeciGetN(material, 0) & T_LAYER_MASK) == T_ROCK_LAYER;
}
