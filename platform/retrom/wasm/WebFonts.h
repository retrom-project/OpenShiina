// FreeType-backed IScnFonts implementation for the browser WebAssembly build.
// Adapted from native/player/FreeTypeFonts.h/.cpp with active multi-encoding (CP932/GBK/Big5/UTF-8)
// decoding, direct Unicode codepoint rendering (kDirectUnicodeCodeFlag), unified 24-char Simplified
// Chinese font coverage probing (kScCoverageProbe) + RTXTTHK1 font_priority switching, variable font
// wght=400.0 pinning, optional primary overlay font (overlayFontPath), per-glyph CJK fallback to
// bundled NotoSansSC OFL font, and AddFontMemResourceEx support.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "openshiina.h"
#include "scripting/ScnFonts.h"

namespace openshiina::web {

/// Canonical 24-char Simplified Chinese coverage probe shared across all Retrom VN cores.
inline constexpr std::array<uint32_t, 24> kScCoverageProbe = {
    0x8FD9, /* 这 */ 0x4EEC, /* 们 */ 0x8BF4, /* 说 */ 0x6CA1, /* 没 */
    0x5BF9, /* 对 */ 0x8BA9, /* 让 */ 0x8FD8, /* 还 */ 0x8FDB, /* 进 */
    0x7ED9, /* 给 */ 0x8FC7, /* 过 */ 0x4F1A, /* 会 */ 0x6765, /* 来 */
    0x7740, /* 着 */ 0x91CC, /* 里 */ 0x4E48, /* 么 */ 0x4E3A, /* 为 */
    0x79CD, /* 种 */ 0x6837, /* 样 */ 0x70B9, /* 点 */ 0x5934, /* 头 */
    0x9CB7, /* 鲷 */ 0x908B, /* 邋 */ 0x9062, /* 遢 */ 0x9AA4, /* 骤 */
};

class WebFonts
{
public:
    enum class GlyphSource : int32_t
    {
        None = 0,
        Overlay = 1,
        System = 2,
        Memory = 3,
    };

    WebFonts();
    ~WebFonts();

    WebFonts(const WebFonts&) = delete;
    WebFonts& operator=(const WebFonts&) = delete;

    /// Loads an optional primary overlay TTF/OTF/TTC font ahead of built-in system fallback faces.
    bool LoadOverlayFont(const uint8_t* data, size_t length);

    /// Loads a fallback TTF/OTF/TTC font into the system face list (e.g. bundled NotoSansSC).
    bool LoadSystemFont(const uint8_t* data, size_t length);

    /// Enables or disables RTXTTHK1 font_priority: when enabled, game/overlay fonts are preserved
    /// only if they cover all 24 canonical kScCoverageProbe characters; otherwise rendering
    /// switches to the host CJK fallback font (with the game font demoted to secondary fallback).
    void SetFontPriority(bool enabled);
    bool FontPriority() const { return m_fontPriority; }

    /// Clears all cached glyphs (call when active text encoding or loaded fonts change).
    void ClearGlyphCache();

    /// Diagnostic probe returning which font tier renders a Unicode codepoint at sizePx
    /// for the requested font family ("System" by default).
    GlyphSource ProbeChar(uint32_t ch, int32_t sizePx = 16, const char* family = "System");

    /// Diagnostic probe returning the rendered cell advance (cell_inc_x) of a Unicode codepoint
    /// at requested cell height `sizePx` for `family`.
    int32_t ProbeCharAdvance(uint32_t ch, int32_t sizePx = 16, const char* family = "System");

    /// Diagnostic probe returning whether the loaded face matching `family` (or first system face
    /// when family is null/empty) natively covers all 24 kScCoverageProbe characters.
    bool FamilyCoversSc(const char* family = nullptr) const;

    /// Diagnostic probe returning the active variable-font `wght` axis coordinate of the first
    /// loaded system font face (e.g. 400.0f for NotoSansSC[wght].ttf), or 0.0f if non-variable.
    float SystemFontWeight() const;

    int32_t CreateFont(const os_font_request& req);
    void DeleteFont(int32_t font);
    void TextExtent(int32_t font, const uint8_t* text, int32_t length, int32_t& width, int32_t& height);
    int32_t Ascent(int32_t font);
    int32_t Glyph(int32_t font, int32_t code, os_glyph& out, uint8_t* bits, int32_t bitsSize);
    int32_t AddMemoryFonts(const uint8_t* data, int32_t size);
    void SetGaiji(int32_t count, const int32_t* codes, const char* const* texts);
    int32_t FixedPitchFaces(uint8_t* buffer, int32_t maxCount);

private:
    struct Face;
    struct Font;

    int32_t LoadFacesInto(const uint8_t* data, size_t length, std::vector<std::unique_ptr<Face>>& target, int32_t maxFaces);
    void ApplyMetrics(Font& font) const;
    std::unique_ptr<Font> Make(const os_font_request& r);
    Font& Get(int32_t font);
    int Advance(Font& f, int code) const;
    scripting::ScnGlyph RenderCode(Font& f, int code);
    scripting::ScnGlyph RenderChar(Font& f, uint32_t ch, bool proportional, int code, GlyphSource* sourceOut = nullptr);

    void* m_library = nullptr;
    bool m_fontPriority = false;
    std::vector<std::unique_ptr<Face>> m_overlayFaces;
    std::vector<std::unique_ptr<Face>> m_systemFaces;
    std::vector<std::unique_ptr<Face>> m_memoryFaces;
    std::map<int32_t, std::unique_ptr<Font>> m_fonts;
    std::unique_ptr<Font> m_system;
    std::map<int32_t, std::string> m_gaiji;
    int32_t m_next = 1;
};

} // namespace openshiina::web
