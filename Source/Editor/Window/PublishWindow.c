// publish window: runs Build/Publish.py in the background.
//   game   the CENGINE_GAME build (no editor) with the baked assets of Web/assets.txt, one folder per platform
//   engine the full editor build with every asset, headers and the gameplay template
// game settings (name, version, ...) persist in PublishSettings.txt
// output lands in <output folder>/<Name-Platform | Engine-OS>. desktop editor only, the script needs python and the platform sdks
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"
#include "Include/Platform.h"
#include "Include/Algorithm.h"
#include "../EditorInternal.h"

#include <SDL3/SDL_process.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_misc.h>
#include <SDL3/SDL_dialog.h>
#include <SDL3/SDL_atomic.h>
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_filesystem.h>

#if !defined(IS_WEB) && !defined(__ANDROID__)

#define PUBLISH_OUTPUT_SIZE 8192u
#define PUBLISH_SHOWN_LINES 14u
#define PUBLISH_DEFAULT_OUT "Build/Publish"
#define PUBLISH_SETTINGS_PATH "PublishSettings.txt"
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

typedef enum PublishField_
{
    PublishField_Name,
    PublishField_Version,
    PublishField_Company,
    PublishField_PackageId,
    PublishField_Logo,
    PublishField_Scene,
    PublishField_Out,
    PublishField_Count
} PublishField;

typedef struct PublishSettings_
{
    char text[PublishField_Count][200];
    bool dev; // the game with the developer panel (F1)
    bool zip;
    bool openWhenDone;
} PublishSettings;

typedef struct PublishFieldDesc_
{
    const char* key;     // in PublishSettings.txt
    const char* label;
    const char* arg;     // of Build/Publish.py, an empty field is not passed
    const char* allowed; // characters that can be typed, NULL: any
} PublishFieldDesc;

#define PUBLISH_ALNUM "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"

static const PublishFieldDesc kPublishFields[PublishField_Count] = {
    { "name",    "Game name",   "--name",    PUBLISH_ALNUM " _-"  },
    { "version", "Version",     "--version", "0123456789."        },
    { "company", "Company",     "--company", PUBLISH_ALNUM " _-"  },
    { "package", "Android id",  "--package", PUBLISH_ALNUM "_."   },
    { "logo",    "Logo image", "--logo",    NULL                 },
    { "scene",   "Start scene", "--scene",   NULL                 },
    { "out",     "Output",      "--out",     NULL                 },
};

static PublishSettings g_Settings;
static PublishSettings g_SavedSettings;
static bool g_SettingsLoaded;
static UITextAreaCustomData g_PublishTextData[PublishField_Count];

// the file dialog answers on any thread: it fills the path, the window takes it over on the next draw
static char g_PickedLogo[200];
static SDL_AtomicInt g_LogoPicked;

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

static void PublishCopyField(char* dst, u32 cap, const char* src, u32 len)
{
    len = Minu32(len, cap - 1u);
    MemCopy(dst, src, len);
    dst[len] = '\0';
}

static const char* PublishOutFolder(void)
{
    const char* out = g_Settings.text[PublishField_Out];
    return out[0] ? out : PUBLISH_DEFAULT_OUT;
}

static void PublishSaveSettings(void)
{
    char file[2048];
    u32 n = 0u;
    for (u32 i = 0u; i < PublishField_Count; i++)
        n += (u32)SDL_snprintf(file + n, sizeof(file) - n, "%s=%s\n", kPublishFields[i].key, g_Settings.text[i]);
    n += (u32)SDL_snprintf(file + n, sizeof(file) - n, "dev=%d\nzip=%d\nopen=%d\n", g_Settings.dev, g_Settings.zip, g_Settings.openWhenDone);
    if (!SDL_SaveFile(PUBLISH_SETTINGS_PATH, file, n)) AX_WARN("saving publish settings failed: %s", SDL_GetError());
    g_SavedSettings = g_Settings;
}

