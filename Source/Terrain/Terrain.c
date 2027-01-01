#include "Include/Terrain.h"
#include "Source/Terrain/TerrainInternal.h"
#include "Include/Graphics.h"
#include "Include/FileSystem.h"
#include "Include/CTex.h"
#include "Include/Algorithm.h"
#include "Include/BasisCompressWrapper.h"
#include "Include/BasisBinding.h"
#include <SDL3/SDL_timer.h>

#define TERRAIN_FILE_VERSION 1

#define T_ALBEDO_SIZE  2048
#define T_DETAIL_SIZE  1024
#define T_ALBEDO_BASIS "Assets/Textures/Terrain/TerrainAlbedo14.basis"
#define T_NORMAL_BASIS "Assets/Textures/Terrain/TerrainNormal14.basis"
#define T_ARM_BASIS    "Assets/Textures/Terrain/TerrainARMH14.basis"
// android and web: XUASTC 8x8 files, the albedo layers at 512 instead of 2048. the desktop engine bakes them next to the desktop files
#define T_ALBEDO_SIZE_MOBILE  512
#define T_ALBEDO_BASIS_MOBILE "Assets/Textures/Terrain/TerrainAlbedo14.m.basis"
#define T_NORMAL_BASIS_MOBILE "Assets/Textures/Terrain/TerrainNormal14.m.basis"
#define T_ARM_BASIS_MOBILE    "Assets/Textures/Terrain/TerrainARMH14.m.basis"

typedef struct TerrainState_
{
    bool initialized;
    bool enabled;
    TerrainGenParams genParams;
    TerrainAuthoring authoring;
    Texture albedoLayers;
    Texture normalLayers;
    Texture armLayers;
} TerrainState;

static TerrainState tp;

const char* const tAlbedoPaths[T_LAYER_COUNT] = {
    "Assets/Textures/Terrain/forrest_ground_01_diff_2k.png",
    "Assets/Textures/Terrain/brown_mud_leaves_01_diff_2k.png",
    "Assets/Textures/Terrain/rocky_terrain_diff_2k.png",
    "Assets/Textures/Terrain/sandydrysoil-albedo2b.png",
    "Assets/Textures/Terrain/ground054_diff_1k.png",
    "Assets/Foliage/Textures/RockSandstone_Albedo.png",
    "Assets/Textures/Terrain/rock062_diff_1k.png",
    "Assets/Textures/Terrain/ground047_diff_1k.png",
    "Assets/Textures/Terrain/ore_coal_diff_1k.png",
    "Assets/Textures/Terrain/ore_copper_diff_1k.png",
    "Assets/Textures/Terrain/ore_tin_diff_1k.png",
    "Assets/Textures/Terrain/ore_iron_diff_1k.png",
    "Assets/Textures/Terrain/tilled_soil_diff_1k.png",
    "Assets/Textures/Terrain/rocky_terrain_02_diff_2k.png"
};

const char* const tNormalPaths[T_LAYER_COUNT] = {
    "Assets/Textures/Terrain/forrest_ground_01_nor_dx_1k.png",
    "Assets/Textures/Terrain/brown_mud_leaves_01_nor_dx_1k.png",
    "Assets/Textures/Terrain/rocky_terrain_nor_dx_1k.png",
    "Assets/Textures/Terrain/sandydrysoil-normal.png",
    "Assets/Textures/Terrain/ground054_nor_dx_1k.png",
    "Assets/Foliage/Textures/RockSandstone_Normal.png",
    "Assets/Textures/Terrain/rock062_nor_dx_1k.png",
    "Assets/Textures/Terrain/ground047_nor_dx_1k.png",
    "Assets/Textures/Terrain/ore_coal_nor_dx_1k.png",
    "Assets/Textures/Terrain/ore_copper_nor_dx_1k.png",
    "Assets/Textures/Terrain/ore_tin_nor_dx_1k.png",
    "Assets/Textures/Terrain/ore_iron_nor_dx_1k.png",
    "Assets/Textures/Terrain/tilled_soil_nor_dx_1k.png",
    "Assets/Textures/Terrain/rocky_terrain_02_nor_dx_1k.png"
};

