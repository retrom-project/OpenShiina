#include "scripting/X86Cpu.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <stdexcept>

namespace openshiina::scripting {

namespace {

constexpr uint32_t kSentinel = 0xFFFFFFF0u;

int64_t SignExt(uint64_t v, int bits)
{
    if (bits >= 64)
        return static_cast<int64_t>(v);
    int shift = 64 - bits;
    return static_cast<int64_t>(v << shift) >> shift;
}

int64_t Clamp64(int64_t v, int64_t lo, int64_t hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

template <typename Fn>
uint64_t Lanes(uint64_t a, uint64_t b, int bits, bool isSigned, Fn fn)
{
    uint64_t r = 0;
    uint64_t mask = bits == 64 ? ~0ull : ((1ull << bits) - 1ull);
    for (int s = 0; s < 64; s += bits)
    {
        uint64_t x = (a >> s) & mask;
        uint64_t y = (b >> s) & mask;
        int64_t lx = isSigned ? SignExt(x, bits) : static_cast<int64_t>(x);
        int64_t ly = isSigned ? SignExt(y, bits) : static_cast<int64_t>(y);
        r |= (static_cast<uint64_t>(fn(lx, ly)) & mask) << s;
    }
    return r;
}

uint64_t ShiftLanes(uint64_t a, uint64_t count, int bits, bool left, bool arithmetic)
{
    if (count >= static_cast<uint64_t>(bits))
    {
        if (!arithmetic)
            return 0;
        count = static_cast<uint64_t>(bits - 1);
    }
    int c = static_cast<int>(count);
    return Lanes(a, 0, bits, arithmetic, [=](int64_t x, int64_t) -> int64_t {
        if (left)
            return static_cast<int64_t>(static_cast<uint64_t>(x) << c);
        if (arithmetic)
            return x >> c;
        return static_cast<int64_t>(static_cast<uint64_t>(x) >> c);
    });
}

uint64_t Interleave(uint64_t a, uint64_t b, int bits, bool high)
{
    uint64_t mask = (1ull << bits) - 1ull;
    uint64_t r = 0;
    int from = high ? 32 : 0;
    for (int k = 0, s = 0; s < 32; ++k, s += bits)
    {
        r |= ((a >> (from + s)) & mask) << (2 * k * bits);
        r |= ((b >> (from + s)) & mask) << ((2 * k + 1) * bits);
    }
    return r;
}

uint64_t PackLanes(uint64_t a, uint64_t b, int bits, int64_t lo, int64_t hi)
{
    int outBits = bits / 2;
    uint64_t outMask = (1ull << outBits) - 1ull;
    uint64_t inMask = (1ull << bits) - 1ull;
    int lanes = 64 / bits;
    uint64_t r = 0;
    for (int k = 0; k < lanes; ++k)
    {
        int64_t x = SignExt((a >> (k * bits)) & inMask, bits);
        int64_t y = SignExt((b >> (k * bits)) & inMask, bits);
        r |= (static_cast<uint64_t>(Clamp64(x, lo, hi)) & outMask) << (k * outBits);
        r |= (static_cast<uint64_t>(Clamp64(y, lo, hi)) & outMask) << ((k + lanes) * outBits);
    }
    return r;
}

uint64_t Pmaddwd64(uint64_t a, uint64_t b)
{
    auto w = [](uint64_t v, int k) -> int32_t { return static_cast<int16_t>(v >> (16 * k)); };
    int32_t lo = w(a, 0) * w(b, 0) + w(a, 1) * w(b, 1);
    int32_t hi = w(a, 2) * w(b, 2) + w(a, 3) * w(b, 3);
    return static_cast<uint32_t>(lo) | (static_cast<uint64_t>(static_cast<uint32_t>(hi)) << 32);
}

uint32_t Lane32(uint64_t lo, uint64_t hi, int k)
{
    return static_cast<uint32_t>(((k < 2) ? lo : hi) >> (32 * (k & 1)));
}

float FloatAt(uint64_t lo, uint64_t hi, int k)
{
    uint32_t bits = Lane32(lo, hi, k);
    float f = 0.0f;
    std::memcpy(&f, &bits, 4);
    return f;
}

uint32_t FloatBits(float f)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    return bits;
}

double DoubleFrom(uint64_t v)
{
    double d = 0.0;
    std::memcpy(&d, &v, 8);
    return d;
}

uint64_t DoubleBits(double d)
{
    uint64_t bits = 0;
    std::memcpy(&bits, &d, 8);
    return bits;
}

uint32_t FloatToIntIndef(float f)
{
    return (f >= -2147483648.0f && f < 2147483648.0f) ? static_cast<uint32_t>(static_cast<int32_t>(f)) : 0x80000000u;
}

float RoundToEven(float f)
{
    if (!std::isfinite(f))
        return f;
    float r = std::nearbyint(f);
    // std::nearbyint follows FE_TONEAREST (round-to-nearest-even) by default in C++ / IEEE 754.
    return r;
}

template <typename Fn>
void Dwords128(uint64_t& lo, uint64_t& hi, Fn fn)
{
    uint32_t d0 = fn(0), d1 = fn(1), d2 = fn(2), d3 = fn(3);
    lo = static_cast<uint64_t>(d0) | (static_cast<uint64_t>(d1) << 32);
    hi = static_cast<uint64_t>(d2) | (static_cast<uint64_t>(d3) << 32);
}

void ShiftBytes128(uint64_t aLo, uint64_t aHi, uint32_t bytes, bool left, uint64_t& rLo, uint64_t& rHi)
{
    if (bytes >= 16)
    {
        rLo = rHi = 0;
        return;
    }
    if (bytes == 0)
    {
        rLo = aLo;
        rHi = aHi;
        return;
    }
    unsigned bits = bytes * 8;
    if (left)
    {
        if (bits >= 64)
        {
            rLo = 0;
            rHi = aLo << (bits - 64);
        }
        else
        {
            rLo = aLo << bits;
            rHi = (aHi << bits) | (aLo >> (64 - bits));
        }
    }
    else
    {
        if (bits >= 64)
        {
            rHi = 0;
            rLo = aHi >> (bits - 64);
        }
        else
        {
            rHi = aHi >> bits;
            rLo = (aLo >> bits) | (aHi << (64 - bits));
        }
    }
}

} // namespace

void X86Cpu::Call(uint32_t entry, uint32_t argument, uint32_t stackTop, uint64_t limit)
{
    CallArgs(entry, &argument, 1, stackTop, limit);
}

uint32_t X86Cpu::CallArgs(uint32_t entry, const uint32_t* args, int count, uint32_t stackTop, uint64_t limit)
{
    R[4] = stackTop;
    for (int i = count - 1; i >= 0; --i)
        Push(args[i]);
    Push(kSentinel);
    Eip = entry;
    m_df = false;
    for (uint64_t n = 0; Eip != kSentinel; ++n)
    {
        if (n >= limit)
            throw std::runtime_error(std::format("x86 routine at {:08X} did not return", entry));
        Step();
    }
    return R[0];
}

uint8_t X86Cpu::Fetch8() { return m_mem.Read8(Eip++); }

uint16_t X86Cpu::Fetch16()
{
    uint16_t v = m_mem.Read16(Eip);
    Eip += 2;
    return v;
}

uint32_t X86Cpu::Fetch32()
{
    uint32_t v = m_mem.Read32(Eip);
    Eip += 4;
    return v;
}

X86Cpu::ModRm X86Cpu::DecodeModRm()
{
    uint8_t b = Fetch8();
    ModRm m;
    m.Mod = (b >> 6) & 3;
    m.Reg = (b >> 3) & 7;
    m.Rm = b & 7;
    if (m.Mod == 3)
    {
        m.IsMem = false;
        return m;
    }
    m.IsMem = true;
    uint32_t addr = 0;
    if (m.Rm == 4)
    {
        uint8_t sib = Fetch8();
        int scale = (sib >> 6) & 3;
        int index = (sib >> 3) & 7;
        int base = sib & 7;
        if (base == 5 && m.Mod == 0)
            addr = Fetch32();
        else
            addr = R[base];
        if (index != 4)
            addr += R[index] << scale;
    }
    else if (m.Rm == 5 && m.Mod == 0)
    {
        addr = Fetch32();
    }
    else
    {
        addr = R[m.Rm];
    }
    if (m.Mod == 1)
        addr += static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(Fetch8())));
    else if (m.Mod == 2)
        addr += Fetch32();
    m.Addr = addr;
    return m;
}

uint32_t X86Cpu::GetReg(int reg, int size) const
{
    if (size == 1)
    {
        if (reg < 4)
            return R[reg] & 0xFFu;
        return (R[reg - 4] >> 8) & 0xFFu;
    }
    if (size == 2)
        return R[reg] & 0xFFFFu;
    return R[reg];
}

