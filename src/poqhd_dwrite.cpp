/*
 * PoqHD text by DirectWrite: the game's lines of text laid out in a real
 * font (its advances, kerning, the system's fallback fonts for characters
 * it has not) and their glyphs rasterised with grayscale antialiasing at
 * any position within a pixel. Render thread.
 */
#include <windows.h>
#include <dwrite_2.h>
#include <string.h>
#include "poqhd_dwrite.h"

extern "C" void poqhd_log(const char* fmt, ...);

#define MAX_FACES 32

static IDWriteFactory2* g_factory;
static IDWriteTextFormat* g_format;
static IDWriteFontFace* g_main;
static IDWriteFontFace* g_faces[MAX_FACES];
static int g_faces_n;

/* a font's index (kept from then on) */
static int dw_face(IDWriteFontFace* f)
{
    for (int i = 0; i < g_faces_n; i++)
        if (g_faces[i] == f)
            return i;

    if (g_faces_n == MAX_FACES)
        return -1;

    f->AddRef();
    g_faces[g_faces_n] = f;
    return g_faces_n++;
}

/* the font of a family nearest the weight */
static IDWriteFontFace* dw_family_face(const WCHAR* family, int weight)
{
    IDWriteFontCollection* fonts = NULL;
    IDWriteFontFamily* fam = NULL;
    IDWriteFont* font = NULL;
    IDWriteFontFace* face = NULL;
    UINT32 index = 0;
    BOOL exists = FALSE;

    if (SUCCEEDED(g_factory->GetSystemFontCollection(&fonts, FALSE)) &&
        SUCCEEDED(fonts->FindFamilyName(family, &index, &exists)) && exists &&
        SUCCEEDED(fonts->GetFontFamily(index, &fam)) &&
        SUCCEEDED(fam->GetFirstMatchingFont((DWRITE_FONT_WEIGHT)weight, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font)))
        font->CreateFontFace(&face);

    if (font)
        font->Release();

    if (fam)
        fam->Release();

    if (fonts)
        fonts->Release();

    return face;
}

static const WCHAR* g_init_family;
static int g_init_weight;

static BOOL CALLBACK dw_init_once(PINIT_ONCE, PVOID, PVOID*);

extern "C" BOOL poqhd_dw_init(const WCHAR* family, int weight)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;

    g_init_family = family;
    g_init_weight = weight;
    InitOnceExecuteOnce(&once, dw_init_once, NULL, NULL);
    return g_format != NULL;
}

static BOOL CALLBACK dw_init_once(PINIT_ONCE, PVOID, PVOID*)
{
    const WCHAR* family = g_init_family;
    int weight = g_init_weight;

    static const WCHAR* const fallback[] = { L"Microsoft YaHei", L"SimSun" };
    const WCHAR* use = family;

    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory2), (IUnknown**)&g_factory)))
    {
        poqhd_log("dwrite: no DirectWrite (IDWriteFactory2)\n");
        return TRUE;    /* tried (g_format: whether it is there) */
    }

    g_main = dw_family_face(use, weight);

    for (int i = 0; !g_main && i < 2; i++)
        g_main = dw_family_face(use = fallback[i], weight);

    if (!g_main || FAILED(g_factory->CreateTextFormat(use, NULL, (DWRITE_FONT_WEIGHT)weight, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, 16.0f, L"zh-cn", &g_format)))
    {
        poqhd_log("dwrite: font %ls not found\n", family);
        return TRUE;    /* tried (g_format: whether it is there) */
    }

    g_format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    dw_face(g_main);
    poqhd_log("dwrite: text in %ls, weight %d\n", use, weight);
    return TRUE;
}

/* the glyphs a layout draws: where they are, which characters they are of */
class GlyphSink : public IDWriteTextRenderer
{
public:
    POQHD_DW_GLYPH* out;
    int max, n;
    float* char_x;
    int chars;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** p) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) || riid == __uuidof(IDWriteTextRenderer))
        {
            *p = this;
            return S_OK;
        }

        *p = NULL;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    /* placed as laid out, in fractions of a pixel */
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* off) override
    {
        *off = TRUE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) override
    {
        static const DWRITE_MATRIX one = { 1, 0, 0, 1, 0, 0 };
        *m = one;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* p) override
    {
        *p = 1;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT bx, FLOAT by, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* run,
        const DWRITE_GLYPH_RUN_DESCRIPTION* desc, IUnknown*) override
    {
        int face = dw_face(run->fontFace);
        float x = bx;

        /* where its characters start: at their cluster's first glyph */
        for (UINT32 c = 0; c < desc->stringLength && (int)(desc->textPosition + c) < chars; c++)
        {
            float cx = bx;

            for (UINT32 j = 0; j < desc->clusterMap[c]; j++)
                cx += run->glyphAdvances[j];

            char_x[desc->textPosition + c] = cx;
        }

        for (UINT32 j = 0; j < run->glyphCount; j++)
        {
            /* the character: the last whose cluster starts at or before it */
            UINT32 k = 0;

            for (UINT32 c = 0; c < desc->stringLength; c++)
                if (desc->clusterMap[c] <= j)
                    k = c;

            if (face >= 0 && n < max)
            {
                POQHD_DW_GLYPH* g = &out[n++];

                g->face = face;
                g->gid = run->glyphIndices[j];
                g->ch = (int)(desc->textPosition + k);
                g->x = x + (run->glyphOffsets ? run->glyphOffsets[j].advanceOffset : 0);
                g->y = run->glyphOffsets ? run->glyphOffsets[j].ascenderOffset : 0;
            }

            x += run->glyphAdvances[j];
        }

        (void)by;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }
};

