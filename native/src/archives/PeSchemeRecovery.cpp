#include "archives/PeSchemeRecovery.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <miniz.h>
#include <mutex>
#include <regex>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "archives/FormatManager.h"
#include "archives/WarcOpener.h"
#include "game/GameData.h"
#include "io/ArcView.h"
#include "io/Binary.h"
#include "io/Checksum.h"
#include "platform/Files.h"
#include "scripting/X86Cpu.h"
#include "text/Text.h"

namespace openshiina::archives {

namespace {

constexpr uint32_t kMaxVirtualImage = 32u * 1024u * 1024u;
constexpr uint32_t kMaxDataSectionRead = 512u * 1024u;

struct PeSection
{
    std::string Name;
    uint32_t VirtualSize = 0;
    uint32_t VirtualAddress = 0;
    uint32_t RawSize = 0;
    uint32_t RawOffset = 0;
};

struct PeImage
{
    uint32_t ImageBase = 0x00400000u;
    uint32_t EntryPointRva = 0;
    uint32_t TimeDateStamp = 0;
    bool LargeAddressAware = false;
    std::vector<PeSection> Sections;
    Bytes Image;
};

bool LoadAndUnpackPe(const std::string& exePath, PeImage& out)
{
    auto fileSizeOpt = Files::FileSize(exePath);
    if (!fileSizeOpt || *fileSizeOpt < 0x200)
        return false;
    uint64_t fileSize = static_cast<uint64_t>(*fileSizeOpt);

    uint8_t hdr[4096];
    uint32_t got = Files::ReadAt(exePath, 0, hdr, static_cast<uint32_t>(std::min<uint64_t>(sizeof(hdr), fileSize)));
    if (got < 0x100 || hdr[0] != 'M' || hdr[1] != 'Z')
        return false;

    uint32_t peOff = LittleEndian::ToUInt32(hdr + 0x3C);
    if (peOff + 24 > got || std::memcmp(hdr + peOff, "PE\0\0", 4) != 0)
        return false;

    uint16_t numSections = LittleEndian::ToUInt16(hdr + peOff + 6);
    out.TimeDateStamp = LittleEndian::ToUInt32(hdr + peOff + 8);
    uint16_t optSize = LittleEndian::ToUInt16(hdr + peOff + 20);
    uint16_t characteristics = LittleEndian::ToUInt16(hdr + peOff + 22);
    out.LargeAddressAware = (characteristics & 0x0020u) != 0;

    uint32_t optOff = peOff + 24;
    if (optOff + optSize > got || optSize < 0x60)
        return false;
    // Must be PE32 (0x010B)
    if (LittleEndian::ToUInt16(hdr + optOff) != 0x010Bu)
        return false;

    out.EntryPointRva = LittleEndian::ToUInt32(hdr + optOff + 16);
    out.ImageBase = LittleEndian::ToUInt32(hdr + optOff + 28);

    uint32_t secOff = optOff + optSize;
    if (numSections == 0 || numSections > 64 || secOff + uint32_t(numSections) * 40u > got)
        return false;

    uint32_t maxVa = 0;
    out.Sections.clear();
    out.Sections.reserve(numSections);
    for (uint16_t i = 0; i < numSections; ++i)
    {
        const uint8_t* s = hdr + secOff + size_t(i) * 40;
        PeSection sec;
        size_t nlen = 0;
        while (nlen < 8 && s[nlen] != 0)
            ++nlen;
        sec.Name.assign(reinterpret_cast<const char*>(s), nlen);
        sec.VirtualSize = LittleEndian::ToUInt32(s + 8);
        sec.VirtualAddress = LittleEndian::ToUInt32(s + 12);
        sec.RawSize = LittleEndian::ToUInt32(s + 16);
        sec.RawOffset = LittleEndian::ToUInt32(s + 20);
        uint32_t span = std::max(sec.VirtualSize, sec.RawSize);
        if (sec.VirtualAddress > kMaxVirtualImage || span > kMaxVirtualImage || sec.VirtualAddress + span > kMaxVirtualImage)
            return false;
        maxVa = std::max(maxVa, sec.VirtualAddress + span);
        out.Sections.push_back(std::move(sec));
    }
    if (maxVa < 0x2000 || maxVa > kMaxVirtualImage)
        return false;

    out.Image.assign(maxVa, 0);

    // Read only sections needed for code/key recovery (.text, .rdata, first 512 KiB of .data, .riox*).
    for (const auto& sec : out.Sections)
    {
        if (sec.RawSize == 0 || sec.RawOffset >= fileSize)
            continue;
        bool want = (sec.Name == ".text" || sec.Name == ".rdata" || sec.Name == ".data" || sec.Name.rfind(".riox", 0) == 0);
        if (!want)
            continue;
        uint32_t toRead = static_cast<uint32_t>(std::min<uint64_t>(sec.RawSize, fileSize - sec.RawOffset));
        if (sec.Name == ".data" && toRead > kMaxDataSectionRead)
            toRead = kMaxDataSectionRead;
        if (sec.VirtualAddress + toRead > out.Image.size())
            toRead = static_cast<uint32_t>(out.Image.size() - sec.VirtualAddress);
        uint32_t readTotal = Files::ReadAt(exePath, static_cast<int64_t>(sec.RawOffset), out.Image.data() + sec.VirtualAddress, toRead);
        if (readTotal != toRead)
            return false;
    }

    // Static .riox unpacker (Variant A: 2-region call stub; Variant B: 1-region inline loop).
    bool epInRiox = false;
    for (const auto& sec : out.Sections)
    {
        if (sec.Name.rfind(".riox", 0) == 0 && out.EntryPointRva >= sec.VirtualAddress
            && out.EntryPointRva < sec.VirtualAddress + std::max(sec.VirtualSize, sec.RawSize))
        {
            epInRiox = true;
            break;
        }
    }
    if (epInRiox && out.EntryPointRva + 0x60 <= out.Image.size())
    {
        const uint8_t* stub = out.Image.data() + out.EntryPointRva;
        static const uint8_t kRioxPrologue[7] = {0x90, 0x53, 0x51, 0x52, 0x56, 0x57, 0xBE};
        if (std::memcmp(stub, kRioxPrologue, sizeof(kRioxPrologue)) == 0 && stub[11] == 0xB9 && stub[16] == 0xBB)
        {
            uint32_t va1 = LittleEndian::ToUInt32(stub + 7);
            uint32_t len1 = LittleEndian::ToUInt32(stub + 12);
            uint32_t key = LittleEndian::ToUInt32(stub + 17);
            std::vector<std::pair<uint32_t, uint32_t>> regions;
            if (va1 >= out.ImageBase)
                regions.emplace_back(va1 - out.ImageBase, len1);

            if (stub[28] == 0xE8 && stub[33] == 0xBE && stub[38] == 0xB9 && stub[43] == 0xE8)
            {
                uint32_t va2 = LittleEndian::ToUInt32(stub + 34);
                uint32_t len2 = LittleEndian::ToUInt32(stub + 39);
                if (va2 >= out.ImageBase)
                    regions.emplace_back(va2 - out.ImageBase, len2);
            }

            // Locate expected CRC check: 83 F0 FF 5F 3D <crc>
            bool hasExpectedCrc = false;
            uint32_t expectedCrc = 0;
            size_t scanLimit = std::min<size_t>(0x120, out.Image.size() - out.EntryPointRva);
            for (size_t i = 28; i + 9 <= scanLimit; ++i)
            {
                if (stub[i] == 0x83 && stub[i + 1] == 0xF0 && stub[i + 2] == 0xFF && stub[i + 3] == 0x5F && stub[i + 4] == 0x3D)
                {
                    expectedCrc = LittleEndian::ToUInt32(stub + i + 5);
                    hasExpectedCrc = true;
                    break;
                }
            }

            uint32_t ebx = key;
            mz_ulong crc = mz_crc32(0, nullptr, 0);
            for (const auto& [rva, len] : regions)
            {
                if (rva >= out.Image.size() || len > out.Image.size() - rva)
                    return false;
                for (uint32_t i = 0; i < len; ++i)
                {
                    ebx = ebx * 5u + 0x3711u;
                    out.Image[rva + i] ^= static_cast<uint8_t>(ebx);
                }
                crc = mz_crc32(crc, out.Image.data() + rva, len);
            }
            if (hasExpectedCrc && static_cast<uint32_t>(crc) != expectedCrc)
                return false;
        }
    }
    return true;
}

size_t FindBytes(const Bytes& hay, const void* needle, size_t needleLen, size_t start = 0, size_t end = SIZE_MAX)
{
    end = std::min(end, hay.size());
    if (needleLen == 0 || start >= end || end - start < needleLen)
        return SIZE_MAX;
    const uint8_t* p = static_cast<const uint8_t*>(needle);
    auto it = std::search(hay.begin() + ptrdiff_t(start), hay.begin() + ptrdiff_t(end), p, p + needleLen);
    return (it == hay.begin() + ptrdiff_t(end)) ? SIZE_MAX : static_cast<size_t>(it - hay.begin());
}

size_t FindPngEnd(const Bytes& img, size_t pos)
{
    static const uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (pos + 8 > img.size() || std::memcmp(img.data() + pos, kPngSig, 8) != 0)
        return SIZE_MAX;
    size_t p = pos + 8;
    while (p + 12 <= img.size())
    {
        uint32_t len = BigEndian::ToUInt32(img.data() + p);
        if (len > img.size() - p - 12)
            return SIZE_MAX;
        bool iend = std::memcmp(img.data() + p + 4, "IEND", 4) == 0;
        p += 12 + size_t(len);
        if (iend)
            return p;
    }
    return SIZE_MAX;
}

/// Decodes a standard 8-bit RGB/RGBA PNG (such as the 48x48 Region PNG) into BGRA bytes.
std::optional<Bytes> DecodeRegionPngToBgra(const uint8_t* png, size_t len)
{
    static const uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (len < 33 || std::memcmp(png, kPngSig, 8) != 0)
        return std::nullopt;
    uint32_t w = 0, h = 0;
    uint8_t bitDepth = 0, colorType = 0;
    Bytes idat;
    size_t p = 8;
    while (p + 12 <= len)
    {
        uint32_t clen = BigEndian::ToUInt32(png + p);
        if (clen > len - p - 12)
            return std::nullopt;
        const uint8_t* ctype = png + p + 4;
        const uint8_t* cdata = png + p + 8;
        if (std::memcmp(ctype, "IHDR", 4) == 0 && clen >= 13)
        {
            w = BigEndian::ToUInt32(cdata);
            h = BigEndian::ToUInt32(cdata + 4);
            bitDepth = cdata[8];
            colorType = cdata[9];
        }
        else if (std::memcmp(ctype, "IDAT", 4) == 0)
        {
            idat.insert(idat.end(), cdata, cdata + clen);
        }
        else if (std::memcmp(ctype, "IEND", 4) == 0)
        {
            break;
        }
        p += 12 + size_t(clen);
    }
    if (w == 0 || h == 0 || w > 512 || h > 512 || bitDepth != 8 || (colorType != 2 && colorType != 6) || idat.empty())
        return std::nullopt;

    size_t bpp = (colorType == 6) ? 4 : 3;
    size_t stride = size_t(w) * bpp;
    Bytes raw(size_t(h) * (1 + stride));
    mz_ulong dstLen = static_cast<mz_ulong>(raw.size());
    if (mz_uncompress(raw.data(), &dstLen, idat.data(), static_cast<mz_ulong>(idat.size())) != MZ_OK || dstLen != raw.size())
        return std::nullopt;

    Bytes prev(stride, 0), cur(stride, 0);
    Bytes out(size_t(w) * size_t(h) * 4);
    auto paeth = [](int a, int b, int c) -> uint8_t {
        int pr = a + b - c;
        int pa = std::abs(pr - a), pb = std::abs(pr - b), pc = std::abs(pr - c);
        if (pa <= pb && pa <= pc) return static_cast<uint8_t>(a);
        if (pb <= pc) return static_cast<uint8_t>(b);
        return static_cast<uint8_t>(c);
    };
    for (uint32_t y = 0; y < h; ++y)
    {
        const uint8_t* row = raw.data() + size_t(y) * (1 + stride);
        uint8_t filter = row[0];
        const uint8_t* src = row + 1;
        for (size_t x = 0; x < stride; ++x)
        {
            uint8_t a = (x >= bpp) ? cur[x - bpp] : 0;
            uint8_t b = prev[x];
            uint8_t c = (x >= bpp) ? prev[x - bpp] : 0;
            uint8_t v = src[x];
            switch (filter)
            {
            case 0: cur[x] = v; break;
            case 1: cur[x] = static_cast<uint8_t>(v + a); break;
            case 2: cur[x] = static_cast<uint8_t>(v + b); break;
            case 3: cur[x] = static_cast<uint8_t>(v + ((int(a) + int(b)) >> 1)); break;
            case 4: cur[x] = static_cast<uint8_t>(v + paeth(a, b, c)); break;
            default: return std::nullopt;
            }
        }
        uint8_t* dst = out.data() + size_t(y) * size_t(w) * 4;
        for (uint32_t x = 0; x < w; ++x)
        {
            uint8_t r = cur[size_t(x) * bpp + 0];
            uint8_t g = cur[size_t(x) * bpp + 1];
            uint8_t bl = cur[size_t(x) * bpp + 2];
            uint8_t a = (bpp == 4) ? cur[size_t(x) * bpp + 3] : 255;
            dst[size_t(x) * 4 + 0] = bl;
            dst[size_t(x) * 4 + 1] = g;
            dst[size_t(x) * 4 + 2] = r;
            dst[size_t(x) * 4 + 3] = a;
        }
        std::swap(prev, cur);
    }
    return out;
}

/// Generic ExtraCrypt running an embedded v2.49/v2.50 YPK1 x86 plugin inside X86Cpu.
class X86ExtraCrypt final : public IDecryptExtra
{
public:
    X86ExtraCrypt(Bytes code, uint32_t initFlags, uint32_t seed, uint32_t extraField, uint32_t packedSize)
        : m_code(std::move(code)), m_flags(initFlags), m_seed(seed), m_extra(extraField), m_packedSize(packedSize)
    {
        // Invoke plugin init (flags = 1) so it populates supported flags in ctx[0].
        Bytes dummy;
        Invoke(dummy, 0, 0, 1u);
    }

