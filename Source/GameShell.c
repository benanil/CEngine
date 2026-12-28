// game build (GAME_BUILD, CMake CENGINE_GAME): stands in for the editor. the same entry points Main.c calls,
// without windows, gizmos, picking or importers. opens GAME_START_SCENE and draws the touch controls
#ifdef GAME_BUILD
#include "Include/Platform.h"
#include "Include/Scene.h"
#include "Include/TouchControls.h"
#include "Include/StatsOverlay.h"
#include "Include/Editor.h"

bool TerrainEditorUpdate(Camera* camera)     { (void)camera; return false; }
bool EditorGizmoUpdate(Camera* camera)       { (void)camera; return false; }
bool EditorLightGizmoUpdate(Camera* camera)  { (void)camera; return false; }
void EditorPickingUpdate(Camera* camera)     { (void)camera; }
bool EditorSceneInteractAllowed(void)        { return true; }
void EditorConsoleInit(void)                 {}
void EditorSceneStartup(void)                {}
void EditorSceneHotkeys(void)                {}
void EditorGizmoSubmitLines(void)            {}
bool EditorPlayAnimations(void)              { return true; } // asked when no gameplay is running

// gameplay debug drawing compiles to nothing
void GizmoSetLineWidth(f32 width)                                      { (void)width; }
void GizmoLine(v128f a, v128f b, u32 color)                            { (void)a; (void)b; (void)color; }
void GizmoQuad(v128f a, v128f b, v128f c, v128f d, u32 color)          { (void)a; (void)b; (void)c; (void)d; (void)color; }
void GizmoRing(v128f center, v128f axis, f32 radius, u32 color)        { (void)center; (void)axis; (void)radius; (void)color; }
void GizmoArrow(v128f center, v128f axisDir, f32 size, u32 color)      { (void)center; (void)axisDir; (void)size; (void)color; }
void GizmoPlane(v128f center, v128f spanA, v128f spanB, f32 start, f32 end, u32 color) { (void)center; (void)spanA; (void)spanB; (void)start; (void)end; (void)color; }
void GizmoSphere(v128f center, f32 radius, u32 color)                  { (void)center; (void)radius; (void)color; }
void GizmoCapsule(v128f a, v128f b, f32 radius, u32 color)             { (void)a; (void)b; (void)radius; (void)color; }
void GizmoCapsuleAt(v128f position, f32 height, f32 radius, u32 color) { (void)position; (void)height; (void)radius; (void)color; }
void GizmoAABB(v128f worldMin, v128f worldMax, u32 color)              { (void)worldMin; (void)worldMax; (void)color; }
void GizmoCube(v128f position, v128f halfExtend, u32 color)            { (void)position; (void)halfExtend; (void)color; }

void EditorDrawUI(void)
{
    TouchControlsDraw(); // no-op until a finger touched the screen
    StatsOverlay_Update(12.0f);
}

bool EditorInit(void)
{
    if (!Scene_OpenActive(GAME_START_SCENE, NULL))
    {
        AX_WARN("game scene %s did not load", GAME_START_SCENE);
        return false;
    }
    return true;
}
#endif
