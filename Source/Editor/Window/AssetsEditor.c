// assets browser window: folder tree, file grid, search and file operations. every window is an AssetBrowser,
// they share the scanned file list and the copy buffer
#include "../EditorInternal.h"
#include "../AssetBrowser.h"
#include "../MaterialPreview.h"
#include "Include/Platform.h"
#include "Include/DragDrop.h"
#include "Include/Random.h"
#include "Include/Algorithm.h"
#include "Include/FileSystem.h"
#include "Include/AssetManager.h"
#include <SDL3/SDL_misc.h> // SDL_OpenURL
#include <SDL3/SDL_stdinc.h>


#define ASSET_ROOT          "Assets"
#define ASSET_GAME_ROOT     "Source/Game" // the gameplay repository when one is cloned there, listed beside the assets
#define ASSET_PARENT_ROOT   (-1)          // entry parents and AssetFindEntry: directly under a root folder
#define ASSET_PARENT_GAME   (-3)
#define ASSET_BOX_WIDTH     92.0f
#define ASSET_BOX_HEIGHT    116.0f
#define ASSET_BOX_GAP       10.0f
#define ASSET_ROW_HEIGHT    22.0f
#define ASSET_ROW_INDENT    16.0f
#define ASSET_DOUBLE_CLICK_SECONDS 0.4f
#define ASSET_MAX_EXTRA     7u // assets windows besides the menu's one

typedef struct AssetEntry_
{
    u16  pathLen;
    u16  nameOffset; // file name start inside path
    s16  parent;     // entry index, ASSET_PARENT_ROOT or ASSET_PARENT_GAME under a root
    u8   isDir;
    char path[ASSET_MAX_PATH];
} AssetEntry;

// directory snapshot, rescanned periodically because nesting VisitFolder calls
// inside a visit callback would alias the arena buffer it iterates
static AssetEntry assetEntries[ASSET_MAX_ENTRIES];
static u32  assetNumEntries;
static bool assetDbDirty = true;
static f32  assetLastScan;
static char assetCopied[ASSET_MAX_SELECTED][ASSET_MAX_PATH];
static u32  assetNumCopied;
// the items of a move waiting for its confirmation
static char assetMoved[DRAG_MAX_PATHS][DRAG_PATH_SIZE];
static u32  assetNumMoved;

static u8* AssetFolderOpenSlot(AssetBrowser* browser, u32 hash)
{
    u32 i = hash % ASSET_FOLDER_STATES;
    for (u32 probe = 0u; probe < ASSET_FOLDER_STATES; probe++, i = (i + 1u) % ASSET_FOLDER_STATES)
    {
        if (browser->folderHash[i] == hash) return &browser->folderOpen[i];
        if (browser->folderHash[i] == 0u)
        {
            browser->folderHash[i] = hash;
            return &browser->folderOpen[i];
        }
    }
    static u8 overflow;
    overflow = 0u;
    return &overflow;
}

// element id of one window's element
static Clay_ElementId AssetId(const AssetBrowser* browser, Clay_String name)
{
    return Clay_GetElementIdWithIndex(name, browser->id);
}

static void AssetCollectFn(const char* path, void* data)
{
    (void)data;
    static int numTry = 0;
    if (assetNumEntries >= ASSET_MAX_ENTRIES && numTry++ < 16) {
        AX_WARN("asset folder ASSET_MAX_ENTRIES reached!");
        return;
    }
    u32 len = (u32)StringLength(path);
    if ((len == 0u || len >= ASSET_MAX_PATH) && numTry++ < 16) {
        AX_WARN("asset folder path is too long");
        return;
    }

    AssetEntry* e = &assetEntries[assetNumEntries++];
    MemCopy(e->path, path, len + 1u);
    e->pathLen = (u16)len;
    e->isDir = IsFolder(path) ? 1u : 0u;
    e->parent = ASSET_PARENT_ROOT;
    e->nameOffset = 0u;
    for (u32 i = 0u; i < len; i++)
        if (path[i] == '/' || path[i] == '\\') e->nameOffset = (u16)(i + 1u);
}

// out: true when path is root or inside it
static bool AssetUnder(const char* path, const char* root)
{
    size_t length = SDL_strlen(root);
    return SDL_strncasecmp(path, root, length) == 0 && (path[length] == '\0' || path[length] == '/' || path[length] == '\\');
}

static bool AssetIsRoot(const char* path)
{
    return SDL_strcmp(path, ASSET_ROOT) == 0 || SDL_strcmp(path, ASSET_GAME_ROOT) == 0;
}

static void AssetRefresh(void)
{
    assetNumEntries = 0u;
    VisitFolder(ASSET_ROOT, AssetCollectFn, NULL, true);
    if (IsFolder(ASSET_GAME_ROOT)) VisitFolder(ASSET_GAME_ROOT, AssetCollectFn, NULL, true); // hidden files (.git) are skipped

    for (u32 i = 0u; i < assetNumEntries; i++)
    {
        AssetEntry* e = &assetEntries[i];
        u32 dirLen = e->nameOffset > 0u ? e->nameOffset - 1u : 0u;
        if (AssetUnder(e->path, ASSET_GAME_ROOT)) e->parent = ASSET_PARENT_GAME; // until a folder entry matches
        for (u32 j = 0u; j < assetNumEntries; j++)
        {
            const AssetEntry* dir = &assetEntries[j];
            if (j == i || !dir->isDir || dir->pathLen != dirLen) continue;
            bool match = true;
            for (u32 c = 0u; c < dirLen && match; c++) match = dir->path[c] == e->path[c];
            if (match) { e->parent = (s16)j; break; }
        }
    }
    assetDbDirty = false;
    assetLastScan = TimeSinceStartup();
}

static void AssetSetCurrentFolder(AssetBrowser* browser, const char* path)
{
    u32 len = (u32)StringLength(path);
    if (len >= ASSET_MAX_PATH) {
        AX_WARN("AssetSetCurrentFolder path is too long");
        return;
    }
    char copy[ASSET_MAX_PATH]; // path may be the folder itself
    MemCopy(copy, path, len + 1u);
    MemsetZero(browser->folder, sizeof(browser->folder));
    MemCopy(browser->folder, copy, len);
    browser->selected[0] = '\0';
    browser->numSelected = 0u;
}

// out: entry index, ASSET_PARENT_ROOT or ASSET_PARENT_GAME for a root, -2 when the path no longer exists
static s32 AssetFindEntry(const char* path)
{
    if (SDL_strcmp(path, ASSET_ROOT) == 0) return ASSET_PARENT_ROOT;
    if (SDL_strcmp(path, ASSET_GAME_ROOT) == 0 && IsFolder(ASSET_GAME_ROOT)) return ASSET_PARENT_GAME;
    for (u32 i = 0u; i < assetNumEntries; i++)
        if (StringEqual(assetEntries[i].path, path, StringLength(path) + 1)) return (s32)i;
    return -2;
}

