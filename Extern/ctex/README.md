# ctex.h

CTex is a small line based text format for save files and settings, in a single C99 / C++ header.
Files stay readable and diffable, they read and write fast, and floats survive the round trip bit for bit.

```
scene 1
sun -180 60.148575
bundle 0 0 131 0 "Assets/Bistro.glb"
type "Assets/Fern.gltf" density=5.2 rarity=0.9 enabled=1
positions 36
AACAPwAAAEAAAEBAAACAQAAAoEAAAMBAAADgQAAAAEEAABBB
```

- first line is `<magic> <version>`, then one record per line: `key value value ...`
- values: integers, floats, `"quoted strings"`, `name=value` pairs (any order, missing ones keep your default)
- `#` comments and blank lines are skipped
- binary blobs are base64 on their own line
- floats use the fewest digits (up to 9 significant) that read back to the exact same float
- errors are sticky, check `reader.failed` once after a load
- saves go to `path.tmp` and are renamed over `path`, a failed save keeps the old file

## Usage

```c
#define CTEX_IMPLEMENTATION      // in one .c file
#define CTEX_FFC_IMPLEMENTATION  // unless your program already compiles ffc.h with FFC_IMPL
#include "ctex.h"

CTexWriter w;
if (CTexWriterBegin(&w, "settings.txt", "settings", 1))
{
    CTexPushKey(&w, "gravity");     CTexPushF32s(&w, gravity, 3);
    CTexPushKey(&w, "last_scene");  CTexPushStr(&w, lastScene);
    CTexPushKey(&w, "window");      CTexPushIntNamed(&w, "w", 1280); CTexPushIntNamed(&w, "h", 720);
    CTexWriterEnd(&w);
}

CTexReader r;
if (CTexReaderOpen(&r, "settings.txt", "settings", 1))
{
    while (CTexNextLine(&r))
    {
        if      (CTexKeyIs(&r, "gravity"))    CTexReadF32s(&r, gravity, 3);
        else if (CTexKeyIs(&r, "last_scene")) CTexReadStr(&r, lastScene, sizeof(lastScene));
        else if (CTexKeyIs(&r, "window"))     { CTexReadIntNamed(&r, "w", &width); CTexReadIntNamed(&r, "h", &height); }
    }
}
CTexReaderClose(&r);
```

Key dispatch in hot loops can compare hashes instead of strings: `CTexReader.keyHash` holds the FNV-1a hash of the
current key and `CTexHashKey("gravity")` computes the same value. It is `constexpr` in C++11, so keys work as
`switch` labels (a hash collision between two labels is then a compile error), and C compilers fold it to a constant
when optimizing.

Fixed layouts read record by record: `CTexReadLine(&r, "key")` requires the next record to have that key, and
`CTexReadCount(&r, "items", MAX)` reads a `items N` record and fails when N is over your limit.

## Dependency

[ffc.h](https://github.com/kolemannix/ffc.h) (MIT / Apache-2.0 / BSL-1.0), a C port of fast_float, parses the numbers.
Put it next to `ctex.h` or set `CTEX_FFC_PATH`.

## Customizing

Memory (`CTEX_MALLOC`, `CTEX_FREE`, `CTEX_MEMCPY`, `CTEX_MEMSET`, `CTEX_STRLEN`), logging (`CTEX_WARN`), file io
(`CTEX_FILE` and friends, `CTEX_READ_FILE`) and base64 (`CTEX_BASE64_ENCODE`, `CTEX_BASE64_DECODE`) are macros you
can replace. The full list is at the top of `ctex.h`. With all of them replaced the implementation includes no
C library header besides `stddef.h`, `stdint.h` and `stdbool.h` (ffc.h has its own includes).

`deps/ffc/` holds a copy of ffc.h with its license, for the tests.

## Tests

```
cmake -S . -B build
cmake --build build
ctest --test-dir build
```

Float writing is checked bit exact over a million random floats (`ctex_test <count>` for more), plus base64, the
writer/reader round trip, error handling, a C++ build and `CTEX_STATIC`.
