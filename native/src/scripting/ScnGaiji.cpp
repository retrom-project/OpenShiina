// C# Scripting/ScnGaiji.cs (see ScnGaiji.h)
#include "scripting/ScnGaiji.h"

#include <optional>

#include "text/Text.h"
#include "text/Unicode.h"

namespace openshiina::scripting {

namespace {

// Lead bytes Shift-JIS (cp932) leaves free; trail bytes 40-7E and 80-FC (188 a lead)
constexpr uint8_t kLeads[] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0x85, 0x86, 0xEB, 0xEC, 0xEF};

/// A text element in Shift-JIS: its bytes, or none when Shift-JIS has no such character (or they
/// would be more than four bytes).
std::optional<Bytes> Encode(const std::u32string& element)
{
    Bytes bytes;
    for (char32_t c : element)
    {
        int code = Text::Cp932Code(c);
        if (code < 0)
            return std::nullopt;
        if (code > 0xFF)
            bytes.push_back(uint8_t(code >> 8));
        bytes.push_back(uint8_t(code));
    }
    if (bytes.size() > 4 || bytes.empty())
        return std::nullopt;
    return bytes;
}

// Punctuation Shift-JIS has only as full-width characters, which a line of Latin text draws as its
// letters, with their own advances ("vai “Hiệp sĩ đoàn” chúng", not a full-width cell each)
constexpr char32_t kLatinPunctuation[] = U"“”‘’…–—";

/// East Asian full-width / CJK ideograph, kana, hangul, or fullwidth form: rendered as a single
/// full-width cell (Kind::Wide), never paired 2-per-code with neighbors.
bool IsWideCjk(char32_t c)
{
    return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF) || (c >= 0xF900 && c <= 0xFAFF)
        || (c >= 0xFE10 && c <= 0xFE1F) || (c >= 0xFE30 && c <= 0xFE6F) || (c >= 0xFF01 && c <= 0xFF60)
        || (c >= 0xFFE0 && c <= 0xFFE6) || (c >= 0x20000 && c <= 0x3FFFF);
}

bool IsAsciiChar(const std::u32string& e, char32_t ch) { return e.size() == 1 && e[0] == ch; }
bool IsAsciiDigit(const std::u32string& e) { return e.size() == 1 && e[0] >= U'0' && e[0] <= U'9'; }
bool IsAsciiLower(const std::u32string& e) { return e.size() == 1 && e[0] >= U'a' && e[0] <= U'z'; }
bool IsAsciiAlpha(const std::u32string& e)
{
    return e.size() == 1 && ((e[0] >= U'A' && e[0] <= U'Z') || (e[0] >= U'a' && e[0] <= U'z'));
}
bool IsAsciiWord(const std::u32string& e) { return IsAsciiAlpha(e) || IsAsciiDigit(e) || IsAsciiChar(e, U'_'); }

bool ScanDigits(const std::vector<std::u32string>& elements, size_t& pos)
{
    size_t start = pos;
    while (pos < elements.size() && IsAsciiDigit(elements[pos]))
        ++pos;
    return pos > start;
}

bool ScanCommaDigits(const std::vector<std::u32string>& elements, size_t& pos, int minCount, int maxCount)
{
    size_t cur = pos;
    for (int k = 0; k < maxCount; ++k)
    {
        if (k > 0)
        {
            if (cur >= elements.size() || !IsAsciiChar(elements[cur], U','))
                return k >= minCount ? (pos = cur, true) : false;
            ++cur;
        }
        if (!ScanDigits(elements, cur))
            return k >= minCount ? (pos = (k > 0 ? cur - 1 : cur), true) : false;
    }
    pos = cur;
    return true;
}

void EmitRawAscii(const std::vector<std::u32string>& elements, size_t from, size_t to, Bytes& output)
{
    for (size_t k = from; k < to; ++k)
        output.push_back(uint8_t(elements[k][0]));
}

ScnGaiji::Kind ClassifyText(const std::string& text)
{
    if (text.empty())
        return ScnGaiji::Kind::End;
    if (text == " ")
        return ScnGaiji::Kind::Space;
    std::u32string cps = Text::Utf8ToCodePoints(text);
    if (cps.size() == 1 && (IsWideCjk(cps[0]) || cps[0] == 0x00B7))
        return ScnGaiji::Kind::Wide;
    return ScnGaiji::Kind::Letters;
}

