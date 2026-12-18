// publish window: runs Build/Publish.py in the background.
//   game   the CENGINE_GAME build (no editor) with the baked assets of Web/assets.txt, one folder per platform
//   engine the full editor build with every asset, headers and the gameplay template
// output lands in Build/Publish/<Game-Platform | Engine-OS>. desktop editor only, the script needs python and the platform sdks
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"
#include "Include/Platform.h"
#include "Include/Algorithm.h"
#include "../EditorInternal.h"

#include <SDL3/SDL_process.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_misc.h>

#if !defined(IS_WEB) && !defined(__ANDROID__)

#define PUBLISH_OUTPUT_SIZE 8192u
#define PUBLISH_SHOWN_LINES 14u
#define PUBLISH_OUT_FOLDER  "Build/Publish"
#define PUBLISH_MAX_MISSING 8u
#define PYTHON_DOWNLOAD_URL "https://www.python.org/downloads/"

// "MISSING|name|url|note" lines of the preflight in Build/Publish.py, each becomes a download button
typedef struct PublishMissing_
{
    char name[64];
    char url[200];
    char note[160];
} PublishMissing;

// order matches the --platform names of Build/Publish.py
static const char* const kPublishPlatformArg[PUBLISH_PLATFORM_COUNT]  = { "windows", "web", "web-mobile", "android" };
static const char* const kPublishPlatformName[PUBLISH_PLATFORM_COUNT] = { "Windows", "Web", "Web Mobile", "Android" };

static SDL_Process* g_Publisher;
static char   g_PublishOutput[PUBLISH_OUTPUT_SIZE];
static u32    g_PublishOutputSize;
static u32    g_PublishPlatforms = 1u << PublishPlatform_Windows; // checked platforms of the window
static s32    g_PublishLastExit = -1;                             // -1: nothing ran yet
static char   g_PublishWhat[64];
static bool   g_PublishNoPython;                                  // the process did not start: python is not installed
static u32    g_PublishMissingCount;
static PublishMissing g_PublishMissing[PUBLISH_MAX_MISSING];

const char* PublishPlatformName(u32 platform)
{
    return platform < PUBLISH_PLATFORM_COUNT ? kPublishPlatformName[platform] : "";
}

bool PublishRunning(void)
{
    return g_Publisher != NULL;
}

// the pipe is non blocking and has to be emptied while the script runs or the script stalls on a full pipe
static void PublishReadOutput(void)
{
    SDL_IOStream* output = SDL_GetProcessOutput(g_Publisher);
    char chunk[1024];
    size_t count;
    while (output && (count = SDL_ReadIO(output, chunk, sizeof(chunk))) > 0)
    {
        const u32 capacity = PUBLISH_OUTPUT_SIZE - 1u;
        if (g_PublishOutputSize + (u32)count > capacity)
        {
            const u32 keep = capacity / 2u;
            SDL_memmove(g_PublishOutput, g_PublishOutput + g_PublishOutputSize - keep, keep);
            g_PublishOutputSize = keep;
        }
        SDL_memcpy(g_PublishOutput + g_PublishOutputSize, chunk, count);
        g_PublishOutputSize += (u32)count;
    }
    g_PublishOutput[g_PublishOutputSize] = '\0';
}

static void PublishStart(const char* what, const char** args)
{
    if (g_Publisher)
    {
        AX_WARN("a publish is already running: %s", g_PublishWhat);
        return;
    }

    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    g_Publisher = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);

    g_PublishOutputSize = 0u;
    g_PublishOutput[0] = '\0';
    g_PublishLastExit = -1;
    g_PublishNoPython = false;
    g_PublishMissingCount = 0u;
    u32 len = Minu32((u32)StringLength(what), (u32)sizeof(g_PublishWhat) - 1u);
    MemCopy(g_PublishWhat, what, len);
    g_PublishWhat[len] = '\0';

    if (!g_Publisher)
    {
        g_PublishNoPython = true;
        AX_ERROR("publish did not start, python is not installed or not on the PATH (" PYTHON_DOWNLOAD_URL "): %s", SDL_GetError());
    }
    else AX_LOG("publish started: %s", what);
}

