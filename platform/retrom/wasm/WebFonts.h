// FreeType-backed IScnFonts implementation for the browser WebAssembly build.
// Adapted from native/player/FreeTypeFonts.h/.cpp with active multi-encoding (CP932/GBK/Big5/UTF-8)
// decoding, optional primary overlay font (overlayFontPath), per-glyph CJK fallback to bundled
// NotoSansSC OFL font, and AddFontMemResourceEx support.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "openshiina.h"
#include "scripting/ScnFonts.h"

namespace openshiina::web {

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

    /// Clears all cached glyphs (call when active text encoding or loaded fonts change).
    void ClearGlyphCache();

    /// Diagnostic probe returning which font tier renders a Unicode codepoint at sizePx.
    GlyphSource ProbeChar(uint32_t ch, int32_t sizePx = 16);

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
    std::unique_ptr<Font> Make(const os_font_request& r);
    Font& Get(int32_t font);
    int Advance(Font& f, int code) const;
    scripting::ScnGlyph RenderCode(Font& f, int code);
    scripting::ScnGlyph RenderChar(Font& f, uint32_t ch, bool proportional, int code, GlyphSource* sourceOut = nullptr);

    void* m_library = nullptr;
    std::vector<std::unique_ptr<Face>> m_overlayFaces;
    std::vector<std::unique_ptr<Face>> m_systemFaces;
    std::vector<std::unique_ptr<Face>> m_memoryFaces;
    std::map<int32_t, std::unique_ptr<Font>> m_fonts;
    std::unique_ptr<Font> m_system;
    std::map<int32_t, std::string> m_gaiji;
    int32_t m_next = 1;
};

} // namespace openshiina::web
