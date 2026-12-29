#ifndef CP_EDITOR_INTERNAL
#define CP_EDITOR_INTERNAL

#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"

#if defined(__cplusplus)
extern "C" {
#endif

typedef struct SceneObjectSelection_
{
    bool valid;
    u32 skinned;

    u32 groupIdx;
    u32 bundleIdx;
    u32 entityId;

    u32 animIdx;
    f32 animTime;
} SceneObjectSelection;

extern u32 sceneSelectedEntity;
extern u32 sceneSelectedBundle; // BundleHandle
extern u32 sceneSelectedLight;  // LightHandle
extern SceneObjectSelection sceneObjectSelection;
extern bool sceneSavePopupOpen;
extern bool sceneSaveConfirmOpen;
extern bool sceneDeletePopupOpen;
extern char sceneSaveName[128];
extern char sceneDeletePath[512];

struct Scene_* EditorNewScene(void);
// tells the user an object hit ENTITY_MAX_SCALE, safe to call every frame of a drag
void EditorWarnMaxScale(void);
struct Camera_;
// implemented in SceneEditor.c
void DrawSceneWindow(bool* open);
void DrawTexturesWindow(bool* open);
// implemented in AudioWindow.c, also runs the audio test scenarios and gizmos while closed
void DrawAudioWindow(bool* open);
// placed sounds belong to the active scene and are cleared when another scene opens, nothing is saved
typedef struct AudioSceneSound_
{
    char   event[32];
    float3 position;
} AudioSceneSound;
// replaces the placed sounds of the active scene, listener: optional start camera, NULL keeps the camera
void AudioSceneSounds_Set(const AudioSceneSound* sounds, u32 count, const float3* listener, f32 yaw, f32 pitch);

// implemented in ParticleDemo.c, builds the compute particle showcase scene and feeds its emitters every frame
void DrawParticlesWindow(bool* open);

// implemented in TreeEditor.c, procedural tree parameters with a generated preview scene
void DrawTreeEditorWindow(bool* open);

// implemented in AudioTestScenes.c: builds procedural acoustic test scenes in memory, nothing is saved
void AudioTestScenesUI(void);
// implemented in SSRDemo.c: builds procedural screen space reflection test scenes in memory, nothing is saved
void SSRDemoUI(void);
void EditorImportMeshToScene(const char* path);
void EditorOpenImportDetail(const char* path);
void EditorOpenScene(const char* path);
void EditorSceneStartup(void);
void EditorPickingUpdate(struct Camera_* camera);
bool EditorLightGizmoUpdate(struct Camera_* camera);
void DrawSceneLightGizmos(struct Camera_* camera);

// every editor window is one draw function, registered in the kEditorWindows table of Editor.c.
// it owns its state in its own file and returns early while *open is false
typedef void (*EditorDrawWindow)(bool* open);

// implemented in Editor.c
void EditorSaveUILayout(void);

// implemented in SettingsWindow.c, persisted to EditorSettings.txt
typedef struct EditorSettings_
{
    bool OpenLastScene;
    bool ContinueLastUI;
    bool ShowLightIcons; // scene view icons of the local lights, also what picks them
    bool ShowProbeIcons; // scene view icons of the reflection probes
    bool PlayAnimations; // skinned entities play their clip in the editor, off holds the pose they have
    bool DebugLines;     // gizmo lines: ragdoll capsules, and the skinned triangle under the mouse
    u32 DpiPercent;      // editor ui size on top of the display scale
    char LastScene[512];
} EditorSettings;

extern EditorSettings g_EditorSettings;
void EditorSettingsLoad(void); // loads once, later calls return
void EditorSettingsSetLastScene(const char* path);
void EditorSettingsSave(void);
void DrawSettingsWindow(bool* open);

// implemented in GraphicsWindow.c
void DrawGraphicsWindow(bool* open);

// implemented in PublishWindow.c: runs Build/Publish.py in the background. game = the CENGINE_GAME build with the
// baked assets of Web/assets.txt (no editor), engine = the full editor build. no-ops on web and android
typedef enum PublishPlatform_
{
    PublishPlatform_Windows,
    PublishPlatform_Web,
    PublishPlatform_WebMobile,
    PublishPlatform_Android,
    PUBLISH_PLATFORM_COUNT
} PublishPlatform;
void        DrawPublishWindow(bool* open);
const char* PublishPlatformName(u32 platform);
bool        PublishRunning(void);
void        PublishStartGame(u32 platformMask);   // bits of PublishPlatform
void        PublishStartEngine(void);

// implemented in TestWindow.c
void DrawTestWindow(bool* open);

// implemented in SceneViewWindow.c. while it is open the 3d scene renders at the window
// content size and picking, gizmos and light icons work in scene view local coordinates
void   DrawSceneViewWindow(bool* open);
void   EditorSceneViewEndFrame(void);           // sizes the scene to the view, draws its light gizmos
bool   EditorSceneViewActive(void);
float2 EditorSceneViewOrigin(void);            // content rect top left, zero when inactive
float2 EditorSceneMouse(void);                 // mouse in camera viewport pixels, what ScreenPointToRay takes
float2 EditorUIMouse(void);                    // mouse in ui units
// world point -> ui units over the scene rect (icons), depth: distance along the camera forward. false off screen
bool   EditorSceneProject(struct Camera_* camera, v128f world, float2* outUI, f32* outDepth);
bool   EditorSceneInteractAllowed(void);       // mouse may pick or drag in the 3d scene
bool   EditorSceneViewPointVisible(float2 point); // screen point shows the scene, not covered by other ui

// implemented in EditorGizmo.c, update returns true while the gizmo owns the mouse.
// AddTarget toggles the object in the multi selection (ctrl click)
void EditorGizmoSetTarget(u32 id);
// gizmo targets that are a bare scene owned position instead of entities (Lights.c resolves them)
typedef enum EditorPointKind_ { EditorPoint_None, EditorPoint_Light, EditorPoint_Probe } EditorPointKind;
void EditorGizmoSetPointTarget(u32 kind, u32 handle); // LightHandle or ProbeHandle
bool EditorGizmoPointTarget(u32* kind, u32* handle); // false when the selection is entities or nothing
// implemented in Lights.c: the position (and box half extents, NULL for lights) of a point target, false when gone
bool EditorPointTargetResolve(u32 kind, u32 handle, f32** position, f32** halfExtents);
void EditorGizmoAddTarget(u32 id);
void EditorGizmoClear(void);
bool EditorGizmoDuplicateSelected(void);
bool EditorGizmoDeleteSelected(void);
bool EditorGizmoUpdate(struct Camera_* camera);

// implemented in AssetsEditor.c
void DrawAssetsWindow(bool* open);

// implemented in TerrainEditor.c. update runs the brush (cursor raycast + sculpt/
// paint on drag) and returns true while it owns the mouse
void DrawTerrainWindow(bool* open);
bool TerrainEditorUpdate(struct Camera_* camera);

// implemented in ConsoleEditor.c, init installs the sdl log hook so logs are
// recorded from startup even while the window is closed
void EditorConsoleInit(void);
void DrawConsoleWindow(bool* open);

bool SceneRowRightClicked(Clay_ElementId id);
bool EditorImportNeedsDetailWarning(const char* normalizedPath);

void SceneSavePopup(void);
void SceneSaveConfirmPopup(void);
void SceneDeletePopup(void);

void SceneSelectObject(u32 entityHandle);

void SceneTreeUI(struct Scene_* scene, Clay_ElementId windowId);

void SceneInspectorUI(struct Scene_* scene);

void SceneLightsUI(struct Scene_* scene);
void SceneProbesUI(struct Scene_* scene); // Lights.c
void SceneMaterialUI(struct Scene_* scene); // MaterialInspector.c
// the material window, the texture picker and materials dropped on objects. every frame, after the windows
void MaterialEditorUpdate(void);
void MaterialWindowOpen(const char* path); // of a .mat file
// compresses the images in the background, then gives the foliage type the material
void MaterialAssignFoliage(u32 type, u32 local, const char* path);
// image boxes of the material ui, for other windows. the strings (192 bytes at least) must outlive the file picker
void MaterialPathBoxes(Clay_String idName, char* albedo, char* normal, char* arm);
void MaterialFoliageBox(u32 type, u32 local);

void SceneEventDeleteBundle(void* unused);
void SceneEventDuplicateBundle(void* unused);
void SceneEventDeleteNode(void* unused);
void SceneDeleteSelectedObject(void);

void SceneImportDetailPopup(void);

#if defined(__cplusplus)
}
#endif

#endif // CP_EDITOR_INTERNAL
