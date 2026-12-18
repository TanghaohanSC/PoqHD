#include "draw/font.hpp"

#include "base/com.hpp"
#include "base/config.hpp"
#include "base/log.hpp"
#include "base/text.hpp"

#include <dwrite_3.h>

#include <algorithm>
#include <filesystem>

namespace draw::font
{

namespace
{

com_ptr<IDWriteFactory5> g_factory;
com_ptr<IDWriteTextFormat> g_format;
com_ptr<IDWriteFontFace> g_font;                    /* the text's, as opened (the game's thread measures with it too) */
std::vector<com_ptr<IDWriteFontFace>> g_faces;      /* those layouts drew with (the render thread's) */

int face_index(IDWriteFontFace* face)
{
    auto at = std::ranges::find(g_faces, face, [](const auto& f) { return f.get(); });

    if (at == g_faces.end())
        at = g_faces.emplace(at, face);

    return static_cast<int>(at - g_faces.begin());
}

/*
 * The fonts PoqHD brings (PoqHD\fonts), a collection of their own: they are
 * not installed. GDI has them for this process too, where the input method's
 * window is given the text's font by its name. Null: none there.
 */
com_ptr<IDWriteFontCollection1> brought()
{
    com_ptr<IDWriteFontSetBuilder1> builder;
    com_ptr<IDWriteFontSet> set;
    com_ptr<IDWriteFontCollection1> fonts;
    std::error_code error;
    int files = 0;

    if (FAILED(g_factory->CreateFontSetBuilder(builder.put())))
        return nullptr;

    for (const auto& f : std::filesystem::directory_iterator(g_config.game / L"PoqHD" / L"fonts", error))
    {
        com_ptr<IDWriteFontFile> file;

        /* a file that is not a font is not added */
        if (FAILED(g_factory->CreateFontFileReference(f.path().c_str(), nullptr, file.put())) || FAILED(builder->AddFontFile(file.get())))
            continue;

        AddFontResourceExW(f.path().c_str(), FR_PRIVATE, nullptr);
        files++;
    }

    if (files && SUCCEEDED(builder->CreateFontSet(set.put())))
        g_factory->CreateFontCollectionFromFontSet(set.get(), fonts.put());

    return fonts;
}

/* the font of a family in a collection nearest the weight */
com_ptr<IDWriteFontFace> family_face(IDWriteFontCollection* fonts, const wchar_t* family, DWRITE_FONT_WEIGHT weight)
{
    com_ptr<IDWriteFontFamily> found;
    com_ptr<IDWriteFont> font;
    com_ptr<IDWriteFontFace> face;
    UINT32 index = 0;
    BOOL exists = FALSE;

    if (fonts &&
        SUCCEEDED(fonts->FindFamilyName(family, &index, &exists)) && exists &&
        SUCCEEDED(fonts->GetFontFamily(index, found.put())) &&
        SUCCEEDED(found->GetFirstMatchingFont(weight, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, font.put())))
        font->CreateFontFace(face.put());

    return face;
}

DWRITE_FONT_METRICS design()
{
    DWRITE_FONT_METRICS m;

    g_font->GetMetrics(&m);
    return m;
}

/* a character's glyph in the text's font, in design units; false: it has none */
bool glyph_metrics(wchar_t ch, DWRITE_GLYPH_METRICS* m)
{
    UINT32 code = ch;
    UINT16 gid = 0;

    return ready() && SUCCEEDED(g_font->GetGlyphIndices(&code, 1, &gid)) && gid &&
        SUCCEEDED(g_font->GetDesignGlyphMetrics(&gid, 1, m, FALSE));
}

/* what a character's glyph is set without, before and after its ink (of an em) */
struct Sides
{
    float before = 0, after = 0;
};

/* a mark set on a whole em, tight: all of its empty sides but a sixteenth of an em each */
Sides cut_from(wchar_t ch, const DWRITE_GLYPH_METRICS& m, Marks marks)
{
    constexpr float kept = 1.0f / 16;
    const float em = design().designUnitsPerEm;
    WORD type = 0;

    if (marks != Marks::tight || m.advanceWidth < em || !GetStringTypeW(CT_CTYPE1, &ch, 1, &type) || !(type & C1_PUNCT))
        return {};

    return { std::max(m.leftSideBearing / em - kept, 0.0f), std::max(m.rightSideBearing / em - kept, 0.0f) };
}

/* the glyphs a layout draws: where they are, which characters they are of (used on the stack: not counted) */
class Collector final : public IDWriteTextRenderer
{
public:
    explicit Collector(Line& out) : line(out) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        bool known = id == __uuidof(IUnknown) || id == __uuidof(IDWritePixelSnapping) || id == __uuidof(IDWriteTextRenderer);

