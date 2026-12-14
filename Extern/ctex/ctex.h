/* ctex.h - v1.0 - CTex, a line based text format for save files. single header C99 / C++ library

   USAGE
     #define CTEX_IMPLEMENTATION   // in exactly one C or C++ file, before the include
     #include "ctex.h"

   DEPENDENCY
     ffc.h (https://github.com/kolemannix/ffc.h, MIT / Apache-2.0 / BSL-1.0) parses the numbers,
     correctly rounded. the implementation file includes it as CTEX_FFC_PATH (default "ffc.h").
     ffc's implementation must be compiled in exactly one file: define CTEX_FFC_IMPLEMENTATION next to
     CTEX_IMPLEMENTATION and ctex compiles it, or leave it out when your program already defines FFC_IMPL.

   FORMAT
     first line "<magic> <version>"
     one record per line: key value value ... '\n'
     values: integers, floats, "quoted strings" (escapes \" \\ \n, bare tokens are read as strings too),
             name=value pairs (any order, a missing name keeps the caller's default)
     '#' to the end of the line is a comment, blank lines are skipped
     blob: a "key byteCount" record followed by one line of base64
     floats are written with the fewest digits (up to 9 significant) that read back to the same float

       physics 1
       gravity 0 -9.81 0
       type "Assets/Fern.gltf" density=5.2 rarity=0.9 enabled=1

   ERRORS
     sticky: after the first failure every read returns 0 and CTexNextLine returns false, so a loader
     checks reader.failed once at the end. a failed write keeps the previous file, CTex writes path.tmp
     and renames it over path at CTexWriterEnd.

   OPTIONS
     define before every include of ctex.h (they change public types or declarations):
       CTEX_FILE                    file handle type stored in CTexWriter. defining it means you provide
                                    all of CTEX_FOPEN_WRITE, CTEX_FILE_VALID, CTEX_FWRITE, CTEX_FCLOSE,
                                    CTEX_REMOVE and CTEX_RENAME. default FILE* from <stdio.h>
       CTEX_MAX_PATH                path buffer size in CTexWriter, default 1024
       CTEX_KEY_MAX                 longest record key kept in CTexReader.key, default 64
       CTEX_STATIC                  make every function static to the implementation file
     implementation file only:
       CTEX_MALLOC(size) CTEX_FREE(ptr)                 default malloc / free
       CTEX_MEMCPY(dst, src, n) CTEX_MEMSET(dst, v, n)  default memcpy / memset
       CTEX_STRLEN(str)                                 default strlen
       CTEX_WARN(...)                printf style log, default prints to stderr. (void)0 silences it.
                                     every call passes a format literal first, so CTEX_WARN(fmt, ...)
                                     forwarding with ##__VA_ARGS__ works too (MSVC passes __VA_ARGS__ on
                                     as a single argument, that breaks loggers that paste onto fmt)
       CTEX_READ_FILE(path)          returns the whole file as null terminated text or NULL, freed
       CTEX_FREE_FILE(text)          with CTEX_FREE_FILE. default stdio + CTEX_MALLOC / CTEX_FREE
       CTEX_FOPEN_WRITE(path)        returns a CTEX_FILE (binary write)
       CTEX_FILE_VALID(file)         true when the open succeeded
       CTEX_FWRITE(file, data, size) true when all bytes are written
       CTEX_FCLOSE(file)             true on success
       CTEX_REMOVE(path)             delete a file, the result is ignored
       CTEX_RENAME(from, to)         true on success, the target is removed first
       CTEX_BASE64_ENCODE(dst, src, size)
                                     plug in a faster encoder: writes 4 * ((size + 2) / 3) chars with
                                     '=' padding, no terminator, returns the chars written
       CTEX_BASE64_DECODE(dst, dstCap, src, srcLen)
                                     returns the bytes written or (size_t)-1 on invalid input
       CTEX_WRITE_BUFFER_SIZE        writer buffer, default 256 KB, every write flushes through it
       CTEX_MAX_STRING               longest string a writer accepts, default 4096
       CTEX_FFC_PATH                 include path of ffc.h, default "ffc.h"
       CTEX_FFC_IMPLEMENTATION       compile ffc's implementation here

   LICENSE
     see the end of the file
*/

#ifndef CTEX_INCLUDED
#define CTEX_INCLUDED

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
    #include <stdbool.h>
#endif

#ifndef CTEX_MAX_PATH
    #define CTEX_MAX_PATH 1024
#endif
#ifndef CTEX_KEY_MAX
    #define CTEX_KEY_MAX 64
#endif

#ifdef CTEX_STATIC
    #if defined(__GNUC__) || defined(__clang__)
        #define CTEX_API static __attribute__((unused)) // a program may use only part of the api
    #else
        #define CTEX_API static
    #endif
#else
    #define CTEX_API extern
#endif

