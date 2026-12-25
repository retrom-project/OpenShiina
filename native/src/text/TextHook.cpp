#include "text/TextHook.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "text/Text.h"

namespace openshiina::Text {

namespace {

constexpr size_t kMaxRuntimeTranslated = 65536;
constexpr std::string_view kLeftBracket = "\xE3\x80\x90";  // 【 (U+3010)
constexpr std::string_view kRightBracket = "\xE3\x80\x91"; // 】 (U+3011)
constexpr std::string_view kFullWidthSpace = "\xE3\x80\x80"; // \u3000

uint32_t ReadU32Le(const uint8_t* p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

void AppendU32Le(Bytes& out, uint32_t v)
{
    out.push_back(uint8_t(v & 0xFFu));
    out.push_back(uint8_t((v >> 8) & 0xFFu));
    out.push_back(uint8_t((v >> 16) & 0xFFu));
    out.push_back(uint8_t((v >> 24) & 0xFFu));
}

bool IsAsciiDigit(char c) { return c >= '0' && c <= '9'; }
bool IsAsciiLower(char c) { return c >= 'a' && c <= 'z'; }
bool IsAsciiAlpha(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool IsAsciiWord(char c) { return IsAsciiAlpha(c) || IsAsciiDigit(c) || c == '_'; }

size_t LeadingWhitespaceLen(std::string_view s)
{
    size_t i = 0;
    while (i < s.size())
    {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f')
        {
            ++i;
            continue;
        }
        if (s.substr(i).starts_with(kFullWidthSpace))
        {
            i += kFullWidthSpace.size();
            continue;
        }
        if (i + 1 < s.size() && c == 0xC2 && static_cast<unsigned char>(s[i + 1]) == 0xA0)
        {
            i += 2;
            continue;
        }
        break;
    }
    return i;
}

size_t TrailingWhitespaceStart(std::string_view s, size_t minStart)
{
    size_t end = s.size();
    while (end > minStart)
    {
        unsigned char c = static_cast<unsigned char>(s[end - 1]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f')
        {
            --end;
            continue;
        }
        if (end >= minStart + kFullWidthSpace.size() && s.substr(end - kFullWidthSpace.size(), kFullWidthSpace.size()) == kFullWidthSpace)
        {
            end -= kFullWidthSpace.size();
            continue;
        }
        if (end >= minStart + 2 && static_cast<unsigned char>(s[end - 2]) == 0xC2 && static_cast<unsigned char>(s[end - 1]) == 0xA0)
        {
            end -= 2;
            continue;
        }
        break;
    }
    return end;
}

struct SplitWs
{
    std::string_view Lead;
    std::string_view Core;
    std::string_view Trail;
};

SplitWs SplitOuterWhitespace(std::string_view s)
{
    size_t lead = LeadingWhitespaceLen(s);
    size_t trailStart = TrailingWhitespaceStart(s, lead);
    return {s.substr(0, lead), s.substr(lead, trailStart - lead), s.substr(trailStart)};
}

std::string NormalizeCrlf(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n')
        {
            out.push_back('\n');
            ++i;
        }
        else
            out.push_back(s[i]);
    }
    return out;
}

bool ScanDigits(std::string_view s, size_t& pos)
{
    size_t start = pos;
    while (pos < s.size() && IsAsciiDigit(s[pos]))
        ++pos;
    return pos > start;
}

bool ScanSignedNumber(std::string_view s, size_t& pos)
{
    size_t cur = pos;
    if (cur < s.size() && (s[cur] == '+' || s[cur] == '-'))
        ++cur;
    if (cur + 2 <= s.size() && s[cur] == '0' && (s[cur + 1] == 'x' || s[cur + 1] == 'X'))
    {
        size_t hexStart = cur + 2;
        cur = hexStart;
        while (cur < s.size() && (IsAsciiDigit(s[cur]) || (s[cur] >= 'A' && s[cur] <= 'F') || (s[cur] >= 'a' && s[cur] <= 'f')))
            ++cur;
        if (cur > hexStart)
        {
            pos = cur;
            return true;
        }
        return false;
    }
    if (ScanDigits(s, cur))
    {
        pos = cur;
        return true;
    }
    return false;
}

bool ScanCommaNumbers(std::string_view s, size_t& pos, int minCount, int maxCount)
{
    size_t cur = pos;
    for (int k = 0; k < maxCount; ++k)
    {
        if (k > 0)
        {
            if (cur >= s.size() || s[cur] != ',')
                return k >= minCount ? (pos = cur, true) : false;
            ++cur;
        }
        if (!ScanSignedNumber(s, cur))
            return k >= minCount ? (pos = (k > 0 ? cur - 1 : cur), true) : false;
    }
    pos = cur;
    return true;
}

/// Parses one ShiinaRio inline control token starting at `start` (returns byte length, or 0).
/// Recognizes `_` control codes (ScnVm.Text.cpp ControlCode), `*<n>`, `+<n><text>/`, `~[+-]<n>`,
/// `@`, and `|` (never matches escaped doubled sequences like `__` or `~~`, nor snake_case `_r`).
size_t MatchShiinaControlAt(std::string_view s, size_t start, bool* isRubyTagOut = nullptr, bool* isLineBreakOut = nullptr)
{
    if (isRubyTagOut)
        *isRubyTagOut = false;
    if (isLineBreakOut)
        *isLineBreakOut = false;
    if (start >= s.size())
        return 0;

    char ch = s[start];
    if (ch == '_' && start + 1 < s.size())
    {
        char cmd = s[start + 1];
        if (cmd == '_')
            return 0; // escaped literal '_'
        if (static_cast<unsigned char>(cmd) >= 0x80)
            return 0;
        size_t pos = start + 2;

        if (cmd == 'r')
        {
            // Guard against English snake_case like "foo_red"
            if (start > 0 && IsAsciiWord(s[start - 1]) && pos < s.size() && IsAsciiLower(s[pos]))
                return 0;
            if (pos < s.size() && s[pos] == '!')
                ++pos;
            if (isLineBreakOut)
                *isLineBreakOut = true;
            return pos - start;
        }
        if (cmd == 'A' || cmd == 'Z' || cmd == 'z' || cmd == 'K' || cmd == 'k' || cmd == 'O' || cmd == 'T')
        {
            if (start > 0 && IsAsciiWord(s[start - 1]) && pos < s.size() && IsAsciiAlpha(s[pos]))
                return 0;
            return pos - start;
        }
        if (cmd == '(' || cmd == ')')
        {
            if (ScanDigits(s, pos))
                return pos - start;
            return 0;
        }
        if (cmd == 'F')
        {
            size_t slash = s.find('/', pos);
            if (slash != std::string_view::npos && slash > pos)
                return (slash + 1) - start;
            return 0;
        }
        if (cmd == 'P')
        {
            size_t first = s.find("//", pos);
            if (first == std::string_view::npos)
                return 0;
            size_t second = s.find("//", first + 2);
            if (second == std::string_view::npos)
                return 0;
            size_t third = s.find('/', second + 2);
            if (third == std::string_view::npos)
                return 0;
            return (third + 1) - start;
        }
        if (cmd == 'C')
        {
            if (pos < s.size() && s[pos] == ',')
            {
                ++pos;
                ScanDigits(s, pos);
                return pos - start;
            }
            if (ScanCommaNumbers(s, pos, 1, 2))
                return pos - start;
            return 0;
        }
        if (cmd == 'G')
        {
            if (ScanCommaNumbers(s, pos, 7, 7))
                return pos - start;
            return 0;
        }
        if (cmd == 't')
        {
            if (pos < s.size() && s[pos] == '!')
            {
                size_t p = pos + 1;
                if (!ScanDigits(s, p))
                    return 0;
                size_t nextSlash = s.find('/', p);
                while (p + 1 < s.size() && s[p] == ',' && IsAsciiDigit(s[p + 1]))
                {
                    size_t p2 = p + 1;
                    ScanDigits(s, p2);
                    if (nextSlash != std::string_view::npos && p2 < nextSlash && s[p2] != ',')
                        break;
                    p = p2;
                }
                if (p < s.size() && s[p] == '/')
                {
                    if (isRubyTagOut)
                        *isRubyTagOut = true;
                    return (p + 1) - start;
                }
                if (p < s.size() && s[p] == ',' && nextSlash != std::string_view::npos && p < nextSlash)
                {
                    if (isRubyTagOut)
                        *isRubyTagOut = true;
                    return (nextSlash + 1) - start;
                }
                return p - start;
            }
            if (pos < s.size() && s[pos] == '/')
            {
                size_t p = pos + 1;
                if (ScanDigits(s, p))
                    return p - start;
                return 0;
            }
            if (ScanDigits(s, pos))
                return pos - start;
            return 0;
        }

        size_t endPos = pos;
        bool matched = false;
        switch (cmd)
        {
        case 'w': case 'W': case 's': case 'H': case 'h': case 'f': case 'I': case 'o':
        case 'a': case 'e': case 'l': case 'n': case 'R': case 'Y': case 'L': case 'B':
            matched = ScanSignedNumber(s, endPos);
            break;
        case 'q':
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-'))
            {
                endPos = pos + 1;
                matched = true;
            }
            else
                matched = ScanDigits(s, endPos);
            break;
        case 'x': case 'y':
            if (endPos < s.size() && (s[endPos] == '+' || s[endPos] == '-'))
                ++endPos;
            matched = ScanDigits(s, endPos);
            break;
        case 'X':
            if (pos < s.size() && s[pos] == 'Z')
            {
                endPos = pos + 1;
                matched = ScanDigits(s, endPos);
            }
            else
                matched = ScanCommaNumbers(s, endPos, 1, 2);
            break;
        case 'd': case 'g': case 'p':
            matched = ScanCommaNumbers(s, endPos, 1, 2);
            break;
        case 'c': case 'b':
            if (pos < s.size() && s[pos] == 'a')
            {
                endPos = pos + 1;
                matched = ScanDigits(s, endPos);
            }
            else
                matched = ScanCommaNumbers(s, endPos, 3, 4);
            break;
        case 'S':
            if (pos < s.size() && s[pos] == 'a')
            {
                endPos = pos + 1;
                matched = ScanDigits(s, endPos);
            }
            else
                matched = ScanCommaNumbers(s, endPos, 5, 6);
            break;
        case 'E':
            matched = ScanCommaNumbers(s, endPos, 5, 5);
            break;
        case 'u':
            matched = ScanCommaNumbers(s, endPos, 3, 3);
            break;
        case 'i':
            if (pos + 1 < s.size() && s[pos] == '/' && s[pos + 1] == '/')
            {
                endPos = pos + 2;
                matched = true;
            }
            else if (pos < s.size() && s[pos] == '/')
            {
                size_t close = s.find('/', pos + 1);
                if (close != std::string_view::npos)
                {
                    endPos = close + 1;
                    matched = true;
                }
            }
            else
                matched = ScanSignedNumber(s, endPos);
            break;
        default:
            break;
        }
        return matched ? (endPos - start) : 0;
    }

    if (ch == '*' && start + 1 < s.size() && s[start + 1] != '*')
    {
        size_t pos = start + 1;
        if (ScanDigits(s, pos))
            return pos - start;
    }
    if (ch == '~' && start + 1 < s.size() && s[start + 1] != '~')
    {
        size_t pos = start + 1;
        if (ScanSignedNumber(s, pos))
            return pos - start;
    }
    return 0;
}

size_t Utf8Step(std::string_view s, size_t pos)
{
    if (pos >= s.size())
        return 0;
    unsigned char b = static_cast<unsigned char>(s[pos]);
    size_t step = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 1;
    return std::min(step, s.size() - pos);
}

bool ReadSection(const uint8_t* data, size_t size, size_t& pos, const char* label,
                 std::unordered_map<std::string, std::string>& out, std::string* errorOut)
{
    auto fail = [&](std::string msg) {
        if (errorOut)
            *errorOut = std::move(msg);
        return false;
    };
    if (pos + 4 > size)
        return fail(std::string("RTXTTHK1 truncated reading ") + label + " count");
    uint32_t count = ReadU32Le(data + pos);
    pos += 4;
    if (count > TextHook::kMaxSectionEntries)
        return fail(std::string("RTXTTHK1 ") + label + " count exceeds limit");
    if (size_t(count) > (size - pos) / 8u)
        return fail(std::string("RTXTTHK1 truncated reading ") + label + " entries");

    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (pos + 4 > size)
            return fail(std::string("RTXTTHK1 truncated reading ") + label + " key length");
        uint32_t keyLen = ReadU32Le(data + pos);
        pos += 4;
        if (keyLen > TextHook::kMaxStringBytes || size - pos < size_t(keyLen) + 4u)
            return fail(std::string("RTXTTHK1 invalid ") + label + " key length");
        if (!TextHook::IsValidUtf8(data + pos, keyLen))
            return fail(std::string("RTXTTHK1 invalid UTF-8 in ") + label + " key");
        std::string key(reinterpret_cast<const char*>(data + pos), keyLen);
        pos += keyLen;

        uint32_t valLen = ReadU32Le(data + pos);
        pos += 4;
        if (valLen > TextHook::kMaxStringBytes || size - pos < size_t(valLen))
            return fail(std::string("RTXTTHK1 invalid ") + label + " value length");
        if (!TextHook::IsValidUtf8(data + pos, valLen))
            return fail(std::string("RTXTTHK1 invalid UTF-8 in ") + label + " value");
        std::string val(reinterpret_cast<const char*>(data + pos), valLen);
        pos += valLen;

        out[std::move(key)] = std::move(val);
    }
    return true;
}

void RecordStaticValue(std::unordered_set<std::string>& set, std::string_view val, bool isSpeaker)
{
    if (val.empty())
        return;
    set.emplace(val);
    if (val.find("\r\n") != std::string_view::npos)
        set.insert(NormalizeCrlf(val));
    auto ws = SplitOuterWhitespace(val);
    if (!ws.Core.empty() && ws.Core != val)
        set.emplace(ws.Core);
    auto peeled = TextHook::PeelShiinaControls(ws.Core);
    if (!peeled.Core.empty() && peeled.Core != ws.Core)
        set.emplace(peeled.Core);
    if (isSpeaker)
    {
        std::string wrapped;
        wrapped.reserve(kLeftBracket.size() + ws.Core.size() + kRightBracket.size());
        wrapped.append(kLeftBracket);
        wrapped.append(ws.Core);
        wrapped.append(kRightBracket);
        set.insert(std::move(wrapped));
    }
}

} // namespace

bool TextHook::IsValidUtf8(const uint8_t* data, size_t size)
{
    size_t i = 0;
    while (i < size)
    {
        uint8_t b = data[i];
        if (b < 0x80)
        {
            ++i;
            continue;
        }
        if ((b & 0xE0) == 0xC0)
        {
            if (i + 1 >= size)
                return false;
            uint8_t b1 = data[i + 1];
            if ((b1 & 0xC0) != 0x80)
                return false;
            uint32_t cp = (uint32_t(b & 0x1Fu) << 6) | uint32_t(b1 & 0x3Fu);
            if (cp < 0x80)
                return false;
            i += 2;
            continue;
        }
        if ((b & 0xF0) == 0xE0)
        {
            if (i + 2 >= size)
                return false;
            uint8_t b1 = data[i + 1], b2 = data[i + 2];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80)
                return false;
            uint32_t cp = (uint32_t(b & 0x0Fu) << 12) | (uint32_t(b1 & 0x3Fu) << 6) | uint32_t(b2 & 0x3Fu);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))
                return false;
            i += 3;
            continue;
        }
        if ((b & 0xF8) == 0xF0)
        {
            if (i + 3 >= size)
                return false;
            uint8_t b1 = data[i + 1], b2 = data[i + 2], b3 = data[i + 3];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80)
                return false;
            uint32_t cp = (uint32_t(b & 0x07u) << 18) | (uint32_t(b1 & 0x3Fu) << 12)
                        | (uint32_t(b2 & 0x3Fu) << 6) | uint32_t(b3 & 0x3Fu);
            if (cp < 0x10000 || cp > 0x10FFFF)
                return false;
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

std::optional<TextHook> TextHook::Parse(const uint8_t* data, size_t size, std::string* errorOut)
{
    auto fail = [&](std::string msg) -> std::optional<TextHook> {
        if (errorOut)
            *errorOut = std::move(msg);
        return std::nullopt;
    };
    if (!data || size < kMinBytes || size > kMaxBytes)
        return fail("RTXTTHK1 payload size is out of bounds");
    if (std::memcmp(data, kMagic, 8) != 0)
        return fail("RTXTTHK1 invalid magic");
    uint32_t version = ReadU32Le(data + 8);
    if (version != kVersion)
        return fail("RTXTTHK1 unsupported version");
    uint32_t flags = ReadU32Le(data + 12);

    TextHook hook;
    hook.m_fontPriority = (flags & kFlagFontPriority) != 0;

    size_t pos = 16;
    if (!ReadSection(data, size, pos, "speakers", hook.m_speakers, errorOut))
        return std::nullopt;
    if (!ReadSection(data, size, pos, "by_id", hook.m_byId, errorOut))
        return std::nullopt;
    if (!ReadSection(data, size, pos, "by_text", hook.m_byText, errorOut))
        return std::nullopt;
    if (pos != size)
        return fail("RTXTTHK1 has trailing bytes");

    std::unordered_map<std::string, size_t> suffixCounts;
    for (const auto& [k, _] : hook.m_byId)
    {
        size_t nul = k.find('\0');
        if (nul != std::string::npos && nul + 1 < k.size())
            suffixCounts[FoldCase(std::string_view(k).substr(nul + 1))]++;
    }
    for (const auto& [k, v] : hook.m_byId)
    {
        std::string folded = FoldCase(k);
        hook.m_byIdFolded.emplace(folded, v);
        size_t nul = k.find('\0');
        if (nul != std::string::npos && nul + 1 < k.size())
        {
            std::string_view filePart = std::string_view(k).substr(0, nul);
            std::string_view idPart = std::string_view(k).substr(nul + 1);
            size_t slash = filePart.find_last_of("/\\");
            std::string_view fileBase = (slash == std::string_view::npos) ? filePart : filePart.substr(slash + 1);
            if (!fileBase.empty())
            {
                std::string baseColon = FoldCase(fileBase) + ":" + FoldCase(idPart);
                hook.m_byIdFolded.emplace(std::move(baseColon), v);
                std::string baseNul = FoldCase(fileBase);
                baseNul.push_back('\0');
                baseNul.append(FoldCase(idPart));
                hook.m_byIdFolded.emplace(std::move(baseNul), v);
            }
            std::string foldedId = FoldCase(idPart);
            if (suffixCounts[foldedId] == 1)
                hook.m_byIdFolded.emplace(std::move(foldedId), v);
        }
    }

    for (const auto& [k, v] : hook.m_speakers)
        if (!v.empty() && v != k)
            RecordStaticValue(hook.m_staticTranslated, v, true);
    for (const auto& [k, v] : hook.m_byId)
        if (!v.empty() && v != k)
            RecordStaticValue(hook.m_staticTranslated, v, false);
    for (const auto& [k, v] : hook.m_byText)
        if (!v.empty() && v != k)
            RecordStaticValue(hook.m_staticTranslated, v, false);

    hook.m_active = !hook.m_speakers.empty() || !hook.m_byId.empty() || !hook.m_byText.empty();
    return hook;
}

Bytes TextHook::Encode(bool fontPriority,
                       const std::vector<std::pair<std::string, std::string>>& speakers,
                       const std::vector<std::pair<std::string, std::string>>& byId,
                       const std::vector<std::pair<std::string, std::string>>& byText)
{
    Bytes out;
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(kMagic), reinterpret_cast<const uint8_t*>(kMagic) + 8);
    AppendU32Le(out, kVersion);
    AppendU32Le(out, fontPriority ? kFlagFontPriority : 0u);
    for (const auto* section : {&speakers, &byId, &byText})
    {
        AppendU32Le(out, uint32_t(section->size()));
        for (const auto& [k, v] : *section)
        {
            AppendU32Le(out, uint32_t(k.size()));
            out.insert(out.end(), k.begin(), k.end());
            AppendU32Le(out, uint32_t(v.size()));
            out.insert(out.end(), v.begin(), v.end());
        }
    }
    return out;
}

