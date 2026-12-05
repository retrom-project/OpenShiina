#include "WebFonts.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SFNT_NAMES_H
#include FT_SYNTHESIS_H

#include "text/Text.h"
#include "text/Unicode.h"

namespace openshiina::web {

using scripting::ScnGlyph;

namespace {

constexpr float kStandInAscent = 0.859f;
constexpr float kStandInAverageWidth = 0.5f;

FT_Library FtLib(void* p) { return static_cast<FT_Library>(p); }

bool IsWhitespaceCodepoint(uint32_t ch)
{
    return ch == 0x09 || ch == 0x0A || ch == 0x0B || ch == 0x0C || ch == 0x0D || ch == 0x20 || ch == 0xA0 || ch == 0x1680
           || (ch >= 0x2000 && ch <= 0x200A) || ch == 0x202F || ch == 0x205F || ch == 0x3000;
}

std::vector<std::string> ExtractFamilyNames(FT_Face face)
{
    std::vector<std::string> names;
    auto add = [&](std::string name) {
        if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end())
            names.push_back(std::move(name));
    };
    if (face->family_name)
        add(face->family_name);
    FT_UInt count = FT_Get_Sfnt_Name_Count(face);
    for (FT_UInt k = 0; k < count; ++k)
    {
        FT_SfntName name;
        if (FT_Get_Sfnt_Name(face, k, &name) != 0 || (name.name_id != 1 && name.name_id != 16))
            continue;
        std::string utf8;
        if (name.platform_id == 0 || name.platform_id == 3)
        {
            std::u32string text;
            for (FT_UInt i = 0; i + 1 < name.string_len; i += 2)
            {
                char32_t c = char32_t((name.string[i] << 8) | name.string[i + 1]);
                if (c >= 0xD800 && c < 0xDC00 && i + 3 < name.string_len)
                {
                    char32_t low = char32_t((name.string[i + 2] << 8) | name.string[i + 3]);
                    if (low >= 0xDC00 && low < 0xE000)
                    {
                        c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                        i += 2;
                    }
                }
                text.push_back(c);
            }
            utf8 = Text::CodePointsToUtf8(text);
        }
        else if (name.platform_id == 1 && name.encoding_id == 0)
        {
            for (FT_UInt i = 0; i < name.string_len; ++i)
                if (name.string[i] < 0x80)
                    utf8.push_back(char(name.string[i]));
        }
        add(std::move(utf8));
    }
    return names;
}

} // namespace

struct WebFonts::Face
{
    FT_Face Ft = nullptr;
    std::vector<std::string> Families;
    std::shared_ptr<std::vector<uint8_t>> Bytes;
};

struct WebFonts::Font
{
    Face* Own = nullptr;
    float Size = 16.0f;
    float ScaleX = 1.0f;
    bool Bold = false;
    bool Italic = false;
    int Ascent = 14;
    int Descent = 2;
    std::map<int, ScnGlyph> Glyphs;
};

WebFonts::WebFonts()
{
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib) == 0)
        m_library = lib;
    os_font_request sys{};
    sys.height = 16;
    sys.weight = 700;
    sys.face = "System";
    m_system = Make(sys);
}

WebFonts::~WebFonts()
{
    for (auto* list : {&m_overlayFaces, &m_systemFaces, &m_memoryFaces})
        for (auto& face : *list)
            if (face->Ft)
                FT_Done_Face(face->Ft);
    if (m_library)
        FT_Done_FreeType(FtLib(m_library));
}

int32_t WebFonts::LoadFacesInto(const uint8_t* data, size_t length, std::vector<std::unique_ptr<Face>>& target, int32_t maxFaces)
{
    if (!m_library || !data || length == 0 || maxFaces <= 0)
        return 0;
    auto shared = std::make_shared<std::vector<uint8_t>>(data, data + length);
    int32_t added = 0;
    for (FT_Long index = 0; index < maxFaces; ++index)
    {
        auto face = std::make_unique<Face>();
        face->Bytes = shared;
        if (FT_New_Memory_Face(FtLib(m_library), face->Bytes->data(), FT_Long(face->Bytes->size()), index, &face->Ft) != 0)
            break;
        face->Families = ExtractFamilyNames(face->Ft);
        FT_Long total = face->Ft->num_faces;
        target.push_back(std::move(face));
        ++added;
        if (index + 1 >= total)
            break;
    }
    return added;
}