static void AssetOpenWithOS(const char* path)
{
    char absolute[768] = {0};
    char url[1024] = "file:///";
    AbsolutePath(path, absolute, sizeof(absolute));
    u32 len = (u32)(sizeof("file:///") - 1u);
    for (const char* c = absolute; *c && len + 1u < sizeof(url); c++)
        url[len++] = (*c == '\\') ? '/' : *c;
    url[len] = '\0';
    AX_LOG("open folder: %s", absolute);
    SDL_OpenURL(url);
}

// out: false when folder/name of path is taken or can't be made
static bool AssetDestination(const char* folder, const char* path, char* out, u32 capacity)
{
    out[0] = '\0';
    if (!CombinePaths(out, capacity, folder, GetFileName(path))) return false;
    if (FileExist(out))
    {
        if (SDL_strcasecmp(out, path) != 0) AX_WARN("already there, not overwritten: %s", out);
        return false;
    }
    return true;
}

static void AssetCopyInto(const char* folder, const char* path)
{
    if (!FileExist(path)) return;
    if (IsFolder(path)) { AX_WARN("folder copy is not supported: %s", path); return; }
    char destination[ASSET_MAX_PATH * 2] = {0};
    if (!AssetDestination(folder, path, destination, sizeof(destination))) return;
    ACopyFile(path, destination, NULL);
    assetDbDirty = true;
}

static void AssetPaste(AssetBrowser* browser)
{
    for (u32 i = 0u; i < assetNumCopied; i++) AssetCopyInto(browser->folder, assetCopied[i]);
}

static bool AssetInProject(const char* path)
{
    return AssetUnder(path, ASSET_ROOT) || AssetUnder(path, ASSET_GAME_ROOT);
}

// files dropped on a folder: ones from outside the assets are copied in, ones inside move after a confirmation
static void AssetDropOnFolder(AssetBrowser* browser, const char* folder)
{
    assetNumMoved = 0u;
    for (u32 i = 0u; i < DragDrop_Count(); i++)
    {
        const char* path = DragDrop_Path(i);
        if (!AssetInProject(path)) { AssetCopyInto(folder, path); continue; }

        size_t length = SDL_strlen(path);
        bool intoItself = SDL_strncasecmp(folder, path, length) == 0 && (folder[length] == '\0' || folder[length] == '/' || folder[length] == '\\');
        const char* name = GetFileName(path);
        size_t parent = (size_t)(name - path);
        bool alreadyThere = parent && SDL_strlen(folder) == parent - 1u && SDL_strncasecmp(folder, path, parent - 1u) == 0;
        if (!intoItself && !alreadyThere) SDL_strlcpy(assetMoved[assetNumMoved++], path, DRAG_PATH_SIZE);
    }
    if (!assetNumMoved) return;
    SDL_strlcpy(browser->moveTarget, folder, sizeof(browser->moveTarget));
    browser->movePopup = true;
}

//------------------------------------------------------------------------
// Icons

enum AssetIcon_
{
    AssetIcon_Folder = 0,
    AssetIcon_File,
    AssetIcon_CPP,
    AssetIcon_HPP,
    AssetIcon_HLSL,
    AssetIcon_GLSL,
    AssetIcon_Material,
    AssetIcon_Image,
    AssetIcon_Audio,
    AssetIcon_Mesh,
    AssetIcon_Search,
    AssetIcon_Count
};

static bool assetIconsLoaded;
static Texture assetIconTextures[AssetIcon_Count];
static UIImageData assetIconImages[AssetIcon_Count];

static void AssetLoadIcons(void)
{
    if (assetIconsLoaded) return;
    static const char* iconPaths[AssetIcon_Count] = {
        "Assets/Textures/Icons/folder.png",
        "Assets/Textures/Icons/file.png",
        "Assets/Textures/Icons/cpp_icon.png",
        "Assets/Textures/Icons/hpp_icon.png",
        "Assets/Textures/Icons/hlsl_file_icon.png",
        "Assets/Textures/Icons/glsl.png",
        "Assets/Textures/Icons/Material_Icon.png",
        "Assets/Textures/Icons/image_file.png",
        "Assets/Textures/Icons/audio_file.png",
        "Assets/Textures/Icons/mesh.png",
        "Assets/Textures/Icons/magnifying-glass.png"
    };
    for (u32 i = 0u; i < AssetIcon_Count; i++)
    {
        assetIconTextures[i] = rImportTexture(iconPaths[i], TexFlags_MipMap, GetFileName(iconPaths[i]));
        assetIconImages[i] = UIImageFromTexture(&assetIconTextures[i]);
    }
    assetIconsLoaded = true;
}

static UIImageData* AssetIconForEntry(const AssetEntry* e)
{
    if (e->isDir) return &assetIconImages[AssetIcon_Folder];
    const char* path = e->path;
    int pathLen = StringLength(path);
    if (FileHasExtension(path, pathLen, ".gltf") || FileHasExtension(path, pathLen, ".glb") || FileHasExtension(path, pathLen, ".fbx") || FileHasExtension(path, pathLen, ".obj") || FileHasExtension(path, pathLen, ".abm"))
        return &assetIconImages[AssetIcon_Mesh];
    if (FileHasExtension(path, pathLen, ".png") || FileHasExtension(path, pathLen, ".jpg") || FileHasExtension(path, pathLen, ".jpeg") || FileHasExtension(path, pathLen, ".dds") || FileHasExtension(path, pathLen, ".basis") || FileHasExtension(path, pathLen, ".ctex"))
        return &assetIconImages[AssetIcon_Image];
    if (FileHasExtension(path, pathLen, ".wav") || FileHasExtension(path, pathLen, ".ogg") || FileHasExtension(path, pathLen, ".mp3"))
        return &assetIconImages[AssetIcon_Audio];
    if (FileHasExtension(path, pathLen, ".hlsl"))
        return &assetIconImages[AssetIcon_HLSL];
    if (FileHasExtension(path, pathLen, ".glsl") || FileHasExtension(path, pathLen, ".vert") || FileHasExtension(path, pathLen, ".frag"))
        return &assetIconImages[AssetIcon_GLSL];
    if (FileHasExtension(path, pathLen, ".mat"))
        return &assetIconImages[AssetIcon_Material];
    if (FileHasExtension(path, pathLen, ".c") || FileHasExtension(path, pathLen, ".cpp") || FileHasExtension(path, pathLen, ".cs"))
        return &assetIconImages[AssetIcon_CPP];
    if (FileHasExtension(path, pathLen, ".h") || FileHasExtension(path, pathLen, ".hpp"))
        return &assetIconImages[AssetIcon_HPP];
    return &assetIconImages[AssetIcon_File];
}