#if defined(PLATFORM_WINDOWS)
#define PUBLISH_PYTHON "python"
#else
#define PUBLISH_PYTHON "python3"
#endif

void PublishStartGame(u32 platformMask)
{
    const char* args[2 + 1 + 1 + PUBLISH_PLATFORM_COUNT * 2 + 3];
    u32 n = 0u;
    args[n++] = PUBLISH_PYTHON;
    args[n++] = "-u";
    args[n++] = "Build/Publish.py";
    args[n++] = "game";
    char what[64] = "game:";
    u32 whatLen = 5u;
    for (u32 i = 0u; i < PUBLISH_PLATFORM_COUNT; i++)
    {
        if (!(platformMask & (1u << i))) continue;
        args[n++] = "--platform";
        args[n++] = kPublishPlatformArg[i];
        u32 len = (u32)StringLength(kPublishPlatformArg[i]);
        if (whatLen + len + 2u < sizeof(what))
        {
            what[whatLen++] = ' ';
            MemCopy(what + whatLen, kPublishPlatformArg[i], len);
            whatLen += len;
            what[whatLen] = '\0';
        }
    }
    if (n == 4u) { AX_WARN("publish game: no platform selected"); return; }
    args[n++] = "--out";
    args[n++] = PUBLISH_OUT_FOLDER;
    args[n] = NULL;
    PublishStart(what, args);
}

void PublishStartEngine(void)
{
    const char* args[] = { PUBLISH_PYTHON, "-u", "Build/Publish.py", "engine", "--out", PUBLISH_OUT_FOLDER, NULL };
    PublishStart("engine", args);
}

static void PublishCopyField(char* dst, u32 cap, const char* src, u32 len)
{
    len = Minu32(len, cap - 1u);
    MemCopy(dst, src, len);
    dst[len] = '\0';
}

// fills g_PublishMissing from the MISSING| lines of the output
static void PublishParseMissing(void)
{
    g_PublishMissingCount = 0u;
    const char* p = g_PublishOutput;
    while (*p && g_PublishMissingCount < PUBLISH_MAX_MISSING)
    {
        const char* end = p;
        while (*end && *end != '\n' && *end != '\r') end++;
        if (SDL_strncmp(p, "MISSING|", 8) == 0)
        {
            const char* field[4] = { p + 8, NULL, NULL, NULL };
            u32 found = 1u;
            for (const char* c = p + 8; c < end && found < 4u; c++)
                if (*c == '|') field[found++] = c + 1;
            if (found == 4u)
            {
                PublishMissing* m = &g_PublishMissing[g_PublishMissingCount++];
                PublishCopyField(m->name, sizeof(m->name), field[0], (u32)(field[1] - field[0] - 1));
                PublishCopyField(m->url,  sizeof(m->url),  field[1], (u32)(field[2] - field[1] - 1));
                PublishCopyField(m->note, sizeof(m->note), field[3], (u32)(end - field[3]));
            }
        }
        p = end;
        while (*p == '\n' || *p == '\r') p++;
    }
}

// call every frame (the window draw does): finishes the process when the script exited
static void PublishUpdate(void)
{
    if (!g_Publisher) return;
    PublishReadOutput();

    int exitCode = 0;
    if (!SDL_WaitProcess(g_Publisher, false, &exitCode)) return;

    PublishReadOutput();
    SDL_DestroyProcess(g_Publisher);
    g_Publisher = NULL;
    g_PublishLastExit = exitCode;
    if (exitCode != 0) PublishParseMissing();
    if (exitCode == 0) AX_LOG("publish finished: %s, output in %s", g_PublishWhat, PUBLISH_OUT_FOLDER);
    else AX_ERROR("publish failed (%d): %s", exitCode, g_PublishWhat);
}

