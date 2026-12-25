#include "WebFonts.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_SFNT_NAMES_H
#include FT_SYNTHESIS_H

#include "text/Text.h"
#include "text/Unicode.h"

namespace openshiina::web {

using scripting::ScnGlyph;

namespace {

constexpr float kStandInAscent = 0.859f;
constexpr float kStandInAverageWidth = 0.5f;
constexpr float kPinnedRegularWeight = 400.0f;

FT_Library FtLib(void* p) { return static_cast<FT_Library>(p); }

bool IsWhitespaceCodepoint(uint32_t ch)
{
    return ch == 0x09 || ch == 0x0A || ch == 0x0B || ch == 0x0C || ch == 0x0D || ch == 0x20 || ch == 0xA0 || ch == 0x1680
           || (ch >= 0x2000 && ch <= 0x200A) || ch == 0x202F || ch == 0x205F || ch == 0x3000;
}

bool IsWideDisplayCodepoint(uint32_t c)
{
    return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF)
        || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE10 && c <= 0xFE1F)
        || (c >= 0xFE30 && c <= 0xFE6F) || (c >= 0xFF01 && c <= 0xFF60)
        || (c >= 0xFFE0 && c <= 0xFFE6) || (c >= 0x20000 && c <= 0x3FFFF)
        || c == 0x2014 || c == 0x2015 || c == 0x2018 || c == 0x2019
        || c == 0x201C || c == 0x201D || c == 0x2026 || c == 0x2500 || c == 0x00B7;
}

/// Pins variable font `wght` axis to `targetWeight` (400.0 Regular) so variable fonts whose default
/// instance is Thin (like NotoSansSC[wght].ttf) always render at crisp Regular weight.
void PinVariableFontWeight(FT_Library lib, FT_Face face, float targetWeight = kPinnedRegularWeight)
{
    if (!lib || !face || !FT_HAS_MULTIPLE_MASTERS(face))
        return;
    FT_MM_Var* mm = nullptr;
    if (FT_Get_MM_Var(face, &mm) != 0 || !mm)
        return;
    constexpr FT_ULong kWghtTag = FT_MAKE_TAG('w', 'g', 'h', 't');
    std::vector<FT_Fixed> coords(mm->num_axis);
    bool hasWght = false;
    for (FT_UInt i = 0; i < mm->num_axis; ++i)
    {
        coords[i] = mm->axis[i].def;
        if (mm->axis[i].tag == kWghtTag)
        {
            FT_Fixed wanted = static_cast<FT_Fixed>(std::lround(double(targetWeight) * 65536.0));
            coords[i] = std::clamp(wanted, mm->axis[i].minimum, mm->axis[i].maximum);
            hasWght = true;
        }
    }
    if (hasWght)
        (void)FT_Set_Var_Design_Coordinates(face, mm->num_axis, coords.data());
    FT_Done_MM_Var(lib, mm);
}

float ReadVariableFontWeight(FT_Library lib, FT_Face face)
{
    if (!lib || !face || !FT_HAS_MULTIPLE_MASTERS(face))
        return 0.0f;
    FT_MM_Var* mm = nullptr;
    if (FT_Get_MM_Var(face, &mm) != 0 || !mm)
        return 0.0f;
    constexpr FT_ULong kWghtTag = FT_MAKE_TAG('w', 'g', 'h', 't');
    std::vector<FT_Fixed> coords(mm->num_axis, 0);
    float weight = 0.0f;
    if (FT_Get_Var_Design_Coordinates(face, mm->num_axis, coords.data()) == 0)
    {
        for (FT_UInt i = 0; i < mm->num_axis; ++i)
        {
            if (mm->axis[i].tag == kWghtTag)
            {
                weight = float(coords[i]) / 65536.0f;
                break;
            }
        }
    }
    FT_Done_MM_Var(lib, mm);
    return weight;
}