//------------------------------------------------------------------------
// Folder tree

static bool AssetDirHasSubdir(s32 entryIdx)
{
    for (u32 i = 0u; i < assetNumEntries; i++)
        if (assetEntries[i].parent == entryIdx && assetEntries[i].isDir) return true;
    return false;
}

static void AssetFolderTree(AssetBrowser* browser, s32 parentIdx, u32 depth)
{
    for (u32 i = 0u; i < assetNumEntries; i++)
    {
        AssetEntry* e = &assetEntries[i];
        if (e->parent != parentIdx || !e->isDir) continue;

        u32 hash = StringToHash(e->path, 5381u);
        u8* openSlot = AssetFolderOpenSlot(browser, hash);
        bool open = *openSlot != 0u;

        u32 flags = 0u;
        if (!AssetDirHasSubdir((s32)i)) flags |= UITreeNodeFlags_Leaf;
        if (StringEqual(e->path, browser->folder, StringLength(browser->folder) + 1)) flags |= UITreeNodeFlags_Selected;

        bool selectClicked = false;
        Clay_ElementId id = Clay_GetElementIdWithIndex(CLAY_STRING("AssetTreeNode"), hash ^ (browser->id * 0x9E3779B1u));
        if (UITreeNode(id, UIStr(e->path + e->nameOffset), depth, flags, open, &selectClicked))
        {
            *openSlot ^= 1u;
            open = !open;
        }
        if (selectClicked) AssetSetCurrentFolder(browser, e->path);
        if (DragDrop_Accept(id, NULL)) AssetDropOnFolder(browser, e->path);
        if (open) AssetFolderTree(browser, (s32)i, depth + 1u);
    }
}

//------------------------------------------------------------------------
// Grid

// pick modes only list the files their filter names
static bool AssetPassesFilter(const AssetBrowser* browser, const AssetEntry* e)
{
    if (e->isDir || !browser->filter[0]) return true;
    const char* at = browser->filter;
    while (*at)
    {
        char extension[16];
        u32 length = 0u;
        while (*at && *at != ';' && length + 1u < sizeof(extension)) extension[length++] = *at++;
        while (*at && *at != ';') at++;
        if (*at == ';') at++;
        extension[length] = '\0';
        if (length && e->pathLen > length && SDL_strcasecmp(e->path + e->pathLen - length, extension) == 0) return true;
    }
    return false;
}

// open folders of the list view, apart from the ones of the tree pane
static u8* AssetListOpenSlot(AssetBrowser* browser, const AssetEntry* e)
{
    return AssetFolderOpenSlot(browser, StringToHash(e->path, 5381u) ^ 0xA5A5A5A5u);
}

static void AssetAppendList(AssetBrowser* browser, s32 parent, u32 depth)
{
    for (u32 pass = 0u; pass < 2u; pass++) // folders first, then files
    {
        for (u32 i = 0u; i < assetNumEntries && browser->numGridItems < ASSET_MAX_ENTRIES; i++)
        {
            const AssetEntry* e = &assetEntries[i];
            if (e->parent != parent || (e->isDir != 0u) != (pass == 0u) || !AssetPassesFilter(browser, e)) continue;
            browser->gridDepth[browser->numGridItems] = (u8)Minu32(depth, 255u);
            browser->gridItems[browser->numGridItems++] = (u16)i;
            if (e->isDir && *AssetListOpenSlot(browser, e)) AssetAppendList(browser, (s32)i, depth + 1u);
        }
    }
}

static void AssetBuildGridList(AssetBrowser* browser)
{
    browser->numGridItems = 0u;
    bool searching = browser->search[0] != '\0';

    s32 current = AssetFindEntry(browser->folder);
    if (current == -2)
    {
        AssetSetCurrentFolder(browser, ASSET_ROOT);
        current = ASSET_PARENT_ROOT;
    }
    if (browser->listView && !searching)
    {
        AssetAppendList(browser, current, 0u);
        return;
    }

    for (u32 pass = 0u; pass < 2u; pass++) // folders first, then files
    {
        for (u32 i = 0u; i < assetNumEntries && browser->numGridItems < ASSET_MAX_ENTRIES; i++)
        {
            const AssetEntry* e = &assetEntries[i];
            if ((e->isDir != 0u) != (pass == 0u) || !AssetPassesFilter(browser, e)) continue;
            if (searching)
            {
                if (!StringContains(e->path + e->nameOffset, browser->search)) continue;
            }
            else if (e->parent != current) continue;
            browser->gridDepth[browser->numGridItems] = 0u;
            browser->gridItems[browser->numGridItems++] = (u16)i;
        }
    }
}

static Clay_String AssetItemLabel(const char* name)
{
    u32 len = (u32)StringLength(name);
    if (len <= 13u) return UIStr(name);

    char* text = UIFrameStringAlloc(32u);
    if (!text) return UIStr(name);
    u32 out = 0u;
    for (u32 i = 0u; i < len && out < 28u; i++)
    {
        text[out++] = name[i];
        if (i == 12u) text[out++] = '\n'; // long names rarely have spaces, force the wrap point
    }
    if (len > 26u) { text[out - 2u] = '.'; text[out - 1u] = '.'; }
    text[out] = '\0';
    return (Clay_String) { .isStaticallyAllocated = false, .length = (s32)out, .chars = text };
}

static bool AssetIsSelected(const AssetBrowser* browser, u64 hash)
{
    for (u32 i = 0u; i < browser->numSelected; i++)
        if (browser->selection[i] == hash) return true;
    return false;
}

static void AssetSetPrimary(AssetBrowser* browser, const AssetEntry* e)
{
    MemsetZero(browser->selected, sizeof(browser->selected));
    MemCopy(browser->selected, e->path, e->pathLen);
    if (browser->pickMode == AssetPick_Save && !e->isDir)
        SDL_strlcpy(browser->nameInput, e->path + e->nameOffset, sizeof(browser->nameInput));
}

static void AssetAddSelected(AssetBrowser* browser, u64 hash)
{
    if (browser->numSelected < ASSET_MAX_SELECTED && !AssetIsSelected(browser, hash))
        browser->selection[browser->numSelected++] = hash;
}

static void AssetSelect(AssetBrowser* browser, const AssetEntry* e)
{
    browser->numSelected = 0u;
    AssetAddSelected(browser, StringToHash64(e->path));
    AssetSetPrimary(browser, e);
}

