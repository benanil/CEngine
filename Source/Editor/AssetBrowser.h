// an assets browser window as an object: the editor's Assets windows and the file pickers are instances of it
#ifndef ASSET_BROWSER_H
#define ASSET_BROWSER_H

#include "Include/Common.h"
#include "Include/UIWindow.h"
#include "Include/UIRenderer.h"

#define ASSET_MAX_PATH      1024
#define ASSET_MAX_ENTRIES   (1024 * 16)
#define ASSET_FOLDER_STATES 256
#define ASSET_MAX_SELECTED  64u

typedef enum AssetPickMode_
{
    AssetPick_None, // a plain browser
    AssetPick_Open, // picks an existing file
    AssetPick_Save  // picks a folder and a name
} AssetPickMode;

typedef struct AssetBrowser_
{
    u32  id; // makes the window and its elements unique, never 0 once initialized
    char title[48];
    char folder[ASSET_MAX_PATH];
    char selected[ASSET_MAX_PATH]; // the last clicked entry, the result of a pick
    u64  selection[ASSET_MAX_SELECTED]; // path hashes of every selected entry
    u32  numSelected;
    u32  anchorItem;               // grid index a shift click selects from
    u64  pendingSingle;            // a press on a selected item: it alone stays when no drag follows
    bool movePopup;
    char moveTarget[ASSET_MAX_PATH];
    char search[64];
    char nameInput[128];
    char filter[64];               // pick modes: ".png;.jpg", empty shows everything
    UITextAreaCustomData searchData, saveData;
    u32  pickMode;                 // AssetPickMode
    bool picked;                   // a file was chosen this frame
    bool createPopup, createIsFile, deletePopup;
    bool treeRootOpen, treeDragging, cursorOwned;
    f32  treeWidth;
    f32  lastClickTime;            // double click detection, two quick presses on one item
    u32  lastClickHash;
    u32  folderHash[ASSET_FOLDER_STATES]; // open flags of the tree, linear probe insert only
    u8   folderOpen[ASSET_FOLDER_STATES];
    bool listView;                 // one line per entry, folders open in place
    u32  numGridItems;
    u16  gridItems[ASSET_MAX_ENTRIES]; // the shown entries in order, of both views
    u8   gridDepth[ASSET_MAX_ENTRIES]; // indent of the list view
} AssetBrowser;

// id: unique per instance that can be on screen at once
void AssetBrowserInit(AssetBrowser* browser, u32 id, const char* title, const char* folder);
// out: true on the frame a file was picked (pick modes), browser->selected holds it. the window closes itself then
bool AssetBrowserDraw(AssetBrowser* browser, bool* open, float2 position, float2 size);

#endif // ASSET_BROWSER_H