bool WebFonts::LoadOverlayFont(const uint8_t* data, size_t length)
{
    if (LoadFacesInto(data, length, m_overlayFaces, 16) <= 0)
        return false;
    ClearGlyphCache();
    return true;
}

bool WebFonts::LoadSystemFont(const uint8_t* data, size_t length)
{
    if (LoadFacesInto(data, length, m_systemFaces, 16) <= 0)
        return false;
    ClearGlyphCache();
    return true;
}

void WebFonts::ClearGlyphCache()
{
    if (m_system)
        m_system->Glyphs.clear();
    for (auto& [_, f] : m_fonts)
        if (f)
            f->Glyphs.clear();
}

WebFonts::GlyphSource WebFonts::ProbeChar(uint32_t ch, int32_t sizePx)
{
    os_font_request req{};
    req.height = sizePx > 0 ? sizePx : 16;
    req.weight = 400;
    req.face = "System";
    auto f = Make(req);
    GlyphSource src = GlyphSource::None;
    (void)RenderChar(*f, ch, false, ch > 0xFF ? 0x8140 : int(ch), &src);
    return src;
}

std::unique_ptr<WebFonts::Font> WebFonts::Make(const os_font_request& r)
{
    auto font = std::make_unique<Font>();
    font->Bold = r.weight >= 600;
    font->Italic = r.italic != 0;
    std::string family = r.face ? r.face : "";
    while (!family.empty() && family.back() == ' ')
        family.pop_back();
    while (!family.empty() && family.front() == ' ')
        family.erase(family.begin());

    for (auto& face : m_memoryFaces)
        for (const auto& name : face->Families)
            if (Text::EqualsIgnoreCase(name, family))
                font->Own = face.get();

    if (font->Own)
    {
        FT_Face ft = font->Own->Ft;
        float units = float(std::max<FT_UShort>(1, ft->units_per_EM));
        float cell = float(std::max<FT_Short>(1, FT_Short(ft->ascender - ft->descender)));
        font->Size = r.height > 0 ? (r.height * units / cell) : (r.height < 0 ? float(-r.height) : 16.0f);
        if (r.width > 0)
            font->ScaleX = r.width / (font->Size * kStandInAverageWidth);
        font->Ascent = int(std::lround(ft->ascender * font->Size / units));
        font->Descent = int(std::lround(-ft->descender * font->Size / units));
        return font;
    }

    float em = r.height > 0 ? float(r.height) : (r.height < 0 ? float(-r.height) : 16.0f);
    font->Size = em;
    if (r.width > 0)
        font->ScaleX = r.width / (em * kStandInAverageWidth);
    font->Ascent = int(std::lround(em * kStandInAscent));
    font->Descent = int(std::lround(em)) - font->Ascent;
    return font;
}

int32_t WebFonts::CreateFont(const os_font_request& req)
{
    int32_t id = m_next++;
    m_fonts[id] = Make(req);
    return id;
}

void WebFonts::DeleteFont(int32_t font) { m_fonts.erase(font); }

WebFonts::Font& WebFonts::Get(int32_t font)
{
    auto it = font != 0 ? m_fonts.find(font) : m_fonts.end();
    return it != m_fonts.end() ? *it->second : *m_system;
}

int32_t WebFonts::AddMemoryFonts(const uint8_t* data, int32_t size)
{
    if (size <= 0)
        return 0;
    int32_t added = LoadFacesInto(data, size_t(size), m_memoryFaces, 64);
    if (added > 0)
        ClearGlyphCache();
    return added;
}

void WebFonts::SetGaiji(int32_t count, const int32_t* codes, const char* const* texts)
{
    m_gaiji.clear();
    if (codes && texts)
    {
        for (int32_t i = 0; i < count; ++i)
            m_gaiji[codes[i]] = texts[i] ? texts[i] : "";
    }
    ClearGlyphCache();
}

int WebFonts::Advance(Font& f, int code) const
{
    return int(std::lround(f.Size * (code > 0xFF ? 1.0f : kStandInAverageWidth) * f.ScaleX));
}