static void AssetToggle(AssetBrowser* browser, const AssetEntry* e)
{
    u64 hash = StringToHash64(e->path);
    for (u32 i = 0u; i < browser->numSelected; i++)
    {
        if (browser->selection[i] != hash) continue;
        browser->selection[i] = browser->selection[--browser->numSelected];
        browser->selected[0] = '\0';
        return;
    }
    AssetAddSelected(browser, hash);
    AssetSetPrimary(browser, e);
}

// grid items [first, last] in either order
static void AssetSelectRange(AssetBrowser* browser, u32 first, u32 last)
{
    if (first > last) { u32 swap = first; first = last; last = swap; }
    browser->numSelected = 0u;
    for (u32 i = first; i <= last && i < browser->numGridItems; i++)
        AssetAddSelected(browser, StringToHash64(assetEntries[browser->gridItems[i]].path));
}

// the selected entries that still exist, the pointers live until the next rescan
static u32 AssetSelectedPaths(const AssetBrowser* browser, const char** out)
{
    u32 count = 0u;
    for (u32 i = 0u; i < assetNumEntries && count < browser->numSelected; i++)
        if (AssetIsSelected(browser, StringToHash64(assetEntries[i].path))) out[count++] = assetEntries[i].path;
    return count;
}

static void AssetActivate(AssetBrowser* browser, const AssetEntry* e)
{
    if (e->isDir) AssetSetCurrentFolder(browser, e->path);
    else if (browser->pickMode != AssetPick_None) browser->picked = true;
    else if (FileHasExtension(e->path, e->pathLen, ".scene")) EditorOpenScene(e->path);
    else if (FileHasExtension(e->path, e->pathLen, ".mat")) MaterialWindowOpen(e->path);
    else AssetOpenWithOS(e->path);
}

// inside the element of an item: clicks, selection, drag and drop
static void AssetItemInput(AssetBrowser* browser, AssetEntry* e, Clay_ElementId id, u32 itemIdx)
{
    u64 pathHash = StringToHash64(e->path);
    if (UIClicked())
    {
        u32 clickHash = StringToHash(e->path, 5381u);
        f32 now = TimeSinceStartup();
        bool ctrl = GetKeyDown(SDLK_LCTRL) || GetKeyDown(SDLK_RCTRL);
        bool shift = GetKeyDown(SDLK_LSHIFT) || GetKeyDown(SDLK_RSHIFT);
        bool doubleClicked = !ctrl && !shift && clickHash == browser->lastClickHash && now - browser->lastClickTime < ASSET_DOUBLE_CLICK_SECONDS;
        browser->lastClickHash = clickHash;
        browser->lastClickTime = doubleClicked ? -10.0f : now; // eat it so a third click does not refire

        if (browser->pickMode != AssetPick_None) AssetSelect(browser, e); // a picker takes one file
        else if (shift) { AssetSelectRange(browser, browser->anchorItem, itemIdx); AssetSetPrimary(browser, e); }
        else if (ctrl) AssetToggle(browser, e);
        else if (!AssetIsSelected(browser, pathHash)) AssetSelect(browser, e);
        else { AssetSetPrimary(browser, e); browser->pendingSingle = pathHash; } // may start a drag of all of them
        if (!shift) browser->anchorItem = itemIdx;

        if (doubleClicked) AssetActivate(browser, e);
        else if (AssetIsSelected(browser, pathHash))
        {
            const char* paths[ASSET_MAX_SELECTED];
            DragDrop_Press(paths, AssetSelectedPaths(browser, paths));
        }
    }
    // right click targets the item for the context menu ops, keeping a selection it is part of
    if (Clay_Hovered() && GetMousePressed(MouseButton_Right))
    {
        if (AssetIsSelected(browser, pathHash)) AssetSetPrimary(browser, e);
        else AssetSelect(browser, e);
    }
    if (e->isDir && DragDrop_Accept(id, NULL)) AssetDropOnFolder(browser, e->path);
}

// thumbnails are only made for what is on screen, a folder can hold thousands of images
static bool AssetItemVisible(const AssetBrowser* browser, Clay_ElementId id)
{
    Clay_ElementData item = Clay_GetElementData(id);
    Clay_ElementData grid = Clay_GetElementData(AssetId(browser, CLAY_STRING("AssetsGrid")));
    if (!item.found || !grid.found) return false;
    return item.boundingBox.y + item.boundingBox.height >= grid.boundingBox.y &&
           item.boundingBox.y <= grid.boundingBox.y + grid.boundingBox.height;
}

// NULL: the entry has no picture of its own, or it is not made yet
static UIImageData* AssetThumbnail(const AssetBrowser* browser, const AssetEntry* e, Clay_ElementId id)
{
    if (e->isDir || !AssetItemVisible(browser, id)) return NULL;
    if (FileHasExtension(e->path, e->pathLen, ".mat")) return MaterialPreview_File(e->path);
    if (FileHasExtension(e->path, e->pathLen, ".png") || FileHasExtension(e->path, e->pathLen, ".jpg") ||
        FileHasExtension(e->path, e->pathLen, ".jpeg") || FileHasExtension(e->path, e->pathLen, ".tga") ||
        FileHasExtension(e->path, e->pathLen, ".bmp") || FileHasExtension(e->path, e->pathLen, ".dds") ||
        FileHasExtension(e->path, e->pathLen, ".basis"))
        return MaterialPreview_Image(e->path);
    return NULL;
}