const char* const tMetallicRoughnessPaths[T_LAYER_COUNT] = {
    "Assets/Textures/Terrain/forrest_ground_01_arm_1k.png",
    "Assets/Textures/Terrain/brown_mud_leaves_01_arm_2k.png",
    "Assets/Textures/Terrain/rocky_terrain_arm_1k.png",
    "Assets/Textures/Terrain/brown_mud_leaves_01_arm_2k.png",
    "Assets/Textures/Terrain/ground054_arm_1k.png",
    "Assets/Textures/Terrain/desert_rock_arm_1k.png",
    "Assets/Textures/Terrain/rock062_arm_1k.png",
    "Assets/Textures/Terrain/ground047_arm_1k.png",
    "Assets/Textures/Terrain/ore_coal_arm_1k.png",
    "Assets/Textures/Terrain/ore_copper_arm_1k.png",
    "Assets/Textures/Terrain/ore_tin_arm_1k.png",
    "Assets/Textures/Terrain/ore_iron_arm_1k.png",
    "Assets/Textures/Terrain/tilled_soil_arm_1k.png",
    "Assets/Textures/Terrain/rocky_terrain_02_arm_1k.png"
};

const char* const tHeightPaths[T_LAYER_COUNT] = {
    "Assets/Textures/Terrain/forrest_ground_01_disp_1k.png",
    "Assets/Textures/Terrain/brown_mud_leaves_01_disp_1k.png",
    "Assets/Textures/Terrain/rocky_terrain_disp_1k.png",
    "Assets/Textures/Terrain/sandydrysoil-height.png",
    "Assets/Textures/Terrain/Ground054_1K-PNG_Displacement.png",
    "",
    "Assets/Textures/Terrain/Rock062_1K-PNG_Displacement.png",
    "Assets/Textures/Terrain/Ground047_1K-PNG_Displacement.png",
    "Assets/Textures/Terrain/ore_coal_disp_1k.png",
    "Assets/Textures/Terrain/ore_copper_disp_1k.png",
    "Assets/Textures/Terrain/ore_tin_disp_1k.png",
    "Assets/Textures/Terrain/ore_iron_disp_1k.png",
    "Assets/Textures/Terrain/tilled_soil_disp_1k.png",
    "Assets/Textures/Terrain/rocky_terrain_02_disp_1k.png"
};

// the images of the layers and the baked files made from them: the shipped ones for the default set,
// else files named after the set
typedef struct LayerSet_
{
    char paths[4][T_LAYER_COUNT][256];
    const char* albedo[T_LAYER_COUNT];
    const char* normal[T_LAYER_COUNT];
    const char* arm[T_LAYER_COUNT];
    const char* height[T_LAYER_COUNT]; // alpha of the arm array
    char files[3][2][128]; // albedo, normal, arm: desktop, mobile
    u64 key;               // 0 for the default set
} LayerSet;

static u64 sLoadedLayers; // key of the set in the textures

