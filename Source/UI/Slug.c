// https://github.com/EricLengyel/Slug
// https://github.com/ShadowCurse/cslug
#define HMRealloc(mem, size) ReAllocTLSF(mem, size)
#define HMFree(mem) DeAllocTLSF(mem)
#define HMMemset(mem, val, size) SDL_memset(mem, val, size)
#define HMMemcpy(mem, src, size) MemCopy(mem, src, size)
#define HM_HASHMAP_IMPLEMENTATION

#include "Include/Memory.h"
#include "Include/Slug.h"
#include "Include/UIRenderer.h" // UIGetClipRect
#include "Include/FileSystem.h"
#include "Include/String.h"
#include "Include/Platform.h"
#include "Extern/kb/kb_text_shape.h"

// e.g. #define your own STBTT_ifloor/STBTT_iceil() to avoid math.h
#define STBTT_ifloor(x)    (FloortoS32((x)))
#define STBTT_iceil(x)     (CeiltoS32((x)))
#define STBTT_sqrt(x)      (Sqrtf((x)))
#define STBTT_pow(x,y)     (Powf((x), (y)))
#define STBTT_fmod(x,y)    (FModf((x),(y)))
#define STBTT_cos(x)       (Cos((x)))
#define STBTT_acos(x)      (ACos((x)))
#define STBTT_fabs(x)      (Absf32((x)))
#define STBTT_malloc(x,u)  ((void)(u), AllocTLSF((x)))
#define STBTT_free(x,u)    ((void)(u), DeAllocTLSF((x)))
//#define STBTT_assert(x)    ASSERT((x))
#define STBTT_strlen(x)    (StringLength((x)))
#define STBTT_memcpy       MemCopy
#define STBTT_memset       SDL_memset
#define STB_TRUETYPE_IMPLEMENTATION
#include "Extern/stb/stb_truetype.h"

#define SLUG_EPS (1.0f / 1024.0f)
#define SLUG_BOUNDS_PAD_PX 1.0f
#define SLUG_BOUNDS_PAD_EM (1.0f / 32.0f)

typedef struct SlugCurve_
{
    float2 p1, p2, p3;
} SlugCurve;

typedef struct SlugVertexParams_
{
    mat4x4 matrix;
    f32 viewport[4];
} SlugVertexParams;


static SlugFont g_SlugDemoFont;
static SlugFont g_SlugDemo3DFont;

static u32 SlugPackU16(u32 x, u32 y)
{
    return (x & 0xFFFFu) | ((y & 0xFFFFu) << 16u);
}

static void SlugEnsureU32Buffer(u32** ptr, u32* capacity, u32 needed)
{
    if (*capacity >= needed) return;
    u32 newCapacity = *capacity ? *capacity : 128u;
    while (newCapacity < needed) newCapacity *= 2u;
    *ptr = (u32*)ReAllocTLSF(*ptr, (size_t)newCapacity * sizeof(u32));
    *capacity = newCapacity;
}

static void SlugAddCurve(SlugBuildBuffers* buffers, SlugCurve curve)
{
    SlugEnsureU32Buffer(&buffers->curves, &buffers->maxCurveWords, buffers->numCurveWords + 3u);
    Float4ToHalf4(&buffers->curves[buffers->numCurveWords], &curve.p1.x);
    buffers->curves[buffers->numCurveWords + 2u] = PackHalf2(curve.p3);
    buffers->numCurveWords += 3u;
}

static bool SlugCurveHorizontal(const SlugCurve* c)
{
    return Absf32(c->p1.y - c->p2.y) < SLUG_EPS && Absf32(c->p2.y - c->p3.y) < SLUG_EPS;
}

static bool SlugCurveVertical(const SlugCurve* c)
{
    return Absf32(c->p1.x - c->p2.x) < SLUG_EPS && Absf32(c->p2.x - c->p3.x) < SLUG_EPS;
}

static v128f SlugCurveX(const SlugCurve* c)
{
    return VecSetR(c->p1.x, c->p2.x, c->p3.x, 0.0f);
}

static v128f SlugCurveY(const SlugCurve* c)
{
    return VecSetR(c->p1.y, c->p2.y, c->p3.y, 0.0f);
}

static void SlugSortDescend(u32* indexes, f32* maximums, u32 count)
{
    for (u32 i = 0; i + 1u < count; i++)
    {
        for (u32 j = i + 1u; j < count; j++)
        {
            if (maximums[i] < maximums[j])
            {
                u32 ti = indexes[i]; indexes[i] = indexes[j]; indexes[j] = ti;
                f32 tf = maximums[i]; maximums[i] = maximums[j]; maximums[j] = tf;
            }
        }
    }
}

static void SlugAppendCubicApprox(SlugCurve* curves, u32* count, f32 p0x, f32 p0y, f32 c1x, f32 c1y, f32 c2x, f32 c2y, f32 p3x, f32 p3y)
{
    f32 p01x = (p0x + c1x) * 0.5f;
    f32 p01y = (p0y + c1y) * 0.5f;
    f32 p12x = (c1x + c2x) * 0.5f;
    f32 p12y = (c1y + c2y) * 0.5f;
    f32 p23x = (c2x + p3x) * 0.5f;
    f32 p23y = (c2y + p3y) * 0.5f;
    f32 p012x = (p01x + p12x) * 0.5f;
    f32 p012y = (p01y + p12y) * 0.5f;
    f32 p123x = (p12x + p23x) * 0.5f;
    f32 p123y = (p12y + p23y) * 0.5f;
    f32 midx = (p012x + p123x) * 0.5f;
    f32 midy = (p012y + p123y) * 0.5f;

    curves[(*count)++] = (SlugCurve){ { p0x, p0y }, { (3.0f * p01x - p0x) * 0.5f, (3.0f * p01y - p0y) * 0.5f }, { midx, midy } };
    curves[(*count)++] = (SlugCurve){ { midx, midy }, { (3.0f * p123x - p3x) * 0.5f, (3.0f * p123y - p3y) * 0.5f }, { p3x, p3y } };
}

static u32 SlugExtractCurves(stbtt_fontinfo* info, u32 glyphIndex, f32 emScale, SlugCurve** outCurves)
{
    *outCurves = NULL;

    if (!info || !info->data) {
        AX_WARN("SlugExtractCurves: invalid font info");
        return 0;
    }

    if (glyphIndex >= (u32)info->numGlyphs) {
        AX_WARN("SlugExtractCurves: invalid glyph index %u / %d", glyphIndex, info->numGlyphs);
        return 0;
    }

    stbtt_vertex* vertices = NULL;
    s32 numVertices = stbtt_GetGlyphShape(info, (int)glyphIndex, &vertices);

    if (numVertices <= 0 || !vertices)
        return 0;

    SlugCurve* curves = (SlugCurve*)AllocTLSF((size_t)numVertices * 2u * sizeof(SlugCurve));
    if (!curves)
    {
        stbtt_FreeShape(info, vertices);
        return 0;
    }

    u32 numCurves = 0;
    f32 px = 0.0f;
    f32 py = 0.0f;

    for (s32 i = 0; i < numVertices; i++)
    {
        f32 x = (f32)vertices[i].x * emScale;
        f32 y = (f32)vertices[i].y * emScale;

        switch (vertices[i].type)
        {
            case STBTT_vmove:
                px = x;
                py = y;
                break;

            case STBTT_vline:
                curves[numCurves++] = (SlugCurve){ { px, py }, { x, y }, { x, y } };
                px = x;
                py = y;
                break;

            case STBTT_vcurve:
            {
                f32 cx = (f32)vertices[i].cx * emScale;
                f32 cy = (f32)vertices[i].cy * emScale;
                curves[numCurves++] = (SlugCurve){ { px, py }, { cx, cy }, { x, y } };
                px = x;
                py = y;
            } break;

            case STBTT_vcubic:
            {
                if (numCurves + 2u > (u32)numVertices * 2u)
                    break;

                f32 c1x = (f32)vertices[i].cx  * emScale;
                f32 c1y = (f32)vertices[i].cy  * emScale;
                f32 c2x = (f32)vertices[i].cx1 * emScale;
                f32 c2y = (f32)vertices[i].cy1 * emScale;

                SlugAppendCubicApprox(curves, &numCurves, px, py, c1x, c1y, c2x, c2y, x, y);

                px = x;
                py = y;
            } break;
        }
    }

    stbtt_FreeShape(info, vertices);

    if (numCurves == 0u)
    {
        DeAllocTLSF(curves);
        return 0;
    }

    *outCurves = curves;
    return numCurves;
}

