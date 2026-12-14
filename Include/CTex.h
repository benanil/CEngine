// CEngine configuration of the CTex single header library (Extern/ctex/ctex.h): engine memory,
// file io (APK assets on Android), logging and ffc. include this instead of ctex.h directly,
// the options change public types so every file has to see the same ones.
#ifndef CENGINE_CTEX_INCLUDED
#define CENGINE_CTEX_INCLUDED

#include "Common.h"
#include "FileSystem.h"
#include "Memory.h"
#include "Platform.h"

// writes create the folder first, like the rest of the engine's savers
static inline AFile CTexEngineOpenWrite(const char* path)
{
    EnsurePath(path);
    return AFileOpen(path, AOpenFlag_WriteBinary); // binary keeps the file free of a BOM
}

static inline char* CTexEngineReadFile(const char* path)
{
    return FileExist(path) ? ReadAllTextAlloc(path, NULL, NULL) : NULL;
}

#define CTEX_FILE                      AFile
#define CTEX_FOPEN_WRITE(path)         CTexEngineOpenWrite(path)
#define CTEX_FILE_VALID(file)          AFileExist(file)
#define CTEX_FWRITE(file, data, size)  (AFileWrite((data), (size), (file), 1), true)
#define CTEX_FCLOSE(file)              (AFileClose(file), true)
#define CTEX_REMOVE(path)              RemoveFile(path)
#define CTEX_RENAME(from, to)          RenameFile((from), (to))
#define CTEX_READ_FILE(path)           CTexEngineReadFile(path)
#define CTEX_FREE_FILE(text)           FreeAllText(text)

#define CTEX_MALLOC(size)              AllocTLSF(size)
#define CTEX_FREE(ptr)                 DeAllocTLSF(ptr)
#define CTEX_MEMCPY(dst, src, n)       MemCopy((dst), (src), (n))
#define CTEX_MEMSET(dst, v, n)         MemSet((dst), (v), (n))
#define CTEX_STRLEN(str)               ((size_t)StringLength(str))
#define CTEX_WARN(fmt, ...)            AX_WARN(fmt, ##__VA_ARGS__)

#define CTEX_FFC_PATH                  "Extern/ffc/ffc.h"

#include "Extern/ctex/ctex.h"

#endif // CENGINE_CTEX_INCLUDED