static void GatherLayers(LayerSet* set)
{
    const char* const* defaults[4] = { tAlbedoPaths, tNormalPaths, tMetallicRoughnessPaths, tHeightPaths };
    u64 hash = 14695981039346656037ull;
    bool custom = false;
    for (u32 kind = 0; kind < 4u; kind++)
    {
        for (u32 i = 0; i < T_LAYER_COUNT; i++)
        {
            const TerrainLayerDesc* layer = &tp.authoring.layers[i];
            const char* paths[4] = { layer->albedo, layer->normal, layer->metallicRoughness, layer->height };
            const char* path = paths[kind];
            if (!path[0] || !FileExist(path)) path = defaults[kind][i];
            custom |= SDL_strcmp(path, defaults[kind][i]) != 0;
            StringCopy(path, set->paths[kind][i], sizeof(set->paths[kind][i]));
            for (const char* c = path; *c; c++) hash = (hash ^ (u64)(unsigned char)*c) * 1099511628211ull;
            hash *= 1099511628211ull;
        }
    }
    for (u32 i = 0; i < T_LAYER_COUNT; i++)
    {
        set->albedo[i] = set->paths[0][i];
        set->normal[i] = set->paths[1][i];
        set->arm[i]    = set->paths[2][i];
        set->height[i] = set->paths[3][i];
    }
    set->key = custom ? hash | 1u : 0u;

    static const char* const names[3] = { "albedo", "normal", "armh" };
    static const char* const shipped[3][2] = {
        { T_ALBEDO_BASIS, T_ALBEDO_BASIS_MOBILE }, { T_NORMAL_BASIS, T_NORMAL_BASIS_MOBILE }, { T_ARM_BASIS, T_ARM_BASIS_MOBILE }
    };
    for (u32 kind = 0; kind < 3u; kind++)
    for (u32 mobile = 0; mobile < 2u; mobile++)
    {
        if (!custom) StringCopy(shipped[kind][mobile], set->files[kind][mobile], sizeof(set->files[kind][mobile]));
        else SDL_snprintf(set->files[kind][mobile], sizeof(set->files[kind][mobile]), "Assets/Textures/Terrain/Layers_%016llx_%s%s",
                          (unsigned long long)set->key, names[kind], mobile ? ".m.basis" : ".basis");
    }
}

static void LoadLayerTextures(const LayerSet* set) {
#if BASIS_MOBILE_CONTENT
    tp.albedoLayers = basis_load_or_build_texture_array(set->albedo, NULL, T_LAYER_COUNT, T_ALBEDO_SIZE_MOBILE, true,
                                                        set->files[0][1], BASIS_FORMAT_XUASTC_8X8, "TerrainAlbedo");
    tp.normalLayers = basis_load_or_build_texture_array(set->normal, NULL, T_LAYER_COUNT, T_DETAIL_SIZE, false,
                                                        set->files[1][1], BASIS_FORMAT_XUASTC_8X8 | BASIS_FLAG_LINEAR, "TerrainNormal");
    tp.armLayers = basis_load_or_build_texture_array(set->arm, set->height, T_LAYER_COUNT, T_DETAIL_SIZE, false,
                                                     set->files[2][1], BASIS_FORMAT_XUASTC_8X8 | BASIS_FLAG_LINEAR, "TerrainARM");
#else
    tp.albedoLayers = basis_load_or_build_texture_array(set->albedo, NULL, T_LAYER_COUNT, T_ALBEDO_SIZE, true,
                                                        set->files[0][0], BASIS_FORMAT_UASTC, "TerrainAlbedo");
    tp.normalLayers = basis_load_or_build_texture_array(set->normal, NULL, T_LAYER_COUNT, T_DETAIL_SIZE, false,
                                                        set->files[1][0], BASIS_FORMAT_UASTC | BASIS_FLAG_LINEAR, "TerrainNormal");
    tp.armLayers = basis_load_or_build_texture_array(set->arm, set->height, T_LAYER_COUNT, T_DETAIL_SIZE, false,
                                                     set->files[2][0], BASIS_FORMAT_UASTC | BASIS_FLAG_LINEAR, "TerrainARM");
#endif
    sLoadedLayers = set->key;
}

// bakes the files of a set that has none yet, only the desktop engine encodes. thread safe for its own set
static void BakeLayerFiles(const LayerSet* set)
{
#if !BASIS_MOBILE_CONTENT
    static const u32 sizes[3][2] = { { T_ALBEDO_SIZE, T_ALBEDO_SIZE_MOBILE }, { T_DETAIL_SIZE, T_DETAIL_SIZE }, { T_DETAIL_SIZE, T_DETAIL_SIZE } };
    const char* const* paths[3] = { set->albedo, set->normal, set->arm };
    for (u32 kind = 0; kind < 3u; kind++)
    {
        u32 linear = kind == 0u ? 0u : BASIS_FLAG_LINEAR;
        const char* const* alpha = kind == 2u ? set->height : NULL;
        if (!FileExist(set->files[kind][0]))
            basis_build_texture_array_file(paths[kind], alpha, T_LAYER_COUNT, sizes[kind][0], kind == 0u, set->files[kind][0], BASIS_FORMAT_UASTC | linear);
        if (!FileExist(set->files[kind][1]))
            basis_build_texture_array_file(paths[kind], alpha, T_LAYER_COUNT, sizes[kind][1], kind == 0u, set->files[kind][1], BASIS_FORMAT_XUASTC_8X8 | linear);
    }
#else
    (void)set;
#endif
}