static void SlugBuildGlyphByIndex(stbtt_fontinfo* info, u32 glyphIndex, f32 emScale, SlugBuildBuffers* buffers, SlugGlyph* glyph)
{
    *glyph = (SlugGlyph){0};
    if (!info || !info->data)
    {
        AX_WARN("SlugBuildGlyphByIndex: invalid font info");
        return;
    }
    if (glyphIndex >= (u32)info->numGlyphs)
    {
        AX_WARN("SlugBuildGlyphByIndex: invalid glyph index %u / %d", glyphIndex, info->numGlyphs);
        return;
    }

    s32 advance, lsb;
    stbtt_GetGlyphHMetrics(info, (int)glyphIndex, &advance, &lsb);
    glyph->advance = (f32)advance * emScale;

    s32 ix0, iy0, ix1, iy1;
    if (!stbtt_GetGlyphBox(info, (int)glyphIndex, &ix0, &iy0, &ix1, &iy1)) return;

    glyph->x0 = (f32)ix0 * emScale;
    glyph->y0 = (f32)iy0 * emScale;
    glyph->x1 = (f32)ix1 * emScale;
    glyph->y1 = (f32)iy1 * emScale;

    SlugCurve* curves = NULL;
    u32 numCurves = SlugExtractCurves(info, glyphIndex, emScale, &curves);
    if (numCurves == 0u)
    {
        AX_LOG("Slug glyph index %u has no curves", glyphIndex);
        return;
    }

    u32 mark = (u32)ArenaGetCurrentOffset();
    u32* curveIndexes = (u32*)ArenaPushGlobal((u64)numCurves * sizeof(u32));
    for (u32 i = 0; i < numCurves; i++)
    {
        curveIndexes[i] = buffers->numCurveWords / 3u;
        SlugAddCurve(buffers, curves[i]);
    }

    u32 numHBands = (u32)Maxf32(1.0f, Minf32(16.0f, Ceilf(Sqrtf((f32)numCurves))));
    u32 numVBands = numHBands;
    u32 totalBands = numHBands + numVBands;
    SlugEnsureU32Buffer(&buffers->bands, &buffers->maxBands, buffers->numBands + totalBands + totalBands * numCurves);

    f32 glyphWidth  = glyph->x1 - glyph->x0;
    f32 glyphHeight = glyph->y1 - glyph->y0;
    f32 hbandSize = glyphHeight / (f32)numHBands;
    f32 vbandSize = glyphWidth  / (f32)numVBands;

    glyph->bandMaxX = numVBands - 1u;
    glyph->bandMaxY = numHBands - 1u;
    glyph->bandScaleX = glyphWidth  > 0.0f ? (f32)numVBands / glyphWidth  : 0.0f;
    glyph->bandScaleY = glyphHeight > 0.0f ? (f32)numHBands / glyphHeight : 0.0f;
    glyph->bandOffsetX = -glyph->x0 * glyph->bandScaleX;
    glyph->bandOffsetY = -glyph->y0 * glyph->bandScaleY;

    u32 bandHeaderOffset = buffers->numBands;
    glyph->glyphBandEntry = bandHeaderOffset;
    buffers->numBands += totalBands;

    u32* bandIndexes = (u32*)ArenaPushGlobal((u64)numCurves * sizeof(u32));
    f32* bandMaximums = (f32*)ArenaPushGlobal((u64)numCurves * sizeof(f32));

    for (u32 b = 0; b < numHBands; b++)
    {
        f32 by0 = glyph->y0 + (f32)b * hbandSize - SLUG_EPS;
        f32 by1 = glyph->y0 + (f32)(b + 1u) * hbandSize + SLUG_EPS;
        u32 count = 0;
        for (u32 c = 0; c < numCurves; c++)
        {
            if (SlugCurveHorizontal(&curves[c])) continue;
            v128f curveY = SlugCurveY(&curves[c]);
            f32 ymin = Min3(curveY);
            f32 ymax = Max3(curveY);
            if (by0 <= ymax && ymin <= by1)
            {
                bandIndexes[count] = c;
                bandMaximums[count++] = Max3(SlugCurveX(&curves[c]));
            }
        }

        SlugSortDescend(bandIndexes, bandMaximums, count);
        u32 offset = buffers->numBands - bandHeaderOffset;
        buffers->bands[bandHeaderOffset + b] = SlugPackU16(count, offset);
        for (u32 i = 0; i < count; i++) buffers->bands[buffers->numBands++] = SlugPackU16(curveIndexes[bandIndexes[i]], 0u);
    }

    for (u32 b = 0; b < numVBands; b++)
    {
        f32 bx0 = glyph->x0 + (f32)b * vbandSize - SLUG_EPS;
        f32 bx1 = glyph->x0 + (f32)(b + 1u) * vbandSize + SLUG_EPS;
        u32 count = 0;
        for (u32 c = 0; c < numCurves; c++)
        {
            if (SlugCurveVertical(&curves[c])) continue;
            v128f curveX = SlugCurveX(&curves[c]);
            f32 xmin = Min3(curveX);
            f32 xmax = Max3(curveX);
            if (bx0 <= xmax && xmin <= bx1)
            {
                bandIndexes[count] = c;
                bandMaximums[count++] = Max3(SlugCurveY(&curves[c]));
            }
        }

        SlugSortDescend(bandIndexes, bandMaximums, count);
        u32 offset = buffers->numBands - bandHeaderOffset;
        buffers->bands[bandHeaderOffset + numHBands + b] = SlugPackU16(count, offset);
        for (u32 i = 0; i < count; i++) buffers->bands[buffers->numBands++] = SlugPackU16(curveIndexes[bandIndexes[i]], 0u);
    }

    ArenaSetCurrentOffset(mark);
    DeAllocTLSF(curves);
}

static void SlugBuildGlyph(stbtt_fontinfo* info, u32 codePoint, f32 emScale, SlugBuildBuffers* buffers, SlugGlyph* glyph)
{
    SlugBuildGlyphByIndex(info, (u32)stbtt_FindGlyphIndex(info, (int)codePoint), emScale, buffers, glyph);
}
// some european characters that might be usefull
static const u32 g_SlugUnicodeCodepoints[] = {
    0x00FCu, 0x00F6u, 0x00E7u, 0x011Fu, 0x015Fu, 0x0131u, 0x00E4u, 0x00DFu,
    0x00F1u, 0x00E5u, 0x00E2u, 0x00E1u, 0x00E6u, 0x00EAu, 0x0142u, 0x0107u,
    0x00F8u, 0x00DCu, 0x00D6u, 0x00C7u, 0x011Eu, 0x015Eu, 0x00C4u, 0x1E9Eu,
    0x00D1u, 0x00C5u, 0x00C2u, 0x00C1u, 0x00C6u, 0x00CAu, 0x0141u, 0x0106u,
    0x00D8u, 0x0130u, 0x21BAu, 0x23F0u, 0x2605u, 0x2764u, 0x2714u,
    0x23F3u, 0x23F4u, 0x23F5u, 0x23F6u, 0x23F7u, 0x23F8u, 0x23F9u, 0x23FAu,
    0x017Au, 0x017Bu, 0x017Cu, 0x017Eu, 0x0103u, 0x0105u, 0x0143u, 0x0144u,
    0x01F9u, 0x0119u, 0x0163u, 0x021Bu, 0x1E6Bu, 0x00F2u, 0x00F3u, 0x00F4u,
    0x00EEu, 0x00CCu, 0x00CDu, 0x00E9u, 0x00E8u, 0x00E0u
};

static const char* g_SlugFallbackFontPaths[] = {
    // Chinese first: a character both have takes the Chinese shape, also in Japanese text
    "Assets/Fonts/NotoSansSC-Regular.otf",
    "Assets/Fonts/NotoSansJP-Regular.otf",
    "Assets/Fonts/NotoSansArabic-Regular.ttf",
    "Assets/Fonts/NanumGothic-Regular.ttf", // Korean
    "Assets/Fonts/NotoSansDevanagari-Regular.ttf", // Hindi, shaped by SlugShapeLine
    // monochrome outline emoji (NOT "Noto Color Emoji" - that is a CBDT/COLR color font
    // stb_truetype can't read). renders emoji as single-color shapes. missing file is skipped.
    "Assets/Fonts/NotoEmoji-Regular.ttf",
    "Assets/Fonts/Quivira.otf"
};

static bool SlugLoadFallbackFont(SlugFont* font, const char* path)
{
    if (font->numFallbackFonts >= SLUG_MAX_FALLBACK_FONTS) return false;
    u64 fileSize = FileSize(path);
    if (fileSize == 0u || fileSize > UINT32_MAX) return false;
    AX_LOG("fallback font");
    char* ttf = ReadAllFileAlloc(path);
    if (!ttf) return false;

    s32 fontCount = stbtt_GetNumberOfFonts((const unsigned char*)ttf);
    if (fontCount <= 0) fontCount = 1;
    bool loaded = false;
    for (s32 i = 0; i < fontCount && font->numFallbackFonts < SLUG_MAX_FALLBACK_FONTS; i++)
    {
        s32 offset = stbtt_GetFontOffsetForIndex((const unsigned char*)ttf, i);
        if (offset < 0) offset = 0;
        stbtt_fontinfo info = { 0 };
        if (!stbtt_InitFont(&info, (const unsigned char*)ttf, offset))
        {
            AX_WARN("Failed to init Slug font: %s", path);
            FreeAllText(ttf);
            return false;
        }

        SlugFallbackFont* fallback = &font->fallbackFonts[font->numFallbackFonts++];
        fallback->ttfData = ttf;
        fallback->ttfSize = (u32)fileSize;
        fallback->fontOffset = offset;
        fallback->fontIndex = i;
        fallback->emScale = stbtt_ScaleForMappingEmToPixels(&info, 1.0f);
        loaded = true;
    }

    if (!loaded) FreeAllText(ttf);
    return loaded;
}

