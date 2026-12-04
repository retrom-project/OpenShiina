// 32-bit x86 interpreter for embedded SCN native routines (op_0276) and PE ExtraCrypt plugins.
// Mirrors C# Scripting/X86Cpu.cs and X86Cpu.Sse.cs without external decoder dependencies:
// covers integer, string, flags, CPUID, MMX, and SSE/SSE2 instructions on a flat 32-bit address space.
#pragma once

#include <cstdint>

namespace openshiina::scripting {

class X86Cpu;

class IX86Memory
{
public:
    virtual ~IX86Memory() = default;
    virtual uint8_t Read8(uint32_t addr) = 0;
    virtual uint16_t Read16(uint32_t addr) = 0;
    virtual uint32_t Read32(uint32_t addr) = 0;
    virtual void Write8(uint32_t addr, uint8_t val) = 0;
    virtual void Write16(uint32_t addr, uint16_t val) = 0;
    virtual void Write32(uint32_t addr, uint32_t val) = 0;

    /// Optional hook for indirect/direct CALL to synthetic external API stubs (e.g. Win32 heap APIs
    /// invoked by PE ExtraCrypt plugins). Return true if handled (the hook pops args if stdcall and
    /// sets EAX/ESP; X86Cpu returns to caller automatically).
    virtual bool CallExternal(uint32_t /*target*/, X86Cpu& /*cpu*/) { return false; }
};

class X86Cpu
{
public:
    explicit X86Cpu(IX86Memory& mem) : m_mem(mem) {}

    // eax ecx edx ebx esp ebp esi edi
    uint32_t R[8] = {};
    uint64_t MM[8] = {};
    // xmm0..xmm7: low 64 bits at 2*n, high 64 bits at 2*n + 1
    uint64_t Xmm[16] = {};
    uint32_t Eip = 0;
    uint64_t Executed = 0;

    /// Stdcall/cdecl 1-argument call (SCN embedded routines): pushes argument + sentinel, runs until sentinel.
    void Call(uint32_t entry, uint32_t argument, uint32_t stackTop, uint64_t limit = 2000000000ull);

    /// Generic multi-argument call: pushes args[count-1]..args[0] right-to-left (cdecl/stdcall), then sentinel.
    uint32_t CallArgs(uint32_t entry, const uint32_t* args, int count, uint32_t stackTop, uint64_t limit = 200000000ull);

    void Step();

    uint32_t Pop();
    void Push(uint32_t v);

private:
    struct ModRm
    {
        uint8_t Mod = 0;
        uint8_t Reg = 0;
        uint8_t Rm = 0;
        bool IsMem = false;
        uint32_t Addr = 0;
    };

    uint8_t Fetch8();
    uint16_t Fetch16();
    uint32_t Fetch32();
    ModRm DecodeModRm();

    uint32_t GetReg(int reg, int size) const;
    void SetReg(int reg, int size, uint32_t v);
    uint32_t GetRm(const ModRm& m, int size);
    void SetRm(const ModRm& m, int size, uint32_t v);

    uint64_t Load64(uint32_t addr);
    void Store64(uint32_t addr, uint64_t v);
    uint64_t GetMmRm(const ModRm& m, bool is32 = false);
    void SetMmRm(const ModRm& m, uint64_t v);
    void GetXmmRm(const ModRm& m, int memBytes, uint64_t& lo, uint64_t& hi);
    void SetXmmRm(const ModRm& m, int memBytes, uint64_t lo, uint64_t hi);

    static uint32_t Mask(int size);
    static uint32_t Sign(int size);
    void SetResultFlags(uint32_t r, int size);
    uint32_t Add(uint32_t a, uint32_t b, uint32_t carry, int size);
    uint32_t Sub(uint32_t a, uint32_t b, uint32_t borrow, int size);
    uint32_t Logic(uint32_t r, int size);
    uint32_t ShiftOp(int kind, uint32_t a, int count, int size);
    bool Cond(int cc) const;
    uint32_t Flags() const;
    void SetFlags(uint32_t f);
    void Cpuid();

    void Exec0F(bool p66, bool pF2, bool pF3);
    void ExecMmxOrSse(uint8_t op2, bool p66, bool pF2, bool pF3);

    IX86Memory& m_mem;
    bool m_cf = false;
    bool m_pf = false;
    bool m_af = false;
    bool m_zf = false;
    bool m_sf = false;
    bool m_df = false;
    bool m_of = false;
};

} // namespace openshiina::scripting
