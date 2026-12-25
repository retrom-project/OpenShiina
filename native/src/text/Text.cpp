#include "text/Text.h"

#include <algorithm>
#include <atomic>
#include <unordered_map>

namespace openshiina::Text {

namespace {

#include "text/Cp932Table.inc"
#include "text/Cp936Table.inc"
#include "text/Cp950Table.inc"

std::atomic<uint8_t> s_activeEncoding{static_cast<uint8_t>(Encoding::Cp932)};

int Cp932LeadIndex(uint8_t b)
{
    if (b >= 0x81 && b <= 0x9F) return b - 0x81;
    if (b >= 0xE0 && b <= 0xFC) return b - 0xE0 + 0x1F;
    return -1;
}

void AppendUtf8(std::string& out, uint32_t c)
{
    if (c < 0x80)
        out += char(c);
    else if (c < 0x800)
    {
        out += char(0xC0 | (c >> 6));
        out += char(0x80 | (c & 0x3F));
    }
    else if (c < 0x10000)
    {
        out += char(0xE0 | (c >> 12));
        out += char(0x80 | ((c >> 6) & 0x3F));
        out += char(0x80 | (c & 0x3F));
    }
    else if (c <= 0x10FFFF)
    {
        out += char(0xF0 | (c >> 18));
        out += char(0x80 | ((c >> 12) & 0x3F));
        out += char(0x80 | ((c >> 6) & 0x3F));
        out += char(0x80 | (c & 0x3F));
    }
    else
        out += '?';
}

uint16_t LookupGbk(uint8_t lead, uint8_t trail)
{
    if (lead >= 0x81 && lead <= 0xFE && trail >= 0x40 && trail <= 0xFE)
        return kGbkDouble[lead - 0x81][trail - 0x40];
    return 0;
}

uint16_t LookupBig5(uint8_t lead, uint8_t trail)
{
    if (lead >= 0x81 && lead <= 0xFE && trail >= 0x40 && trail <= 0xFE)
        return kBig5Double[lead - 0x81][trail - 0x40];
    return 0;
}

uint16_t LookupCp932Pair(uint8_t lead, uint8_t trail)
{
    int idx = Cp932LeadIndex(lead);
    if (idx >= 0 && trail >= 0x40 && trail <= 0xFC)
        return kDouble[idx][trail - 0x40];
    return 0;
}

std::string DbcsTableToUtf8(const uint8_t* data, size_t length, bool isBig5)
{
    std::string out;
    out.reserve(length + length / 2);
    for (size_t i = 0; i < length; ++i)
    {
        uint8_t b = data[i];
        if (b < 0x80)
        {
            out += char(b);
            continue;
        }
        if (b >= 0x81 && b <= 0xFE && i + 1 < length)
        {
            uint8_t t = data[++i];
            uint16_t u = isBig5 ? LookupBig5(b, t) : LookupGbk(b, t);
            if (u != 0)
            {
                AppendUtf8(out, u);
                continue;
            }
            // Fallback for ASCII euro / replacement
            AppendUtf8(out, 0xFFFD);
            continue;
        }
        if (!isBig5 && b == 0x80)
            AppendUtf8(out, 0x20AC);
        else
            AppendUtf8(out, 0xFFFD);
    }
    return out;
}

const std::unordered_map<uint32_t, uint16_t>& Cp932Codes()
{
    static const std::unordered_map<uint32_t, uint16_t> codes = [] {
        std::unordered_map<uint32_t, uint16_t> map;
        for (int b = 0; b < 256; b++)
            if (Cp932LeadIndex(uint8_t(b)) < 0 && (kSingle[b] != 0 || b == 0))
                map.emplace(kSingle[b], uint16_t(b));
        for (int pass = 0; pass < 2; pass++)
            for (int lead = 0x81; lead <= 0xFC; lead++)
            {
                int index = Cp932LeadIndex(uint8_t(lead));
                if (index < 0 || (pass == 0) == (lead == 0xED || lead == 0xEE))
                    continue;
                for (int trail = 0x40; trail <= 0xFC; trail++)
                    if (uint16_t c = kDouble[index][trail - 0x40]; c != 0)
                        map.emplace(c, uint16_t((lead << 8) | trail));
            }
        return map;
    }();
    return codes;
}

const std::unordered_map<uint32_t, uint16_t>& GbkCodes()
{
    static const std::unordered_map<uint32_t, uint16_t> codes = [] {
        std::unordered_map<uint32_t, uint16_t> map;
        for (int b = 0; b < 0x80; ++b)
            map.emplace(uint32_t(b), uint16_t(b));
        for (int lead = 0x81; lead <= 0xFE; ++lead)
            for (int trail = 0x40; trail <= 0xFE; ++trail)
                if (uint16_t c = kGbkDouble[lead - 0x81][trail - 0x40]; c != 0)
                    map.emplace(c, uint16_t((lead << 8) | trail));
        return map;
    }();
    return codes;
}

const std::unordered_map<uint32_t, uint16_t>& Big5Codes()
{
    static const std::unordered_map<uint32_t, uint16_t> codes = [] {
        std::unordered_map<uint32_t, uint16_t> map;
        for (int b = 0; b < 0x80; ++b)
            map.emplace(uint32_t(b), uint16_t(b));
        for (int lead = 0x81; lead <= 0xFE; ++lead)
            for (int trail = 0x40; trail <= 0xFE; ++trail)
                if (uint16_t c = kBig5Double[lead - 0x81][trail - 0x40]; c != 0)
                    map.emplace(c, uint16_t((lead << 8) | trail));
        return map;
    }();
    return codes;
}

std::string EncodeWithMap(std::string_view utf8, const std::unordered_map<uint32_t, uint16_t>& codes)
{
    std::string out;
    out.reserve(utf8.size());
    for (size_t i = 0; i < utf8.size();)
    {
        uint8_t b = uint8_t(utf8[i]);
        uint32_t c;
        int length = b < 0x80 ? 1 : b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
        if (i + size_t(length) > utf8.size())
            length = 1;
        switch (length)
        {
        case 2: c = ((b & 0x1Fu) << 6) | (uint8_t(utf8[i + 1]) & 0x3Fu); break;
        case 3: c = ((b & 0x0Fu) << 12) | ((uint8_t(utf8[i + 1]) & 0x3Fu) << 6) | (uint8_t(utf8[i + 2]) & 0x3Fu); break;
        case 4: c = 0x110000; break;
        default: c = b < 0x80 ? b : 0x110000; break;
        }
        i += size_t(length);
        auto found = codes.find(c);
        if (found == codes.end())
            out += '?';
        else if (found->second > 0xFF)
        {
            out += char(found->second >> 8);
            out += char(found->second & 0xFF);
        }
        else
            out += char(found->second);
    }
    return out;
}

bool IsCommonCjkUnified(uint16_t u) { return u >= 0x4E00 && u <= 0x9FFF; }
bool IsKana(uint16_t u) { return (u >= 0x3041 && u <= 0x3096) || (u >= 0x30A1 && u <= 0x30FA) || u == 0x30FC; }

bool IsCommonSimplified(uint16_t u)
{
    switch (u)
    {
    case 0x7684: case 0x4E86: case 0x662F: case 0x6211: case 0x4E0D: case 0x5728: case 0x8FD9: case 0x4EEC:
    case 0x4E2A: case 0x8BF4: case 0x4E48: case 0x4F1A: case 0x4E3A: case 0x8FD8: case 0x4ECE: case 0x6CA1:
    case 0x90A3: case 0x5BF9: case 0x8BA9: case 0x6765: case 0x4F60: case 0x5979: case 0x4ED6: case 0x65F6:
    case 0x770B: case 0x60F3: case 0x89C9: case 0x8FDB: case 0x8FC7: case 0x5F00: case 0x5173: case 0x70B9:
        return true;
    default:
        return false;
    }
}

bool IsCommonTraditional(uint16_t u)
{
    switch (u)
    {
    case 0x7684: case 0x4E86: case 0x662F: case 0x6211: case 0x4E0D: case 0x5728: case 0x9019: case 0x5011:
    case 0x500B: case 0x8AAA: case 0x9EBC: case 0x6703: case 0x70BA: case 0x9084: case 0x5F9E: case 0x6C92:
    case 0x90A3: case 0x5C0D: case 0x8B93: case 0x4F86: case 0x4F60: case 0x5979: case 0x4ED6: case 0x6642:
    case 0x770B: case 0x60F3: case 0x89BA: case 0x9032: case 0x904E: case 0x958B: case 0x95DC: case 0x9EDE:
        return true;
    default:
        return false;
    }
}

bool IsCommonCjkPunct(uint16_t u)
{
    return u == 0x3000 || u == 0x3001 || u == 0x3002 || u == 0x300C || u == 0x300D || u == 0x300E || u == 0x300F
           || u == 0xFF01 || u == 0xFF0C || u == 0xFF1F || u == 0x2026 || u == 0x201C || u == 0x201D || u == 0x2500;
}

} // namespace

Encoding GetActiveEncoding()
{
    return static_cast<Encoding>(s_activeEncoding.load(std::memory_order_relaxed));
}

void SetActiveEncoding(Encoding enc)
{
    if (enc == Encoding::Auto)
        enc = Encoding::Cp932;
    s_activeEncoding.store(static_cast<uint8_t>(enc), std::memory_order_relaxed);
}

Encoding ParseEncoding(std::string_view name)
{
    if (EqualsIgnoreCase(name, "auto") || name.empty()) return Encoding::Auto;
    if (EqualsIgnoreCase(name, "cp932") || EqualsIgnoreCase(name, "sjis") || EqualsIgnoreCase(name, "shift_jis") || EqualsIgnoreCase(name, "shift-jis"))
        return Encoding::Cp932;
    if (EqualsIgnoreCase(name, "gbk") || EqualsIgnoreCase(name, "cp936") || EqualsIgnoreCase(name, "gb18030") || EqualsIgnoreCase(name, "gb2312"))
        return Encoding::Gbk;
    if (EqualsIgnoreCase(name, "big5") || EqualsIgnoreCase(name, "cp950"))
        return Encoding::Big5;
    if (EqualsIgnoreCase(name, "utf8") || EqualsIgnoreCase(name, "utf-8"))
        return Encoding::Utf8;
    return Encoding::Auto;
}

const char* EncodingName(Encoding enc)
{
    switch (enc)
    {
    case Encoding::Cp932: return "cp932";
    case Encoding::Gbk: return "gbk";
    case Encoding::Big5: return "big5";
    case Encoding::Utf8: return "utf8";
    default: return "auto";
    }
}

bool IsLeadByte(uint8_t b, Encoding enc)
{
    switch (enc)
    {
    case Encoding::Gbk:
    case Encoding::Big5:
        return b >= 0x81 && b <= 0xFE;
    case Encoding::Utf8:
        return b >= 0xC0;
    case Encoding::Cp932:
    default:
        return (b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC);
    }
}

size_t CharByteLength(const uint8_t* data, size_t available, Encoding enc)
{
    if (available == 0)
        return 0;
    uint8_t b = data[0];
    if (enc == Encoding::Utf8)
    {
        if (b < 0x80) return 1;
        if ((b & 0xE0) == 0xC0 && available >= 2) return 2;
        if ((b & 0xF0) == 0xE0 && available >= 3) return 3;
        if ((b & 0xF8) == 0xF0 && available >= 4) return 4;
        return 1;
    }
    return (IsLeadByte(b, enc) && available >= 2 && data[1] != 0) ? 2 : 1;
}

std::string ToUtf8(const uint8_t* data, size_t length, Encoding enc)
{
    switch (enc)
    {
    case Encoding::Gbk: return DbcsTableToUtf8(data, length, false);
    case Encoding::Big5: return DbcsTableToUtf8(data, length, true);
    case Encoding::Utf8: return std::string(reinterpret_cast<const char*>(data), length);
    case Encoding::Cp932:
    default: return Cp932ToUtf8(data, length);
    }
}

std::string FromUtf8(std::string_view utf8, Encoding enc)
{
    switch (enc)
    {
    case Encoding::Gbk: return EncodeWithMap(utf8, GbkCodes());
    case Encoding::Big5: return EncodeWithMap(utf8, Big5Codes());
    case Encoding::Utf8: return std::string(utf8);
    case Encoding::Cp932:
    default: return Utf8ToCp932(utf8);
    }
}

bool HasCp932Pair(uint8_t lead, uint8_t trail)
{
    return LookupCp932Pair(lead, trail) != 0;
}

char32_t DecodeCharCode(int code, Encoding enc)
{
    if (code < 0)
        return U'?';
    if ((code & kDirectUnicodeCodeFlag) != 0)
        return static_cast<char32_t>(code & 0x00FFFFFF);
    // Direct Unicode code point (e.g. from UTF-8 text or gaiji)
    if (code > 0xFFFF)
        return static_cast<char32_t>(code);
    if (code <= 0x7F)
        return static_cast<char32_t>(code);
    if (enc == Encoding::Utf8)
        return static_cast<char32_t>(code);
    if (code <= 0xFF)
    {
        if (enc == Encoding::Cp932)
        {
            uint16_t u = kSingle[code];
            return u != 0 ? char32_t(u) : U'?';
        }
        return (enc == Encoding::Gbk && code == 0x80) ? U'\u20AC' : char32_t(code);
    }
    uint8_t lead = uint8_t(code >> 8);
    uint8_t trail = uint8_t(code & 0xFF);
    uint16_t u = 0;
    if (enc == Encoding::Gbk) u = LookupGbk(lead, trail);
    else if (enc == Encoding::Big5) u = LookupBig5(lead, trail);
    else u = LookupCp932Pair(lead, trail);
    if (u != 0)
        return char32_t(u);
    return (enc == Encoding::Cp932) ? U'\u30FB' : U'\uFFFD';
}

Encoding DetectEncodingFromSamples(const std::vector<std::string_view>& samples, Encoding hint)
{
    size_t totalNonAscii = 0;
    size_t utf8Sequences = 0;
    size_t utf8Invalid = 0;

    int64_t scoreCp932 = 0, scoreGbk = 0, scoreBig5 = 0;
    size_t validCp932 = 0, invalidCp932 = 0;
    size_t validGbk = 0, invalidGbk = 0;
    size_t validBig5 = 0, invalidBig5 = 0;

    for (std::string_view sv : samples)
    {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(sv.data());
        size_t n = sv.size();

        // Check strict UTF-8 validity across non-ASCII runs
        for (size_t i = 0; i < n;)
        {
            uint8_t b = p[i];
            if (b < 0x80) { ++i; continue; }
            ++totalNonAscii;
            if ((b & 0xE0) == 0xC0 && i + 1 < n && (p[i + 1] & 0xC0) == 0x80 && b >= 0xC2)
            {
                ++utf8Sequences; i += 2;
            }
            else if ((b & 0xF0) == 0xE0 && i + 2 < n && (p[i + 1] & 0xC0) == 0x80 && (p[i + 2] & 0xC0) == 0x80)
            {
                uint32_t cp = ((b & 0x0Fu) << 12) | ((p[i + 1] & 0x3Fu) << 6) | (p[i + 2] & 0x3Fu);
                if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) ++utf8Sequences;
                else ++utf8Invalid;
                i += 3;
            }
            else if ((b & 0xF8) == 0xF0 && i + 3 < n && (p[i + 1] & 0xC0) == 0x80 && (p[i + 2] & 0xC0) == 0x80 && (p[i + 3] & 0xC0) == 0x80)
            {
                ++utf8Sequences; i += 4;
            }
            else
            {
                ++utf8Invalid; ++i;
            }
        }

        // Score Shift-JIS (CP932)
        for (size_t i = 0; i < n;)
        {
            uint8_t b = p[i];
            if (b < 0x80) { ++i; continue; }
            if (Cp932LeadIndex(b) >= 0 && i + 1 < n)
            {
                uint16_t u = LookupCp932Pair(b, p[i + 1]);
                if (u != 0)
                {
                    ++validCp932;
                    if (IsKana(u)) scoreCp932 += 12;
                    else if (IsCommonCjkPunct(u)) scoreCp932 += 6;
                    else if (IsCommonCjkUnified(u)) scoreCp932 += 2;
                    else scoreCp932 -= 2;
                }
                else
                {
                    ++invalidCp932;
                    scoreCp932 -= 18;
                }
                i += 2;
            }
            else if (b >= 0xA1 && b <= 0xDF)
            {
                // Isolated half-width katakana in scenario text is a strong sign of GBK/Big5 lead bytes!
                scoreCp932 -= 4;
                ++i;
            }
            else
            {
                ++invalidCp932;
                scoreCp932 -= 20;
                ++i;
            }
        }

        // Score GBK (CP936)
        for (size_t i = 0; i < n;)
        {
            uint8_t b = p[i];
            if (b < 0x80) { ++i; continue; }
            if (b >= 0x81 && b <= 0xFE && i + 1 < n)
            {
                uint16_t u = LookupGbk(b, p[i + 1]);
                if (u != 0)
                {
                    ++validGbk;
                    if (IsCommonSimplified(u)) scoreGbk += 12;
                    else if (IsCommonCjkPunct(u)) scoreGbk += 8;
                    else if (IsCommonCjkUnified(u)) scoreGbk += 3;
                    else if (IsKana(u)) scoreGbk += 1;
                    else scoreGbk -= 3;
                }
                else
                {
                    ++invalidGbk;
                    scoreGbk -= 20;
                }
                i += 2;
            }
            else
            {
                ++invalidGbk;
                scoreGbk -= 20;
                ++i;
            }
        }

        // Score Big5 (CP950)
        for (size_t i = 0; i < n;)
        {
            uint8_t b = p[i];
            if (b < 0x80) { ++i; continue; }
            if (b >= 0x81 && b <= 0xFE && i + 1 < n)
            {
                uint16_t u = LookupBig5(b, p[i + 1]);
                if (u != 0)
                {
                    ++validBig5;
                    if (IsCommonTraditional(u)) scoreBig5 += 12;
                    else if (IsCommonCjkPunct(u)) scoreBig5 += 8;
                    else if (IsCommonCjkUnified(u)) scoreBig5 += 3;
                    else scoreBig5 -= 3;
                }
                else
                {
                    ++invalidBig5;
                    scoreBig5 -= 24;
                }
                i += 2;
            }
            else
            {
                ++invalidBig5;
                scoreBig5 -= 24;
                ++i;
            }
        }
    }