/// A line of Latin text: it has an ASCII letter or a non-CJK character Shift-JIS lacks, and is not
/// a CJK line (so CJK lines keep full-width quotes/ellipses as Shift-JIS instead of Latin glyphs).
template <class Elements> bool IsLatin(const Elements& elements)
{
    bool hasLatin = false;
    bool hasCjk = false;
    for (const std::u32string& e : elements)
    {
        if (e.size() == 1 && IsWideCjk(e[0]))
        {
            hasCjk = true;
            continue;
        }
        if (e.size() == 1 && ((e[0] >= U'A' && e[0] <= U'Z') || (e[0] >= U'a' && e[0] <= U'z')))
            hasLatin = true;
        else if (!(e.size() == 1 && e[0] < 0x80) && !Encode(e))
            hasLatin = true;
    }
    return hasLatin && !hasCjk;
}

/// char.IsWhiteSpace
bool IsWhiteSpace(char32_t c)
{
    return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029
        || c == 0x202F || c == 0x205F || c == 0x3000;
}

/// string.Trim
std::u32string Trim(const std::u32string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && IsWhiteSpace(s[a]))
        a++;
    while (b > a && IsWhiteSpace(s[b - 1]))
        b--;
    return s.substr(a, b - a);
}

} // namespace

ScnGaiji::ScnGaiji()
{
    m_end = CodeFor("");
}

ScnGaiji::Kind ScnGaiji::KindOf(int code) const
{
    auto found = m_kinds.find(code);
    return found == m_kinds.end() ? Kind::None : found->second;
}

const std::vector<int>& ScnGaiji::OverflowCodes()
{
    static const std::vector<int> pool = [] {
        auto isPrimaryLead = [](uint8_t lead) {
            for (uint8_t k : kLeads)
                if (k == lead)
                    return true;
            return false;
        };
        std::vector<int> out;
        out.reserve(1024);
        for (int lead = 0x81; lead <= 0xFC; ++lead)
        {
            if (lead > 0x9F && lead < 0xE0)
                continue;
            if (lead == 0xED || lead == 0xEE || isPrimaryLead(uint8_t(lead)))
                continue;
            for (int trail = 0x40; trail <= 0xFC; ++trail)
            {
                if (trail == 0x7F)
                    continue;
                if (!Text::HasCp932Pair(uint8_t(lead), uint8_t(trail)))
                    out.push_back((lead << 8) | trail);
            }
        }
        return out;
    }();
    return pool;
}

int ScnGaiji::CodeFor(const std::string& text)
{
    if (auto found = m_codes.find(text); found != m_codes.end())
        return found->second;
    int n = int(m_codes.size());
    int code = -1;
    if (n < Codes)
    {
        int trail = n % 188;
        code = kLeads[n / 188] << 8 | (trail < 63 ? 0x40 + trail : 0x80 + trail - 63);
    }
    else
    {
        const auto& extra = OverflowCodes();
        size_t idx = size_t(n - Codes);
        if (idx >= extra.size())
            return -1;
        code = extra[idx];
    }
    m_codes[text] = code;
    m_texts[code] = text;
    m_kinds[code] = ClassifyText(text);
    return code;
}

Bytes ScnGaiji::Scenario(const Bytes& utf8)
{
    std::u32string text = Text::Nfc(Text::Utf8ToCodePoints(std::string_view(reinterpret_cast<const char*>(utf8.data()) + 3, utf8.size() - 3)));
    Bytes output;
    output.reserve(text.size() * 2);
    size_t start = 0;
    while (start < text.size())
    {
        size_t end = text.find(U'\n', start);
        end = end == std::u32string::npos ? text.size() : end + 1;
        std::u32string line = text.substr(start, end - start);
        std::u32string body = Trim(line);
        size_t lineEnd = line.size();
        while (lineEnd > 0 && (line[lineEnd - 1] == U'\r' || line[lineEnd - 1] == U'\n'))
            lineEnd--;
        if (!body.empty() && body[0] != U';' && body[0] != U'$' && body[0] != U'【')
            Message(line.substr(0, lineEnd), output, true);
        else if (!body.empty() && body[0] == U'【')
            Speaker(line.substr(0, lineEnd), output);
        else
            Plain(line.substr(0, lineEnd), output);
        for (size_t k = lineEnd; k < line.size(); k++)
            output.push_back(uint8_t(line[k]));
        start = end;
    }
    return output;
}