void X86Cpu::SetReg(int reg, int size, uint32_t v)
{
    if (size == 1)
    {
        if (reg < 4)
            R[reg] = (R[reg] & 0xFFFFFF00u) | (v & 0xFFu);
        else
            R[reg - 4] = (R[reg - 4] & 0xFFFF00FFu) | ((v & 0xFFu) << 8);
    }
    else if (size == 2)
        R[reg] = (R[reg] & 0xFFFF0000u) | (v & 0xFFFFu);
    else
        R[reg] = v;
}

uint32_t X86Cpu::GetRm(const ModRm& m, int size)
{
    if (!m.IsMem)
        return GetReg(m.Rm, size);
    if (size == 1)
        return m_mem.Read8(m.Addr);
    if (size == 2)
        return m_mem.Read16(m.Addr);
    return m_mem.Read32(m.Addr);
}

void X86Cpu::SetRm(const ModRm& m, int size, uint32_t v)
{
    if (!m.IsMem)
    {
        SetReg(m.Rm, size, v);
        return;
    }
    if (size == 1)
        m_mem.Write8(m.Addr, static_cast<uint8_t>(v));
    else if (size == 2)
        m_mem.Write16(m.Addr, static_cast<uint16_t>(v));
    else
        m_mem.Write32(m.Addr, v);
}

uint64_t X86Cpu::Load64(uint32_t addr)
{
    return static_cast<uint64_t>(m_mem.Read32(addr)) | (static_cast<uint64_t>(m_mem.Read32(addr + 4)) << 32);
}

void X86Cpu::Store64(uint32_t addr, uint64_t v)
{
    m_mem.Write32(addr, static_cast<uint32_t>(v));
    m_mem.Write32(addr + 4, static_cast<uint32_t>(v >> 32));
}

uint64_t X86Cpu::GetMmRm(const ModRm& m, bool is32)
{
    if (!m.IsMem)
        return MM[m.Rm];
    return is32 ? static_cast<uint64_t>(m_mem.Read32(m.Addr)) : Load64(m.Addr);
}

void X86Cpu::SetMmRm(const ModRm& m, uint64_t v)
{
    if (!m.IsMem)
        MM[m.Rm] = v;
    else
        Store64(m.Addr, v);
}

void X86Cpu::GetXmmRm(const ModRm& m, int memBytes, uint64_t& lo, uint64_t& hi)
{
    if (!m.IsMem)
    {
        lo = Xmm[2 * m.Rm];
        hi = Xmm[2 * m.Rm + 1];
        return;
    }
    if (memBytes == 4)
    {
        lo = m_mem.Read32(m.Addr);
        hi = 0;
    }
    else if (memBytes == 8)
    {
        lo = Load64(m.Addr);
        hi = 0;
    }
    else
    {
        lo = Load64(m.Addr);
        hi = Load64(m.Addr + 8);
    }
}

void X86Cpu::SetXmmRm(const ModRm& m, int memBytes, uint64_t lo, uint64_t hi)
{
    if (!m.IsMem)
    {
        Xmm[2 * m.Rm] = lo;
        Xmm[2 * m.Rm + 1] = hi;
        return;
    }
    if (memBytes == 4)
        m_mem.Write32(m.Addr, static_cast<uint32_t>(lo));
    else if (memBytes == 8)
        Store64(m.Addr, lo);
    else
    {
        Store64(m.Addr, lo);
        Store64(m.Addr + 8, hi);
    }
}

void X86Cpu::Push(uint32_t v)
{
    R[4] -= 4;
    m_mem.Write32(R[4], v);
}

uint32_t X86Cpu::Pop()
{
    uint32_t v = m_mem.Read32(R[4]);
    R[4] += 4;
    return v;
}

uint32_t X86Cpu::Mask(int size) { return size == 4 ? 0xFFFFFFFFu : ((1u << (8 * size)) - 1u); }
uint32_t X86Cpu::Sign(int size) { return 1u << (8 * size - 1); }

void X86Cpu::SetResultFlags(uint32_t r, int size)
{
    r &= Mask(size);
    m_zf = r == 0;
    m_sf = (r & Sign(size)) != 0;
    m_pf = (std::popcount(r & 0xFFu) & 1) == 0;
}

uint32_t X86Cpu::Add(uint32_t a, uint32_t b, uint32_t carry, int size)
{
    uint32_t m = Mask(size);
    uint64_t wide = static_cast<uint64_t>(a & m) + static_cast<uint64_t>(b & m) + carry;
    uint32_t r = static_cast<uint32_t>(wide) & m;
    m_cf = wide > m;
    m_of = ((a ^ r) & (b ^ r) & Sign(size)) != 0;
    m_af = ((a ^ b ^ r) & 0x10u) != 0;
    SetResultFlags(r, size);
    return r;
}

uint32_t X86Cpu::Sub(uint32_t a, uint32_t b, uint32_t borrow, int size)
{
    uint32_t m = Mask(size);
    a &= m;
    b &= m;
    uint32_t r = (a - b - borrow) & m;
    m_cf = static_cast<uint64_t>(a) < static_cast<uint64_t>(b) + borrow;
    m_of = ((a ^ b) & (a ^ r) & Sign(size)) != 0;
    m_af = ((a ^ b ^ r) & 0x10u) != 0;
    SetResultFlags(r, size);
    return r;
}

uint32_t X86Cpu::Logic(uint32_t r, int size)
{
    m_cf = m_of = m_af = false;
    SetResultFlags(r, size);
    return r & Mask(size);
}

uint32_t X86Cpu::ShiftOp(int kind, uint32_t a, int count, int size)
{
    count &= 31;
    if (count == 0)
        return a;
    int bits = 8 * size;
    uint32_t m = Mask(size);
    a &= m;
    uint32_t r = a;
    switch (kind)
    {
    case 0: // ROL
    {
        int c = count % bits;
        r = c == 0 ? a : (((a << c) | (a >> (bits - c))) & m);
        m_cf = (r & 1u) != 0;
        m_of = ((r & Sign(size)) != 0) != m_cf;
        return r;
    }
    case 1: // ROR
    {
        int c = count % bits;
        r = c == 0 ? a : (((a >> c) | (a << (bits - c))) & m);
        m_cf = (r & Sign(size)) != 0;
        m_of = m_cf != ((r & (Sign(size) >> 1)) != 0);
        return r;
    }
    case 2: // RCL
    {
        int c = count % (bits + 1);
        for (int i = 0; i < c; ++i)
        {
            bool msb = (r & Sign(size)) != 0;
            r = ((r << 1) | (m_cf ? 1u : 0u)) & m;
            m_cf = msb;
        }
        m_of = ((r & Sign(size)) != 0) != m_cf;
        return r;
    }
    case 3: // RCR
    {
        int c = count % (bits + 1);
        for (int i = 0; i < c; ++i)
        {
            bool lsb = (r & 1u) != 0;
            r = (r >> 1) | (m_cf ? Sign(size) : 0u);
            m_cf = lsb;
        }
        m_of = ((r & Sign(size)) != 0) != ((r & (Sign(size) >> 1)) != 0);
        return r;
    }
    case 4: // SHL / SAL
    case 6:
        r = count >= 32 ? 0u : ((a << count) & m);
        m_cf = count <= bits && ((a >> (bits - count)) & 1u) != 0;
        m_of = ((r & Sign(size)) != 0) != m_cf;
        SetResultFlags(r, size);
        return r;
    case 5: // SHR
        r = count >= 32 ? 0u : (a >> count);
        m_cf = count <= bits && ((a >> (count - 1)) & 1u) != 0;
        m_of = (a & Sign(size)) != 0;
        SetResultFlags(r, size);
        return r;
    default: // 7: SAR
    {
        int32_t s = size == 4 ? static_cast<int32_t>(a) : (size == 2 ? static_cast<int16_t>(a) : static_cast<int8_t>(a));
        r = static_cast<uint32_t>(s >> std::min(count, bits - 1)) & m;
        m_cf = ((s >> std::min(count - 1, bits - 1)) & 1) != 0;
        m_of = false;
        SetResultFlags(r, size);
        return r;
    }
    }
}

bool X86Cpu::Cond(int cc) const
{
    switch (cc & 15)
    {
    case 0: return m_of;
    case 1: return !m_of;
    case 2: return m_cf;
    case 3: return !m_cf;
    case 4: return m_zf;
    case 5: return !m_zf;
    case 6: return m_cf || m_zf;
    case 7: return !m_cf && !m_zf;
    case 8: return m_sf;
    case 9: return !m_sf;
    case 10: return m_pf;
    case 11: return !m_pf;
    case 12: return m_sf != m_of;
    case 13: return m_sf == m_of;
    case 14: return m_zf || (m_sf != m_of);
    default: return !m_zf && (m_sf == m_of);
    }
}

