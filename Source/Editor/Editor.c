#include "Include/Slug.h"
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"
#include "Include/TouchControls.h"
#include "Include/Platform.h"
#include "Include/Camera.h"
#include "Include/FileSystem.h"
#include "Include/Graphics.h"
#include "Include/ShaderPack.h"
#include "Include/Random.h"
#include "Include/Rendering.h"
#include "Include/Algorithm.h"
#include "Include/Scene.h"
#include "Math/Color.h"
#include "EditorInternal.h"
#include "../UI/WindowButtonIcons.inl"

#define SCENE_VIEW_TITLE "Scene View"
#define EDITOR_SETTINGS_PATH "EditorSettings.txt"
#define EDITOR_UI_LAYOUT_PATH "EditorUI.txt"
#define EDITOR_TAB_BAR_HEIGHT 40.0f

// graphics editor collapsing sections, index into gEditor.GraphicsSectionOpen
enum {
    GraphicsSection_Features,
    GraphicsSection_Sun,
    GraphicsSection_Lights,
    GraphicsSection_Weather,
    GraphicsSection_Shadows,
    GraphicsSection_HBAO,
    GraphicsSection_Post,
    GraphicsSection_DOF,
    GraphicsSection_Fog,
    GraphicsSection_Count
};

extern WindowState g_WindowState;
extern RenderState g_RenderState;
extern SDL_Window* g_SDLWindow;
extern Camera g_Camera;

#ifdef __ANDROID__
extern TerrainChunkDraw g_TerrainChunkDraws[]; // perf log below
extern u32 g_NumTerrainChunkDraws;
int AndroidProp(const char* name, int fallback); // Main.c, adb shell setprop debug.cengine.<name>
#endif

typedef struct Editor_
{
    bool GraphicsOpen;
    bool SceneOpen;
    bool TexturesOpen;
    bool SettingsOpen;
    bool AssetsOpen;
    bool ConsoleOpen;
    bool TestOpen;
    bool SceneViewOpen; // closed = the scene fills the whole window like before
    bool TerrainOpen;
    bool ImportTestOpen;
    bool AudioOpen;
    bool ParticlesOpen;
    bool TreesOpen;
    bool ShowFps;
    bool SettingsLoaded;
    bool OpenLastScene;
    bool ContinueLastUI;
    bool GraphicsSectionOpen[GraphicsSection_Count];

    // scene view content rect from last frame's layout, the renderer sizes the scene to it
    bool        SceneViewVisible;
    float2      SceneViewContentPos;
    float2      SceneViewContentSize;
    UIImageData SceneViewImage;
    UIImageData LogoImage;
    UIImageData MinimizeImage;
    UIImageData MaximizeImage;
    UIImageData RestoreImage;
    UIImageData CloseImage;
    Texture     LogoTexture;
    Texture     MinimizeTexture;
    Texture     MaximizeTexture;
    Texture     RestoreTexture;
    Texture     CloseTexture;

    u32              QualityIndex;
    u32              TabBarButtonBoxCount;
    f32              TabBarHitTestHeight;
    Clay_BoundingBox TabBarButtonBoxes[16];

    char LastScene[512];
    u32  MinimizePixels[64 * 64];
    u32  MaximizePixels[64 * 64];
    u32  RestorePixels[64 * 64];
    u32  ClosePixels[64 * 64];
} Editor;

static Editor gEditor = {
    .GraphicsOpen        = true,
    .ContinueLastUI      = true,
    .GraphicsSectionOpen = { [GraphicsSection_Features] = true },
#ifdef IS_MOBILE
    .QualityIndex        = 0u, // Main applies the Low preset on mobile
#else
    .QualityIndex        = 2u, // the startup defaults are High with msaa off
#endif
};

static bool EditorLineStartsWith(const char* line, const char* prefix)
{
    while (*prefix)
        if (*line++ != *prefix++) return false;
    return true;
}

static void EditorSettingsSave(void)
{
    char text[1200];
    char* p = text;

    const char* openLine = gEditor.OpenLastScene ? "open_last_scene 1\n" : "open_last_scene 0\n";
    u32 openLen = (u32)StringLength(openLine);
    MemCopy(p, openLine, openLen); p += openLen;

    const char* uiLine = gEditor.ContinueLastUI ? "continue_last_ui 1\n" : "continue_last_ui 0\n";
    u32 uiLen = (u32)StringLength(uiLine);
    MemCopy(p, uiLine, uiLen); p += uiLen;

    const char* lastPrefix = "last_scene ";
    u32 prefixLen = (u32)StringLength(lastPrefix);
    MemCopy(p, lastPrefix, prefixLen); p += prefixLen;
    u32 pathLen = Minu32((u32)StringLength(gEditor.LastScene), 511u);
    MemCopy(p, gEditor.LastScene, pathLen); p += pathLen;
    *p++ = '\n';
    
    const char* path = ConcatWithTempPath(EDITOR_SETTINGS_PATH, sizeof(EDITOR_SETTINGS_PATH));
    if (!path) return;
    WriteAllBytes(path, text, (unsigned long)(p - text));
    ArenaPopGlobal(4096);
}

static void EditorSettingsLoad(void)
{
    if (gEditor.SettingsLoaded) return;
    gEditor.SettingsLoaded = true;

    uint64_t size = 0;
    const char* path = ConcatWithTempPath(EDITOR_SETTINGS_PATH, sizeof(EDITOR_SETTINGS_PATH));
    if (!path || !FileExist(path)) return;
    char* text = ReadAllTextAlloc(path, &size, NULL);
    ArenaPopGlobal(4096);
    if (!text) return;

    const char* line = text;
    while (*line)
    {
        const char* end = line;
        while (*end && *end != '\n' && *end != '\r') end++;

        if (EditorLineStartsWith(line, "open_last_scene "))
            gEditor.OpenLastScene = line[16] == '1';
        else if (EditorLineStartsWith(line, "continue_last_ui "))
            gEditor.ContinueLastUI = line[17] == '1';
        else if (EditorLineStartsWith(line, "last_scene "))
        {
            const char* value = line + 11;
            u32 len = (u32)Minu64((u64)(end - value), sizeof(gEditor.LastScene) - 1u);
            MemCopy(gEditor.LastScene, value, len);
            gEditor.LastScene[len] = '\0';
        }

        line = end;
        while (*line == '\n' || *line == '\r') line++;
    }
    FreeAllText(text);
}

void EditorSettingsSetLastScene(const char* path)
{
    EditorSettingsLoad();
    if (!path) return;
    u32 len = Minu32((u32)StringLength(path), sizeof(gEditor.LastScene) - 1u);
    MemCopy(gEditor.LastScene, path, len);
    gEditor.LastScene[len] = '\0';
    EditorSettingsSave();
}

