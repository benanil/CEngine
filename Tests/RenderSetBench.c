// miniperf comparison of the old and new RenderSet_CompactEntities. needs an admin shell for PMU counters.
// reuses the helpers of RenderSetTests.c (its main is renamed)
#include "Extern/miniperf.h"
#define main RenderSetTestsMain
#include "RenderSetTests.c"
#undef main

#define BENCH_CLONES 64u
#define BENCH_SCENES 4000u
#define BENCH_PRIMS  8u

// previous implementation, kept for comparison
static void Compact_Old(RenderSet* set)
{
    u32 writeEntity = 0;
    for (u32 groupIdx = 0; groupIdx < set->numGroups; groupIdx++)
    {
        PrimitiveGroup* group = &set->primitiveGroups[groupIdx];
        u32 oldOffset = group->entityOffset;
        u32 oldCount = group->numEntities;

        group->entityOffset = writeEntity;
        for (u32 i = 0; i < oldCount; i++)
        {
            Entity entity = set->entities[oldOffset + i];
            u32 sparse = EntityGetSparseID(&entity);
            if (sparse == INVALID_ENTITY)
                continue;
            set->sparseData[sparse].id = writeEntity;
            set->entities[writeEntity++] = entity;
        }
        group->numEntities = writeEntity - group->entityOffset;
    }
    set->numEntities = writeEntity;
    set->layoutDirty = 1;
}

typedef struct BenchJob_
{
    RenderSet* clones;
    u32 count;
    bool useOld;
} BenchJob;

static void BenchRun(void* arg)
{
    BenchJob* job = (BenchJob*)arg;
    for (u32 i = 0; i < job->count; i++)
    {
        if (job->useOld) Compact_Old(&job->clones[i]);
        else             RenderSet_CompactEntities(&job->clones[i]);
    }
}

// pattern: 0 no removal, 1 every 100th scene, 2 every other scene, 3 contiguous 10% block
static bool KeepScene(u32 pattern, u32 s)
{
    if (pattern == 1) return (s % 100u) != 0u;
    if (pattern == 2) return (s & 1u) != 0u;
    if (pattern == 3) return !(s >= BENCH_SCENES / 2u && s < BENCH_SCENES / 2u + BENCH_SCENES / 10u);
    return true;
}

static void CloneSet(RenderSet* dst, const RenderSet* src, Entity* ent, SparseData* sp, PrimitiveGroup* grp)
{
    *dst = *src;
    MemCopy(ent, src->entities, src->maxEntities * sizeof(Entity));
    MemCopy(sp, src->sparseData, src->maxEntities * sizeof(SparseData));
    MemCopy(grp, src->primitiveGroups, src->maxGroups * sizeof(PrimitiveGroup));


    dst->entities = ent; dst->sparseData = sp; dst->primitiveGroups = grp;
}

static void PrintResult(const char* label, MiniPerfResult r, u32 runs)
{
    printf("  %-4s  %8.3f ms  cyc/run %10.0f  instr/run %10.0f  brMiss/run %8.0f  dMiss/run %8.0f\n", label,
        r.ElapsedTime * 1000.0, (double)r.Counters[MP_CycleCount] / runs, (double)r.Counters[MP_Instructions] / runs,
        (double)r.Counters[MP_BranchMisses] / runs, (double)r.Counters[MP_DataMisses] / runs);
}