    void Decrypt(Bytes& data, size_t index, uint32_t length, uint32_t flags) override
    {
        if (length == 0 || index + length > data.size())
            return;
        std::lock_guard<std::mutex> lock(m_mutex);
        if ((m_flags & flags) != flags)
            return;
        Invoke(data, index, length, flags);
    }

private:
    static constexpr uint32_t kCodeBase = 0x00100000u;
    static constexpr uint32_t kCtxBase = 0x00200000u;
    static constexpr uint32_t kHeapBase = 0x00300000u;
    static constexpr uint32_t kDataBase = 0x01000000u;
    static constexpr uint32_t kStackBase = 0x00780000u;
    static constexpr uint32_t kStackSize = 0x00080000u;
    static constexpr uint32_t kStackTop = kStackBase + kStackSize - 0x100u;

    static constexpr uint32_t kStubLoadLibraryA = 0xFFFF0000u;
    static constexpr uint32_t kStubGetProcAddress = 0xFFFF0004u;
    static constexpr uint32_t kStubGlobalAlloc = 0xFFFF0008u;
    static constexpr uint32_t kStubGlobalFree = 0xFFFF000Cu;
    static constexpr uint32_t kStubLocalAlloc = 0xFFFF0010u;
    static constexpr uint32_t kStubLocalFree = 0xFFFF0014u;
    static constexpr uint32_t kStubVirtualAlloc = 0xFFFF0018u;
    static constexpr uint32_t kStubVirtualFree = 0xFFFF001Cu;
    static constexpr uint32_t kStubGetCurrentProcess = 0xFFFF0020u;
    static constexpr uint32_t kStubFlushInstructionCache = 0xFFFF0024u;