static void ShowFps(void)
{
    static char fpsText[32] = "fps:0";
    static char msText[128] = "ms:0";
    static f32 accumulatedTime = 0.0f;
    static u32 accumulatedFrames = 0u;
    static bool initialized = false;
    static int fpsLen = 1, msLen = 1;
    f32 dt = GetDeltaTime();

    if (dt > 0.0f)
    {
        accumulatedTime += dt;
        accumulatedFrames++;
    }

    if (!initialized || accumulatedTime >= 0.25f)
    {
        f32 averageDt = (accumulatedFrames > 0u) ? accumulatedTime / (f32)accumulatedFrames : dt;
        int fps = (averageDt > 1.0e-6f) ? (int)((1.0f / averageDt) + 0.5f) : 0;
        f32 ms = averageDt * 1000.0f;
        fpsLen = IntToString(fpsText + 4, (int64_t)fps, 0);
        fpsText[4 + fpsLen] = '\0';
        msLen = FloatToString(msText + 3, ms, 2);
        msText[3 + msLen] = '\0';
    #ifdef __ANDROID__
        static f32 logTime = 0.0f;
        logTime += accumulatedTime;
        if (logTime >= 2.0f)
        {
            logTime = 0.0f;
            u64 terrainIndices = 0u;
            for (u32 i = 0; i < g_NumTerrainChunkDraws; i++) terrainIndices += g_TerrainChunkDraws[i].indexCount;
            SDL_Log("perf: %d fps %.2f ms, terrain draws %u triangles %llu", fps, ms, g_NumTerrainChunkDraws, terrainIndices / 3u); // adb logcat -s SDL/APP
        }
    #endif
        accumulatedTime = 0.0f;
        accumulatedFrames = 0u;
        initialized = true;
    }

    f32 w = UIScreenW();
    float2 fpsSize = SlugCalcTextSizeN(NULL, fpsText, fpsLen + 4, 32.0f);
    float2 msSize = SlugCalcTextSizeN(NULL, msText, msLen + 3, 32.0f);
    SlugAppendText2DN(NULL, fpsText, fpsLen + 4, (float2){ w - fpsSize.x - 12.0f, 52.0f }, 32.0f, 0xFFCCCCFF);
    SlugAppendText2DN(NULL, msText, msLen + 3, (float2){ w - msSize.x - 12.0f, 88.0f }, 32.0f, 0xFFCCCCFF);
}

// renders a few UTF-8 strings across scripts to eyeball glyph coverage and multi-byte
// decoding. strings are stored as raw utf-8 byte escapes (\xHH) so the source stays ascii
// and the compiler's charset handling can't mangle them; the comment shows the intent.
static void WindowTestTextUnicode(void)
{
    static const char* lines[] = {
        "\x4C\x61\x74\x69\x6E\x3A\x20\x63\x61\x66\xC3\xA9\x20\x6E\x61\xC3\xAF\x76\x65\x20\x5A\xC3\xBC\x72\x69\x63\x68\x20\xC5\x92\x75\x76\x72\x65\x20\xC3\x9F\x20\xC3\xA0", // Latin: café naïve Zürich Œuvre ß à
        "\x47\x72\x65\x65\x6B\x3A\x20\xCE\xB1\xCE\xB2\xCE\xB3\x20\xCE\x95\xCE\xBB\xCE\xBB\xCE\xB7\xCE\xBD\xCE\xB9\xCE\xBA\xCE\xAC\x20\xCF\x80\x20\xCE\xA9", // Greek: αβγ Ελληνικά π Ω
        "\x43\x79\x72\x69\x6C\x6C\x69\x63\x3A\x20\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82\x20\xD0\xBC\xD0\xB8\xD1\x80", // Cyrillic: Привет мир
        "\x53\x79\x6D\x62\x6F\x6C\x73\x3A\x20\xE2\x86\x92\x20\xE2\x89\x88\x20\xE2\x89\xA4\x20\xE2\x89\xA5\x20\xE2\x88\x91\x20\xE2\x88\x9A\x20\xE2\x9C\x93\x20\xE2\x9C\x97\x20\xE2\x98\x85\x20\xE2\x82\xAC\x20\xE2\x80\x94\x20\xC2\xB0", // Symbols: → ≈ ≤ ≥ ∑ √ ✓ ✗ ★ € — °
        "\x4D\x69\x73\x63\x54\x65\x63\x68\x3A\x20\xE2\x8C\x80\x20\xE2\x8C\x82\x20\xE2\x8C\x83\x20\xE2\x8C\x84\x20\xE2\x8C\x98\x20\xE2\x8C\xA5\x20\xE2\x8C\xAB\x20\xE2\x8C\xA6\x20\xE2\x8E\x87\x20\xE2\x8F\x8E\x20\xE2\x8F\x8F\x20\xE2\x8C\xA8\x20\xE2\x8C\x9A\x20\xE2\x8C\x9B\x20\xE2\x8F\xB0\x20\xE2\x8F\xB3\x20\xE2\x8F\xA9\x20\xE2\x8F\xB8\x20\xE2\x8F\xAF\x20\xE2\x8E\x88", // MiscTech: ⌀ ⌂ ⌃ ⌄ ⌘ ⌥ ⌫ ⌦ ⎇ ⏎ ⏏ ⌨ ⌚ ⌛ ⏰ ⏳ ⏩ ⏸ ⏯ ⎈
        "\x41\x72\x72\x6F\x77\x73\x3A\x20\xE2\x86\x90\x20\xE2\x86\x91\x20\xE2\x86\x92\x20\xE2\x86\x93\x20\xE2\x86\x94\x20\xE2\x86\x95\x20\xE2\x86\xA9\x20\xE2\x86\xAA\x20\xE2\x86\xBA\x20\xE2\x86\xBB\x20\xE2\x87\x90\x20\xE2\x87\x92\x20\xE2\x87\x94\x20\xE2\x87\xA6\x20\xE2\x87\xA8\x20\xE2\xAC\x85\x20\xE2\xAC\x86", // Arrows: ← ↑ → ↓ ↔ ↕ ↩ ↪ ↺ ↻ ⇐ ⇒ ⇔ ⇦ ⇨ ⬅ ⬆
        "\x4D\x61\x74\x68\x3A\x20\xE2\x88\x80\x20\xE2\x88\x82\x20\xE2\x88\x83\x20\xE2\x88\x85\x20\xE2\x88\x87\x20\xE2\x88\x88\x20\xE2\x88\x89\x20\xE2\x88\x8F\x20\xE2\x88\x91\x20\xE2\x88\x9A\x20\xE2\x88\x9E\x20\xE2\x88\xA7\x20\xE2\x88\xA8\x20\xE2\x88\xA9\x20\xE2\x88\xAA\x20\xE2\x88\xAB\x20\xE2\x89\x88\x20\xE2\x89\xA0\x20\xE2\x89\xA1\x20\xE2\x89\xA4\x20\xE2\x89\xA5\x20\xE2\x8A\x95\x20\xE2\x8A\x97", // Math: ∀ ∂ ∃ ∅ ∇ ∈ ∉ ∏ ∑ √ ∞ ∧ ∨ ∩ ∪ ∫ ≈ ≠ ≡ ≤ ≥ ⊕ ⊗
        "\x4C\x65\x74\x74\x65\x72\x6C\x69\x6B\x65\x3A\x20\xE2\x84\x82\x20\xE2\x84\x85\x20\xE2\x84\x8F\x20\xE2\x84\x93\x20\xE2\x84\x96\x20\xE2\x84\xA2\x20\xE2\x84\xA6\x20\xE2\x84\xAB\x20\xE2\x84\xAE\x20\xE2\x85\x88\x20\xE2\x85\x93\x20\xE2\x85\x9B", // Letterlike: ℂ ℅ ℏ ℓ № ™ Ω Å ℮ ⅈ ⅓ ⅛
        "\x43\x75\x72\x72\x65\x6E\x63\x79\x3A\x20\xE2\x82\xA0\x20\xE2\x82\xA3\x20\xE2\x82\xA4\x20\xE2\x82\xA6\x20\xE2\x82\xA8\x20\xE2\x82\xA9\x20\xE2\x82\xAA\x20\xE2\x82\xAB\x20\xE2\x82\xAC\x20\xE2\x82\xB9\x20\xE2\x82\xBD\x20\xE2\x82\xBF", // Currency: ₠ ₣ ₤ ₦ ₨ ₩ ₪ ₫ € ₹ ₽ ₿
        "\x42\x6F\x78\x44\x72\x61\x77\x3A\x20\xE2\x94\x80\x20\xE2\x94\x82\x20\xE2\x94\x8C\x20\xE2\x94\x90\x20\xE2\x94\x94\x20\xE2\x94\x98\x20\xE2\x94\x9C\x20\xE2\x94\xA4\x20\xE2\x94\xAC\x20\xE2\x94\xB4\x20\xE2\x94\xBC\x20\xE2\x95\x90\x20\xE2\x95\x91\x20\xE2\x95\x94\x20\xE2\x95\x97\x20\xE2\x95\x9A\x20\xE2\x95\x9D", // BoxDraw: ─ │ ┌ ┐ └ ┘ ├ ┤ ┬ ┴ ┼ ═ ║ ╔ ╗ ╚ ╝
        "\x42\x6C\x6F\x63\x6B\x73\x3A\x20\xE2\x96\x80\x20\xE2\x96\x84\x20\xE2\x96\x88\x20\xE2\x96\x8C\x20\xE2\x96\x90\x20\xE2\x96\x91\x20\xE2\x96\x92\x20\xE2\x96\x93\x20\xE2\x96\xA0\x20\xE2\x96\xA1\x20\xE2\x96\xB2\x20\xE2\x96\xBC\x20\xE2\x97\x86\x20\xE2\x97\x8B\x20\xE2\x97\x8F\x20\xE2\x97\x90", // Blocks: ▀ ▄ █ ▌ ▐ ░ ▒ ▓ ■ □ ▲ ▼ ◆ ○ ● ◐
        "\x4D\x69\x73\x63\x53\x79\x6D\x3A\x20\xE2\x98\x80\x20\xE2\x98\x81\x20\xE2\x98\x82\x20\xE2\x98\x83\x20\xE2\x98\x85\x20\xE2\x98\x86\x20\xE2\x98\x8E\x20\xE2\x98\x91\x20\xE2\x99\xA0\x20\xE2\x99\xA3\x20\xE2\x99\xA5\x20\xE2\x99\xA6\x20\xE2\x99\xAA\x20\xE2\x99\xAB\x20\xE2\x9A\x90\x20\xE2\x9A\x98\x20\xE2\x9A\xA0\x20\xE2\x9A\xA1\x20\xE2\x9A\xBD\x20\xE2\x9A\x93", // MiscSym: ☀ ☁ ☂ ☃ ★ ☆ ☎ ☑ ♠ ♣ ♥ ♦ ♪ ♫ ⚐ ⚘ ⚠ ⚡ ⚽ ⚓
        "\x44\x69\x6E\x67\x62\x61\x74\x73\x3A\x20\xE2\x9C\x81\x20\xE2\x9C\x82\x20\xE2\x9C\x88\x20\xE2\x9C\x89\x20\xE2\x9C\x8C\x20\xE2\x9C\x8F\x20\xE2\x9C\x94\x20\xE2\x9C\x96\x20\xE2\x9C\xA8\x20\xE2\x9C\xB4\x20\xE2\x9D\x84\x20\xE2\x9D\xA4\x20\xE2\x9D\xB6\x20\xE2\x9E\x9C\x20\xE2\x9E\xA1", // Dingbats: ✁ ✂ ✈ ✉ ✌ ✏ ✔ ✖ ✨ ✴ ❄ ❤ ❶ ➜ ➡
        "\x53\x75\x70\x53\x75\x62\x3A\x20\xE2\x81\xB0\x20\xC2\xB9\x20\xC2\xB2\x20\xC2\xB3\x20\xE2\x81\xB4\x20\xE2\x81\xB5\x20\xE2\x81\xB9\x20\xE2\x81\xBA\x20\xE2\x81\xBB\x20\xE2\x82\x80\x20\xE2\x82\x81\x20\xE2\x82\x82\x20\xE2\x82\x93\x20\xE2\x82\x8A", // SupSub: ⁰ ¹ ² ³ ⁴ ⁵ ⁹ ⁺ ⁻ ₀ ₁ ₂ ₓ ₊
        "\x43\x4A\x4B\x3A\x20\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\x20\xE4\xB8\xAD\xE6\x96\x87\x20\xED\x95\x9C\xEA\xB8\x80", // CJK: 日本語 中文 한글
    };

    for (u32 i = 0u; i < ARRAY_SIZE(lines); i++)
    {
        CLAY_TEXT(UIStr(lines[i]), CLAY_TEXT_CONFIG({
            .fontSize = 24,
            .textColor = UIGetClayColor(UIColor_Text),
            .wrapMode = CLAY_TEXT_WRAP_NONE
        }));
    }
}

