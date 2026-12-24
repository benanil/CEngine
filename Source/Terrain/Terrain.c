#include "Include/Terrain.h"
#include "Source/Terrain/TerrainInternal.h"
#include "Include/Graphics.h"
#include "Include/FileSystem.h"
#include "Include/CTex.h"
#include "Include/Algorithm.h"
#include "Include/BasisCompressWrapper.h"
#include "Include/BasisBinding.h"

#define TERRAIN_FILE_VERSION 1

#define T_ALBEDO_SIZE  2048
#define T_DETAIL_SIZE  1024
#define T_ALBEDO_BASIS "Assets/Textures/Terrain/TerrainAlbedo.basis"
#define T_NORMAL_BASIS "Assets/Textures/Terrain/TerrainNormal.basis"
#define T_ARM_BASIS    "Assets/Textures/Terrain/TerrainARM.basis"
// android and web: XUASTC 8x8 files, the albedo layers at 512 instead of 2048. the desktop engine bakes them next to the desktop files
#define T_ALBEDO_SIZE_MOBILE  512
#define T_ALBEDO_BASIS_MOBILE "Assets/Textures/Terrain/TerrainAlbedo.m.basis"
#define T_NORMAL_BASIS_MOBILE "Assets/Textures/Terrain/TerrainNormal.m.basis"
#define T_ARM_BASIS_MOBILE    "Assets/Textures/Terrain/TerrainARM.m.basis"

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
    "Assets/Textures/Terrain/rocky_terrain_02_diff_2k.png",
    "Assets/Textures/Terrain/brown_mud_leaves_01_diff_2k.png",
    "Assets/Textures/Terrain/rocky_terrain_diff_2k.png",
    "Assets/Textures/Terrain/sandydrysoil-albedo2b.png",
    "Assets/Textures/Terrain/ground054_diff_1k.png",
    "Assets/Foliage/Textures/RockSandstone_Albedo.png",
    "Assets/Textures/Terrain/rock062_diff_1k.png",
    "Assets/Textures/Terrain/ground047_diff_1k.png"
};

const char* const tNormalPaths[T_LAYER_COUNT] = {
    "Assets/Textures/Terrain/rocky_terrain_02_nor_dx_1k.png",
    "Assets/Textures/Terrain/brown_mud_leaves_01_nor_dx_1k.png",
    "Assets/Textures/Terrain/rocky_terrain_nor_dx_1k.png",
    "Assets/Textures/Terrain/sandydrysoil-normal.png",
    "Assets/Textures/Terrain/ground054_nor_dx_1k.png",
    "Assets/Foliage/Textures/RockSandstone_Normal.png",
    "Assets/Textures/Terrain/rock062_nor_dx_1k.png",
    "Assets/Textures/Terrain/ground047_nor_dx_1k.png"
};

const char* const tMetallicRoughnessPaths[T_LAYER_COUNT] = {
    "Assets/Textures/Terrain/rocky_terrain_02_arm_1k.png",
    "Assets/Textures/Terrain/brown_mud_leaves_01_arm_2k.png",
    "Assets/Textures/Terrain/rocky_terrain_arm_1k.png",
    "Assets/Textures/Terrain/brown_mud_leaves_01_arm_2k.png",
    "Assets/Textures/Terrain/ground054_arm_1k.png",
    "Assets/Textures/Terrain/desert_rock_arm_1k.png",
    "Assets/Textures/Terrain/rock062_arm_1k.png",
    "Assets/Textures/Terrain/ground047_arm_1k.png"
};