static bool SlugInitFontInfoForFace(SlugFont* font, u32 faceIndex, stbtt_fontinfo* info, f32* emScale)
{
    if (!font || !info || !emScale) return false;
    *info = (stbtt_fontinfo){0};
    if (faceIndex == 0u)
    {
        if (!font->ttfData) return false;
        if (!stbtt_InitFont(info, (const unsigned char*)font->ttfData, 0)) return false;
        *emScale = font->emScale;
        return true;
    }

    u32 fallbackIndex = faceIndex - 1u;
    if (fallbackIndex >= font->numFallbackFonts) return false;
    SlugFallbackFont* fallback = &font->fallbackFonts[fallbackIndex];
    if (!fallback->ttfData) return false;
    if (!stbtt_InitFont(info, (const unsigned char*)fallback->ttfData, fallback->fontOffset)) return false;
    *emScale = fallback->emScale;
    return true;
}

static void SlugLoadFallbackFonts(SlugFont* font)
{
    for (u32 i = 0; i < (u32)ARRAY_SIZE(g_SlugFallbackFontPaths); i++)
    {
        SlugLoadFallbackFont(font, g_SlugFallbackFontPaths[i]);
    }
}

static void SlugFreeFallbackFonts(SlugFont* font)
{
    for (u32 i = 0; i < font->numFallbackFonts; i++)
    {
        bool seen = false;
        for (u32 j = 0; j < i; j++)
        {
            if (font->fallbackFonts[j].ttfData == font->fallbackFonts[i].ttfData)
            {
                seen = true;
                break;
            }
        }
        if (!seen && font->fallbackFonts[i].ttfData) FreeAllText(font->fallbackFonts[i].ttfData);
    }
}

static const SlugGlyph* SlugEnsureGlyph(SlugFont* font, u32 codePoint)
{
    if (codePoint < SLUG_MAX_GLYPHS) return &font->glyphs[codePoint];

    SlugGlyph* found = (SlugGlyph*)HMFind(&font->unicodeGlyphs, (u64)codePoint);
    if (found) return found;

    SlugGlyph glyph = {0};
    if (font->ttfData)
    {
        stbtt_fontinfo info;
        if (stbtt_InitFont(&info, (const unsigned char*)font->ttfData, 0))
        {
            if (stbtt_FindGlyphIndex(&info, (int)codePoint) != 0)
            {
                SlugBuildGlyph(&info, codePoint, font->emScale, &font->buffers, &glyph);
                if (glyph.advance != 0.0f || glyph.glyphBandEntry != 0u) font->glyphBuffersDirty = true;
            }
        }
        else AX_WARN("Slug dynamic glyph skipped, font data is invalid");
    }

    if (glyph.glyphBandEntry == 0u && glyph.advance == 0.0f && codePoint != ' ')
    {
        for (u32 i = 0; i < font->numFallbackFonts; i++)
        {
            const SlugFallbackFont* fallback = &font->fallbackFonts[i];
            stbtt_fontinfo info;
            if (!stbtt_InitFont(&info, (const unsigned char*)fallback->ttfData, fallback->fontOffset)) continue;
            if (stbtt_FindGlyphIndex(&info, (int)codePoint) == 0) continue;

            SlugBuildGlyph(&info, codePoint, fallback->emScale, &font->buffers, &glyph);
            if (glyph.advance != 0.0f || glyph.glyphBandEntry != 0u)
            {
                font->glyphBuffersDirty = true;
                break;
            }
        }
    }

    if (glyph.glyphBandEntry == 0u && glyph.advance == 0.0f) glyph = font->glyphs['-'];

    return (const SlugGlyph*)HMInsertOrAssign(&font->unicodeGlyphs, (u64)codePoint, &glyph);
}

static const SlugGlyph* SlugEnsureGlyphIndex(SlugFont* font, u32 faceIndex, u32 glyphIndex)
{
    u64 key = 0x8000000000000000ull | ((u64)faceIndex << 32u) | (u64)glyphIndex;
    SlugGlyph* found = (SlugGlyph*)HMFind(&font->unicodeGlyphs, key);
    if (found) return found;

    SlugGlyph glyph = {0};
    stbtt_fontinfo info;
    f32 emScale;
    if (SlugInitFontInfoForFace(font, faceIndex, &info, &emScale))
    {
        SlugBuildGlyphByIndex(&info, glyphIndex, emScale, &font->buffers, &glyph);
        if (glyph.advance != 0.0f || glyph.glyphBandEntry != 0u) font->glyphBuffersDirty = true;
    }
    if (glyph.glyphBandEntry == 0u && glyph.advance == 0.0f) glyph = font->glyphs['-'];
    return (const SlugGlyph*)HMInsertOrAssign(&font->unicodeGlyphs, key, &glyph);
}

bool SlugLoadFont(SlugFont* font, const char* path)
{
    SDL_zero(*font);
    u64 fileSize = FileSize(path);
    if (fileSize == 0u)
    {
        AX_WARN("Slug font missing: %s", path);
        return false;
    }

    char* ttf = ReadAllFileAlloc(path);
    if (!ttf)
    {
        AX_WARN("Failed to read Slug font: %s", path);
        return false;
    }

    stbtt_fontinfo info;
    if (!stbtt_InitFont(&info, (const unsigned char*)ttf, 0))
    {
        AX_WARN("Failed to init Slug font: %s", path);
        FreeAllText(ttf);
        return false;
    }

    f32 emScale = stbtt_ScaleForMappingEmToPixels(&info, 1.0f);
    font->ttfData = ttf;
    font->ttfSize = (u32)fileSize;
    font->emScale = emScale;
    font->ownsFontData = true;
    s32 ascent, descent, lineGap;
    stbtt_GetFontVMetrics(&info, &ascent, &descent, &lineGap);
    font->ascent = (f32)ascent * emScale;
    font->descent = (f32)descent * emScale;
    SlugLoadFallbackFonts(font); // pull glyphs the primary font lacks (CJK, Arabic, Korean from Noto and Nanum)

    for (u32 codePoint = 0; codePoint < SLUG_MAX_GLYPHS; codePoint++)
    {
        if (codePoint >= ' ' && codePoint <= '~') SlugBuildGlyph(&info, codePoint, emScale, &font->buffers, &font->glyphs[codePoint]);
    }

    font->unicodeGlyphs = HMCreate((u32)ARRAY_SIZE(g_SlugUnicodeCodepoints), sizeof(SlugGlyph));
    for (u32 i = 0; i < (u32)ARRAY_SIZE(g_SlugUnicodeCodepoints); i++)
    {
        u32 codePoint = g_SlugUnicodeCodepoints[i];
        if (stbtt_FindGlyphIndex(&info, (int)codePoint) == 0) continue;
        SlugGlyph glyph;
        SlugBuildGlyph(&info, codePoint, emScale, &font->buffers, &glyph);
        if (glyph.advance == 0.0f) continue;
        HMInsertOrAssign(&font->unicodeGlyphs, (u64)codePoint, &glyph);
    }

    if (font->buffers.numCurveWords == 0u || font->buffers.numBands == 0u)
    {
        AX_WARN("Slug font generated no draw data: %s", path);
        HMDestroy(&font->unicodeGlyphs);
        DeAllocTLSF(font->buffers.curves);
        DeAllocTLSF(font->buffers.bands);
        if (font->ownsFontData)
        {
            SlugFreeFallbackFonts(font);
            FreeAllText(font->ttfData);
        }
        SDL_zero(*font);
        return false;
    }

    font->maxVertices = SLUG_MAX_TEXT * SLUG_VERTS_PER_GLYPH;
    font->gpuCurveWords = Maxu32(font->buffers.maxCurveWords, font->maxVertices);
    font->gpuBandWords = Maxu32(font->buffers.maxBands, font->maxVertices);
    font->curveBuffer = CreateBuffer(NULL, (size_t)font->gpuCurveWords * sizeof(u32), BReadRasterBit, "SlugCurveBuffer");
    font->bandBuffer  = CreateBuffer(NULL, (size_t)font->gpuBandWords * sizeof(u32), BReadRasterBit, "SlugBandBuffer");
    font->vertices = (SlugVertex*)AllocTLSF((size_t)font->maxVertices * sizeof(SlugVertex));
    font->vertexBuffer = CreateBuffer(NULL, (size_t)font->maxVertices * sizeof(SlugVertex), BVertexBit, "SlugVertexBuffer");
    font->glyphBuffersDirty = true;
    return true;
}