static void WindowTestUI(void)
{
    static bool enabled = true;
    static f32 testValue = 0.35f;
    static f32 exposure = 1.0f;
    static u32 customDataIndex;

    if (!UIBeginWindow("Window Test", (float2){ 560.0f, 80.0f }, (float2){ 380.0f, 360.0f }, &gEditor.TestOpen, 0u)) return;

    CLAY_TEXT(CLAY_STRING("Example floating window"), CLAY_TEXT_CONFIG({
        .fontSize = 22,
        .textColor = UIGetClayColor(UIColor_Text)
    }));
    CLAY_TEXT(CLAY_STRING("Drag title bar, resize edges/corners, collapse or close."), CLAY_TEXT_CONFIG({
        .fontSize = 14,
        .textColor = UIGetClayColor(UIColor_SubText)
    }));

    Clay_ElementData windowElement = Clay_GetElementData(CLAY_ID("Window Test"));
    UIDivider(CLAY_ID("WindowTestDivider0"));
    WindowTestTextUnicode();
    UIDivider(CLAY_ID("WindowTestDivider1"));
    UICheckbox("Enable test option", &enabled);
    UISliderFloatValue("Window value", &testValue, 0.0f, 1.0f, 2);
    UISliderFloatValue("Local exposure", &exposure, 0.1f, 4.0f, 2);

    static const char* dropdownOptions[] = { "Alpha", "Beta", "Gamma", "Delta" };
    static u32 dropdownIndex = 1u;
    UIDropdown("Dropdown test", dropdownOptions, 4u, &dropdownIndex);

    static char textBuffer[512] = "Text area in a dockable window.\nTry selecting, typing, and overlapping windows.\0";
    static UITextAreaCustomData textCustomData;
    textCustomData.type = UICustomType_TextArea;
    textCustomData.buffer = textBuffer;
    textCustomData.capacity = sizeof(textBuffer);
    CLAY(CLAY_ID("WindowTestTextArea"), {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(100.0f) } },
        .custom = { .customData = &textCustomData }
    }) {}

    CLAY(CLAY_ID("WindowTestButtons"), {
        .layout = {
            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(38.0f) },
            .childGap = 10,
            .layoutDirection = CLAY_LEFT_TO_RIGHT
        }
    }) {
        if (UIButton("Reset", (Clay_Dimensions){ 96.0f, 34.0f }, false))
        {
            enabled = true;
            testValue = 0.35f;
            exposure = 1.0f;
        }
		if (UIButton("ClayTest", (Clay_Dimensions) { 96.0f, 34.0f }, false))
		{
			Clay_SetDebugModeEnabled(!Clay_IsDebugModeEnabled());
		}
    }

    UIEndWindow();
}