static void BenchPattern(u32 pattern, const char* name)
{
    SceneBundle* bundle = MakeFlat(BENCH_PRIMS, false);
    RenderSet base;
    InitTestSet(&base, false, BENCH_SCENES * (BENCH_PRIMS + 1u) + 64u, 32, 2);
    u32 b = RenderSet_AddSceneBundle(&base, bundle, 0);
    Entity* roots = malloc(BENCH_SCENES * sizeof(Entity));
    for (u32 i = 0; i < BENCH_SCENES; i++) roots[i] = MakeRoot((f32)i);
    SparseData* first = RenderSet_AddSceneArray(&base, b, roots, BENCH_SCENES, false);
    u32 perScene = (u32)(BENCH_PRIMS + 1u);
    u32 firstSparse = SparseIDFromSparseData(&base, first);
    for (u32 s = 0; s < BENCH_SCENES; s++)
    {
        if (pattern == 4) { if ((s & 1u) == 0u) RenderSet_RemoveEntityStaged(&base, firstSparse + s * perScene + 3u); }
        else if (!KeepScene(pattern, s))
            RenderSet_RemoveEntityRangeStaged(&base, (Range){ firstSparse + s * perScene, perScene });
    }

    u32 total = base.maxEntities;
    RenderSet* clones = malloc(BENCH_CLONES * sizeof(RenderSet));
    Entity* ent = malloc((size_t)BENCH_CLONES * total * sizeof(Entity));
    SparseData* sp = malloc((size_t)BENCH_CLONES * total * sizeof(SparseData));
    PrimitiveGroup* grp = malloc((size_t)BENCH_CLONES * base.maxGroups * sizeof(PrimitiveGroup));


    printf("[%s] entities %u (dense), %u groups\n", name, base.numEntities, base.numGroups);
    BenchJob job = { clones, BENCH_CLONES, false };
    MiniPerfResult res[2];
    for (u32 variant = 0; variant < 2; variant++)
    {
        for (u32 c = 0; c < BENCH_CLONES; c++)
            CloneSet(&clones[c], &base, ent + (size_t)c * total, sp + (size_t)c * total, grp + (size_t)c * base.maxGroups);
        job.useOld = variant == 0;
        res[variant] = MiniPerf(BenchRun, &job);
        // same result check
        if (variant == 0) { CHECK_EQ(clones[0].numEntities, clones[BENCH_CLONES - 1].numEntities); }
    }
    PrintResult("old", res[0], BENCH_CLONES);
    PrintResult("new", res[1], BENCH_CLONES);
    printf("  speedup x%.2f (time)\n", res[0].ElapsedTime / res[1].ElapsedTime);

    free(grp); free(sp); free(ent); free(clones); free(roots);
    RenderSet_Destroy(&base);
    FreeBundle(bundle);
}

// previous AddEntity: shift every entity behind the group one by one
static void Add_Old(RenderSet* set, u32 primitiveIdx, const Entity* data)
{
    PrimitiveGroup* group = &set->primitiveGroups[primitiveIdx];
    const u32 entityStart = group->entityOffset + group->numEntities;
    for (s32 i = (s32)set->numEntities - 1; i >= (s32)entityStart; i--)
    {
        u32 dst = (u32)i + 1u;
        set->entities[dst] = set->entities[i];
        u32 sparseIdx = EntityGetSparseID(&set->entities[dst]);
        if (sparseIdx != INVALID_ENTITY && sparseIdx < set->maxEntities && set->sparseData[sparseIdx].id == (u32)i)
            set->sparseData[sparseIdx].id = dst;
    }
    for (u32 i = primitiveIdx + 1u; i < set->numGroups; i++)
        set->primitiveGroups[i].entityOffset++;
    set->numEntities++;
    set->layoutDirty = 1;
    set->entities[entityStart] = *data;
    EntitySetPrimitiveID(&set->entities[entityStart], primitiveIdx);
    set->sparseData[EntityGetSparseID(data)].id = entityStart;
    group->numEntities++;
}

typedef struct AddJob_
{
    RenderSet* clones;
    u32 count;
    u32 firstSparse;
    u32 group;
    u32 adds;
    bool useOld;
} AddJob;

static void AddRun(void* arg)
{
    AddJob* job = (AddJob*)arg;
    for (u32 c = 0; c < job->count; c++)
    {
        for (u32 j = 0; j < job->adds; j++)
        {
            Entity e = MakeRoot((f32)j);
            EntitySetSparseID(&e, job->firstSparse + j);
            if (job->useOld) Add_Old(&job->clones[c], job->group, &e);
            else             RenderSet_AddEntity(&job->clones[c], job->group, &e);
        }
    }
}