static void AssetDrawGridItem(AssetBrowser* browser, u32 entryIdx, u32 itemIdx)
{
    AssetEntry* e = &assetEntries[entryIdx];
    const char* name = e->path + e->nameOffset;
    Clay_ElementId id = Clay_GetElementIdWithIndex(CLAY_STRING("AssetItem"), browser->id * ASSET_MAX_ENTRIES + itemIdx);
    bool isSelected = AssetIsSelected(browser, StringToHash64(e->path));
    bool dropHere = e->isDir && DragDrop_Hovering(id, NULL);

    CLAY(id, {
        .layout = {
            .sizing = { CLAY_SIZING_FIXED(ASSET_BOX_WIDTH), CLAY_SIZING_FIXED(ASSET_BOX_HEIGHT) },
            .padding = { 6, 6, 6, 4 },
            .childGap = 4,
            .layoutDirection = CLAY_TOP_TO_BOTTOM,
            .childAlignment = { .x = CLAY_ALIGN_X_CENTER }
        },
        .backgroundColor = Clay_Hovered() ? UIGetClayColor(UIColor_Hovered) : (Clay_Color){ 30, 30, 30, 160 },
        .cornerRadius = CLAY_CORNER_RADIUS(UIGetFloat(UIFloat_CornerRadius)),
        .border = { .color = isSelected || dropHere ? UIGetClayColor(UIColor_SelectedBorder) : UIGetClayColor(UIColor_Border),
                    .width = CLAY_BORDER_OUTSIDE(isSelected || dropHere ? 2 : 1) }
    }) {
        AssetItemInput(browser, e, id, itemIdx);

        UIImageData* image = AssetThumbnail(browser, e, id);
        CLAY(CLAY_ID_LOCAL("Icon"), {
            .layout = { .sizing = { CLAY_SIZING_FIXED(image ? 72.0f : 56.0f), CLAY_SIZING_FIXED(image ? 72.0f : 56.0f) } },
            .image = { .imageData = image ? image : AssetIconForEntry(e) }
        }) {}

        CLAY_TEXT(AssetItemLabel(name), CLAY_TEXT_CONFIG({
            .fontSize = 12,
            .textColor = UIGetClayColor(UIColor_Text),
            .textAlignment = CLAY_TEXT_ALIGN_CENTER
        }));
    }
}

static void AssetDrawListItem(AssetBrowser* browser, u32 entryIdx, u32 itemIdx)
{
    AssetEntry* e = &assetEntries[entryIdx];
    Clay_ElementId id = Clay_GetElementIdWithIndex(CLAY_STRING("AssetRow"), browser->id * ASSET_MAX_ENTRIES + itemIdx);
    Clay_ElementId arrowId = Clay_GetElementIdWithIndex(CLAY_STRING("AssetRowArrow"), browser->id * ASSET_MAX_ENTRIES + itemIdx);
    bool isSelected = AssetIsSelected(browser, StringToHash64(e->path));
    bool dropHere = e->isDir && DragDrop_Hovering(id, NULL);

    CLAY(id, {
        .layout = {
            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ASSET_ROW_HEIGHT) },
            .padding = { (u16)(4.0f + ASSET_ROW_INDENT * (f32)browser->gridDepth[itemIdx]), 4, 0, 0 },
            .childGap = 6,
            .layoutDirection = CLAY_LEFT_TO_RIGHT,
            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }
        },
        .backgroundColor = isSelected || dropHere || Clay_Hovered() ? UIGetClayColor(UIColor_Hovered) : (Clay_Color){ 0, 0, 0, 0 },
        .border = { .color = UIGetClayColor(UIColor_SelectedBorder), .width = CLAY_BORDER_OUTSIDE(isSelected || dropHere ? 1 : 0) }
    }) {
        bool arrow = e->isDir && !browser->search[0];
        bool onArrow = arrow && Clay_PointerOver(arrowId);
        CLAY(arrowId, { .layout = { .sizing = { CLAY_SIZING_FIXED(12.0f), CLAY_SIZING_GROW(0) },
                                    .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER } } }) {
            if (arrow)
            {
                CLAY_TEXT(*AssetListOpenSlot(browser, e) ? CLAY_STRING("v") : CLAY_STRING(">"),
                          CLAY_TEXT_CONFIG({ .fontSize = 12, .textColor = UIGetClayColor(UIColor_SubText) }));
            }
        }
        // the arrow opens the folder, the rest of the row is the item
        if (onArrow) { if (UIClicked()) *AssetListOpenSlot(browser, e) ^= 1u; }
        else AssetItemInput(browser, e, id, itemIdx);

        UIImageData* image = AssetThumbnail(browser, e, id);
        CLAY(CLAY_ID_LOCAL("Icon"), {
            .layout = { .sizing = { CLAY_SIZING_FIXED(16.0f), CLAY_SIZING_FIXED(16.0f) } },
            .image = { .imageData = image ? image : AssetIconForEntry(e) }
        }) {}

        CLAY_TEXT(UIStr(e->path + e->nameOffset), CLAY_TEXT_CONFIG({
            .fontSize = 13,
            .textColor = UIGetClayColor(UIColor_Text),
            .wrapMode = CLAY_TEXT_WRAP_NONE
        }));
    }
}

static void AssetDrawGrid(AssetBrowser* browser)
{
    Clay_ElementData gridData = Clay_GetElementData(AssetId(browser, CLAY_STRING("AssetsGrid")));
    f32 gridWidth = gridData.found ? gridData.boundingBox.width : 600.0f;
    u32 columns = Maxu32((u32)((gridWidth - 24.0f) / (ASSET_BOX_WIDTH + ASSET_BOX_GAP)), 1u);

    if (browser->numGridItems == 0u)
    {
        CLAY_TEXT(browser->search[0] ? CLAY_STRING("No matches.") : CLAY_STRING("Empty folder."), CLAY_TEXT_CONFIG({
            .fontSize = 14,
            .textColor = UIGetClayColor(UIColor_SubText)
        }));
        return;
    }

    if (browser->listView)
    {
        for (u32 i = 0u; i < browser->numGridItems; i++) AssetDrawListItem(browser, browser->gridItems[i], i);
        return;
    }

    for (u32 start = 0u; start < browser->numGridItems; start += columns)
    {
        Clay_ElementId rowId = Clay_GetElementIdWithIndex(CLAY_STRING("AssetGridRow"), browser->id * ASSET_MAX_ENTRIES + start);
        CLAY(rowId, {
            .layout = {
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ASSET_BOX_HEIGHT) },
                .childGap = (u16)ASSET_BOX_GAP,
                .layoutDirection = CLAY_LEFT_TO_RIGHT
            }
        }) {
            u32 end = Minu32(start + columns, browser->numGridItems);
            for (u32 i = start; i < end; i++) AssetDrawGridItem(browser, browser->gridItems[i], i);
        }
    }
}

//------------------------------------------------------------------------
// Nav bar and right click events

static void AssetSpawnWindow(const char* folder);