static bool GraphicsSectionHeader(Clay_ElementId id, const char* label, u32 section)
{
    gEditor.GraphicsSectionOpen[section] ^= UICollapsingHeader(id, UIStr(label), gEditor.GraphicsSectionOpen[section]);
    return gEditor.GraphicsSectionOpen[section];
}

static void DrawGraphicsWindow()
{
    RenderSettings* settings = &g_RenderSettings;

    Clay_ElementId windowID = (Clay_ElementId) { .id = StringToHash("Graphics Editor", 5381u) };
    if (UIBeginWindowId(windowID,"Graphics Editor", (float2){ 18.0f, 18.0f }, (float2){ 500.0f, 760.0f }, &gEditor.GraphicsOpen, 0u))
    {
        //UISpacing(CLAY_ID("GraphicsEditorDivider0"), 6.0f);
        // reserve the buttons row (38) plus the content child gap (12)
        CLAY(CLAY_ID("GraphicsEditorScroll"), UIScrollPanelDeclaration(UIWindowRemainingHeight(windowID, CLAY_ID("GraphicsEditorScroll"), 50.0f), 12u)) {
            
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorFeatureHeader"), "Features", GraphicsSection_Features)) {
                static const char* qualityOptions[] = { "Low", "Medium", "High", "Ultra" };
                if (UIDropdown("Quality", qualityOptions, 4u, &gEditor.QualityIndex))
                    ApplyQualityPreset(gEditor.QualityIndex);
                UICheckbox("Hi-Z occlusion culling", &settings->enableOcclusion);
                UICheckbox("HBAO ambient occlusion", &settings->enableHBAO);
                UICheckbox("Contact shadows", &settings->enableContactShadows);
                UICheckbox("Anti-aliasing (MLAA)", &settings->enableMLAA);
                UICheckbox("Bloom", &settings->enableBloom);
                UICheckbox("Soft particles", &settings->enableSoftParticles);
                static const char* msaaOptions[] = { "Off", "2x", "4x", "8x" }; 
                u32 msaaIndex = TrailingZeroCount32(settings->msaaSamples);
                if (UIDropdown("MSAA", msaaOptions, 4u, &msaaIndex))
                {
                    settings->msaaSamples = 1 << msaaIndex;
                }
                static const char* vsyncOptions[VSync_Count] = { "On", "Half rate", "Off" };
                UIDropdown("VSync", vsyncOptions, VSync_Count, &settings->vsyncMode);
                UICheckbox("Show MLAA edge mask", &settings->showMLAAEdges);
                UISliderFloatValue("LOD distance", &settings->lodDistanceModifier, 0.05f, 16.0f, 2);
                // scene resolution multiplier, the ui stays at native resolution
                UIEditFloat("Render scale", &settings->renderScale, 0.25f, 2.0f, 0.25, 3);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorSunHeader"), "Sun", GraphicsSection_Sun)) {
                UISliderFloatValue("Yaw"  , &settings->sunYaw  , -180.0f, 180.0f, 1);
                UISliderFloatValue("Pitch", &settings->sunPitch, -10.0f, 89.0f, 1);
                UICheckbox("Time of day", &settings->enableTimeOfDay);
                if (settings->enableTimeOfDay)
                {
                    UISliderFloatValue("Hour", &settings->timeOfDay, 0.0f, 24.0f, 2);
                    UISliderFloatValue("Day length (s)", &settings->dayLengthSeconds, 0.0f, 1200.0f, 0);
                }
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorLightHeader"), "Lights", GraphicsSection_Lights)) {
                RenderLightDebugInfo lightInfo = RendererGetLightDebugInfo();
                UICheckbox("Local lights", &settings->enableLocalLights);
                UICheckbox("Light frustum culling", &settings->enableLightFrustumCulling);
                UICheckbox("Light occlusion culling", &settings->enableLightOcclusionCulling);
                UICheckbox("Show light rects", &settings->showLightRects);
                UITextU32("Total lights", lightInfo.totalLights);
                UITextU32("Submitted lights", lightInfo.submittedLights);
                UITextU32("Max lights", lightInfo.maxLights);
                UIEditInt("Point shadow maps", &settings->maxVisiblePointShadows, 0, POINT_SHADOW_MAX_LIGHTS);
                UIEditInt("Spot shadow maps", &settings->maxVisibleSpotShadows, 0, SPOT_SHADOW_MAX_LIGHTS);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorWeatherHeader"), "Weather", GraphicsSection_Weather)) {
                UICheckbox("Weather cycle", &settings->enableWeather);
                if (settings->enableWeather)
                    UISliderFloatValue("State length (s)", &settings->weatherSeconds, 10.0f, 600.0f, 0);
                UISliderFloatValue("Cloud coverage", &settings->cloudCoverage, 0.0f, 1.0f, 2);
                UISliderFloatValue("Fogginess"     , &settings->fogginess    , 0.0f, 1.0f, 2);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorShadowHeader"), "Shadows", GraphicsSection_Shadows)) {
                UISliderFloatValue("Max distance"   , &settings->shadowMaxDistance      , 25.0f, 1000.0f, 1);
                UISliderFloatValue("Camera distance", &settings->shadowCameraDistance   , 10.0f,  500.0f, 1);
                UISliderFloatValue("Caster margin"  , &settings->shadowCasterDepthMargin, 10.0f,  500.0f, 1);
                UISliderFloatValue("Cascade overlap", &settings->shadowCascadeOverlap   ,  0.0f,   80.0f, 1);
                UISliderFloatValue("Split near"     , &settings->shadowSplitNearDistance,  1.0f,   80.0f, 1);
                UISliderFloatValue("PSSM lambda"    , &settings->shadowPSSMLambda       ,  0.0f,    1.0f, 2);
                UISliderFloatValue("Contact thickness", &settings->SSSThickness, 0.001f, 0.04f, 3);
                UISliderFloatValue("Contact edge threshold", &settings->SSSBilinearThreshold, 0.001f, 0.2f, 3);
                UISliderFloatValue("Contact contrast", &settings->SSSContrast, 1.0f, 8.0f, 2);
                UISliderFloatValue("Contact intensity", &settings->SSSIntensity, 0.0f, 1.0f, 2);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorHBAOHeader"), "HBAO", GraphicsSection_HBAO)) {
                UISliderFloatValue("Radius"   , &settings->hbaoRadius   , 0.05f, 5.0f, 2);
                UISliderFloatValue("Bias"     , &settings->hbaoBias     ,  0.0f, 1.0f, 2);
                UISliderFloatValue("Intensity", &settings->hbaoIntensity,  0.0f, 6.0f, 2);
                UISliderFloatValue("Power"    , &settings->hbaoPower    , 0.25f, 6.0f, 2);
                UIEditInt("Directions", &settings->hbaoDirections, 2, 16);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorPostHeader"), "Post / AA", GraphicsSection_Post)) {
                UISliderFloatValue("MLAA threshold", &settings->mlaaThreshold  , 0.01f, 0.25f, 3);
                UISliderFloatValue("Bloom threshold", &settings->bloomThreshold, 0.00f, 8.00f, 2);
                UISliderFloatValue("Bloom knee"     , &settings->bloomKnee     , 0.01f, 4.00f, 2);
                UISliderFloatValue("Bloom clamp"    , &settings->bloomClamp    , 1.00f, 128.0f, 1);
                UISliderFloatValue("Bloom intensity", &settings->bloomIntensity, 0.00f, 1.00f, 3);
                UICheckbox("Auto exposure", &settings->enableAutoExposure);
                UISliderFloatValue("Exposure"      , &settings->exposure       , 0.10f, 4.00f, 2);
                if (settings->enableAutoExposure)
                {
                    UISliderFloatValue("Auto exposure key"  , &settings->autoExposureKey  , 0.02f, 1.00f, 2);
                    UISliderFloatValue("Auto exposure speed", &settings->autoExposureSpeed, 0.10f, 10.0f, 2);
                    UISliderFloatValue("Auto exposure min"  , &settings->autoExposureMin  , 0.01f, 1.00f, 2);
                    UISliderFloatValue("Auto exposure max"  , &settings->autoExposureMax  , 1.00f, 32.0f, 1);
                }
                UISliderFloatValue("Gamma"         , &settings->gamma          , 1.00f, 3.20f, 2);
                UISliderFloatValue("God rays"      , &settings->godRayIntensity, 0.00f, 8.00f, 2);
                UIEditInt("God ray samples", &settings->godRaySamples, 0, 128);
                UICheckbox("Chromatic aberration", &settings->enableChromaticAberration);
                if (settings->enableChromaticAberration)
                    UISliderFloatValue("Aberration (px)", &settings->chromaticAberration, 0.00f, 32.00f, 2);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorDOFHeader"), "Depth of field", GraphicsSection_DOF)) {
                UICheckbox("Enable depth of field", &settings->enableDOF);
                if (settings->enableDOF)
                {
                    UICheckbox("Auto focus", &settings->dofAutoFocus);
                    if (settings->dofAutoFocus)
                        UISliderFloatValue("Focus speed", &settings->dofFocusSpeed, 0.10f, 20.0f, 1);
                    else
                        UISliderFloatValue("Focus distance", &settings->dofFocusDistance, 0.10f, 200.0f, 2);
                    UISliderFloatValue("Focal length (mm)", &settings->dofFocalLength, 12.0f, 300.0f, 0);
                    UISliderFloatValue("F-stop"           , &settings->dofFStop      , 0.70f, 22.0f, 1);
                    UISliderFloatValue("Max blur radius"  , &settings->dofMaxRadius  , 1.00f, DOF_MAX_RADIUS, 1);
                    static const char* dofQualityOptions[] = { "25 taps", "49 taps" };
                    UIDropdown("Quality", dofQualityOptions, 2u, &settings->dofQuality);
                }
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorFogHeader"), "Height fog", GraphicsSection_Fog)) {
                UICheckbox("Enable height fog", &settings->enableHeightFog);
                UISliderFloatValue("Density"    , &settings->fogDensity   , 0.00f,  1.00f, 2);
                UISliderFloatValue("Base height", &settings->fogHeight    , -50.0f, 50.00f, 1);
                UISliderFloatValue("Falloff"    , &settings->fogFalloff   , 0.001f, 0.50f, 3);
                UISliderFloatValue("Sun scatter", &settings->fogSunScatter, 0.00f,  1.00f, 2);
                UIColorEdit3("Color", settings->fogColor);
                UICheckbox("Volumetric (froxel)", &settings->enableVolumetricFog);
                if (settings->enableVolumetricFog)
                {
                    UISliderFloatValue("Anisotropy"    , &settings->volumetricAnisotropy, 0.00f, 0.95f, 2);
                    UISliderFloatValue("Sun shafts"    , &settings->volumetricSunScale  , 0.00f, 4.00f, 2);
                    UISliderFloatValue("Light scatter" , &settings->volumetricLightScale, 0.00f, 8.00f, 2);
                    UISliderFloatValue("Noise amount"  , &settings->volumetricNoiseAmount, 0.00f, 1.00f, 2);
                    UISliderFloatValue("Noise size"    , &settings->volumetricNoiseSize  , 0.50f, 50.0f, 1);
                    UISliderFloatValue("Noise speed"   , &settings->volumetricNoiseSpeed , 0.00f, 10.0f, 1);
                }
            }
        }
        CLAY(CLAY_ID("GraphicsEditorButtons"), {
            .layout = {
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(38.0f) },
                .childGap = 10,
                .layoutDirection = CLAY_LEFT_TO_RIGHT
            }
        }) {
            if (UIButton("Reset", (Clay_Dimensions){ 100.0f, 34.0f }, false))
            {
                gEditor.QualityIndex = 2u;
                *settings = RenderSettingsDefaults();
            }
        }
        UIEndWindow();
    }
}