void SlugDestroyFont(SlugFont* font)
{
    if (font->curveBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, font->curveBuffer);
    if (font->bandBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, font->bandBuffer);
    if (font->vertexBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, font->vertexBuffer);
    if (font->vertices) DeAllocTLSF(font->vertices);
    HMDestroy(&font->unicodeGlyphs);
    if (font->buffers.curves) DeAllocTLSF(font->buffers.curves);
    if (font->buffers.bands) DeAllocTLSF(font->buffers.bands);
    if (font->ownsFontData)
    {
        SlugFreeFallbackFonts(font);
        if (font->ttfData) FreeAllText(font->ttfData);
    }
    SDL_zero(*font);
}

static bool SlugCloneFont(SlugFont* dst, const SlugFont* src, const char* label)
{
    SDL_zero(*dst);
    if (!src || !src->vertices || !src->curveBuffer || !src->bandBuffer || !src->vertexBuffer) return false;
    MemCopy(dst->glyphs, src->glyphs, sizeof(dst->glyphs));
    dst->ttfData = src->ttfData;
    dst->ttfSize = src->ttfSize;
    dst->emScale = src->emScale;
    MemCopy(dst->fallbackFonts, src->fallbackFonts, sizeof(dst->fallbackFonts));
    dst->numFallbackFonts = src->numFallbackFonts;
    dst->ascent  = src->ascent;
    dst->descent = src->descent;
    dst->buffers.numCurveWords = src->buffers.numCurveWords;
    dst->buffers.maxCurveWords = src->buffers.maxCurveWords;
    dst->buffers.numBands = src->buffers.numBands;
    dst->buffers.maxBands = src->buffers.maxBands;
    dst->gpuCurveWords = src->gpuCurveWords;
    dst->gpuBandWords  = src->gpuBandWords;
    dst->maxVertices   = src->maxVertices;
    dst->ownsFontData  = false;
    dst->unicodeGlyphs = HMCopy(&src->unicodeGlyphs);

    size_t curveBytes   = (size_t)dst->buffers.maxCurveWords * sizeof(u32);
    size_t bandBytes    = (size_t)dst->buffers.maxBands * sizeof(u32);
    size_t vertexBytes  = (size_t)dst->maxVertices * sizeof(SlugVertex);
    dst->buffers.curves = (u32*)AllocTLSF(curveBytes);
    dst->buffers.bands  = (u32*)AllocTLSF(bandBytes);
    dst->vertices       = (SlugVertex*)AllocTLSF(vertexBytes);
    if (!dst->buffers.curves || !dst->buffers.bands || !dst->vertices)
    {
        AX_WARN("Slug font clone allocation failed: %s", label ? label : "SlugClone");
        SlugDestroyFont(dst);
        return false;
    }
    MemCopy(dst->buffers.curves, src->buffers.curves, (size_t)src->buffers.numCurveWords * sizeof(u32));
    MemCopy(dst->buffers.bands, src->buffers.bands, (size_t)src->buffers.numBands * sizeof(u32));

    dst->curveBuffer  = CreateBuffer(NULL, (size_t)dst->gpuCurveWords * sizeof(u32), BReadRasterBit, label ? label : "SlugCloneCurveBuffer");
    dst->bandBuffer   = CreateBuffer(NULL, (size_t)dst->gpuBandWords * sizeof(u32), BReadRasterBit, label ? label : "SlugCloneBandBuffer");
    dst->vertexBuffer = CreateBuffer(NULL, vertexBytes, BVertexBit, label ? label : "SlugCloneVertexBuffer");
    if (!dst->curveBuffer || !dst->bandBuffer || !dst->vertexBuffer)
    {
        AX_WARN("Slug font clone GPU buffer allocation failed: %s", label ? label : "SlugClone");
        SlugDestroyFont(dst);
        return false;
    }
    dst->glyphBuffersDirty = true;
    return true;
}

static void SlugWriteVertexV(SlugVertex* v, v128f pos, f32 ex, f32 ey, v128f normal, const SlugGlyph* glyph, u32 color)
{
    u32 packedLoc  = glyph->glyphBandEntry;
    u32 packedInfo = (glyph->bandMaxX & 0xFFFFu) | ((glyph->bandMaxY & 0x00FFu) << 16u);
    VecStore(v->pos, VecShuffle_0101(pos, normal));
    VecStore(v->tex, VecSetR(ex, ey, BitCast(f32, packedLoc), BitCast(f32, packedInfo)));
    VecStore(v->jac, VecSetR(1.0f, 0.0f, 0.0f, 1.0f));
    VecStore(v->band, VecSetR(glyph->bandScaleX, glyph->bandScaleY, glyph->bandOffsetX, glyph->bandOffsetY));
    v->color = color;
    v->z = VecGetZ(pos);
}

static void SlugWriteVertex(SlugVertex* v, f32 ox, f32 oy, f32 ex, f32 ey, f32 nx, f32 ny, const SlugGlyph* glyph, u32 color)
{
    SlugWriteVertexV(v, VecSetR(ox, oy, 0.0f, 0.0f), ex, ey, VecSetR(nx, ny, 0.0f, 0.0f), glyph, color);
}

static bool SlugUploadGlyphBuffers(SDL_GPUCommandBuffer* cmd, SlugFont* font)
{
    if (!font->glyphBuffersDirty) return true;
    if (font->buffers.numCurveWords == 0u || font->buffers.numBands == 0u) return false;
    if (!font->curveBuffer || !font->bandBuffer) { AX_WARN("invalid font curve or bands"); return false; }

    UpdateGPUBuffer(font->curveBuffer, font->buffers.curves, (size_t)font->buffers.numCurveWords * sizeof(u32), 0ll);
    UpdateGPUBuffer(font->bandBuffer, font->buffers.bands, (size_t)font->buffers.numBands * sizeof(u32), 0ull);
    font->glyphBuffersDirty = false;
    return true;
}

void SlugClear(SlugFont* font)
{
    font->numVertices = 0u;
    font->numBatches = 0u;
    font->forceNewBatch = false;
}

static bool SlugClipEqual(const f32 a[4], const f32 b[4])
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

static u32 SlugBeginBatch(SlugFont* font, const f32 clip[4])
{
    if (font->numBatches > 0u)
    {
        SlugBatch* last = &font->batches[font->numBatches - 1u];
        if (!font->forceNewBatch && last->firstVertex + last->vertexCount == font->numVertices && SlugClipEqual(last->clip, clip)) return font->numBatches - 1u;
    }
    font->forceNewBatch = false;

    if (font->numBatches >= SLUG_MAX_BATCHES)
    {
        AX_WARN("Slug batch full: %u", font->numBatches);
        return UINT32_MAX;
    }

    u32 batchIndex = font->numBatches++;
    SlugBatch* batch = &font->batches[batchIndex];
    batch->firstVertex = font->numVertices;
    batch->vertexCount = 0u;
    MemCopy(batch->clip, clip, sizeof(batch->clip));
    return batchIndex;
}

static void SlugEndBatch(SlugFont* font, u32 batchIndex)
{
    if (batchIndex == UINT32_MAX || batchIndex >= font->numBatches) return;
    SlugBatch* batch = &font->batches[batchIndex];
    batch->vertexCount = font->numVertices - batch->firstVertex;
    if (batch->vertexCount == 0u && batchIndex + 1u == font->numBatches) font->numBatches--;
}

// Arabic for the text drawn one glyph per codepoint (UIText shapes with kb_text_shape, this path does not):
// the letters take their joined presentation forms, then the line is put in right to left order.
// the logical string stays in the game, so Tr, printf arguments and word wrapping work as with any language
#define SLUG_RTL_MAX 1024u

// U+0621..U+064A: isolated form in the presentation forms block and how many forms follow it
// (1 isolated, 2 also final, 4 also initial and medial)
static const u16 g_ArabicBase[42] = {
    0xFE80, 0xFE81, 0xFE83, 0xFE85, 0xFE87, 0xFE89, 0xFE8D, 0xFE8F, 0xFE93, 0xFE95, 0xFE99, 0xFE9D, 0xFEA1, 0xFEA5,
    0xFEA9, 0xFEAB, 0xFEAD, 0xFEAF, 0xFEB1, 0xFEB5, 0xFEB9, 0xFEBD, 0xFEC1, 0xFEC5, 0xFEC9, 0xFECD, 0, 0, 0, 0, 0,
    0x0640, 0xFED1, 0xFED5, 0xFED9, 0xFEDD, 0xFEE1, 0xFEE5, 0xFEE9, 0xFEED, 0xFEEF, 0xFEF1
};
static const u8 g_ArabicForms[42] = {
    1, 2, 2, 2, 2, 4, 2, 4, 2, 4, 4, 4, 4, 4, 2, 2, 2, 2, 4, 4, 4, 4, 4, 4, 4, 4, 0, 0, 0, 0, 0,
    4, 4, 4, 4, 4, 4, 4, 4, 2, 2, 4
};

static u32 SlugArabicForms(u32 c)  { return c >= 0x0621u && c <= 0x064Au ? g_ArabicForms[c - 0x0621u] : 0u; }
static bool SlugIsHaraka(u32 c)    { return c >= 0x064Bu && c <= 0x065Fu; }
static bool SlugIsRtl(u32 c)       { return (c >= 0x0600u && c <= 0x06FFu && !(c >= 0x0660u && c <= 0x066Cu)) || (c >= 0xFE70u && c <= 0xFEFFu); }