uint32_t X86Cpu::Flags() const
{
    return (m_cf ? 1u : 0u) | 2u | (m_pf ? 4u : 0u) | (m_af ? 0x10u : 0u) | (m_zf ? 0x40u : 0u)
           | (m_sf ? 0x80u : 0u) | 0x200u | (m_df ? 0x400u : 0u) | (m_of ? 0x800u : 0u);
}

void X86Cpu::SetFlags(uint32_t f)
{
    m_cf = (f & 1u) != 0;
    m_pf = (f & 4u) != 0;
    m_af = (f & 0x10u) != 0;
    m_zf = (f & 0x40u) != 0;
    m_sf = (f & 0x80u) != 0;
    m_df = (f & 0x400u) != 0;
    m_of = (f & 0x800u) != 0;
}

void X86Cpu::Cpuid()
{
    switch (R[0])
    {
    case 0:
        R[0] = 1;
        R[3] = 0x756E6547u; // "Genu"
        R[2] = 0x49656E69u; // "ineI"
        R[1] = 0x6C65746Eu; // "ntel"
        break;
    case 1:
        R[0] = 0x00000673u;
        R[3] = 0;
        R[1] = 0;
        R[2] = 0x00808001u; // FPU | CMOV | MMX (no SSE/SSE2)
        break;
    default:
        R[0] = R[1] = R[2] = R[3] = 0;
        break;
    }
}