#ifndef CTEX_FILE
    #include <stdio.h>
    #define CTEX__NEED_FOPEN
    #define CTEX_FILE                    FILE*
    #define CTEX_FOPEN_WRITE(path)       ctex__fopen((path), "wb")
    #define CTEX_FILE_VALID(file)        ((file) != NULL)
    #define CTEX_FWRITE(file, data, n)   (fwrite((data), 1, (n), (file)) == (n))
    #define CTEX_FCLOSE(file)            (fclose(file) == 0)
    #define CTEX_REMOVE(path)            remove(path)
    #define CTEX_RENAME(from, to)        (rename((from), (to)) == 0)
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CTexWriter_
{
    CTEX_FILE file;
    char*     buf;
    char*     p;
    char*     end;
    char      path[CTEX_MAX_PATH];
    char      tmpPath[CTEX_MAX_PATH + 8];
    bool      lineStarted;
    bool      failed;
} CTexWriter;

typedef struct CTexReader_
{
    char*       text;        // owned, NULL when reading caller text
    const char* p;           // cursor inside the current line
    const char* lineEnd;     // '\n' or '\0' of the current line
    const char* next;        // start of the next line
    const char* valuesBegin; // right after the key, named lookups scan from here
    const char* path;        // for warnings
    uint32_t    version;
    uint32_t    line;
    uint32_t    keyHash;     // CTexHashKey of the whole key, also for keys longer than CTEX_KEY_MAX
    bool        failed;
    char        key[CTEX_KEY_MAX];
} CTexReader;

#if defined(__cplusplus) && (__cplusplus >= 201103L || (defined(_MSVC_LANG) && _MSVC_LANG >= 201103L))
    #define CTEX_CONSTEXPR constexpr
#else
    #define CTEX_CONSTEXPR
#endif

static inline CTEX_CONSTEXPR uint32_t ctex__hash_from(const char* s, uint32_t h)
{
    return *s ? ctex__hash_from(s + 1, (h ^ (uint8_t)*s) * 16777619u) : h;
}

// 32 bit FNV-1a of a key, matches CTexReader.keyHash. compare hashes instead of CTexKeyIs in hot loops:
//   C++11:  switch (r.keyHash) { case CTexHashKey("gravity"): ... }   (constexpr, collisions are compile errors)
//   C:      if (r.keyHash == CTexHashKey("gravity"))                 (folds to a constant when optimizing)
// different keys can share a hash, check that the keys one loop compares are unique by hash
static inline CTEX_CONSTEXPR uint32_t CTexHashKey(const char* key)
{
    return ctex__hash_from(key, 2166136261u);
}

// writes into path.tmp, CTexWriterEnd renames it over path
CTEX_API bool CTexWriterBegin (CTexWriter* w, const char* path, const char* magic, uint32_t version);
CTEX_API void CTexPushKey     (CTexWriter* w, const char* key); // starts a record
CTEX_API void CTexPushInt     (CTexWriter* w, int64_t v);
CTEX_API void CTexPushU64     (CTexWriter* w, uint64_t v);
CTEX_API void CTexPushF32     (CTexWriter* w, float v);
CTEX_API void CTexPushF32s    (CTexWriter* w, const float* v, uint32_t count);
CTEX_API void CTexPushStr     (CTexWriter* w, const char* s);   // always quoted
CTEX_API void CTexPushIntNamed(CTexWriter* w, const char* name, int64_t v);
CTEX_API void CTexPushF32Named(CTexWriter* w, const char* name, float v);
CTEX_API void CTexPushStrNamed(CTexWriter* w, const char* name, const char* s);
CTEX_API void CTexPushBlob    (CTexWriter* w, const char* key, const void* data, uint64_t size); // record + base64 line
CTEX_API void CTexNewLine     (CTexWriter* w);
CTEX_API bool CTexWriterEnd   (CTexWriter* w); // false when any step failed, the old file is kept then

// fails when the file can't be read, the magic differs or the version is newer than maxVersion
CTEX_API bool CTexReaderOpen    (CTexReader* r, const char* path, const char* magic, uint32_t maxVersion);
CTEX_API void CTexReaderFromText(CTexReader* r, const char* text); // null terminated, no header, must outlive the reader
CTEX_API void CTexReaderClose   (CTexReader* r);

CTEX_API bool     CTexNextLine (CTexReader* r);                  // next record, its key goes to r->key. false at the end
CTEX_API bool     CTexKeyIs    (const CTexReader* r, const char* key); // or compare r->keyHash, see CTexHashKey
CTEX_API bool     CTexReadLine (CTexReader* r, const char* key); // next record must have this key
CTEX_API uint32_t CTexReadCount(CTexReader* r, const char* key, uint32_t max); // "key N" record, fails when N > max
CTEX_API bool     CTexHasValue (CTexReader* r);                  // more values on the current line

CTEX_API int64_t  CTexReadInt (CTexReader* r);
CTEX_API uint32_t CTexReadU32 (CTexReader* r);
CTEX_API uint64_t CTexReadU64 (CTexReader* r);
CTEX_API float    CTexReadF32 (CTexReader* r);
CTEX_API void     CTexReadF32s(CTexReader* r, float* out, uint32_t count);
CTEX_API int32_t  CTexReadStr (CTexReader* r, char* dst, int32_t cap); // returns the length

CTEX_API bool CTexReadIntNamed(CTexReader* r, const char* name, int64_t* out); // out untouched when missing
CTEX_API bool CTexReadF32Named(CTexReader* r, const char* name, float* out);
CTEX_API bool CTexReadStrNamed(CTexReader* r, const char* name, char* dst, int32_t cap);

CTEX_API bool CTexReadBlob(CTexReader* r, const char* key, void* dst, uint64_t size); // size must match the record