static void DrawSettingsWindow()
{
    Clay_ElementId windowID = (Clay_ElementId) { .id = StringToHash("SettingsWindow", 5381u) };
    if (UIBeginWindowId(windowID, "Settings", (float2) { 18.0f, 18.0f }, (float2) { 500.0f, 760.0f }, &gEditor.SettingsOpen, 0u))
    {
        EditorSettingsLoad();

        CLAY_TEXT(CLAY_STRING("Editor"), CLAY_TEXT_CONFIG({
            .fontSize = 18,
            .textColor = UIGetClayColor(UIColor_Text)
        }));
        bool openLast = gEditor.OpenLastScene;
        if (UICheckbox("Open last active scene on startup", &openLast))
        {
            gEditor.OpenLastScene = openLast;
            EditorSettingsSave();
        }
        bool continueUI = gEditor.ContinueLastUI;
        if (UICheckbox("Continue from last UI", &continueUI))
        {
            gEditor.ContinueLastUI = continueUI;
            EditorSettingsSave();
            
            if (continueUI)
            {
                const char* layoutPath = ConcatWithTempPath(EDITOR_UI_LAYOUT_PATH, sizeof(EDITOR_UI_LAYOUT_PATH));
                if (layoutPath)
                {
                    UIWindowSaveLayout(layoutPath);
                    ArenaPopGlobal(4096);
                }
            }
        }
        CLAY_TEXT(CLAY_STRING("Last active scene:"), CLAY_TEXT_CONFIG({
            .fontSize = 13,
            .textColor = UIGetClayColor(UIColor_SubText)
        }));
        CLAY_TEXT(UIStr(gEditor.LastScene[0] ? gEditor.LastScene : "None"), CLAY_TEXT_CONFIG({
            .fontSize = 13,
            .textColor = UIGetClayColor(UIColor_Text)
        }));

        CLAY(CLAY_ID("SettingsButtons"), {
            .layout = {
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(34.0f) },
                .childGap = 10,
                .layoutDirection = CLAY_LEFT_TO_RIGHT
            }
        }) {
            if (UIButtonFlags("Clear Last Scene", (Clay_Dimensions){ 140.0f, 30.0f }, false, UIButtonFlag_FitText))
            {
                gEditor.LastScene[0] = '\0';
                EditorSettingsSave();
            }
        }

        UIDivider(CLAY_ID("SettingsPhysicsDivider"));
        CLAY_TEXT(CLAY_STRING("World Physics"), CLAY_TEXT_CONFIG({
            .fontSize = 18,
            .textColor = UIGetClayColor(UIColor_Text)
        }));

        // global (not per-scene); persisted to PhysicsSettings.txt and pushed live onto
        // the active world so edits take effect without reloading.
        Physics_Settings_Load();
        PhysicsSettings* phys = &g_PhysicsSettings;
        bool physChanged = UIEditFloat("Gravity", &phys->gravity[1], -1000.0f, 1000.0f, 0.02, 3);

        f32 substeps = (f32)phys->substepCount;
        if (UIEditInt("Substep count", &substeps, 1, 32))
        {
            phys->substepCount = (u32)substeps;
            physChanged = true;
        }

        physChanged |= UICheckbox("Enable sleeping", &phys->enableSleep);
        physChanged |= UICheckbox("Enable continuous collision", &phys->enableContinuous);

        // mesh colliders of dense meshes use render lod 1/2 (physics + acoustics), affects colliders built afterwards
        physChanged |= UIEditFloat("Collider max tris/m2 (0 = lod 0)", &phys->colliderMaxDensity, 0.0f, 1000.0f, 0.1, 1);
        f32 minTris = (f32)phys->colliderMinTriangles;
        if (UIEditInt("Collider lod min triangles", &minTris, 1, 100000))
        {
            phys->colliderMinTriangles = (u32)minTris;
            physChanged = true;
        }

        if (physChanged)
        {
            Physics_ApplyWorldSettings();
            Physics_Settings_Save();
        }

        UIEndWindow();
    }
}