void X86Cpu::Step()
{
    uint32_t startIp = Eip;
    ++Executed;

    bool p66 = false, pF2 = false, pF3 = false;
    uint8_t op = 0;
    for (;;)
    {
        op = Fetch8();
        if (op == 0x66) { p66 = true; continue; }
        if (op == 0xF2) { pF2 = true; continue; }
        if (op == 0xF3) { pF3 = true; continue; }
        if (op == 0x26 || op == 0x2E || op == 0x36 || op == 0x3E || op == 0x64 || op == 0x65 || op == 0xF0)
            continue;
        break;
    }

    int sz = p66 ? 2 : 4;
    auto doAlu = [&](int aluOp, uint32_t dst, uint32_t src, int size, bool& writeBack) -> uint32_t {
        writeBack = true;
        switch (aluOp)
        {
        case 0: return Add(dst, src, 0, size);
        case 1: return Logic(dst | src, size);
        case 2: return Add(dst, src, m_cf ? 1u : 0u, size);
        case 3: return Sub(dst, src, m_cf ? 1u : 0u, size);
        case 4: return Logic(dst & src, size);
        case 5: return Sub(dst, src, 0, size);
        case 6: return Logic(dst ^ src, size);
        default:
            writeBack = false;
            Sub(dst, src, 0, size);
            return dst;
        }
    };

    // Standard ALU r/m, r / r, r/m / al/eax, imm (0x00..0x3F, excluding 0x06/07/0E/0F/16/17/1E/1F/26/27/2E/2F/36/37/3E/3F)
    if (op < 0x40 && (op & 7) < 6)
    {
        int alu = (op >> 3) & 7;
        int sub = op & 7;
        bool wb = true;
        if (sub == 0 || sub == 1)
        {
            int s = (sub == 0) ? 1 : sz;
            ModRm m = DecodeModRm();
            uint32_t res = doAlu(alu, GetRm(m, s), GetReg(m.Reg, s), s, wb);
            if (wb) SetRm(m, s, res);
        }
        else if (sub == 2 || sub == 3)
        {
            int s = (sub == 2) ? 1 : sz;
            ModRm m = DecodeModRm();
            uint32_t res = doAlu(alu, GetReg(m.Reg, s), GetRm(m, s), s, wb);
            if (wb) SetReg(m.Reg, s, res);
        }
        else if (sub == 4)
        {
            uint32_t imm = Fetch8();
            uint32_t res = doAlu(alu, GetReg(0, 1), imm, 1, wb);
            if (wb) SetReg(0, 1, res);
        }
        else
        {
            uint32_t imm = (sz == 2) ? Fetch16() : Fetch32();
            uint32_t res = doAlu(alu, GetReg(0, sz), imm, sz, wb);
            if (wb) SetReg(0, sz, res);
        }
        return;
    }

    if (op == 0x0F)
    {
        Exec0F(p66, pF2, pF3);
        return;
    }

    // INC / DEC / PUSH / POP register (0x40..0x5F)
    if (op >= 0x40 && op <= 0x47)
    {
        bool cf = m_cf;
        SetReg(op - 0x40, sz, Add(GetReg(op - 0x40, sz), 1, 0, sz));
        m_cf = cf;
        return;
    }
    if (op >= 0x48 && op <= 0x4F)
    {
        bool cf = m_cf;
        SetReg(op - 0x48, sz, Sub(GetReg(op - 0x48, sz), 1, 0, sz));
        m_cf = cf;
        return;
    }
    if (op >= 0x50 && op <= 0x57) { Push(R[op - 0x50]); return; }
    if (op >= 0x58 && op <= 0x5F) { R[op - 0x58] = Pop(); return; }

    // Jcc short (0x70..0x7F)
    if (op >= 0x70 && op <= 0x7F)
    {
        int8_t rel = static_cast<int8_t>(Fetch8());
        if (Cond(op - 0x70))
            Eip = static_cast<uint32_t>(static_cast<int32_t>(Eip) + rel);
        return;
    }

    // MOV r8, imm8 (0xB0..0xB7) / MOV r32/16, imm (0xB8..0xBF)
    if (op >= 0xB0 && op <= 0xB7) { SetReg(op - 0xB0, 1, Fetch8()); return; }
    if (op >= 0xB8 && op <= 0xBF) { SetReg(op - 0xB8, sz, sz == 2 ? Fetch16() : Fetch32()); return; }

    // XCHG eax, reg (0x90..0x97)
    if (op >= 0x90 && op <= 0x97)
    {
        if (op != 0x90)
        {
            uint32_t a = GetReg(0, sz), b = GetReg(op - 0x90, sz);
            SetReg(0, sz, b);
            SetReg(op - 0x90, sz, a);
        }
        return;
    }

    switch (op)
    {
    case 0x60: // PUSHAD
    {
        uint32_t esp = R[4];
        for (int k = 0; k < 8; ++k)
            Push(k == 4 ? esp : R[k]);
        return;
    }
    case 0x61: // POPAD
        for (int k = 7; k >= 0; --k)
        {
            uint32_t v = Pop();
            if (k != 4)
                R[k] = v;
        }
        return;
    case 0x68: Push(sz == 2 ? Fetch16() : Fetch32()); return;
    case 0x6A: Push(static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(Fetch8())))); return;
    case 0x69: // IMUL r, r/m, imm
    case 0x6B: // IMUL r, r/m, imm8
    {
        ModRm m = DecodeModRm();
        int64_t a = sz == 2 ? static_cast<int16_t>(GetRm(m, 2)) : static_cast<int32_t>(GetRm(m, 4));
        int64_t b = (op == 0x6B) ? static_cast<int8_t>(Fetch8())
                                 : (sz == 2 ? static_cast<int16_t>(Fetch16()) : static_cast<int32_t>(Fetch32()));
        int64_t p = a * b;
        uint32_t r = static_cast<uint32_t>(p) & Mask(sz);
        m_cf = m_of = (sz == 2) ? (p != static_cast<int16_t>(p)) : (p != static_cast<int32_t>(p));
        SetResultFlags(r, sz);
        SetReg(m.Reg, sz, r);
        return;
    }
    case 0x80:
    case 0x82:
    {
        ModRm m = DecodeModRm();
        uint32_t imm = Fetch8();
        bool wb = true;
        uint32_t res = doAlu(m.Reg, GetRm(m, 1), imm, 1, wb);
        if (wb) SetRm(m, 1, res);
        return;
    }
    case 0x81:
    {
        ModRm m = DecodeModRm();
        uint32_t imm = (sz == 2) ? Fetch16() : Fetch32();
        bool wb = true;
        uint32_t res = doAlu(m.Reg, GetRm(m, sz), imm, sz, wb);
        if (wb) SetRm(m, sz, res);
        return;
    }
    case 0x83:
    {
        ModRm m = DecodeModRm();
        uint32_t imm = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(Fetch8())));
        bool wb = true;
        uint32_t res = doAlu(m.Reg, GetRm(m, sz), imm, sz, wb);
        if (wb) SetRm(m, sz, res);
        return;
    }
    case 0x84:
    {
        ModRm m = DecodeModRm();
        Logic(GetRm(m, 1) & GetReg(m.Reg, 1), 1);
        return;
    }
    case 0x85:
    {
        ModRm m = DecodeModRm();
        Logic(GetRm(m, sz) & GetReg(m.Reg, sz), sz);
        return;
    }
    case 0x86:
    {
        ModRm m = DecodeModRm();
        uint32_t a = GetRm(m, 1), b = GetReg(m.Reg, 1);
        SetRm(m, 1, b);
        SetReg(m.Reg, 1, a);
        return;
    }
    case 0x87:
    {
        ModRm m = DecodeModRm();
        uint32_t a = GetRm(m, sz), b = GetReg(m.Reg, sz);
        SetRm(m, sz, b);
        SetReg(m.Reg, sz, a);
        return;
    }
    case 0x88: { ModRm m = DecodeModRm(); SetRm(m, 1, GetReg(m.Reg, 1)); return; }
    case 0x89: { ModRm m = DecodeModRm(); SetRm(m, sz, GetReg(m.Reg, sz)); return; }
    case 0x8A: { ModRm m = DecodeModRm(); SetReg(m.Reg, 1, GetRm(m, 1)); return; }
    case 0x8B: { ModRm m = DecodeModRm(); SetReg(m.Reg, sz, GetRm(m, sz)); return; }
    case 0x8D: { ModRm m = DecodeModRm(); SetReg(m.Reg, sz, m.Addr); return; }
    case 0x8F: { ModRm m = DecodeModRm(); SetRm(m, sz, Pop()); return; }
    case 0x98: // CBW / CWDE
        if (sz == 2)
            SetReg(0, 2, static_cast<uint32_t>(static_cast<int16_t>(static_cast<int8_t>(R[0] & 0xFFu))));
        else
            R[0] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(R[0] & 0xFFFFu)));
        return;
    case 0x99: // CWD / CDQ
        if (sz == 2)
            SetReg(2, 2, (static_cast<int16_t>(R[0] & 0xFFFFu) < 0) ? 0xFFFFu : 0u);
        else
            R[2] = (static_cast<int32_t>(R[0]) < 0) ? 0xFFFFFFFFu : 0u;
        return;
    case 0x9C: Push(Flags()); return;
    case 0x9D: SetFlags(Pop()); return;
    case 0x9E: // SAHF
    {
        uint32_t ah = (R[0] >> 8) & 0xFFu;
        SetFlags((Flags() & 0xFFFFFF00u) | (ah & 0xD5u) | 2u);
        return;
    }
    case 0x9F: // LAHF
        R[0] = (R[0] & 0xFFFF00FFu) | (((Flags() & 0xD5u) | 2u) << 8);
        return;
    case 0xA0: SetReg(0, 1, m_mem.Read8(Fetch32())); return;
    case 0xA1: SetReg(0, sz, sz == 2 ? m_mem.Read16(Fetch32()) : m_mem.Read32(Fetch32())); return;
    case 0xA2: m_mem.Write8(Fetch32(), static_cast<uint8_t>(R[0])); return;
    case 0xA3:
    {
        uint32_t addr = Fetch32();
        if (sz == 2) m_mem.Write16(addr, static_cast<uint16_t>(R[0]));
        else m_mem.Write32(addr, R[0]);
        return;
    }
    case 0xA4: case 0xA5: // MOVS
    case 0xA6: case 0xA7: // CMPS
    case 0xAA: case 0xAB: // STOS
    case 0xAC: case 0xAD: // LODS
    case 0xAE: case 0xAF: // SCAS
    {
        int s = (op & 1) ? sz : 1;
        int32_t step = m_df ? -s : s;
        bool rep = pF3 || pF2;
        bool cmp = (op == 0xA6 || op == 0xA7 || op == 0xAE || op == 0xAF);
        while (!rep || R[1] != 0)
        {
            auto ld = [&](uint32_t a) -> uint32_t {
                return s == 1 ? m_mem.Read8(a) : (s == 2 ? m_mem.Read16(a) : m_mem.Read32(a));
            };
            auto st = [&](uint32_t a, uint32_t v) {
                if (s == 1) m_mem.Write8(a, static_cast<uint8_t>(v));
                else if (s == 2) m_mem.Write16(a, static_cast<uint16_t>(v));
                else m_mem.Write32(a, v);
            };
            switch (op & 0xFE)
            {
            case 0xA4: st(R[7], ld(R[6])); R[6] += step; R[7] += step; break;
            case 0xA6: Sub(ld(R[6]), ld(R[7]), 0, s); R[6] += step; R[7] += step; break;
            case 0xAA: st(R[7], R[0]); R[7] += step; break;
            case 0xAC: SetReg(0, s, ld(R[6])); R[6] += step; break;
            case 0xAE: Sub(GetReg(0, s), ld(R[7]), 0, s); R[7] += step; break;
            }
            if (!rep)
                break;
            --R[1];
            if (cmp && ((pF3 && !m_zf) || (pF2 && m_zf)))
                break;
        }
        return;
    }
    case 0xA8: Logic(GetReg(0, 1) & Fetch8(), 1); return;
    case 0xA9: Logic(GetReg(0, sz) & (sz == 2 ? Fetch16() : Fetch32()), sz); return;
    case 0xC0: { ModRm m = DecodeModRm(); uint8_t c = Fetch8(); SetRm(m, 1, ShiftOp(m.Reg, GetRm(m, 1), c, 1)); return; }
    case 0xC1: { ModRm m = DecodeModRm(); uint8_t c = Fetch8(); SetRm(m, sz, ShiftOp(m.Reg, GetRm(m, sz), c, sz)); return; }
    case 0xC2: { uint16_t imm = Fetch16(); Eip = Pop(); R[4] += imm; return; }
    case 0xC3: Eip = Pop(); return;
    case 0xC6: { ModRm m = DecodeModRm(); SetRm(m, 1, Fetch8()); return; }
    case 0xC7: { ModRm m = DecodeModRm(); SetRm(m, sz, sz == 2 ? Fetch16() : Fetch32()); return; }
    case 0xC9: R[4] = R[5]; R[5] = Pop(); return; // LEAVE
    case 0xD0: { ModRm m = DecodeModRm(); SetRm(m, 1, ShiftOp(m.Reg, GetRm(m, 1), 1, 1)); return; }
    case 0xD1: { ModRm m = DecodeModRm(); SetRm(m, sz, ShiftOp(m.Reg, GetRm(m, sz), 1, sz)); return; }
    case 0xD2: { ModRm m = DecodeModRm(); SetRm(m, 1, ShiftOp(m.Reg, GetRm(m, 1), static_cast<int>(R[1] & 31u), 1)); return; }
    case 0xD3: { ModRm m = DecodeModRm(); SetRm(m, sz, ShiftOp(m.Reg, GetRm(m, sz), static_cast<int>(R[1] & 31u), sz)); return; }
    case 0xE0: // LOOPNE
    case 0xE1: // LOOPE
    case 0xE2: // LOOP
    {
        int8_t rel = static_cast<int8_t>(Fetch8());
        --R[1];
        bool take = R[1] != 0 && (op == 0xE2 || (op == 0xE1 ? m_zf : !m_zf));
        if (take) Eip = static_cast<uint32_t>(static_cast<int32_t>(Eip) + rel);
        return;
    }
    case 0xE3: // JECXZ
    {
        int8_t rel = static_cast<int8_t>(Fetch8());
        if (R[1] == 0) Eip = static_cast<uint32_t>(static_cast<int32_t>(Eip) + rel);
        return;
    }
    case 0xE8: // CALL rel32
    {
        int32_t rel = static_cast<int32_t>(Fetch32());
        uint32_t target = static_cast<uint32_t>(static_cast<int32_t>(Eip) + rel);
        if (!m_mem.CallExternal(target, *this))
        {
            Push(Eip);
            Eip = target;
        }
        return;
    }
    case 0xE9: { int32_t rel = static_cast<int32_t>(Fetch32()); Eip = static_cast<uint32_t>(static_cast<int32_t>(Eip) + rel); return; }
    case 0xEB: { int8_t rel = static_cast<int8_t>(Fetch8()); Eip = static_cast<uint32_t>(static_cast<int32_t>(Eip) + rel); return; }
    case 0xF5: m_cf = !m_cf; return;
    case 0xF8: m_cf = false; return;
    case 0xF9: m_cf = true; return;
    case 0xFC: m_df = false; return;
    case 0xFD: m_df = true; return;
    case 0xF6:
    case 0xF7:
    {
        int s = (op == 0xF6) ? 1 : sz;
        ModRm m = DecodeModRm();
        uint32_t src = GetRm(m, s);
        switch (m.Reg)
        {
        case 0: case 1:
            Logic(src & (s == 1 ? Fetch8() : (s == 2 ? Fetch16() : Fetch32())), s);
            return;
        case 2: SetRm(m, s, ~src); return;
        case 3: SetRm(m, s, Sub(0, src, 0, s)); return;
        case 4: // MUL
        case 5: // IMUL
        {
            bool isSigned = (m.Reg == 5);
            if (s == 1)
            {
                int32_t p = isSigned ? (static_cast<int8_t>(R[0]) * static_cast<int8_t>(src))
                                     : (static_cast<uint8_t>(R[0]) * static_cast<uint8_t>(src));
                SetReg(0, 2, static_cast<uint32_t>(p));
                m_cf = m_of = isSigned ? (p != static_cast<int8_t>(p)) : ((p & 0xFF00) != 0);
            }
            else if (s == 2)
            {
                int32_t p = isSigned ? (static_cast<int16_t>(R[0]) * static_cast<int16_t>(src))
                                     : (static_cast<uint16_t>(R[0]) * static_cast<uint16_t>(src));
                SetReg(0, 2, static_cast<uint32_t>(p));
                SetReg(2, 2, static_cast<uint32_t>(p) >> 16);
                m_cf = m_of = isSigned ? (p != static_cast<int16_t>(p)) : ((static_cast<uint32_t>(p) >> 16) != 0);
            }
            else
            {
                uint64_t p = isSigned ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(R[0])) * static_cast<int32_t>(src))
                                      : (static_cast<uint64_t>(R[0]) * src);
                R[0] = static_cast<uint32_t>(p);
                R[2] = static_cast<uint32_t>(p >> 32);
                m_cf = m_of = isSigned ? (static_cast<int64_t>(p) != static_cast<int32_t>(p)) : ((p >> 32) != 0);
            }
            return;
        }
        case 6: // DIV
        case 7: // IDIV
        {
            bool isSigned = (m.Reg == 7);
            uint32_t d = src & Mask(s);
            if (d == 0)
                throw std::runtime_error(std::format("x86 divide by zero at {:08X}", startIp));
            if (s == 1)
            {
                uint32_t ax = R[0] & 0xFFFFu;
                uint32_t q = isSigned ? static_cast<uint32_t>(static_cast<int16_t>(ax) / static_cast<int8_t>(d)) : (ax / d);
                uint32_t rem = isSigned ? static_cast<uint32_t>(static_cast<int16_t>(ax) % static_cast<int8_t>(d)) : (ax % d);
                SetReg(0, 2, ((rem & 0xFFu) << 8) | (q & 0xFFu));
            }
            else if (s == 2)
            {
                uint32_t num = ((R[2] & 0xFFFFu) << 16) | (R[0] & 0xFFFFu);
                uint32_t q = isSigned ? static_cast<uint32_t>(static_cast<int32_t>(num) / static_cast<int16_t>(d)) : (num / d);
                uint32_t rem = isSigned ? static_cast<uint32_t>(static_cast<int32_t>(num) % static_cast<int16_t>(d)) : (num % d);
                SetReg(0, 2, q);
                SetReg(2, 2, rem);
            }
            else
            {
                uint64_t num = (static_cast<uint64_t>(R[2]) << 32) | R[0];
                if (isSigned)
                {
                    int64_t q = static_cast<int64_t>(num) / static_cast<int32_t>(d);
                    int64_t rem = static_cast<int64_t>(num) % static_cast<int32_t>(d);
                    R[0] = static_cast<uint32_t>(q);
                    R[2] = static_cast<uint32_t>(rem);
                }
                else
                {
                    R[0] = static_cast<uint32_t>(num / d);
                    R[2] = static_cast<uint32_t>(num % d);
                }
            }
            return;
        }
        }
        return;
    }
    case 0xFE:
    {
        ModRm m = DecodeModRm();
        bool cf = m_cf;
        if (m.Reg == 0) SetRm(m, 1, Add(GetRm(m, 1), 1, 0, 1));
        else if (m.Reg == 1) SetRm(m, 1, Sub(GetRm(m, 1), 1, 0, 1));
        else throw std::runtime_error(std::format("Unsupported x86 FE /{} at {:08X}", m.Reg, startIp));
        m_cf = cf;
        return;
    }
    case 0xFF:
    {
        ModRm m = DecodeModRm();
        switch (m.Reg)
        {
        case 0: { bool cf = m_cf; SetRm(m, sz, Add(GetRm(m, sz), 1, 0, sz)); m_cf = cf; return; }
        case 1: { bool cf = m_cf; SetRm(m, sz, Sub(GetRm(m, sz), 1, 0, sz)); m_cf = cf; return; }
        case 2: // CALL r/m32
        {
            uint32_t target = GetRm(m, 4);
            if (!m_mem.CallExternal(target, *this))
            {
                Push(Eip);
                Eip = target;
            }
            return;
        }
        case 4: Eip = GetRm(m, 4); return; // JMP r/m32
        case 6: Push(GetRm(m, 4)); return; // PUSH r/m32
        default: throw std::runtime_error(std::format("Unsupported x86 FF /{} at {:08X}", m.Reg, startIp));
        }
    }
    default:
        throw std::runtime_error(std::format("Unsupported x86 opcode {:02X} at {:08X}", op, startIp));
    }
}