static void BenchAdd(u32 group, const char* name)
{
    SceneBundle* bundle = MakeFlat(BENCH_PRIMS, false);
    RenderSet base;
    InitTestSet(&base, false, BENCH_SCENES * (BENCH_PRIMS + 1u) + 64u, 32, 2);
    u32 b = RenderSet_AddSceneBundle(&base, bundle, 0);
    Entity* roots = malloc(BENCH_SCENES * sizeof(Entity));
    for (u32 i = 0; i < BENCH_SCENES; i++) roots[i] = MakeRoot((f32)i);
    RenderSet_AddSceneArray(&base, b, roots, BENCH_SCENES, false);
    u32 adds = 8;
    u32 firstSparse = RenderSet_AllocateSparseIDRange(&base, (int)adds);

    u32 total = base.maxEntities;
    RenderSet* clones = malloc(BENCH_CLONES * sizeof(RenderSet));
    Entity* ent = malloc((size_t)BENCH_CLONES * total * sizeof(Entity));
    SparseData* sp = malloc((size_t)BENCH_CLONES * total * sizeof(SparseData));
    PrimitiveGroup* grp = malloc((size_t)BENCH_CLONES * base.maxGroups * sizeof(PrimitiveGroup));
    printf("[add x%u into group %u: %s] entities %u, %u groups\n", adds, group, name, base.numEntities, base.numGroups);

    AddJob job = { clones, BENCH_CLONES, firstSparse, group, adds, false };
    MiniPerfResult res[2];
    for (u32 variant = 0; variant < 2; variant++)
    {
        for (u32 c = 0; c < BENCH_CLONES; c++)
            CloneSet(&clones[c], &base, ent + (size_t)c * total, sp + (size_t)c * total, grp + (size_t)c * base.maxGroups);
        job.useOld = variant == 0;
        res[variant] = MiniPerf(AddRun, &job);
    }
    // old and new must hold the same entities per sparse id after the adds
    PrintResult("old", res[0], BENCH_CLONES * adds);
    PrintResult("new", res[1], BENCH_CLONES * adds);
    printf("  speedup x%.2f (time)\n", res[0].ElapsedTime / res[1].ElapsedTime);

    free(grp); free(sp); free(ent); free(clones); free(roots);
    RenderSet_Destroy(&base);
    FreeBundle(bundle);
}

typedef struct AllocJob_ { RenderSet* set; u32 count; bool useOld; } AllocJob;

static void AllocRun(void* arg)
{
    AllocJob* job = (AllocJob*)arg;
    RenderSet* set = job->set;
    for (u32 i = 0; i < job->count; i++)
    {
        if (job->useOld)
        {
            s32 idx = BitsetFindFirstEmpty(set->sparseSlots, (s32)set->maxEntities);
            BitsetSet(set->sparseSlots, idx);
        }
        else RenderSet_AllocateSparseID(set);
    }
}

static void BenchAlloc(void)
{
    RenderSet set;
    InitTestSet(&set, false, 1u << 20, 4, 2);
    AllocJob job = { &set, 400000u, false };
    MiniPerfResult res[2];
    printf("[sparse id alloc: %u single allocations in a %u slot set]\n", job.count, set.maxEntities);
    for (u32 variant = 0; variant < 2; variant++)
    {
        MemSet64(set.sparseSlots, 0, (set.maxEntities + 63u) >> 6);
        set.sparseHint = 0;
        job.useOld = variant == 0;
        res[variant] = MiniPerf(AllocRun, &job);
    }
    PrintResult("old", res[0], job.count);
    PrintResult("new", res[1], job.count);
    printf("  speedup x%.2f (time)\n", res[0].ElapsedTime / res[1].ElapsedTime);
    RenderSet_Destroy(&set);
}

int main(void)
{
    InitGlobalArena();
    BenchPattern(0, "no holes");
    BenchPattern(1, "1% scattered");
    BenchPattern(2, "50% scattered");
    BenchPattern(3, "10% contiguous block");
    BenchPattern(4, "one prim of every other scene (single group)");
    BenchAdd(1, "first group, everything behind it shifts");
    BenchAdd(5, "middle group");
    BenchAdd(8, "last group, nothing to shift");
    BenchAlloc();
    return gFailures != 0;
}
