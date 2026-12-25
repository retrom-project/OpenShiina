// Native C++ unit & VM integration tests for OpenShiina unified RTXTTHK1 text hook,
// ShiinaRio control/ruby preservation, ScnGaiji directive protection & overflow capacity,
// and direct UTF-8 Chinese rendering without Shift-JIS/CP932 corruption.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "io/Binary.h"
#include "scripting/ScnFonts.h"
#include "scripting/ScnGaiji.h"
#include "scripting/ScnOpcodes.h"
#include "scripting/ScnTypes.h"
#include "scripting/ScnVm.h"
#include "text/Text.h"
#include "text/TextHook.h"
#include "text/Unicode.h"

using namespace openshiina;
using namespace openshiina::Text;
using namespace openshiina::scripting;

namespace {

void Require(bool cond, const char* msg)
{
    if (!cond)
    {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(1);
    }
}

void TestBinaryParseAndValidation()
{
    Bytes payload = TextHook::Encode(
        true,
        {{"陽人", "阳人"}, {"晴子", "晴子_CN"}},
        {{"00PRO_00.TXT:14", "【Retrom实测】鲷鱼烧·邋遢·骤"}, {std::string("path/a.txt\0ID_2", 15), "按ID译文"}},
        {{"おはよう", "早上好"}});

    std::string err;
    auto parsed = TextHook::Parse(payload.data(), payload.size(), &err);
    Require(parsed.has_value(), "valid RTXTTHK1 must parse");
    Require(parsed->IsActive(), "non-empty hook must be active");
    Require(parsed->FontPriority(), "font_priority bit 0 must be true");
    Require(parsed->SpeakerCount() == 2, "expected 2 speakers");
    Require(parsed->ByIdCount() == 2, "expected 2 by_id entries");
    Require(parsed->ByTextCount() == 1, "expected 1 by_text entry");

    // Empty hook with font_priority=true is valid, inactive, and preserves flag
    Bytes empty = TextHook::Encode(true, {}, {}, {});
    auto parsedEmpty = TextHook::Parse(empty.data(), empty.size(), &err);
    Require(parsedEmpty.has_value(), "empty RTXTTHK1 must parse");
    Require(!parsedEmpty->IsActive(), "empty hook must be inactive");
    Require(parsedEmpty->FontPriority(), "empty hook must preserve font_priority=true");

    // font_priority=false
    Bytes noPrio = TextHook::Encode(false, {}, {}, {{"a", "b"}});
    auto parsedNoPrio = TextHook::Parse(noPrio.data(), noPrio.size(), &err);
    Require(parsedNoPrio.has_value() && !parsedNoPrio->FontPriority(), "font_priority=false must parse");

    // Malformed payloads MUST fail closed
    Require(!TextHook::Parse(nullptr, 0, &err).has_value(), "null must fail");
    Bytes shortBuf = {'R', 'T', 'X', 'T'};
    Require(!TextHook::Parse(shortBuf.data(), shortBuf.size(), &err).has_value(), "too short must fail");

    Bytes badMagic = payload;
    badMagic[0] = 'X';
    Require(!TextHook::Parse(badMagic.data(), badMagic.size(), &err).has_value(), "bad magic must fail");

    Bytes badVer = payload;
    badVer[8] = 2;
    Require(!TextHook::Parse(badVer.data(), badVer.size(), &err).has_value(), "unsupported version must fail");

    Bytes trailing = payload;
    trailing.push_back(0);
    Require(!TextHook::Parse(trailing.data(), trailing.size(), &err).has_value(), "trailing byte must fail");

    Bytes truncated = payload;
    truncated.pop_back();
    Require(!TextHook::Parse(truncated.data(), truncated.size(), &err).has_value(), "truncated payload must fail");

    // Forged count
    Bytes forged = TextHook::Encode(false, {}, {}, {});
    forged[16] = 0xFF;
    forged[17] = 0xFF;
    Require(!TextHook::Parse(forged.data(), forged.size(), &err).has_value(), "forged section count must fail");

    // Invalid UTF-8 (lone 0xFF, overlong 2-byte, UTF-16 surrogate U+D800)
    Bytes badUtf8 = TextHook::Encode(false, {{"a", "b"}}, {}, {});
    badUtf8.back() = 0xFF;
    Require(!TextHook::Parse(badUtf8.data(), badUtf8.size(), &err).has_value(), "invalid UTF-8 0xFF must fail");

    Bytes overlong = TextHook::Encode(false, {{"a", "xx"}}, {}, {});
    overlong[overlong.size() - 2] = 0xC0;
    overlong[overlong.size() - 1] = 0xAF;
    Require(!TextHook::Parse(overlong.data(), overlong.size(), &err).has_value(), "overlong UTF-8 must fail");

    Bytes surrogate = TextHook::Encode(false, {{"a", "xxx"}}, {}, {});
    surrogate[surrogate.size() - 3] = 0xED;
    surrogate[surrogate.size() - 2] = 0xA0;
    surrogate[surrogate.size() - 1] = 0x80;
    Require(!TextHook::Parse(surrogate.data(), surrogate.size(), &err).has_value(), "UTF-16 surrogate must fail");
}

void TestLookupControlsRubyAndDoubleTranslation()
{
    const std::string kAnomaly = "【Retrom实测】鲷鱼烧·邋遢·骤";
    Bytes payload = TextHook::Encode(
        true,
        {
            {"陽人", "阳人"},
            {"晴子", "晴子"},
            {"アリス", "爱丽丝"},
            {"爱丽丝", "艾丽丝"},
            {"共有", "角色名"},
            {"緑髪の少年", "绿发少年"},
        },
        {
            {"00PRO_00.TXT:14", kAnomaly},
            {std::string("dir/00PRO_00.TXT\0LINE_99", 24), "多文件ID译文"},
            {std::string("dir/A.TXT\0DUP", 13), "文件A译文"},
            {std::string("dir/B.TXT\0DUP", 13), "文件B译文"},
        },
        {
            {"共有", "正文译文"},
            {"おはよう。", "早上好。"},
            {"早上好。", "早安。"},
            {"同一", "同一"},
            {"風に舞う、桜の花弁を眺めていた。", kAnomaly},
            {"漢字のテスト", "汉字测试"},
            {"高嶺晴子という人物", "名为高岭晴子的人物"},
            {"今日はいい天気ですね。学校へ行きましょう。", "今天天气真好啊。我们去学校吧。"},
            {"一行目\n二行目", "第一行\n第二行"},
            {"こんにちは", "你好"},
            {"世界", "世界_CN"},
            {"鬼がくる。", "鬼来了。"},
        });

    auto parsed = TextHook::Parse(payload.data(), payload.size());
    Require(parsed.has_value(), "hook must parse");
    const TextHook& hook = *parsed;

    // 1. Precedence: by_id > by_text > speakers for ResolveText; speakers > by_text for ResolveSpeaker
    Require(hook.ResolveText("anything", "00PRO_00.TXT:14") == kAnomaly, "exact by_id lookup");
    Require(hook.ResolveText("anything", "00pro_00.txt:14") == kAnomaly, "case-folded by_id lookup");
    Require(hook.ResolveText("anything", "LINE_99") == "多文件ID译文", "unique NUL-suffix by_id lookup");
    Require(hook.ResolveText("anything", "A.TXT:DUP") == "文件A译文", "scoped file:id lookup A");
    Require(hook.ResolveText("anything", "B.TXT:DUP") == "文件B译文", "scoped file:id lookup B");
    Require(!hook.ResolveById("DUP").has_value(), "ambiguous bare suffix across multi-file by_id must not collide");
    Require(hook.ResolveText("共有") == "正文译文", "ResolveText prefers by_text");
    Require(hook.ResolveSpeaker("共有") == "角色名", "ResolveSpeaker prefers speakers");

    // 2. Anomaly string direct lookup
    Require(hook.ResolveText("風に舞う、桜の花弁を眺めていた。") == kAnomaly, "anomaly string lookup");

    // 3. Whitespace & \u3000 preservation + 【speaker】 / 【shown/internal】 / trailing flag preservation
    Require(hook.ResolveText("　【陽人】 ") == "　【阳人】 ", "whitespace + speaker brackets");
    Require(hook.ResolveText("【緑髪の少年/幼少グレイ】,1") == "【绿发少年/幼少グレイ】,1",
            "speaker shown/internal + trailing flag");

    // 4. ShiinaRio outer control code preservation (_H, _c, _w, _W, _a, _x, _r)
    Require(hook.ResolveText("_H24_c255,255,255_w30おはよう。_W200")
                == "_H24_c255,255,255_w30早上好。_W200",
            "outer ShiinaRio control codes must be preserved verbatim");
    Require(hook.ResolveText("_a1【アリス】_r!") == "_a1【爱丽丝】_r!", "control-wrapped speaker");

    // 5. ShiinaRio ruby stripping fallback: both classic $base{ruby} and v2.50 _t!250,a,b,ruby/
    Require(hook.ResolveText("$漢字{かんじ}のテスト") == "汉字测试", "classic $base{ruby} fallback");
    Require(hook.ResolveText("_t!250,8,4,たかみね はるこ/高嶺晴子という人物") == "名为高岭晴子的人物",
            "v2.50 _t!250 ruby fallback");
    Require(hook.ResolveText("_c255,200,100$漢字{かんじ}のテスト_W50") == "_c255,200,100汉字测试_W50",
            "control-wrapped ruby fallback");

    // 6. Soft `_r` line-break collapse, `\n` <-> `_r`, and per-segment `_r` split
    Require(hook.ResolveText("今日はいい天気ですね。_r学校へ行きましょう。")
                == "今天天气真好啊。我们去学校吧。",
            "START-inserted soft _r collapse lookup");
    Require(hook.ResolveText("一行目_r二行目") == "第一行_r第二行", "_r <-> \\n mapping");
    Require(hook.ResolveText("【陽人】_rおはよう。") == "【阳人】_r早上好。", "per-segment _r split");

    // 7. Inline non-ruby control code segmentation
    Require(hook.ResolveText("こんにちは_W100世界") == "你好_W100世界_CN", "inline _W100 segmentation");
    Require(hook.ResolveText("_c255,0,0こんにちは_c255,255,255世界")
                == "_c255,0,0你好_c255,255,255世界_CN",
            "inline _c color segmentation");

    // 8. CRLF normalization & multiline \n fallback
    Require(hook.ResolveText("一行目\r\n二行目") == "第一行\n第二行", "CRLF normalization");
    Require(hook.ResolveText("【陽人】\nおはよう。") == "【阳人】\n早上好。", "multiline \\n fallback");

    // 9. Window title lookup
    Require(hook.ResolveTitle("鬼がくる。") == "鬼来了。", "window title lookup");

    // 10. Double-translation guard & anti-chaining + identity no-op
    Require(!hook.ResolveText("早上好。").has_value(), "translated text must NOT chain to 早安。");
    Require(!hook.ResolveText("_c255,0,0早上好。_W100").has_value(), "control-wrapped translated text must NOT chain");
    Require(!hook.ResolveText("【爱丽丝】").has_value(), "translated speaker must NOT chain");
    Require(!hook.ResolveSpeaker("爱丽丝").has_value(), "ResolveSpeaker must NOT chain");
    Require(!hook.ResolveText(kAnomaly).has_value(), "anomaly output must NOT re-translate");
    Require(!hook.ResolveText("同一").has_value(), "identity mapping must return nullopt");
}

void TestScnGaijiDirectiveProtectionAndOverflow()
{
    const std::string kAnomaly = "【Retrom实测】鲷鱼烧·邋遢·骤";
    ScnGaiji g;

    // MessageLine with protectLeadingDirective=true MUST NOT emit raw CP932 0x81 0x79 ('【') at start,
    // nor raw ASCII ';' or '$', so START.SCN never mistakes translated dialogue for a speaker/comment/command!
    Bytes encoded = g.MessageLine(kAnomaly, true);
    Require(g.Missing() == 0, "anomaly MessageLine must have 0 missing gaiji");
    Require(encoded.size() >= 4, "encoded anomaly must be non-empty");
    Require(!(encoded[0] == 0x81 && encoded[1] == 0x79),
            "leading '【' in translated dialogue MUST be encoded as gaiji, not raw CP932 speaker directive");
    int firstCode = (int(encoded[0]) << 8) | int(encoded[1]);
    Require(g.KindOf(firstCode) == ScnGaiji::Kind::Wide, "protected leading '【' must be Kind::Wide");
    Require(g.DecodeToUtf8(encoded.data(), encoded.size(), Encoding::Cp932) == kAnomaly,
            "DecodeToUtf8 must round-trip anomaly string bit-for-bit");

    Bytes semiEncoded = g.MessageLine(";注释风格台词", true);
    Require(!semiEncoded.empty() && semiEncoded[0] != ';', "leading ';' must be protected");
    Require(g.DecodeToUtf8(semiEncoded.data(), semiEncoded.size(), Encoding::Cp932) == ";注释风格台词",
            "leading ';' round-trip");

    Bytes dollarEncoded = g.MessageLine("$100美元", true);
    Require(!dollarEncoded.empty() && dollarEncoded[0] != '$', "leading '$' must be protected");
    Require(g.DecodeToUtf8(dollarEncoded.data(), dollarEncoded.size(), Encoding::Cp932) == "$100美元",
            "leading '$' round-trip");

    // CJK middle dot '·' (U+00B7) must be classified Kind::Wide (full-width CJK interpunct),
    // and CJK MessageLine must NOT append a phantom 2-byte End sentinel that inflates 27-char lines.
    int dotCode = g.CodeFor("·");
    Require(dotCode > 0xFF && g.KindOf(dotCode) == ScnGaiji::Kind::Wide,
            "U+00B7 middle dot must be Kind::Wide");
    const std::string kLine3 = "「偶尔这样也不错呢……【Retrom实测】鲷鱼烧·邋遢·骤」";
    Bytes l3Encoded = g.MessageLine(kLine3, true);
    Require(l3Encoded.size() == 54, "27-code CJK+Retrom dialogue must stay 54 bytes (no phantom End)");
    Require(l3Encoded[l3Encoded.size() - 2] == 0x81 && l3Encoded[l3Encoded.size() - 1] == 0x76,
            "closing '」' (0x81 0x76) must remain the final 2 bytes of the line");
    Bytes latinEncoded = g.MessageLine("Hello world", true);
    Require(latinEncoded.size() >= 2
                && ((int(latinEncoded[latinEncoded.size() - 2]) << 8) | int(latinEncoded[latinEncoded.size() - 1]))
                       == g.End(),
            "pure Latin MessageLine must still terminate with End sentinel for word-wrap");

    // Overflow capacity beyond 2820 primary slots (simulate >3000 unique non-CP932 CJK ideographs)
    ScnGaiji big;
    int allocated = 0;
    for (uint32_t cp = 0x4E00; cp <= 0x9FFF && allocated < 3050; ++cp)
    {
        if (Text::Cp932Code(char32_t(cp)) >= 0)
            continue;
        std::string utf8 = Text::CodePointsToUtf8(std::u32string(1, char32_t(cp)));
        int code = big.CodeFor(utf8);
        Require(code > 0xFF, "overflow gaiji allocation must succeed beyond 2820 primary slots");
        uint8_t lead = uint8_t(code >> 8);
        uint8_t trail = uint8_t(code & 0xFF);
        Require(Text::IsLeadByte(lead, Encoding::Cp932), "gaiji lead must be valid CP932 lead byte");
        if (allocated >= ScnGaiji::Capacity - 1)
            Require(!Text::HasCp932Pair(lead, trail), "overflow gaiji must not collide with real CP932 pair");
        else
        {
            char32_t mappedCp = Text::DecodeCharCode(code, Encoding::Cp932);
            Require(mappedCp == U'\u30FB' || (mappedCp >= 0xE000 && mappedCp <= 0xF8FF),
                    "primary gaiji must only use CP932 unmapped or PUA slots");
        }
        ++allocated;
    }
    Require(allocated == 3050 && big.Missing() == 0, "expected 3050 unique non-CP932 gaiji without exhaustion");
}

class RecordingFonts final : public IScnFonts
{
public:
    std::vector<char32_t> DrawnCodepoints;