// base64 used by blobs, standard alphabet with '=' padding. goes through CTEX_BASE64_ENCODE/DECODE when defined
#define CTexBase64EncodedSize(n) (4u * (((size_t)(n) + 2u) / 3u))
CTEX_API size_t CTexBase64Encode(char* dst, const void* src, size_t size); // no terminator, returns chars written
CTEX_API size_t CTexBase64Decode(void* dst, size_t dstCap, const char* src, size_t srcLen); // (size_t)-1 on error

#ifdef __cplusplus
}
#endif

#endif // CTEX_INCLUDED

/*//////////////////////////////////////////////////////////////////////////*/
/*                              Implementation                              */
/*//////////////////////////////////////////////////////////////////////////*/

#ifdef CTEX_IMPLEMENTATION
#ifndef CTEX_IMPLEMENTATION_DONE
#define CTEX_IMPLEMENTATION_DONE

#ifdef CTEX_STATIC
    #define CTEX_DEF CTEX_API
#else
    #define CTEX_DEF
#endif

#if !defined(CTEX_MALLOC) || !defined(CTEX_FREE)
    #include <stdlib.h>
    #define CTEX_MALLOC(size) malloc(size)
    #define CTEX_FREE(ptr)    free(ptr)
#endif
#if !defined(CTEX_MEMCPY) || !defined(CTEX_MEMSET) || !defined(CTEX_STRLEN)
    #include <string.h>
#endif
#ifndef CTEX_MEMCPY
    #define CTEX_MEMCPY(dst, src, n) memcpy((dst), (src), (n))
#endif
#ifndef CTEX_MEMSET
    #define CTEX_MEMSET(dst, v, n) memset((dst), (v), (n))
#endif
#ifndef CTEX_STRLEN
    #define CTEX_STRLEN(str) strlen(str)
#endif
#ifndef CTEX_WARN
    #include <stdio.h>
    #define CTEX_WARN(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#endif
#ifndef CTEX_WRITE_BUFFER_SIZE
    #define CTEX_WRITE_BUFFER_SIZE (256u * 1024u)
#endif
#ifndef CTEX_MAX_STRING
    #define CTEX_MAX_STRING 4096
#endif
#ifndef CTEX_FFC_PATH
    #define CTEX_FFC_PATH "ffc.h"
#endif

#ifdef CTEX_FFC_IMPLEMENTATION
    #ifndef FFC_IMPL
        #define FFC_IMPL
    #endif
#endif
#include CTEX_FFC_PATH

#define CTEX__BLOB_CHUNK (3u * 4096u) // raw bytes encoded per step, 4096 base64 quads

#ifndef CTEX_READ_FILE
    #include <stdio.h>
    #define CTEX__NEED_FOPEN
#endif

#ifdef CTEX__NEED_FOPEN
// fopen_s on MSVC, its fopen is deprecated there
static FILE* ctex__fopen(const char* path, const char* mode)
{
#if defined(_MSC_VER)
    FILE* file = NULL;
    return fopen_s(&file, path, mode) == 0 ? file : NULL;
#else
    return fopen(path, mode);
#endif
}
#endif

#ifndef CTEX_READ_FILE
// whole file as null terminated text, NULL when missing
static char* ctex__read_file(const char* path)
{
    FILE* file = ctex__fopen(path, "rb");
    if (!file) return NULL;
    char* text = NULL;
    if (fseek(file, 0, SEEK_END) == 0)
    {
        long size = ftell(file);
        if (size >= 0 && fseek(file, 0, SEEK_SET) == 0)
        {
            text = (char*)CTEX_MALLOC((size_t)size + 1u);
            if (text)
            {
                size_t got = fread(text, 1, (size_t)size, file);
                text[got] = '\0';
            }
        }
    }
    fclose(file);
    return text;
}
    #define CTEX_READ_FILE(path) ctex__read_file(path)
#endif
#ifndef CTEX_FREE_FILE
    #define CTEX_FREE_FILE(text) CTEX_FREE(text)
#endif

/*//////////////////////////////////////////////////////////////////////////*/
/*                                 Base64                                   */
/*//////////////////////////////////////////////////////////////////////////*/

static const char ctex__b64_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// 255 marks a byte outside the alphabet
static const uint8_t ctex__b64_values[256] = {
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,  62, 255, 255, 255,  63,
     52,  53,  54,  55,  56,  57,  58,  59,  60,  61, 255, 255, 255, 255, 255, 255,
    255,   0,   1,   2,   3,   4,   5,   6,   7,   8,   9,  10,  11,  12,  13,  14,
     15,  16,  17,  18,  19,  20,  21,  22,  23,  24,  25, 255, 255, 255, 255, 255,
    255,  26,  27,  28,  29,  30,  31,  32,  33,  34,  35,  36,  37,  38,  39,  40,
     41,  42,  43,  44,  45,  46,  47,  48,  49,  50,  51, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255
};