static void AssetNavBar(AssetBrowser* browser, bool hovered)
{
    CLAY(AssetId(browser, CLAY_STRING("AssetsNavRow")), {
        .layout = {
            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(28.0f) },
            .childGap = 8,
            .layoutDirection = CLAY_LEFT_TO_RIGHT,
            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }
        }
    }) {
        UIPushFloatAdd(UIFloat_TextScale, -0.2f);
        Clay_ElementId backId = AssetId(browser, CLAY_STRING("AssetsBack"));
        bool back = UIButtonID("<", (s32)backId.id, (Clay_Dimensions){ 30.0f, 24.0f }, false);
        Clay_ElementId addId = AssetId(browser, CLAY_STRING("AssetsNewWindow"));
        if (browser->pickMode == AssetPick_None && UIButtonID("+", (s32)addId.id, (Clay_Dimensions){ 30.0f, 24.0f }, false))
            AssetSpawnWindow(browser->folder);
        Clay_ElementId viewId = AssetId(browser, CLAY_STRING("AssetsViewMode"));
        if (UIButtonID(browser->listView ? "Grid" : "List", (s32)viewId.id, (Clay_Dimensions){ 46.0f, 24.0f }, false))
        {
            browser->listView = !browser->listView;
            browser->numSelected = 0u; // the other view shows other items
            browser->selected[0] = '\0';
        }
        UIPopFloat(UIFloat_TextScale);
        if ((back || (hovered && GetMouseReleased(MouseButton_Backward))) && !AssetIsRoot(browser->folder))
        {
            PathGoBackwards(browser->folder, StringLength(browser->folder), true);
            browser->selected[0] = '\0';
        }

        CLAY_TEXT(UIStr(browser->folder), CLAY_TEXT_CONFIG({
            .fontSize = 14,
            .textColor = UIGetClayColor(UIColor_Text),
            .wrapMode = CLAY_TEXT_WRAP_NONE
        }));

        CLAY(CLAY_ID_LOCAL("Spacer"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1.0f) } } }) {}

        CLAY(CLAY_ID_LOCAL("SearchIcon"), {
            .layout = { .sizing = { CLAY_SIZING_FIXED(18.0f), CLAY_SIZING_FIXED(18.0f) } },
            .image = { .imageData = &assetIconImages[AssetIcon_Search] }
        }) {}
        browser->searchData.type = UICustomType_TextArea;
        browser->searchData.buffer = browser->search;
        browser->searchData.capacity = sizeof(browser->search);
        browser->searchData.flags = UITextAreaFlags_CenterY;
        CLAY(AssetId(browser, CLAY_STRING("AssetsSearchBox")), {
            .layout = { .sizing = { CLAY_SIZING_FIXED(180.0f), CLAY_SIZING_FIXED(24.0f) } },
            .custom = { .customData = &browser->searchData }
        }) {}
    }
}

static void AssetEventOpenFolder(void* data) {
    AssetOpenWithOS(((AssetBrowser*)data)->folder);
}

static void AssetEventCopy(void* data) {
    const char* paths[ASSET_MAX_SELECTED];
    assetNumCopied = AssetSelectedPaths((AssetBrowser*)data, paths);
    for (u32 i = 0u; i < assetNumCopied; i++) SDL_strlcpy(assetCopied[i], paths[i], ASSET_MAX_PATH);
}

static void AssetEventPaste(void* data) {
    AssetPaste((AssetBrowser*)data);
}

static void AssetEventDelete(void* data) {
    AssetBrowser* browser = (AssetBrowser*)data;
    if (browser->numSelected) browser->deletePopup = true;
}

static void AssetEventCreate(AssetBrowser* browser, bool file) {
    browser->createPopup = true;
    browser->createIsFile = file;
    browser->nameInput[0] = '\0';
}

static void AssetEventCreateFolder(void* data) { AssetEventCreate((AssetBrowser*)data, false); }
static void AssetEventCreateFile(void* data)   { AssetEventCreate((AssetBrowser*)data, true); }

static void AssetEventImportToScene(void* data) {
    const char* paths[ASSET_MAX_SELECTED];
    u32 count = AssetSelectedPaths((AssetBrowser*)data, paths);
    for (u32 i = 0u; i < count; i++)
        if (IsMeshPath(paths[i])) EditorImportMeshToScene(paths[i]);
}

static void AssetEventImportWithDetail(void* data) {
    AssetBrowser* browser = (AssetBrowser*)data;
    if (browser->selected[0]) EditorOpenImportDetail(browser->selected);
}

static void AssetEventOpenScene(void* data) {
    AssetBrowser* browser = (AssetBrowser*)data;
    if (browser->selected[0]) EditorOpenScene(browser->selected);
}

//------------------------------------------------------------------------
// Split divider and popups

// resize the tree pane by dragging the split divider, uses last frame's layout
static void AssetTreeDividerDrag(AssetBrowser* browser)
{
    Clay_ElementData divider = Clay_GetElementData(AssetId(browser, CLAY_STRING("AssetsSplitDivider")));
    if (!divider.found) return;

    Clay_PointerData pointer = Clay_GetPointerState();
    f32 mx = pointer.position.x;
    f32 my = pointer.position.y;
    f32 centerX = divider.boundingBox.x + divider.boundingBox.width * 0.5f;
    f32 testDistance = browser->treeDragging ? 60.0f : 6.0f;
    bool near = Absf32(mx - centerX) < testDistance &&
                my >= divider.boundingBox.y && my <= divider.boundingBox.y + divider.boundingBox.height;

    if (near || browser->treeDragging)
    {
        wSetCursor(wCursor_ResizeEW);
        browser->cursorOwned = true;
    }
    else if (browser->cursorOwned)
    {
        wSetCursor(wCursor_Default);
        browser->cursorOwned = false;
    }

    if (near && GetMousePressed(MouseButton_Left)) browser->treeDragging = true;
    if (!GetMouseDown(MouseButton_Left)) browser->treeDragging = false;
    if (browser->treeDragging)
    {
        Clay_ElementData row = Clay_GetElementData(AssetId(browser, CLAY_STRING("AssetsSplitRow")));
        if (row.found) browser->treeWidth = Clampf32(mx - row.boundingBox.x, 80.0f, 600.0f);
    }
}

static void AssetCreatePopup(AssetBrowser* browser)
{
    if (!browser->createPopup) return;
    const char* title = browser->createIsFile ? "Create File" : "Create Folder";
    if (!UIBeginPopup(title, (float2){ 380.0f, 190.0f }, &browser->createPopup)) return;

    UIPopupNameInput(browser->nameInput, sizeof(browser->nameInput));
    UIPopupResult result = UIPopupButtons("Create", NULL, "Cancel");
    if (result == UIPopupResult_Confirm && browser->nameInput[0])
    {
        char combined[ASSET_MAX_PATH * 2];
        MemsetZero(combined, sizeof(combined));
        if (CombinePaths(combined, sizeof(combined), browser->folder, browser->nameInput))
        {
            if (browser->createIsFile)
            {
                AFile file = AFileOpen(combined, AOpenFlag_WriteText);
                AFileClose(file);
            }
            else CreateFolder(combined);
            assetDbDirty = true;
        }
        browser->createPopup = false;
    }
    else if (result == UIPopupResult_Cancel) browser->createPopup = false;
    UIEndWindow();
}