bool TextHook::IsAlreadyTranslated(std::string_view utf8) const
{
    if (utf8.empty())
        return false;
    std::string key(utf8);
    if (m_staticTranslated.count(key) != 0 || m_runtimeTranslated.count(key) != 0)
        return true;
    auto ws = SplitOuterWhitespace(utf8);
    if (!ws.Core.empty() && ws.Core != utf8)
    {
        std::string trimmed(ws.Core);
        if (m_staticTranslated.count(trimmed) != 0 || m_runtimeTranslated.count(trimmed) != 0)
            return true;
    }
    return false;
}

void TextHook::RecordRuntimeOutput(std::string_view text) const
{
    if (text.empty() || m_runtimeTranslated.size() >= kMaxRuntimeTranslated)
        return;
    m_runtimeTranslated.emplace(text);
    auto ws = SplitOuterWhitespace(text);
    if (!ws.Core.empty() && ws.Core != text && m_runtimeTranslated.size() < kMaxRuntimeTranslated)
        m_runtimeTranslated.emplace(ws.Core);
    if (ws.Core.starts_with(kLeftBracket) && ws.Core.ends_with(kRightBracket)
        && ws.Core.size() > kLeftBracket.size() + kRightBracket.size()
        && m_runtimeTranslated.size() < kMaxRuntimeTranslated)
    {
        m_runtimeTranslated.emplace(ws.Core.substr(kLeftBracket.size(), ws.Core.size() - kLeftBracket.size() - kRightBracket.size()));
    }
}

