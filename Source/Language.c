// translations, see Include/Language.h
#include "Include/Language.h"
#include "Include/CTex.h"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_stdinc.h>

#define LANGUAGE_FOLDER    "Languages"
#define LANGUAGE_VERSION   1u
#define MAX_TEXTS          4096u
#define TABLE_SIZE         8192u   // power of two, twice the texts
#define POOL_SIZE          (384u * 1024u)
#define MAX_TEXT_LENGTH    1024

typedef struct LanguageText_
{
    u32 hash;
    u32 key, value; // offsets in the pool, value 0: free slot
} LanguageText;

typedef struct LanguageTable_
{
    LanguageText texts[TABLE_SIZE];
    char pool[POOL_SIZE];
    u32  used, count;
} LanguageTable;

typedef struct LanguageInfo_
{
    char file[LANGUAGE_NAME_SIZE];
    char name[LANGUAGE_NAME_SIZE];
} LanguageInfo;

// two tables: strings handed out this frame stay readable while the next language is read
static LanguageTable gTables[2];
static LanguageInfo  gLanguages[LANGUAGE_MAX];
static u32  gNumLanguages, gCurrent, gTable;
static bool gListed;

// NULL when the file is missing or no language file, free with SDL_free
static char* OpenLanguage(const char* file, CTexReader* reader)
{
    char path[256];
    SDL_snprintf(path, sizeof(path), LANGUAGE_FOLDER "/%s.txt", file);
    char* data = (char*)SDL_LoadFile(path, NULL); // null terminated
    if (!data) return NULL;
    const char* text = data;
    if ((u8)text[0] == 0xEF && (u8)text[1] == 0xBB && (u8)text[2] == 0xBF) text += 3; // Notepad writes a byte order mark
    CTexReaderFromText(reader, text);
    if (!CTexNextLine(reader) || !CTexKeyIs(reader, "language") || CTexReadU32(reader) > LANGUAGE_VERSION)
    {
        AX_WARN("%s: not a language file, the first line has to be: language 1", path);
        SDL_free(data);
        return NULL;
    }
    return data;
}

static void AddLanguage(const char* file)
{
    if (gNumLanguages >= LANGUAGE_MAX) { AX_WARN("too many languages, %s is left out", file); return; }
    CTexReader reader;
    char* data = OpenLanguage(file, &reader);
    if (!data) return;
    LanguageInfo* info = &gLanguages[gNumLanguages];
    SDL_strlcpy(info->file, file, sizeof(info->file));
    SDL_strlcpy(info->name, file, sizeof(info->name));
    // the name is in the head of the file, before the first text
    while (CTexNextLine(&reader) && !CTexKeyIs(&reader, "text"))
    {
        char name[LANGUAGE_NAME_SIZE];
        if (CTexKeyIs(&reader, "name") && CTexReadStr(&reader, name, sizeof(name)) > 0) SDL_strlcpy(info->name, name, sizeof(info->name));
        reader.failed = false;
    }
    SDL_free(data);
    gNumLanguages++;
}

static int SDLCALL CompareFiles(const void* a, const void* b)
{
    return SDL_strcasecmp(*(const char* const*)a, *(const char* const*)b);
}

static void ListLanguages(void)
{
    if (gListed) return;
    gListed = true;
    AddLanguage("English");
    if (!gNumLanguages) // the text of the code is English, no file needed
    {
        SDL_strlcpy(gLanguages[0].file, "English", LANGUAGE_NAME_SIZE);
        SDL_strlcpy(gLanguages[0].name, "English", LANGUAGE_NAME_SIZE);
        gNumLanguages = 1u;
    }
    int count = 0;
    char** files = SDL_GlobDirectory(LANGUAGE_FOLDER, "*.txt", 0, &count);
    if (!files) { AX_WARN("no language folder: %s", SDL_GetError()); return; }
    SDL_qsort(files, (size_t)count, sizeof(files[0]), CompareFiles);
    for (int i = 0; i < count; i++)
    {
        char stem[LANGUAGE_NAME_SIZE];
        SDL_strlcpy(stem, files[i], sizeof(stem));
        char* dot = SDL_strrchr(stem, '.');
        if (dot) *dot = '\0';
        if (SDL_strcasecmp(stem, "English") != 0) AddLanguage(stem);
    }
    SDL_free(files);
}