static void AssetDeletePopup(AssetBrowser* browser)
{
    if (!browser->deletePopup) return;
    const char* paths[ASSET_MAX_SELECTED];
    u32 count = AssetSelectedPaths(browser, paths);
    if (count == 0u)
    {
        browser->deletePopup = false;
        return;
    }
    if (!UIBeginPopup("Delete?", (float2){ 420.0f, 180.0f }, &browser->deletePopup)) return;

    char* message = UIFrameStringAlloc(96u);
    if (message && count > 1u) SDL_snprintf(message, 96u, "Delete these %u resources?", count);
    UIPopupText(message && count > 1u ? message : "Delete this resource?", paths[0]);
    UIPopupResult result = UIPopupButtons("Yes", NULL, "No");
    if (result == UIPopupResult_Confirm)
    {
        for (u32 i = 0u; i < count; i++)
        {
            if (!FileExist(paths[i])) continue; // went with its folder
            if (IsFolder(paths[i])) RemoveFolder(paths[i], NULL);
            else RemoveFile(paths[i]);
        }
        browser->selected[0] = '\0';
        browser->numSelected = 0u;
        assetDbDirty = true;
    }
    if (result != UIPopupResult_None) browser->deletePopup = false;
    UIEndWindow();
}

static void AssetMovePopup(AssetBrowser* browser)
{
    if (!browser->movePopup) return;
    if (!UIBeginPopup("Move?", (float2){ 440.0f, 190.0f }, &browser->movePopup)) return;

    char* message = UIFrameStringAlloc(160u);
    if (message) SDL_snprintf(message, 160u, "Move %u item(s)? References to them break. Into:", assetNumMoved);
    UIPopupText(message ? message : "Move?", browser->moveTarget);
    UIPopupResult result = UIPopupButtons("Move", NULL, "Cancel");
    if (result == UIPopupResult_Confirm)
    {
        for (u32 i = 0u; i < assetNumMoved; i++)
        {
            char destination[ASSET_MAX_PATH * 2] = {0};
            if (!FileExist(assetMoved[i]) || !AssetDestination(browser->moveTarget, assetMoved[i], destination, sizeof(destination))) continue;
            if (!RenameFile(assetMoved[i], destination)) AX_WARN("move failed: %s", assetMoved[i]);
        }
        browser->numSelected = 0u;
        browser->selected[0] = '\0';
        assetDbDirty = true;
    }
    if (result != UIPopupResult_None) browser->movePopup = false;
    UIEndWindow();
}

//------------------------------------------------------------------------
// the window

// name field and buttons under the grid of a picker
static void AssetPickBar(AssetBrowser* browser, bool* open)
{
    CLAY(AssetId(browser, CLAY_STRING("AssetsPickBar")), {
        .layout = {
            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30.0f) },
            .childGap = 8,
            .layoutDirection = CLAY_LEFT_TO_RIGHT,
            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }
        }
    }) {
        bool save = browser->pickMode == AssetPick_Save;
        if (save)
        {
            browser->saveData.type = UICustomType_TextArea;
            browser->saveData.buffer = browser->nameInput;
            browser->saveData.capacity = sizeof(browser->nameInput);
            browser->saveData.flags = UITextAreaFlags_CenterY;
            CLAY_TEXT(CLAY_STRING("Name:"), CLAY_TEXT_CONFIG({ .fontSize = 14, .textColor = UIGetClayColor(UIColor_Text) }));
            CLAY(AssetId(browser, CLAY_STRING("AssetsSaveName")), {
                .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(24.0f) } },
                .custom = { .customData = &browser->saveData }
            }) {}
        }
        else CLAY(CLAY_ID_LOCAL("Spacer"), { .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1.0f) } } }) {}

        Clay_ElementId confirmId = AssetId(browser, CLAY_STRING("AssetsConfirm"));
        Clay_ElementId cancelId = AssetId(browser, CLAY_STRING("AssetsCancel"));
        if (UIButtonID(save ? "Save" : "Select", (s32)confirmId.id, (Clay_Dimensions){ 90.0f, 26.0f }, false))
        {
            if (save && browser->nameInput[0])
            {
                char combined[ASSET_MAX_PATH * 2] = {0};
                if (CombinePaths(combined, sizeof(combined), browser->folder, browser->nameInput))
                {
                    SDL_strlcpy(browser->selected, combined, sizeof(browser->selected));
                    browser->picked = true;
                }
            }
            else if (!save && browser->selected[0] && !IsFolder(browser->selected)) browser->picked = true;
        }
        if (UIButtonID("Cancel", (s32)cancelId.id, (Clay_Dimensions){ 90.0f, 26.0f }, false)) *open = false;
    }
}

void AssetBrowserInit(AssetBrowser* browser, u32 id, const char* title, const char* folder)
{
    MemsetZero(browser, sizeof(*browser));
    browser->id = id;
    browser->treeRootOpen = true;
    browser->treeWidth = 220.0f;
    browser->lastClickTime = -10.0f;
    SDL_strlcpy(browser->title, title, sizeof(browser->title));
    SDL_strlcpy(browser->folder, folder, sizeof(browser->folder));
}