static size_t ctex__base64_encode(char* dst, const void* data, size_t size)
{
    const uint8_t* src = (const uint8_t*)data;
    char* out = dst;
    size_t i = 0;
    for (; i + 3u <= size; i += 3u, out += 4)
    {
        uint32_t b = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | src[i + 2];
        out[0] = ctex__b64_chars[b >> 18];
        out[1] = ctex__b64_chars[(b >> 12) & 63u];
        out[2] = ctex__b64_chars[(b >> 6) & 63u];
        out[3] = ctex__b64_chars[b & 63u];
    }
    if (i < size)
    {
        uint32_t b0 = src[i];
        uint32_t b1 = i + 1u < size ? src[i + 1] : 0u;
        out[0] = ctex__b64_chars[b0 >> 2];
        out[1] = ctex__b64_chars[((b0 << 4) | (b1 >> 4)) & 63u];
        out[2] = i + 1u < size ? ctex__b64_chars[(b1 << 2) & 63u] : '=';
        out[3] = '=';
        out += 4;
    }
    return (size_t)(out - dst);
}

static size_t ctex__base64_decode(void* dst, size_t dstCap, const char* src, size_t srcLen)
{
    const size_t invalid = (size_t)-1;
    if (srcLen % 4u) return invalid;
    if (srcLen == 0u) return 0u;
    size_t padding = (src[srcLen - 1] == '=') + (src[srcLen - 2] == '=');
    size_t size = srcLen / 4u * 3u - padding;
    if (size > dstCap) return invalid;

    uint8_t* out = (uint8_t*)dst;
    const uint8_t* in = (const uint8_t*)src;
    size_t full = srcLen / 4u - (padding ? 1u : 0u); // quads without padding
    for (size_t q = 0; q < full; q++, in += 4, out += 3)
    {
        uint32_t a = ctex__b64_values[in[0]], b = ctex__b64_values[in[1]];
        uint32_t c = ctex__b64_values[in[2]], d = ctex__b64_values[in[3]];
        if ((a | b | c | d) & 0x80u) return invalid;
        uint32_t v = (a << 18) | (b << 12) | (c << 6) | d;
        out[0] = (uint8_t)(v >> 16);
        out[1] = (uint8_t)(v >> 8);
        out[2] = (uint8_t)v;
    }
    if (padding)
    {
        uint32_t a = ctex__b64_values[in[0]], b = ctex__b64_values[in[1]];
        uint32_t c = padding == 1u ? ctex__b64_values[in[2]] : 0u;
        if ((a | b | c) & 0x80u) return invalid;
        uint32_t v = (a << 18) | (b << 12) | (c << 6);
        out[0] = (uint8_t)(v >> 16);
        if (padding == 1u) out[1] = (uint8_t)(v >> 8);
    }
    return size;
}

CTEX_DEF size_t CTexBase64Encode(char* dst, const void* src, size_t size)
{
#ifdef CTEX_BASE64_ENCODE
    return CTEX_BASE64_ENCODE(dst, src, size);
#else
    return ctex__base64_encode(dst, src, size);
#endif
}