void WebFonts::TextExtent(int32_t font, const uint8_t* text, int32_t length, int32_t& width, int32_t& height)
{
    Font& f = Get(font);
    int w = 0;
    const bool utf8Mode = Text::GetActiveEncoding() == Text::Encoding::Utf8;
    for (int32_t i = 0; i < length; ++i)
    {
        int code = text[i];
        if (utf8Mode && code >= 0x80)
        {
            size_t step = Text::CharByteLength(text + i, size_t(length - i), Text::Encoding::Utf8);
            if (step > 1 && i + int32_t(step) <= length)
            {
                auto cps = Text::Utf8ToCodePoints(std::string_view(reinterpret_cast<const char*>(text + i), step));
                code = cps.empty() ? '?' : int(cps.front());
                i += int32_t(step) - 1;
            }
        }
        else if (Text::IsLeadByte(uint8_t(code)) && i + 1 < length)
        {
            code = (code << 8) | text[++i];
        }
        bool gaiji = m_gaiji.count(code) != 0;
        if (f.Own || gaiji)
        {
            os_glyph g{};
            Glyph(font, code, g, nullptr, 0);
            w += g.cell_inc_x;
        }
        else
        {
            w += Advance(f, code);
        }
    }
    width = w;
    height = f.Ascent + f.Descent;
}

int32_t WebFonts::Ascent(int32_t font) { return Get(font).Ascent; }

int32_t WebFonts::Glyph(int32_t font, int32_t code, os_glyph& out, uint8_t* bits, int32_t bitsSize)
{
    Font& f = Get(font);
    auto it = f.Glyphs.find(code);
    if (it == f.Glyphs.end())
    {
        ScnGlyph rendered;
        auto git = m_gaiji.find(code);
        if (git != m_gaiji.end())
        {
            std::vector<ScnGlyph> letters;
            for (char32_t c : Text::Utf8ToCodePoints(git->second))
                letters.push_back(RenderChar(f, uint32_t(c), true, code));
            rendered = letters.size() == 1 ? std::move(letters[0]) : ScnGlyph::Compose(letters);
        }
        else
        {
            rendered = RenderCode(f, code);
        }
        it = f.Glyphs.emplace(code, std::move(rendered)).first;
    }
    const ScnGlyph& g = it->second;
    out.black_box_x = g.BlackBoxX;
    out.black_box_y = g.BlackBoxY;
    out.origin_x = g.OriginX;
    out.origin_y = g.OriginY;
    out.cell_inc_x = g.CellIncX;
    out.cell_inc_y = g.CellIncY;
    out.pitch = g.Pitch;
    int32_t need = int32_t(g.Bits.size());
    if (bits && bitsSize >= need && need > 0)
        std::memcpy(bits, g.Bits.data(), size_t(need));
    return need;
}

ScnGlyph WebFonts::RenderCode(Font& f, int code)
{
    char32_t cp = Text::DecodeCharCode(code);
    return RenderChar(f, uint32_t(cp), f.Own != nullptr, code);
}