void TerrainInitMaterialTextures(void) {
    if (tp.albedoLayers.handle && tp.normalLayers.handle && tp.armLayers.handle) return;
    static LayerSet set;
    GatherLayers(&set);
    BakeLayerFiles(&set); // the mobile files too, so the android and web builds can ship them
    LoadLayerTextures(&set);
}

// loads the layers again when their paths differ from what the textures hold
static void ReloadLayerTextures(void)
{
    static LayerSet set;
    GatherLayers(&set);
    if (set.key == sLoadedLayers) return;
    BakeLayerFiles(&set);
    ReleaseTexture(&tp.albedoLayers);
    ReleaseTexture(&tp.normalLayers);
    ReleaseTexture(&tp.armLayers);
    tp.albedoLayers = tp.normalLayers = tp.armLayers = (Texture){0};
    LoadLayerTextures(&set);
}

// compressing eight layers takes minutes: a thread bakes the files, tUpdate loads them
static LayerSet sBakeSet;
static SDL_Thread* sBakeThread;
static SDL_AtomicInt sBakeDone;

static int BakeThread(void* userData)
{
    BakeLayerFiles((const LayerSet*)userData);
    SDL_SetAtomicInt(&sBakeDone, 1);
    return 0;
}

bool Terrain_ApplyLayers(void)
{
    if (!tp.initialized) tInit();
    if (sBakeThread) return false;
    GatherLayers(&sBakeSet);
    if (sBakeSet.key == sLoadedLayers) return false;
    SDL_SetAtomicInt(&sBakeDone, 0);
    sBakeThread = SDL_CreateThread(BakeThread, "TerrainLayers", &sBakeSet);
    if (!sBakeThread) ReloadLayerTextures();
    return true;
}

bool Terrain_LayersBaking(void) { return sBakeThread != NULL; }

void Terrain_UpdateLayers(void)
{
    if (!sBakeThread || !SDL_GetAtomicInt(&sBakeDone)) return;
    SDL_WaitThread(sBakeThread, NULL);
    sBakeThread = NULL;
    ReloadLayerTextures();
}

// digs still sinking. a dig is applied in DIG_STEPS parts so the ground and what stands on it go down smoothly
#define DIG_MAX      8u
#define DIG_STEPS    5u
#define DIG_STEP_MS  45u

typedef struct PendingDig_ { float3 center; f32 radius, step, softness; u32 left; u64 next; } PendingDig;
static PendingDig sDigs[DIG_MAX];

static void TerrainAuthoringDefaults(TerrainAuthoring* authoring) {
    MemSet(authoring, 0, sizeof(*authoring));
    for (u32 i = 0; i < T_LAYER_COUNT; i++)
    {
        authoring->layers[i].enabled = true;
        StringCopy(tAlbedoPaths[i], authoring->layers[i].albedo, sizeof(authoring->layers[i].albedo));
        StringCopy(tNormalPaths[i], authoring->layers[i].normal, sizeof(authoring->layers[i].normal));
        StringCopy(tMetallicRoughnessPaths[i], authoring->layers[i].metallicRoughness, sizeof(authoring->layers[i].metallicRoughness));
        StringCopy(tHeightPaths[i], authoring->layers[i].height, sizeof(authoring->layers[i].height));
    }
}

TerrainAuthoring* Terrain_GetAuthoring(void){
    if (!tp.initialized) tInit();
    return &tp.authoring;
}

void tInit(void)
{
    if (tp.initialized) return;
    Foliage_Init();
    tp.genParams = Terrain_DefaultGenParams();
    TerrainAuthoringDefaults(&tp.authoring);
    TD_SetParams(&tp.genParams);
    TerrainEdit_Init();
    TerrainInitMaterialTextures();
    tp.initialized = true;
}