Bytes ScnGaiji::Text(const std::string& text)
{
    Bytes output;
    Message(Text::Nfc(Text::Utf8ToCodePoints(text)), output, true, false);
    return output;
}

Bytes ScnGaiji::MessageLine(const std::string& text, bool protectLeadingDirective)
{
    Bytes output;
    Message(Text::Nfc(Text::Utf8ToCodePoints(text)), output, true, protectLeadingDirective, /*endOnlyIfLatin=*/true);
    return output;
}

std::string ScnGaiji::DecodeToUtf8(const uint8_t* data, size_t length, Text::Encoding enc) const
{
    if (!data || length == 0)
        return {};
    if (m_texts.empty() || enc == Text::Encoding::Utf8)
        return Text::ToUtf8(data, length, enc);

    std::string out;
    out.reserve(length + length / 2);
    for (size_t i = 0; i < length;)
    {
        uint8_t b = data[i];
        if (Text::IsLeadByte(b, enc) && i + 1 < length)
        {
            int code = (int(b) << 8) | int(data[i + 1]);
            if (auto it = m_texts.find(code); it != m_texts.end())
            {
                out.append(it->second);
                i += 2;
                continue;
            }
            out.append(Text::ToUtf8(data + i, 2, enc));
            i += 2;
            continue;
        }
        out.append(Text::ToUtf8(data + i, 1, enc));
        ++i;
    }
    return out;
}

void ScnGaiji::Speaker(const std::u32string& line, Bytes& output)
{
    // A speaker line ("【name】", "【shown/internal】", or "【name】,1"): the shown name as a
    // message's letters, and "/" or anything after "】" as a command's (ASCII as it is), for the
    // scripts to split there and parse voice, name plates, or trailing flags.
    size_t slash = line.find(U'/');
    size_t close = line.find(U'】');
    size_t split = std::u32string::npos;
    if (slash != std::u32string::npos && (close == std::u32string::npos || slash < close))
        split = slash;
    else if (close != std::u32string::npos && close + 1 < line.size())
        split = close + 1;
    if (split == std::u32string::npos)
    {
        Message(line, output, false);
        return;
    }
    Message(line.substr(0, split), output, false);
    Plain(line.substr(split), output);
}

void ScnGaiji::Plain(const std::u32string& line, Bytes& output)
{
    // A comment, command or speaker line: Shift-JIS, ASCII as it is, gaiji for what Shift-JIS lacks
    for (const std::u32string& element : Text::TextElements(line))
    {
        if (element.size() == 1 && element[0] < 0x80)
            output.push_back(uint8_t(element[0]));
        else if (auto bytes = Encode(element))
            output.insert(output.end(), bytes->begin(), bytes->end());
        else
            AddCode(Text::CodePointsToUtf8(element), output);
    }
}

