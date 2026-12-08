// Synthetic regression tests for ScnVm bytecode decoding/caching, cross-generation opcode tables,
// task slot bounds, X86Cpu SSE2 packed-double semantics, and DBCS text helpers.
// Uses strictly synthetic in-memory bytecode and test buffers (zero third-party assets).
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "io/Binary.h"
#include "scripting/ScnOpcodes.h"
#include "scripting/ScnVm.h"
#include "scripting/X86Cpu.h"
#include "text/Text.h"

namespace fs = std::filesystem;
using namespace openshiina;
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

void AppendRelLabel(Bytes& out, uint32_t off)
{
    out.push_back(0x84);
    AppendU32(out, off);
}

void AppendGlobal(Bytes& out, uint16_t idx)
{
    out.push_back(0x02);
    AppendU16(out, idx);
}

void AppendStr(Bytes& out, const std::string& s)
{
    out.push_back(0x10);
    out.insert(out.end(), s.begin(), s.end());
    out.push_back(0);
}

class MemoryHost final : public IScnHost
{
public:
    std::map<std::string, Bytes> Files;
    std::string LastTitle;

    bool ReadFile(const std::string& name, Bytes& data) override
    {
        auto it = Files.find(name);
        if (it == Files.end())
            return false;
        data = it->second;
        return true;
    }
    bool ReadLooseFile(const std::string&, Bytes&) override { return false; }
    uint32_t Milliseconds() override { return 0; }
    void SetTitle(const std::string& title) override { LastTitle = title; }
    void SetFullScreen(bool) override {}
    std::string SaveFolder() override { return ""; }
    bool ReadSaveFile(const std::string&, Bytes&) override { return false; }
    void WriteSaveFile(const std::string&, const Bytes&) override {}
    void DeleteSaveFile(const std::string&) override {}
    int MessageBox(const std::string&, const std::string&, int) override { return 1; }
};

class FlatX86Memory final : public IX86Memory
{
public:
    explicit FlatX86Memory(size_t size) : m_mem(size, 0) {}

    uint8_t Read8(uint32_t addr) override { return m_mem.at(addr); }
    uint16_t Read16(uint32_t addr) override { return LittleEndian::ToUInt16(&m_mem.at(addr)); }
    uint32_t Read32(uint32_t addr) override { return LittleEndian::ToUInt32(&m_mem.at(addr)); }
    void Write8(uint32_t addr, uint8_t val) override { m_mem.at(addr) = val; }
    void Write16(uint32_t addr, uint16_t val) override
    {
        m_mem.at(addr) = uint8_t(val & 0xFF);
        m_mem.at(addr + 1) = uint8_t((val >> 8) & 0xFF);
    }
    void Write32(uint32_t addr, uint32_t val) override { LittleEndian::Pack(val, &m_mem.at(addr)); }

    void WriteDouble(uint32_t addr, double d)
    {
        uint64_t bits = std::bit_cast<uint64_t>(d);
        Write32(addr, uint32_t(bits & 0xFFFFFFFFu));
        Write32(addr + 4, uint32_t(bits >> 32));
    }

    double ReadDouble(uint32_t addr)
    {
        uint64_t bits = uint64_t(Read32(addr)) | (uint64_t(Read32(addr + 4)) << 32);
        return std::bit_cast<double>(bits);
    }

    void LoadCode(uint32_t addr, const std::vector<uint8_t>& code)
    {
        std::memcpy(&m_mem.at(addr), code.data(), code.size());
    }

private:
    std::vector<uint8_t> m_mem;
};