std::optional<std::string> TextHook::StripShiinaRuby(std::string_view utf8)
{
    bool hasDollarBrace = utf8.find('$') != std::string_view::npos && utf8.find('{') != std::string_view::npos
                       && utf8.find('}') != std::string_view::npos;
    bool hasT250 = utf8.find("_t!") != std::string_view::npos;
    if (!hasDollarBrace && !hasT250)
        return std::nullopt;

    std::string out;
    out.reserve(utf8.size());
    bool stripped = false;
    size_t i = 0;
    while (i < utf8.size())
    {
        if (utf8[i] == '_')
        {
            bool isRuby = false;
            size_t len = MatchShiinaControlAt(utf8, i, &isRuby);
            if (len > 0 && isRuby)
            {
                stripped = true;
                i += len;
                continue;
            }
            if (len > 0)
            {
                out.append(utf8.substr(i, len));
                i += len;
                continue;
            }
        }
        if (utf8[i] == '$')
        {
            if (i + 1 < utf8.size() && utf8[i + 1] == '$')
            {
                out.append("$$");
                i += 2;
                continue;
            }
            // Look for matching `{ruby}` after `$base`
            size_t open = std::string_view::npos;
            size_t close = std::string_view::npos;
            for (size_t j = i + 1; j < utf8.size(); ++j)
            {
                if (utf8[j] == '$' || utf8[j] == '\n' || utf8[j] == '\r')
                    break;
                if (utf8[j] == '{')
                {
                    if (j + 1 < utf8.size() && utf8[j + 1] == '{')
                    {
                        ++j;
                        continue;
                    }
                    open = j;
                    break;
                }
            }
            if (open != std::string_view::npos && open > i + 1)
            {
                for (size_t k = open + 1; k < utf8.size(); ++k)
                {
                    if (utf8[k] == '{' || utf8[k] == '\n' || utf8[k] == '\r')
                        break;
                    if (utf8[k] == '}')
                    {
                        close = k;
                        break;
                    }
                }
            }
            if (open != std::string_view::npos && close != std::string_view::npos)
            {
                out.append(utf8.substr(i + 1, open - (i + 1)));
                stripped = true;
                i = close + 1;
                continue;
            }
        }
        size_t step = Utf8Step(utf8, i);
        out.append(utf8.substr(i, step));
        i += step;
    }
    return stripped ? std::optional<std::string>(std::move(out)) : std::nullopt;
}