static u32 EditorOpenWindowMask(void)
{
    return ((u32)gEditor.GraphicsOpen << 0) | ((u32)gEditor.SceneOpen << 1) | ((u32)gEditor.TexturesOpen << 2) | ((u32)gEditor.SettingsOpen << 3) |
           ((u32)gEditor.AssetsOpen << 4) | ((u32)gEditor.ConsoleOpen << 5) | ((u32)gEditor.TestOpen << 6) | ((u32)gEditor.SceneViewOpen << 7) |
           ((u32)gEditor.TerrainOpen << 8) | ((u32)gEditor.ImportTestOpen << 9) | ((u32)gEditor.AudioOpen << 10) | ((u32)gEditor.ParticlesOpen << 11) | ((u32)gEditor.TreesOpen << 12);
}

bool EditorSceneViewActive(void)
{
    return gEditor.SceneViewVisible;
}

float2 EditorSceneViewOrigin(void)
{
    return gEditor.SceneViewVisible ? gEditor.SceneViewContentPos : (float2){ 0.0f, 0.0f };
}

// mouse in ui units (window coordinates divided by the dpi scale)
static float2 EditorUIMouse(void)
{
    f32 mx, my;
    GetMousePos(&mx, &my);
    if (PlatformCtx.WindowWidth > 0 && PlatformCtx.WindowHeight > 0)
    {
        mx *= UIScreenW() / (f32)PlatformCtx.WindowWidth;
        my *= UIScreenH() / (f32)PlatformCtx.WindowHeight;
    }
    return (float2){ mx, my };
}

float2 EditorSceneMouse(void)
{
    if (!gEditor.SceneViewVisible)
    {
        f32 mx, my;
        GetMousePos(&mx, &my);
        return (float2){ mx, my };
    }
    // the view texture is rendered in swapchain pixels, the window in ui units
    float2 mouse = EditorUIMouse(), origin = EditorSceneViewOrigin();
    return (float2){ (mouse.x - origin.x) * g_UIDpiScale, (mouse.y - origin.y) * g_UIDpiScale };
}

bool EditorSceneViewPointVisible(float2 point)
{
    if (!gEditor.SceneViewVisible) return true;
    if (point.x < gEditor.SceneViewContentPos.x || point.y < gEditor.SceneViewContentPos.y ||
        point.x > gEditor.SceneViewContentPos.x + gEditor.SceneViewContentSize.x ||
        point.y > gEditor.SceneViewContentPos.y + gEditor.SceneViewContentSize.y) return false;
    Clay_ElementId windowID = { .id = StringToHash(SCENE_VIEW_TITLE, 5381u) };
    return UIWindowPointVisible(windowID, point);
}

bool EditorSceneInteractAllowed(void)
{
    float2 uiMouse = EditorUIMouse();
    f32 mx = uiMouse.x, my = uiMouse.y;
    if (gEditor.SceneViewVisible) return EditorSceneViewPointVisible((float2){ mx, my });
    if (my < 42.0f) return false; // editor tab bar
    return !UIAnyWindowHovered();
}

static void DrawSceneViewWindow(void)
{
    gEditor.SceneViewVisible = false;
    Clay_ElementId windowID = { .id = StringToHash(SCENE_VIEW_TITLE, 5381u) };
    if (!UIBeginWindowId(windowID, SCENE_VIEW_TITLE, (float2){ 420.0f, 80.0f }, (float2){ 960.0f, 620.0f }, &gEditor.SceneViewOpen, 0u)) return;

    gEditor.SceneViewImage = (UIImageData){ .texture = RenderGetFinalTexture() };
    Clay_ElementId imageId = CLAY_ID("SceneViewImage");
    if (gEditor.SceneViewImage.texture)
    {
        CLAY(imageId, {
            .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) } },
            .image = { .imageData = &gEditor.SceneViewImage }
        }) {}
    }

    // last frame's content rect, next frame's scene renders at this size
    Clay_ElementData imageData = Clay_GetElementData(imageId);
    if (imageData.found && imageData.boundingBox.width >= 1.0f && imageData.boundingBox.height >= 1.0f)
    {
        gEditor.SceneViewContentPos = (float2){ imageData.boundingBox.x, imageData.boundingBox.y };
        gEditor.SceneViewContentSize = (float2){ imageData.boundingBox.width, imageData.boundingBox.height };
        gEditor.SceneViewVisible = true;
    }
    UIEndWindow();
}

static bool EditorWindowIsMaximized(void)
{
    return (SDL_GetWindowFlags(g_SDLWindow) & SDL_WINDOW_MAXIMIZED) != 0u;
}

static void EditorToggleWindowMaximized(void)
{
    if (EditorWindowIsMaximized()) SDL_RestoreWindow(g_SDLWindow);
    else SDL_MaximizeWindow(g_SDLWindow);
}

static bool EditorPointInBox(Clay_BoundingBox box, f32 x, f32 y)
{
    return x >= box.x && y >= box.y && x <= box.x + box.width && y <= box.y + box.height;
}

static void EditorCacheTabBarButtonBox(Clay_ElementId id)
{
    if (gEditor.TabBarButtonBoxCount >= ARRAY_SIZE(gEditor.TabBarButtonBoxes)) return;
    Clay_ElementData data = Clay_GetElementData(id);
    if (!data.found) return;
    gEditor.TabBarButtonBoxes[gEditor.TabBarButtonBoxCount++] = data.boundingBox;
}

static Clay_Color EditorButtonColor(bool hovered, bool selected)
{
    if (hovered) return UIGetClayColor(UIColor_Hovered);
    if (selected) return UIGetClayColor(UIColor_SelectedBorder);
    return UIGetClayColor(UIColor_Quad);
}