    int CreateFont(const ScnFontRequest&) override { return 1; }
    void DeleteFont(int) override {}
    std::pair<int, int> TextExtent(int, const uint8_t* text, size_t length) override
    {
        return {int(length) * 8, 16};
    }
    int Ascent(int) override { return 14; }
    ScnGlyph Glyph(int, int code) override
    {
        if (Gaiji)
        {
            if (auto it = Gaiji->find(code); it != Gaiji->end())
            {
                for (char32_t cp : Text::Utf8ToCodePoints(it->second))
                    DrawnCodepoints.push_back(cp);
                return ScnGlyph::Blank(it->second.empty() ? 0 : 16);
            }
        }
        char32_t cp = Text::DecodeCharCode(code);
        DrawnCodepoints.push_back(cp);
        ScnGlyph g = ScnGlyph::Blank(cp > 0xFF ? 16 : 8);
        g.BlackBoxX = 8;
        g.BlackBoxY = 8;
        g.Pitch = 8;
        g.Bits.assign(64, 64);
        return g;
    }
};

class SyntheticHost final : public IScnHost
{
public:
    std::map<std::string, Bytes> Files;
    RecordingFonts FontEngine;

    bool ReadFile(const std::string& name, Bytes& data) override
    {
        auto it = Files.find(name);
        if (it == Files.end())
            return false;
        data = it->second;
        return true;
    }
    bool ReadLooseFile(const std::string&, Bytes&) override { return false; }
    uint32_t Milliseconds() override { return 100; }
    void SetTitle(const std::string&) override {}
    void SetFullScreen(bool) override {}
    std::string SaveFolder() override { return "/tmp"; }
    bool ReadSaveFile(const std::string&, Bytes&) override { return false; }
    void WriteSaveFile(const std::string&, const Bytes&) override {}
    void DeleteSaveFile(const std::string&) override {}
    int MessageBox(const std::string&, const std::string&, int) override { return 1; }
    IScnFonts* Fonts() override { return &FontEngine; }
};

void AppendU16(Bytes& out, uint16_t v)
{
    out.push_back(uint8_t(v & 0xFF));
    out.push_back(uint8_t((v >> 8) & 0xFF));
}

void AppendU32(Bytes& out, uint32_t v)
{
    out.push_back(uint8_t(v & 0xFF));
    out.push_back(uint8_t((v >> 8) & 0xFF));
    out.push_back(uint8_t((v >> 16) & 0xFF));
    out.push_back(uint8_t((v >> 24) & 0xFF));
}

void AppendImm(Bytes& out, uint32_t v)
{
    out.push_back(0x04);
    AppendU32(out, v);
}

void AppendGlobal(Bytes& out, uint16_t idx)
{
    out.push_back(0x02);
    AppendU16(out, idx);
}

std::string FindScnOpsDir(const char* argv0)
{
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates;
    if (const char* env = std::getenv("OPENSHIINA_SCNOPS_DIR"); env && *env)
        candidates.emplace_back(env);
    candidates.emplace_back("src/OpenShiina.Core/Data/ScnOps");
    candidates.emplace_back("../src/OpenShiina.Core/Data/ScnOps");
    candidates.emplace_back("../../src/OpenShiina.Core/Data/ScnOps");
    if (argv0 && *argv0)
    {
        fs::path p = fs::absolute(argv0).parent_path();
        for (int i = 0; i < 6; ++i)
        {
            candidates.push_back(p / "src/OpenShiina.Core/Data/ScnOps");
            if (!p.has_parent_path())
                break;
            p = p.parent_path();
        }
    }
    for (const auto& c : candidates)
        if (fs::is_regular_file(c / "ops_v250.tsv"))
            return c.string();
    std::cerr << "FAIL: could not locate src/OpenShiina.Core/Data/ScnOps\n";
    std::exit(1);
}

void TestScnVmIntegration(const std::string& scnOpsDir)
{
    Text::SetActiveEncoding(Encoding::Cp932);
    const std::string kAnomaly = "【Retrom实测】鲷鱼烧·邋遢·骤";

    const auto& opcodes = ScnOpcodes::ForVersion(scnOpsDir, "2.50");

    SyntheticHost host;
    // Scenario file in CP932 with comment, command, speaker, and dialogue
    std::string rawScn = Text::Utf8ToCp932(
        ";コメント\r\n"
        "$WAIT,100\r\n"
        "【陽人】\r\n"
        "風に舞う、桜の花弁を眺めていた。\r\n"
        "未翻訳の行。\r\n");
    host.Files["00PRO_00.TXT"] = Bytes(rawScn.begin(), rawScn.end());

    // Build hook covering scenario dialogue, speaker, choice, and control-tagged line
    Bytes hookBytes = TextHook::Encode(
        true,
        {{"陽人", "阳人"}},
        {{"00PRO_00.TXT:4", kAnomaly}},
        {
            {"選択肢１", "选择一：鲷鱼烧"},
            {"おはよう。", "早上好。"},
            {"増分テスト", "增量测试：邋遢骤"},
        });
    auto hook = TextHook::Parse(hookBytes.data(), hookBytes.size());
    Require(hook.has_value(), "VM test hook must parse");

    ScnVm vm(opcodes, host);
    vm.SetTextHook(std::make_shared<TextHook>(std::move(*hook)));
    vm.MakePages();

    // 1) Scenario .TXT load translation (Path A):
    //    Line 3 (【陽人】) MUST stay raw CP932 in .TXT; Line 4 MUST be translated with protected leading '【'.
    Bytes loadedTxt;
    Require(vm.ReadScriptFile("00PRO_00.TXT", loadedTxt), "ReadScriptFile 00PRO_00.TXT");
    std::string rawSpeaker = Text::Utf8ToCp932("【陽人】");
    std::string loadedStr(loadedTxt.begin(), loadedTxt.end());
    Require(loadedStr.find(rawSpeaker) != std::string::npos,
            "speaker directive 【陽人】 must remain intact CP932 inside .TXT");
    Require(loadedStr.find(Text::Utf8ToCp932("未翻訳の行。")) != std::string::npos,
            "untranslated line must remain intact CP932 inside .TXT");
    Require(loadedStr.find(Text::Utf8ToCp932("風に舞う")) == std::string::npos,
            "translated line 4 must replace original CP932 line");

    // 2) Draw-time interception (Path B via op_0084 and op_00A0/op_00A1):
    //    Draw CP932 "【陽人】" (speaker), "選択肢１" (choice), "_c255,0,0おはよう。_W50" (tagged),
    //    "増分テスト" (00A0 + 00A1 incremental UTF-8 redraw), and already-translated line 4 (no double-translation).
    auto allocStr = [&](const std::string& s) {
        Bytes b(s.begin(), s.end());
        b.push_back(0);
        return vm.AllocateCopy(b);
    };
    int addrSpeaker = allocStr(rawSpeaker);
    int addrChoice = allocStr(Text::Utf8ToCp932("選択肢１"));
    int addrTagged = allocStr(Text::Utf8ToCp932("_c255,0,0おはよう。_W50"));
    int addrInc = allocStr(Text::Utf8ToCp932("増分テスト"));

    size_t line4Pos = loadedStr.find(rawSpeaker) + rawSpeaker.size() + 2; // after \r\n
    size_t line4End = loadedStr.find("\r\n", line4Pos);
    Bytes line4Bytes(loadedTxt.begin() + std::ptrdiff_t(line4Pos), loadedTxt.begin() + std::ptrdiff_t(line4End));
    line4Bytes.push_back(0);
    int addrLine4 = vm.AllocateCopy(line4Bytes);

    Bytes mod;
    AppendU16(mod, 0x0084); AppendImm(mod, 0); AppendImm(mod, uint32_t(addrSpeaker));
    AppendU16(mod, 0x0084); AppendImm(mod, 0); AppendImm(mod, uint32_t(addrChoice));
    AppendU16(mod, 0x0084); AppendImm(mod, 0); AppendImm(mod, uint32_t(addrTagged));
    AppendU16(mod, 0x0084); AppendImm(mod, 0); AppendImm(mod, uint32_t(addrLine4));
    // Test 00A0 + 00A1 incremental redraw with UTF-8 translated string
    AppendU16(mod, 0x00A0); AppendImm(mod, uint32_t(addrInc));
    AppendU16(mod, 0x00A1); AppendImm(mod, 0); AppendGlobal(mod, 0);
    AppendU16(mod, 0x0000); AppendImm(mod, 1);
    host.Files["TEST.SCN"] = mod;

    Require(vm.LoadModule(0, "TEST.SCN", true), "LoadModule TEST.SCN");
    vm.RunFrame(100);

    std::string drawnUtf8 = Text::CodePointsToUtf8(std::u32string(host.FontEngine.DrawnCodepoints.begin(),
                                                                  host.FontEngine.DrawnCodepoints.end()));
    Require(drawnUtf8.find("【阳人】") != std::string::npos, "speaker 【陽人】 must render as 【阳人】");
    Require(drawnUtf8.find("选择一：鲷鱼烧") != std::string::npos, "choice must render UTF-8 Chinese cleanly");
    Require(drawnUtf8.find("早上好。") != std::string::npos, "control-tagged line must render translated text");
    Require(drawnUtf8.find("_c255") == std::string::npos && drawnUtf8.find("_W50") == std::string::npos,
            "ShiinaRio control codes must be executed, not drawn literally");
    // Second '·' in kAnomaly hits ScnVm's per-record m_glyphs cache; verify every unique char in order.
    Require(drawnUtf8.find("【Retrom实测】鲷鱼烧·邋遢骤") != std::string::npos,
            "scenario line 4 anomaly string '【Retrom实测】鲷鱼烧·邋遢·骤' must render every unique glyph cleanly");
    for (char32_t cp : Text::Utf8ToCodePoints(kAnomaly))
    {
        Require(std::find(host.FontEngine.DrawnCodepoints.begin(), host.FontEngine.DrawnCodepoints.end(), cp)
                    != host.FontEngine.DrawnCodepoints.end(),
                "every codepoint in anomaly string must be rendered");
    }
    // '：' in '增量测试：邋遢骤' hits ScnVm's m_madeGlyphs cache from '选择一：鲷鱼烧'.
    Require(drawnUtf8.find("增量测试邋遢骤") != std::string::npos,
            "00A0/00A1 incremental redraw must render direct UTF-8 cleanly");

    // 3) Mixed CJK+ASCII soft-break regression:
    //    When START.SCN inserts `_r` right after embedded ASCII ("【Retrom_r实测】") on a CJK line,
    //    ScnVm MUST execute `_r` (advancing Y by RLineHeight) instead of swallowing it, while a
    //    pure Latin line ("Hello world_rnext") MUST still swallow `_r` (Y unchanged).
    ScnVm wrapVm(opcodes, host);
    wrapVm.MakePages();
    const std::string kWrapRaw = Text::Utf8ToCp932("行1\r\n行2\r\n");
    host.Files["WRAP.TXT"] = Bytes(kWrapRaw.begin(), kWrapRaw.end());
    Bytes wrapHookBytes = TextHook::Encode(
        true,
        {},
        {
            {"WRAP.TXT:1", "在澄澈湛蓝的天空中，桃色的花瓣显得格外醒目……【Retrom_r实测】鲷鱼烧·邋遢·骤。"},
            {"WRAP.TXT:2", "Hello world_rnext"},
        },
        {});
    auto wrapHook = TextHook::Parse(wrapHookBytes.data(), wrapHookBytes.size());
    Require(wrapHook.has_value(), "wrapHook must parse");
    wrapVm.SetTextHook(std::make_shared<TextHook>(std::move(*wrapHook)));

    Bytes wrapTxt;
    Require(wrapVm.ReadScriptFile("WRAP.TXT", wrapTxt), "ReadScriptFile WRAP.TXT");
    std::string wrapStr(wrapTxt.begin(), wrapTxt.end());
    size_t sep = wrapStr.find("\r\n");
    Require(sep != std::string::npos, "WRAP.TXT must contain CRLF separator");
    Bytes cjkBreakLine(wrapTxt.begin(), wrapTxt.begin() + std::ptrdiff_t(sep));
    cjkBreakLine.push_back(0);
    size_t sep2 = wrapStr.find("\r\n", sep + 2);
    Require(sep2 != std::string::npos, "WRAP.TXT line 2 CRLF");
    Bytes latinBreakLine(wrapTxt.begin() + std::ptrdiff_t(sep + 2), wrapTxt.begin() + std::ptrdiff_t(sep2));
    latinBreakLine.push_back(0);

    int addrCjkBreak = wrapVm.AllocateCopy(cjkBreakLine);
    int addrLatinBreak = wrapVm.AllocateCopy(latinBreakLine);
    int addrResetPos = wrapVm.AllocateCopy(Bytes{'_', 'x', '0', '_', 'y', '0', '_', 'R', '4', '0', '_', 'l', '1', '3', '1', '9', 0});

    Bytes wrapMod;
    // Draw mixed CJK+ASCII line with `_r` right after "Retrom" -> read (x, y) into g[0], g[1]
    AppendU16(wrapMod, 0x0084); AppendImm(wrapMod, 0); AppendImm(wrapMod, uint32_t(addrResetPos));
    AppendU16(wrapMod, 0x0084); AppendImm(wrapMod, 0); AppendImm(wrapMod, uint32_t(addrCjkBreak));
    AppendU16(wrapMod, 0x0079); AppendGlobal(wrapMod, 0); AppendGlobal(wrapMod, 1);
    // Draw pure Latin line with `_r` -> read (x, y) into g[2], g[3]
    AppendU16(wrapMod, 0x0084); AppendImm(wrapMod, 0); AppendImm(wrapMod, uint32_t(addrResetPos));
    AppendU16(wrapMod, 0x0084); AppendImm(wrapMod, 0); AppendImm(wrapMod, uint32_t(addrLatinBreak));
    AppendU16(wrapMod, 0x0079); AppendGlobal(wrapMod, 2); AppendGlobal(wrapMod, 3);
    AppendU16(wrapMod, 0x0000); AppendImm(wrapMod, 1);
    host.Files["WRAP.SCN"] = wrapMod;

    Require(wrapVm.LoadModule(0, "WRAP.SCN", true), "LoadModule WRAP.SCN");
    wrapVm.RunFrame(100);
    int cjkEndY = wrapVm.Read32(wrapVm.GAddress(1));
    int latinEndY = wrapVm.Read32(wrapVm.GAddress(3));
    Require(cjkEndY >= 40, "mixed CJK+ASCII line must execute `_r` after Retrom instead of swallowing it");
    Require(latinEndY == 0, "pure Latin line must still swallow soft `_r` break for word wrapping");
}

} // namespace

int main(int argc, char** argv)
{
    (void)argc;
    TestBinaryParseAndValidation();
    std::cout << "PASS: TestBinaryParseAndValidation\n";
    TestLookupControlsRubyAndDoubleTranslation();
    std::cout << "PASS: TestLookupControlsRubyAndDoubleTranslation\n";
    TestScnGaijiDirectiveProtectionAndOverflow();
    std::cout << "PASS: TestScnGaijiDirectiveProtectionAndOverflow\n";
    TestScnVmIntegration(FindScnOpsDir(argv[0]));
    std::cout << "PASS: TestScnVmIntegration\n";
    std::cout << "ALL TEXTHOOKCHECK TESTS PASSED\n";
    return 0;
}