TextHook::PeeledControls TextHook::PeelShiinaControls(std::string_view utf8)
{
    size_t start = 0;
    size_t end = utf8.size();

    // Peel leading control tokens and whitespace
    while (start < end)
    {
        size_t ws = LeadingWhitespaceLen(utf8.substr(start, end - start));
        if (ws > 0)
        {
            start += ws;
            continue;
        }
        bool isRuby = false;
        size_t len = MatchShiinaControlAt(utf8.substr(0, end), start, &isRuby);
        if (len > 0 && !isRuby)
        {
            start += len;
            continue;
        }
        break;
    }

    // Peel trailing control tokens and whitespace by scanning tokens within [start, end)
    std::vector<std::pair<size_t, size_t>> tokens;
    size_t p = start;
    while (p < end)
    {
        size_t ws = LeadingWhitespaceLen(utf8.substr(p, end - p));
        if (ws > 0)
        {
            tokens.emplace_back(p, p + ws);
            p += ws;
            continue;
        }
        bool isRuby = false;
        size_t len = MatchShiinaControlAt(utf8.substr(0, end), p, &isRuby);
        if (len > 0 && !isRuby)
        {
            tokens.emplace_back(p, p + len);
            p += len;
            continue;
        }
        tokens.clear(); // non-control character resets trailing candidate run
        p += Utf8Step(utf8, p);
    }
    if (!tokens.empty())
        end = tokens.front().first;

    return {utf8.substr(0, start), utf8.substr(start, end - start), utf8.substr(end)};
}

