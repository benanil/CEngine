//------------------------------------------------------------------------
#include "Include/Scene.h"
#include "Include/Platform.h"
#include "Include/UIWindow.h"

bool sceneSavePopupOpen;
bool sceneSaveConfirmOpen;
bool sceneDeletePopupOpen;

char sceneSaveName[128];
char sceneDeletePath[512];
// sceneeditor.c
extern void EditorSaveSceneAs(const char* name);
extern void EditorSaveSceneAs(const char* name);
extern void SceneDeleteWithDependencies(const char* path);
extern void EditorSaveActiveScene(void);

// Save popup and window
void SceneSavePopup(void)
{
    if (!sceneSavePopupOpen) return;
    if (!UIBeginPopup("Save Scene", (float2){ 380.0f, 190.0f }, &sceneSavePopupOpen)) return;

    UIPopupNameInput(sceneSaveName, sizeof(sceneSaveName));
    UIPopupResult result = UIPopupButtons("Save", NULL, "Cancel");
    if (result == UIPopupResult_Confirm && sceneSaveName[0])
    {
        EditorSaveSceneAs(sceneSaveName);
        sceneSavePopupOpen = false;
    }
    else if (result == UIPopupResult_Cancel) sceneSavePopupOpen = false;
    UIEndWindow();
}

void SceneSaveConfirmPopup(void)
{
    if (!sceneSaveConfirmOpen) return;
    if (Scene_GetActivePath()[0] == '\0')
    {
        sceneSaveConfirmOpen = false;
        return;
    }
    if (!UIBeginPopup("Save Scene?", (float2){ 460.0f, 180.0f }, &sceneSaveConfirmOpen)) return;

    UIPopupText("Overwrite the active scene?", Scene_GetActivePath());
    UIPopupResult result = UIPopupButtons("Save", "Save As New", "Cancel");
    if (result == UIPopupResult_Confirm) EditorSaveActiveScene();
    if (result == UIPopupResult_Alt)
    {
        sceneSavePopupOpen = true;
        sceneSaveName[0] = '\0';
    }
    if (result != UIPopupResult_None) sceneSaveConfirmOpen = false;
    UIEndWindow();
}

void SceneDeletePopup(void)
{
    if (!sceneDeletePopupOpen) return;
    if (sceneDeletePath[0] == '\0')
    {
        sceneDeletePopupOpen = false;
        return;
    }
    if (!UIBeginPopup("Delete Scene?", (float2){ 480.0f, 200.0f }, &sceneDeletePopupOpen)) return;

    UIPopupText("Delete this scene and baked texture sidecars?", sceneDeletePath);
    UIPopupText("Bundle .abm/.basis sources are kept.", NULL);
    UIPopupResult result = UIPopupButtons("Delete", NULL, "Cancel");
    if (result == UIPopupResult_Confirm)
    {
        SceneDeleteWithDependencies(sceneDeletePath);
        sceneDeletePath[0] = '\0';
    }
    if (result != UIPopupResult_None) sceneDeletePopupOpen = false;
    UIEndWindow();
}