/// Probes whether `face` provides non-empty glyphs for ALL 24 canonical kScCoverageProbe characters.
bool ProbeSimplifiedChineseCoverage(FT_Face face)
{
    if (!face)
        return false;
    FT_Set_Transform(face, nullptr, nullptr);
    (void)FT_Set_Pixel_Sizes(face, 0, 16);
    for (uint32_t cp : kScCoverageProbe)
    {
        FT_UInt index = FT_Get_Char_Index(face, cp);
        if (index == 0)
            return false;
        if (FT_Load_Glyph(face, index, FT_LOAD_NO_BITMAP | FT_LOAD_TARGET_NORMAL) != 0)
            if (FT_Load_Glyph(face, index, FT_LOAD_TARGET_NORMAL) != 0)
                return false;
        bool hasInk = (face->glyph->format == FT_GLYPH_FORMAT_OUTLINE && face->glyph->outline.n_points > 0)
                   || (face->glyph->format == FT_GLYPH_FORMAT_BITMAP && face->glyph->bitmap.width > 0 && face->glyph->bitmap.rows > 0);
        if (!hasInk)
            return false;
    }
    return true;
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
    if (const char* ps = FT_Get_Postscript_Name(face))
        add(ps);
    FT_UInt count = FT_Get_Sfnt_Name_Count(face);
    for (FT_UInt k = 0; k < count; ++k)
    {
        FT_SfntName name;
        if (FT_Get_Sfnt_Name(face, k, &name) != 0
            || (name.name_id != 1 && name.name_id != 4 && name.name_id != 6 && name.name_id != 16))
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
    bool CoversSc = false;
};

struct WebFonts::Font
{
    int32_t ReqHeight = 16;
    int32_t ReqWidth = 0;
    Face* Requested = nullptr;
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
        PinVariableFontWeight(FtLib(m_library), face->Ft, kPinnedRegularWeight);
        face->Families = ExtractFamilyNames(face->Ft);
        face->CoversSc = ProbeSimplifiedChineseCoverage(face->Ft);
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

void WebFonts::SetFontPriority(bool enabled)
{
    if (m_fontPriority == enabled)
        return;
    m_fontPriority = enabled;
    if (m_system)
        ApplyMetrics(*m_system);
    for (auto& [_, f] : m_fonts)
        if (f)
            ApplyMetrics(*f);
    ClearGlyphCache();
}

void WebFonts::ClearGlyphCache()
{
    if (m_system)
        m_system->Glyphs.clear();
    for (auto& [_, f] : m_fonts)
        if (f)
            f->Glyphs.clear();
}

WebFonts::GlyphSource WebFonts::ProbeChar(uint32_t ch, int32_t sizePx, const char* family)
{
    os_font_request req{};
    req.height = sizePx > 0 ? sizePx : 16;
    req.weight = 400;
    req.face = (family && family[0]) ? family : "System";
    auto f = Make(req);
    GlyphSource src = GlyphSource::None;
    (void)RenderChar(*f, ch, f->Requested != nullptr, ch > 0xFF ? 0x8140 : int(ch), &src);
    return src;
}

int32_t WebFonts::ProbeCharAdvance(uint32_t ch, int32_t sizePx, const char* family)
{
    os_font_request req{};
    req.height = sizePx > 0 ? sizePx : 16;
    req.weight = 400;
    req.face = (family && family[0]) ? family : "System";
    auto f = Make(req);
    ScnGlyph g = RenderChar(*f, ch, f->Requested != nullptr, ch > 0xFF ? 0x8140 : int(ch));
    return int32_t(g.CellIncX);
}

bool WebFonts::FamilyCoversSc(const char* family) const
{
    std::string target = family ? family : "";
    while (!target.empty() && target.back() == ' ')
        target.pop_back();
    while (!target.empty() && target.front() == ' ')
        target.erase(target.begin());

    if (!target.empty())
    {
        for (const auto* list : {&m_memoryFaces, &m_overlayFaces, &m_systemFaces})
            for (const auto& face : *list)
                for (const auto& name : face->Families)
                    if (Text::EqualsIgnoreCase(name, target))
                        return face->CoversSc;
        return false;
    }
    return !m_systemFaces.empty() && m_systemFaces.front()->CoversSc;
}

float WebFonts::SystemFontWeight() const
{
    if (!m_library || m_systemFaces.empty() || !m_systemFaces.front()->Ft)
        return 0.0f;
    return ReadVariableFontWeight(FtLib(m_library), m_systemFaces.front()->Ft);
}

void WebFonts::ApplyMetrics(Font& font) const
{
    font.Own = (font.Requested && (!m_fontPriority || font.Requested->CoversSc)) ? font.Requested : nullptr;
    font.ScaleX = 1.0f;
    // Metrics follow the face the script calibrated ReqHeight against: when a game requests a
    // bundled memory font (e.g. SourceHanSansJP with cell=1480 for upem=1000), keep its
    // units_per_EM / (ascender - descender) normalization and baseline even when font_priority
    // switches glyph rendering to the host CJK fallback font, preventing ~1.45x oversized glyphs.
    FT_Face metricFace = (font.Requested && font.Requested->Ft) ? font.Requested->Ft : nullptr;
    if (metricFace)
    {
        float units = float(std::max<FT_UShort>(1, metricFace->units_per_EM));
        float cell = float(std::max<FT_Short>(1, FT_Short(metricFace->ascender - metricFace->descender)));
        font.Size = font.ReqHeight > 0 ? (font.ReqHeight * units / cell) : (font.ReqHeight < 0 ? float(-font.ReqHeight) : 16.0f);
        if (font.ReqWidth > 0)
            font.ScaleX = font.ReqWidth / (font.Size * kStandInAverageWidth);
        font.Ascent = int(std::lround(metricFace->ascender * font.Size / units));
        font.Descent = int(std::lround(-metricFace->descender * font.Size / units));
        return;
    }
    float em = font.ReqHeight > 0 ? float(font.ReqHeight) : (font.ReqHeight < 0 ? float(-font.ReqHeight) : 16.0f);
    font.Size = em;
    if (font.ReqWidth > 0)
        font.ScaleX = font.ReqWidth / (em * kStandInAverageWidth);
    font.Ascent = int(std::lround(em * kStandInAscent));
    font.Descent = int(std::lround(em)) - font.Ascent;
}

std::unique_ptr<WebFonts::Font> WebFonts::Make(const os_font_request& r)
{
    auto font = std::make_unique<Font>();
    font->ReqHeight = r.height;
    font->ReqWidth = r.width;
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
                font->Requested = face.get();

    ApplyMetrics(*font);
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
                code = cps.empty() ? '?' : (Text::kDirectUnicodeCodeFlag | int(cps.front()));
                i += int32_t(step) - 1;
            }
        }
        else if (Text::IsLeadByte(uint8_t(code)) && i + 1 < length)
        {
            code = (code << 8) | text[++i];
        }
        bool gaiji = m_gaiji.count(code) != 0;
        if (f.Requested || gaiji || (code & Text::kDirectUnicodeCodeFlag) != 0)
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
    if ((code & Text::kDirectUnicodeCodeFlag) != 0)
    {
        uint32_t cp = static_cast<uint32_t>(code & 0x00FFFFFF);
        bool wide = IsWideDisplayCodepoint(cp);
        bool proportional = (f.Requested != nullptr) || !wide;
        int syntheticCode = wide ? 0x8140 : int(cp <= 0xFF ? cp : 0x41);
        return RenderChar(f, cp, proportional, syntheticCode);
    }
    char32_t cp = Text::DecodeCharCode(code);
    return RenderChar(f, uint32_t(cp), f.Requested != nullptr, code);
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

    if (!m_fontPriority)
    {
        if (f.Own && f.Own->Ft)
            candidates.push_back({f.Own->Ft, GlyphSource::Memory});
        for (const auto& ov : m_overlayFaces)
            if (ov && ov->Ft)
                candidates.push_back({ov->Ft, GlyphSource::Overlay});
        for (const auto& sys : m_systemFaces)
            if (sys && sys->Ft)
                candidates.push_back({sys->Ft, GlyphSource::System});
    }
    else
    {
        // Under font_priority=true: preserve game/overlay fonts that cover all 24 canonical
        // kScCoverageProbe chars (with host CJK System as per-glyph fallback); otherwise switch to
        // host CJK System primary and keep incomplete game/overlay faces as secondary fallback.
        if (f.Requested && f.Requested->Ft && f.Requested->CoversSc)
            candidates.push_back({f.Requested->Ft, GlyphSource::Memory});
        for (const auto& ov : m_overlayFaces)
            if (ov && ov->Ft && ov->CoversSc)
                candidates.push_back({ov->Ft, GlyphSource::Overlay});
        for (const auto& sys : m_systemFaces)
            if (sys && sys->Ft)
                candidates.push_back({sys->Ft, GlyphSource::System});
        if (f.Requested && f.Requested->Ft && !f.Requested->CoversSc)
            candidates.push_back({f.Requested->Ft, GlyphSource::Memory});
        for (const auto& ov : m_overlayFaces)
            if (ov && ov->Ft && !ov->CoversSc)
                candidates.push_back({ov->Ft, GlyphSource::Overlay});
    }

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