    if (totalNonAscii == 0)
        return hint != Encoding::Auto ? hint : Encoding::Cp932;

    if (utf8Sequences >= 16 && utf8Invalid == 0)
        return Encoding::Utf8;

    // Apply gentle metadata hint tie-breaker (e.g. sys.ini / *.le.config / RIO.INI header)
    if (hint == Encoding::Cp932) scoreCp932 += 120;
    else if (hint == Encoding::Gbk) scoreGbk += 120;
    else if (hint == Encoding::Big5) scoreBig5 += 120;

    (void)validCp932; (void)invalidCp932; (void)validGbk; (void)invalidGbk; (void)validBig5; (void)invalidBig5;

    if (scoreBig5 > scoreGbk && scoreBig5 > scoreCp932)
        return Encoding::Big5;
    if (scoreGbk > scoreCp932)
        return Encoding::Gbk;
    return Encoding::Cp932;
}

std::string Cp932ToUtf8(const uint8_t* data, size_t length)
{
    std::string out;
    out.reserve(length + length / 2);
    for (size_t i = 0; i < length; i++)
    {
        uint8_t b = data[i];
        int lead = Cp932LeadIndex(b);
        if (lead < 0)
        {
            uint16_t c = kSingle[b];
            AppendUtf8(out, c != 0 || b == 0 ? c : '?');
            continue;
        }
        uint16_t c = 0;
        if (i + 1 < length)
        {
            uint8_t trail = data[++i];
            if (trail >= 0x40 && trail <= 0xFC)
                c = kDouble[lead][trail - 0x40];
        }
        AppendUtf8(out, c != 0 ? c : 0x30FB);
    }
    return out;
}