// letters and digits that keep their left to right order inside an Arabic line
static bool SlugIsLtr(u32 c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= 0x00C0u && c < 0x0590u) || (c >= 0x0660u && c <= 0x066Cu) || (c >= 0x2E80u && c < 0xFB00u);
}

static u32 SlugMirror(u32 c)
{
    static const char from[] = "()[]{}<>", to[] = ")(][}{><";
    for (u32 i = 0u; i < sizeof(from) - 1u; i++)
        if (c == (u32)from[i]) return (u32)to[i];
    return c;
}

// joins the letters in place, returns the new count (lam and alef become one glyph)
static u32 SlugShapeArabic(u32* text, u32 count)
{
    u32 out = 0u;
    bool joinsNext = false; // the letter before reaches forward
    for (u32 i = 0u; i < count; i++)
    {
        u32 c = text[i], forms = SlugArabicForms(c);
        if (SlugIsHaraka(c)) { text[out++] = c; continue; }
        if (!forms) { text[out++] = c; joinsNext = false; continue; }

        bool joinPrev = joinsNext && forms >= 2u;
        if (c == 0x0644u && i + 1u < count) // lam
        {
            static const u16 alef[4] = { 0x0622, 0x0623, 0x0625, 0x0627 };
            static const u16 ligature[4] = { 0xFEF5, 0xFEF7, 0xFEF9, 0xFEFB };
            u32 a = 0u;
            while (a < 4u && text[i + 1u] != alef[a]) a++;
            if (a < 4u)
            {
                text[out++] = ligature[a] + (joinPrev ? 1u : 0u);
                joinsNext = false;
                i++;
                continue;
            }
        }
        u32 next = i + 1u;
        while (next < count && SlugIsHaraka(text[next])) next++;
        bool joinNext = forms == 4u && next < count && SlugArabicForms(text[next]) >= 2u;
        joinsNext = joinNext;
        u32 form = (joinPrev ? 1u : 0u) + (joinNext ? 2u : 0u);
        if (forms == 1u) form = 0u;
        text[out++] = c == 0x0640u ? c : (u32)g_ArabicBase[c - 0x0621u] + form;
    }
    return out;
}

static void SlugReverse(u32* text, u32 first, u32 last) // [first, last)
{
    while (first + 1u < last)
    {
        u32 t = text[first];
        text[first++] = text[--last];
        text[last] = t;
    }
}

// one line: everything right to left, runs of Latin text and numbers left to right again
static void SlugReorderLine(u32* text, u32 count)
{
    u8 ltr[SLUG_RTL_MAX];
    for (u32 i = 0u; i < count; i++) ltr[i] = SlugIsLtr(text[i]);
    for (u32 i = 0u; i < count; i++) // signs and percent stay with their number
    {
        if ((text[i] == '+' || text[i] == '-') && i + 1u < count && text[i + 1u] >= '0' && text[i + 1u] <= '9') ltr[i] = 1u;
        if (text[i] == '%' && i > 0u && text[i - 1u] >= '0' && text[i - 1u] <= '9') ltr[i] = 1u;
    }
    for (u32 i = 0u; i < count; i++) // brackets around left to right text only, "[E]", belong to it
    {
        if (text[i] != '(' && text[i] != '[') continue;
        u32 close = text[i] == '(' ? ')' : ']';
        u32 end = i + 1u;
        bool latin = false;
        for (; end < count && text[end] != close && !SlugIsRtl(text[end]); end++) latin = latin || ltr[end];
        if (latin && end < count && text[end] == close) ltr[i] = ltr[end] = 1u;
    }
    for (u32 i = 0u; i < count;) // spaces and punctuation between two left to right pieces join them
    {
        if (ltr[i] || SlugIsRtl(text[i])) { i++; continue; }
        u32 end = i;
        bool space = false;
        for (; end < count && !ltr[end] && !SlugIsRtl(text[end]); end++) space = space || text[end] == ' ';
        // "2/5" and "12:30" stay together, a number a space away from something else does not pull it along
        bool words = i > 0u && end < count && !(text[i - 1u] >= '0' && text[i - 1u] <= '9') && !(text[end] >= '0' && text[end] <= '9');
        if (i > 0u && end < count && ltr[i - 1u] && ltr[end] && (words || !space))
            for (u32 k = i; k < end; k++) ltr[k] = 1u;
        i = end;
    }
    for (u32 i = 0u; i < count; i++)
        if (!ltr[i]) text[i] = SlugMirror(text[i]);
    SlugReverse(text, 0u, count);
    for (u32 i = 0u; i < count;)
    {
        if (!ltr[count - 1u - i]) { i++; continue; }
        u32 end = i;
        while (end < count && ltr[count - 1u - end]) end++;
        SlugReverse(text, i, end);
        i = end;
    }
}

// returns text itself when it has nothing right to left, else out with the order to draw it in
static const char* SlugVisualText(const char* text, u32* bytes, char* out, u32 capacity)
{
    bool arabic = false;
    for (u32 i = 0u; i < *bytes && text[i] && !arabic; i++)
        arabic = (u8)text[i] >= 0xD8u && (u8)text[i] <= 0xDBu; // lead bytes of U+0600..U+06FF
    if (!arabic) return text;

    u32 points[SLUG_RTL_MAX];
    u32 count = 0u;
    const char* at = text;
    const char* end = text + *bytes;
    while (at < end && *at)
    {
        if (count == SLUG_RTL_MAX) { AX_WARN("Arabic text too long to reorder: %u bytes", *bytes); return text; }
        int step = CodepointFromUtf8(&points[count++], at, end);
        at += step > 0 ? step : 1;
    }
    count = SlugShapeArabic(points, count);

    u32 size = 0u;
    for (u32 first = 0u; first < count;)
    {
        u32 last = first;
        while (last < count && points[last] != '\n') last++;
        SlugReorderLine(points + first, last - first);
        if (last < count) last++; // the line break stays at the end
        for (; first < last; first++)
        {
            if (size + 4u > capacity) { AX_WARN("Arabic text too long to reorder: %u bytes", *bytes); return text; }
            size += CodepointToUtf8(out + size, points[first]);
        }
    }
    *bytes = size;
    return out;
}

// Hindi letters reorder and combine, one glyph per codepoint cannot draw them: lines with Devanagari are shaped
// with kb_text_shape and drawn by glyph index. the context holds the Devanagari face and the primary font
#define SLUG_SHAPED_MAX 512u

bool SlugAppendGlyph2D(SlugFont* font, u32 faceIndex, u32 glyphIndex, float2 pos, f32 size, u32 color);

typedef struct SlugShaped_
{
    u32 face, glyph;
    f32 x, y; // em, from the start of the baseline, y up
} SlugShaped;

static kbts_shape_context* g_SlugShape;
static kbts_font* g_SlugShapeFonts[2]; // Devanagari, primary
static u32 g_SlugShapeFaces[2];

static bool SlugHasDevanagari(const char* text, u32 bytes)
{
    for (u32 i = 0u; i + 1u < bytes && text[i]; i++) // U+0900..U+097F is E0 A4 xx or E0 A5 xx
        if ((u8)text[i] == 0xE0u && ((u8)text[i + 1u] == 0xA4u || (u8)text[i + 1u] == 0xA5u)) return true;
    return false;
}

static bool SlugInitShape(SlugFont* font)
{
    if (g_SlugShape) return true;
    u32 face = 0u;
    for (u32 i = 1u; i <= font->numFallbackFonts && !face; i++)
    {
        stbtt_fontinfo info;
        f32 emScale;
        if (SlugInitFontInfoForFace(font, i, &info, &emScale) && stbtt_FindGlyphIndex(&info, 0x0915) != 0) face = i;
    }
    if (!face) { AX_WARN("no Devanagari font, Hindi is drawn unshaped"); return false; }

    g_SlugShape = kbts_CreateShapeContext(NULL, NULL);
    if (!g_SlugShape) { AX_WARN("Slug shaping context creation failed"); return false; }
    g_SlugShapeFaces[0] = face;
    g_SlugShapeFaces[1] = 0u;
    for (u32 i = 0u; i < 2u; i++) // the one pushed last is tried first
    {
        u32 size = 0u;
        void* data = SlugGetFontFaceData(font, g_SlugShapeFaces[i], &size);
        g_SlugShapeFonts[i] = kbts_ShapePushFontFromMemory(g_SlugShape, data, (int)size, SlugGetFontFaceCollectionIndex(font, g_SlugShapeFaces[i]));
    }
    return true;
}

