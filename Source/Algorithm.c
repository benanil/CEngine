

#include "Include/Common.h"
#include "Include/Algorithm.h"
#include "Include/FileSystem.h"
#include "Math/Math.h" // Log10_32
#include "Include/Memory.h" // alloc tlsf

#include "Include/CTex.h" // base64

// number parsing: fast_float's algorithm, correctly rounded floats. its implementation compiles in Source/CTex.c
#include "Extern/ffc/ffc.h"

#define XSWAP(type, x, y) do { \
    type SWAP_tmp = (x);      \
    (x) = (y);                \
    (y) = SWAP_tmp;           \
} while (0)

void SwapMem(void* a, void* b, size_t elemSize) 
{
    unsigned char tmp[512]; // small buffer
    ASSERT(elemSize < 512);
    SmallMemCpy(tmp, a, elemSize);
    SmallMemCpy(a, b, elemSize);
    SmallMemCpy(b, tmp, elemSize);
}

// quicksort core
void QuickSort(void* arr, int left, int right, size_t elemSize,
               int (*compareFn)(const void*, const void*)) {
    unsigned char* base = (unsigned char*)arr;
    int i, j;

    while (right > left) {
        j = right;
        i = left - 1;
        void* v = base + right * elemSize;

        for (;;) {
            do { i++; } while (compareFn(base + i * elemSize, v) < 0 && i < j);
            do { j--; } while (compareFn(base + j * elemSize, v) >= 0 && i < j);

            if (i >= j) break;
            SwapMem(base + i * elemSize, base + j * elemSize, elemSize);
        }

        SwapMem(base + i * elemSize, base + right * elemSize, elemSize);

        if ((i - 1 - left) <= (right - i - 1)) {
            QuickSort(base, left, i - 1, elemSize, compareFn);
            left = i + 1;
        } else {
            QuickSort(base, i + 1, right, elemSize, compareFn);
            right = i - 1;
        }
    }
}

void Reverse(void** begin, void** end, int elemSize)
{
    while (begin < end)
    {
        SwapMem(*begin, *end, elemSize);
        begin++;
        end--;
    }
}

int* BinarySearch(int* begin, int len, int value)
{
    int low = 0;
    int high = len;
    
    while (low < high)
    {
        int mid = (low + high) >> 1;
        if (begin[mid] < value) low = mid + 1;
        else if (begin[mid] > value) high = mid - 1;
        else return begin + mid; // (begin[mid] == value)
    }
    return NULL;
}

u64 EncodeBase64(char* dst, const uint8_t* src, size_t src_length)
{
    size_t n = CTexBase64Encode(dst, src, src_length);
    dst[n] = '\0';
    return (u64)n;
}

// decodes whole quads only, dst needs src_length / 4 * 3 bytes
void DecodeBase64(char *dst, const char *src, size_t src_length)
{
    size_t quads = src_length & ~(size_t)3;
    if (CTexBase64Decode(dst, quads / 4u * 3u, src, quads) == (size_t)-1)
        AX_WARN("invalid base64, %llu chars", (unsigned long long)src_length);
}

// end of the number like run starting at p, bounds the ffc parse on null terminated text
static const char* NumberRunEnd(const char* p)
{
    while (IsNumber(*p) || *p == '-' || *p == '+' || *p == '.' || *p == 'e' || *p == 'E') p++;
    return p;
}

const char* ParseNumberI64(const char* curr, int64_t* result)
{
    while (*curr && *curr != '-' && !IsNumber(*curr))
        curr++; // skip whitespace and separators

    *result = 0;
    const char* end = curr;
    while (*end == '-' || IsNumber(*end)) end++;
    ffc_result r = ffc_from_chars_i64(curr, end, 10, result);
    if (r.outcome == FFC_OUTCOME_INVALID_INPUT) return end;
    if (r.outcome == FFC_OUTCOME_OUT_OF_RANGE) *result = *curr == '-' ? INT64_MIN : INT64_MAX;
    return r.ptr;
}

const char* ParseI64Range(const char* start, const char* end, s64* out)
{
    ffc_result r = ffc_from_chars_i64(start, end, 10, out);
    return r.outcome == FFC_OUTCOME_OK ? r.ptr : NULL;
}

const char* ParseU64Range(const char* start, const char* end, u64* out)
{
    ffc_result r = ffc_from_chars_u64(start, end, 10, out);
    return r.outcome == FFC_OUTCOME_OK ? r.ptr : NULL;
}