    struct PluginMem final : public scripting::IX86Memory
    {
        Bytes& Code;
        uint8_t Ctx[32] = {};
        Bytes Stack;
        Bytes Heap;
        uint32_t HeapCursor = 0;
        uint8_t* DataPtr = nullptr;
        uint32_t DataLen = 0;

        explicit PluginMem(Bytes& code) : Code(code), Stack(kStackSize, 0), Heap(4u * 1024u * 1024u, 0) {}

        uint8_t* Ptr(uint32_t addr, uint32_t size)
        {
            if (addr >= kCodeBase && addr + size <= kCodeBase + Code.size())
                return Code.data() + (addr - kCodeBase);
            if (addr >= kCtxBase && addr + size <= kCtxBase + sizeof(Ctx))
                return Ctx + (addr - kCtxBase);
            if (addr >= kStackBase && addr + size <= kStackBase + Stack.size())
                return Stack.data() + (addr - kStackBase);
            if (addr >= kHeapBase && addr + size <= kHeapBase + Heap.size())
                return Heap.data() + (addr - kHeapBase);
            if (DataPtr && addr >= kDataBase && addr + size <= kDataBase + DataLen)
                return DataPtr + (addr - kDataBase);
            return nullptr;
        }

        uint8_t Read8(uint32_t addr) override
        {
            uint8_t* p = Ptr(addr, 1);
            return p ? *p : 0;
        }
        uint16_t Read16(uint32_t addr) override
        {
            uint8_t* p = Ptr(addr, 2);
            return p ? LittleEndian::ToUInt16(p) : 0;
        }
        uint32_t Read32(uint32_t addr) override
        {
            uint8_t* p = Ptr(addr, 4);
            return p ? LittleEndian::ToUInt32(p) : 0;
        }
        void Write8(uint32_t addr, uint8_t val) override
        {
            if (uint8_t* p = Ptr(addr, 1)) *p = val;
        }
        void Write16(uint32_t addr, uint16_t val) override
        {
            if (uint8_t* p = Ptr(addr, 2))
            {
                p[0] = uint8_t(val);
                p[1] = uint8_t(val >> 8);
            }
        }
        void Write32(uint32_t addr, uint32_t val) override
        {
            if (uint8_t* p = Ptr(addr, 4))
            {
                p[0] = uint8_t(val);
                p[1] = uint8_t(val >> 8);
                p[2] = uint8_t(val >> 16);
                p[3] = uint8_t(val >> 24);
            }
        }