static void PublishLoadSettings(void)
{
    if (g_SettingsLoaded) return;
    g_SettingsLoaded = true;
    g_Settings.openWhenDone = true;

    size_t size = 0;
    char* file = (char*)SDL_LoadFile(PUBLISH_SETTINGS_PATH, &size);
    const char* p = file ? file : "";
    while (*p)
    {
        const char* end = p;
        while (*end && *end != '\n' && *end != '\r') end++;
        const char* value = p;
        while (value < end && *value != '=') value++;
        if (value < end)
        {
            const u32 keyLen = (u32)(value - p);
            value++;
            for (u32 i = 0u; i < PublishField_Count; i++)
                if (StringLength(kPublishFields[i].key) == keyLen && SDL_strncmp(p, kPublishFields[i].key, keyLen) == 0)
                    PublishCopyField(g_Settings.text[i], sizeof(g_Settings.text[i]), value, (u32)(end - value));
            if (keyLen == 3u && SDL_strncmp(p, "dev", 3) == 0)  g_Settings.dev = *value == '1';
            if (keyLen == 3u && SDL_strncmp(p, "zip", 3) == 0)  g_Settings.zip = *value == '1';
            if (keyLen == 4u && SDL_strncmp(p, "open", 4) == 0) g_Settings.openWhenDone = *value == '1';
        }
        p = end;
        while (*p == '\n' || *p == '\r') p++;
    }
    SDL_free(file);
    g_SavedSettings = g_Settings;
}

static void PublishOpenOutFolder(void)
{
    const char* out = PublishOutFolder();
    const bool absolute = out[0] == '/' || out[0] == '\\' || (out[0] && out[1] == ':');
    char* cwd = absolute ? NULL : SDL_GetCurrentDirectory();
    char url[1024];
    SDL_snprintf(url, sizeof(url), "file:///%s%s", cwd ? cwd : "", out);
    SDL_free(cwd);
    if (!SDL_OpenURL(url)) AX_WARN("opening %s failed: %s", url, SDL_GetError());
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
    PublishLoadSettings();
    PublishSaveSettings();
    // python, -u, script, kind, platform pairs, setting pairs, zip, end
    const char* args[4 + PUBLISH_PLATFORM_COUNT * 2 + PublishField_Count * 2 + 3];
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
    for (u32 i = 0u; i < PublishField_Count; i++)
    {
        if (!g_Settings.text[i][0]) continue;
        args[n++] = kPublishFields[i].arg;
        args[n++] = g_Settings.text[i];
    }
    if (g_Settings.dev) args[n++] = "--dev";
    if (g_Settings.zip) args[n++] = "--zip";
    args[n] = NULL;
    PublishStart(what, args);
}