std::optional<std::string> TextHook::ResolveById(std::string_view id) const
{
    if (!m_active || id.empty())
        return std::nullopt;
    std::string key(id);
    if (auto it = m_byId.find(key); it != m_byId.end() && !it->second.empty())
        return it->second;
    std::string folded = FoldCase(id);
    if (auto it = m_byIdFolded.find(folded); it != m_byIdFolded.end() && !it->second.empty())
        return it->second;
    return std::nullopt;
}

std::optional<std::string> TextHook::LookupDirect(std::string_view key, bool speakerFirst) const
{
    if (key.empty() || IsAlreadyTranslated(key))
        return std::nullopt;
    std::string k(key);
    const auto* first = speakerFirst ? &m_speakers : &m_byText;
    const auto* second = speakerFirst ? &m_byText : &m_speakers;
    if (auto it = first->find(k); it != first->end() && !it->second.empty() && it->second != key)
        return it->second;
    if (auto it = second->find(k); it != second->end() && !it->second.empty() && it->second != key)
        return it->second;
    return std::nullopt;
}

std::optional<std::string> TextHook::LookupWithCrlf(std::string_view key, bool speakerFirst) const
{
    if (auto found = LookupDirect(key, speakerFirst))
        return found;
    if (key.find("\r\n") != std::string_view::npos)
    {
        std::string norm = NormalizeCrlf(key);
        if (auto found = LookupDirect(norm, speakerFirst))
            return found;
    }
    return std::nullopt;
}

