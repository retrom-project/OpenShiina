// FreeType-backed IScnFonts implementation for the browser WebAssembly build.
// Adapted from native/player/FreeTypeFonts.h/.cpp with active multi-encoding (CP932/GBK/Big5/UTF-8)
// decoding and NotoSansSC OFL bundled font + AddFontMemResourceEx support.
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
    WebFonts();
    ~WebFonts();

    WebFonts(const WebFonts&) = delete;
    WebFonts& operator=(const WebFonts&) = delete;

    /// Loads a primary fallback TTF/OTF font into the system face list (e.g. bundled NotoSansSC).
    bool LoadSystemFont(const uint8_t* data, size_t length);

    /// Clears all cached glyphs (call when active text encoding changes).
    void ClearGlyphCache();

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

    std::unique_ptr<Font> Make(const os_font_request& r);
    Font& Get(int32_t font);
    int Advance(Font& f, int code) const;
    scripting::ScnGlyph RenderCode(Font& f, int code);
    scripting::ScnGlyph RenderChar(Font& f, uint32_t ch, bool proportional, int code);

    void* m_library = nullptr;
    std::vector<std::unique_ptr<Face>> m_faces;
    std::vector<std::unique_ptr<Face>> m_memoryFaces;
    std::map<int32_t, std::unique_ptr<Font>> m_fonts;
    std::unique_ptr<Font> m_system;
    std::map<int32_t, std::string> m_gaiji;
    int32_t m_next = 1;
};

} // namespace openshiina::web