void PublishStartEngine(void)
{
    PublishLoadSettings();
    const char* args[] = { PUBLISH_PYTHON, "-u", "Build/Publish.py", "engine", "--out", PublishOutFolder(), NULL };
    PublishStart("engine", args);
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
    if (exitCode == 0) AX_LOG("publish finished: %s, output in %s", g_PublishWhat, PublishOutFolder());
    else AX_ERROR("publish failed (%d): %s", exitCode, g_PublishWhat);
    if (exitCode == 0 && g_Settings.openWhenDone) PublishOpenOutFolder();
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

static void SDLCALL PublishLogoChosen(void* userdata, const char* const* files, int filter)
{
    (void)userdata; (void)filter;
    if (!files) { AX_WARN("logo dialog failed: %s", SDL_GetError()); return; }
    if (!files[0]) return; // cancelled
    PublishCopyField(g_PickedLogo, sizeof(g_PickedLogo), files[0], (u32)StringLength(files[0]));
    SDL_SetAtomicInt(&g_LogoPicked, 1);
}

static void PublishDrawField(u32 field)
{
    UITextAreaCustomData* data = &g_PublishTextData[field];
    data->type     = UICustomType_TextArea;
    data->buffer   = g_Settings.text[field];
    data->capacity = (u32)sizeof(g_Settings.text[field]);
    data->flags    = UITextAreaFlags_CenterY | UITextAreaFlags_NoWrap | UITextAreaFlags_Clip;
    data->allowed  = kPublishFields[field].allowed;
    CLAY(CLAY_IDI("PublishField", field), {
        .layout = {
            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(28.0f) },
            .childGap = 8,
            .layoutDirection = CLAY_LEFT_TO_RIGHT
        }
    }) {
        CLAY(CLAY_IDI("PublishLabel", field), { .layout = { .sizing = { CLAY_SIZING_FIXED(120.0f), CLAY_SIZING_GROW(0) } } }) {
            CLAY_TEXT(UIStr(kPublishFields[field].label), CLAY_TEXT_CONFIG({ .fontSize = 14, .textColor = UIGetClayColor(UIColor_SubText) }));
        }
        CLAY(CLAY_IDI("PublishInput", field), {
            .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) } },
            .custom = { .customData = data }
        }) {}
        if (field == PublishField_Logo && UIButton("Browse", (Clay_Dimensions){ 80.0f, 26.0f }, false))
        {
            static const SDL_DialogFileFilter filter = { "Image", "png;jpg;jpeg;bmp;tga;webp;gif;tif;tiff;ico" };
            SDL_ShowOpenFileDialog(PublishLogoChosen, NULL, g_SDLWindow, &filter, 1, NULL, false);
        }
    }
}

void DrawPublishWindow(bool* open)
{
    PublishLoadSettings();
    PublishUpdate();
    if (SDL_SetAtomicInt(&g_LogoPicked, 0))
        MemCopy(g_Settings.text[PublishField_Logo], g_PickedLogo, sizeof(g_PickedLogo));
    if (!UIBeginWindow("Publish", (float2){ 560.0f, 80.0f }, (float2){ 560.0f, 520.0f }, open, 0u)) return;

    const bool busy = PublishRunning();

    CLAY_TEXT(CLAY_STRING("Game"), CLAY_TEXT_CONFIG({ .fontSize = 20, .textColor = UIGetClayColor(UIColor_Text) }));
    CLAY_TEXT(CLAY_STRING("No editor, only the baked assets listed in Web/assets.txt."), CLAY_TEXT_CONFIG({
        .fontSize = 14, .textColor = UIGetClayColor(UIColor_SubText) }));
    for (u32 i = 0u; i < PublishField_Count; i++)
        PublishDrawField(i);
    CLAY_TEXT(CLAY_STRING("Empty fields use the defaults. Android id empty: com.<company>.<name>"), CLAY_TEXT_CONFIG({
        .fontSize = 12, .textColor = UIGetClayColor(UIColor_SubText) }));
    UICheckbox("Dev build (cheat menu on F1, not for release)", &g_Settings.dev);
    UICheckbox("Zip each build", &g_Settings.zip);
    UICheckbox("Open folder when done", &g_Settings.openWhenDone);
    UIDivider(CLAY_ID("PublishDividerPlatforms"));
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
        UIText("Done");
    else if (g_PublishLastExit > 0)
        UIText("Failed, see the log below and the Console window");
    if (UIButton("Open Output Folder", (Clay_Dimensions){ 180.0f, 30.0f }, false)) PublishOpenOutFolder();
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

    // not while typing, one write per finished edit
    if (!UITextFocused(NULL) && SDL_memcmp(&g_Settings, &g_SavedSettings, sizeof(g_Settings)) != 0)
        PublishSaveSettings();

    UIEndWindow();
}

#else // web and android editors cannot spawn the script

const char* PublishPlatformName(u32 platform) { (void)platform; return ""; }
bool        PublishRunning(void)              { return false; }
void        PublishStartGame(u32 mask)        { (void)mask; }
void        PublishStartEngine(void)          {}
void        DrawPublishWindow(bool* open)     { (void)open; }

#endif
