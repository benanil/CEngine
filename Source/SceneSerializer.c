// .scene text save/load: line separated description of a scene's bundles, entities,
// lights and texture tables, with the texture pages dumped raw in the platform's gpu
// format (.ctex) so loading skips transcoding and packing entirely. basis baking of
// the pages moves to the game build step
#include "Include/SceneSerializer.h"
#include "Include/AssetManager.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/FileSystem.h"
#include "Include/Algorithm.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Random.h"
#include "Include/Rendering.h"
#include "Include/Bitset.h"
#include "Include/ParallelFor.h"
#include "Math/Bitpack.h"

#define SCENE_FILE_VERSION 11 // 11: atlases hold each image once per class (cross bundle dedup)

// first descriptors of a texture system are the built in defaults (TextureSystem.c)
enum { SceneSer_DefaultDescriptors = 4 };

static const char* const kAtlasSuffix[TextureClass_Count] = { "_albedo.ctex", "_normal.ctex", "_mr.ctex" };

/*//////////////////////////////////////////////////////////////////////////*/
/*                            Text Read / Write                             */
/*//////////////////////////////////////////////////////////////////////////*/


static v128f SceneUnpackLegacyScaleXY11Z10(u32 packed)
{
    v128u i = VeciSrl(VeciSet1(packed), VeciSetR(0, 11, 22, 31));
    i = VeciAnd(i, VeciSetR(0x7FF, 0x7FF, 0x3FF, 0));
    return VecMul(VecI32ToF32(i), VecSetR(1.0f / 2047.0f, 1.0f / 2047.0f, 1.0f / 1023.0f, 0.0f));
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                                  Save                                    */
/*//////////////////////////////////////////////////////////////////////////*/

// warning this has missing attributes, and last one is indexbuffer size
static void WritePrimBuffer(AFile file, const char* name, char* buffer, const APrimitive* p, void* data, size_t size)
{
    char line[64] = {};
    s32 nameLen = (u32)StringLength(name);
    MemCopy(line, name, nameLen);
    line[nameLen++] = ':';
    u64 base64NumBytes = EncodeBase64(buffer, (u8*)data, size);
    WEnd(file, line, WInt(line + nameLen, (s64)base64NumBytes));
    AFileWrite(buffer, base64NumBytes, file, 1);
    AFileWrite("\n", 1, file, 1);
}

static void ReadPrimitiveBuffer(AFile file, void* dst)
{
    char line[64] = {};
    if (!AFileReadLine(line, sizeof(line), file))
        return;
    s64 base64NumBytes;
    ParseNumberI64(line, &base64NumBytes);
    // AFileSeek(1, file);// skip newline
    char* encodedTmp = AllocTLSF((size_t)base64NumBytes + 1);
    AFileRead(encodedTmp, base64NumBytes, file, 1);
    encodedTmp[base64NumBytes] = '\0';
    // Decode directly into target buffer
    DecodeBase64((char*)dst, encodedTmp, base64NumBytes);
    DeAllocTLSF(encodedTmp);
    AFileReadLine(line, sizeof(line), file);
}

static void WriteProceduralMaterials(const SceneBundle* bundle, AFile file)
{
    AFileWriteInt(file, (s64)bundle->numImages, true);
    for (s32 i = 0; i < bundle->numImages; i++)
    {
        const char* imagePath = bundle->images[i].path ? bundle->images[i].path : "";
        AFileWrite((void*)imagePath, StringLength(imagePath), file, 1);
        AFileWrite("\n", 1, file, 1);
    }
    AFileWriteInt(file, (s64)bundle->numMaterials, true);
    for (s32 m = 0; m < bundle->numMaterials; m++)
    {
        const AMaterial* material = &bundle->materials[m];
        u32 cutoffBits;
        MemCopy(&cutoffBits, &material->alphaCutoff, sizeof(cutoffBits));
        AFileWriteInt(file, (s64)material->baseColorTexture.index, true);
        AFileWriteInt(file, (s64)material->textures[0].index, true);
        AFileWriteInt(file, (s64)material->metallicRoughnessTexture.index, true);
        AFileWriteInt(file, (s64)material->metallicFactor, true);
        AFileWriteInt(file, (s64)material->roughnessFactor, true);
        AFileWriteInt(file, (s64)material->baseColorFactor, true);
        AFileWriteInt(file, (s64)cutoffBits, true);
        AFileWriteInt(file, (s64)material->alphaMode, true);
        AFileWriteInt(file, (s64)(material->doubleSided ? 1 : 0), true);
    }
}

static bool ReadLineI64(AFile file, s64* out)
{
    char line[64] = {};
    if (!AFileReadLine(line, sizeof(line), file)) return false;
    ParseNumberI64(line, out);
    return true;
}

static void ReadProceduralMaterials(AFile file, SceneBundle* bundle)
{
    s64 numImages = 0, numMaterials = 0;
    if (!ReadLineI64(file, &numImages)) return;
    for (s64 i = 0; i < numImages; i++)
    {
        char imagePath[1024];
        s32 len = AFileReadLine(imagePath, sizeof(imagePath), file);
        imagePath[len > 0 ? len : 0] = '\0';
        SceneBundle_AddImageFile(bundle, imagePath);
    }
    if (!ReadLineI64(file, &numMaterials)) return;
    for (s64 m = 0; m < numMaterials; m++)
    {
        s64 v[9] = {};
        for (s32 k = 0; k < 9; k++)
            if (!ReadLineI64(file, &v[k])) return;

        MaterialDesc desc = MaterialDesc_Default();
        u32 index = SceneBundle_AddMaterial(bundle, &desc);
        if (index == MATERIAL_INDEX_INVALID) continue;
        AMaterial* material = &bundle->materials[index];
        u32 cutoffBits = (u32)v[6];
        material->baseColorTexture.index         = (u16)v[0];
        material->textures[0].index              = (u16)v[1];
        material->metallicRoughnessTexture.index = (u16)v[2];
        material->metallicFactor                 = (u16)v[3];
        material->roughnessFactor                = (u16)v[4];
        material->baseColorFactor                = (u32)v[5];
        material->diffuseColor                   = (u32)v[5];
        MemCopy(&material->alphaCutoff, &cutoffBits, sizeof(cutoffBits));
        material->alphaMode                      = (AMaterialAlphaMode)v[7];
        material->doubleSided                    = v[8] != 0;
    }
}

static void WriteProceduralBundle(const SceneBundleRef* ref, AFile file)
{
    const APrimitive* p = &ref->bundle->meshes[0].primitives[0];
    size_t maxRawBytes = Maxu64(sizeof(v128f) * p->numVertices, sizeof(u32) * p->numIndices);
    size_t maxBase64Bytes = 4 * ((maxRawBytes + 2) / 3) + 1;
    char* buffer = AllocTLSF(maxBase64Bytes);
    AFileWriteInt(file, (s64)p->numVertices, true);
    AFileWriteInt(file, (s64)p->numIndices , true);
    s32 pathLen = StringLength(ref->path);
    ref->path[pathLen] = '\n';
    AFileWrite(ref->path, pathLen + 1, file, 1);
    ref->path[pathLen] = '\0';
    WritePrimBuffer(file, "positions", buffer, p, p->Attributes[AAttribIdx_POSITION]  , sizeof(float3) * p->numVertices);
    WritePrimBuffer(file, "texcoords", buffer, p, p->Attributes[AAttribIdx_TEXCOORD_0], sizeof(float2) * p->numVertices);
    WritePrimBuffer(file, "normals"  , buffer, p, p->Attributes[AAttribIdx_NORMAL]    , sizeof(float3) * p->numVertices);
    WritePrimBuffer(file, "tangents" , buffer, p, p->Attributes[AAttribIdx_TANGENT]   , sizeof(v128f ) * p->numVertices);
    WritePrimBuffer(file, "indices"  , buffer, p, p->indices, sizeof(u32) * p->numIndices);
    DeAllocTLSF(buffer);
    WriteProceduralMaterials(ref->bundle, file);
}

static SceneBundle* ReadProceduralBundle(AFile file, s32 version, char* nameBuffer)
{
    char line[64] = {};
    s32 numVertex, numIndex;

    if (!AFileReadLine(line, sizeof(line), file)) return NULL;
    ParsePositiveNumber(line, &numVertex);
    if (!AFileReadLine(line, sizeof(line), file)) return NULL;
    ParsePositiveNumber(line, &numIndex);
    MeshBuilder builder = MeshBuilder_Create(numVertex, numIndex, "RuntimeMesh");
    s32 nameLen = AFileReadLine(nameBuffer, 1024, file);
    nameBuffer[nameLen] = '\0';
    
    ReadPrimitiveBuffer(file, builder.positions);
    ReadPrimitiveBuffer(file, builder.texCoords);
    ReadPrimitiveBuffer(file, builder.normals);
    ReadPrimitiveBuffer(file, builder.tangents);
    ReadPrimitiveBuffer(file, builder.indices);
    if (version >= 10) ReadProceduralMaterials(file, builder.bundle);
    return builder.bundle;
}

static bool IsEntitySaved(const Entity* entity)
{
    return (EntityGetFlags(entity) & EntityFlags_Transient) == 0;
}

static u32 CountSavedEntities(const RenderSet* set, Range range)
{
    u32 count = 0;
    for (u32 g = range.start; g < range.start + range.count; g++)
    {
        const PrimitiveGroup* group = &set->primitiveGroups[g];
        for (u32 e = 0; e < group->numEntities; e++)
            count += IsEntitySaved(&set->entities[group->entityOffset + e]);
    }
    return count;
}

static bool IsBundleSaved(const Scene* scene, const SceneBundleRef* ref)
{
    if (!ref->bundle) return false;
    if (!ref->isTransient) return true;
    const RenderSet* set = SceneBundleRef_IsSkinned(ref) ? &scene->skinnedSet : &scene->surfaceSet;
    return CountSavedEntities(set, set->bundlePrimRange[ref->renderIdx]) > 0u;
}

static u32* BuildSavedGroupRemap(const Scene* scene, RenderKind kind)
{
    const RenderSet* set = kind == RenderKind_Skinned ? &scene->skinnedSet : &scene->surfaceSet;
    u32* remap = (u32*)AllocZeroTLSF(Maxu32(set->numGroups, 1u), sizeof(u32));
    u32 next = 1u;
    for (u32 b = 0; b < scene->numBundles; b++)
    {
        const SceneBundleRef* ref = &scene->bundleRefs[b];
        if (ref->kind != kind || !IsBundleSaved(scene, ref)) continue;
        Range range = set->bundlePrimRange[ref->renderIdx];
        for (u32 g = 0; g < range.count; g++)
            remap[range.start + g] = next++;
    }
    return remap;
}

s32 SceneSerializer_Save(Scene* scene, const char* path)
{
    double startTime = TimeSinceStartup();
    TextureSystem* ts = &scene->textureSystem;

    // dump the page atlases raw in the gpu format, the text file references them by
    // name. empty scenes (only default descriptors) skip the dumps entirely
    char atlasPath[TextureClass_Count][1024];
    s32 atlasBaked[TextureClass_Count] = { 0, 0, 0 };

    if (ts->compressed && ts->numDescriptors > SceneSer_DefaultDescriptors)
    {
        for (u32 c = 0; c < TextureClass_Count; c++)
        {
            ChangeExtAndCopy(path, kAtlasSuffix[c], atlasPath[c], sizeof(atlasPath[c]));
            atlasBaked[c] = TextureSystem_SaveBakedClass(ts, c, atlasPath[c]);
        }
    }
    else if (!ts->compressed)
        AX_WARN("texture pages are not block compressed, scene saves without page dumps");

    // write the text to a tmp file, swap it in when complete
    char tmpPath[1024];
    int pathLen = StringLength(path);
    if (pathLen + 5 > (int)sizeof(tmpPath)) return 0;
    MemCopy(tmpPath, path, pathLen);
    MemCopy(tmpPath + pathLen, ".tmp", 5);

    // binary write keeps the file free of the text mode utf8 BOM
    AFile file = AFileOpen(tmpPath, AOpenFlag_WriteBinary);
    if (!AFileExist(file)) return 0;

    char* line = ArenaAllocGlobal(1024 * 1024);
    char* p;

    p = WStr(line, "axscene");
    p = WInt(p, SCENE_FILE_VERSION);
    WEnd(file, line, p);

    p = WStr(line, "sun");
    p = WFlt(p, g_RenderSettings.sunYaw);
    p = WFlt(p, g_RenderSettings.sunPitch);
    WEnd(file, line, p);

    for (u32 c = 0; c < TextureClass_Count; c++)
    {
        p = WStr(line, "atlas");
        p = WInt(p, (s64)c);
        p = WInt(p, atlasBaked[c] > 0 ? (s64)ts->classes[c].openPages : 0);
        p = WStr(p, " ");
        p = WStr(p, atlasBaked[c] > 0 ? GetFileName(atlasPath[c]) : "-");
        WEnd(file, line, p);
    }

    // bundle indices are stable handles and may contain holes; persist only the live bundles,
    // a reload re-adds them sequentially into a hole-free scene.
    // skip procedural meshes as well
    u32 liveBundles = 0;
    for (u32 b = 0; b < scene->numBundles; b++)
    {
        const SceneBundleRef* ref = &scene->bundleRefs[b];
        liveBundles += IsBundleSaved(scene, ref);
    }

    p = WStr(line, "bundles");
    p = WInt(p, (s64)liveBundles);
    WEnd(file, line, p);
    for (u32 b = 0; b < scene->numBundles; b++)
    {
        const SceneBundleRef* ref = &scene->bundleRefs[b];
        if (!IsBundleSaved(scene, ref)) continue;
        p = WStr(line, "bundle");
        p = WInt(p, ref->kind == RenderKind_Skinned ? 1 : 0);
        p = WInt(p, (s64)ref->materialOffset);
        p = WInt(p, (s64)ref->bundle->numMaterials);
        MeshType meshType = IsBundlePrimitive(ref->bundle);
        meshType = ref->isRuntime && meshType == MeshType_Default ? MeshType_Runtime : meshType;

        p = WInt(p, (s64)meshType);
        if (meshType == MeshType_Runtime)
        {
            WEnd(file, line, p);
            WriteProceduralBundle(ref, file);
        }
        else
        {
            WEnd(file, line, WStr(p, ref->path));
        }
    }

    p = WStr(line, "descriptors");
    p = WInt(p, (s64)ts->numDescriptors);
    WEnd(file, line, p);
    for (u32 i = 0; i < ts->numDescriptors; i++)
    {
        const TextureDescriptor* desc = &ts->descriptors[i];
        p = WStr(line, "desc");
        p = WInt(p, (s64)desc->pageIndex);
        p = WInt(p, (s64)(u32)(desc->uvBias.x  * TEXTURE_PAGE_SIZE + 0.5f));
        p = WInt(p, (s64)(u32)(desc->uvBias.y  * TEXTURE_PAGE_SIZE + 0.5f));
        p = WInt(p, (s64)(u32)(desc->uvScale.x * TEXTURE_PAGE_SIZE + 0.5f));
        p = WInt(p, (s64)(u32)(desc->uvScale.y * TEXTURE_PAGE_SIZE + 0.5f));
        p = WInt(p, (s64)desc->flags);
        WEnd(file, line, p);
    }

    p = WStr(line, "materials");
    p = WInt(p, (s64)ts->materialWatermark);
    WEnd(file, line, p);
    for (u32 i = 0; i < ts->materialWatermark; i++)
    {
        const MaterialGPU* material = &ts->materials[i];
        p = WStr(line, "mat");
        p = WInt(p, (s64)material->albedoDescriptor);
        p = WInt(p, (s64)material->normalDescriptor);
        p = WInt(p, (s64)material->metallicRoughnessDescriptor);
        p = WInt(p, (s64)material->flags);
        p = WInt(p, (s64)material->baseColorFactor);
        p = WInt(p, (s64)material->metallicRoughnessFactor);
        WEnd(file, line, p);
    }

    p = WStr(line, "lights");
    p = WInt(p, (s64)scene->numLights);
    WEnd(file, line, p);
    for (u32 i = 0; i < scene->numLights; i++)
    {
        const LightGPU* light = &scene->lights[i];
        p = WStr(line, "light");
        p = WInt(p, (s64)light->type);
        p = WInt(p, (s64)light->flags);
        for (u32 k = 0; k < 4u; k++) p = WFlt(p, light->positionRadius[k]);
        f32 directionCone[4];
        f32 colorIntensity[4];
        LightGPU_GetDirectionCone(light, directionCone);
        LightGPU_GetColor3(light, colorIntensity);
        colorIntensity[3] = LightGPU_GetIntensity(light);
        for (u32 k = 0; k < 4u; k++) p = WFlt(p, directionCone[k]);
        for (u32 k = 0; k < 4u; k++) p = WFlt(p, colorIntensity[k]);
        WEnd(file, line, p);
    }

    // raw render set entities in (group, local) order, the dense layout reproduces on load.
    // rotation and scale stay in their packed forms so the round trip is exact
    for (u32 s = 0; s < 2u; s++)
    {
        const RenderSet* set = s == 0u ? &scene->surfaceSet : &scene->skinnedSet;
        Range allGroups = { 0u, set->numGroups };
        u32* remap = BuildSavedGroupRemap(scene, s == 0u ? RenderKind_Surface : RenderKind_Skinned);
        p = WStr(line, "entities");
        p = WInt(p, (s64)s);
        p = WInt(p, (s64)CountSavedEntities(set, allGroups));
        WEnd(file, line, p);

        for (u32 g = 0; g < set->numGroups; g++)
        {
            const PrimitiveGroup* group = &set->primitiveGroups[g];
            for (u32 e = 0; e < group->numEntities; e++)
            {
                const Entity* entity = &set->entities[group->entityOffset + e];
                if (!IsEntitySaved(entity)) continue;
                u32 sparseId = EntityGetSparseID(entity);
                SparseData* sparseData = &set->sparseData[sparseId];
                AX_ALIGN(16) float position[4];
                VecStore(position, entity->position);

                p = WStr(line, "ent");
                p = WInt(p, (s64)remap[g]);
                for (u32 k = 0; k < 3u; k++) p = WFlt(p, position[k]);
                p = WInt(p, (s64)(u32)(entity->rotation & 0xFFFFFFFFull));
                p = WInt(p, (s64)(u32)(entity->rotation >> 32u));
                p = WInt(p, (s64)entity->scale);
                p = WInt(p, (s64)sparseId);
                p = WInt(p, (s64)EntityGetFlags(entity));
                p = WInt(p, (s64)sparseData->subNodeCount);
                for (s32 i = 0; i < sparseData->subNodeCount; i++)
                    p = WInt(p, set->subNodes[sparseData->subNodeOffset + i]);
                p = WInt(p, (s64)sparseData->parent);
                WEnd(file, line, p);
            }
        }
        DeAllocTLSF(remap);
    }

    // physics overrides: only surface entities whose body deviates from the default
    // static-mesh collider. reapplied on load once the async collider build finishes.
    const RenderSet* surfaceSet = &scene->surfaceSet;
    u32 physCount = 0;
    for (u32 g = 0; g < surfaceSet->numGroups; g++)
    {
        const PrimitiveGroup* group = &surfaceSet->primitiveGroups[g];
        for (u32 e = 0; e < group->numEntities; e++)
        {
            ScenePhysicsRecord rec;
            const Entity* entity = &surfaceSet->entities[group->entityOffset + e];
            if (!IsEntitySaved(entity)) continue;
            physCount += Physics_GetEntityOverride(scene, EntityGetSparseID(entity), &rec);
        }
    }

    p = WStr(line, "physics");
    p = WInt(p, (s64)physCount);
    WEnd(file, line, p);
    for (u32 g = 0; g < surfaceSet->numGroups; g++)
    {
        const PrimitiveGroup* group = &surfaceSet->primitiveGroups[g];
        for (u32 e = 0; e < group->numEntities; e++)
        {
            ScenePhysicsRecord rec;
            const Entity* entity = &surfaceSet->entities[group->entityOffset + e];
            if (!IsEntitySaved(entity) || !Physics_GetEntityOverride(scene, EntityGetSparseID(entity), &rec))
                continue;
            p = WStr(line, "phys");
            p = WInt(p, (s64)rec.sparseIdx);
            p = WInt(p, (s64)rec.bodyType);
            p = WInt(p, (s64)rec.shapeType);
            p = WInt(p, (s64)rec.fixedRotation);
            p = WFlt(p, rec.friction);
            p = WFlt(p, rec.restitution);
            p = WFlt(p, rec.density);
            p = WFlt(p, rec.linearDamping);
            p = WFlt(p, rec.angularDamping);
            p = WFlt(p, rec.gravityScale);
            p = WFlt(p, rec.sleepThreshold);
            WEnd(file, line, p);
        }
    }

    ArenaPopGlobal(1024 * 1024); // line
    AFileClose(file);
    RemoveFile(path);
    RenameFile(tmpPath, path);
    AX_LOG("scene saved: %s bundles=%d entities=%d lights=%d %.2fs",
           path, liveBundles, scene->surfaceSet.numEntities + scene->skinnedSet.numEntities,
           scene->numLights, TimeSinceStartup() - startTime);
    return 1;
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                                  Load                                    */
/*//////////////////////////////////////////////////////////////////////////*/


// reads one line and checks it starts with the expected keyword. the line keeps its
// trailing newline from AFileReadLine, trim it so path tails parse clean.
// out: token tail or NULL
static const char* ReadRecord(AFile file, char* buffer, int bufferSize, const char* keyword)
{
    int len = AFileReadLine(buffer, bufferSize, file);
    if (len <= 0)
    {
        AX_WARN("scene record missing, expected '%s'", keyword);
        return NULL;
    }
    while (len > 0 && (buffer[len - 1] == '\n' || buffer[len - 1] == '\r' || buffer[len - 1] == ' '))
        buffer[--len] = '\0';
    int keyLen = StringLength(keyword);
    if (len < keyLen || !StringEqual(buffer, keyword, keyLen))
    {
        AX_WARN("scene record mismatch, expected '%s' got '%.48s'", keyword, buffer);
        return NULL;
    }
    return buffer + keyLen;
}

static s32 ParseSceneFile(const char* path, SceneFileData* data)
{
    AFile file = AFileOpen(path, AOpenFlag_ReadBinary);
    if (!AFileExist(file))
    {
        AX_ERROR("scene file not found: %s", path);
        return 0;
    }

    char baseDir[1024];
    const int lineSize = 1024 * 1024;
    char* line = ArenaAllocGlobal(lineSize); // up to 65k integers in subNodes 
    const char* p;
    GetBaseDir(path, baseDir);
    s32 baseLen = StringLength(baseDir);

    u32 version = 0;
    if (!(p = ReadRecord(file, line, lineSize, "axscene")))
    {
        // tolerate a utf8 BOM in front of the first record (text mode writers add one)
        bool bom = line[0] == '\xEF' && line[1] == '\xBB' && line[2] == '\xBF' &&
                   StringEqual(line + 3, "axscene", 7);
        if (!bom) goto fail;
        p = line + 3 + 7;
    }
    RU32(p, &version);
    if (version > SCENE_FILE_VERSION)
    {
        AX_ERROR("scene file version %d not supported: %s", version, path);
        AFileClose(file);
        return 0;
    }

    // older atlas dumps pack shared images once per bundle, repack them so the next save is compact
    data->staleAtlas = version < 11;

    if (!(p = ReadRecord(file, line, lineSize, "sun"))) goto fail;
    p = RFlt(p, &data->sunYaw);
    RFlt(p, &data->sunPitch);

    for (u32 c = 0; c < TextureClass_Count; c++)
    {
        u32 classIdx = 0;
        if (!(p = ReadRecord(file, line, lineSize, "atlas"))) goto fail;
        p = RU32(p, &classIdx);
        p = RU32(p, &data->atlasLayers[c]);
        while (*p == ' ') p++;
        data->atlasPath[c][0] = '\0';
        if (data->atlasLayers[c] > 0u && *p && *p != '-')
        {
            int nameLen = StringLength(p);
            if (baseLen + nameLen + 1 <= (int)sizeof(data->atlasPath[c]))
            {
                MemCopy(data->atlasPath[c], baseDir, baseLen);
                MemCopy(data->atlasPath[c] + baseLen, p, nameLen + 1);
            }
        }
    }

    if (!(p = ReadRecord(file, line, lineSize, "bundles"))) goto fail;
    RU32(p, &data->numBundles);
    if (data->numBundles > MAX_SCENE_BUNDLES) goto fail;
    data->bundlePaths       = (char*)CDAllocTLSF((u64)Maxu32(data->numBundles, 1u) * 1024u);
    data->bundleSkinned     = (u32*)CDAllocTLSF(Maxu32(data->numBundles, 1u) * sizeof(u32));
    data->bundleMaterialOff = (u32*)CDAllocTLSF(Maxu32(data->numBundles, 1u) * sizeof(u32));
    data->runtimeBundles    = (SceneBundle**)CDAllocTLSF(Maxu32(data->numBundles, 1u) * sizeof(SceneBundle*));
    for (u32 b = 0; b < data->numBundles; b++)
    {
        u32 numMaterials = 0;
        if (!(p = ReadRecord(file, line, lineSize, "bundle"))) 
            goto fail;
        p = RU32(p, &data->bundleSkinned[b]);
        p = RU32(p, &data->bundleMaterialOff[b]);
        p = RU32(p, &numMaterials);
        u32 meshType; // MeshType
        p = RU32(p, &meshType);
        char* nameBuffer = data->bundlePaths + ((u64)b * 1024u);
        if (meshType == MeshType_Runtime)
        {
            data->runtimeBundles[b] = ReadProceduralBundle(file, version, nameBuffer);
            continue;
        }
        else if (meshType > MeshType_Runtime) // unit mesh
        {
            data->runtimeBundles[b] = GetUnitPrimitive(meshType);
            if (numMaterials != (u32)data->runtimeBundles[b]->numMaterials)
                data->staleMaterials = true;
            const char* name = GetPrimitiveName(meshType);
            MemCopy(nameBuffer, name, StringLength(name) + 1);
            continue;
        }

        char* bundlePath = data->bundlePaths + (u64)b * 1024u;
        while (*p == ' ') p++;
        int nameLen = StringLength(p);
        if (nameLen <= 0 || nameLen >= 1024) 
            goto fail;
        MemCopy(bundlePath, p, nameLen + 1);
    }

    if (!(p = ReadRecord(file, line, lineSize, "descriptors")))
        goto fail;
    RU32(p, &data->numDescriptors);
    if (data->numDescriptors > MAX_TEXTURE_DESCRIPTORS) goto fail;
    data->descriptors = (TextureDescriptor*)AllocTLSF(Maxu32(data->numDescriptors, 1u) * sizeof(TextureDescriptor));
    for (u32 i = 0; i < data->numDescriptors; i++)
    {
        u32 page = 0, x = 0, y = 0, w = 0, h = 0, flags = 0;
        if (!(p = ReadRecord(file, line, lineSize, "desc")))
            goto fail;
        p = RU32(p, &page);
        p = RU32(p, &x);
        p = RU32(p, &y);
        p = RU32(p, &w);
        p = RU32(p, &h);
        RU32(p, &flags);
        TextureDescriptor* desc = &data->descriptors[i];
        desc->pageIndex = page;
        desc->flags = flags;
        desc->uvBias.x  = (float)x / (float)TEXTURE_PAGE_SIZE;
        desc->uvBias.y  = (float)y / (float)TEXTURE_PAGE_SIZE;
        desc->uvScale.x = (float)w / (float)TEXTURE_PAGE_SIZE;
        desc->uvScale.y = (float)h / (float)TEXTURE_PAGE_SIZE;
    }

    if (!(p = ReadRecord(file, line, lineSize, "materials")))
        goto fail;
    RU32(p, &data->materialWatermark);
    if (data->materialWatermark > MAX_GPU_MATERIALS) goto fail;
    data->materials = (MaterialGPU*)AllocTLSF(Maxu32(data->materialWatermark, 1u) * sizeof(MaterialGPU));
    for (u32 i = 0; i < data->materialWatermark; i++)
    {
        MaterialGPU* material = &data->materials[i];
        if (!(p = ReadRecord(file, line, lineSize, "mat")))
            goto fail;
        u32 albedoDescriptor = 0u;
        u32 normalDescriptor = 0u;
        u32 metallicRoughnessDescriptor = 0u;
        u32 flags = 0u;
        p = RU32(p, &albedoDescriptor);
        p = RU32(p, &normalDescriptor);
        p = RU32(p, &metallicRoughnessDescriptor);
        p = RU32(p, &flags);
        p = RU32(p, &material->baseColorFactor);
        RU32(p, &material->metallicRoughnessFactor);
        material->albedoDescriptor = (u16)albedoDescriptor;
        material->normalDescriptor = (u16)normalDescriptor;
        material->metallicRoughnessDescriptor = (u16)metallicRoughnessDescriptor;
        material->flags = (u16)flags;
    }

    if (!(p = ReadRecord(file, line, lineSize, "lights")))
        goto fail;
    RU32(p, &data->numLights);
    if (data->numLights > MAX_SCENE_LIGHTS)
        goto fail;
    data->lights = (LightGPU*)AllocTLSF(Maxu32(data->numLights, 1u) * sizeof(LightGPU));
    for (u32 i = 0; i < data->numLights; i++)
    {
        LightGPU* light = &data->lights[i];
        if (!(p = ReadRecord(file, line, lineSize, "light")))
            goto fail;
        u32 type = 0u;
        u32 flags = 0u;
        p = RU32(p, &type);
        p = RU32(p, &flags);
        for (u32 k = 0; k < 4u; k++) p = RFlt(p, &light->positionRadius[k]);
        f32 directionCone[4];
        f32 colorIntensity[4];
        for (u32 k = 0; k < 4u; k++) p = RFlt(p, &directionCone[k]);
        for (u32 k = 0; k < 4u; k++) p = RFlt(p, &colorIntensity[k]);
        LightGPU_SetDirectionCone(light, directionCone);
        LightGPU_SetColor3(light, colorIntensity);
        LightGPU_SetIntensity(light, colorIntensity[3]);
        light->type = (u8)type;
        light->flags = (u8)flags;
        light->shadowIndex = LIGHT_SHADOW_INDEX_INVALID;
    }

    for (u32 s = 0; s < 2; s++)
    {
        u32 setIdx = 0;
        if (!(p = ReadRecord(file, line, lineSize, "entities")))
            goto fail;
        p = RU32(p, &setIdx);
        RU32(p, &data->numEntities[s]);
        if (setIdx != s || data->numEntities[s] > (s == 1u ? MAX_ANIM_INSTANCES : MAX_ENTITY)) goto fail;
        data->entities[s] = (SceneEntRecord*)AllocTLSF(Maxu32(data->numEntities[s], 1u) * sizeof(SceneEntRecord));
        data->subNodes[s] = AllocTLSF(data->numEntities[s] * sizeof(u16));
        u32 subNodeOffset = 0;
        for (u32 i = 0; i < data->numEntities[s]; i++)
        {
            SceneEntRecord* record = &data->entities[s][i];
            u32 rotLo = 0, rotHi = 0;
            if (!(p = ReadRecord(file, line, lineSize, "ent"))) 
                goto fail;
            p = RU32(p, &record->primGroupIdx);
            if (version <= 6) record->primGroupIdx++;
            for (u32 k = 0; k < 3u; k++) p = RFlt(p, &record->position[k]);
            p = RU32(p, &rotLo);
            p = RU32(p, &rotHi);
            record->rotation = (u64)rotLo | ((u64)rotHi << 32u);
            record->scale = 0;
            p = RU64(p, &record->scale);

            p = RU32(p, &record->sparseIdx);
            record->flags = EntityFlags_ColliderEnabled;
            p = RU32(p, &record->flags);

            if (version >= 8)
            {
                p = RU32(p, &record->subNodeCount);
                record->subNodeOffset = subNodeOffset;
                for (s32 k = 0; k < record->subNodeCount; k++)
                    p = RU16(p, &data->subNodes[s][subNodeOffset++]);
            }
            else 
                record->subNodeOffset = record->subNodeCount = 0;

            if (version >= 9)
                p = RU32(p, &record->parent);
            else
                record->parent = 0;
        }
    }

    if (!(p = ReadRecord(file, line, lineSize, "physics")))
        goto fail;
    RU32(p, &data->numPhysics);
    if (data->numPhysics > MAX_ENTITY) 
        goto fail;
    data->physics = (ScenePhysicsRecord*)AllocTLSF(Maxu32(data->numPhysics, 1u) * sizeof(ScenePhysicsRecord));
    for (u32 i = 0; i < data->numPhysics; i++)
    {
        ScenePhysicsRecord* rec = &data->physics[i];
        if (!(p = ReadRecord(file, line, lineSize, "phys")))
            goto fail;
        p = RU32(p, &rec->sparseIdx);
        p = RU32(p, &rec->bodyType);
        p = RU32(p, &rec->shapeType);
        p = RU32(p, &rec->fixedRotation);
        p = RFlt(p, &rec->friction);
        p = RFlt(p, &rec->restitution);
        p = RFlt(p, &rec->density);
        p = RFlt(p, &rec->linearDamping);
        p = RFlt(p, &rec->angularDamping);
        p = RFlt(p, &rec->gravityScale);
        p = RFlt(p, &rec->sleepThreshold);
    }
    ArenaPopGlobal(lineSize);
    AFileClose(file);
    return 1;
fail:
    ArenaPopGlobal(lineSize);
    AX_ERROR("scene file parse failed: %s", path);
    AFileClose(file);
    return 0;
}

static void BuildColliderEndCallback(void* data, s32 result)
{
    Scene* scene = (Scene*)data;
    Physics_ApplyPendingOverrides(scene); // no-op when nothing was persisted
    scene->physics.ready = true;
}

void SceneFileData_Destroy(SceneFileData* data)
{
    if (PTR_VALID(data->bundlePaths))    DeAllocTLSF(data->bundlePaths);
    if (PTR_VALID(data->bundleSkinned))  DeAllocTLSF(data->bundleSkinned);
    if (PTR_VALID(data->runtimeBundles)) DeAllocTLSF(data->runtimeBundles);
    if (PTR_VALID(data->descriptors))    DeAllocTLSF(data->descriptors);
    if (PTR_VALID(data->materials))      DeAllocTLSF(data->materials);
    if (PTR_VALID(data->lights))         DeAllocTLSF(data->lights);
    MemSet(data, 0, sizeof(SceneFileData));
    DeAllocTLSF(data);
}

SceneFileData* SceneSerializer_LoadStage(const char* path)
{
    SceneFileData* data = AllocTLSFArray(SceneFileData, 1);
    MemsetZero(data, sizeof(*data));
    if (!ParseSceneFile(path, data))
    {
        SceneFileData_Destroy(data);
        return NULL;
    }

    bool restore = !data->staleMaterials && !data->staleAtlas && TextureSystem_DeviceCompressed() && data->numDescriptors >= SceneSer_DefaultDescriptors;
    for (u32 c = 0; c < TextureClass_Count && restore; c++)
        if (data->atlasLayers[c] > 0u && (data->atlasPath[c][0] == '\0' || !FileExist(data->atlasPath[c])))
            restore = false;
    data->textureMode = restore ? TextureMode_Restored : TextureMode_Stage;

    SceneBundleStage* stages = CAllocTLSFArray(SceneBundleStage, Maxu32(data->numBundles, 1u));
    data->stages = stages;
    for (u32 b = 0; b < data->numBundles; b++)
    {
        BundleDesc desc = {0};
        desc.path                = data->bundlePaths + ((u64)b * 1024u);
        desc.runtime             = PTR_VALID(data->runtimeBundles[b]) ? data->runtimeBundles[b] : NULL;
        desc.textureMode         = data->textureMode;
        desc.fixedMaterialOffset = !data->staleMaterials;
        desc.materialOffset      = data->bundleMaterialOff[b];
        SceneBundleStage_Init(&stages[b], &desc);
    }

    return data;
}

static bool SceneSerializer_LoadBundles(Scene* scene, SceneFileData* data, const char* path)
{
    SceneBundleStage* stages = data->stages;
    bool restored = false;

    if (data->textureMode == TextureMode_Restored)
    {
        const char* atlasPaths[TextureClass_Count];
        for (u32 c = 0; c < TextureClass_Count; c++)
            atlasPaths[c] = data->atlasLayers[c] > 0u ? data->atlasPath[c] : NULL;

        restored = TextureSystem_RestoreBaked(&scene->textureSystem, atlasPaths,
                                              data->descriptors, data->numDescriptors,
                                              data->materials, data->materialWatermark) != 0;
        if (restored)
        {
            scene->texturesBaked = 1;
            if (data->materialWatermark > scene->numMaterials)
                scene->numMaterials = data->materialWatermark;
        }
        else
        {
            AX_WARN("baked atlas restore failed, staging bundle images: %s", path);
            for (u32 b = 0; b < data->numBundles; b++)
                SceneBundleStage_LoadImages(&stages[b]);
        }
    }
    else AX_LOG("scene loaded through the slow path (no baked atlases): %s", path);

    bool ok = true;
    for (u32 b = 0; b < data->numBundles; b++)
    {
        if (Scene_PublishBundle(scene, &stages[b]) == INVALID_BUNDLE)
            ok = false;
    }

    DeAllocTLSF(stages);
    data->stages = NULL;
    return ok;
}

s32 SceneSerializer_Load(Scene* scene, const char* path, SceneFileData* data)
{
    double startTime = TimeSinceStartup();
    
    if (!data)
    {
        data = SceneSerializer_LoadStage(path);
        if (!data) return 0;
        ParallelFor(data->numBundles, 1u, SceneStageRange, data->stages);
    }

    if (!SceneSerializer_LoadBundles(scene, data, path))
    {
        return 0;
    }

    // entities restore straight into the render sets, records are in (group, local) order
    // so the dense layout and sparse ids come back exactly as saved
    for (u32 s = 0; s < 2u; s++)
    {
        bool isSkinned = s == 1u;
        RenderSet* set = s == 0u ? &scene->surfaceSet : &scene->skinnedSet;
        MemCopy(set->subNodes, data->subNodes[s], data->numEntities[s] * sizeof(u16));

        u32* primitiveCounts = (u32*)ArenaAllocGlobal(set->numGroups * sizeof(u32));
        MemSet(primitiveCounts, 0, set->numGroups * sizeof(u32));
        u32 validEntities = 0;

        for (u32 i = 0; i < data->numEntities[s]; i++)
        {
            const SceneEntRecord* record = &data->entities[s][i];
            if (record->primGroupIdx >= set->numGroups)
            {
                AX_WARN("scene entity group out of range: %d >= %d", record->primGroupIdx, set->numGroups);
                U16SetSetRange(set->subNodes, record->subNodeOffset, record->subNodeCount, 0);
                continue;
            }
            if (record->sparseIdx >= set->maxEntities)
            {
                AX_WARN("scene entity sparse id out of range: %d >= %d", record->sparseIdx, set->maxEntities);
                U16SetSetRange(set->subNodes, record->subNodeOffset, record->subNodeCount, 0);
                continue;
            }
            primitiveCounts[record->primGroupIdx]++;
            validEntities++;
        }

        u32 entityOffset = 0;
        for (u32 g = 0; g < set->numGroups; g++)
        {
            PrimitiveGroup* group = &set->primitiveGroups[g];
            group->entityOffset = entityOffset;
            u32 numEntities = primitiveCounts[g];
            group->numEntities = 0;
            entityOffset += numEntities;
        }
        set->numEntities = validEntities;
        primitiveCounts = NULL;
        ArenaPopGlobal(set->numGroups * sizeof(u32)); // primitiveCounts

        for (u32 i = 0; i < data->numEntities[s]; i++)
        {
            const SceneEntRecord* record = &data->entities[s][i];
            u32 groupIdx = record->primGroupIdx;
            if (groupIdx >= set->numGroups || record->sparseIdx >= set->maxEntities)
                continue;

            PrimitiveGroup* group = &set->primitiveGroups[groupIdx];
            u32 denseIdx = group->entityOffset + group->numEntities;
            Entity* entity = &set->entities[denseIdx];
            MemsetZero(entity, sizeof(entity));
            group->numEntities++;
            entity->position  = Vec3Load(record->position);
            entity->rotation  = record->rotation;
            entity->scale     = record->scale;
            EntitySetSparseID(entity, record->sparseIdx);
            EntitySetPrimitiveID(entity, groupIdx);
            EntitySetFlags(entity, record->flags);

            BitsetSet(set->sparseSlots, (s32)record->sparseIdx);
            // if (set->sparseData[record->sparseIdx].id == INVALID_ENTITY || denseIdx < set->sparseData[record->sparseIdx].id)
            SparseData* sparseData = &set->sparseData[record->sparseIdx];
            sparseData->subNodeOffset = record->subNodeOffset;
            sparseData->subNodeCount = record->subNodeCount;
            sparseData->parent = (u16)record->parent;
            sparseData->id = denseIdx;

            if (isSkinned)
            {
                u32 bundleIdx = Scene_FindBundleForRenderGroup(scene, RenderKind_Skinned, groupIdx);
                if (bundleIdx != INVALID_BUNDLE)
                {
                    GPUAnimationInstance instance;
                    instance.Idx8x4     = Scene_DefaultAnimation(scene, bundleIdx);
                    instance.ratioUnorm16x4[0] = 0;
                    instance.weightsUnorm8x4  = 255;
                    instance.neckSpineSnorm8x4 = 0;
                    instance.armSnorm8x4 = 0;
                    MemSet(instance.activeBoneBitset, 0, sizeof(u32) * 9);
                    AnimationSystem_SetInstance(&scene->animSystem, record->sparseIdx, instance);
                }
            }
        }
        RenderSet_Validate(set, isSkinned ? "load skinned" : "load surface");
    }

    if (data->numLights > 0)
        MemCopy(scene->lights, data->lights, data->numLights * sizeof(LightGPU));
    scene->numLights = data->numLights;

    g_RenderSettings.sunYaw   = data->sunYaw;
    g_RenderSettings.sunPitch = data->sunPitch;
    scene->renderDataDirty = 1;

    if (scene->physics.pending) DeAllocTLSF(scene->physics.pending);
    scene->physics.pending = NULL;
    scene->physics.numPending = 0;
    if (data->numPhysics > 0)
    {
        scene->physics.pending = AllocTLSFArray(ScenePhysicsRecord, data->numPhysics);
        if (scene->physics.pending)
        {
            MemCopy(scene->physics.pending, data->physics, data->numPhysics * sizeof(ScenePhysicsRecord));
            scene->physics.numPending = data->numPhysics;
        }
    }

    scene->physics.ready = false;
    // every mesh instance is static for now: give each a static rigid body with a triangle collider
    Physics_BuildStaticCollidersAsync(scene, BuildColliderEndCallback);

    AX_LOG("scene loaded: %s bundles=%d entities=%d lights=%d baked=%d %.2fs",
           path, scene->numBundles, scene->surfaceSet.numEntities + scene->skinnedSet.numEntities,
           scene->numLights, scene->texturesBaked, TimeSinceStartup() - startTime);
    
    SceneFileData_Destroy(data);
    return 1;
}