extern "C" int poqhd_dw_layout(const WCHAR* text, int n, float em, POQHD_DW_GLYPH* out, int max, float* char_x)
{
    IDWriteTextLayout* layout = NULL;

    if (!g_format || n <= 0 || em <= 0 ||
        FAILED(g_factory->CreateTextLayout(text, (UINT32)n, g_format, 1e6f, 1e4f, &layout)))
        return -1;

    DWRITE_TEXT_RANGE all = { 0, (UINT32)n };
    GlyphSink sink;
    DWRITE_TEXT_METRICS m;

    layout->SetFontSize(em, all);
    sink.out = out;
    sink.max = max;
    sink.n = 0;
    sink.char_x = char_x;
    sink.chars = n;

    for (int i = 0; i <= n; i++)
        char_x[i] = -1;

    HRESULT hr = layout->Draw(NULL, &sink, 0, 0);

    char_x[n] = SUCCEEDED(layout->GetMetrics(&m)) ? m.widthIncludingTrailingWhitespace : 0;
    layout->Release();

    if (FAILED(hr))
        return -1;

    /* a character no glyph starts at (within a cluster): where the one before it does */
    for (int i = 0; i < n; i++)
        if (char_x[i] < 0)
            char_x[i] = i ? char_x[i - 1] : 0;

    return sink.n;
}

extern "C" BOOL poqhd_dw_raster(int face, int gid, float em, float phase, BYTE* buf, int size, int* w, int* h, int* left, int* top)
{
    if (face < 0 || face >= g_faces_n || em <= 0)
        return FALSE;

    UINT16 index = (UINT16)gid;
    FLOAT advance = 0;
    DWRITE_GLYPH_OFFSET offset = { 0, 0 };
    DWRITE_GLYPH_RUN run;
    IDWriteGlyphRunAnalysis* a = NULL;
    RECT b;

    memset(&run, 0, sizeof(run));
    run.fontFace = g_faces[face];
    run.fontEmSize = em;
    run.glyphCount = 1;
    run.glyphIndices = &index;
    run.glyphAdvances = &advance;
    run.glyphOffsets = &offset;

    if (FAILED(g_factory->CreateGlyphRunAnalysis(&run, NULL, DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, DWRITE_MEASURING_MODE_NATURAL,
        DWRITE_GRID_FIT_MODE_DEFAULT, DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE, phase, 0, &a)))
        return FALSE;

    BOOL ok = SUCCEEDED(a->GetAlphaTextureBounds(DWRITE_TEXTURE_ALIASED_1x1, &b));

    *w = ok ? b.right - b.left : 0;
    *h = ok ? b.bottom - b.top : 0;
    *left = b.left;
    *top = b.top;

    if (ok && *w > 0 && *h > 0)
        ok = *w * *h <= size && SUCCEEDED(a->CreateAlphaTexture(DWRITE_TEXTURE_ALIASED_1x1, &b, buf, (UINT32)size));
    else
        *w = *h = 0;

    a->Release();
    return ok;
}

/* a character's ink in the main font, per em: its top and bottom above the baseline */
static BOOL dw_ink(UINT32 cp, float* top, float* bottom)
{
    UINT16 gid = 0;
    DWRITE_GLYPH_METRICS gm;
    DWRITE_FONT_METRICS fm;

    if (!g_main || FAILED(g_main->GetGlyphIndices(&cp, 1, &gid)) || !gid || FAILED(g_main->GetDesignGlyphMetrics(&gid, 1, &gm, FALSE)))
        return FALSE;

    g_main->GetMetrics(&fm);
    *top = ((float)gm.verticalOriginY - gm.topSideBearing) / fm.designUnitsPerEm;
    *bottom = ((float)gm.verticalOriginY - ((float)gm.advanceHeight - gm.bottomSideBearing)) / fm.designUnitsPerEm;
    return *top > *bottom;
}

extern "C" BOOL poqhd_dw_ref(const WCHAR* body, float* ink_h, float* ink_mid)
{
    float t = -1e9f, b = 1e9f;

    /* the CJK characters' ink together */
    for (int k = 0; body[k]; k++)
    {
        float ct, cb;

        if (dw_ink(body[k], &ct, &cb))
        {
            t = t > ct ? t : ct;
            b = b < cb ? b : cb;
        }
    }

    if (t <= b)
        return FALSE;

    *ink_h = t - b;
    *ink_mid = (t + b) / 2;
    return TRUE;
}

extern "C" BOOL poqhd_dw_line(float* ascent, float* descent)
{
    DWRITE_FONT_METRICS fm;

    if (!g_main)
        return FALSE;

    g_main->GetMetrics(&fm);
    *ascent = (float)fm.ascent / fm.designUnitsPerEm;
    *descent = (float)fm.descent / fm.designUnitsPerEm;
    return TRUE;
}

extern "C" float poqhd_dw_advance(int ch, float em)
{
    UINT32 cp = (UINT32)ch;
    UINT16 gid = 0;
    DWRITE_GLYPH_METRICS gm;
    DWRITE_FONT_METRICS fm;

    if (!g_main || FAILED(g_main->GetGlyphIndices(&cp, 1, &gid)) || !gid || FAILED(g_main->GetDesignGlyphMetrics(&gid, 1, &gm, FALSE)))
        return -1;

    g_main->GetMetrics(&fm);
    return (float)gm.advanceWidth * em / fm.designUnitsPerEm;
}