// one line, returns its width in em. out may be NULL to only measure
static f32 SlugShapeLine(SlugFont* font, const char* text, u32 bytes, SlugShaped* out, u32* count)
{
    kbts_ShapeBegin(g_SlugShape, KBTS_DIRECTION_LTR, KBTS_LANGUAGE_DONT_KNOW);
    kbts_ShapeUtf8(g_SlugShape, text, (int)bytes, KBTS_USER_ID_GENERATION_MODE_CODEPOINT_INDEX);
    kbts_ShapeEnd(g_SlugShape);

    f32 pen = 0.0f;
    kbts_run run;
    while (kbts_ShapeRun(g_SlugShape, &run))
    {
        u32 face = g_SlugShapeFaces[run.Font == g_SlugShapeFonts[0] ? 0u : 1u];
        f32 emScale = SlugGetFontFaceEmScale(font, face);
        s32 x = 0, y = 0;
        kbts_glyph* glyph;
        while (kbts_GlyphIteratorNext(&run.Glyphs, &glyph))
        {
            if (out && *count < SLUG_SHAPED_MAX)
                out[(*count)++] = (SlugShaped){ face, glyph->Id, pen + (f32)(x + glyph->OffsetX) * emScale, (f32)(y + glyph->OffsetY) * emScale };
            x += glyph->AdvanceX;
            y += glyph->AdvanceY;
        }
        pen += (f32)x * emScale;
    }
    return pen;
}

static bool SlugAppendShaped2D(SlugFont* font, const char* text, u32 bytes, float2 pos, f32 size, u32 color)
{
    SlugShaped glyphs[SLUG_SHAPED_MAX];
    u32 count = 0u;
    SlugShapeLine(font, text, bytes, glyphs, &count);
    f32 baselineY = pos.y + font->ascent * size;
    for (u32 i = 0u; i < count; i++)
    {
        float2 at = { pos.x + glyphs[i].x * size, baselineY - glyphs[i].y * size };
        if (!SlugAppendGlyph2D(font, glyphs[i].face, glyphs[i].glyph, at, size, color)) return false;
    }
    return true;
}

// if no textedit is needed use this, otherwise UItext functions
bool SlugAppendText2DN(SlugFont* font, const char* text, u32 textBytes, float2 pos, f32 size, u32 color)
{
    if (font == NULL) font = &g_SlugDemoFont;
    if (!font->vertices || !font->vertexBuffer || !font->curveBuffer || !font->bandBuffer)
    {
        AX_WARN("Slug append 2D skipped, resources not initialized");
        return false;
    }

    if (textBytes == 0u) return true;
    if (SlugHasDevanagari(text, textBytes) && SlugInitShape(font)) return SlugAppendShaped2D(font, text, textBytes, pos, size, color);
    char visual[SLUG_RTL_MAX * 3u];
    text = SlugVisualText(text, &textBytes, visual, sizeof(visual));
    u32 textLen = StringCodepointCount(text, textBytes);
    if (font->numVertices + textLen * SLUG_VERTS_PER_GLYPH > font->maxVertices)
    {
        AX_WARN("Slug 2D vertex batch full: vertices=%u needed=%u capacity=%u", font->numVertices, textLen * SLUG_VERTS_PER_GLYPH, font->maxVertices);
        return false;
    }

    f32 invSize = 1.0f / Maxf32(size, 1.0e-6f);
    f32 clip[4];
    UIGetClipRect(clip);
    u32 batchIndex = SlugBeginBatch(font, clip);
    f32 cursor = 0.0f;
    f32 baselineY = pos.y + font->ascent * size;
    const char* at = text;
    const char* end = text + textBytes;
    while (at < end && *at)
    {
        u32 codePoint;
        int step = CodepointFromUtf8(&codePoint, at, end);
        at += step > 0 ? step : 1;

        const SlugGlyph* glyph = SlugEnsureGlyph(font, codePoint);
        if (glyph->advance == 0.0f && codePoint != ' ') continue;

        if (glyph->glyphBandEntry != 0u || codePoint != ' ')
        {
            f32 pad = SLUG_BOUNDS_PAD_PX * invSize;
            f32 ex0 = glyph->x0 - pad, ey0 = glyph->y0 - pad;
            f32 ex1 = glyph->x1 + pad, ey1 = glyph->y1 + pad;
            f32 ox0 = pos.x + (cursor + ex0) * size;
            f32 ox1 = pos.x + (cursor + ex1) * size;
            f32 oy0 = baselineY - ey0 * size;
            f32 oy1 = baselineY - ey1 * size;
            const f32 n = 1.0f / MATH_Sqrt2;
            struct { f32 ox, oy, ex, ey, nx, ny; } corners[4] = {
                { ox0, oy0, ex0, ey0, -n,  n },
                { ox1, oy0, ex1, ey0,  n,  n },
                { ox1, oy1, ex1, ey1,  n, -n },
                { ox0, oy1, ex0, ey1, -n, -n }
            };

            const u32 tri[6] = { 0u, 3u, 1u, 1u, 3u, 2u };
            for (u32 vi = 0; vi < 6u; vi++)
            {
                const u32 ci = tri[vi];
                SlugVertex* v = &font->vertices[font->numVertices++];
                SlugWriteVertex(v, corners[ci].ox, corners[ci].oy, corners[ci].ex, corners[ci].ey, corners[ci].nx, corners[ci].ny, glyph, color);
                v->z = 0.0f;
                v->jac[0] = invSize;
                v->jac[3] = invSize;
            }
        }
        cursor += glyph->advance;
    }
    SlugEndBatch(font, batchIndex);
    return true;
}

void SlugBeginTextBatch(SlugFont* font)
{
    if (font == NULL) font = &g_SlugDemoFont;
    font->forceNewBatch = true;
}

void SlugEndTextBatch(SlugFont* font)
{
    if (font == NULL) font = &g_SlugDemoFont;
    font->forceNewBatch = true;
}

void SlugForceNewBatch(SlugFont* font)
{
    SlugBeginTextBatch(font);
}

bool SlugAppendText2D(SlugFont* font, const char* text, float2 pos, f32 size, u32 color)
{
    return SlugAppendText2DN(font, text, (u32)StringLengthSafe(text, SLUG_MAX_TEXT + 1u), pos, size, color);
}

bool SlugAppendText3D(SlugFont* font, const char* text, float3 pos, Quaternion rot, f32 size, u32 color)
{
    if (!font->vertices || !font->vertexBuffer || !font->curveBuffer || !font->bandBuffer)
    {
        AX_WARN("Slug append skipped, resources not initialized");
        return false;
    }

    u32 textBytes = (u32)StringLengthSafe(text, SLUG_MAX_TEXT + 1u);
    u32 textLen = StringCodepointCount(text, SLUG_MAX_TEXT);
    if (textBytes == 0u) return true;
    if (textBytes > SLUG_MAX_TEXT)
    {
        AX_WARN("Slug text too long: %u", textBytes);
        return false;
    }
    char visual[SLUG_RTL_MAX * 3u];
    text = SlugVisualText(text, &textBytes, visual, sizeof(visual));
    if (font->numVertices + textLen * SLUG_VERTS_PER_GLYPH > font->maxVertices)
    {
        AX_WARN("Slug vertex batch full: vertices=%u needed=%u capacity=%u", font->numVertices, textLen * SLUG_VERTS_PER_GLYPH, font->maxVertices);
        return false;
    }

    v128f posV  = VecSetR(pos.x, pos.y, pos.z, 0.0f);
    v128f right = QMulVec3V(VecSetR(1.0f, 0.0f, 0.0f, 0.0f), rot);
    v128f up    = QMulVec3V(VecSetR(0.0f, 1.0f, 0.0f, 0.0f), rot);

    SlugVertex* vertices = font->vertices;
    f32 cursor = 0.0f;
    const f32 n = 1.0 / MATH_Sqrt2;
    f32 invSize = 1.0f / Maxf32(size, 1.0e-6f);
    const f32 clip[4] = {
        0.0f,
        0.0f,
        UIScreenW(),
        UIScreenH()
    };
    u32 batchIndex = SlugBeginBatch(font, clip);

    const char* at = text;
    const char* end = text + textBytes;
    while (at < end && *at)
    {
        u32 codePoint;
        int step = CodepointFromUtf8(&codePoint, at, end);
        at += step > 0 ? step : 1;

        const SlugGlyph* glyph = SlugEnsureGlyph(font, codePoint);
        if (glyph->advance == 0.0f && codePoint != ' ') continue;

        if (glyph->glyphBandEntry != 0u || codePoint != ' ')
        {
            f32 ex0 = glyph->x0 - SLUG_BOUNDS_PAD_EM, ey0 = glyph->y0 - SLUG_BOUNDS_PAD_EM;
            f32 ex1 = glyph->x1 + SLUG_BOUNDS_PAD_EM, ey1 = glyph->y1 + SLUG_BOUNDS_PAD_EM;

            v128f lx0 = VecSet1((cursor + ex0) * size);
            v128f ly0 = VecSet1(ey0 * size);
            v128f lx1 = VecSet1((cursor + ex1) * size);
            v128f ly1 = VecSet1(ey1 * size);

            v128f p0 = VecFmadd(lx0, right, VecFmadd(ly1, up, posV));
            v128f p1 = VecFmadd(lx1, right, VecFmadd(ly1, up, posV));
            v128f p2 = VecFmadd(lx1, right, VecFmadd(ly0, up, posV));
            v128f p3 = VecFmadd(lx0, right, VecFmadd(ly0, up, posV));

            v128f nn = VecSet1(n);
            v128f n0 = VecMul(nn, VecSub(up, right));
            v128f n1 = VecMul(nn, VecAdd(up, right));
            v128f n2 = VecMul(nn, VecSub(right, up));
            v128f n3 = VecMul(nn, VecNeg(VecAdd(up, right)));

            struct { v128f p, normal; f32 ex, ey; } corners[4] = {
                { p0, n0, ex0, ey1 },
                { p1, n1, ex1, ey1 },
                { p2, n2, ex1, ey0 },
                { p3, n3, ex0, ey0 }
            };

            const u32 tri[6] = { 0u, 3u, 1u, 1u, 3u, 2u };
            for (u32 vi = 0; vi < 6u; vi++)
            {
                const u32 ci = tri[vi];
                SlugVertex* v = &vertices[font->numVertices++];
                SlugWriteVertexV(v, corners[ci].p, corners[ci].ex, corners[ci].ey, corners[ci].normal, glyph, color);
                v->jac[0] = invSize;
                v->jac[3] = invSize;
            }
        }
        cursor += glyph->advance;
    }
    SlugEndBatch(font, batchIndex);
    return true;
}