        std::string ReadCString(uint32_t addr)
        {
            std::string s;
            for (uint32_t i = 0; i < 128; ++i)
            {
                uint8_t c = Read8(addr + i);
                if (c == 0) break;
                s.push_back(char(c));
            }
            return s;
        }

        uint32_t Alloc(uint32_t bytes)
        {
            uint32_t aligned = (bytes + 15u) & ~15u;
            if (aligned == 0) aligned = 16;
            if (HeapCursor + aligned > Heap.size())
                return 0;
            uint32_t addr = kHeapBase + HeapCursor;
            std::memset(Heap.data() + HeapCursor, 0, aligned);
            HeapCursor += aligned;
            return addr;
        }

        bool CallExternal(uint32_t target, scripting::X86Cpu& cpu) override
        {
            if (target < 0xFFFF0000u || target > 0xFFFF003Fu)
                return false;
            // All Win32 Kernel32 stubs use stdcall: args are at [esp+0], [esp+4], ...
            uint32_t esp = cpu.R[4];
            switch (target)
            {
            case kStubLoadLibraryA: // HMODULE LoadLibraryA(LPCSTR)
                cpu.R[0] = 0x70000000u;
                cpu.R[4] = esp + 4;
                return true;
            case kStubGetProcAddress: // FARPROC GetProcAddress(HMODULE, LPCSTR)
            {
                uint32_t namePtr = Read32(esp + 4);
                std::string name = ReadCString(namePtr);
                uint32_t fn = 0;
                if (Text::EqualsIgnoreCase(name, "GlobalAlloc")) fn = kStubGlobalAlloc;
                else if (Text::EqualsIgnoreCase(name, "GlobalFree")) fn = kStubGlobalFree;
                else if (Text::EqualsIgnoreCase(name, "LocalAlloc")) fn = kStubLocalAlloc;
                else if (Text::EqualsIgnoreCase(name, "LocalFree")) fn = kStubLocalFree;
                else if (Text::EqualsIgnoreCase(name, "VirtualAlloc")) fn = kStubVirtualAlloc;
                else if (Text::EqualsIgnoreCase(name, "VirtualFree")) fn = kStubVirtualFree;
                else if (Text::EqualsIgnoreCase(name, "GetCurrentProcess")) fn = kStubGetCurrentProcess;
                else if (Text::EqualsIgnoreCase(name, "FlushInstructionCache")) fn = kStubFlushInstructionCache;
                cpu.R[0] = fn;
                cpu.R[4] = esp + 8;
                return true;
            }
            case kStubGlobalAlloc:
            case kStubLocalAlloc:
            {
                uint32_t bytes = Read32(esp + 4);
                cpu.R[0] = Alloc(bytes);
                cpu.R[4] = esp + 8;
                return true;
            }
            case kStubGlobalFree:
            case kStubLocalFree:
                cpu.R[0] = 0;
                cpu.R[4] = esp + 4;
                return true;
            case kStubVirtualAlloc:
            {
                uint32_t bytes = Read32(esp + 4);
                cpu.R[0] = Alloc(bytes);
                cpu.R[4] = esp + 16;
                return true;
            }
            case kStubVirtualFree:
                cpu.R[0] = 1;
                cpu.R[4] = esp + 12;
                return true;
            case kStubGetCurrentProcess:
                cpu.R[0] = 0xFFFFFFFFu;
                return true;
            case kStubFlushInstructionCache:
                cpu.R[0] = 1;
                cpu.R[4] = esp + 12;
                return true;
            default:
                return false;
            }
        }
    };

