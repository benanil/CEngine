#include "Include/StatsOverlay.h"
#include "Include/Camera.h"
#include "Include/Graphics.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Rendering.h"
#include "Include/Scene.h"
#include "Include/Script.h"
#include "Include/Slug.h"
#include "Include/Terrain.h"
#include "Include/UIRenderer.h"

#define STATS_REFRESH  0.25f // seconds the numbers are averaged over
#define STATS_BIG      32.0f
#define STATS_SMALL    18.0f
#define STATS_MARGIN   12.0f
#define STATS_COLOR    0xFFCCCCFFu

enum { Line_Fps, Line_Ms, Line_Worst, Line_Terrain, Line_Entities, Line_Resolution, Line_Chunk,
       Line_Heap, Line_Arena, Line_Process, Line_Grown, Line_Count };

static char s_Lines[Line_Count][96];
static f32  s_Time, s_WorstDt;
static u32  s_Frames;
static bool s_Show, s_Ready;

static void Refresh(void)
{
    f32 dt = s_Frames ? s_Time / (f32)s_Frames : 0.0f;
    s32 fps = dt > 1.0e-6f ? (s32)(1.0f / dt + 0.5f) : 0;
    f32 ms = dt * 1000.0f;

    u64 terrainIndices = 0u;
    for (u32 i = 0; i < g_NumTerrainChunkDraws; i++) terrainIndices += g_TerrainChunkDraws[i].indexCount;
    const Scene* scene = GetActiveScene();
    const Scene* foliage = Foliage_GetScene();

    SDL_snprintf(s_Lines[Line_Fps], sizeof(s_Lines[0]), "fps:%d", fps);
    SDL_snprintf(s_Lines[Line_Ms], sizeof(s_Lines[0]), "ms:%.2f", ms);
    SDL_snprintf(s_Lines[Line_Worst], sizeof(s_Lines[0]), "slowest frame %.2f ms", s_WorstDt * 1000.0f);
    SDL_snprintf(s_Lines[Line_Terrain], sizeof(s_Lines[0]), "terrain %u draws, %uk triangles",
                 g_NumTerrainChunkDraws, (u32)(terrainIndices / 3000u));
    SDL_snprintf(s_Lines[Line_Entities], sizeof(s_Lines[0]), "entities %u, skinned %u, foliage %u",
                 scene ? scene->surfaceSet.numEntities : 0u, scene ? scene->skinnedSet.numEntities : 0u,
                 foliage ? foliage->surfaceSet.numEntities : 0u);
    SDL_snprintf(s_Lines[Line_Resolution], sizeof(s_Lines[0]), "render %ux%u",
                 g_WindowState.render_width, g_WindowState.render_height);
    const f32 chunkSize = (f32)T_CHUNK_CELLS;
    SDL_snprintf(s_Lines[Line_Chunk], sizeof(s_Lines[0]), "chunk x:%d y:%d z:%d", (s32)Floorf32(g_Camera.position.x / chunkSize),
                 (s32)Floorf32(g_Camera.position.y / chunkSize), (s32)Floorf32(g_Camera.position.z / chunkSize));

    MemoryStats memory = MemoryGetStats();
    SDL_snprintf(s_Lines[Line_Heap], sizeof(s_Lines[0]), "heap %u / %u MB, peak %u", (u32)(memory.heapUsed >> 20),
                 (u32)(memory.heapSize >> 20), (u32)(memory.heapPeak >> 20));
    SDL_snprintf(s_Lines[Line_Arena], sizeof(s_Lines[0]), "arena peak %u / %u MB", (u32)(memory.arenaPeak >> 20),
                 (u32)(memory.arenaSize >> 20)); // empty again by the time this is drawn, only the peak says something
    u64 resident, committed;
    s_Lines[Line_Process][0] = s_Lines[Line_Grown][0] = '\0'; // empty lines are not drawn
    if (PlatformGetProcessMemory(&resident, &committed))
        SDL_snprintf(s_Lines[Line_Process], sizeof(s_Lines[0]), "process %.2f GB in ram, %.2f GB committed",
                     BytesToGB(resident), BytesToGB(committed));
    if (memory.numGrows)
        SDL_snprintf(s_Lines[Line_Grown], sizeof(s_Lines[0]), "memory grew %u times, +%u MB", memory.numGrows,
                     (u32)(memory.grownBytes >> 20));

#ifdef __ANDROID__
    static f32 logTime = 0.0f;
    logTime += s_Time;
    if (logTime >= 2.0f)
    {
        logTime = 0.0f;
        SDL_Log("perf: %d fps %.2f ms, terrain draws %u triangles %llu", fps, ms, g_NumTerrainChunkDraws,
                (unsigned long long)(terrainIndices / 3u)); // adb logcat -s SDL/APP
    }
#endif
    s_Time = s_WorstDt = 0.0f;
    s_Frames = 0u;
    s_Ready = true;
}

void StatsOverlay_Show(bool show) { s_Show = show; }

void StatsOverlay_Update(f32 top)
{
    if (GetKeyPressed(SDLK_F7)) s_Show = !s_Show;
    if (!s_Show) { s_Ready = false; s_Time = s_WorstDt = 0.0f; s_Frames = 0u; return; }

    f32 dt = GetDeltaTime();
    if (dt > 0.0f)
    {
        s_Time += dt;
        s_WorstDt = Maxf32(s_WorstDt, dt);
        s_Frames++;
    }
    if (!s_Ready || s_Time >= STATS_REFRESH) Refresh();

    bool left = Gameplay_Playing(); // the map of the game is on the right
    f32 y = left ? UIScreenH() * 0.35f : top; // and its messages come in at the top left
    for (u32 i = 0; i < Line_Count; i++)
    {
        f32 size = i <= Line_Ms ? STATS_BIG : STATS_SMALL;
        s32 length = (s32)SDL_strlen(s_Lines[i]);
        if (length == 0) continue;
        float2 extent = SlugCalcTextSizeN(NULL, s_Lines[i], length, size);
        SlugAppendText2DN(NULL, s_Lines[i], length, (float2){ left ? STATS_MARGIN : UIScreenW() - STATS_MARGIN - extent.x, y }, size, STATS_COLOR);
        y += size + 4.0f;
    }
}