// the last lines of the script output, one ui text each
static void PublishDrawTail(void)
{
    u32 starts[PUBLISH_SHOWN_LINES];
    u32 lineCount = 0u;
    u32 size = g_PublishOutputSize;
    // walk backwards collecting line starts
    u32 end = size;
    while (end > 0u && (g_PublishOutput[end - 1u] == '\n' || g_PublishOutput[end - 1u] == '\r')) end--;
    u32 pos = end;
    while (pos > 0u && lineCount < PUBLISH_SHOWN_LINES)
    {
        u32 s = pos;
        while (s > 0u && g_PublishOutput[s - 1u] != '\n') s--;
        starts[lineCount++] = s;
        pos = s > 0u ? s - 1u : 0u;
        if (s == 0u) break;
    }

    char line[200];
    for (u32 i = lineCount; i-- > 0u;)
    {
        u32 s = starts[i];
        u32 e = s;
        while (e < size && g_PublishOutput[e] != '\n' && g_PublishOutput[e] != '\r') e++;
        u32 len = Minu32(e - s, (u32)sizeof(line) - 1u);
        MemCopy(line, g_PublishOutput + s, len);
        line[len] = '\0';
        UIText(line);
    }
}

void DrawPublishWindow(bool* open)
{
    PublishUpdate();
    if (!UIBeginWindow("Publish", (float2){ 560.0f, 80.0f }, (float2){ 560.0f, 520.0f }, open, 0u)) return;

    const bool busy = PublishRunning();

    CLAY_TEXT(CLAY_STRING("Game"), CLAY_TEXT_CONFIG({ .fontSize = 20, .textColor = UIGetClayColor(UIColor_Text) }));
    CLAY_TEXT(CLAY_STRING("No editor, only the baked assets listed in Web/assets.txt."), CLAY_TEXT_CONFIG({
        .fontSize = 14, .textColor = UIGetClayColor(UIColor_SubText) }));
    for (u32 i = 0u; i < PUBLISH_PLATFORM_COUNT; i++)
    {
        bool checked = (g_PublishPlatforms >> i) & 1u;
        if (UICheckboxID(kPublishPlatformName[i], (s32)i, &checked))
            g_PublishPlatforms = (g_PublishPlatforms & ~(1u << i)) | ((u32)checked << i);
    }
    if (UIButton(busy ? "Publishing..." : "Publish Game", (Clay_Dimensions){ 180.0f, 34.0f }, busy) && !busy)
        PublishStartGame(g_PublishPlatforms);

    UIDivider(CLAY_ID("PublishDivider0"));
    CLAY_TEXT(CLAY_STRING("Engine"), CLAY_TEXT_CONFIG({ .fontSize = 20, .textColor = UIGetClayColor(UIColor_Text) }));
    CLAY_TEXT(CLAY_STRING("The editor with every asset, headers and the gameplay template."), CLAY_TEXT_CONFIG({
        .fontSize = 14, .textColor = UIGetClayColor(UIColor_SubText) }));
    if (UIButton(busy ? "Publishing..." : "Publish Engine", (Clay_Dimensions){ 180.0f, 34.0f }, busy) && !busy)
        PublishStartEngine();

    UIDivider(CLAY_ID("PublishDivider1"));
    if (busy)
        UIText(g_PublishWhat);
    else if (g_PublishLastExit == 0)
        UIText("Done, output in " PUBLISH_OUT_FOLDER);
    else if (g_PublishLastExit > 0)
        UIText("Failed, see the log below and the Console window");
    else
        UIText("Output folder: " PUBLISH_OUT_FOLDER);
    if (g_PublishNoPython)
    {
        UIText("Python 3 is not installed (or not on the PATH). Publishing needs it.");
        if (UIButton("Get Python", (Clay_Dimensions){ 180.0f, 30.0f }, false)) SDL_OpenURL(PYTHON_DOWNLOAD_URL);
    }
    for (u32 i = 0u; i < g_PublishMissingCount; i++)
    {
        const PublishMissing* m = &g_PublishMissing[i];
        UIText(m->name);
        UIText(m->note);
        if (m->url[0] && UIButtonFlagsID("Download page", (s32)i, (Clay_Dimensions){ 180.0f, 28.0f }, false, 0u)) SDL_OpenURL(m->url);
    }
    PublishDrawTail();

    UIEndWindow();
}

#else // web and android editors cannot spawn the script

const char* PublishPlatformName(u32 platform) { (void)platform; return ""; }
bool        PublishRunning(void)              { return false; }
void        PublishStartGame(u32 mask)        { (void)mask; }
void        PublishStartEngine(void)          {}
void        DrawPublishWindow(bool* open)     { (void)open; }

#endif