bool AssetBrowserDraw(AssetBrowser* browser, bool* open, float2 position, float2 size)
{
    browser->picked = false;
    Clay_ElementId windowID = browser->id == 1u ? (Clay_ElementId){ .id = StringToHash("AssetsWindow", 5381u) } // the saved layout knows it
                                                : (Clay_ElementId){ .id = StringToHash("AssetsWindow", 5381u + browser->id) };
    u32 flags = UIWindowFlags_RightClickable;
    if (browser->id != 1u) flags |= UIWindowFlags_OpenByCaller;
    if (UIBeginWindowId(windowID, browser->title, position, size, open, flags))
    {
        AssetLoadIcons();
        if (assetDbDirty || TimeSinceStartup() - assetLastScan > 2.0f) AssetRefresh();

        UIRightClickAddEvent("Open Folder", AssetEventOpenFolder, browser);
        if (browser->numSelected && browser->selected[0])
        {
            int pathLen = StringLength(browser->selected);
            if (browser->pickMode == AssetPick_None)
            {
                if (IsMeshPath(browser->selected))
                {
                    UIRightClickAddEvent("Import to Scene", AssetEventImportToScene, browser);
                    UIRightClickAddEvent("Import with Detail", AssetEventImportWithDetail, browser);
                }
                if (FileHasExtension(browser->selected, pathLen, ".scene"))
                    UIRightClickAddEvent("Open Scene", AssetEventOpenScene, browser);
            }
            UIRightClickAddEvent("Copy", AssetEventCopy, browser);
            UIRightClickAddEvent("Delete", AssetEventDelete, browser);
        }
        if (assetNumCopied) UIRightClickAddEvent("Paste", AssetEventPaste, browser);
        UIRightClickAddEvent("Create Folder", AssetEventCreateFolder, browser);
        UIRightClickAddEvent("Create File", AssetEventCreateFile, browser);

        AssetNavBar(browser, Clay_PointerOver(windowID));

        bool picking = browser->pickMode != AssetPick_None;
        f32 splitHeight = UIWindowRemainingHeight(windowID, AssetId(browser, CLAY_STRING("AssetsSplitRow")), picking ? 42.0f : 0.0f);
        CLAY(AssetId(browser, CLAY_STRING("AssetsSplitRow")), {
            .layout = {
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(splitHeight) },
                .childGap = 6,
                .layoutDirection = CLAY_LEFT_TO_RIGHT
            }
        }) {
            CLAY(AssetId(browser, CLAY_STRING("AssetsTreePane")), {
                .layout = { .sizing = { CLAY_SIZING_FIXED(browser->treeWidth), CLAY_SIZING_GROW(0) } }
            }) {
                CLAY(AssetId(browser, CLAY_STRING("AssetsTreeScroll")), UIScrollPanelDeclaration(0.0f, 2u)) {
                    bool rootClicked = false;
                    u32 rootFlags = StringEqual(browser->folder, ASSET_ROOT, sizeof(ASSET_ROOT)) ? UITreeNodeFlags_Selected : 0u;
                    browser->treeRootOpen ^= UITreeNode(AssetId(browser, CLAY_STRING("AssetTreeRoot")), CLAY_STRING(ASSET_ROOT), 0u,
                                                        rootFlags, browser->treeRootOpen, &rootClicked);
                    if (rootClicked) AssetSetCurrentFolder(browser, ASSET_ROOT);
                    if (browser->treeRootOpen) AssetFolderTree(browser, ASSET_PARENT_ROOT, 1u);
                    if (IsFolder(ASSET_GAME_ROOT))
                    {
                        // closed at first, the slot of the folder states holds it
                        u8* gameOpen = AssetFolderOpenSlot(browser, StringToHash(ASSET_GAME_ROOT, 5381u));
                        bool gameClicked = false;
                        u32 gameFlags = SDL_strcmp(browser->folder, ASSET_GAME_ROOT) == 0 ? UITreeNodeFlags_Selected : 0u;
                        Clay_ElementId gameId = AssetId(browser, CLAY_STRING("AssetTreeGameRoot"));
                        if (UITreeNode(gameId, CLAY_STRING(ASSET_GAME_ROOT), 0u, gameFlags, *gameOpen != 0u, &gameClicked))
                            *gameOpen ^= 1u;
                        if (gameClicked) AssetSetCurrentFolder(browser, ASSET_GAME_ROOT);
                        if (DragDrop_Accept(gameId, NULL)) AssetDropOnFolder(browser, ASSET_GAME_ROOT);
                        if (*gameOpen) AssetFolderTree(browser, ASSET_PARENT_GAME, 1u);
                    }
                }
            }
            CLAY(AssetId(browser, CLAY_STRING("AssetsSplitDivider")), {
                .layout = { .sizing = { CLAY_SIZING_FIXED(4.0f), CLAY_SIZING_GROW(0) } },
                .backgroundColor = { 55, 55, 55, 160 },
                .cornerRadius = CLAY_CORNER_RADIUS(2.0f)
            }) {}
            CLAY(AssetId(browser, CLAY_STRING("AssetsGrid")), UIScrollPanelDeclaration(0.0f, browser->listView ? 1u : 8u)) {
                AssetBuildGridList(browser);
                AssetDrawGrid(browser);
            }
            // after the items, a folder item takes a drop first. the background takes files from elsewhere
            if (DragDrop_Accept(AssetId(browser, CLAY_STRING("AssetsGrid")), NULL))
            {
                for (u32 i = 0u; i < DragDrop_Count(); i++)
                    if (!AssetInProject(DragDrop_Path(i))) AssetCopyInto(browser->folder, DragDrop_Path(i));
            }
        }
        // the press did not turn into a drag: only the pressed item stays selected
        if (browser->pendingSingle && !GetMouseDown(MouseButton_Left))
        {
            if (!DragDrop_Active())
            {
                browser->numSelected = 0u;
                AssetAddSelected(browser, browser->pendingSingle);
            }
            browser->pendingSingle = 0u;
        }
        if (Clay_PointerOver(windowID) && UICurrentWindowPointerVisible())
        {
            bool ctrl = GetKeyDown(SDLK_LCTRL) || GetKeyDown(SDLK_RCTRL);
            if (ctrl && GetKeyPressed(SDLK_A) && browser->pickMode == AssetPick_None && browser->numGridItems)
                AssetSelectRange(browser, 0u, browser->numGridItems - 1u);
            if (GetKeyPressed(SDLK_DELETE) && browser->pickMode == AssetPick_None) AssetEventDelete(browser);
        }
        if (picking) AssetPickBar(browser, open);
        AssetTreeDividerDrag(browser);
        UIEndWindow();
    }

    // popup windows are separate floating windows, never nested in the assets window
    AssetCreatePopup(browser);
    AssetDeletePopup(browser);
    AssetMovePopup(browser);
    if (browser->picked) *open = false;
    return browser->picked;
}

static AssetBrowser assetWindows[1u + ASSET_MAX_EXTRA];
static bool assetWindowOpen[1u + ASSET_MAX_EXTRA];

static void AssetSpawnWindow(const char* folder)
{
    for (u32 i = 1u; i <= ASSET_MAX_EXTRA; i++)
    {
        if (assetWindowOpen[i]) continue;
        char title[48];
        SDL_snprintf(title, sizeof(title), "Assets %u", i + 1u);
        AssetBrowserInit(&assetWindows[i], i + 1u, title, folder);
        assetWindowOpen[i] = true;
        return;
    }
    AX_WARN("no free assets window");
}

void DrawAssetsWindow(bool* open)
{
    if (!assetWindows[0].id) AssetBrowserInit(&assetWindows[0], 1u, "Assets", ASSET_ROOT);
    AssetBrowserDraw(&assetWindows[0], open, (float2){ 366.0f, 640.0f }, (float2){ 1054.0f, 360.0f });
    for (u32 i = 1u; i <= ASSET_MAX_EXTRA; i++)
        if (assetWindowOpen[i])
            AssetBrowserDraw(&assetWindows[i], &assetWindowOpen[i], (float2){ 386.0f + 26.0f * (f32)i, 260.0f + 26.0f * (f32)i },
                             (float2){ 900.0f, 360.0f });
}