void tDestroy(void) {
    if (sBakeThread) SDL_WaitThread(sBakeThread, NULL);
    sBakeThread = NULL;
    TerrainMap_Destroy();
    tMarchingDestroy(); // first, its build jobs still read the sculpt edits
    if (!tp.initialized) return;
    ReleaseTexture(&tp.albedoLayers);
    ReleaseTexture(&tp.normalLayers);
    ReleaseTexture(&tp.armLayers);
    TerrainEdit_Destroy();
    SDL_memset(&tp, 0, sizeof(tp));
}

void tSetEnabled(bool enabled) {
    if (!tp.initialized) tInit();
    tp.enabled = enabled;
}

bool tGetEnabled(void) {
    return tp.initialized && tp.enabled;
}

void Terrain_ApplyGenParams(const TerrainGenParams* params) {
    if (!params) return;
    if (!tp.initialized) tInit();
    tp.genParams = *params;
    Foliage_SetSeed(tp.genParams.seed);
    TD_SetParams(&tp.genParams);
    tInvalidateAll();
}

const TerrainGenParams* Terrain_GetGenParams(void) {
    if (!tp.initialized) tInit();
    return &tp.genParams;
}

f32 Terrain_FieldHeight(f32 x, f32 z) {
    if (!tp.initialized) tInit();
    return VecGetX(TD_HeightV(VecSet1(x), VecSet1(z)));
}

void Terrain_CreateWorld(const TerrainGenParams* params) {
    Terrain_ApplyGenParams(params);
    tp.enabled = true;
}

void Terrain_DeleteWorld(void) {
    tp.enabled = false;
    MemSet(sDigs, 0, sizeof(sDigs));
    TerrainEdit_Clear();
    Terrain_RestoreAllGrass();
    tInvalidateAll();
    Foliage_ClearEntities();
}

void Terrain_SetBrushCursor(float3 position, f32 radius, bool active) {
    tSetBrushCursor(position, radius, active);
}

void Terrain_SculptSphere(float3 center, f32 radius, f32 strength, f32 softness) {
    if (!tGetEnabled()) return;
    float3 mn, mx;
    Foliage_SnapBegin(center, radius);
    TerrainEdit_SculptSphere(center, radius, strength, softness, &mn, &mx);
    Foliage_SnapEnd();
    tInvalidateRegion(mn, mx);
}

void Terrain_Blast(float3 center, f32 radius) {
    // twice the clamp of the field turns the most solid ground into the emptiest air
    Terrain_SculptSphere(center, radius, -2.0f * TERRAIN_SDF_CLAMP, 0.25f);
}

bool Terrain_FindCave(float3 from, f32 distance, float3* outFloor)
{
    if (!tGetEnabled()) return false;
    const f32 step = 4.0f; // narrower than a tunnel
    for (f32 radius = 0.0f; radius <= distance; radius += step)
    {
        u32 count = Maxu32((u32)(MATH_TwoPI * radius / step), 1u);
        for (u32 i = 0; i < count; i++)
        {
            f32 angle = MATH_TwoPI * (f32)i / (f32)count;
            if (TD_CaveFloor(from.x + Cos(angle) * radius, from.z + Sin(angle) * radius, outFloor)) return true;
        }
    }
    return false;
}

void Terrain_Smooth(float3 center, f32 radius, f32 strength)
{
    if (!tGetEnabled()) return;
    float3 mn, mx;
    Foliage_SnapBegin(center, radius);
    TerrainEdit_Smooth(center, radius, strength, &mn, &mx);
    Foliage_SnapEnd();
    tInvalidateRegion(mn, mx);
}

#define DIG_SMOOTH_RADIUS   0.75f // of the dig's, the sphere's rim barely moved
#define DIG_SMOOTH_STRENGTH 0.8f

static void ApplyDigStep(PendingDig* dig)
{
    dig->left--;
    Terrain_SculptSphere(dig->center, dig->radius, -dig->step, dig->softness);
    // once, when the hole is at its depth: what neighboring digs left between them is rounded off
    if (!dig->left) Terrain_Smooth(dig->center, dig->radius * DIG_SMOOTH_RADIUS, DIG_SMOOTH_STRENGTH);
}