        *out = known ? this : nullptr;
        return known ? S_OK : E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    /* placed as laid out, in fractions of a pixel */
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* disabled) override
    {
        *disabled = TRUE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) override
    {
        *m = { 1, 0, 0, 1, 0, 0 };
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* pixels) override
    {
        *pixels = 1;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT origin, FLOAT, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* run,
        const DWRITE_GLYPH_RUN_DESCRIPTION* text, IUnknown*) override
    {
        int face = face_index(run->fontFace);
        float x = origin;
        UINT32 next = 0;        /* the first character that starts later */

        for (UINT32 j = 0; j < run->glyphCount; j++)
        {
            /* the characters whose clusters start at this glyph start here; the glyph is the last one's */
            for (; next < text->stringLength && text->clusterMap[next] <= j; next++)
                line.starts[text->textPosition + next] = x;

            DWRITE_GLYPH_OFFSET offset = run->glyphOffsets ? run->glyphOffsets[j] : DWRITE_GLYPH_OFFSET{};

            line.glyphs.push_back({ face, run->glyphIndices[j], static_cast<int>(text->textPosition + next) - 1, x + offset.advanceOffset,
                offset.ascenderOffset });
            x += run->glyphAdvances[j];
        }

        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }

private:
    Line& line;
};

}

bool open()
{
    HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory5), g_factory.put_unknown());

    if (FAILED(hr))
    {
        log_line("font: DirectWrite failed ({:08X})", static_cast<unsigned>(hr));
        return false;
    }

    auto weight = static_cast<DWRITE_FONT_WEIGHT>(g_config.text_weight);
    com_ptr<IDWriteFontCollection1> own = brought(), windows;

    g_factory->GetSystemFontCollection(FALSE, windows.put(), FALSE);

    /* the settings' font, else the one PoqHD brings, else Windows' own; each among PoqHD's files first */
    for (const wchar_t* family : { g_config.text_font.c_str(), default_family, L"Microsoft YaHei", L"SimSun" })
        for (IDWriteFontCollection* fonts : { own.get(), windows.get() })
        {
            auto face = family_face(fonts, family, weight);

            if (!face || FAILED(g_factory->CreateTextFormat(family, fonts, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 16,
                    L"zh-cn", g_format.put())))
                continue;

            g_format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            g_font = std::move(face);
            log_line("font: {}{}, weight {}", utf8(family), fonts == windows.get() ? "" : " (PoqHD\\fonts)", g_config.text_weight);
            return true;
        }

    log_line("font: {} not found", utf8(g_config.text_font));
    return false;
}

bool ready()
{
    return g_font != nullptr;
}

Metrics metrics()
{
    DWRITE_FONT_METRICS m = design();

    return { static_cast<float>(m.ascent) / m.designUnitsPerEm, static_cast<float>(m.descent) / m.designUnitsPerEm };
}