const char* ParseF32Range(const char* start, const char* end, f32* out)
{
    ffc_parse_options options = { FFC_PRESET_GENERAL | FFC_FORMAT_FLAG_NO_INFNAN | FFC_FORMAT_FLAG_ALLOW_LEADING_PLUS, '.' };
    ffc_result r = ffc_from_chars_float_options(start, end, out, options);
    return r.outcome == FFC_OUTCOME_INVALID_INPUT ? NULL : r.ptr; // out of range gives 0 or inf, still a number
}

const char* ParsePositiveNumber(const char* str, int* outValue)
{
    int64_t number;
    str = ParseNumberI64(str, &number);
    *outValue = (int)number;
    return str;
}

const char* ParsePositiveNumberU16(const char* str, uint16_t* outValue)
{
    int64_t number;
    str = ParseNumberI64(str, &number);
    *outValue = (uint16_t)number;
    return str;
}

bool IsParsable(const char* curr)
{   // additional checks
    if (*curr == 0 || *curr == '\n') return false;
    if (!IsNumber(*curr) || *curr != '-') return false;
    return true;
}
const char* ParseFloat(const char* ptr, float* res)
{
    // skip to the number, a leading '.' counts when a digit follows (".5")
    while (*ptr && !IsNumber(*ptr) && *ptr != '-' && !(*ptr == '.' && IsNumber(ptr[1])))
        ptr++;

    *res = 0.0f;
    const char* end = NumberRunEnd(ptr);
    const char* parsed = ParseF32Range(ptr, end, res);
    return parsed ? parsed : end;
}

// time complexity O(numDigits(x)), space complexity O(1), afterpoint is 0 
// @returns number of characters added
int IntToString(char* ptr, int64_t x, int afterPoint)
{
    int size = 0;
    if (afterPoint < 0) goto end; // possible error
    if (x < 0) ptr[size++] = '-', x = 0-x;
    
    int numDigits = Log10_64(x);
    int blen = numDigits;
    
    AX_NO_UNROLL while (++blen <= afterPoint)
    {
        ptr[size++] = '0';
    }

    if (x == 0)
    {
        ptr[size++] = '0';
        goto end;
    }

    int64_t digitCursor = Pow10Table64(numDigits-1);

    while (digitCursor)
    {
        int64_t digit = x / digitCursor;
        ptr[size++] = (char)(digit + '0');
        x -= digitCursor * digit;
        digitCursor /= 10;
    }
end:
    ptr[size] = '\0';
    return size;
}

// converts floating point to string
// @param afterpoint num digits after friction: 4
// @returns number of characters added
int FloatToString(char* ptr, float f, int afterpoint)
{
    int lessThanZero = f < 0.0f;
    int numChars = 0;
    
    if (lessThanZero) 
        ptr[numChars++] = '-';

    f = f >= 0.0f ? f : -f; // fabs(f)
    int iPart = (int)f;
    numChars += IntToString(ptr + numChars, iPart, 0);
    float fPart = f - (float)iPart;
    ptr[numChars++] = '.';
    int power = afterpoint == 0 ? 0 : Pow10Table64(afterpoint);
    int frac = (int)(fPart * power);
    // emit exactly afterpoint zero-padded fractional digits. IntToString pads a non-zero
    // value to the requested width, but writes an extra digit for zero, so a leading-zero
    // fraction like 0.067 would otherwise drop its zero (".67") 
    if (frac == 0)
    {
        for (int i = 0; i < afterpoint; i++) ptr[numChars++] = '0';
        ptr[numChars] = '\0';
        return numChars;
    }
    return numChars + IntToString(ptr + numChars, frac, afterpoint);
}

char* WStr(char* p, const char* s) {
    u32 len = (u32)StringLength(s);
    MemCopy(p, s, len);
    return p + len;
}

// return index if found, -1 otherwise
int aIndexOf(const void* arr, const void* val, int n, size_t elemSize, int (*cmp)(const void*, const void*))
{
    const unsigned char* p = (const unsigned char*)arr;
    for (int i = 0; i < n; i++, p += elemSize)
        if (cmp(p, val) == 0) return i;
    return -1;
}

// count how many times val appears
int aCountIf(const void* arr, const void* val, int n, size_t elemSize, int (*cmp)(const void*, const void*))
{
    const unsigned char* p = (const unsigned char*)arr;
    int count = 0;
    for (int i = 0; i < n; i++, p += elemSize)
        if (cmp(p, val) == 0) count++;
    return count;
}