bool ScnGaiji::TryEmitControlCode(const std::vector<std::u32string>& elements, size_t& index, Bytes& ctrl, bool& isLineBreak)
{
    isLineBreak = false;
    if (index + 1 >= elements.size() || !IsAsciiChar(elements[index], U'_') || elements[index + 1].size() != 1 || elements[index + 1][0] >= 0x80)
        return false;

    const char32_t cmd = elements[index + 1][0];
    size_t pos = index + 2;

    // _r / _r! : explicit line break (guard against English snake_case like "foo_red")
    if (cmd == U'r')
    {
        if (index > 0 && IsAsciiWord(elements[index - 1]) && pos < elements.size() && IsAsciiLower(elements[pos]))
            return false;
        if (pos < elements.size() && IsAsciiChar(elements[pos], U'!'))
            ++pos;
        EmitRawAscii(elements, index, pos, ctrl);
        index = pos;
        isLineBreak = true;
        return true;
    }

    // _t!<slot>[,<num>]*[,<payload>/] | _t/<num> | _t<num>
    if (cmd == U't')
    {
        if (pos < elements.size() && IsAsciiChar(elements[pos], U'!'))
        {
            size_t p = pos + 1;
            if (!ScanDigits(elements, p))
                return false;
            // Find any '/' later on the same line (used by text slots such as _t!250,a,b,ruby/).
            size_t nextSlash = std::u32string::npos;
            for (size_t k = p; k < elements.size(); ++k)
            {
                if (IsAsciiChar(elements[k], U'/'))
                {
                    nextSlash = k;
                    break;
                }
            }
            // Consume numeric arguments (,<digits>) without stealing a digit-prefixed ruby payload
            // like ",12月/" before a terminating '/'.
            while (p + 1 < elements.size() && IsAsciiChar(elements[p], U',') && IsAsciiDigit(elements[p + 1]))
            {
                size_t p2 = p + 1;
                ScanDigits(elements, p2);
                if (nextSlash != std::u32string::npos && p2 < nextSlash && !IsAsciiChar(elements[p2], U','))
                    break;
                p = p2;
            }
            if (p < elements.size() && IsAsciiChar(elements[p], U'/'))
            {
                ++p;
                EmitRawAscii(elements, index, p, ctrl);
                index = p;
                return true;
            }
            if (p < elements.size() && IsAsciiChar(elements[p], U',') && nextSlash != std::u32string::npos && p < nextSlash)
            {
                EmitRawAscii(elements, index, p + 1, ctrl);
                for (size_t k = p + 1; k < nextSlash; ++k)
                {
                    const std::u32string& e = elements[k];
                    if (e.size() == 1 && e[0] < 0x80)
                        ctrl.push_back(uint8_t(e[0]));
                    else if (auto bytes = Encode(e))
                        ctrl.insert(ctrl.end(), bytes->begin(), bytes->end());
                    else
                        AddCode(Text::CodePointsToUtf8(e), ctrl);
                }
                ctrl.push_back('/');
                index = nextSlash + 1;
                return true;
            }
            EmitRawAscii(elements, index, p, ctrl);
            index = p;
            return true;
        }
        if (pos < elements.size() && IsAsciiChar(elements[pos], U'/'))
        {
            size_t p = pos + 1;
            if (!ScanDigits(elements, p))
                return false;
            EmitRawAscii(elements, index, p, ctrl);
            index = p;
            return true;
        }
        if (ScanDigits(elements, pos))
        {
            EmitRawAscii(elements, index, pos, ctrl);
            index = pos;
            return true;
        }
        return false;
    }

    // Parameterized ShiinaRio text control codes (ScnVm.Text.cpp ControlCode)
    size_t endPos = pos;
    bool matched = false;
    switch (cmd)
    {
    case U'w':
    case U'W':
    case U's':
    case U'H':
    case U'h':
    case U'f':
    case U'I':
    case U'o':
    case U'a':
    case U'e':
    case U'l':
    case U'n':
    case U'R':
    case U'Y':
    case U'L':
    case U'B':
        matched = ScanDigits(elements, endPos);
        break;
    case U'q':
        if (pos < elements.size() && (IsAsciiChar(elements[pos], U'+') || IsAsciiChar(elements[pos], U'-')))
        {
            endPos = pos + 1;
            matched = true;
        }
        else
            matched = ScanDigits(elements, endPos);
        break;
    case U'x':
    case U'y':
        if (endPos < elements.size() && (IsAsciiChar(elements[endPos], U'+') || IsAsciiChar(elements[endPos], U'-')))
            ++endPos;
        matched = ScanDigits(elements, endPos);
        break;
    case U'X':
        if (pos < elements.size() && IsAsciiChar(elements[pos], U'Z'))
        {
            endPos = pos + 1;
            matched = ScanDigits(elements, endPos);
        }
        else
            matched = ScanCommaDigits(elements, endPos, 1, 2);
        break;
    case U'd':
    case U'g':
    case U'p':
        matched = ScanCommaDigits(elements, endPos, 1, 2);
        break;
    case U'c':
    case U'b':
        if (pos < elements.size() && IsAsciiChar(elements[pos], U'a'))
        {
            endPos = pos + 1;
            matched = ScanDigits(elements, endPos);
        }
        else
            matched = ScanCommaDigits(elements, endPos, 3, 4);
        break;
    case U'S':
        if (pos < elements.size() && IsAsciiChar(elements[pos], U'a'))
        {
            endPos = pos + 1;
            matched = ScanDigits(elements, endPos);
        }
        else
            matched = ScanCommaDigits(elements, endPos, 5, 6);
        break;
    case U'E':
        matched = ScanCommaDigits(elements, endPos, 5, 5);
        break;
    case U'u':
        matched = ScanCommaDigits(elements, endPos, 3, 3);
        break;
    case U'i':
        if (pos + 1 < elements.size() && IsAsciiChar(elements[pos], U'/') && IsAsciiChar(elements[pos + 1], U'/'))
        {
            endPos = pos + 2;
            matched = true;
        }
        else
            matched = ScanDigits(elements, endPos);
        break;
    default:
        break;
    }
    if (!matched)
        return false;
    EmitRawAscii(elements, index, endPos, ctrl);
    index = endPos;
    return true;
}