float ink_height(std::wstring_view characters)
{
    float top = -1e9f, bottom = 1e9f;       /* above the baseline */

    for (wchar_t ch : characters)
    {
        DWRITE_GLYPH_METRICS m;

        if (!glyph_metrics(ch, &m))
            continue;

        top = std::max(top, static_cast<float>(m.verticalOriginY - m.topSideBearing));
        bottom = std::min(bottom, static_cast<float>(m.verticalOriginY - static_cast<int>(m.advanceHeight) + m.bottomSideBearing));
    }

    return top > bottom ? (top - bottom) / design().designUnitsPerEm : 0;
}

float advance(wchar_t ch, float em, Marks marks)
{
    DWRITE_GLYPH_METRICS m;

    if (!glyph_metrics(ch, &m))
        return -1;

    const Sides cut = cut_from(ch, m, marks);

    return (static_cast<float>(m.advanceWidth) / design().designUnitsPerEm - cut.before - cut.after) * em;
}

Line layout(std::wstring_view text, float em, Marks marks)
{
    com_ptr<IDWriteTextLayout> layout;
    DWRITE_TEXT_METRICS m = {};
    Line line;

    if (text.empty() || em <= 0 ||
        FAILED(g_factory->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), g_format.get(), 1e6f, 1e4f, layout.put())))
        return line;

    constexpr float unknown = -1;

    line.starts.assign(text.size() + 1, unknown);
    layout->SetFontSize(em, { 0, static_cast<UINT32>(text.size()) });

    /* the marks as advance() measures them */
    if (const auto spaced = marks == Marks::tight ? layout.try_query<IDWriteTextLayout1>() : nullptr)
        for (UINT32 i = 0; i < text.size(); i++)
            if (DWRITE_GLYPH_METRICS m; glyph_metrics(text[i], &m))
                if (const Sides cut = cut_from(text[i], m, marks); cut.before > 0 || cut.after > 0)
                    spaced->SetCharacterSpacing(-cut.before * em, -cut.after * em, 0, { i, 1 });

    Collector collector(line);

    if (FAILED(layout->Draw(nullptr, &collector, 0, 0)) || FAILED(layout->GetMetrics(&m)))
        return {};

    /* a character no glyph starts at (one drawn by another's): where the one before it does */
    for (float last = 0; float& start : line.starts)
        last = start = start == unknown ? last : start;

    line.starts.back() = m.widthIncludingTrailingWhitespace;
    return line;
}

Ink raster(int face, std::uint16_t gid, float em, float phase)
{
    constexpr FLOAT advance = 0;
    constexpr DWRITE_GLYPH_OFFSET offset = {};
    DWRITE_GLYPH_RUN run = {};

    run.fontFace = g_faces[face].get();
    run.fontEmSize = em;
    run.glyphCount = 1;
    run.glyphIndices = &gid;
    run.glyphAdvances = &advance;
    run.glyphOffsets = &offset;

    com_ptr<IDWriteGlyphRunAnalysis> analysis;
    RECT box = {};

    if (FAILED(g_factory->CreateGlyphRunAnalysis(&run, nullptr, DWRITE_RENDERING_MODE1_NATURAL_SYMMETRIC, DWRITE_MEASURING_MODE_NATURAL,
            DWRITE_GRID_FIT_MODE_DEFAULT, DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE, phase, 0, analysis.put())) ||
        FAILED(analysis->GetAlphaTextureBounds(DWRITE_TEXTURE_ALIASED_1x1, &box)) || IsRectEmpty(&box))
        return {};

    Ink ink = { static_cast<int>(box.right - box.left), static_cast<int>(box.bottom - box.top), static_cast<int>(box.left),
        static_cast<int>(box.top), {} };

    ink.coverage.resize(static_cast<std::size_t>(ink.w) * ink.h);

    if (FAILED(analysis->CreateAlphaTexture(DWRITE_TEXTURE_ALIASED_1x1, &box, ink.coverage.data(), static_cast<UINT32>(ink.coverage.size()))))
        return {};

    return ink;
}

}