bool SlugAppendGlyph2D(SlugFont* font, u32 faceIndex, u32 glyphIndex, float2 pos, f32 size, u32 color)
{
    if (font == NULL) font = &g_SlugDemoFont;
    if (!font->vertices || !font->vertexBuffer || !font->curveBuffer || !font->bandBuffer)
    {
        AX_WARN("Slug glyph append skipped, resources not initialized");
        return false;
    }
    if (font->numVertices + SLUG_VERTS_PER_GLYPH > font->maxVertices)
    {
        AX_WARN("Slug glyph vertex batch full: vertices=%u capacity=%u", font->numVertices, font->maxVertices);
        return false;
    }

    const SlugGlyph* glyph = SlugEnsureGlyphIndex(font, faceIndex, glyphIndex);
    if (glyph->advance == 0.0f && glyph->glyphBandEntry == 0u) return true;

    SlugVertex* vertices = font->vertices;
    const f32 n = 0.70710678f;
    f32 invSize = 1.0f / Maxf32(size, 1.0e-6f);
    f32 clip[4];
    UIGetClipRect(clip);
    u32 batchIndex = SlugBeginBatch(font, clip);
    f32 pad = SLUG_BOUNDS_PAD_PX * invSize;
    f32 ex0 = glyph->x0 - pad, ey0 = glyph->y0 - pad;
    f32 ex1 = glyph->x1 + pad, ey1 = glyph->y1 + pad;
    f32 ox0 = pos.x + ex0 * size;
    f32 ox1 = pos.x + ex1 * size;
    f32 oy0 = pos.y - ey0 * size;
    f32 oy1 = pos.y - ey1 * size;
    struct { f32 ox, oy, ex, ey, nx, ny; } corners[4] = {
        { ox0, oy0, ex0, ey0, -n,  n },
        { ox1, oy0, ex1, ey0,  n,  n },
        { ox1, oy1, ex1, ey1,  n, -n },
        { ox0, oy1, ex0, ey1, -n, -n }
    };
    const u32 tri[6] = { 0u, 3u, 1u, 1u, 3u, 2u };
    for (u32 vi = 0; vi < 6u; vi++)
    {
        const u32 ci = tri[vi];
        SlugVertex* v = &vertices[font->numVertices++];
        SlugWriteVertex(v, corners[ci].ox, corners[ci].oy, corners[ci].ex, corners[ci].ey, corners[ci].nx, corners[ci].ny, glyph, color);
        v->z = 0.0f;
        v->jac[0] = invSize;
        v->jac[3] = invSize;
    }
    SlugEndBatch(font, batchIndex);
    return true;
}

u32 SlugGetFontFaceCount(SlugFont* font)
{
    if (!font || !font->ttfData) return 0u;
    return 1u + font->numFallbackFonts;
}

void* SlugGetFontFaceData(SlugFont* font, u32 faceIndex, u32* size)
{
    if (size) *size = 0u;
    if (!font) return NULL;
    if (faceIndex == 0u)
    {
        if (size) *size = font->ttfSize;
        return font->ttfData;
    }
    u32 fallbackIndex = faceIndex - 1u;
    if (fallbackIndex >= font->numFallbackFonts) return NULL;
    if (size) *size = font->fallbackFonts[fallbackIndex].ttfSize;
    return font->fallbackFonts[fallbackIndex].ttfData;
}

f32 SlugGetFontFaceEmScale(SlugFont* font, u32 faceIndex)
{
    if (!font) return 0.0f;
    if (faceIndex == 0u) return font->emScale;
    u32 fallbackIndex = faceIndex - 1u;
    if (fallbackIndex >= font->numFallbackFonts) return 0.0f;
    return font->fallbackFonts[fallbackIndex].emScale;
}

s32 SlugGetFontFaceCollectionIndex(SlugFont* font, u32 faceIndex)
{
    if (!font) return 0;
    if (faceIndex == 0u) return 0;
    u32 fallbackIndex = faceIndex - 1u;
    if (fallbackIndex >= font->numFallbackFonts) return 0;
    return font->fallbackFonts[fallbackIndex].fontIndex;
}

f32 SlugGetFontAscent(SlugFont* font)
{
    return font ? font->ascent : 0.0f;
}

f32 SlugGetFontDescent(SlugFont* font)
{
    return font ? font->descent : 0.0f;
}

float2 SlugCalcTextSizeN(SlugFont* font, const char* text, u32 bytes, f32 size)
{
    float2 result = {0.0f, 0.0f};
    if (!font) font = &g_SlugDemoFont;
    if (!text || bytes == 0u) return result;

    f32 lineWidth = 0.0f;
    f32 maxWidth = 0.0f;
    f32 lineHeight = Maxf32((font->ascent - font->descent) * size, size);
    result.y = lineHeight;

    if (SlugHasDevanagari(text, bytes) && SlugInitShape(font))
    {
        for (u32 first = 0u; first < bytes;)
        {
            u32 last = first;
            while (last < bytes && text[last] != '\n') last++;
            result.x = Maxf32(result.x, SlugShapeLine(font, text + first, last - first, NULL, NULL) * size);
            if (last < bytes) result.y += lineHeight;
            first = last + 1u;
        }
        return result;
    }

    char visual[SLUG_RTL_MAX * 3u];
    text = SlugVisualText(text, &bytes, visual, sizeof(visual));
    const char* at = text;
    const char* end = text + bytes;
    while (at < end)
    {
        u32 ch;
        int step = CodepointFromUtf8(&ch, at, end);
        at += step > 0 ? step : 1;
        if (ch == '\n')
        {
            maxWidth = Maxf32(maxWidth, lineWidth);
            lineWidth = 0.0f;
            result.y += lineHeight;
            continue;
        }
        const SlugGlyph* glyph = SlugEnsureGlyph(font, ch);
        lineWidth += glyph->advance * size;
    }

    result.x = Maxf32(maxWidth, lineWidth);
    return result;
}

float2 SlugCalcTextSize(SlugFont* font, const char* text, f32 size)
{
    if (!text) return (float2){0.0f, 0.0f};
    return SlugCalcTextSizeN(font, text, (u32)StringLength(text), size);
}

void SlugRender(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, const SDL_GPUDepthStencilTargetInfo* depthTarget, SlugFont* font, mat4x4 viewProj)
{
    SDL_GPUGraphicsPipeline* pipeline = depthTarget ? g_RenderState.slugDepthPipeline : g_RenderState.slugPipeline;
    if (!font->vertexBuffer || !font->curveBuffer || !font->bandBuffer || !pipeline)
    {
        AX_WARN("Slug render skipped, resources not initialized");
        return;
    }
    if (font->numVertices == 0u) return;
    if (font->numBatches > 0u)
    {
        bool hasDrawableBatch = false;
        for (u32 i = 0u; i < font->numBatches; i++)
        {
			hasDrawableBatch |= font->batches[i].vertexCount > 0u;
        }
        if (!hasDrawableBatch)
        {
            SlugClear(font);
            return;
        }
    }

    if (!SlugUploadGlyphBuffers(cmd, font))
    {
        AX_WARN("Slug render skipped, glyph buffers upload failed");
        return;
    }
    UpdateGPUBufferCycle(font->vertexBuffer, font->vertices, (size_t)font->numVertices * sizeof(SlugVertex), 0, true);

    // the depth variant draws into the scene textures which run at render scale,
    // the 2d variant draws over the swapchain at the window resolution
    f32 targetW = (f32)Maxu32(depthTarget ? g_WindowState.render_width : g_WindowState.prev_width, 1u);
    f32 targetH = (f32)Maxu32(depthTarget ? g_WindowState.render_height : g_WindowState.prev_height, 1u);

    SlugVertexParams params = {0};
    params.matrix = viewProj;
    params.viewport[0] = targetW;
    params.viewport[1] = targetH;

    SDL_GPUBuffer* storageBuffers[2] = { font->curveBuffer, font->bandBuffer };
    SDL_GPUBufferBinding vertexBinding = { font->vertexBuffer, 0 };
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, colorTarget, 1, depthTarget);
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_BindGPUVertexBuffers(pass, 0, &vertexBinding, 1);
    SDL_BindGPUFragmentStorageBuffers(pass, 0, storageBuffers, SDL_arraysize(storageBuffers));
    SDL_PushGPUVertexUniformData(cmd, 0, &params, sizeof(params));
    if (font->numBatches == 0u)
    {
        SDL_SetGPUScissor(pass, &(SDL_Rect){ 0, 0, (int)targetW, (int)targetH });
        SDL_DrawGPUPrimitives(pass, font->numVertices, 1, 0, 0);
    }
    for (u32 i = 0u; i < font->numBatches; i++)
    {
        const SlugBatch* batch = &font->batches[i];
        if (batch->vertexCount == 0u) continue;
        f32 dpi = depthTarget ? 1.0f : g_UIDpiScale; // 2d batches are clipped in ui units
        int x = (int)Maxf32(batch->clip[0] * dpi, 0.0f);
        int y = (int)Maxf32(batch->clip[1] * dpi, 0.0f);
        int x1 = (int)Minf32(Ceilf(batch->clip[2] * dpi), targetW);
        int y1 = (int)Minf32(Ceilf(batch->clip[3] * dpi), targetH);
        if (x1 <= x || y1 <= y) continue;
        SDL_SetGPUScissor(pass, &(SDL_Rect){ x, y, x1 - x, y1 - y });
        SDL_DrawGPUPrimitives(pass, batch->vertexCount, 1, batch->firstVertex, 0);
    }
    SDL_EndGPURenderPass(pass);
    SlugClear(font);
}