std::string FindScnOpsDir(const char* argv0)
{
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

// 1. Self-modifying bytecode (03DE dynamic eval stub + 0307 immediate patch) must invalidate ScnVm::m_decoded.
void TestSelfModifyingCodeInvalidation(const std::string& scnOpsDir)
{
    const auto& ops = ScnOpcodes::ForVersion(scnOpsDir, "2.50");
    MemoryHost host;

    // Layout:
    //   0x0000: main driver
    //   0x0200: self-modifying 03DE stub: [DE 03 10 <expr buffer + patched tail>]
    //   0x0300: tail template 1: mode=0, g[0], 0258 L_after1
    //   0x0320: tail template 2: mode=0, g[1], 0258 L_after2
    //   0x0340: tail template 3: mode=1 (float), g[2], 0258 L_after3
    //   0x0380: self-modifying mov target: 038E <imm32>, g[3]; 026C (ret)
    constexpr uint32_t kStub = 0x0200;
    constexpr uint32_t kStubStr = kStub + 3;
    constexpr uint32_t kTail1 = 0x0300;
    constexpr uint32_t kTail2 = 0x0320;
    constexpr uint32_t kTail3 = 0x0340;
    constexpr uint32_t kMovFn = 0x0380;

    Bytes code;
    // Pass 1: strcpy(kStubStr, "10+20"); memmove(kStubStr+6, kTail1, 11); goto kStub
    AppendU16(code, 0x02D1); AppendRelLabel(code, kStubStr); AppendStr(code, "10+20");
    AppendU16(code, 0x02C6); AppendRelLabel(code, kStubStr + 6); AppendRelLabel(code, kTail1); AppendImm(code, 11);
    AppendU16(code, 0x0258); AppendRelLabel(code, kStub);

    uint32_t after1 = uint32_t(code.size());
    // Pass 2 (LONGER expression, different destination g[1]): strcpy(kStubStr, "1+2+3+4+5+6"); memmove(kStubStr+12, kTail2, 11); goto kStub
    AppendU16(code, 0x02D1); AppendRelLabel(code, kStubStr); AppendStr(code, "1+2+3+4+5+6");
    AppendU16(code, 0x02C6); AppendRelLabel(code, kStubStr + 12); AppendRelLabel(code, kTail2); AppendImm(code, 11);
    AppendU16(code, 0x0258); AppendRelLabel(code, kStub);

    uint32_t after2 = uint32_t(code.size());
    // Pass 3 (SHORTER expression, FLOAT mode=1, destination g[2]): strcpy(kStubStr, "3/2"); memmove(kStubStr+4, kTail3, 11); goto kStub
    AppendU16(code, 0x02D1); AppendRelLabel(code, kStubStr); AppendStr(code, "3/2");
    AppendU16(code, 0x02C6); AppendRelLabel(code, kStubStr + 4); AppendRelLabel(code, kTail3); AppendImm(code, 11);
    AppendU16(code, 0x0258); AppendRelLabel(code, kStub);

    uint32_t after3 = uint32_t(code.size());
    // Pass 4: gosub kMovFn (stores 111 to g[3]), copy g[3] -> g[4], patch immediate at kMovFn+3 to 222 via 0307, gosub kMovFn again!
    AppendU16(code, 0x0262); AppendRelLabel(code, kMovFn);
    AppendU16(code, 0x038E); AppendGlobal(code, 3); AppendGlobal(code, 4);
    AppendU16(code, 0x0307); AppendRelLabel(code, kMovFn + 3); AppendImm(code, 222);
    AppendU16(code, 0x0262); AppendRelLabel(code, kMovFn);
    // end 1 (quit cleanly)
    AppendU16(code, 0x0000); AppendImm(code, 1);

    Require(code.size() < kStub, "synthetic driver exceeded stub offset");
    code.resize(0x0400, 0);

    // 03DE stub prefix: DE 03 10
    code[kStub] = 0xDE;
    code[kStub + 1] = 0x03;
    code[kStub + 2] = 0x10;

    auto writeTail = [&](uint32_t at, uint8_t mode, uint16_t gIdx, uint32_t retOff) {
        Bytes t;
        t.push_back(mode);
        AppendGlobal(t, gIdx);
        AppendU16(t, 0x0258);
        AppendRelLabel(t, retOff);
        Require(t.size() == 11, "tail size must be 11 bytes");
        std::memcpy(&code[at], t.data(), t.size());
    };
    writeTail(kTail1, 0, 0, after1);
    writeTail(kTail2, 0, 1, after2);
    writeTail(kTail3, 1, 2, after3);

    // kMovFn: 038E 0x04 <imm32=111> g[3]; 026C (ret)
    {
        Bytes fn;
        AppendU16(fn, 0x038E);
        AppendImm(fn, 111);
        AppendGlobal(fn, 3);
        AppendU16(fn, 0x026C);
        std::memcpy(&code[kMovFn], fn.data(), fn.size());
    }

    host.Files["start.scn"] = code;
    ScnVm vm(ops, host);
    vm.EngineVersion = 250;
    vm.ScriptErrorReports = 1;
    Require(vm.LoadModule(0, "start.scn", true), "LoadModule start.scn");
    vm.RunFrame(1000);

    Require(vm.QuitRequested, "self-modifying script should complete and quit cleanly");
    Require(vm.Read32(vm.GAddress(0)) == 30, "pass 1 (10+20) must equal 30");
    Require(vm.Read32(vm.GAddress(1)) == 21, "pass 2 (1+2+3+4+5+6, longer) must equal 21");
    float f = std::bit_cast<float>(vm.Read32(vm.GAddress(2)));
    Require(std::fabs(f - 1.5f) < 1e-6f, "pass 3 (3/2, shorter + float mode) must equal 1.5f");
    Require(vm.Read32(vm.GAddress(4)) == 111, "pass 4 initial mov must store 111");
    Require(vm.Read32(vm.GAddress(3)) == 222, "pass 4 patched mov immediate must store 222");
    std::cout << "PASS: TestSelfModifyingCodeInvalidation\n";
}

// 2. Cross-generation ScnOpcodes tables (v2.37, v2.48, v2.49, v2.50) + live v2.49 execution of 009C/0113/02FD/02FE.
void TestCrossVersionOpcodeTables(const std::string& scnOpsDir)
{
    // v2.37: 0A64 (V), 0A65 (V V)
    const auto& ops237 = ScnOpcodes::ForVersion(scnOpsDir, "2.37");
    Require(ops237.Layout(0x0A64) && ops237.Layout(0x0A64)->size() == 1, "v2.37 must have 0A64 (V)");
    Require(ops237.Layout(0x0A65) && ops237.Layout(0x0A65)->size() == 2, "v2.37 must have 0A65 (V V)");

    // v2.48: dedicated ops_v248 with v2.47 05D5/05D6 (V V) + all 17 v2.48 opcodes
    Require(ScnOpcodes::TableName("2.48") == "ops_v248", "2.48 must map to ops_v248");
    const auto& ops248 = ScnOpcodes::ForVersion(scnOpsDir, "2.48");
    Require(ops248.Layout(0x05D5) && ops248.Layout(0x05D5)->size() == 2, "v2.48 05D5 must be V V");
    Require(ops248.Layout(0x05D6) && ops248.Layout(0x05D6)->size() == 2, "v2.48 05D6 must be V V");
    const int v248Added[] = {0x0003, 0x0004, 0x02F3, 0x02F4, 0x0406, 0x0407, 0x045D, 0x04A6, 0x04A7,
                             0x0543, 0x0544, 0x0FAA, 0x0FAB, 0x0FAF, 0x0FB0, 0x0FB4, 0xFE14};
    for (int op : v248Added)
        Require(ops248.HasLayout(op), "v2.48 must include all 17 verified v2.48 opcodes");
    const auto* fe14 = ops248.Layout(0xFE14);
    Require(fe14 && fe14->size() == 2 && (*fe14)[0].kind == LayoutItem::Operand
                && (*fe14)[1].kind == LayoutItem::RawBytes && (*fe14)[1].size == 2,
            "v2.48 FE14 must be V b2");

    // v2.49: 0C30 is V V V, 0C31 smear removed, 009C is GLYPH250, 0113/02FD/02FE present
    const auto& ops249 = ScnOpcodes::ForVersion(scnOpsDir, "2.49");
    Require(ops249.Layout(0x0C30) && ops249.Layout(0x0C30)->size() == 3, "v2.49 0C30 must be V V V");
    Require(!ops249.HasLayout(0x0C31), "v2.49 must not contain smeared ghost opcode 0C31");
    Require(ops249.Layout(0x009C) && ops249.Layout(0x009C)->size() == 1
                && (*ops249.Layout(0x009C))[0].kind == LayoutItem::Glyph250,
            "v2.49 009C must use GLYPH250 layout");
    Require(ops249.Layout(0x0113) && ops249.Layout(0x0113)->size() == 3, "v2.49 0113 must be V V V");
    Require(ops249.Layout(0x02FD) && ops249.Layout(0x02FD)->size() == 5, "v2.49 02FD must be V V V V V");
    Require(ops249.Layout(0x02FE) && ops249.Layout(0x02FE)->size() == 3, "v2.49 02FE must be V V V");

    // Execute live v2.49 synthetic bytecode exercising 009C (5-arg add + 2-arg clear), 0113, and 02FD -> 02FE zlib roundtrip!
    MemoryHost host;
    host.Files["probe.bin"] = {1, 2, 3, 4};

    constexpr uint32_t kGlyphData = 0x0200;
    constexpr uint32_t kPayload = 0x0220;
    Bytes code;
    // 009C index=0, text="\x81\x41", w=2, h=2, pixels=L_kGlyphData
    AppendU16(code, 0x009C); AppendImm(code, 0); AppendStr(code, "\x81\x41");
    AppendImm(code, 2); AppendImm(code, 2); AppendRelLabel(code, kGlyphData);
    // 009C index=0, text=0 (2-arg remove form!)
    AppendU16(code, 0x009C); AppendImm(code, 0); AppendImm(code, 0);
    // 0113 archive=0, file="probe.bin", out=g[0] -> 1
    AppendU16(code, 0x0113); AppendImm(code, 0); AppendStr(code, "probe.bin"); AppendGlobal(code, 0);
    // 0113 archive=0, file="missing.bin", out=g[1] -> 0
    AppendU16(code, 0x0113); AppendImm(code, 0); AppendStr(code, "missing.bin"); AppendGlobal(code, 1);
    // 02FD data=L_kPayload, size=16, level=6, block=g[2], blockSize=g[3]
    AppendU16(code, 0x02FD); AppendRelLabel(code, kPayload); AppendImm(code, 16); AppendImm(code, 6);
    AppendGlobal(code, 2); AppendGlobal(code, 3);
    // 02FE block=g[2], data=g[4], size=g[5]
    AppendU16(code, 0x02FE); AppendGlobal(code, 2); AppendGlobal(code, 4); AppendGlobal(code, 5);
    // end 1
    AppendU16(code, 0x0000); AppendImm(code, 1);

    Require(code.size() < kGlyphData, "v2.49 test code overflow");
    code.resize(0x0240, 0);
    code[kGlyphData + 0] = 64; code[kGlyphData + 1] = 32; code[kGlyphData + 2] = 16; code[kGlyphData + 3] = 8;
    const char payload[17] = "OpenShiina-2.49!";
    std::memcpy(&code[kPayload], payload, 16);

    host.Files["start.scn"] = code;
    ScnVm vm(ops249, host);
    vm.EngineVersion = 249;
    vm.ScriptErrorReports = 1;
    Require(vm.LoadModule(0, "start.scn", true), "LoadModule v2.49 start.scn");
    vm.RunFrame(1000);

    Require(vm.QuitRequested, "v2.49 synthetic script should quit cleanly");
    Require(vm.Read32(vm.GAddress(0)) == 1, "v2.49 0113 must report 1 for existing file");
    Require(vm.Read32(vm.GAddress(1)) == 0, "v2.49 0113 must report 0 for missing file");
    Require(vm.Read32(vm.GAddress(3)) > 8, "v2.49 02FD must produce compressed block > 8 bytes");
    int unpackedPtr = vm.Read32(vm.GAddress(4));
    int unpackedSize = vm.Read32(vm.GAddress(5));
    Require(unpackedPtr != 0 && unpackedSize == 16, "v2.49 02FE must restore 16 bytes");
    auto roundtrip = vm.ReadBytes(unpackedPtr, 16);
    Require(std::memcmp(roundtrip.data(), payload, 16) == 0, "v2.49 02FD->02FE zlib roundtrip mismatch");
    std::cout << "PASS: TestCrossVersionOpcodeTables\n";
}

// 3. Task slot bounds: reject slot == Slots (1000) & negative without OOB; accept slots 257..999 in 000E/0011.
void TestTaskSlotBounds(const std::string& scnOpsDir)
{
    const auto& ops = ScnOpcodes::ForVersion(scnOpsDir, "2.50");

    // 3a. Verify valid high slot 500 (> 256) works across 000C, 000D, 000E, 0011, 0012, 000F
    {
        MemoryHost host;
        constexpr uint32_t kTaskEntry = 0x0180;
        Bytes code;
        // 000C 500, L_kTaskEntry
        AppendU16(code, 0x000C); AppendImm(code, 500); AppendRelLabel(code, kTaskEntry);
        // 000D 500 (start -> Flags=1)
        AppendU16(code, 0x000D); AppendImm(code, 500);
        // 0012 500, g[0] (expect 1)
        AppendU16(code, 0x0012); AppendImm(code, 500); AppendGlobal(code, 0);
        // 000E 500 (pause -> Flags=0)
        AppendU16(code, 0x000E); AppendImm(code, 500);
        // 0012 500, g[1] (expect 0)
        AppendU16(code, 0x0012); AppendImm(code, 500); AppendGlobal(code, 1);
        // 0011 500 (resume -> Flags=1)
        AppendU16(code, 0x0011); AppendImm(code, 500);
        // 0012 500, g[2] (expect 1)
        AppendU16(code, 0x0012); AppendImm(code, 500); AppendGlobal(code, 2);
        // 000F 500 (unload -> Flags=0)
        AppendU16(code, 0x000F); AppendImm(code, 500);
        // 0012 500, g[3] (expect 0)
        AppendU16(code, 0x0012); AppendImm(code, 500); AppendGlobal(code, 3);
        // end 1
        AppendU16(code, 0x0000); AppendImm(code, 1);

        code.resize(0x0200, 0);
        // kTaskEntry: 0034 (yield); 0258 L_kTaskEntry
        Bytes task;
        AppendU16(task, 0x0034);
        AppendU16(task, 0x0258); AppendRelLabel(task, kTaskEntry);
        std::memcpy(&code[kTaskEntry], task.data(), task.size());

        host.Files["start.scn"] = code;
        ScnVm vm(ops, host);
        vm.EngineVersion = 250;
        vm.ScriptErrorReports = 1;
        Require(vm.LoadModule(0, "start.scn", true), "LoadModule slot500");
        vm.RunFrame(100);
        Require(vm.QuitRequested, "slot 500 script should complete");
        Require(vm.Read32(vm.GAddress(0)) == 1, "slot 500 Flags after 000D must be 1");
        Require(vm.Read32(vm.GAddress(1)) == 0, "slot 500 Flags after 000E must be 0");
        Require(vm.Read32(vm.GAddress(2)) == 1, "slot 500 Flags after 0011 must be 1");
        Require(vm.Read32(vm.GAddress(3)) == 0, "slot 500 Flags after 000F must be 0");
    }

    // 3b. Verify slot == Slots (1000) returns script error 2 cleanly without OOB across 000C/000D/000E/000F/0011/0012/0016
    auto expectScriptError = [&](const Bytes& badOp, const char* label) {
        MemoryHost host;
        Bytes code = badOp;
        AppendU16(code, 0x0000); AppendImm(code, 1);
        host.Files["start.scn"] = code;
        ScnVm vm(ops, host);
        vm.EngineVersion = 250;
        vm.ScriptErrorReports = 1;
        Require(vm.LoadModule(0, "start.scn", true), "LoadModule OOB test");
        bool threw = false;
        try { vm.RunFrame(10); } catch (const ScnException&) { threw = true; }
        Require(threw, label);
    };

    for (uint32_t badSlot : {uint32_t(ScnVm::Slots), uint32_t(-1)})
    {
        { Bytes b; AppendU16(b, 0x000C); AppendImm(b, badSlot); AppendRelLabel(b, 0); expectScriptError(b, "000C OOB must error"); }
        { Bytes b; AppendU16(b, 0x000D); AppendImm(b, badSlot); expectScriptError(b, "000D OOB must error"); }
        { Bytes b; AppendU16(b, 0x000E); AppendImm(b, badSlot); expectScriptError(b, "000E OOB must error"); }
        { Bytes b; AppendU16(b, 0x000F); AppendImm(b, badSlot); expectScriptError(b, "000F OOB must error"); }
        { Bytes b; AppendU16(b, 0x0011); AppendImm(b, badSlot); expectScriptError(b, "0011 OOB must error"); }
        { Bytes b; AppendU16(b, 0x0012); AppendImm(b, badSlot); AppendGlobal(b, 0); expectScriptError(b, "0012 OOB must error"); }
        { Bytes b; AppendU16(b, 0x0016); AppendImm(b, 0); AppendImm(b, badSlot); AppendImm(b, 0); expectScriptError(b, "0016 OOB must error"); }
    }
    std::cout << "PASS: TestTaskSlotBounds\n";
}

// 4. X86Cpu SSE2 packed-double ops (66 0F 51/58/59/5C/5D/5E/5F, 66 0F C6 SHUFPD, 66/F2/F3 0F E6).
void TestX86CpuSse2PackedDouble()
{
    FlatX86Memory mem(0x4000);
    // Input operands at 0x1000..0x1040, outputs at 0x2000..0x2100
    // A = {4.0, 9.0}, B = {2.0, 3.0}
    mem.WriteDouble(0x1000, 4.0);
    mem.WriteDouble(0x1008, 9.0);
    mem.WriteDouble(0x1010, 2.0);
    mem.WriteDouble(0x1018, 3.0);
    // Int32 pair at 0x1020: {-7, 42}
    mem.Write32(0x1020, uint32_t(-7));
    mem.Write32(0x1024, 42u);
    // Doubles for rounding/truncation at 0x1030: {2.5, -3.75}
    mem.WriteDouble(0x1030, 2.5);
    mem.WriteDouble(0x1038, -3.75);

    // Code at 0x0100: eax=0x1000 (in), edx=0x2000 (out)
    std::vector<uint8_t> code = {
        0xB8, 0x00, 0x10, 0x00, 0x00, // mov eax, 0x1000
        0xBA, 0x00, 0x20, 0x00, 0x00, // mov edx, 0x2000

        // xmm0 = A, xmm1 = B
        0x66, 0x0F, 0x28, 0x00,       // movapd xmm0, [eax]
        0x66, 0x0F, 0x28, 0x48, 0x10, // movapd xmm1, [eax+0x10]

        // ADDPD -> [edx+0x00] = {6.0, 12.0}
        0x66, 0x0F, 0x28, 0xD0,       // movapd xmm2, xmm0
        0x66, 0x0F, 0x58, 0xD1,       // addpd xmm2, xmm1
        0x66, 0x0F, 0x29, 0x12,       // movapd [edx], xmm2

        // SUBPD -> [edx+0x10] = {2.0, 6.0}
        0x66, 0x0F, 0x28, 0xD0,       // movapd xmm2, xmm0
        0x66, 0x0F, 0x5C, 0xD1,       // subpd xmm2, xmm1
        0x66, 0x0F, 0x29, 0x52, 0x10, // movapd [edx+0x10], xmm2

        // MULPD -> [edx+0x20] = {8.0, 27.0}
        0x66, 0x0F, 0x28, 0xD0,       // movapd xmm2, xmm0
        0x66, 0x0F, 0x59, 0xD1,       // mulpd xmm2, xmm1
        0x66, 0x0F, 0x29, 0x52, 0x20, // movapd [edx+0x20], xmm2

        // DIVPD -> [edx+0x30] = {2.0, 3.0}
        0x66, 0x0F, 0x28, 0xD0,       // movapd xmm2, xmm0
        0x66, 0x0F, 0x5E, 0xD1,       // divpd xmm2, xmm1
        0x66, 0x0F, 0x29, 0x52, 0x30, // movapd [edx+0x30], xmm2

        // SQRTPD xmm2, xmm0 -> [edx+0x40] = {2.0, 3.0}
        0x66, 0x0F, 0x51, 0xD0,       // sqrtpd xmm2, xmm0
        0x66, 0x0F, 0x29, 0x52, 0x40, // movapd [edx+0x40], xmm2

        // MINPD -> [edx+0x50] = {2.0, 3.0}; MAXPD -> [edx+0x60] = {4.0, 9.0}
        0x66, 0x0F, 0x28, 0xD0,       // movapd xmm2, xmm0
        0x66, 0x0F, 0x5D, 0xD1,       // minpd xmm2, xmm1
        0x66, 0x0F, 0x29, 0x52, 0x50, // movapd [edx+0x50], xmm2
        0x66, 0x0F, 0x28, 0xD0,       // movapd xmm2, xmm0
        0x66, 0x0F, 0x5F, 0xD1,       // maxpd xmm2, xmm1
        0x66, 0x0F, 0x29, 0x52, 0x60, // movapd [edx+0x60], xmm2

        // SHUFPD xmm2, xmm1, 0x01 -> {A.hi=9.0, B.lo=2.0}; imm 0x02 -> {A.lo=4.0, B.hi=3.0}
        0x66, 0x0F, 0x28, 0xD0,       // movapd xmm2, xmm0
        0x66, 0x0F, 0xC6, 0xD1, 0x01, // shufpd xmm2, xmm1, 1
        0x66, 0x0F, 0x29, 0x52, 0x70, // movapd [edx+0x70], xmm2
        0x66, 0x0F, 0x28, 0xD0,       // movapd xmm2, xmm0
        0x66, 0x0F, 0xC6, 0xD1, 0x02, // shufpd xmm2, xmm1, 2
        0x66, 0x0F, 0x29, 0x92, 0x80, 0x00, 0x00, 0x00, // movapd [edx+0x80], xmm2

        // CVTDQ2PD xmm3, [eax+0x20] -> {-7.0, 42.0}
        0xF3, 0x0F, 0xE6, 0x58, 0x20,
        0x66, 0x0F, 0x29, 0x9A, 0x90, 0x00, 0x00, 0x00, // movapd [edx+0x90], xmm3

        // CVTTPD2DQ xmm4, [eax+0x30] -> {2, -3, 0, 0}
        0x66, 0x0F, 0xE6, 0x60, 0x30,
        0x66, 0x0F, 0x7F, 0xA2, 0xA0, 0x00, 0x00, 0x00, // movdqa [edx+0xA0], xmm4

        // CVTPD2DQ xmm5, [eax+0x30] -> {2 (round-to-even), -4, 0, 0}
        0xF2, 0x0F, 0xE6, 0x68, 0x30,
        0x66, 0x0F, 0x7F, 0xAA, 0xB0, 0x00, 0x00, 0x00, // movdqa [edx+0xB0], xmm5

        0xC3 // ret
    };
    mem.LoadCode(0x0100, code);

    X86Cpu cpu(mem);
    cpu.Call(0x0100, 0, 0x3F00);

    Require(mem.ReadDouble(0x2000) == 6.0 && mem.ReadDouble(0x2008) == 12.0, "ADDPD failed");
    Require(mem.ReadDouble(0x2010) == 2.0 && mem.ReadDouble(0x2018) == 6.0, "SUBPD failed");
    Require(mem.ReadDouble(0x2020) == 8.0 && mem.ReadDouble(0x2028) == 27.0, "MULPD failed");
    Require(mem.ReadDouble(0x2030) == 2.0 && mem.ReadDouble(0x2038) == 3.0, "DIVPD failed");
    Require(mem.ReadDouble(0x2040) == 2.0 && mem.ReadDouble(0x2048) == 3.0, "SQRTPD failed");
    Require(mem.ReadDouble(0x2050) == 2.0 && mem.ReadDouble(0x2058) == 3.0, "MINPD failed");
    Require(mem.ReadDouble(0x2060) == 4.0 && mem.ReadDouble(0x2068) == 9.0, "MAXPD failed");
    Require(mem.ReadDouble(0x2070) == 9.0 && mem.ReadDouble(0x2078) == 2.0, "SHUFPD(1) failed");
    Require(mem.ReadDouble(0x2080) == 4.0 && mem.ReadDouble(0x2088) == 3.0, "SHUFPD(2) failed");
    Require(mem.ReadDouble(0x2090) == -7.0 && mem.ReadDouble(0x2098) == 42.0, "CVTDQ2PD failed");
    Require(int32_t(mem.Read32(0x20A0)) == 2 && int32_t(mem.Read32(0x20A4)) == -3 && mem.Read32(0x20A8) == 0, "CVTTPD2DQ failed");
    Require(int32_t(mem.Read32(0x20B0)) == 2 && int32_t(mem.Read32(0x20B4)) == -4 && mem.Read32(0x20B8) == 0, "CVTPD2DQ failed");
    std::cout << "PASS: TestX86CpuSse2PackedDouble\n";
}

// 5. DBCS-aware SjisFind / SjisFindLast / SjisTrim / SjisFold & mixed-encoding title detection.
void TestDbcsHelpersAndMixedTitle()
{
    struct RestoreEncoding
    {
        Text::Encoding prev = Text::GetActiveEncoding();
        ~RestoreEncoding() { Text::SetActiveEncoding(prev); }
    } restore;

    // GBK character with lead byte in 0xA0..0xDF and ASCII trail byte 0x5C ('\\'): e.g. 0xB0 0x5C
    Text::SetActiveEncoding(Text::Encoding::Gbk);
    std::string gbkWithTrailBackslash = std::string("\xB0\\") + "dir\\file.txt";
    Require(SjisFind(gbkWithTrailBackslash, '\\') == 5, "GBK SjisFind must skip 0xB0 0x5C trail backslash");
    Require(SjisFindLast(gbkWithTrailBackslash, '\\') == 5, "GBK SjisFindLast must find real separator");

    std::string gbkPadded = "\xA1\xA1" + Text::FromUtf8("测试", Text::Encoding::Gbk) + "\xA1\xA1 ";
    Require(SjisTrim(gbkPadded) == Text::FromUtf8("测试", Text::Encoding::Gbk), "GBK SjisTrim must trim 0xA1 0xA1");

    // Big5 full-width space 0xA1 0xA1 + trail-byte safety
    Text::SetActiveEncoding(Text::Encoding::Big5);
    std::string big5WithTrailBracket = std::string("\xA4]") + "arr[1]";
    Require(SjisFind(big5WithTrailBracket, ']') == 7, "Big5 SjisFind must skip 0xA4 0x5D trail bracket");
    std::string big5Padded = "\xA1\xA1" + Text::FromUtf8("測試", Text::Encoding::Big5) + "\xA1\xA1";
    Require(SjisTrim(big5Padded) == Text::FromUtf8("測試", Text::Encoding::Big5), "Big5 SjisTrim must trim 0xA1 0xA1");

    // CP932 unchanged
    Text::SetActiveEncoding(Text::Encoding::Cp932);
    std::string sjisPadded = "\x81\x40" + Text::FromUtf8("表\\", Text::Encoding::Cp932) + "\x81\x40";
    Require(SjisTrim(sjisPadded) == Text::FromUtf8("表\\", Text::Encoding::Cp932), "CP932 SjisTrim must trim 0x81 0x40");

    // Mixed-encoding title detection (untranslated CP932 title in GBK overlay vs real GBK/Big5 titles)
    std::string cp932Katakana = Text::FromUtf8("テストゲームタイトル", Text::Encoding::Cp932);
    std::string gbkTitle = Text::FromUtf8("简体中文游戏标题", Text::Encoding::Gbk);
    std::string big5Title = Text::FromUtf8("繁體中文遊戲標題！", Text::Encoding::Big5);
    Require(Text::DetectEncodingFromSamples({cp932Katakana}, Text::Encoding::Auto) == Text::Encoding::Cp932,
            "CP932 katakana title must detect as Cp932");
    Require(Text::DetectEncodingFromSamples({gbkTitle}, Text::Encoding::Auto) == Text::Encoding::Gbk,
            "GBK title must detect as Gbk");
    Require(Text::DetectEncodingFromSamples({big5Title}, Text::Encoding::Auto) == Text::Encoding::Big5,
            "Big5 title must detect as Big5");
    std::cout << "PASS: TestDbcsHelpersAndMixedTitle\n";
}

} // namespace

int main(int argc, char** argv)
{
    std::string scnOpsDir = argc > 1 ? std::string(argv[1]) : FindScnOpsDir(argv[0]);
    TestSelfModifyingCodeInvalidation(scnOpsDir);
    TestCrossVersionOpcodeTables(scnOpsDir);
    TestTaskSlotBounds(scnOpsDir);
    TestX86CpuSse2PackedDouble();
    TestDbcsHelpersAndMixedTitle();
    std::cout << "ALL VMCHECK TESTS PASSED\n";
    return 0;
}
