// Native C++ unit & integration tests for Retrom .retrom/ patch overlay isolation,
// strict precedence (loose / translation / PK02 / overlay WAR > base WAR),
// multi-root ordering, and CP932 base archive member-name preservation under GBK/Big5/UTF-8.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "archives/EncryptionScheme.h"
#include "game/GameData.h"
#include "io/Binary.h"
#include "platform/Files.h"
#include "scripting/ScnGaiji.h"
#include "text/Text.h"

namespace fs = std::filesystem;
using namespace openshiina;
using namespace openshiina::archives;
using namespace openshiina::game;

namespace {

void Require(bool cond, const char* msg)
{
    if (!cond)
    {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(1);
    }
}

void WriteFileBytes(const fs::path& path, const Bytes& data)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    Require(out.good(), "failed to open output file");
    out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    Require(out.good(), "failed to write output file");
}

void WriteFileText(const fs::path& path, const std::string& text)
{
    WriteFileBytes(path, Bytes(text.begin(), text.end()));
}

void AppendU32(Bytes& out, uint32_t v)
{
    out.push_back(uint8_t(v & 0xFF));
    out.push_back(uint8_t((v >> 8) & 0xFF));
    out.push_back(uint8_t((v >> 16) & 0xFF));
    out.push_back(uint8_t((v >> 24) & 0xFF));
}

void AppendU64(Bytes& out, uint64_t v)
{
    AppendU32(out, uint32_t(v & 0xFFFFFFFFu));
    AppendU32(out, uint32_t(v >> 32));
}

/// Builds a valid uncompressed WARC 1.1 archive (16-byte raw entry names).
Bytes BuildWarc11(const std::vector<std::pair<std::string, std::string>>& entries)
{
    Bytes out;
    const char header[8] = {'W', 'A', 'R', 'C', ' ', '1', '.', '1'};
    out.insert(out.end(), header, header + 8);
    AppendU32(out, 0); // placeholder for XOR'd indexOffset

    struct Record
    {
        std::string RawName;
        uint32_t Offset;
        uint32_t Size;
    };
    std::vector<Record> records;
    for (const auto& [name, content] : entries)
    {
        Require(name.size() <= 16, "WARC 1.1 test entry name must be <= 16 bytes");
        uint32_t off = uint32_t(out.size());
        out.insert(out.end(), content.begin(), content.end());
        records.push_back({name, off, uint32_t(content.size())});
    }

    uint32_t indexOffset = uint32_t(out.size());
    uint32_t encodedIndexOffset = indexOffset ^ 0xF182AD82u;
    out[8] = uint8_t(encodedIndexOffset & 0xFF);
    out[9] = uint8_t((encodedIndexOffset >> 8) & 0xFF);
    out[10] = uint8_t((encodedIndexOffset >> 16) & 0xFF);
    out[11] = uint8_t((encodedIndexOffset >> 24) & 0xFF);

    for (const auto& r : records)
    {
        size_t start = out.size();
        out.resize(start + 16, 0);
        std::memcpy(out.data() + start, r.RawName.data(), r.RawName.size());
        AppendU32(out, r.Offset);
        AppendU32(out, r.Size);
        AppendU32(out, r.Size);
        AppendU64(out, 0);
        AppendU32(out, 0);
    }
    // WARC 1.1 Decoder::XorIndex XORs each 32-bit LE word of the index with indexOffset.
    for (size_t pos = indexOffset; pos + 4 <= out.size(); pos += 4)
        LittleEndian::Xor(out.data() + pos, indexOffset);
    return out;
}

/// Builds a valid uncompressed (Kind=0) PK02 archive.
Bytes BuildPk02(const std::vector<std::pair<std::string, std::string>>& entries)
{
    Bytes out;
    out.insert(out.end(), {'P', 'K', '0', '2'});
    AppendU64(out, 0); // placeholder for footerOff

    struct Rec
    {
        std::string Name;
        uint64_t Offset;
        uint64_t Size;
    };
    std::vector<Rec> recs;
    for (const auto& [name, content] : entries)
    {
        uint64_t off = out.size();
        out.insert(out.end(), content.begin(), content.end());
        recs.push_back({name, off, content.size()});
    }

    uint64_t tableOff = out.size();
    for (const auto& r : recs)
    {
        AppendU64(out, r.Size);
        AppendU64(out, r.Offset);
        out.push_back(0); // Kind = 0 (uncompressed)
        out.insert(out.end(), r.Name.begin(), r.Name.end());
        out.push_back(0);
    }

    uint64_t footerOff = out.size();
    AppendU64(out, 0);
    AppendU64(out, recs.size());
    AppendU64(out, 0);
    AppendU64(out, tableOff);

    for (int i = 0; i < 8; ++i)
        out[4 + i] = uint8_t((footerOff >> (i * 8)) & 0xFF);
    return out;
}

