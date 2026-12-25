// Text encoding support for Shift-JIS (CP932), GBK (CP936), Big5 (CP950), and UTF-8,
// plus case-insensitive comparisons matching .NET's StringComparer.OrdinalIgnoreCase.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace openshiina::Text {

enum class Encoding : uint8_t
{
    Auto = 0,
    Cp932 = 1,
    Gbk = 2,
    Big5 = 3,
    Utf8 = 4,
};

/// Active runtime text encoding (used for scenario/UI text, lead-byte checks, and ANSI code page 0).
Encoding GetActiveEncoding();
void SetActiveEncoding(Encoding enc);
Encoding ParseEncoding(std::string_view name);
const char* EncodingName(Encoding enc);

/// True if `b` is a multi-byte lead byte under `enc` (or the active encoding).
bool IsLeadByte(uint8_t b, Encoding enc);
inline bool IsLeadByte(uint8_t b) { return IsLeadByte(b, GetActiveEncoding()); }

/// Number of bytes consumed by the character starting at data[0] (1..2 for DBCS, 1..4 for UTF-8).
size_t CharByteLength(const uint8_t* data, size_t available, Encoding enc);
inline size_t CharByteLength(const uint8_t* data, size_t available) { return CharByteLength(data, available, GetActiveEncoding()); }

/// Decodes raw bytes under `enc` (or active encoding) into UTF-8.
std::string ToUtf8(const uint8_t* data, size_t length, Encoding enc);
inline std::string ToUtf8(std::string_view raw, Encoding enc) { return ToUtf8(reinterpret_cast<const uint8_t*>(raw.data()), raw.size(), enc); }
inline std::string ToUtf8(const uint8_t* data, size_t length) { return ToUtf8(data, length, GetActiveEncoding()); }
inline std::string ToUtf8(std::string_view raw) { return ToUtf8(raw, GetActiveEncoding()); }

/// Encodes UTF-8 into `enc` (or active encoding).
std::string FromUtf8(std::string_view utf8, Encoding enc);
inline std::string FromUtf8(std::string_view utf8) { return FromUtf8(utf8, GetActiveEncoding()); }

/// Bit flag marking a direct Unicode codepoint in `int code` glyph requests (bypassing DBCS lookup).
inline constexpr int kDirectUnicodeCodeFlag = 0x01000000;

/// Decodes a single character code (single byte, or lead * 256 + trail, or kDirectUnicodeCodeFlag|cp) into a Unicode code point.
char32_t DecodeCharCode(int code, Encoding enc);
inline char32_t DecodeCharCode(int code) { return DecodeCharCode(code, GetActiveEncoding()); }

/// True if (lead, trail) has a defined Shift-JIS (CP932) double-byte mapping.
bool HasCp932Pair(uint8_t lead, uint8_t trail);

/// Generic statistical + header encoding detector over sampled raw bytes (never uses game titles/hashes).
Encoding DetectEncodingFromSamples(const std::vector<std::string_view>& samples, Encoding hint = Encoding::Auto);

/// Code page 932 bytes as UTF-8 (a byte pair with no character becomes "?").
std::string Cp932ToUtf8(const uint8_t* data, size_t length);
inline std::string Cp932ToUtf8(std::string_view raw) { return Cp932ToUtf8(reinterpret_cast<const uint8_t*>(raw.data()), raw.size()); }

/// UTF-8 as code page 932, as .NET's encoder gives it: a character with two codes gets the one
/// outside NEC's selection of IBM's characters (lead bytes ED / EE), one with none "?".
std::string Utf8ToCp932(std::string_view utf8);

/// The code page 932 code of a character as .NET's encoder gives it (a byte, or lead * 256 + trail),
/// or -1 when it has none.
int Cp932Code(char32_t c);

/// The text up to its first 0 byte (or all of it), from code page 932.
std::string CString(const uint8_t* data, size_t length);

/// The text with the letters A-Z, a-z and their full-width forms folded to upper case.
std::string FoldCase(std::string_view utf8);

bool EqualsIgnoreCase(std::string_view a, std::string_view b);
bool ContainsIgnoreCase(std::string_view text, std::string_view part);
bool LessIgnoreCase(std::string_view a, std::string_view b);

} // namespace openshiina::Text