void TerrainInitMaterialTextures(void) {
    if (tp.albedoLayers.handle && tp.normalLayers.handle && tp.armLayers.handle) return;
#if BASIS_MOBILE_CONTENT
    tp.albedoLayers = basis_load_or_build_texture_array(tAlbedoPaths, T_LAYER_COUNT, T_ALBEDO_SIZE_MOBILE, true,
                                                        T_ALBEDO_BASIS_MOBILE, BASIS_FORMAT_XUASTC_8X8,
                                                        "TerrainAlbedo");
    tp.normalLayers = basis_load_or_build_texture_array(tNormalPaths, T_LAYER_COUNT, T_DETAIL_SIZE, false,
                                                        T_NORMAL_BASIS_MOBILE, BASIS_FORMAT_XUASTC_8X8 | BASIS_FLAG_LINEAR,
                                                        "TerrainNormal");
    tp.armLayers = basis_load_or_build_texture_array(tMetallicRoughnessPaths, T_LAYER_COUNT, T_DETAIL_SIZE, false,
                                                     T_ARM_BASIS_MOBILE, BASIS_FORMAT_XUASTC_8X8 | BASIS_FLAG_LINEAR,
                                                     "TerrainARM");
    return;
#else
    // the mobile files, built when missing so the android and web builds can ship them
    basis_build_texture_array_file(tAlbedoPaths, T_LAYER_COUNT, T_ALBEDO_SIZE_MOBILE, true,
                                   T_ALBEDO_BASIS_MOBILE, BASIS_FORMAT_XUASTC_8X8);
    basis_build_texture_array_file(tNormalPaths, T_LAYER_COUNT, T_DETAIL_SIZE, false,
                                   T_NORMAL_BASIS_MOBILE, BASIS_FORMAT_XUASTC_8X8 | BASIS_FLAG_LINEAR);
    basis_build_texture_array_file(tMetallicRoughnessPaths, T_LAYER_COUNT, T_DETAIL_SIZE, false,
                                   T_ARM_BASIS_MOBILE, BASIS_FORMAT_XUASTC_8X8 | BASIS_FLAG_LINEAR);
#endif
    tp.albedoLayers = basis_load_or_build_texture_array(tAlbedoPaths, T_LAYER_COUNT, T_ALBEDO_SIZE, true,
                                                        T_ALBEDO_BASIS, BASIS_FORMAT_UASTC,
                                                        "TerrainAlbedo");
    tp.normalLayers = basis_load_or_build_texture_array(tNormalPaths, T_LAYER_COUNT, T_DETAIL_SIZE, false,
                                                        T_NORMAL_BASIS, BASIS_FORMAT_UASTC | BASIS_FLAG_LINEAR,
                                                        "TerrainNormal");
    tp.armLayers = basis_load_or_build_texture_array(tMetallicRoughnessPaths, T_LAYER_COUNT, T_DETAIL_SIZE, false,
                                                     T_ARM_BASIS, BASIS_FORMAT_UASTC | BASIS_FLAG_LINEAR,
                                                     "TerrainARM");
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

static void ApplyDigStep(PendingDig* dig)
{
    dig->left--;
    Terrain_SculptSphere(dig->center, dig->radius, -dig->step, dig->softness);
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

// todo physics raycast
s32 tRaycast(float3 origin, float3 dir, f32 maxDist, u32 maxLod, BVHHit* hit) {
    (void)origin; (void)dir; (void)maxDist; (void)maxLod; (void)hit;
    return 0;
}

s32 tRaycastField(float3 origin, float3 dir, f32 maxDist, BVHHit* hit)
{
    if (!tGetEnabled()) return 0;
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
            hit->triIndex = 0u;
            hit->groupLocalID = 0xFFFFFFFFu;
            hit->groupIdx = 0u;
            hit->skinnedSet = 0xFFFFFFFFu;
            hit->bundleIdx = 0xFFFFFFFFu;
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
    CTexPushKey(&w, "island_radius");  CTexPushF32(&w, params->islandRadius);
    CTexPushKey(&w, "island_falloff"); CTexPushF32(&w, params->islandFalloff);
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
        else if (CTexKeyIs(&r, "island_radius"))  params.islandRadius   = CTexReadF32(&r);
        else if (CTexKeyIs(&r, "island_falloff")) params.islandFalloff  = CTexReadF32(&r);
        else AX_WARN("terrain file unknown key '%s': %s", r.key, path);
    }
    if (r.failed) AX_WARN("terrain file partially loaded: %s", path);
    CTexReaderClose(&r);

    char chunksPath[512];
    StringCopy(path, chunksPath, sizeof(chunksPath));
    ChangeExtension(chunksPath, StringLength(chunksPath), "chunks");
    Terrain_LoadEditChunks(chunksPath);
    ChangeExtension(chunksPath, StringLength(chunksPath), "foliage");
    Foliage_Load(chunksPath);
    Terrain_CreateWorld(&params);
}