std::optional<std::string> TextHook::LookupSpeakerBrackets(std::string_view candidate) const
{
    if (!candidate.starts_with(kLeftBracket))
        return std::nullopt;
    size_t close = candidate.find(kRightBracket, kLeftBracket.size());
    if (close == std::string_view::npos)
        return std::nullopt;

    std::string_view inner = candidate.substr(kLeftBracket.size(), close - kLeftBracket.size());
    std::string_view after = candidate.substr(close + kRightBracket.size());
    // Allow empty trailing or ShiinaRio speaker flag suffix like ",1" / ",0"
    if (!after.empty())
    {
        if (after[0] != ',')
            return std::nullopt;
        for (size_t i = 1; i < after.size(); ++i)
            if (!IsAsciiDigit(after[i]) && after[i] != ',' && after[i] != '-')
                return std::nullopt;
    }
    if (inner.empty() || IsAlreadyTranslated(inner))
        return std::nullopt;

    // Handle "shown/internal" speaker syntax (preserve "/internal")
    std::string_view shown = inner;
    std::string_view internalPart;
    if (size_t slash = inner.find('/'); slash != std::string_view::npos && slash > 0)
    {
        shown = inner.substr(0, slash);
        internalPart = inner.substr(slash);
    }

    auto build = [&](std::string_view mapped) {
        std::string out;
        out.reserve(kLeftBracket.size() + mapped.size() + internalPart.size() + kRightBracket.size() + after.size());
        out.append(kLeftBracket);
        out.append(mapped);
        out.append(internalPart);
        out.append(kRightBracket);
        out.append(after);
        return out;
    };

    if (auto mapped = LookupWithCrlf(shown, true))
        return build(*mapped);
    auto ws = SplitOuterWhitespace(shown);
    if (!ws.Core.empty() && ws.Core != shown)
        if (auto mapped = LookupWithCrlf(ws.Core, true))
            return build(std::string(ws.Lead) + *mapped + std::string(ws.Trail));
    if (auto stripped = StripShiinaRuby(ws.Core))
        if (auto mapped = LookupWithCrlf(*stripped, true))
            return build(std::string(ws.Lead) + *mapped + std::string(ws.Trail));
    return std::nullopt;
}