void ScnGaiji::Message(const std::u32string& line, Bytes& output, bool end, bool protectLeadingDirective, bool endOnlyIfLatin)
{
    // A message line (or a speaker's): ShiinaRio inline "_" control codes stay raw ASCII; what
    // Shift-JIS has stays Shift-JIS (except ASCII, Latin punctuation on Latin lines, and a leading
    // directive character '【'/';'/'$' when protectLeadingDirective is set); single full-width CJK
    // characters become unpaired Kind::Wide gaiji; proportional Latin/ASCII letters pair two a
    // code (Kind::Letters); End after a message.
    std::string pending;
    bool hasPending = false;
    bool emittedProportional = false;
    bool seenNonSpace = false;
    auto flush = [&] {
        if (hasPending)
        {
            AddCode(pending, output);
            emittedProportional = true;
        }
        hasPending = false;
    };
    auto elements = Text::TextElements(line);
    bool latin = IsLatin(elements);
    for (size_t i = 0; i < elements.size();)
    {
        if (IsAsciiChar(elements[i], U'_'))
        {
            Bytes ctrl;
            bool isLineBreak = false;
            size_t nextIndex = i;
            if (TryEmitControlCode(elements, nextIndex, ctrl, isLineBreak))
            {
                flush();
                if (isLineBreak && emittedProportional)
                {
                    AddCode("", output);
                    emittedProportional = false;
                }
                output.insert(output.end(), ctrl.begin(), ctrl.end());
                i = nextIndex;
                seenNonSpace = true;
                continue;
            }
        }
        const std::u32string& e = elements[i++];
        const bool isWs = e.size() == 1 && IsWhiteSpace(e[0]);
        const bool isFirstNonSpace = !seenNonSpace && !isWs;
        if (!isWs)
            seenNonSpace = true;

        // Protect a translated dialogue line whose first non-whitespace character is '【', ';', or '$'
        // from being misparsed by START.SCN as a speaker directive, comment, or command line.
        if (protectLeadingDirective && isFirstNonSpace && e.size() == 1
            && (e[0] == U'【' || e[0] == U';' || e[0] == U'$'))
        {
            flush();
            AddCode(Text::CodePointsToUtf8(e), output);
            if (e[0] != U'【')
                emittedProportional = true;
            continue;
        }

        bool ascii = e.size() == 1 && e[0] < 0x80;
        bool letter = latin && e.size() == 1 && std::u32string_view(kLatinPunctuation).find(e[0]) != std::u32string_view::npos;
        if (!ascii && !letter)
            if (auto bytes = Encode(e))
            {
                flush();
                output.insert(output.end(), bytes->begin(), bytes->end());
                continue;
            }
        if (e == U" " || e == U"\t")
        {
            flush();
            AddCode(" ", output);
            emittedProportional = true;
            continue;
        }
        // Full-width East Asian / CJK characters (and non-ASCII symbols on CJK lines) are emitted
        // one character per gaiji code and never paired with neighboring characters.
        if (!ascii && (!latin || (e.size() == 1 && IsWideCjk(e[0]))))
        {
            flush();
            AddCode(Text::CodePointsToUtf8(e), output);
            continue;
        }
        std::string element = Text::CodePointsToUtf8(e);
        if (hasPending && PairsLeft(pending + element))
        {
            AddCode(pending + element, output);
            emittedProportional = true;
            hasPending = false;
        }
        else
        {
            flush();
            pending = element;
            hasPending = true;
        }
    }
    flush();
    if (end && (!endOnlyIfLatin || latin))
        AddCode("", output);
}

void ScnGaiji::AddCode(const std::string& text, Bytes& output)
{
    int code = CodeFor(text);
    if (code < 0)
    {
        m_missing++;
        output.push_back(0x81); // no code left: a full-width "?"
        output.push_back(0x48);
        return;
    }
    output.push_back(uint8_t(code >> 8));
    output.push_back(uint8_t(code));
}

} // namespace openshiina::scripting