// everything that is still sinking, for a save
static void FlushDigs(void)
{
    for (u32 i = 0; i < DIG_MAX; i++)
        while (sDigs[i].left) ApplyDigStep(&sDigs[i]);
}

void Terrain_Dig(float3 center, f32 radius, f32 depth, f32 softness)
{
    if (!tGetEnabled()) return;
    PendingDig* dig = &sDigs[0];
    for (u32 i = 1; i < DIG_MAX; i++)
        if (sDigs[i].left < dig->left) dig = &sDigs[i];
    while (dig->left) ApplyDigStep(dig); // all slots busy
    *dig = (PendingDig){ center, radius, depth / (f32)DIG_STEPS, softness, DIG_STEPS, 0u };
    ApplyDigStep(dig);
    dig->next = SDL_GetTicks() + DIG_STEP_MS;
}

void Terrain_UpdateDigs(void)
{
    u64 now = SDL_GetTicks();
    for (u32 i = 0; i < DIG_MAX; i++)
    {
        if (!sDigs[i].left || now < sDigs[i].next) continue;
        ApplyDigStep(&sDigs[i]);
        sDigs[i].next = now + DIG_STEP_MS;
    }
}

void Terrain_Flatten(float3 center, f32 radius, f32 height, f32 strength, f32 softness) {
    if (!tGetEnabled()) return;
    float3 mn, mx;
    Foliage_SnapBegin(center, radius);
    TerrainEdit_Flatten(center, radius, height, strength, softness, &mn, &mx);
    Foliage_SnapEnd();
    tInvalidateRegion(mn, mx);
}

void Terrain_PaintSphere(float3 center, f32 radius, u32 layer, f32 strength, f32 softness) {
    if (!tGetEnabled()) return;
    float3 mn, mx;
    TerrainEdit_PaintSphere(center, radius, (u8)Clamps32((s32)layer + 1, 1, 15), strength, softness, &mn, &mx);
    tInvalidateRegion(mn, mx);
}

#define SOIL_MATERIAL (T_DIRT_LAYER + 1u) // paint 0 is the untouched ground

void Terrain_MarkSoil(float3 center, f32 radius)
{
    if (!tGetEnabled()) return;
    float3 mn, mx;
    TerrainEdit_PaintSphere(center, radius, (u8)SOIL_MATERIAL, 255.0f, 0.0f, &mn, &mx);
}

bool Terrain_IsSoil(float3 position)
{
    return TerrainEdit_PaintShare(position, SOIL_MATERIAL) > 0.5f || TerrainEdit_PaintShare(position, T_TILLED_PAINT) > 0.5f;
}

void Terrain_MarkTilled(float3 center, f32 radius)
{
    if (!tGetEnabled()) return;
    float3 mn, mx;
    TerrainEdit_PaintSphere(center, radius, (u8)T_TILLED_PAINT, 255.0f, 0.0f, &mn, &mx);
    tInvalidateRegion(mn, mx);
}

void Terrain_RestoreGround(float3 center, f32 radius)
{
    if (!tGetEnabled()) return;
    float3 mn, mx;
    TerrainEdit_Unpaint(center, radius, SOIL_MATERIAL, T_TILLED_PAINT, &mn, &mx);
    Terrain_RemoveGrassPatches(center, radius);
    tInvalidateRegion(mn, mx);
}