    void Invoke(Bytes& data, size_t index, uint32_t length, uint32_t flags)
    {
        PluginMem mem(m_code);
        auto put32 = [&](size_t off, uint32_t v) {
            mem.Ctx[off + 0] = uint8_t(v);
            mem.Ctx[off + 1] = uint8_t(v >> 8);
            mem.Ctx[off + 2] = uint8_t(v >> 16);
            mem.Ctx[off + 3] = uint8_t(v >> 24);
        };
        put32(0x00, m_flags);
        put32(0x04, uint32_t(m_code.size()));
        put32(0x08, kCodeBase);
        put32(0x0C, m_seed);
        put32(0x10, m_extra);
        put32(0x14, m_packedSize);

        if (length > 0)
        {
            mem.DataPtr = data.data() + index;
            mem.DataLen = length;
        }
        uint32_t args[6] = {
            kStubLoadLibraryA,
            kStubGetProcAddress,
            length > 0 ? kDataBase : 0u,
            length,
            flags,
            kCtxBase,
        };
        scripting::X86Cpu cpu(mem);
        cpu.CallArgs(kCodeBase, args, 6, kStackTop);
        m_flags = LittleEndian::ToUInt32(mem.Ctx);
    }

    Bytes m_code;
    uint32_t m_flags = 0;
    uint32_t m_seed = 0;
    uint32_t m_extra = 0;
    uint32_t m_packedSize = 0;
    std::mutex m_mutex;
};

int ParseIniVersion(const std::string& folder)
{
    auto iniPath = game::GameData::EngineIni(folder);
    if (!iniPath)
        return 0;
    Bytes bytes;
    if (!Files::ReadAll(*iniPath, bytes))
        return 0;
    std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    std::smatch m;
    static const std::regex re(R"(v(\d+)\.(\d+))", std::regex::icase);
    if (!std::regex_search(text, m, re))
        return 0;
    int major = std::stoi(m[1].str());
    int minor = std::stoi(m[2].str());
    return major * 1000 + minor * 10;
}

std::optional<Bytes> SharedDecodeBinForVersion(int version)
{
    auto* fm = FormatManager::Instance();
    if (!fm)
        return std::nullopt;
    // Prefer a scheme of matching version range (>= 2470 vs < 2470) with a DecodeBin.
    bool wantModern = (version >= 2470);
    for (const auto& s : fm->KnownSchemes())
    {
        if (!s->DecodeBin || s->DecodeBin->size() < 0x2000)
            continue;
        if ((s->Version >= 2470) == wantModern)
            return s->DecodeBin;
    }
    for (const auto& s : fm->KnownSchemes())
        if (s->DecodeBin && s->DecodeBin->size() >= 0x2000)
            return s->DecodeBin;
    return std::nullopt;
}

std::optional<std::string_view> KnownMagicStart(const std::string& name)
{
    std::string ext = Files::Extension(name);
    if (Text::EqualsIgnoreCase(ext, ".s25")) return std::string_view("S25\0", 4);
    if (Text::EqualsIgnoreCase(ext, ".ogv")) return std::string_view("OGV\0", 4);
    if (Text::EqualsIgnoreCase(ext, ".ogg")) return std::string_view("OggS", 4);
    if (Text::EqualsIgnoreCase(ext, ".wav")) return std::string_view("RIFF", 4);
    return std::nullopt;
}

} // namespace

bool PeSchemeRecovery::ValidateScheme(const std::string& folder, const std::shared_ptr<const EncryptionScheme>& scheme)
{
    if (!scheme || !Files::IsDirectory(folder))
        return false;

    std::vector<std::pair<int64_t, std::string>> wars;
    for (const std::string& name : Files::FileNames(folder))
    {
        if (!Text::EqualsIgnoreCase(Files::Extension(name), ".war"))
            continue;
        std::string full = Files::Combine(folder, name);
        if (!WarcOpener::ArchiveVersion(full).has_value())
            continue;
        if (auto sz = Files::FileSize(full))
            wars.emplace_back(*sz, std::move(full));
    }
    if (wars.empty())
        return false;
    std::stable_sort(wars.begin(), wars.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    int openedCount = 0;
    int magicTried = 0, magicRight = 0;
    int otherTried = 0, otherRight = 0;
    for (const auto& [size, path] : wars)
    {
        if (magicTried >= 6)
            break;
        std::unique_ptr<WarcArchive> warc;
        try
        {
            warc = WarcOpener::TryOpen(std::make_unique<ArcView>(path), scheme);
        }
        catch (...)
        {
            warc = nullptr;
        }
        if (!warc)
            continue;
        ++openedCount;
        int here = 0;
        for (const auto& entry : warc->Entries)
        {
            if (auto magic = KnownMagicStart(entry.Name))
            {
                ++magicTried;
                try
                {
                    Bytes bytes = WarcOpener::OpenEntry(*warc, entry);
                    if (bytes.size() >= magic->size() && std::memcmp(bytes.data(), magic->data(), magic->size()) == 0)
                        ++magicRight;
                }
                catch (...)
                {
                }
                if (++here >= 3 || magicTried >= 6)
                    break;
            }
        }
        if (magicRight < magicTried)
            return false;

        // If this archive had no S25/Ogg/Wav entries (e.g. *_S.WAR or *_T.WAR), verify one entry unpacks cleanly.
        if (here == 0 && otherTried < 2)
        {
            for (const auto& entry : warc->Entries)
            {
                if (entry.Size < 16)
                    continue;
                ++otherTried;
                try
                {
                    Bytes bytes = WarcOpener::OpenEntry(*warc, entry);
                    if (!bytes.empty())
                        ++otherRight;
                }
                catch (...)
                {
                }
                break;
            }
        }
    }
    if (openedCount == 0)
        return false;
    if (magicTried > 0)
        return magicRight == magicTried;
    return otherTried > 0 && otherRight == otherTried;
}

std::shared_ptr<EncryptionScheme> PeSchemeRecovery::FromExecutable(const std::string& exePath, int iniVersion)
{
    PeImage pe;
    if (!LoadAndUnpackPe(exePath, pe))
        return nullptr;

    static const char kCryptAnchor[] = "Crypt Type Yoshikun";
    size_t ckPos = FindBytes(pe.Image, kCryptAnchor, sizeof(kCryptAnchor) - 1);
    if (ckPos == SIZE_MAX || ckPos + 64 > pe.Image.size())
        return nullptr;

    auto scheme = std::make_shared<EncryptionScheme>();
    scheme->Name = Files::FileNameWithoutExtension(exePath);
    if (scheme->Name.empty())
        scheme->Name = "ShiinaRio";
    scheme->LargeAddressAware = pe.LargeAddressAware;

    // 1. Version & EntryNameSize
    int version = iniVersion;
    if (version == 0)
    {
        // Fallback: scan .rdata/.data for "[Rio Shiina vX.XX]" or "v2.XX"
        static const char kV2[] = "v2.";
        size_t pos = 0;
        while ((pos = FindBytes(pe.Image, kV2, 3, pos)) != SIZE_MAX)
        {
            if (pos + 5 <= pe.Image.size() && pe.Image[pos + 3] >= '0' && pe.Image[pos + 3] <= '9'
                && pe.Image[pos + 4] >= '0' && pe.Image[pos + 4] <= '9')
            {
                version = 2000 + (pe.Image[pos + 3] - '0') * 100 + (pe.Image[pos + 4] - '0') * 10;
                break;
            }
            pos += 3;
        }
    }
    if (version == 0)
        version = 2480;
    scheme->Version = version;
    scheme->EntryNameSize = (version <= 2380) ? 16 : 32;

    // 2. CryptKey: replace "Yoshikun" at +11 with "20011002"
    Bytes cryptKey(pe.Image.begin() + ptrdiff_t(ckPos), pe.Image.begin() + ptrdiff_t(ckPos + 64));
    std::memcpy(cryptKey.data() + 11, "20011002", 8);
    scheme->CryptKey = std::move(cryptKey);

    // 3. ShiinaImage (JPEG or PNG after ckPos)
    static const uint8_t kJpegSig[4] = {0xFF, 0xD8, 0xFF, 0xE0};
    static const uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    size_t jpgPos = FindBytes(pe.Image, kJpegSig, sizeof(kJpegSig), ckPos + 64);
    size_t pngPos = FindBytes(pe.Image, kPngSig, sizeof(kPngSig), ckPos + 64);
    size_t shiinaPos = SIZE_MAX;
    bool shiinaIsJpg = false;
    if (jpgPos != SIZE_MAX && (pngPos == SIZE_MAX || jpgPos < pngPos))
    {
        shiinaPos = jpgPos;
        shiinaIsJpg = true;
    }
    else if (pngPos != SIZE_MAX)
    {
        shiinaPos = pngPos;
    }
    if (shiinaPos == SIZE_MAX)
        return nullptr;

    // Region PNG immediately follows the ShiinaImage buffer
    size_t regPos = FindBytes(pe.Image, kPngSig, sizeof(kPngSig), shiinaPos + 16);
    size_t regEnd = (regPos != SIZE_MAX) ? FindPngEnd(pe.Image, regPos) : SIZE_MAX;

    // Determine exact ShiinaImage length from .text reference
    size_t shiinaLen = 0;
    uint8_t vaBytes[4];
    uint32_t shiinaVa = pe.ImageBase + static_cast<uint32_t>(shiinaPos);
    vaBytes[0] = uint8_t(shiinaVa);
    vaBytes[1] = uint8_t(shiinaVa >> 8);
    vaBytes[2] = uint8_t(shiinaVa >> 16);
    vaBytes[3] = uint8_t(shiinaVa >> 24);
    size_t textLimit = std::min<size_t>(pe.Image.size(), 0x100000);
    size_t r0 = FindBytes(pe.Image, vaBytes, 4, 0, textLimit);
    if (r0 != SIZE_MAX && r0 >= 64)
    {
        // Method A (v2.49 / v2.50): CALL rel32 -> mov eax, imm32; and eax, 0FFFFh; ret
        for (size_t i = r0 - 1; i + 5 >= r0 - 60 && i >= 16; --i)
        {
            if (pe.Image[i] == 0xE8)
            {
                int32_t rel = static_cast<int32_t>(LittleEndian::ToUInt32(pe.Image.data() + i + 1));
                int64_t target = int64_t(i + 5) + rel;
                if (target > 0 && size_t(target + 11) <= pe.Image.size())
                {
                    const uint8_t* fn = pe.Image.data() + target;
                    if (fn[0] == 0xB8 && fn[5] == 0x25 && fn[6] == 0xFF && fn[7] == 0xFF && fn[8] == 0x00 && fn[9] == 0x00 && fn[10] == 0xC3)
                    {
                        shiinaLen = LittleEndian::ToUInt32(fn + 1) & 0xFFFFu;
                        break;
                    }
                }
            }
        }
        // Method B (v2.37 - v2.48): DC 0D <va> (fmul qword [va]), value = -length / 4294967296.0
        if (shiinaLen == 0)
        {
            for (size_t i = r0 - 6; i >= r0 - 48; --i)
            {
                if (pe.Image[i] == 0xDC && pe.Image[i + 1] == 0x0D)
                {
                    uint32_t dblVa = LittleEndian::ToUInt32(pe.Image.data() + i + 2);
                    if (dblVa >= pe.ImageBase && size_t(dblVa - pe.ImageBase + 8) <= pe.Image.size())
                    {
                        double val = 0.0;
                        std::memcpy(&val, pe.Image.data() + (dblVa - pe.ImageBase), 8);
                        double computed = -val * 4294967296.0;
                        if (computed >= 64.0 && computed <= 65536.0)
                        {
                            shiinaLen = static_cast<size_t>(std::llround(computed));
                            break;
                        }
                    }
                }
            }
        }
    }
    if (shiinaLen == 0)
    {
        if (shiinaIsJpg)
        {
            static const uint8_t kEoi[2] = {0xFF, 0xD9};
            size_t eoi = FindBytes(pe.Image, kEoi, 2, shiinaPos + 2);
            if (eoi != SIZE_MAX)
                shiinaLen = eoi + 2 - shiinaPos;
        }
        else
        {
            size_t pend = FindPngEnd(pe.Image, shiinaPos);
            if (pend != SIZE_MAX)
                shiinaLen = pend - shiinaPos;
        }
    }
    if (shiinaLen == 0 || shiinaPos + shiinaLen > pe.Image.size())
        return nullptr;

    auto imgBytes = std::make_shared<Bytes>(pe.Image.begin() + ptrdiff_t(shiinaPos), pe.Image.begin() + ptrdiff_t(shiinaPos + shiinaLen));
    scheme->ShiinaImage = std::make_shared<ImageArray>(imgBytes, imgBytes->size(), Bytes{});

    // 4. Region (48x48 BGRA decoded from PNG) & HelperKey
    //    - v2.36-v2.38: 20-byte HelperKey sits right after CryptKey (+68, before 01 00 00 00 AA 00 00 00)
    //    - v2.39+: 20-byte HelperKey sits 4 bytes after the Region PNG's IEND chunk
    if (regPos != SIZE_MAX && regEnd != SIZE_MAX)
    {
        if (auto bgra = DecodeRegionPngToBgra(pe.Image.data() + regPos, regEnd - regPos))
            scheme->Region = std::move(*bgra);

        size_t hkPos = SIZE_MAX;
        if (version > 2350 && version <= 2380 && ckPos + 88 <= pe.Image.size()
            && LittleEndian::ToUInt32(pe.Image.data() + ckPos + 68) != 1u)
        {
            hkPos = ckPos + 68;
        }
        else if (version > 2350 && regEnd + 24 <= pe.Image.size())
        {
            hkPos = regEnd + 4;
        }
        if (hkPos != SIZE_MAX)
        {
            std::vector<uint32_t> hk(5);
            for (size_t i = 0; i < 5; ++i)
                hk[i] = LittleEndian::ToUInt32(pe.Image.data() + hkPos + i * 4);
            scheme->HelperKey = std::move(hk);
        }
    }

    // 5. DecodeBin (shared template for this engine generation)
    scheme->DecodeBin = SharedDecodeBinForVersion(version);

    // 6. Embedded YPK1 ExtraCrypt plugin (right after "cdaudio\0" following CryptKey)
    static const uint8_t kYpk1[4] = {'Y', 'P', 'K', 0x01};
    size_t ypkPos = FindBytes(pe.Image, kYpk1, 4, ckPos + 64, std::min(pe.Image.size(), ckPos + 256));
    if (ypkPos != SIZE_MAX && ypkPos >= 24 && ypkPos + 12 <= pe.Image.size())
    {
        uint32_t initFlags = LittleEndian::ToUInt32(pe.Image.data() + ypkPos - 24);
        uint32_t unpackedSize = LittleEndian::ToUInt32(pe.Image.data() + ypkPos + 4);
        uint32_t seed = LittleEndian::ToUInt32(pe.Image.data() + ypkPos - 12);
        uint32_t extraField = LittleEndian::ToUInt32(pe.Image.data() + ypkPos - 8);
        uint32_t packedSize = LittleEndian::ToUInt32(pe.Image.data() + ypkPos - 4);
        if ((initFlags & 1u) != 0 && unpackedSize > 0 && unpackedSize <= 256u * 1024u)
        {
            size_t avail = pe.Image.size() - (ypkPos + 8);
            size_t srcLen = (packedSize > 8 && size_t(packedSize - 8) <= avail) ? size_t(packedSize - 8) : std::min<size_t>(avail, 65536);
            Bytes pluginCode(unpackedSize);
            mz_ulong dstLen = static_cast<mz_ulong>(pluginCode.size());
            if (mz_uncompress(pluginCode.data(), &dstLen, pe.Image.data() + ypkPos + 8, static_cast<mz_ulong>(srcLen)) == MZ_OK)
            {
                pluginCode.resize(dstLen);
                try
                {
                    scheme->ExtraCrypt = std::make_shared<X86ExtraCrypt>(std::move(pluginCode), initFlags, seed, extraField, packedSize);
                }
                catch (...)
                {
                    // Leave ExtraCrypt null if plugin init fails; ValidateScheme will verify.
                }
            }
        }
    }

    return scheme;
}

std::shared_ptr<EncryptionScheme> PeSchemeRecovery::FromFolder(const std::string& folder)
{
    if (!Files::IsDirectory(folder))
        return nullptr;

    int iniVersion = ParseIniVersion(folder);
    std::vector<std::string> exes;
    for (const std::string& name : Files::FileNames(folder))
        if (Text::EqualsIgnoreCase(Files::Extension(name), ".exe"))
            exes.push_back(name);
    std::stable_sort(exes.begin(), exes.end(), [](const std::string& a, const std::string& b) {
        return Text::LessIgnoreCase(a, b);
    });

    for (const std::string& name : exes)
    {
        std::string full = Files::Combine(folder, name);
        auto base = FromExecutable(full, iniVersion);
        if (!base)
            continue;

        // Try recovered scheme as-is first.
        if (ValidateScheme(folder, base))
            return base;

        // Try without HelperKey (e.g. v2.36/v2.37 builds that do not apply HelperKey).
        if (base->HelperKey)
        {
            auto noHk = std::make_shared<EncryptionScheme>(*base);
            noHk->HelperKey = std::nullopt;
            if (ValidateScheme(folder, noHk))
                return noHk;
        }

        // Try alternate EntryNameSize (16 vs 32) with and without HelperKey.
        for (int altNameSize : {16, 32})
        {
            if (altNameSize == base->EntryNameSize)
                continue;
            auto alt = std::make_shared<EncryptionScheme>(*base);
            alt->EntryNameSize = altNameSize;
            if (ValidateScheme(folder, alt))
                return alt;
            if (alt->HelperKey)
            {
                alt->HelperKey = std::nullopt;
                if (ValidateScheme(folder, alt))
                    return alt;
            }
        }
    }
    return nullptr;
}

} // namespace openshiina::archives