void SlugRender2D(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, SlugFont* font)
{
    f32 w = UIScreenW();
    f32 h = UIScreenH();
    mat4x4 screen = M44Identity();
    screen.r[0] = VecSetR(2.0f / w, 0.0f, 0.0f, 0.0f);
    screen.r[1] = VecSetR(0.0f, -2.0f / h, 0.0f, 0.0f);
    screen.r[2] = VecSetR(0.0f, 0.0f, 1.0f, 0.0f);
    screen.r[3] = VecSetR(-1.0f, 1.0f, 0.0f, 1.0f);
    SlugRender(cmd, colorTarget, NULL, font, screen);
}

bool SlugPrepare2D(SDL_GPUCommandBuffer* cmd, SlugFont* font)
{
    if (font == NULL) font = &g_SlugDemoFont;
    if (!font->vertexBuffer || !font->curveBuffer || !font->bandBuffer || !g_RenderState.slug2DPipeline)
    {
        AX_WARN("Slug render skipped, resources not initialized");
        return false;
    }
    if (font->numVertices == 0u) return false;

    if (!SlugUploadGlyphBuffers(cmd, font))
    {
        AX_WARN("Slug render skipped, glyph buffers upload failed");
        return false;
    }
    UpdateGPUBufferCycle(font->vertexBuffer, font->vertices, (size_t)font->numVertices * sizeof(SlugVertex), 0, true);
    return true;
}

void SlugBind2D(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, SlugFont* font)
{
    if (font == NULL) font = &g_SlugDemoFont;
    if (!pass || !font->vertexBuffer || !font->curveBuffer || !font->bandBuffer || !g_RenderState.slugPipeline) return;

    f32 w = UIScreenW();
    f32 h = UIScreenH();
    f32 physW = (f32)Maxu32(g_WindowState.prev_width, 1u); // coverage antialiasing works in physical pixels
    f32 physH = (f32)Maxu32(g_WindowState.prev_height, 1u);
    SlugVertexParams params = {0};
    params.matrix = M44Identity();
    params.matrix.r[0] = VecSetR(2.0f / w, 0.0f, 0.0f, 0.0f);
    params.matrix.r[1] = VecSetR(0.0f, -2.0f / h, 0.0f, 0.0f);
    params.matrix.r[2] = VecSetR(0.0f, 0.0f, 1.0f, 0.0f);
    params.matrix.r[3] = VecSetR(-1.0f, 1.0f, 0.0f, 1.0f);
    params.viewport[0] = physW;
    params.viewport[1] = physH;
    params.viewport[2] = 2.0f / w; // positions are ui units, so ndc per unit uses the ui size
    params.viewport[3] = 2.0f / h;

    SDL_GPUBuffer* storageBuffers[2] = { font->curveBuffer, font->bandBuffer };
    SDL_GPUBufferBinding vertexBinding = { font->vertexBuffer, 0 };
    SDL_BindGPUGraphicsPipeline(pass, g_RenderState.slug2DPipeline);
    SDL_BindGPUVertexBuffers(pass, 0, &vertexBinding, 1);
    SDL_BindGPUFragmentStorageBuffers(pass, 0, storageBuffers, SDL_arraysize(storageBuffers));
    SDL_PushGPUVertexUniformData(cmd, 0, &params, sizeof(params));
}

void SlugDraw2DBatches(SDL_GPURenderPass* pass, SlugFont* font, u32 firstBatch, u32 batchCount, bool clearRenderedBatches)
{
    if (font == NULL) font = &g_SlugDemoFont;
    if (!pass || font->numVertices == 0u || firstBatch >= font->numBatches || batchCount == 0u) return;

    f32 w = (f32)Maxu32(g_WindowState.prev_width, 1u);
    f32 h = (f32)Maxu32(g_WindowState.prev_height, 1u);
    f32 dpi = g_UIDpiScale; // batch clips are in ui units, scissors in swapchain pixels

    u32 endBatch = Minu32(firstBatch + batchCount, font->numBatches);
    for (u32 i = firstBatch; i < endBatch; i++)
    {
        SlugBatch* batch = &font->batches[i];
        if (batch->vertexCount == 0u) continue;
        int x = (int)Maxf32(batch->clip[0] * dpi, 0.0f);
        int y = (int)Maxf32(batch->clip[1] * dpi, 0.0f);
        int x1 = (int)Minf32(Ceilf(batch->clip[2] * dpi), w);
        int y1 = (int)Minf32(Ceilf(batch->clip[3] * dpi), h);
        if (x1 <= x || y1 <= y) continue;
        SDL_SetGPUScissor(pass, &(SDL_Rect){ x, y, x1 - x, y1 - y });
        SDL_DrawGPUPrimitives(pass, batch->vertexCount, 1, batch->firstVertex, 0);
        if (clearRenderedBatches) batch->vertexCount = 0u;
    }
}

void SlugRender2DBatches(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, SlugFont* font, u32 firstBatch, u32 batchCount, bool clearRenderedBatches)
{
    if (font == NULL) font = &g_SlugDemoFont;
    if (firstBatch >= font->numBatches || batchCount == 0u) return;
    if (!SlugPrepare2D(cmd, font)) return;

    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, colorTarget, 1, NULL);
    SlugBind2D(cmd, pass, font);
    SlugDraw2DBatches(pass, font, firstBatch, batchCount, clearRenderedBatches);
    SDL_EndGPURenderPass(pass);
}

SlugFont* SlugGetDemoFont(void)
{
    return &g_SlugDemoFont;
}

SlugFont* SlugGetWorldFont(void) { return &g_SlugDemo3DFont; }

void SlugInitDemo(void)
{
    // if (!SlugLoadFont(&g_SlugDemoFont, "Assets/Fonts/Quivira.otf")) AX_WARN("Slug demo font load failed");
    if (!SlugLoadFont(&g_SlugDemoFont, "Assets/Fonts/Inter_28pt-Regular.ttf")) AX_WARN("UI font load failed");
    // if (!SlugLoadFont(&g_SlugDemoFont, "Assets/Fonts/JetBrainsMono-Regular.ttf")) AX_WARN("Slug demo font load failed");
    if (!SlugCloneFont(&g_SlugDemo3DFont, &g_SlugDemoFont, "Slug3DDemoFont")) AX_WARN("Slug 3D demo font clone failed");
}

void SlugDestroyDemo(void)
{
    if (g_SlugShape) kbts_DestroyShapeContext(g_SlugShape);
    g_SlugShape = NULL;
    SlugDestroyFont(&g_SlugDemoFont);
    SlugDestroyFont(&g_SlugDemo3DFont);
}

void RenderSlugDemo(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, const SDL_GPUDepthStencilTargetInfo* depthTarget, mat4x4 viewProj)
{
    Quaternion rot = QFromAxisAngle(F3Up(), -MATH_PI * 0.5);
    // SlugAppendText3D(&g_SlugDemo3DFont, "Anılcan Gülkaya", (float3){ 0.0f, 16.0f, 0.0f }, rot, 0.35f, 0xFFFFFFFFu);
    // SlugAppendText3D(&g_SlugDemo3DFont, "Sane GPU Driven Game Engine", (float3){ 0.0f, 16.55f, 0.0f }, QIdentity(), 0.22f, 0xFFFFC060u);
    SlugRender(cmd, colorTarget, depthTarget, &g_SlugDemo3DFont, viewProj);
}