s32 tRaycastField(float3 origin, float3 dir, f32 maxDist, SceneHit* hit)
{
    if (!tGetEnabled()) return 0;
    // straight down is a column query, much cheaper and exactly on the mesh
    f32 ground;
    if (dir.x == 0.0f && dir.z == 0.0f && dir.y < 0.0f && TD_At(origin.x, origin.y, origin.z) >= 0.0f)
    {
        if (!TD_GroundHeight(origin.x, origin.z, origin.y, maxDist, &ground) || origin.y - ground >= maxDist) return 0;
        *hit = (SceneHit){ .hit.t = Maxf32(origin.y - ground, 0.0f), .entityID = INVALID_ENTITY };
        return 1;
    }
    f32 t = 0.0f;
    f32 lastT = 0.0f;
    for (u32 step = 0; step < 256u && t < maxDist; step++)
    {
        f32 px = origin.x + dir.x * t;
        f32 py = origin.y + dir.y * t;
        f32 pz = origin.z + dir.z * t;
        f32 sdf = TD_At(px, py, pz);
        if (sdf < 0.0f)
        {
            f32 lo = lastT;
            f32 hi = t;
            for (u32 i = 0; i < 16u; i++)
            {
                f32 mid = (lo + hi) * 0.5f;
                f32 mx = origin.x + dir.x * mid;
                f32 my = origin.y + dir.y * mid;
                f32 mz = origin.z + dir.z * mid;
                if (TD_At(mx, my, mz) < 0.0f) hi = mid; else lo = mid;
            }
            hit->hit.t = lo;
            hit->hit.u = 0.0f;
            hit->hit.v = 0.0f;
            hit->entityID = INVALID_ENTITY;
            hit->scene = NULL;
            return 1;
        }
        lastT = t;
        t += Maxf32(sdf * 0.5f, 0.3f);
    }
    return 0;
}

TerrainStats tGetStats(void) {
    return (TerrainStats){0};
}

bool tGetMaterialTextures(SDL_GPUTexture** albedo, SDL_GPUTexture** normal, SDL_GPUTexture** arm)
{
    if (!tp.initialized) tInit();
    TerrainInitMaterialTextures();
    if (albedo) *albedo = tp.albedoLayers.handle;
    if (normal) *normal = tp.normalLayers.handle;
    if (arm) *arm = tp.armLayers.handle;
    return tp.albedoLayers.handle && tp.normalLayers.handle && tp.armLayers.handle;
}

u32 Terrain_NumEditedRegions(void) {
    return TerrainEdit_NumChunks();
}

bool Terrain_SaveEditChunks(const char* path) {
    FlushDigs();
    return tp.initialized && TerrainEdit_SaveChunks(path);
}

u64 Terrain_EditsBound(void) {
    return TerrainEdit_SerializeBound();
}

u64 Terrain_SerializeEdits(void* dst, u64 capacity) {
    FlushDigs();
    return TerrainEdit_Serialize(dst, capacity);
}

bool Terrain_DeserializeEdits(const void* data, u64 size) {
    if (!tp.initialized) tInit();
    MemSet(sDigs, 0, sizeof(sDigs));
    return TerrainEdit_Deserialize(data, size);
}

void Terrain_ClearEdits(void) {
    MemSet(sDigs, 0, sizeof(sDigs));
    TerrainEdit_Clear();
}

bool Terrain_LoadEditChunks(const char* path) {
    if (!tp.initialized) tInit();
    return TerrainEdit_LoadChunks(path);
}