static bool EditorTabBarIconButton(Clay_ElementId id, UIImageData* image, Clay_Dimensions size)
{
    bool clicked = false;
    f32 radius = UIFloatStackZero(UIFloat_CornerRadius) ? size.height * 0.5f : UIGetFloat(UIFloat_CornerRadius);
    CLAY(id, {
        .layout = {
            .sizing = { CLAY_SIZING_FIXED(size.width), CLAY_SIZING_FIXED(size.height) },
            .childAlignment = { CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER }
        },
        .backgroundColor = EditorButtonColor(Clay_Hovered(), false),
        .cornerRadius = CLAY_CORNER_RADIUS(radius),
        .border = { .color = UIGetClayColor(UIColor_Border), .width = CLAY_BORDER_ALL(UIGetFloat(UIFloat_BorderWidth)) }
    }) {
        if (UIClicked()) clicked = true;
        if (image && image->texture)
        {
            CLAY(CLAY_ID_LOCAL("Icon"), {
                .layout = { .sizing = { CLAY_SIZING_FIXED(16.0f), CLAY_SIZING_FIXED(16.0f) } },
                .image = { .imageData = image }
            }) {}
        }
    }
    return clicked;
}

// a tab-bar dropdown that toggles a group of window-open flags. `names[i]` labels the row,
// `flags[i]` points at the bool the row toggles. clicking a row flips that window open/closed.
static void EditorWindowMenu(Clay_ElementId id, Clay_String label, const char* const* names, bool* const* flags, u32 count)
{
    UIMenuItem items[16];
    if (count > ARRAY_SIZE(items)) count = ARRAY_SIZE(items);
    for (u32 i = 0u; i < count; i++) { items[i].label = names[i]; items[i].checked = *flags[i]; }

    s32 clicked = UIMenuButton(id, label, (Clay_Dimensions){ UIGetFloat(UIFloat_ButtonSize), 25.0f }, items, count);
    if (clicked >= 0) *flags[clicked] ^= true;
}

static bool EditorPointInCachedTabBarButton(f32 x, f32 y)
{
    for (u32 i = 0; i < gEditor.TabBarButtonBoxCount; i++)
        if (EditorPointInBox(gEditor.TabBarButtonBoxes[i], x, y)) return true;
    return false;
}

static SDL_HitTestResult SDLCALL EditorWindowHitTest(SDL_Window* window, const SDL_Point* area, void* data)
{
    (void)data;
    if (!window || !area) return SDL_HITTEST_NORMAL;

    SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    if ((flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN)) != 0u) return SDL_HITTEST_NORMAL;

    int width, height;
    SDL_GetWindowSize(window, &width, &height);

    const int edge = 8;
    bool left   = area->x >= 0 && area->x < edge;
    bool right  = area->x >= width - edge && area->x < width;
    bool top    = area->y >= 0 && area->y < edge;
    bool bottom = area->y >= height - edge && area->y < height;

    if (top && left)     return SDL_HITTEST_RESIZE_TOPLEFT;
    if (top && right)    return SDL_HITTEST_RESIZE_TOPRIGHT;
    if (bottom && left)  return SDL_HITTEST_RESIZE_BOTTOMLEFT;
    if (bottom && right) return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
    if (left)   return SDL_HITTEST_RESIZE_LEFT;
    if (right)  return SDL_HITTEST_RESIZE_RIGHT;
    if (top)    return SDL_HITTEST_RESIZE_TOP;
    if (bottom) return SDL_HITTEST_RESIZE_BOTTOM;

    if ((f32)area->y < gEditor.TabBarHitTestHeight && !EditorPointInCachedTabBarButton((f32)area->x, (f32)area->y))
        return SDL_HITTEST_DRAGGABLE;

    return SDL_HITTEST_NORMAL;
}

bool EditorInit()
{
    gEditor.TabBarHitTestHeight = EDITOR_TAB_BAR_HEIGHT;
    if (!SDL_SetWindowHitTest(g_SDLWindow, EditorWindowHitTest, NULL))
        AX_WARN("failed to set editor window hit test: %s", SDL_GetError());

    gEditor.LogoTexture = rImportTexture("Assets/Icons/CLogo.png", TexFlags_MipMap, "EditorLogo");
    gEditor.LogoImage   = UIImageFromTexture(&gEditor.LogoTexture);
	const u32 color = 0xFF115694;
    gEditor.MinimizeTexture = Create64pxBitTexture(EditorMinimizeIconRows, gEditor.MinimizePixels, color, "EditorMinimizeIcon");
    gEditor.MaximizeTexture = Create64pxBitTexture(EditorMaximizeIconRows, gEditor.MaximizePixels, color, "EditorMaximizeIcon");
    gEditor.RestoreTexture  = Create64pxBitTexture(EditorRestoreIconRows , gEditor.RestorePixels , color, "EditorRestoreIcon");
    gEditor.CloseTexture    = Create64pxBitTexture(EditorCloseIconRows   , gEditor.ClosePixels   , color, "EditorCloseIcon");
    gEditor.MinimizeImage = UIImageFromTexture(&gEditor.MinimizeTexture);
    gEditor.MaximizeImage = UIImageFromTexture(&gEditor.MaximizeTexture);
    gEditor.RestoreImage  = UIImageFromTexture(&gEditor.RestoreTexture);
    gEditor.CloseImage    = UIImageFromTexture(&gEditor.CloseTexture);
    EditorSettingsLoad();
    if (gEditor.ContinueLastUI)
    {
        const char* layoutPath = ConcatWithTempPath(EDITOR_UI_LAYOUT_PATH, sizeof(EDITOR_UI_LAYOUT_PATH));
        if (layoutPath)
        {
            UIWindowLoadLayout(layoutPath);
            ArenaPopGlobal(4096);
        }
    }
#ifdef __ANDROID__
    // adb shell setprop debug.cengine.scene 1: empty scene, measures the fixed render cost without terrain streaming
    if (AndroidProp("debug.cengine.scene", 0) == 1) return false;
#endif
#if defined(IS_WEB) || defined(__ANDROID__)
    // the web and android builds ship the gameplay scene only: terrain, foliage, character and tools (Web/assets.txt)
    return Scene_OpenActive("Assets/Scenes/Terrain.scene", NULL) != NULL;
#else
    if (gEditor.OpenLastScene && gEditor.LastScene[0])
        return Scene_OpenActive(gEditor.LastScene, NULL) != NULL;
    return false;
#endif
}