// the printf conversions of a string in order ("%u of %.1f" gives "u;f;"), %% is none
static void Conversions(const char* s, char* out, u32 capacity)
{
    u32 n = 0u;
    while (*s && n + 4u < capacity)
    {
        if (*s++ != '%') continue;
        if (*s == '%') { s++; continue; }
        while (*s && SDL_strchr("-+ #0123456789.", *s)) s++;
        while (*s && SDL_strchr("*hlzjt", *s) && n + 3u < capacity) out[n++] = *s++;
        if (*s) out[n++] = *s++;
        out[n++] = ';';
    }
    out[n] = '\0';
}

// a translation is used as a printf format, one that asks for other arguments would crash the game
static bool SameConversions(const char* a, const char* b)
{
    char first[64], second[64];
    Conversions(a, first, sizeof(first));
    Conversions(b, second, sizeof(second));
    return SDL_strcmp(first, second) == 0;
}

static void Insert(LanguageTable* table, const char* key, const char* value)
{
    u32 keySize = (u32)SDL_strlen(key) + 1u, valueSize = (u32)SDL_strlen(value) + 1u;
    if (table->count >= MAX_TEXTS || table->used + keySize + valueSize > POOL_SIZE) { AX_WARN("language file is too big"); return; }
    u32 hash = CTexHashKey(key);
    u32 slot = hash & (TABLE_SIZE - 1u);
    while (table->texts[slot].value)
    {
        if (table->texts[slot].hash == hash && SDL_strcmp(table->pool + table->texts[slot].key, key) == 0) return; // the first one counts
        slot = (slot + 1u) & (TABLE_SIZE - 1u);
    }
    LanguageText* text = &table->texts[slot];
    text->hash = hash;
    text->key = table->used;
    SDL_memcpy(table->pool + table->used, key, keySize);
    table->used += keySize;
    text->value = table->used;
    SDL_memcpy(table->pool + table->used, value, valueSize);
    table->used += valueSize;
    table->count++;
}

static void ReadTexts(LanguageTable* table, const char* file)
{
    SDL_memset(table->texts, 0, sizeof(table->texts));
    table->used = 1u; // offset 0 marks a free slot
    table->count = 0u;

    CTexReader reader;
    char* data = OpenLanguage(file, &reader);
    if (!data) return;
    static char key[MAX_TEXT_LENGTH], value[MAX_TEXT_LENGTH];
    while (CTexNextLine(&reader))
    {
        if (!CTexKeyIs(&reader, "text")) continue;
        CTexReadStr(&reader, key, sizeof(key));
        CTexReadStr(&reader, value, sizeof(value));
        if (reader.failed) { AX_WARN("%s.txt: a broken line near: %s", file, key); reader.failed = false; continue; }
        if (!value[0]) continue; // not translated yet
        if (!SameConversions(key, value)) { AX_WARN("%s.txt: the %% arguments differ: %s", file, key); continue; }
        Insert(table, key, value);
    }
    SDL_free(data);
}

const char* Tr(const char* english)
{
    const LanguageTable* table = &gTables[gTable];
    if (!english || !table->count) return english;
    u32 hash = CTexHashKey(english);
    for (u32 slot = hash & (TABLE_SIZE - 1u); table->texts[slot].value; slot = (slot + 1u) & (TABLE_SIZE - 1u))
        if (table->texts[slot].hash == hash && SDL_strcmp(table->pool + table->texts[slot].key, english) == 0)
            return table->pool + table->texts[slot].value;
    return english;
}

u32 Language_Count(void) { ListLanguages(); return gNumLanguages; }
const char* Language_Name(u32 index) { ListLanguages(); return gLanguages[index < gNumLanguages ? index : 0u].name; }
const char* Language_File(u32 index) { ListLanguages(); return gLanguages[index < gNumLanguages ? index : 0u].file; }
u32 Language_Current(void) { return gCurrent; }

u32 Language_Find(const char* file)
{
    ListLanguages();
    for (u32 i = 0; i < gNumLanguages; i++)
        if (SDL_strcasecmp(gLanguages[i].file, file) == 0) return i;
    return 0u;
}

void Language_Set(u32 index)
{
    ListLanguages();
    if (index >= gNumLanguages) { AX_WARN("no language %u", index); return; }
    ReadTexts(&gTables[gTable ^ 1u], gLanguages[index].file);
    gTable ^= 1u;
    gCurrent = index;
}