void X86Cpu::Exec0F(bool p66, bool pF2, bool pF3)
{
    uint32_t startIp = Eip - 2;
    uint8_t op2 = Fetch8();
    int sz = p66 ? 2 : 4;

    // Multi-byte NOP (0F 1F /0) and prefetch/hint NOPs (0F 18..1E)
    if (op2 >= 0x18 && op2 <= 0x1F)
    {
        DecodeModRm();
        return;
    }
    // CMOVcc (0F 40..4F)
    if (op2 >= 0x40 && op2 <= 0x4F)
    {
        ModRm m = DecodeModRm();
        uint32_t v = GetRm(m, sz);
        if (Cond(op2 - 0x40))
            SetReg(m.Reg, sz, v);
        return;
    }
    // Jcc rel32 (0F 80..8F)
    if (op2 >= 0x80 && op2 <= 0x8F)
    {
        int32_t rel = static_cast<int32_t>(Fetch32());
        if (Cond(op2 - 0x80))
            Eip = static_cast<uint32_t>(static_cast<int32_t>(Eip) + rel);
        return;
    }
    // SETcc (0F 90..9F)
    if (op2 >= 0x90 && op2 <= 0x9F)
    {
        ModRm m = DecodeModRm();
        SetRm(m, 1, Cond(op2 - 0x90) ? 1u : 0u);
        return;
    }
    // BSWAP (0F C8..CF)
    if (op2 >= 0xC8 && op2 <= 0xCF)
    {
        uint32_t v = R[op2 - 0xC8];
        R[op2 - 0xC8] = ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu);
        return;
    }

    switch (op2)
    {
    case 0xA2: Cpuid(); return;
    case 0xA3: case 0xAB: case 0xB3: case 0xBB: // BT / BTS / BTR / BTC r/m, r
    {
        ModRm m = DecodeModRm();
        uint32_t v = GetRm(m, sz);
        int bit = static_cast<int>(GetReg(m.Reg, sz) & (sz * 8 - 1));
        m_cf = ((v >> bit) & 1u) != 0;
        if (op2 == 0xAB) SetRm(m, sz, v | (1u << bit));
        else if (op2 == 0xB3) SetRm(m, sz, v & ~(1u << bit));
        else if (op2 == 0xBB) SetRm(m, sz, v ^ (1u << bit));
        return;
    }
    case 0xBA: // BT/BTS/BTR/BTC r/m, imm8
    {
        ModRm m = DecodeModRm();
        int bit = static_cast<int>(Fetch8() & (sz * 8 - 1));
        uint32_t v = GetRm(m, sz);
        m_cf = ((v >> bit) & 1u) != 0;
        if (m.Reg == 5) SetRm(m, sz, v | (1u << bit));
        else if (m.Reg == 6) SetRm(m, sz, v & ~(1u << bit));
        else if (m.Reg == 7) SetRm(m, sz, v ^ (1u << bit));
        return;
    }
    case 0xA4: case 0xA5: // SHLD
    case 0xAC: case 0xAD: // SHRD
    {
        ModRm m = DecodeModRm();
        int cnt = ((op2 == 0xA4 || op2 == 0xAC) ? Fetch8() : static_cast<uint8_t>(R[1])) & 31;
        uint32_t dst = GetRm(m, sz), src = GetReg(m.Reg, sz);
        if (cnt > 0)
        {
            int bits = sz * 8;
            uint32_t r = 0;
            if (op2 == 0xA4 || op2 == 0xA5)
            {
                m_cf = cnt <= bits && ((dst >> (bits - cnt)) & 1u) != 0;
                r = ((dst << cnt) | (src >> (bits - cnt))) & Mask(sz);
            }
            else
            {
                m_cf = ((dst >> (cnt - 1)) & 1u) != 0;
                r = ((dst >> cnt) | (src << (bits - cnt))) & Mask(sz);
            }
            SetResultFlags(r, sz);
            SetRm(m, sz, r);
        }
        return;
    }
    case 0xAF: // IMUL r, r/m
    {
        ModRm m = DecodeModRm();
        int64_t a = sz == 2 ? static_cast<int16_t>(GetReg(m.Reg, 2)) : static_cast<int32_t>(GetReg(m.Reg, 4));
        int64_t b = sz == 2 ? static_cast<int16_t>(GetRm(m, 2)) : static_cast<int32_t>(GetRm(m, 4));
        int64_t p = a * b;
        uint32_t r = static_cast<uint32_t>(p) & Mask(sz);
        m_cf = m_of = (sz == 2) ? (p != static_cast<int16_t>(p)) : (p != static_cast<int32_t>(p));
        SetResultFlags(r, sz);
        SetReg(m.Reg, sz, r);
        return;
    }
    case 0xB6: { ModRm m = DecodeModRm(); SetReg(m.Reg, sz, GetRm(m, 1)); return; }
    case 0xB7: { ModRm m = DecodeModRm(); SetReg(m.Reg, sz, GetRm(m, 2)); return; }
    case 0xBE: { ModRm m = DecodeModRm(); SetReg(m.Reg, sz, static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(GetRm(m, 1))))); return; }
    case 0xBF: { ModRm m = DecodeModRm(); SetReg(m.Reg, sz, static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(GetRm(m, 2))))); return; }
    case 0xBC: // BSF
    {
        ModRm m = DecodeModRm();
        uint32_t v = GetRm(m, sz) & Mask(sz);
        m_zf = (v == 0);
        if (v != 0) SetReg(m.Reg, sz, static_cast<uint32_t>(std::countr_zero(v)));
        return;
    }
    case 0xBD: // BSR
    {
        ModRm m = DecodeModRm();
        uint32_t v = GetRm(m, sz) & Mask(sz);
        m_zf = (v == 0);
        if (v != 0) SetReg(m.Reg, sz, static_cast<uint32_t>(31 - std::countl_zero(v)));
        return;
    }
    case 0xC3: // MOVNTI
    {
        ModRm m = DecodeModRm();
        SetRm(m, 4, GetReg(m.Reg, 4));
        return;
    }
    default:
        ExecMmxOrSse(op2, p66, pF2, pF3);
        (void)startIp;
        return;
    }
}