int Cp932Code(char32_t c)
{
    auto found = Cp932Codes().find(uint32_t(c));
    return found == Cp932Codes().end() ? -1 : found->second;
}

std::string Utf8ToCp932(std::string_view utf8)
{
    return EncodeWithMap(utf8, Cp932Codes());
}

std::string CString(const uint8_t* data, size_t length)
{
    const uint8_t* end = std::find(data, data + length, uint8_t(0));
    return Cp932ToUtf8(data, size_t(end - data));
}

std::string FoldCase(std::string_view utf8)
{
    std::string out(utf8);
    for (size_t i = 0; i < out.size(); i++)
    {
        unsigned char c = static_cast<unsigned char>(out[i]);
        if (c >= 'a' && c <= 'z')
            out[i] = char(c - 0x20);
        else if (c == 0xEF && i + 2 < out.size() && static_cast<unsigned char>(out[i + 1]) == 0xBD)
        {
            unsigned char t = static_cast<unsigned char>(out[i + 2]);
            if (t >= 0x81 && t <= 0x9A)
            {
                out[i + 1] = '\xBC';
                out[i + 2] = char(t + 0x20);
            }
            i += 2;
        }
    }
    return out;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b)
{
    return a.size() == b.size() && FoldCase(a) == FoldCase(b);
}

bool ContainsIgnoreCase(std::string_view text, std::string_view part)
{
    return FoldCase(text).find(FoldCase(part)) != std::string::npos;
}

bool LessIgnoreCase(std::string_view a, std::string_view b)
{
    return FoldCase(a) < FoldCase(b);
}

} // namespace openshiina::Text