std::optional<std::string> TextHook::ResolveWithSoftBreaks(std::string_view text, bool speakerFirst) const
{
    if (text.find("_r") == std::string_view::npos)
        return std::nullopt;

    // Collect segments split around `_r` / `_r!`
    struct Seg
    {
        std::string_view Text;
        std::string_view BreakToken; // trailing `_r` / `_r!` or empty on last segment
    };
    std::vector<Seg> segs;
    size_t segStart = 0;
    bool hasBreak = false;
    for (size_t i = 0; i < text.size();)
    {
        bool isBreak = false;
        size_t len = MatchShiinaControlAt(text, i, nullptr, &isBreak);
        if (len > 0 && isBreak)
        {
            segs.push_back({text.substr(segStart, i - segStart), text.substr(i, len)});
            hasBreak = true;
            i += len;
            segStart = i;
            continue;
        }
        i += len > 0 ? len : Utf8Step(text, i);
    }
    if (!hasBreak)
        return std::nullopt;
    segs.push_back({text.substr(segStart), {}});

    // 1. Collapsed lookup (START.SCN auto-wrapped a single scenario line by inserting `_r`)
    std::string collapsed;
    collapsed.reserve(text.size());
    for (const auto& seg : segs)
        collapsed.append(seg.Text);
    if (!collapsed.empty() && collapsed != text)
    {
        if (auto mapped = LookupWithCrlf(collapsed, speakerFirst))
            return mapped;
        if (auto stripped = StripShiinaRuby(collapsed))
            if (auto mapped = LookupWithCrlf(*stripped, speakerFirst))
                return mapped;
    }

    // 2. Replace `_r` with `\n` lookup (if translator encoded line breaks as `\n`)
    std::string asLf;
    asLf.reserve(text.size());
    for (size_t k = 0; k < segs.size(); ++k)
    {
        if (k > 0)
            asLf.push_back('\n');
        asLf.append(segs[k].Text);
    }
    if (auto mapped = LookupWithCrlf(asLf, speakerFirst))
    {
        // Convert `\n` back into ShiinaRio `_r` breaks
        std::string out;
        out.reserve(mapped->size() + 8);
        for (char c : *mapped)
        {
            if (c == '\n')
                out.append("_r");
            else if (c != '\r')
                out.push_back(c);
        }
        return out;
    }

    // 3. Per-segment fallback (e.g. `【陽人】_r「おはよう」`)
    bool changed = false;
    std::string out;
    out.reserve(text.size() + 16);
    for (const auto& seg : segs)
    {
        if (!seg.Text.empty() && !IsAlreadyTranslated(seg.Text))
        {
            if (auto mapped = ResolveWhole(seg.Text, speakerFirst))
            {
                if (*mapped != seg.Text)
                {
                    changed = true;
                    out.append(*mapped);
                    out.append(seg.BreakToken);
                    continue;
                }
            }
        }
        out.append(seg.Text);
        out.append(seg.BreakToken);
    }
    if (changed && out != text)
        return out;
    return std::nullopt;
}

std::optional<std::string> TextHook::ResolveInlineControls(std::string_view text, bool speakerFirst) const
{
    struct Part
    {
        bool IsControl;
        std::string_view Slice;
    };
    std::vector<Part> parts;
    size_t segStart = 0;
    bool hasControl = false;
    for (size_t i = 0; i < text.size();)
    {
        bool isRuby = false;
        bool isBreak = false;
        size_t len = MatchShiinaControlAt(text, i, &isRuby, &isBreak);
        if (len > 0 && !isRuby && !isBreak)
        {
            if (i > segStart)
                parts.push_back({false, text.substr(segStart, i - segStart)});
            parts.push_back({true, text.substr(i, len)});
            hasControl = true;
            i += len;
            segStart = i;
            continue;
        }
        i += len > 0 ? len : Utf8Step(text, i);
    }
    if (!hasControl)
        return std::nullopt;
    if (segStart < text.size())
        parts.push_back({false, text.substr(segStart)});

    bool changed = false;
    std::string out;
    out.reserve(text.size() + 16);
    for (const auto& part : parts)
    {
        if (part.IsControl)
        {
            out.append(part.Slice);
            continue;
        }
        if (!part.Slice.empty() && !IsAlreadyTranslated(part.Slice))
        {
            if (auto mapped = ResolveWhole(part.Slice, speakerFirst))
            {
                if (*mapped != part.Slice)
                {
                    changed = true;
                    out.append(*mapped);
                    continue;
                }
            }
        }
        out.append(part.Slice);
    }
    if (changed && out != text)
        return out;
    return std::nullopt;
}