bool Terrain_SaveWorld(const char* path) {
    if (!path || !path[0] || !tGetEnabled()) return false;

    const TerrainGenParams* params = &tp.genParams;
    CTexWriter w;
    if (!CTexWriterBegin(&w, path, "terrain", TERRAIN_FILE_VERSION)) return false;
    CTexPushKey(&w, "island");         CTexPushInt(&w, params->island ? 1 : 0);
    CTexPushKey(&w, "seed");           CTexPushInt(&w, (s64)params->seed);
    CTexPushKey(&w, "sea_level");      CTexPushF32(&w, params->seaLevel);
    CTexPushKey(&w, "base_height");    CTexPushF32(&w, params->baseHeight);
    CTexPushKey(&w, "land_freq");      CTexPushF32(&w, params->landFreq);
    CTexPushKey(&w, "cave_amplitude"); CTexPushF32(&w, params->carveAmplitude);
    CTexPushKey(&w, "cave_frequency"); CTexPushF32(&w, params->carveFreq);
    CTexPushKey(&w, "cave_radius");    CTexPushF32(&w, params->caveRadius);
    CTexPushKey(&w, "island_radius");  CTexPushF32(&w, params->islandRadius);
    CTexPushKey(&w, "island_falloff"); CTexPushF32(&w, params->islandFalloff);
    for (u32 i = 0; i < T_LAYER_COUNT; i++)
    {
        const TerrainLayerDesc* layer = &tp.authoring.layers[i];
        const char* paths[4] = { layer->albedo, layer->normal, layer->metallicRoughness, layer->height };
        const char* defaults[4] = { tAlbedoPaths[i], tNormalPaths[i], tMetallicRoughnessPaths[i], tHeightPaths[i] };
        static const char* const keys[4] = { "layer_albedo", "layer_normal", "layer_arm", "layer_height" };
        for (u32 kind = 0; kind < 4u; kind++)
        {
            if (SDL_strcmp(paths[kind], defaults[kind]) == 0) continue;
            CTexPushKey(&w, keys[kind]);
            CTexPushInt(&w, (s64)i);
            CTexPushStr(&w, paths[kind]);
        }
    }
    if (!CTexWriterEnd(&w)) return false;

    char chunksPath[512];
    StringCopy(path, chunksPath, sizeof(chunksPath));
    ChangeExtension(chunksPath, StringLength(chunksPath), "chunks");
    EnsurePath(chunksPath);
    bool success = FileExist(path) && Terrain_SaveEditChunks(chunksPath);
    ChangeExtension(chunksPath, StringLength(chunksPath), "foliage");
    Foliage_Save(chunksPath);
    return success;
}

void Terrain_LoadWorld(const char* path) {
    if (!path || !path[0]) return;
    if (!tp.initialized) tInit();

    CTexReader r;
    if (!CTexReaderOpen(&r, path, "terrain", TERRAIN_FILE_VERSION)) { CTexReaderClose(&r); return; }

    TerrainGenParams params = Terrain_DefaultGenParams();
    TerrainAuthoringDefaults(&tp.authoring);
    while (CTexNextLine(&r))
    {
             if (CTexKeyIs(&r, "island"))         params.island         = CTexReadInt(&r) != 0;
        else if (CTexKeyIs(&r, "seed"))           params.seed           = CTexReadU32(&r);
        else if (CTexKeyIs(&r, "sea_level"))      params.seaLevel       = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "base_height"))    params.baseHeight     = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "land_freq"))      params.landFreq       = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "cave_amplitude")) params.carveAmplitude = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "cave_frequency")) params.carveFreq      = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "cave_radius"))    params.caveRadius     = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "island_radius"))  params.islandRadius   = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "island_falloff")) params.islandFalloff  = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "layer_albedo") || CTexKeyIs(&r, "layer_normal") || CTexKeyIs(&r, "layer_arm") ||
                 CTexKeyIs(&r, "layer_height"))
        {
            u32 kind = 0u;
            if (CTexKeyIs(&r, "layer_normal")) kind = 1u;
            if (CTexKeyIs(&r, "layer_arm"))    kind = 2u;
            if (CTexKeyIs(&r, "layer_height")) kind = 3u;
            u32 i = CTexReadU32(&r);
            char file[256];
            CTexReadStr(&r, file, sizeof(file));
            if (i >= T_LAYER_COUNT) continue;
            TerrainLayerDesc* layer = &tp.authoring.layers[i];
            char* targets[4] = { layer->albedo, layer->normal, layer->metallicRoughness, layer->height };
            StringCopy(file, targets[kind], 256);
        }
        else AX_WARN("terrain file unknown key '%s': %s", r.key, path);
    }
    if (r.failed) AX_WARN("terrain file partially loaded: %s", path);
    CTexReaderClose(&r);
    ReloadLayerTextures();

    char chunksPath[512];
    StringCopy(path, chunksPath, sizeof(chunksPath));
    ChangeExtension(chunksPath, StringLength(chunksPath), "chunks");
    Terrain_LoadEditChunks(chunksPath);
    ChangeExtension(chunksPath, StringLength(chunksPath), "foliage");
    Foliage_Load(chunksPath);
    Terrain_CreateWorld(&params);
}