ScnGlyph WebFonts::RenderChar(Font& f, uint32_t ch, bool proportional, int code, GlyphSource* sourceOut)
{
    if (sourceOut)
        *sourceOut = GlyphSource::None;

    struct CandidateFace
    {
        FT_Face Ft;
        GlyphSource Source;
    };
    std::vector<CandidateFace> candidates;
    candidates.reserve(1 + m_overlayFaces.size() + m_systemFaces.size());
    if (f.Own && f.Own->Ft)
        candidates.push_back({f.Own->Ft, GlyphSource::Memory});
    for (const auto& ov : m_overlayFaces)
        if (ov && ov->Ft)
            candidates.push_back({ov->Ft, GlyphSource::Overlay});
    for (const auto& sys : m_systemFaces)
        if (sys && sys->Ft)
            candidates.push_back({sys->Ft, GlyphSource::System});

    const int cell = proportional ? 0 : Advance(f, code);
    const bool isSpace = IsWhitespaceCodepoint(ch);
    std::optional<int> blankAdvance;
    GlyphSource blankSource = GlyphSource::None;

    for (const auto& cand : candidates)
    {
        FT_Face face = cand.Ft;
        FT_UInt index = FT_Get_Char_Index(face, ch);
        if (index == 0)
            continue;

        FT_Set_Pixel_Sizes(face, 0, FT_UInt(std::max(1L, std::lround(f.Size))));
        FT_Matrix matrix{
            FT_Fixed(f.ScaleX * 0x10000),
            (f.Italic && !(face->style_flags & FT_STYLE_FLAG_ITALIC)) ? FT_Fixed(0x3333) : 0,
            0,
            0x10000,
        };
        FT_Set_Transform(face, &matrix, nullptr);
        if (FT_Load_Glyph(face, index, FT_LOAD_NO_BITMAP | FT_LOAD_TARGET_NORMAL) != 0)
            if (FT_Load_Glyph(face, index, FT_LOAD_TARGET_NORMAL) != 0)
                continue;
        if (f.Bold && !(face->style_flags & FT_STYLE_FLAG_BOLD))
            FT_GlyphSlot_Embolden(face->glyph);
        int ownAdvance = int(std::lround(face->glyph->advance.x / 64.0));
        int advance = proportional ? ownAdvance : cell;
        if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0)
            continue;

        const FT_Bitmap& bitmap = face->glyph->bitmap;
        int width = int(bitmap.width), height = int(bitmap.rows);
        int x0 = width, x1 = -1, y0 = height, y1 = -1;
        auto sampleAlpha = [&](int x, int y) -> uint8_t {
            if (bitmap.pixel_mode == FT_PIXEL_MODE_MONO)
            {
                const uint8_t* row = bitmap.buffer + y * std::abs(bitmap.pitch);
                return (row[x >> 3] & (0x80 >> (x & 7))) ? 255 : 0;
            }
            return bitmap.buffer[y * std::abs(bitmap.pitch) + x];
        };
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                if (sampleAlpha(x, y) != 0)
                {
                    x0 = std::min(x0, x);
                    x1 = std::max(x1, x);
                    y0 = std::min(y0, y);
                    y1 = std::max(y1, y);
                }
        if (x1 < 0)
        {
            if (isSpace)
            {
                if (sourceOut)
                    *sourceOut = cand.Source;
                return ScnGlyph::Blank(advance);
            }
            // Non-whitespace codepoint rendered empty (e.g. stub glyph in a subsetted overlay font):
            // continue trying fallback faces before accepting blank.
            if (!blankAdvance)
            {
                blankAdvance = advance;
                blankSource = cand.Source;
            }
            continue;
        }

        ScnGlyph glyph;
        glyph.BlackBoxX = x1 - x0 + 1;
        glyph.BlackBoxY = y1 - y0 + 1;
        glyph.Pitch = (glyph.BlackBoxX + 3) & ~3;
        glyph.Bits.assign(size_t(glyph.Pitch) * size_t(glyph.BlackBoxY), 0);
        for (int y = 0; y < glyph.BlackBoxY; ++y)
            for (int x = 0; x < glyph.BlackBoxX; ++x)
                glyph.Bits[size_t(y * glyph.Pitch + x)] =
                    uint8_t((sampleAlpha(x0 + x, y0 + y) * 64 + 127) / 255);
        glyph.OriginX = face->glyph->bitmap_left + x0 + (proportional ? 0 : (cell - ownAdvance) / 2);
        glyph.OriginY = face->glyph->bitmap_top - y0;
        glyph.CellIncX = int16_t(advance);
        glyph.CellIncY = 0;
        if (sourceOut)
            *sourceOut = cand.Source;
        return glyph;
    }

    if (blankAdvance)
    {
        if (sourceOut)
            *sourceOut = blankSource;
        return ScnGlyph::Blank(*blankAdvance);
    }
    return ScnGlyph::Blank(cell);
}

int32_t WebFonts::FixedPitchFaces(uint8_t* buffer, int32_t maxCount)
{
    std::string face = Text::FromUtf8("ＭＳ ゴシック");
    if (buffer && maxCount >= 1)
    {
        std::memset(buffer, 0, 32);
        std::memcpy(buffer, face.data(), std::min<size_t>(face.size(), 31));
    }
    return 1;
}

} // namespace openshiina::web