CTEX_DEF size_t CTexBase64Decode(void* dst, size_t dstCap, const char* src, size_t srcLen)
{
#ifdef CTEX_BASE64_DECODE
    return CTEX_BASE64_DECODE(dst, dstCap, src, srcLen);
#else
    return ctex__base64_decode(dst, dstCap, src, srcLen);
#endif
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                                 Numbers                                  */
/*//////////////////////////////////////////////////////////////////////////*/

static const double ctex__pow10_table[23] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

static bool ctex__is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

// e >= 0, exact up to 1e22. used by the float writer's digit generation
static double ctex__pow10(int32_t e)
{
    double r = 1.0;
    while (e > 22) { r *= 1e22; e -= 22; }
    return r * ctex__pow10_table[e];
}

static uint32_t ctex__write_u64(char* out, uint64_t v)
{
    char tmp[24];
    uint32_t n = 0;
    do { tmp[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    for (uint32_t i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    return n;
}

static uint32_t ctex__write_s64(char* out, int64_t v)
{
    if (v >= 0) return ctex__write_u64(out, (uint64_t)v);
    out[0] = '-';
    return 1u + ctex__write_u64(out + 1, 0ull - (uint64_t)v);
}

// whole [start, end) must be the number
static bool ctex__parse_i64(const char* start, const char* end, int64_t* out)
{
    ffc_result r = ffc_from_chars_i64(start, end, 10, out);
    return r.outcome == FFC_OUTCOME_OK && r.ptr == end;
}

static bool ctex__parse_u64(const char* start, const char* end, uint64_t* out)
{
    ffc_result r = ffc_from_chars_u64(start, end, 10, out);
    return r.outcome == FFC_OUTCOME_OK && r.ptr == end;
}

static bool ctex__parse_f32(const char* start, const char* end, float* out)
{
    ffc_parse_options options;
    options.format = FFC_PRESET_GENERAL | FFC_FORMAT_FLAG_NO_INFNAN | FFC_FORMAT_FLAG_ALLOW_LEADING_PLUS;
    options.decimal_point = '.';
    ffc_result r = ffc_from_chars_float_options(start, end, out, options);
    return r.outcome != FFC_OUTCOME_INVALID_INPUT && r.ptr == end; // out of range still reads as 0 or inf
}

// d significant digits of v (> 0), decimal exponent of the first digit in exp
static void ctex__digits(double v, int32_t d, int32_t e, char* digits, int32_t* numDigits, int32_t* exp)
{
    int32_t shift = d - 1 - e;
    double scaled = shift >= 0 ? v * ctex__pow10(shift) : v / ctex__pow10(-shift);
    uint64_t m = (uint64_t)(scaled + 0.5);
    if (m >= (uint64_t)ctex__pow10_table[d]) { m = (m + 5u) / 10u; e++; }

    for (int32_t i = d - 1; i >= 0; i--) { digits[i] = (char)('0' + m % 10u); m /= 10u; }
    int32_t n = d;
    while (n > 1 && digits[n - 1] == '0') n--;
    *numDigits = n;
    *exp = e;
}

// fixed notation for exponents in [-5, 9), scientific outside
static uint32_t ctex__format_digits(char* out, bool negative, const char* digits, int32_t n, int32_t e)
{
    char* p = out;
    if (negative) *p++ = '-';
    if (e >= -5 && e < 9)
    {
        if (e >= 0)
        {
            for (int32_t i = 0; i <= e; i++) *p++ = i < n ? digits[i] : '0';
            if (n > e + 1) { *p++ = '.'; for (int32_t i = e + 1; i < n; i++) *p++ = digits[i]; }
        }
        else
        {
            *p++ = '0'; *p++ = '.';
            for (int32_t i = 0; i < -e - 1; i++) *p++ = '0';
            for (int32_t i = 0; i < n; i++) *p++ = digits[i];
        }
    }
    else
    {
        *p++ = digits[0];
        if (n > 1) { *p++ = '.'; for (int32_t i = 1; i < n; i++) *p++ = digits[i]; }
        *p++ = 'e';
        p += ctex__write_s64(p, e);
    }
    return (uint32_t)(p - out);
}

// fewest significant digits (6..9) that parse back to the same float
static uint32_t ctex__write_f32(char* out, float f)
{
    uint32_t bits;
    CTEX_MEMCPY(&bits, &f, sizeof(bits));
    if ((bits & 0x7F800000u) == 0x7F800000u)
    {
        CTEX_WARN("ctex: non finite float written as 0");
        out[0] = '0';
        return 1u;
    }
    if ((bits & 0x7FFFFFFFu) == 0u) { out[0] = '0'; return 1u; }

    bool negative = (bits >> 31) != 0u;
    double v = negative ? -(double)f : (double)f;
    int32_t e = 0;
    if (v >= 1.0) while (v >= ctex__pow10(e + 1)) e++;
    else          while (v * ctex__pow10(-e) < 1.0) e--;

    char digits[12];
    uint32_t len = 0;
    for (int32_t d = 6; d <= 9; d++)
    {
        int32_t n, exp;
        ctex__digits(v, d, e, digits, &n, &exp);
        len = ctex__format_digits(out, negative, digits, n, exp);
        float back = 0.0f;
        uint32_t backBits;
        ctex__parse_f32(out, out + len, &back);
        CTEX_MEMCPY(&backBits, &back, sizeof(backBits));
        if (backBits == bits) break;
    }
    return len;
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                                  Writer                                  */
/*//////////////////////////////////////////////////////////////////////////*/

static void ctex__flush(CTexWriter* w)
{
    size_t n = (size_t)(w->p - w->buf);
    if (n && !CTEX_FWRITE(w->file, w->buf, n))
    {
        CTEX_WARN("ctex: write failed %s", w->tmpPath);
        w->failed = true;
    }
    w->p = w->buf;
}

static void ctex__reserve(CTexWriter* w, size_t n)
{
    if ((size_t)(w->end - w->p) < n) ctex__flush(w);
}

static void ctex__separator(CTexWriter* w)
{
    if (w->lineStarted) *w->p++ = ' ';
    w->lineStarted = true;
}

static void ctex__write_quoted(CTexWriter* w, const char* s)
{
    size_t len = CTEX_STRLEN(s);
    if (len > CTEX_MAX_STRING)
    {
        CTEX_WARN("ctex: string longer than %d chars, %s", (int)CTEX_MAX_STRING, w->path);
        w->failed = true;
        return;
    }
    ctex__reserve(w, 2u * len + 4u);
    char* p = w->p;
    *p++ = '"';
    for (size_t i = 0; i < len; i++)
    {
        char c = s[i];
        if (c == '"' || c == '\\') { *p++ = '\\'; *p++ = c; }
        else if (c == '\n')        { *p++ = '\\'; *p++ = 'n'; }
        else                       *p++ = c;
    }
    *p++ = '"';
    w->p = p;
}

static void ctex__write_name(CTexWriter* w, const char* name)
{
    size_t len = CTEX_STRLEN(name);
    ctex__reserve(w, len + 2u);
    ctex__separator(w);
    CTEX_MEMCPY(w->p, name, len);
    w->p += len;
    *w->p++ = '=';
}

CTEX_DEF void CTexNewLine(CTexWriter* w)
{
    if (w->failed) return;
    ctex__reserve(w, 1u);
    *w->p++ = '\n';
    w->lineStarted = false;
}

CTEX_DEF void CTexPushKey(CTexWriter* w, const char* key)
{
    if (w->failed) return;
    if (w->lineStarted) CTexNewLine(w);
    size_t len = CTEX_STRLEN(key);
    ctex__reserve(w, len + 1u);
    CTEX_MEMCPY(w->p, key, len);
    w->p += len;
    w->lineStarted = true;
}

CTEX_DEF void CTexPushInt(CTexWriter* w, int64_t v)
{
    if (w->failed) return;
    ctex__reserve(w, 24u);
    ctex__separator(w);
    w->p += ctex__write_s64(w->p, v);
}

CTEX_DEF void CTexPushU64(CTexWriter* w, uint64_t v)
{
    if (w->failed) return;
    ctex__reserve(w, 24u);
    ctex__separator(w);
    w->p += ctex__write_u64(w->p, v);
}

CTEX_DEF void CTexPushF32(CTexWriter* w, float v)
{
    if (w->failed) return;
    ctex__reserve(w, 32u);
    ctex__separator(w);
    w->p += ctex__write_f32(w->p, v);
}

CTEX_DEF void CTexPushF32s(CTexWriter* w, const float* v, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) CTexPushF32(w, v[i]);
}

CTEX_DEF void CTexPushStr(CTexWriter* w, const char* s)
{
    if (w->failed) return;
    ctex__reserve(w, 1u);
    ctex__separator(w);
    ctex__write_quoted(w, s ? s : "");
}

CTEX_DEF void CTexPushIntNamed(CTexWriter* w, const char* name, int64_t v)
{
    if (w->failed) return;
    ctex__write_name(w, name);
    ctex__reserve(w, 24u);
    w->p += ctex__write_s64(w->p, v);
}

CTEX_DEF void CTexPushF32Named(CTexWriter* w, const char* name, float v)
{
    if (w->failed) return;
    ctex__write_name(w, name);
    ctex__reserve(w, 32u);
    w->p += ctex__write_f32(w->p, v);
}

CTEX_DEF void CTexPushStrNamed(CTexWriter* w, const char* name, const char* s)
{
    if (w->failed) return;
    ctex__write_name(w, name);
    ctex__write_quoted(w, s ? s : "");
}

CTEX_DEF void CTexPushBlob(CTexWriter* w, const char* key, const void* data, uint64_t size)
{
    if (w->failed) return;
    CTexPushKey(w, key);
    CTexPushU64(w, size);
    CTexNewLine(w);

    // encoded straight into the write buffer in chunks, no copy of the whole blob
    const uint8_t* src = (const uint8_t*)data;
    for (uint64_t offset = 0; offset < size && !w->failed; offset += CTEX__BLOB_CHUNK)
    {
        size_t n = (size_t)(size - offset < CTEX__BLOB_CHUNK ? size - offset : CTEX__BLOB_CHUNK);
        ctex__reserve(w, CTexBase64EncodedSize(n));
        w->p += CTexBase64Encode(w->p, src + offset, n);
    }
    CTexNewLine(w);
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                                  Reader                                  */
/*//////////////////////////////////////////////////////////////////////////*/

static bool ctex__fail(CTexReader* r, const char* what)
{
    (void)what; // unused when CTEX_WARN compiles to nothing
    if (!r->failed) CTEX_WARN("ctex %s line %u key '%s': %s", r->path, (unsigned)r->line, r->key, what);
    r->failed = true;
    return false;
}

static void ctex__skip_space(CTexReader* r)
{
    const char* p = r->p;
    while (p < r->lineEnd && ctex__is_space(*p)) p++;
    if (p < r->lineEnd && *p == '#') p = r->lineEnd;
    r->p = p;
}

// next space separated token of the current line, quoted strings are not tokens here
static bool ctex__token(CTexReader* r, const char** start, const char** end)
{
    if (r->failed) return false;
    ctex__skip_space(r);
    if (r->p >= r->lineEnd) return ctex__fail(r, "missing value");
    *start = r->p;
    while (r->p < r->lineEnd && !ctex__is_space(*r->p)) r->p++;
    *end = r->p;
    return true;
}

CTEX_DEF bool CTexNextLine(CTexReader* r)
{
    while (!r->failed && *r->next)
    {
        const char* start = r->next;
        const char* end = start;
        while (*end && *end != '\n') end++;
        r->next = *end ? end + 1 : end;
        r->line++;
        r->p = start;
        r->lineEnd = end;
        ctex__skip_space(r);
        if (r->p >= r->lineEnd) continue;

        int32_t n = 0;
        uint32_t hash = 2166136261u;
        while (r->p < r->lineEnd && !ctex__is_space(*r->p))
        {
            if (n < CTEX_KEY_MAX - 1) r->key[n++] = *r->p;
            hash = (hash ^ (uint8_t)*r->p) * 16777619u;
            r->p++;
        }
        r->key[n] = '\0';
        r->keyHash = hash;
        r->valuesBegin = r->p;
        return true;
    }
    r->key[0] = '\0';
    r->keyHash = 0u;
    r->p = r->lineEnd = r->valuesBegin = r->next;
    return false;
}

CTEX_DEF bool CTexKeyIs(const CTexReader* r, const char* key)
{
    int32_t i = 0;
    for (; key[i]; i++)
        if (r->key[i] != key[i]) return false;
    return r->key[i] == '\0';
}

CTEX_DEF bool CTexReadLine(CTexReader* r, const char* key)
{
    if (r->failed) return false;
    if (!CTexNextLine(r))
    {
        if (!r->failed) CTEX_WARN("ctex %s: record '%s' missing at the end of the file", r->path, key);
        r->failed = true;
        return false;
    }
    if (!CTexKeyIs(r, key))
    {
        CTEX_WARN("ctex %s line %u: expected '%s' got '%s'", r->path, (unsigned)r->line, key, r->key);
        r->failed = true;
        return false;
    }
    return true;
}

CTEX_DEF uint64_t CTexReadU64(CTexReader* r)
{
    const char* s, *e;
    uint64_t v = 0;
    if (!ctex__token(r, &s, &e)) return 0;
    if (!ctex__parse_u64(s, e, &v)) { ctex__fail(r, "not an unsigned integer"); return 0; }
    return v;
}

CTEX_DEF uint32_t CTexReadCount(CTexReader* r, const char* key, uint32_t max)
{
    if (!CTexReadLine(r, key)) return 0u;
    uint64_t count = CTexReadU64(r);
    if (count > max) { ctex__fail(r, "count over the limit"); return 0u; }
    return (uint32_t)count;
}

CTEX_DEF bool CTexHasValue(CTexReader* r)
{
    if (r->failed) return false;
    ctex__skip_space(r);
    return r->p < r->lineEnd;
}

CTEX_DEF int64_t CTexReadInt(CTexReader* r)
{
    const char* s, *e;
    int64_t v = 0;
    if (!ctex__token(r, &s, &e)) return 0;
    if (!ctex__parse_i64(s, e, &v)) { ctex__fail(r, "not an integer"); return 0; }
    return v;
}

CTEX_DEF uint32_t CTexReadU32(CTexReader* r)
{
    return (uint32_t)CTexReadInt(r);
}

CTEX_DEF float CTexReadF32(CTexReader* r)
{
    const char* s, *e;
    float v = 0.0f;
    if (!ctex__token(r, &s, &e)) return 0.0f;
    if (!ctex__parse_f32(s, e, &v)) { ctex__fail(r, "not a float"); return 0.0f; }
    return v;
}

CTEX_DEF void CTexReadF32s(CTexReader* r, float* out, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) out[i] = CTexReadF32(r);
}

CTEX_DEF int32_t CTexReadStr(CTexReader* r, char* dst, int32_t cap)
{
    dst[0] = '\0';
    if (r->failed) return 0;
    ctex__skip_space(r);
    if (r->p >= r->lineEnd) { ctex__fail(r, "missing string"); return 0; }

    int32_t n = 0;
    if (*r->p != '"') // bare token
    {
        const char* s, *e;
        ctex__token(r, &s, &e);
        if (e - s >= cap) { ctex__fail(r, "string too long"); return 0; }
        n = (int32_t)(e - s);
        CTEX_MEMCPY(dst, s, (size_t)n);
        dst[n] = '\0';
        return n;
    }

    const char* p = r->p + 1;
    for (; p < r->lineEnd && *p != '"'; p++)
    {
        char c = *p;
        if (c == '\\' && p + 1 < r->lineEnd)
        {
            c = *++p;
            if (c == 'n') c = '\n';
        }
        if (n >= cap - 1) { ctex__fail(r, "string too long"); dst[0] = '\0'; return 0; }
        dst[n++] = c;
    }
    if (p >= r->lineEnd) { ctex__fail(r, "unterminated string"); dst[0] = '\0'; return 0; }
    dst[n] = '\0';
    r->p = p + 1;
    return n;
}

// moves the cursor to the value of name=value on the current line
static bool ctex__find_named(CTexReader* r, const char* name)
{
    if (r->failed) return false;
    size_t nameLen = CTEX_STRLEN(name);
    // named values sit anywhere after the key, independent of the positional cursor
    for (const char* p = r->valuesBegin; p < r->lineEnd; )
    {
        while (p < r->lineEnd && ctex__is_space(*p)) p++;
        if (p >= r->lineEnd || *p == '#') break;
        const char* token = p;
        bool quoted = false;
        while (p < r->lineEnd && (quoted || !ctex__is_space(*p)))
        {
            if (*p == '\\' && quoted) p++;
            else if (*p == '"') quoted = !quoted;
            p++;
        }
        bool match = (size_t)(p - token) > nameLen && token[nameLen] == '=';
        for (size_t i = 0; match && i < nameLen; i++) match = token[i] == name[i];
        if (match)
        {
            r->p = token + nameLen + 1;
            return true;
        }
    }
    return false;
}

CTEX_DEF bool CTexReadIntNamed(CTexReader* r, const char* name, int64_t* out)
{
    if (!ctex__find_named(r, name)) return false;
    int64_t v = CTexReadInt(r);
    if (r->failed) return false;
    *out = v;
    return true;
}

CTEX_DEF bool CTexReadF32Named(CTexReader* r, const char* name, float* out)
{
    if (!ctex__find_named(r, name)) return false;
    float v = CTexReadF32(r);
    if (r->failed) return false;
    *out = v;
    return true;
}

CTEX_DEF bool CTexReadStrNamed(CTexReader* r, const char* name, char* dst, int32_t cap)
{
    if (!ctex__find_named(r, name)) return false;
    CTexReadStr(r, dst, cap);
    return !r->failed;
}

CTEX_DEF bool CTexReadBlob(CTexReader* r, const char* key, void* dst, uint64_t size)
{
    if (!CTexReadLine(r, key)) return false;
    uint64_t count = CTexReadU64(r);
    if (r->failed) return false;
    if (count != size) return ctex__fail(r, "blob size mismatch");

    // the base64 line follows the record
    const char* s = r->next;
    const char* e = s;
    while (*e && *e != '\n') e++;
    r->next = *e ? e + 1 : e;
    r->line++;
    while (e > s && e[-1] == '\r') e--;
    if ((uint64_t)(e - s) != CTexBase64EncodedSize(size)) return ctex__fail(r, "blob length mismatch");
    if (CTexBase64Decode(dst, (size_t)size, s, (size_t)(e - s)) != (size_t)size) return ctex__fail(r, "invalid base64");
    r->p = r->lineEnd = r->valuesBegin = e;
    return true;
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                              Init / Destroy                              */
/*//////////////////////////////////////////////////////////////////////////*/

CTEX_DEF bool CTexWriterBegin(CTexWriter* w, const char* path, const char* magic, uint32_t version)
{
    CTEX_MEMSET(w, 0, sizeof(CTexWriter));
    size_t pathLen = CTEX_STRLEN(path);
    if (pathLen + 1u > sizeof(w->path))
    {
        CTEX_WARN("ctex: path too long %s", path);
        w->failed = true;
        return false;
    }
    CTEX_MEMCPY(w->path, path, pathLen + 1u);
    CTEX_MEMCPY(w->tmpPath, path, pathLen);
    CTEX_MEMCPY(w->tmpPath + pathLen, ".tmp", 5);

    w->file = CTEX_FOPEN_WRITE(w->tmpPath);
    if (!CTEX_FILE_VALID(w->file))
    {
        CTEX_WARN("ctex: can't open %s for writing", w->tmpPath);
        w->failed = true;
        return false;
    }
    w->buf = (char*)CTEX_MALLOC(CTEX_WRITE_BUFFER_SIZE);
    if (!w->buf)
    {
        CTEX_WARN("ctex: out of memory writing %s", w->path);
        CTEX_FCLOSE(w->file);
        CTEX_REMOVE(w->tmpPath);
        w->failed = true;
        return false;
    }
    w->p   = w->buf;
    w->end = w->buf + CTEX_WRITE_BUFFER_SIZE;

    CTexPushKey(w, magic);
    CTexPushInt(w, (int64_t)version);
    CTexNewLine(w);
    return true;
}

CTEX_DEF bool CTexWriterEnd(CTexWriter* w)
{
    if (!w->buf) return false; // begin failed
    if (!w->failed && w->lineStarted) CTexNewLine(w);
    if (!w->failed) ctex__flush(w);
    if (!CTEX_FCLOSE(w->file)) w->failed = true;
    CTEX_FREE(w->buf);
    w->buf = w->p = w->end = NULL;

    if (w->failed)
    {
        CTEX_WARN("ctex: write failed, keeping the old file %s", w->path);
        CTEX_REMOVE(w->tmpPath);
        return false;
    }
    CTEX_REMOVE(w->path);
    if (!CTEX_RENAME(w->tmpPath, w->path))
    {
        CTEX_WARN("ctex: rename failed %s", w->tmpPath);
        return false;
    }
    return true;
}

static void ctex__reader_init(CTexReader* r, const char* text, const char* path)
{
    CTEX_MEMSET(r, 0, sizeof(CTexReader));
    r->path = path;
    r->next = text;
    r->p = r->lineEnd = r->valuesBegin = text;
}

CTEX_DEF bool CTexReaderOpen(CTexReader* r, const char* path, const char* magic, uint32_t maxVersion)
{
    ctex__reader_init(r, "", path);
    char* text = (char*)CTEX_READ_FILE(path);
    if (!text)
    {
        CTEX_WARN("ctex: can't read %s", path);
        r->failed = true;
        return false;
    }
    // a utf8 BOM from text editors is skipped
    bool bom = (uint8_t)text[0] == 0xEFu && (uint8_t)text[1] == 0xBBu && (uint8_t)text[2] == 0xBFu;
    ctex__reader_init(r, bom ? text + 3 : text, path);
    r->text = text;

    if (!CTexNextLine(r) || !CTexKeyIs(r, magic))
    {
        CTEX_WARN("ctex %s: expected header '%s' got '%s'", path, magic, r->key);
        r->failed = true;
        return false;
    }
    r->version = CTexReadU32(r);
    if (r->failed || r->version == 0u || r->version > maxVersion)
    {
        CTEX_WARN("ctex %s: %s version %u not supported (max %u)", path, magic, (unsigned)r->version, (unsigned)maxVersion);
        r->failed = true;
        return false;
    }
    return true;
}

CTEX_DEF void CTexReaderFromText(CTexReader* r, const char* text)
{
    ctex__reader_init(r, text ? text : "", "<text>");
}

CTEX_DEF void CTexReaderClose(CTexReader* r)
{
    if (r->text) CTEX_FREE_FILE(r->text);
    r->text = NULL;
    r->next = r->p = r->lineEnd = r->valuesBegin = "";
}

#endif // CTEX_IMPLEMENTATION_DONE
#endif // CTEX_IMPLEMENTATION

/*
------------------------------------------------------------------------------
LICENSE: choose one before publishing, the header carries no license yet.
------------------------------------------------------------------------------
*/