std::string AsString(const Bytes& b)
{
    return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

struct TempDirGuard
{
    fs::path Path;
    explicit TempDirGuard(fs::path p) : Path(std::move(p)) {}
    ~TempDirGuard()
    {
        std::error_code ec;
        fs::remove_all(Path, ec);
    }
};

} // namespace

int main()
{
    const fs::path root = fs::temp_directory_path() / "openshiina_overlaycheck_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    TempDirGuard cleanup(root);

    // Base game files (with non-ASCII CP932 member names:
    //   "bg_\x8D\xF7.s25" = "bg_桜.s25" in Shift-JIS
    //   "e_\x95\x5C.s25"  = "e_表.s25" in Shift-JIS, trail byte 0x5C = '\')
    const std::string sjisSakura = std::string("bg_") + "\x8D\xF7" + ".s25";
    const std::string sjisHyou = std::string("e_") + "\x95\x5C" + ".s25";
    const std::string gbkTitle = std::string("cg_") + "\xB1\xEA\xCC\xE2" + ".s25"; // GBK "cg_标题.s25"

    WriteFileText(root / "RIO.INI", "[RIO SHIINA v2.47]\nArc=BASE.WAR\nWindowWidth=640\nWindowHeight=480\n");
    WriteFileText(root / "mv" / "op.mpg", "BASE_MOVIE");
    WriteFileText(root / "Font" / "base.ttf", "BASE_FONT");
    WriteFileText(root / "translation" / "TRANS.TXT", "BASE_TRANS");

    WriteFileBytes(root / "BASE.WAR", BuildWarc11({
        {"START.TXT", "BASE_START"},
        {"LOOSE_WIN.TXT", "BASE_LOOSE_WIN"},
        {"PK02_WIN.TXT", "BASE_PK02_WIN"},
        {"WAR_REPL.TXT", "BASE_WAR_REPL"},
        {"CG_JP.S25", "BASE_CG_JP"},
        {"FONT.S25", "BASE_FONT_CG"},
        {sjisSakura, "BASE_SAKURA_CG"},
        {sjisHyou, "BASE_HYOU_CG"},
    }));
    WriteFileBytes(root / "ALT.WAR", BuildWarc11({
        {"SUPP_WIN.TXT", "BASE_ALT_SUPP"},
        {"ALT_ONLY.TXT", "BASE_ALT_ONLY"},
    }));

    // Retrom metadata & patches under .retrom/
    WriteFileText(root / ".retrom" / "launches" / "chs.json", "{\"kind\":\"SHIINA_RESOURCE_PATCH\",\"version\":1}");

    const fs::path chs = root / ".retrom" / "patches" / "chs";
    WriteFileText(chs / "RIO.INI", "[RIO SHIINA v2.47]\nArc=BASE.WAR\nWindowWidth=800\nWindowHeight=600\n");
    WriteFileText(chs / "LOOSE_WIN.TXT", "CHS_LOOSE_WIN");
    WriteFileText(chs / "mv_cn" / "op.mpg", "CHS_MOVIE");
    WriteFileText(chs / "Font" / "patch.ttf", "CHS_FONT_FILE");
    WriteFileText(chs / "font.ttf", "NOT_A_S25_ASSET");
    WriteFileText(chs / "translation" / "TRANS.TXT", "CHS_TRANS");
    WriteFileBytes(chs / "sjs.pk2", BuildPk02({
        {"LOOSE_WIN.TXT", "CHS_PK02_SHADOWED_BY_LOOSE"},
        {"PK02_WIN.TXT", "CHS_PK02_WIN"},
        {"TIER_TEST.TXT", "CHS_PK02_TIER"},
    }));
    WriteFileBytes(chs / "BASE.WAR", BuildWarc11({
        {"LOOSE_WIN.TXT", "CHS_WAR_SHADOWED_BY_LOOSE"},
        {"PK02_WIN.TXT", "CHS_WAR_SHADOWED_BY_PK02"},
        {"WAR_REPL.TXT", "CHS_WAR_REPL"},
        {gbkTitle, "CHS_GBK_TITLE_CG"},
    }));
    WriteFileBytes(chs / "SUPP_CHS.WAR", BuildWarc11({
        {"SUPP_WIN.TXT", "CHS_SUPP_WIN"},
        {"SUPP_ONLY.TXT", "CHS_SUPP_ONLY"},
    }));

    // Second (inactive during chs-only) overlay under .retrom/patches/other
    const fs::path other = root / ".retrom" / "patches" / "other";
    WriteFileText(other / "RIO.INI", "[RIO SHIINA v2.47]\nWindowWidth=1024\nWindowHeight=768\n");
    WriteFileText(other / "OTHER_ONLY.TXT", "OTHER_LOOSE");
    WriteFileBytes(other / "OTHER.WAR", BuildWarc11({
        {"TIER_TEST.TXT", "OTHER_WAR_TIER"},
        {"WAR_REPL.TXT", "OTHER_WAR_REPL"},
    }));

    const std::string rootStr = Files::ToUtf8(root);
    auto scheme = EncryptionScheme::Warc110("TestGame");

    // ---- Test 1: Zero-leak .retrom/** isolation when overlayRoots is empty ----
    {
        auto baseIni = GameData::EngineIni(rootStr);
        Require(baseIni.has_value() && baseIni->find(".retrom") == std::string::npos, "base EngineIni must not read .retrom");
        Require(!GameData::ResolvePath(rootStr, ".retrom/launches/chs.json").has_value(), "ResolvePath must block .retrom/launches");
        Require(!GameData::ResolvePath(rootStr, ".retrom/patches/chs/RIO.INI").has_value(), "ResolvePath must block .retrom/patches");

        auto data = GameData::Open(rootStr, scheme);
        Require(data->OverlayFolders().empty(), "empty overlayRoots must mount 0 overlay folders");
        Require(data->OverlayFiles("").empty(), "empty overlayRoots must have 0 overlay files");

        auto ini = data->LooseFile("RIO.INI");
        Require(ini.has_value() && ini->find(".retrom") == std::string::npos, "base LooseFile(RIO.INI) must not leak .retrom");
        Require(!data->LooseFile("mv_cn/op.mpg").has_value(), "inactive overlay movie must be invisible");
        Require(!data->LooseFile("Font/patch.ttf").has_value(), "inactive overlay Font/ must be invisible");
        Require(!data->LooseFile(".retrom/launches/chs.json").has_value(), ".retrom/launches must be invisible");
        Require(!data->LooseFile(".retrom/patches/chs/sjs.pk2").has_value(), ".retrom/patches must be invisible");

        Bytes buf;
        Require(data->Read("LOOSE_WIN.TXT", buf) && AsString(buf) == "BASE_LOOSE_WIN", "base LOOSE_WIN must not be overridden");
        Require(data->Read("PK02_WIN.TXT", buf) && AsString(buf) == "BASE_PK02_WIN", "base PK02_WIN must not be overridden");
        Require(data->Read("WAR_REPL.TXT", buf) && AsString(buf) == "BASE_WAR_REPL", "base WAR_REPL must not be overridden");
        Require(data->Read("SUPP_WIN.TXT", buf) && AsString(buf) == "BASE_ALT_SUPP", "base SUPP_WIN must not be overridden");
        Require(!data->Read("SUPP_ONLY.TXT", buf), "overlay-only SUPP_ONLY must be invisible in base mode");
        Require(!data->Read("OTHER_ONLY.TXT", buf), "other overlay files must be invisible in base mode");
    }

    // ---- Test 2: Strict precedence with active overlayRoots = [".retrom/patches/chs"] ----
    {
        auto ovIni = GameData::EngineIni(rootStr, {".retrom/patches/chs"});
        Require(ovIni.has_value() && ovIni->find(".retrom/patches/chs") != std::string::npos, "active overlay RIO.INI must override base");

        auto data = GameData::Open(rootStr, scheme, {".retrom/patches/chs"});
        Require(data->OverlayFolders().size() == 1, "expected 1 active overlay folder");

        // Inactive .retrom/** still 100% invisible
        Require(!data->LooseFile(".retrom/launches/chs.json").has_value(), ".retrom/launches must remain invisible when overlay active");
        Require(!data->LooseFile(".retrom/patches/other/OTHER_ONLY.TXT").has_value(), "inactive overlay must remain invisible");
        Bytes buf;
        Require(!data->Read("OTHER_ONLY.TXT", buf), "inactive overlay assets must not mount");

        // Active overlay loose search paths (RIO.INI, translation/*, movies, Font/)
        auto ini = data->LooseFile("RIO.INI");
        Require(ini.has_value() && ini->find(".retrom/patches/chs") != std::string::npos, "LooseFile(RIO.INI) must resolve overlay");
        auto trans = data->LooseFile("translation\\TRANS.TXT");
        Require(trans.has_value() && Files::ReadAll(*trans, buf) && AsString(buf) == "CHS_TRANS", "overlay translation/* must override base");
        auto mv = data->LooseFile("mv_cn\\op.mpg");
        Require(mv.has_value() && Files::ReadAll(*mv, buf) && AsString(buf) == "CHS_MOVIE", "overlay loose movie must resolve");
        auto font = data->LooseFile("Font\\patch.ttf");
        Require(font.has_value() && Files::ReadAll(*font, buf) && AsString(buf) == "CHS_FONT_FILE", "overlay Font/ must resolve");

        // Strict tier precedence: Loose > PK02 > Overlay replacement/supplemental WAR > Base WAR
        Require(data->Read("s\\LOOSE_WIN.TXT", buf) && AsString(buf) == "CHS_LOOSE_WIN", "overlay loose must beat overlay PK02/WAR and base WAR");
        Require(data->Read("s\\PK02_WIN.TXT", buf) && AsString(buf) == "CHS_PK02_WIN", "overlay PK02 must beat overlay WAR and base WAR");
        Require(data->Read("WAR_REPL.TXT", buf) && AsString(buf) == "CHS_WAR_REPL", "overlay replacement WAR must beat base WAR");
        Require(data->Read("SUPP_WIN.TXT", buf) && AsString(buf) == "CHS_SUPP_WIN", "overlay supplemental WAR must beat base WAR");
        Require(data->Read("SUPP_ONLY.TXT", buf) && AsString(buf) == "CHS_SUPP_ONLY", "overlay supplemental-only entry must resolve");

        // Mounting a base archive via 00DD must NEVER override an active overlay supplemental/replacement WAR!
        data->Mount("ALT.WAR", true);
        data->Mount("BASE.WAR", true);
        Require(data->Read("SUPP_WIN.TXT", buf) && AsString(buf) == "CHS_SUPP_WIN",
                "overlay supplemental WAR must still beat base ALT.WAR even after Mount(ALT.WAR, true)");
        Require(data->Read("WAR_REPL.TXT", buf) && AsString(buf) == "CHS_WAR_REPL",
                "overlay replacement BASE.WAR must still beat base BASE.WAR after Mount(BASE.WAR, true)");

        // Base-only files and metadata non-shadowing
        Require(data->Read("CG_JP.S25", buf) && AsString(buf) == "BASE_CG_JP", "base-only CG must still load");
        Require(data->Read("ALT_ONLY.TXT", buf) && AsString(buf) == "BASE_ALT_ONLY", "base ALT.WAR entry must still load");
        Require(data->Read("FONT.S25", buf) && AsString(buf) == "BASE_FONT_CG", "overlay font.ttf must NOT shadow base FONT.S25");

        // ---- Test 3: Preserve base CP932 .WAR member-name lookup under GBK, Big5, and UTF-8 ----
        for (Text::Encoding enc : {Text::Encoding::Gbk, Text::Encoding::Big5, Text::Encoding::Utf8})
        {
            Text::SetActiveEncoding(enc);
            const std::string rawSakura = "e\\" + sjisSakura;
            const std::string rawHyou = "e\\" + sjisHyou;
            std::string activeSakura = Text::ToUtf8(rawSakura);
            std::string cp932Sakura = Text::Cp932ToUtf8(rawSakura);
            std::string activeHyou = Text::ToUtf8(rawHyou);
            std::string cp932Hyou = Text::Cp932ToUtf8(rawHyou);

            Require(data->ReadWithEncodingFallback(activeSakura, cp932Sakura, rawSakura, buf) && AsString(buf) == "BASE_SAKURA_CG",
                    "base CP932 bg_桜.s25 must resolve under non-CP932 textEncoding");
            Require(data->ReadWithEncodingFallback(activeHyou, cp932Hyou, rawHyou, buf) && AsString(buf) == "BASE_HYOU_CG",
                    "base CP932 e_表.s25 (0x5C trail byte) must resolve under non-CP932 textEncoding");
            auto sz = data->SizeWithEncodingFallback(activeSakura, cp932Sakura, rawSakura);
            Require(sz.has_value() && *sz == int64_t(std::strlen("BASE_SAKURA_CG")),
                    "SizeWithEncodingFallback must resolve base CP932 entry under non-CP932 textEncoding");
        }
        // GBK-named entry inside overlay WAR under GBK mode
        Text::SetActiveEncoding(Text::Encoding::Gbk);
        const std::string rawGbkTitle = "e\\" + gbkTitle;
        Require(data->ReadWithEncodingFallback(Text::ToUtf8(rawGbkTitle), Text::Cp932ToUtf8(rawGbkTitle), rawGbkTitle, buf)
                    && AsString(buf) == "CHS_GBK_TITLE_CG",
                "overlay GBK-named WAR entry must resolve under GBK mode");
        Text::SetActiveEncoding(Text::Encoding::Cp932);
    }

    // ---- Test 4: Earlier overlayRoots override later overlayRoots ----
    {
        auto data = GameData::Open(rootStr, scheme, {".retrom/patches/other", ".retrom/patches/chs"});
        Bytes buf;
        Require(data->Read("TIER_TEST.TXT", buf) && AsString(buf) == "OTHER_WAR_TIER",
                "earlier overlayRoots[0] WAR must override later overlayRoots[1] PK02");
        Require(data->Read("WAR_REPL.TXT", buf) && AsString(buf) == "OTHER_WAR_REPL",
                "earlier overlayRoots[0] must override later overlayRoots[1]");
        Require(data->Read("PK02_WIN.TXT", buf) && AsString(buf) == "CHS_PK02_WIN",
                "later overlayRoots[1] must still override base when not in overlayRoots[0]");
    }

    // ---- Test 5: Invalid overlayRoots fail closed ----
    for (const std::string& bad : {"", "/abs", ".retrom/patches/chs/", "../escape", "a/../b", "C:drive", "a//b", "."})
    {
        bool threw = false;
        try
        {
            (void)GameData::NormalizeOverlayRoots({bad});
        }
        catch (const InvalidDataError&)
        {
            threw = true;
        }
        Require(threw, "invalid overlay root must throw InvalidDataError");
    }

    // ---- Test 6: ScnGaiji preserves ShiinaRio inline control codes, speaker flags, and unpaired CJK Wide glyphs ----
    {
        using scripting::ScnGaiji;
        auto makeUtf8 = [](const std::string& body) {
            Bytes b{0xEF, 0xBB, 0xBF};
            b.insert(b.end(), body.begin(), body.end());
            return b;
        };
        auto findAscii = [](const Bytes& haystack, const std::string& needle) -> size_t {
            if (needle.empty() || haystack.size() < needle.size())
                return std::string::npos;
            for (size_t i = 0; i + needle.size() <= haystack.size(); ++i)
            {
                if (std::memcmp(haystack.data() + i, needle.data(), needle.size()) == 0)
                    return i;
            }
            return std::string::npos;
        };

        ScnGaiji g;
        // 6a. CJK message with _r, _t!250 ruby (including non-CP932 ruby & base Hanzi), and non-CP932 consecutive Hanzi
        const std::string cjkScenario =
            "【結衣】,1\r\n"
            "【shown/internal】,0\r\n"
            "一邊你說灑著血揮著汗一邊_r來到此處\r\n"
            "發出著彷如_r_t!250,3,2,你說石/你說似的光輝\r\n"
            "空ruby_t!250,7,7,/辦公室\r\n"
            "約904,000（0.12秒)_r下一行\r\n"
            "顏色_c255,128,64文字_w50結尾\r\n"
            "Hello_rWorld\r\n"
            "snake_red stays literal\r\n";

        Bytes out = g.Scenario(makeUtf8(cjkScenario));
        Require(g.Missing() == 0, "ScnGaiji test scenario must have 0 missing codes");

        // Split output by \r\n into lines
        std::vector<Bytes> lines;
        size_t pos = 0;
        while (pos < out.size())
        {
            size_t eol = findAscii(Bytes(out.begin() + ptrdiff_t(pos), out.end()), "\r\n");
            if (eol == std::string::npos)
            {
                lines.emplace_back(out.begin() + ptrdiff_t(pos), out.end());
                break;
            }
            lines.emplace_back(out.begin() + ptrdiff_t(pos), out.begin() + ptrdiff_t(pos + eol));
            pos += eol + 2;
        }
        Require(lines.size() == 9, "expected 9 encoded lines");

        // Line 0: 【結衣】,1 -> trailing ",1" preserved as raw ASCII
        Require(lines[0].size() >= 2 && lines[0][lines[0].size() - 2] == ',' && lines[0][lines[0].size() - 1] == '1',
                "speaker trailing ',1' must remain raw ASCII");
        // Line 1: 【shown/internal】,0 -> "/internal】,0" preserved as raw ASCII
        Require(findAscii(lines[1], "/internal") != std::string::npos && lines[1].back() == '0',
                "speaker '/internal】,0' must remain raw ASCII");

        // Line 2: pure CJK with _r -> raw "_r" preserved, NO extra End before _r, and consecutive non-CP932 Hanzi
        // ('你' U+4F60, '說' U+8AAA) MUST NOT be paired into a single gaiji code!
        size_t rPos = findAscii(lines[2], "_r");
        Require(rPos != std::string::npos, "CJK message must preserve raw ASCII '_r'");
        const uint8_t endHi = uint8_t(g.End() >> 8), endLo = uint8_t(g.End() & 0xFF);
        Require(!(rPos >= 2 && lines[2][rPos - 2] == endHi && lines[2][rPos - 1] == endLo),
                "pure CJK line must not emit proportional End before '_r'");
        bool foundNi = false, foundShuo = false;
        for (const auto& [code, text] : g.Texts())
        {
            if (text == "你")
            {
                foundNi = true;
                Require(g.KindOf(code) == ScnGaiji::Kind::Wide, "non-CP932 CJK Hanzi must be Kind::Wide");
            }
            if (text == "說")
            {
                foundShuo = true;
                Require(g.KindOf(code) == ScnGaiji::Kind::Wide, "non-CP932 CJK Hanzi must be Kind::Wide");
            }
            Require(text != "你說", "consecutive non-CP932 CJK Hanzi must never be paired");
        }
        Require(foundNi && foundShuo, "expected unpaired single-char gaiji entries for 你 and 說");

        // Line 3: _r_t!250,3,2,你說石/你說 -> raw "_r_t!250,3,2," and raw "/" preserved; ruby "你說石" is 6 bytes (3 chars)
        size_t rtPos = findAscii(lines[3], "_r_t!250,3,2,");
        Require(rtPos != std::string::npos, "chained '_r_t!250,3,2,' must remain raw ASCII");
        size_t slashPos = std::string::npos;
        for (size_t k = rtPos + 13; k < lines[3].size(); ++k)
            if (lines[3][k] == '/')
            {
                slashPos = k;
                break;
            }
        Require(slashPos != std::string::npos && slashPos - (rtPos + 13) == 6,
                "ruby payload '你說石' before raw '/' must be exactly 3 two-byte chars (6 bytes)");

        // Line 4: empty ruby _t!250,7,7,/ preserved verbatim
        Require(findAscii(lines[4], "_t!250,7,7,/") != std::string::npos, "empty ruby '_t!250,7,7,/' must remain raw ASCII");

        // Line 5: mixed ASCII+CJK with _r -> End emitted immediately before raw '_r' so ScnVm resets m_inTranslation
        size_t r5 = findAscii(lines[5], "_r");
        Require(r5 != std::string::npos && r5 >= 2 && lines[5][r5 - 2] == endHi && lines[5][r5 - 1] == endLo,
                "mixed ASCII+CJK line must emit End immediately before raw '_r'");

        // Line 6: parameterized _c255,128,64 and _w50 preserved as raw ASCII
        Require(findAscii(lines[6], "_c255,128,64") != std::string::npos && findAscii(lines[6], "_w50") != std::string::npos,
                "parameterized _c and _w control codes must remain raw ASCII");

        // Line 7: English Hello_rWorld -> End immediately before raw '_r', proportional Latin pairs preserved
        size_t r7 = findAscii(lines[7], "_r");
        Require(r7 != std::string::npos && r7 >= 2 && lines[7][r7 - 2] == endHi && lines[7][r7 - 1] == endLo,
                "English line with explicit '_r' must emit End before '_r'");

        // Line 8: English snake_red must NOT falsely trigger '_r' control code
        Require(findAscii(lines[8], "_r") == std::string::npos, "English 'snake_red' must not be parsed as '_r' control code");
    }

    std::cout << "overlaycheck: ALL PASS\n";
    return 0;
}