void GraphicsEditorUI(void)
{
    const f32 tabBarHeight = EDITOR_TAB_BAR_HEIGHT;
    // static char textArea[512] = "Text area 中文测试 日本語テスト\nArabic: العربية\nGreek: Ελληνικά";
    // UIText("SDF + Slug Immediate UI", (float2){ 56.0f, 56.0f });
    // UITextArea("Text Area", (float2){ 56.0f, 292.0f }, textArea, (u32)sizeof(textArea), (float2){ 520.0f, 160.0f });
      
    if (GetKeyPressed(SDLK_F7)) gEditor.ShowFps = !gEditor.ShowFps;
#ifdef __ANDROID__
    static bool fpsDefaultApplied = false;
    if (!fpsDefaultApplied) { gEditor.ShowFps = true; fpsDefaultApplied = true; } // no F7 on a phone
#endif

    int screenWidth = (int)UIScreenW(); // ui units, not window pixels
    int screenHeight = (int)UIScreenH();
    u16 borderWidth = (u16)UIGetFloat(UIFloat_BorderWidth);

    UIWindowSetTopInset(tabBarHeight);

    u32 openMaskBefore = EditorOpenWindowMask();
    UIPushFloat(UIFloat_BorderWidth, 0.0f);
    CLAY(CLAY_ID("TabBar"), {
        .layout = {
            .sizing = { CLAY_SIZING_FIXED(screenWidth), CLAY_SIZING_FIXED(tabBarHeight) },
            .childAlignment = { .x = CLAY_ALIGN_X_LEFT, .y = CLAY_ALIGN_Y_CENTER },
            .layoutDirection = CLAY_LEFT_TO_RIGHT
        },
        .backgroundColor = UIPanelColor(),
    }) {

        CLAY(CLAY_ID("TabBarLeft"), {
            .layout = { 
                .sizing = { CLAY_SIZING_FIXED(screenWidth >> 1), CLAY_SIZING_GROW(0) },
                .childAlignment = { .x = CLAY_ALIGN_X_LEFT, .y = CLAY_ALIGN_Y_CENTER },
                .childGap = 15,
                .padding  = { 20, 0 },
                .layoutDirection = CLAY_LEFT_TO_RIGHT
            }
        }) {
            UIPushFloatAdd(UIFloat_TextScale, -0.15f);
            UIPushFloat(UIFloat_CornerRadius, 1.0f);
            if (gEditor.LogoImage.texture)
            {
                CLAY(CLAY_ID("TabBarLogo"), {
                    .layout = { .sizing = { CLAY_SIZING_FIXED(26.0f), CLAY_SIZING_FIXED(26.0f) } },
                    .image = { .imageData = &gEditor.LogoImage }
                }) {
                    if (UIClicked()) AX_LOG("C Engine logo clicked. The C is for chaos.");
                }
            }
            // tab-bar dropdowns, grouped by purpose. add another button by copying a block
            // with a fresh CLAY_ID/label and its own names/flags, then cache its box below.
            EditorWindowMenu(CLAY_ID("Scene"), CLAY_STRING("Scene"),
                (const char*[]){ "Scene", "Textures", "Terrain" },
                (bool*[]){ &gEditor.SceneOpen, &gEditor.TexturesOpen, &gEditor.TerrainOpen }, 3u);

            EditorWindowMenu(CLAY_ID("Windows"), CLAY_STRING("Windows"),
                (const char*[]){ "Graphics", "Settings", "Assets", "Console", "Test", "View", "Audio", "Particles", "Trees" },
                (bool*[]){ &gEditor.GraphicsOpen, &gEditor.SettingsOpen, &gEditor.AssetsOpen, &gEditor.ConsoleOpen, &gEditor.TestOpen, &gEditor.SceneViewOpen, &gEditor.AudioOpen, &gEditor.ParticlesOpen, &gEditor.TreesOpen }, 9u);

        #if !defined(IS_WEB)
            CLAY(CLAY_ID("TabBarCompileShaders"), {0}) // the box the window drag hit test skips
            {
                const bool compiling = ShaderPackCompiling();
                if (UIButtonFlags(compiling ? "Compiling..." : "Compile Shaders", (Clay_Dimensions){ UIGetFloat(UIFloat_ButtonSize), 25.0f }, compiling, UIButtonFlag_FitText))
                    ShaderPackCompile();
            }
        #endif

            UIPopFloat(UIFloat_CornerRadius);
            UIPopFloat(UIFloat_TextScale);
        }

        CLAY(CLAY_ID("TabBarRight"), {
            .layout = { 
                .sizing = { CLAY_SIZING_FIXED((screenWidth >> 1) - 10), CLAY_SIZING_GROW(0) },
                .childAlignment = { .x = CLAY_ALIGN_X_RIGHT, .y = CLAY_ALIGN_Y_CENTER },
                .childGap = 15,
            }
        }) {
            UIPushFloat(UIFloat_CornerRadius, 9.0f);
            UIButtonPushColors(UCOLOR_GOLD, UCOLOR_GOLD, UCOLOR_ORANGE);
            
            if (EditorTabBarIconButton(CLAY_ID("TabBarMinimizeProgram"), &gEditor.MinimizeImage, (Clay_Dimensions) { 23, 23 }))
            {
                SDL_MinimizeWindow(g_SDLWindow);
            }

            UIButtonPushColors(UCOLOR_SUCCESS, UCOLOR_DARK_GREEN, UCOLOR_GREEN);
            if (EditorTabBarIconButton(CLAY_ID("TabBarMaximizeProgram"), EditorWindowIsMaximized() ? &gEditor.RestoreImage : &gEditor.MaximizeImage, (Clay_Dimensions) { 23, 23 }))
            {
                EditorToggleWindowMaximized();
            }
 
            UIButtonPushColors(UCOLOR_ERROR, UCOLOR_DARK_RED, UCOLOR_RED);
            if (EditorTabBarIconButton(CLAY_ID("TabBarExitProgram"), &gEditor.CloseImage, (Clay_Dimensions) { 23, 23 }))
            {
                extern void DestroyMain();
                DestroyMain();
            }
         
            UIPopFloat(UIFloat_CornerRadius);
            UIButtonPopColors();
            UIButtonPopColors();
            UIButtonPopColors();
        }
    }

    gEditor.TabBarButtonBoxCount = 0u;
    EditorCacheTabBarButtonBox(CLAY_ID("Scene"));
    EditorCacheTabBarButtonBox(CLAY_ID("Windows"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarCompileShaders"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarMinimizeProgram"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarMaximizeProgram"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarExitProgram"));
    EditorCacheTabBarButtonBox(CLAY_ID("TabBarLogo"));

    UIPopFloat(UIFloat_BorderWidth);
    // windows
    {
        if (gEditor.ShowFps) ShowFps();
        bool sceneViewWasVisible = gEditor.SceneViewVisible;
        if (!sceneViewWasVisible) DrawSceneLightGizmos(&g_Camera);
        DrawSceneViewWindow();
        WindowTestUI();
        DrawSettingsWindow();
        DrawSceneWindow(&gEditor.SceneOpen);
        DrawTexturesWindow(&gEditor.TexturesOpen);
        DrawAssetsWindow(&gEditor.AssetsOpen);
        DrawTerrainWindow(&gEditor.TerrainOpen);
        DrawConsoleWindow(&gEditor.ConsoleOpen);
        DrawAudioWindow(&gEditor.AudioOpen);
        DrawParticlesWindow(&gEditor.ParticlesOpen);
        DrawTreeEditorWindow(&gEditor.TreesOpen);
        DrawGraphicsWindow();
    }

    if (EditorOpenWindowMask() != openMaskBefore) UIWindowMarkLayoutChanged();
    if (UIWindowConsumeLayoutChanged() && gEditor.ContinueLastUI)
    {
        const char* layoutPath = ConcatWithTempPath(EDITOR_UI_LAYOUT_PATH, sizeof(EDITOR_UI_LAYOUT_PATH));
        if (layoutPath)
        {
            UIWindowSaveLayout(layoutPath);
            ArenaPopGlobal(4096);
        }
    }

    // the renderer sizes the scene to the view content (0 0 = fullscreen like before)
    if (gEditor.SceneViewVisible) SetSceneViewSize((u32)(gEditor.SceneViewContentSize.x * g_UIDpiScale + 0.5f), (u32)(gEditor.SceneViewContentSize.y * g_UIDpiScale + 0.5f));
    else SetSceneViewSize(0u, 0u);

    // appear on top of the scene image, filtered to spots where the view is unobstructed
    if (gEditor.SceneViewVisible) DrawSceneLightGizmos(&g_Camera);

    TouchControlsDraw(); // on top of everything, no-op until a finger touched the screen
}