void X86Cpu::ExecMmxOrSse(uint8_t op2, bool p66, bool pF2, bool pF3)
{
    uint32_t startIp = Eip - 3;
    if (op2 == 0x77) // EMMS
        return;

    ModRm m = DecodeModRm();

    // SSE moves, compares, float/double scalar & packed ops (0x10..0x2F, 0x51..0x5F, 0xC6)
    switch (op2)
    {
    case 0x10: // MOVUPS / MOVUPD / MOVSS / MOVSD xmm, xmm/m
    {
        if (pF2) // MOVSD
        {
            uint64_t lo, hi;
            GetXmmRm(m, 8, lo, hi);
            Xmm[2 * m.Reg] = lo;
            if (m.IsMem) Xmm[2 * m.Reg + 1] = 0;
        }
        else if (pF3) // MOVSS
        {
            uint64_t lo, hi;
            GetXmmRm(m, 4, lo, hi);
            Xmm[2 * m.Reg] = m.IsMem ? (lo & 0xFFFFFFFFull) : ((Xmm[2 * m.Reg] & 0xFFFFFFFF00000000ull) | (lo & 0xFFFFFFFFull));
            if (m.IsMem) Xmm[2 * m.Reg + 1] = 0;
        }
        else
        {
            GetXmmRm(m, 16, Xmm[2 * m.Reg], Xmm[2 * m.Reg + 1]);
        }
        return;
    }
    case 0x11: // MOVUPS / MOVUPD / MOVSS / MOVSD xmm/m, xmm
    {
        uint64_t lo = Xmm[2 * m.Reg], hi = Xmm[2 * m.Reg + 1];
        if (pF2) SetXmmRm(m, 8, lo, m.IsMem ? 0 : Xmm[2 * m.Rm + 1]);
        else if (pF3) SetXmmRm(m, 4, m.IsMem ? lo : ((Xmm[2 * m.Rm] & 0xFFFFFFFF00000000ull) | (lo & 0xFFFFFFFFull)), m.IsMem ? 0 : Xmm[2 * m.Rm + 1]);
        else SetXmmRm(m, 16, lo, hi);
        return;
    }
    case 0x14: // UNPCKLPS / UNPCKLPD
    {
        uint64_t blo, bhi;
        GetXmmRm(m, 16, blo, bhi);
        uint64_t alo = Xmm[2 * m.Reg];
        if (p66) { Xmm[2 * m.Reg] = alo; Xmm[2 * m.Reg + 1] = blo; }
        else { Xmm[2 * m.Reg] = Interleave(alo, blo, 32, false); Xmm[2 * m.Reg + 1] = Interleave(alo, blo, 32, true); }
        return;
    }
    case 0x15: // UNPCKHPS / UNPCKHPD
    {
        uint64_t blo, bhi;
        GetXmmRm(m, 16, blo, bhi);
        uint64_t ahi = Xmm[2 * m.Reg + 1];
        if (p66) { Xmm[2 * m.Reg] = ahi; Xmm[2 * m.Reg + 1] = bhi; }
        else { Xmm[2 * m.Reg] = Interleave(ahi, bhi, 32, false); Xmm[2 * m.Reg + 1] = Interleave(ahi, bhi, 32, true); }
        return;
    }
    case 0x28: GetXmmRm(m, 16, Xmm[2 * m.Reg], Xmm[2 * m.Reg + 1]); return; // MOVAPS/MOVAPD
    case 0x29: SetXmmRm(m, 16, Xmm[2 * m.Reg], Xmm[2 * m.Reg + 1]); return;
    case 0x2A: // CVTSI2SD (F2) / CVTSI2SS (F3)
    {
        int32_t v = static_cast<int32_t>(GetRm(m, 4));
        if (pF2) Xmm[2 * m.Reg] = DoubleBits(static_cast<double>(v));
        else if (pF3) Xmm[2 * m.Reg] = (Xmm[2 * m.Reg] & 0xFFFFFFFF00000000ull) | FloatBits(static_cast<float>(v));
        return;
    }
    case 0x2C: // CVTTSD2SI (F2) / CVTTSS2SI (F3)
    case 0x2D: // CVTSD2SI / CVTSS2SI
    {
        uint64_t blo, bhi;
        GetXmmRm(m, pF2 ? 8 : 4, blo, bhi);
        double d = pF2 ? DoubleFrom(blo) : static_cast<double>(FloatAt(blo, 0, 0));
        if (op2 == 0x2D && std::isfinite(d)) d = std::nearbyint(d);
        uint32_t out = (d >= -2147483648.0 && d < 2147483648.0) ? static_cast<uint32_t>(static_cast<int32_t>(d)) : 0x80000000u;
        SetReg(m.Reg, 4, out);
        return;
    }
    case 0x2E: // UCOMISS / UCOMISD
    case 0x2F: // COMISS / COMISD
    {
        uint64_t blo, bhi;
        GetXmmRm(m, p66 ? 8 : 4, blo, bhi);
        double x = p66 ? DoubleFrom(Xmm[2 * m.Reg]) : static_cast<double>(FloatAt(Xmm[2 * m.Reg], 0, 0));
        double y = p66 ? DoubleFrom(blo) : static_cast<double>(FloatAt(blo, 0, 0));
        bool unord = std::isnan(x) || std::isnan(y);
        m_zf = unord || (x == y);
        m_pf = unord;
        m_cf = unord || (x < y);
        m_of = m_sf = m_af = false;
        return;
    }
    case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
    case 0x58: case 0x59: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
    {
        uint64_t alo = Xmm[2 * m.Reg], ahi = Xmm[2 * m.Reg + 1];
        uint64_t blo, bhi;
        GetXmmRm(m, pF2 ? 8 : (pF3 ? 4 : 16), blo, bhi);
        uint64_t rlo = alo, rhi = ahi;
        if (op2 == 0x5B)
        {
            if (p66) Dwords128(rlo, rhi, [&](int k) { return FloatToIntIndef(RoundToEven(FloatAt(blo, bhi, k))); });
            else if (pF3) Dwords128(rlo, rhi, [&](int k) { return FloatToIntIndef(std::trunc(FloatAt(blo, bhi, k))); });
            else Dwords128(rlo, rhi, [&](int k) { return FloatBits(static_cast<float>(static_cast<int32_t>(Lane32(blo, bhi, k)))); });
        }
        else if (pF2) // scalar double
        {
            double x = DoubleFrom(alo), y = DoubleFrom(blo), z = y;
            switch (op2)
            {
            case 0x51: z = std::sqrt(y); break;
            case 0x58: z = x + y; break;
            case 0x59: z = x * y; break;
            case 0x5C: z = x - y; break;
            case 0x5D: z = (x < y) ? x : y; break;
            case 0x5E: z = x / y; break;
            case 0x5F: z = (x > y) ? x : y; break;
            }
            rlo = DoubleBits(z);
        }
        else if (pF3) // scalar single
        {
            float x = FloatAt(alo, 0, 0), y = FloatAt(blo, 0, 0), z = y;
            switch (op2)
            {
            case 0x51: z = std::sqrt(y); break;
            case 0x52: z = 1.0f / std::sqrt(y); break;
            case 0x53: z = 1.0f / y; break;
            case 0x58: z = x + y; break;
            case 0x59: z = x * y; break;
            case 0x5C: z = x - y; break;
            case 0x5D: z = (x < y) ? x : y; break;
            case 0x5E: z = x / y; break;
            case 0x5F: z = (x > y) ? x : y; break;
            }
            rlo = (alo & 0xFFFFFFFF00000000ull) | FloatBits(z);
        }
        else if (op2 == 0x54) { rlo = alo & blo; rhi = ahi & bhi; }
        else if (op2 == 0x55) { rlo = ~alo & blo; rhi = ~ahi & bhi; }
        else if (op2 == 0x56) { rlo = alo | blo; rhi = ahi | bhi; }
        else if (op2 == 0x57) { rlo = alo ^ blo; rhi = ahi ^ bhi; }
        else if (p66) // packed double (SQRTPD / ADDPD / MULPD / SUBPD / MINPD / DIVPD / MAXPD)
        {
            auto evalPd = [&](uint64_t aBits, uint64_t bBits) -> uint64_t {
                double x = DoubleFrom(aBits), y = DoubleFrom(bBits);
                switch (op2)
                {
                case 0x51: return DoubleBits(std::sqrt(y));
                case 0x58: return DoubleBits(x + y);
                case 0x59: return DoubleBits(x * y);
                case 0x5C: return DoubleBits(x - y);
                case 0x5D: return (x < y) ? aBits : bBits;
                case 0x5E: return DoubleBits(x / y);
                case 0x5F: return (x > y) ? aBits : bBits;
                default: return 0;
                }
            };
            rlo = evalPd(alo, blo);
            rhi = evalPd(ahi, bhi);
        }
        else
        {
            Dwords128(rlo, rhi, [&](int k) -> uint32_t {
                float x = FloatAt(alo, ahi, k), y = FloatAt(blo, bhi, k);
                switch (op2)
                {
                case 0x51: return FloatBits(std::sqrt(y));
                case 0x52: return FloatBits(1.0f / std::sqrt(y));
                case 0x53: return FloatBits(1.0f / y);
                case 0x58: return FloatBits(x + y);
                case 0x59: return FloatBits(x * y);
                case 0x5C: return FloatBits(x - y);
                case 0x5D: return (x < y) ? Lane32(alo, ahi, k) : Lane32(blo, bhi, k);
                case 0x5E: return FloatBits(x / y);
                case 0x5F: return (x > y) ? Lane32(alo, ahi, k) : Lane32(blo, bhi, k);
                default: return 0;
                }
            });
        }
        Xmm[2 * m.Reg] = rlo;
        Xmm[2 * m.Reg + 1] = rhi;
        return;
    }
    case 0xC6: // SHUFPS / 66 SHUFPD
    {
        uint64_t blo, bhi;
        GetXmmRm(m, 16, blo, bhi);
        uint8_t ord = Fetch8();
        uint64_t alo = Xmm[2 * m.Reg], ahi = Xmm[2 * m.Reg + 1];
        if (p66)
        {
            Xmm[2 * m.Reg] = (ord & 1) ? ahi : alo;
            Xmm[2 * m.Reg + 1] = (ord & 2) ? bhi : blo;
            return;
        }
        uint64_t rlo, rhi;
        Dwords128(rlo, rhi, [&](int k) {
            return Lane32(k < 2 ? alo : blo, k < 2 ? ahi : bhi, (ord >> (2 * k)) & 3);
        });
        Xmm[2 * m.Reg] = rlo;
        Xmm[2 * m.Reg + 1] = rhi;
        return;
    }
    case 0xE6: // CVTDQ2PD (F3) / CVTTPD2DQ (66) / CVTPD2DQ (F2)
        if (pF3)
        {
            uint64_t blo, bhi;
            GetXmmRm(m, 8, blo, bhi);
            Xmm[2 * m.Reg] = DoubleBits(static_cast<double>(static_cast<int32_t>(blo & 0xFFFFFFFFu)));
            Xmm[2 * m.Reg + 1] = DoubleBits(static_cast<double>(static_cast<int32_t>(blo >> 32)));
            return;
        }
        if (p66 || pF2)
        {
            uint64_t blo, bhi;
            GetXmmRm(m, 16, blo, bhi);
            auto toInt32 = [&](double d) -> uint32_t {
                if (!std::isfinite(d))
                    return 0x80000000u;
                double v = p66 ? std::trunc(d) : RoundToEven(d);
                return (v >= -2147483648.0 && v < 2147483648.0) ? static_cast<uint32_t>(static_cast<int32_t>(v)) : 0x80000000u;
            };
            uint32_t i0 = toInt32(DoubleFrom(blo));
            uint32_t i1 = toInt32(DoubleFrom(bhi));
            Xmm[2 * m.Reg] = uint64_t(i0) | (uint64_t(i1) << 32);
            Xmm[2 * m.Reg + 1] = 0;
            return;
        }
        break;
    }

    // MMX / SSE2 packed integer ops
    if (op2 == 0x6E) // MOVD mm/xmm, r/m32
    {
        uint32_t v = GetRm(m, 4);
        if (p66) { Xmm[2 * m.Reg] = v; Xmm[2 * m.Reg + 1] = 0; }
        else MM[m.Reg] = v;
        return;
    }
    if (op2 == 0x7E) // MOVD r/m32, mm/xmm OR F3 MOVQ xmm, xmm/m64
    {
        if (pF3)
        {
            uint64_t lo, hi;
            GetXmmRm(m, 8, lo, hi);
            Xmm[2 * m.Reg] = lo;
            Xmm[2 * m.Reg + 1] = 0;
        }
        else if (p66) SetRm(m, 4, static_cast<uint32_t>(Xmm[2 * m.Reg]));
        else SetRm(m, 4, static_cast<uint32_t>(MM[m.Reg]));
        return;
    }
    if (op2 == 0x6F) // MOVQ mm, mm/m64 | 66 MOVDQA | F3 MOVDQU
    {
        if (p66 || pF3) GetXmmRm(m, 16, Xmm[2 * m.Reg], Xmm[2 * m.Reg + 1]);
        else MM[m.Reg] = GetMmRm(m);
        return;
    }
    if (op2 == 0x7F) // MOVQ mm/m64, mm | 66 MOVDQA | F3 MOVDQU
    {
        if (p66 || pF3) SetXmmRm(m, 16, Xmm[2 * m.Reg], Xmm[2 * m.Reg + 1]);
        else SetMmRm(m, MM[m.Reg]);
        return;
    }
    if (op2 == 0xD6 && p66) // MOVQ xmm/m64, xmm
    {
        SetXmmRm(m, 8, Xmm[2 * m.Reg], 0);
        return;
    }
    if (op2 == 0x70) // PSHUFW / 66 PSHUFD / F2 PSHUFLW / F3 PSHUFHW
    {
        uint8_t ord = Fetch8();
        if (p66)
        {
            uint64_t blo, bhi;
            GetXmmRm(m, 16, blo, bhi);
            Dwords128(Xmm[2 * m.Reg], Xmm[2 * m.Reg + 1], [&](int k) { return Lane32(blo, bhi, (ord >> (2 * k)) & 3); });
        }
        else if (!pF2 && !pF3)
        {
            uint64_t b = GetMmRm(m), r = 0;
            for (int k = 0; k < 4; ++k)
                r |= ((b >> (16 * ((ord >> (2 * k)) & 3))) & 0xFFFFull) << (16 * k);
            MM[m.Reg] = r;
        }
        else
        {
            uint64_t blo, bhi;
            GetXmmRm(m, 16, blo, bhi);
            auto shuf4 = [&](uint64_t v) {
                uint64_t r = 0;
                for (int k = 0; k < 4; ++k) r |= ((v >> (16 * ((ord >> (2 * k)) & 3))) & 0xFFFFull) << (16 * k);
                return r;
            };
            Xmm[2 * m.Reg] = pF2 ? shuf4(blo) : blo;
            Xmm[2 * m.Reg + 1] = pF3 ? shuf4(bhi) : bhi;
        }
        return;
    }
    if (op2 == 0x71 || op2 == 0x72 || op2 == 0x73) // Immediate packed shifts
    {
        uint8_t imm = Fetch8();
        int bits = (op2 == 0x71) ? 16 : (op2 == 0x72 ? 32 : 64);
        if (p66)
        {
            uint64_t& lo = Xmm[2 * m.Rm];
            uint64_t& hi = Xmm[2 * m.Rm + 1];
            if (op2 == 0x73 && (m.Reg == 3 || m.Reg == 7))
            {
                ShiftBytes128(lo, hi, imm, m.Reg == 7, lo, hi);
            }
            else
            {
                bool left = (m.Reg == 6);
                bool arith = (m.Reg == 4);
                lo = ShiftLanes(lo, imm, bits, left, arith);
                hi = ShiftLanes(hi, imm, bits, left, arith);
            }
        }
        else
        {
            MM[m.Rm] = ShiftLanes(MM[m.Rm], imm, bits, m.Reg == 6, m.Reg == 4);
        }
        return;
    }

    auto apply64 = [&](uint64_t a, uint64_t b, uint64_t& out) -> bool {
        switch (op2)
        {
        case 0x64: out = Lanes(a, b, 8, true, [](int64_t x, int64_t y) { return x > y ? -1 : 0; }); return true;
        case 0x65: out = Lanes(a, b, 16, true, [](int64_t x, int64_t y) { return x > y ? -1 : 0; }); return true;
        case 0x66: out = Lanes(a, b, 32, true, [](int64_t x, int64_t y) { return x > y ? -1 : 0; }); return true;
        case 0x74: out = Lanes(a, b, 8, false, [](int64_t x, int64_t y) { return x == y ? -1 : 0; }); return true;
        case 0x75: out = Lanes(a, b, 16, false, [](int64_t x, int64_t y) { return x == y ? -1 : 0; }); return true;
        case 0x76: out = Lanes(a, b, 32, false, [](int64_t x, int64_t y) { return x == y ? -1 : 0; }); return true;
        case 0xD1: out = ShiftLanes(a, b, 16, false, false); return true;
        case 0xD2: out = ShiftLanes(a, b, 32, false, false); return true;
        case 0xD3: out = ShiftLanes(a, b, 64, false, false); return true;
        case 0xD4: out = a + b; return true;
        case 0xD5: out = Lanes(a, b, 16, true, [](int64_t x, int64_t y) { return x * y; }); return true;
        case 0xD8: out = Lanes(a, b, 8, false, [](int64_t x, int64_t y) { return Clamp64(x - y, 0, 255); }); return true;
        case 0xD9: out = Lanes(a, b, 16, false, [](int64_t x, int64_t y) { return Clamp64(x - y, 0, 65535); }); return true;
        case 0xDA: out = Lanes(a, b, 8, false, [](int64_t x, int64_t y) { return std::min(x, y); }); return true;
        case 0xDB: out = a & b; return true;
        case 0xDC: out = Lanes(a, b, 8, false, [](int64_t x, int64_t y) { return Clamp64(x + y, 0, 255); }); return true;
        case 0xDD: out = Lanes(a, b, 16, false, [](int64_t x, int64_t y) { return Clamp64(x + y, 0, 65535); }); return true;
        case 0xDE: out = Lanes(a, b, 8, false, [](int64_t x, int64_t y) { return std::max(x, y); }); return true;
        case 0xDF: out = ~a & b; return true;
        case 0xE0: out = Lanes(a, b, 8, false, [](int64_t x, int64_t y) { return (x + y + 1) >> 1; }); return true;
        case 0xE1: out = ShiftLanes(a, b, 16, false, true); return true;
        case 0xE2: out = ShiftLanes(a, b, 32, false, true); return true;
        case 0xE3: out = Lanes(a, b, 16, false, [](int64_t x, int64_t y) { return (x + y + 1) >> 1; }); return true;
        case 0xE4: out = Lanes(a, b, 16, false, [](int64_t x, int64_t y) { return (x * y) >> 16; }); return true;
        case 0xE5: out = Lanes(a, b, 16, true, [](int64_t x, int64_t y) { return (x * y) >> 16; }); return true;
        case 0xE8: out = Lanes(a, b, 8, true, [](int64_t x, int64_t y) { return Clamp64(x - y, -128, 127); }); return true;
        case 0xE9: out = Lanes(a, b, 16, true, [](int64_t x, int64_t y) { return Clamp64(x - y, -32768, 32767); }); return true;
        case 0xEA: out = Lanes(a, b, 16, true, [](int64_t x, int64_t y) { return std::min(x, y); }); return true;
        case 0xEB: out = a | b; return true;
        case 0xEC: out = Lanes(a, b, 8, true, [](int64_t x, int64_t y) { return Clamp64(x + y, -128, 127); }); return true;
        case 0xED: out = Lanes(a, b, 16, true, [](int64_t x, int64_t y) { return Clamp64(x + y, -32768, 32767); }); return true;
        case 0xEE: out = Lanes(a, b, 16, true, [](int64_t x, int64_t y) { return std::max(x, y); }); return true;
        case 0xEF: out = a ^ b; return true;
        case 0xF1: out = ShiftLanes(a, b, 16, true, false); return true;
        case 0xF2: out = ShiftLanes(a, b, 32, true, false); return true;
        case 0xF3: out = ShiftLanes(a, b, 64, true, false); return true;
        case 0xF5: out = Pmaddwd64(a, b); return true;
        case 0xF8: out = Lanes(a, b, 8, false, [](int64_t x, int64_t y) { return x - y; }); return true;
        case 0xF9: out = Lanes(a, b, 16, false, [](int64_t x, int64_t y) { return x - y; }); return true;
        case 0xFA: out = Lanes(a, b, 32, false, [](int64_t x, int64_t y) { return x - y; }); return true;
        case 0xFB: out = a - b; return true;
        case 0xFC: out = Lanes(a, b, 8, false, [](int64_t x, int64_t y) { return x + y; }); return true;
        case 0xFD: out = Lanes(a, b, 16, false, [](int64_t x, int64_t y) { return x + y; }); return true;
        case 0xFE: out = Lanes(a, b, 32, false, [](int64_t x, int64_t y) { return x + y; }); return true;
        default: return false;
        }
    };

    if (p66)
    {
        uint64_t alo = Xmm[2 * m.Reg], ahi = Xmm[2 * m.Reg + 1];
        uint64_t blo, bhi;
        GetXmmRm(m, 16, blo, bhi);
        uint64_t rlo = 0, rhi = 0;
        switch (op2)
        {
        case 0x60: rlo = Interleave(alo, blo, 8, false); rhi = Interleave(alo, blo, 8, true); break;
        case 0x61: rlo = Interleave(alo, blo, 16, false); rhi = Interleave(alo, blo, 16, true); break;
        case 0x62: rlo = Interleave(alo, blo, 32, false); rhi = Interleave(alo, blo, 32, true); break;
        case 0x6C: rlo = alo; rhi = blo; break;
        case 0x68: rlo = Interleave(ahi, bhi, 8, false); rhi = Interleave(ahi, bhi, 8, true); break;
        case 0x69: rlo = Interleave(ahi, bhi, 16, false); rhi = Interleave(ahi, bhi, 16, true); break;
        case 0x6A: rlo = Interleave(ahi, bhi, 32, false); rhi = Interleave(ahi, bhi, 32, true); break;
        case 0x6D: rlo = ahi; rhi = bhi; break;
        case 0x63: rlo = PackLanes(alo, ahi, 16, -128, 127); rhi = PackLanes(blo, bhi, 16, -128, 127); break;
        case 0x67: rlo = PackLanes(alo, ahi, 16, 0, 255); rhi = PackLanes(blo, bhi, 16, 0, 255); break;
        case 0x6B: rlo = PackLanes(alo, ahi, 32, -32768, 32767); rhi = PackLanes(blo, bhi, 32, -32768, 32767); break;
        default:
        {
            bool shiftCount = (op2 == 0xD1 || op2 == 0xD2 || op2 == 0xD3 || op2 == 0xE1 || op2 == 0xE2 || op2 == 0xF1 || op2 == 0xF2 || op2 == 0xF3);
            if (!apply64(alo, blo, rlo) || !apply64(ahi, shiftCount ? blo : bhi, rhi))
                throw std::runtime_error(std::format("Unsupported x86 66 0F {:02X} at {:08X}", op2, startIp));
            break;
        }
        }
        Xmm[2 * m.Reg] = rlo;
        Xmm[2 * m.Reg + 1] = rhi;
        return;
    }

    uint64_t a = MM[m.Reg], b = GetMmRm(m), r = 0;
    switch (op2)
    {
    case 0x60: r = Interleave(a, b, 8, false); break;
    case 0x61: r = Interleave(a, b, 16, false); break;
    case 0x62: r = Interleave(a, b, 32, false); break;
    case 0x68: r = Interleave(a, b, 8, true); break;
    case 0x69: r = Interleave(a, b, 16, true); break;
    case 0x6A: r = Interleave(a, b, 32, true); break;
    case 0x63: r = PackLanes(a, b, 16, -128, 127); break;
    case 0x67: r = PackLanes(a, b, 16, 0, 255); break;
    case 0x6B: r = PackLanes(a, b, 32, -32768, 32767); break;
    default:
        if (!apply64(a, b, r))
            throw std::runtime_error(std::format("Unsupported x86 0F {:02X} at {:08X}", op2, startIp));
        break;
    }
    MM[m.Reg] = r;
}

} // namespace openshiina::scripting