// https://en.wikipedia.org/wiki/Bitap_algorithm
const char* BitapFuzzyMatch(const char *text, const char *pattern)
{
    int m = StringLength(pattern);
    unsigned long long R;
    unsigned long long pattern_mask[256+1];
    int i;
 
    if (m == 0 || text[0] == '\0') return text;
    if (m > 63) m = 63;
    /* Initialize the bit array R */
    R = ~1ull;
 
    /* Initialize the pattern bitmasks */
    for (i = 0; i <= 256; ++i)
        pattern_mask[i] = ~0;
    for (i = 0; i < m; ++i)
        pattern_mask[pattern[i]] &= ~(1ull << i);
 
    for (i = 0; text[i] != '\0'; ++i) {
        /* Update the bit array */
        R |= pattern_mask[text[i]];
        R <<= 1;
 
        if (0 == (R & (1ull << m)))
            return (text + i - m) + 1;
    }
 
    return NULL;
}

bool StringContains(const char* name, const char* search)
{
    if (!*search) return true;
    u64 nameLen = StringLength(name);
    u64 searchLen = StringLength(search);
    if (searchLen > nameLen) return false;

    char s0Lower = ToLower(*search);
    for (u32 offset = 0; offset <= nameLen - searchLen; offset++)
    {
        if (ToLower(name[offset]) == s0Lower)
        {
            s32 i = 1;
            for (; i < searchLen; i++) 
                if (ToLower(name[offset + i]) != ToLower(search[i])) break;

            if (i == searchLen) return true;
        }
    }
    return false;
}

bool StringEqual(const char* RESTRICT a, const char* RESTRICT b, int n) 
{
    int i = 0;
    for (; i < n-16; i += 16)
        if (StrCmp16(a + i, b + i, 16) == false)
            return false;
   
    AX_ASSUME(n - i < 16);
    AX_NO_UNROLL
    for (; i < n; i++)
        if (a[i] != b[i]) return false;
    return true;
}

void StringCopy(const char* src, char* dst, u32 dstCapacity) {
    u32 len = Minu32((u32)StringLength(src), dstCapacity - 1u);
    MemCopy(dst, src, len);
    dst[len] = '\0';
}

char* StringDuplicateN(const char* src, s32 len)
{
    char* res = (char*)AllocTLSF(len + 1);
    StringCopy(src, res, len + 1);
    return res;
}

char* StringDuplicate(const char* src)
{
    return StringDuplicateN(src, StringLength(src));
}

#ifdef TEST_ALGO
#define CHECK(x) printf("%s ", buf); if(!(x)) { printf("fail line %d\n", __LINE__); printf("failed\n"); } else printf("passed\n")

static void Test_IntToString()
{
    char buf[64];
    IntToString(buf, 0, 0);         CHECK(strcmp(buf,"0")==0);
    IntToString(buf, 8, 0);         CHECK(strcmp(buf,"8")==0);
    IntToString(buf, -44, 0);       CHECK(strcmp(buf,"-44")==0);
    IntToString(buf, 42, 5);        CHECK(strcmp(buf,"00042")==0);
    IntToString(buf, 123456789, 0); CHECK(strcmp(buf,"123456789")==0);
}

static void Test_FloatToString()
{
    char buf[64];
    FloatToString(buf, 0.0f, 2);        CHECK(strcmp(buf, "0.00") == 0);
    FloatToString(buf, 5.0f, 3);        CHECK(strcmp(buf, "5.000") == 0);
    FloatToString(buf, 3.14159f, 3);    CHECK(strcmp(buf, "3.141") == 0);
    FloatToString(buf, -7.25f, 2);      CHECK(strcmp(buf, "-7.25") == 0);
    FloatToString(buf, 123456.789f, 1); CHECK(strcmp(buf, "123456.7") == 0);
    FloatToString(buf, 9.99f, 1);       CHECK(strcmp(buf, "9.9") == 0);      /* matches previous expectation */
    FloatToString(buf, 0.00051f, 5);    CHECK(strcmp(buf, "0.00051") == 0);   /* leading zeros in fraction */
    FloatToString(buf, -0.1234f, 2);    CHECK(strcmp(buf, "-0.12") == 0);
    FloatToString(buf, 0.9999f, 3);     CHECK(strcmp(buf, "0.999") == 0);   /* truncation, not rounding */
}
#endif