std::optional<std::string> TextHook::ResolveCore(std::string_view core, bool speakerFirst, bool checkDirect) const
{
    if (core.empty() || IsAlreadyTranslated(core))
        return std::nullopt;
    if (checkDirect)
        if (auto mapped = LookupWithCrlf(core, speakerFirst))
            return mapped;
    if (auto mapped = LookupSpeakerBrackets(core))
        return mapped;

    auto peeled = PeelShiinaControls(core);
    if (!peeled.Core.empty() && peeled.Core != core)
    {
        if (auto mapped = ResolveCore(peeled.Core, speakerFirst, true))
            return std::string(peeled.Lead) + *mapped + std::string(peeled.Trail);
    }

    if (auto stripped = StripShiinaRuby(core))
    {
        if (auto mapped = LookupWithCrlf(*stripped, speakerFirst))
            return mapped;
        if (auto mapped = LookupSpeakerBrackets(*stripped))
            return mapped;
    }

    if (auto mapped = ResolveWithSoftBreaks(core, speakerFirst))
        return mapped;
    if (auto mapped = ResolveInlineControls(core, speakerFirst))
        return mapped;
    return std::nullopt;
}

std::optional<std::string> TextHook::ResolveWhole(std::string_view text, bool speakerFirst) const
{
    if (text.empty() || IsAlreadyTranslated(text))
        return std::nullopt;
    if (auto mapped = LookupWithCrlf(text, speakerFirst))
        return mapped;

    auto ws = SplitOuterWhitespace(text);
    if (ws.Core.empty())
        return std::nullopt;
    if (auto mapped = ResolveCore(ws.Core, speakerFirst, ws.Core != text))
        return std::string(ws.Lead) + *mapped + std::string(ws.Trail);
    return std::nullopt;
}

std::optional<std::string> TextHook::ResolveMultiline(std::string_view text) const
{
    if (text.find('\n') == std::string_view::npos)
        return std::nullopt;
    std::string normStorage;
    std::string_view source = text;
    if (text.find("\r\n") != std::string_view::npos)
    {
        normStorage = NormalizeCrlf(text);
        source = normStorage;
    }

    size_t nonEmpty = 0;
    std::vector<std::string_view> lines;
    for (size_t pos = 0; pos <= source.size();)
    {
        size_t nl = source.find('\n', pos);
        if (nl == std::string_view::npos)
            nl = source.size();
        std::string_view line = source.substr(pos, nl - pos);
        lines.push_back(line);
        if (!SplitOuterWhitespace(line).Core.empty())
            ++nonEmpty;
        if (nl == source.size())
            break;
        pos = nl + 1;
    }
    if (nonEmpty < 2)
        return std::nullopt;

    bool changed = false;
    std::string out;
    out.reserve(source.size() + 32);
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (i > 0)
            out.push_back('\n');
        if (!lines[i].empty() && !IsAlreadyTranslated(lines[i]))
        {
            if (auto mapped = ResolveWhole(lines[i], false))
            {
                if (*mapped != lines[i])
                {
                    changed = true;
                    out.append(*mapped);
                    continue;
                }
            }
        }
        out.append(lines[i]);
    }
    if (changed && out != text)
        return out;
    return std::nullopt;
}

std::optional<std::string> TextHook::ResolveText(std::string_view utf8, std::string_view id) const
{
    if (!m_active || utf8.empty())
        return std::nullopt;
    if (!id.empty())
    {
        if (auto byId = ResolveById(id))
        {
            if (*byId == utf8)
                return std::nullopt;
            RecordRuntimeOutput(*byId);
            return byId;
        }
    }
    if (IsAlreadyTranslated(utf8))
        return std::nullopt;

    auto resolved = ResolveWhole(utf8, false);
    if (!resolved)
        resolved = ResolveMultiline(utf8);
    if (!resolved || *resolved == utf8)
        return std::nullopt;
    RecordRuntimeOutput(*resolved);
    return resolved;
}

std::optional<std::string> TextHook::ResolveSpeaker(std::string_view utf8) const
{
    if (!m_active || utf8.empty() || IsAlreadyTranslated(utf8))
        return std::nullopt;
    auto resolved = ResolveWhole(utf8, true);
    if (!resolved || *resolved == utf8)
        return std::nullopt;
    RecordRuntimeOutput(*resolved);
    return resolved;
}

std::optional<std::string> TextHook::ResolveTitle(std::string_view utf8) const
{
    return ResolveText(utf8);
}

} // namespace openshiina::Text
