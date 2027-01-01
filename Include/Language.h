#ifndef LANGUAGE_H
#define LANGUAGE_H

#include "Common.h"

// translations of the text on screen, one file per language in Languages/ (see Languages/README.md).
// the English text in the code is the key: a line a language does not have stays English.

#define LANGUAGE_MAX       64u
#define LANGUAGE_NAME_SIZE 64u

// Languages/*.txt are listed at the first call. English is always number 0
u32 Language_Count(void);
const char* Language_Name(u32 index);  // what the language calls itself, "Türkçe"
const char* Language_File(u32 index);  // file name without .txt, "Turkish": what a setting should store
u32 Language_Find(const char* file);   // 0 (English) when there is no such file
u32 Language_Current(void);
// the file whose code is the language of the system, 0 (English) when there is none. for a first start
u32 Language_FindSystem(void);
// reads the file again, so selecting the current language reloads it
void Language_Set(u32 index);

// the translation of an English string, the string itself when there is none.
// the result stays valid until the second Language_Set from now: do not keep it, ask every frame
const char* Tr(const char* english);

#endif // LANGUAGE_H
