// C# Scripting/ScnVm.Enlarge32.cs: Re: Rem Plus START 866A8 (Maki Fes! 85B38, Oreimo 77108), written
// out: the enlarging case of the scripts' zoom and pan (scale32 is its scaling-down case, subpixel32
// its copy without scaling). Positions are in 1/16 pixels; a destination pixel mixes up to 2 x 2
// source pixels.
//
// The x86 code first makes a table in the scripts' work buffer (l[12]) of the destination columns
// that mix two source columns: across a row an accumulator starts at (16 - sl & 15) dW >> 4 and
// loses sW a destination pixel; while it covers sW the source pixel is used as it is, else the
// pixel mixes the current source pixel and the next, by (acc * 257) / sW and ((sW - acc) * 257) /
// sW (the reciprocal division of scale32), and the accumulator gains dW - sW. A partly covered
// first and last column have entries of their own, their alpha lane scaled by the part covered.
// Rows go the same way down with dH and sH: a partly covered top and bottom row, whole rows from
// one source row, or two mixed. Every formula is the MMX one in 16-bit lanes (pmullw, paddw, >> 8,
// packuswb), quirks kept: after a partly covered first column that used up its source pixel the
// rows from one source row take that pixel again (the next is read only after the pointer moved).
// A pixel is a uint64_t of four 16-bit lanes (X86Ops); the values packed never pass 255, so
// packuswb is a plain narrowing.
#include "scripting/ScnVm.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "scripting/ParallelRows.h"
#include "scripting/Simd.h"
#include "scripting/ScaleDivider.h"
#include "scripting/X86Ops.h"
#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

namespace openshiina::scripting {

namespace {

using namespace X86Ops;

/// An entry of the column table: the weights of the current and the next source pixel, and the accumulator after it.
struct Enlarge32Column
{
    uint64_t W0 = 0, W1 = 0;
    int Count = 0;
};

enum class Enlarge32Row { Single, Two, WholeSingle, WholeTwo };

/// A row of the destination: its kind, its first source row (and the next for two), its weights.
struct Enlarge32RowWork
{
    Enlarge32Row Kind;
    int Source;
    uint64_t Weight, Upper, Lower;
    int Target;
};

constexpr uint64_t Lanes0x101 = 0x0000'0101'0101'0101;

uint64_t Broadcast(uint32_t v)
{
    uint64_t w = v & 0xFFFF;
    return w | w << 16 | w << 32 | w << 48;
}

/// punpcklbw with 0: a pixel's four bytes as 16-bit lanes.
uint64_t Unpack(uint32_t pixel) { return Punpcklbw(pixel, 0); }

/// packuswb of lanes that are at most 255: the low bytes (a narrowing, as the C# player's).
uint32_t Pack(uint64_t v)
{
    return uint32_t(v & 0xFF) | uint32_t(v >> 16 & 0xFF) << 8 | uint32_t(v >> 32 & 0xFF) << 16 | uint32_t(v >> 48 & 0xFF) << 24;
}

/// The weights of a partly covered column or row that mixes two pixels: lanes 0-2 part * 257 /
/// whole, lane 3 that times covered (sixteenths) / whole >> 4, as the x86 code divides (64-bit
/// dividends, 32-bit quotients).
uint64_t PartWeight(uint32_t part, uint32_t whole, uint32_t covered)
{
    uint64_t product = uint64_t(part) * 257;
    uint32_t q = uint32_t(product / whole);
    uint32_t alpha = uint32_t(uint64_t(uint32_t(product)) * covered / whole) >> 4;
    return (q & 0xFFFFull) * 0x0000'0001'0001'0001ull | uint64_t(alpha & 0xFFFF) << 48;
}

struct Enlarge32Table
{
    std::optional<Enlarge32Column> Left;
    bool LeftTwo;
    std::vector<Enlarge32Column> Middle;
    std::optional<Enlarge32Column> Right;
    bool RightTwo;
    int Start, DW, SW, WholeColumns;
};

/// A source pixel as the row sees it: one row unpacked, or the two rows mixed (>> 8).
uint64_t Enlarge32Pixel(const uint32_t* upper, const uint32_t* lower, int x, bool two, uint64_t wUpper, uint64_t wLower)
{
    return two ? Psrlw(Paddw(Pmullw(Unpack(upper[x]), wUpper), Pmullw(Unpack(lower[x]), wLower)), 8) : Unpack(upper[x]);
}

/// A mix of weighted pixels (>> 8), then the row's weight for the partly covered rows.
uint32_t Enlarge32Out(uint64_t sum, bool weighted, uint64_t rowWeight)
{
    uint64_t v = Psrlw(sum, 8);
    if (weighted)
        v = Psrlw(Pmullw(v, rowWeight), 8);
    return Pack(v);
}

/// A source pixel used whole (and the row's weight for the partly covered rows).
uint32_t Enlarge32Full(uint64_t p, bool weighted, uint64_t rowWeight) { return Pack(weighted ? Psrlw(Pmullw(p, rowWeight), 8) : p); }

/// A destination row of Enlarge32: the walk across, as each kind of row of the x86 code goes.
void Enlarge32Walk(const Enlarge32Table& t, const Enlarge32RowWork& row, const uint32_t* upper, const uint32_t* lower, uint32_t* output)
{
    bool two = row.Kind == Enlarge32Row::Two || row.Kind == Enlarge32Row::WholeTwo;
    bool weighted = row.Kind == Enlarge32Row::Single;       // the partly covered rows from one source row
    uint64_t rowWeight = row.Weight, wUpper = row.Upper, wLower = row.Lower;

    int x = 0, o = 0, ebp = t.Start, m = 0;
    uint64_t cur = Enlarge32Pixel(upper, lower, 0, two, wUpper, wLower);
    if (t.Left)
    {
        const auto& left = *t.Left;
        if (!t.LeftTwo)
        {
            output[o++] = Enlarge32Out(Pmullw(left.W0, cur), weighted, rowWeight);
            ebp -= left.Count;
            if (ebp == 0)
            {
                // the rows from one source row take the same pixel again, the mixed rows the next
                if (two)
                    cur = Enlarge32Pixel(upper, lower, ++x, two, wUpper, wLower);
                else
                    cur = Enlarge32Pixel(upper, lower, x++, two, wUpper, wLower);
                ebp = t.DW;
            }
        }
        else
        {
            uint64_t next = Enlarge32Pixel(upper, lower, x + 1, two, wUpper, wLower);
            output[o++] = Enlarge32Out(Paddw(Pmullw(left.W0, cur), Pmullw(left.W1, next)), weighted, rowWeight);
            cur = next;
            x++;
            ebp = left.Count;
        }
    }
    bool reload = false;
    int sw = t.SW, dwSw = t.DW - t.SW;
    for (int c = t.WholeColumns;;)
    {
        if (ebp >= sw)
        {
            output[o++] = Enlarge32Full(cur, weighted, rowWeight);
            ebp -= sw;
            if (ebp == 0)
            {
                ebp = t.DW;
                x++;
                if (--c == 0)
                {
                    reload = true;
                    break;
                }
                cur = Enlarge32Pixel(upper, lower, x, two, wUpper, wLower);
                continue;
            }
            if (--c == 0)
                break;
            continue;
        }
        const auto& e = t.Middle[size_t(m++)];
        uint64_t next2 = Enlarge32Pixel(upper, lower, x + 1, two, wUpper, wLower);
        output[o++] = Enlarge32Out(Paddw(Pmullw(e.W0, cur), Pmullw(e.W1, next2)), weighted, rowWeight);
        cur = next2;
        x++;
        ebp += dwSw;
        if (--c == 0)
            break;
    }
    if (t.Right)
    {
        const auto& right = *t.Right;
        if (reload)
            cur = Enlarge32Pixel(upper, lower, x, two, wUpper, wLower);
        if (!t.RightTwo)
            output[o] = Enlarge32Out(Pmullw(cur, right.W0), weighted, rowWeight);
        else
            output[o] = Enlarge32Out(Paddw(Pmullw(cur, right.W0), Pmullw(Enlarge32Pixel(upper, lower, x + 1, two, wUpper, wLower), right.W1)),
                                     weighted, rowWeight);
    }
}

/// What the walk (Enlarge32Walk) makes of each destination column, for the GPU: a source pixel used
/// whole (Full), times a weight (Weighted), or two mixed (Mixed); its source pixel (Cur, CurTwo on
/// the rows from two source rows, which after a partly covered first column that used up its pixel
/// take the next one) and the other of a mix (Next).
struct Enlarge32Step
{
    enum Kind : uint32_t { Full, Weighted, Mixed };
    uint32_t What = Full;
    int Cur = 0, CurTwo = 0, Next = 0;
    uint64_t W0 = 0, W1 = 0;
};

/// The walk of Enlarge32Walk with source pixels as their places: the steps of one kind of row.
void Enlarge32Steps(const Enlarge32Table& t, bool two, std::vector<Enlarge32Step>& steps)
{
    steps.clear();
    int x = 0, ebp = t.Start, m = 0, cur = 0;
    auto add = [&](uint32_t what, int at, int next, uint64_t w0, uint64_t w1) { steps.push_back({what, at, at, next, w0, w1}); };
    if (t.Left)
    {
        const auto& left = *t.Left;
        if (!t.LeftTwo)
        {
            add(Enlarge32Step::Weighted, cur, 0, left.W0, 0);
            ebp -= left.Count;
            if (ebp == 0)
            {
                if (two)
                    cur = ++x;
                else
                    cur = x++;
                ebp = t.DW;
            }
        }
        else
        {
            add(Enlarge32Step::Mixed, cur, x + 1, left.W0, left.W1);
            cur = ++x;
            ebp = left.Count;
        }
    }
    bool reload = false;
    int sw = t.SW, dwSw = t.DW - t.SW;
    for (int c = t.WholeColumns;;)
    {
        if (ebp >= sw)
        {
            add(Enlarge32Step::Full, cur, 0, 0, 0);
            ebp -= sw;
            if (ebp == 0)
            {
                ebp = t.DW;
                x++;
                if (--c == 0)
                {
                    reload = true;
                    break;
                }
                cur = x;
                continue;
            }
            if (--c == 0)
                break;
            continue;
        }
        const auto& e = t.Middle[size_t(m++)];
        add(Enlarge32Step::Mixed, cur, x + 1, e.W0, e.W1);
        cur = ++x;
        ebp += dwSw;
        if (--c == 0)
            break;
    }
    if (t.Right)
    {
        const auto& right = *t.Right;
        if (reload)
            cur = x;
        if (!t.RightTwo)
            add(Enlarge32Step::Weighted, cur, 0, right.W0, 0);
        else
            add(Enlarge32Step::Mixed, cur, x + 1, right.W0, right.W1);
    }
}


// ---- The rows as vectors (Simd.h): no walk, each destination pixel ((W0 P[i0] + W1 P[i1]) >> 8, then
// the row's weight), P the source row (or the two mixed) in 16-bit lanes. A whole column is W0 = 256
// and W1 = 0 (256 P >> 8 = P in 16 bits), a weighted one W1 = 0: the walk's sums, lane for lane ----

/// The columns of one kind of row (Enlarge32Steps) as the vectors take them, padded to whole steps.
struct Enlarge32Columns
{
    std::vector<uint32_t> First, Second;
    std::vector<uint16_t> W0, W1;
    std::vector<int> FullCopyRun;
    bool Valid = false;
    bool HasLongFullRun = false;
};

constexpr int Enlarge32Pad = 8;

void MakeColumnsInto(const Enlarge32Table& t, bool two, int outPixels, int sourcePixels, Enlarge32Columns& c, std::vector<Enlarge32Step>& steps)
{
    c.Valid = false;
    c.HasLongFullRun = false;
    Enlarge32Steps(t, two, steps);
    if (int(steps.size()) != outPixels)
        return;
    size_t padded = size_t((outPixels + Enlarge32Pad - 1) / Enlarge32Pad * Enlarge32Pad);
    c.First.assign(padded, 0);
    c.Second.assign(padded, 0);
    c.W0.assign(padded * 4, 0);
    c.W1.assign(padded * 4, 0);
    c.FullCopyRun.assign(steps.size(), 0);
    for (size_t o = 0; o < steps.size(); o++)
    {
        const auto& s = steps[o];
        int second = s.What == Enlarge32Step::Mixed ? s.Next : s.Cur;
        if (s.Cur < 0 || s.Cur >= sourcePixels || second < 0 || second >= sourcePixels)
            return;
        c.First[o] = uint32_t(s.Cur);
        c.Second[o] = uint32_t(second);
        uint64_t w0 = s.What == Enlarge32Step::Full ? 0x0100'0100'0100'0100ull : s.W0;
        uint64_t w1 = s.What == Enlarge32Step::Mixed ? s.W1 : 0;
        for (int k = 0; k < 4; k++)
        {
            c.W0[o * 4 + size_t(k)] = uint16_t(w0 >> (16 * k));
            c.W1[o * 4 + size_t(k)] = uint16_t(w1 >> (16 * k));
        }
    }
    for (int o = int(steps.size()) - 1; o >= 0; o--)
    {
        if (steps[size_t(o)].What == Enlarge32Step::Full)
        {
            bool cont = (o + 1 < int(steps.size())) && c.FullCopyRun[size_t(o + 1)] > 0 && c.First[size_t(o + 1)] == c.First[size_t(o)] + 1;
            int run = cont ? c.FullCopyRun[size_t(o + 1)] + 1 : 1;
            c.FullCopyRun[size_t(o)] = run;
            if (run >= 8)
                c.HasLongFullRun = true;
        }
    }
    c.Valid = true;
}

#ifdef OPENSHIINA_VECTORS
template <int L>
[[gnu::always_inline]] inline void Enlarge32RowVectors(const Enlarge32Columns& c, const uint32_t* upper, const uint32_t* lower, bool two,
                                                       bool weighted, uint64_t wUpper, uint64_t wLower, uint64_t rowWeight, uint16_t* p,
                                                       int sourcePixels, uint32_t* output, int outPixels)
{
    using V = typename Simd::Lanes<L>::U16;
    using H = typename Simd::Lanes<L>::Half;
    constexpr int Pixels = L / 8;
    V wu, wl, rw;
    for (int k = 0; k < L / 2; k++)
    {
        wu[k] = uint16_t(wUpper >> (16 * (k & 3)));
        wl[k] = uint16_t(wLower >> (16 * (k & 3)));
        rw[k] = uint16_t(rowWeight >> (16 * (k & 3)));
    }
    // the source pixels (the two rows mixed) in lanes
    for (int x = 0; x < sourcePixels; x += Pixels)
    {
        H hu;
        std::memcpy(&hu, upper + x, L / 2);
        V u = __builtin_convertvector(hu, V);
        if (two)
        {
            H hl;
            std::memcpy(&hl, lower + x, L / 2);
            u = (u * wu + __builtin_convertvector(hl, V) * wl) >> 8;
        }
        std::memcpy(p + 4 * x, &u, L);
    }
    // each destination pixel
    for (int o = 0; o < outPixels; o += Pixels)
    {
        V a, b, w0, w1;
        for (int j = 0; j < Pixels; j++)
        {
            std::memcpy(reinterpret_cast<uint8_t*>(&a) + 8 * j, p + 4 * c.First[size_t(o + j)], 8);
            std::memcpy(reinterpret_cast<uint8_t*>(&b) + 8 * j, p + 4 * c.Second[size_t(o + j)], 8);
        }
        std::memcpy(&w0, c.W0.data() + 4 * o, L);
        std::memcpy(&w1, c.W1.data() + 4 * o, L);
        V v = (w0 * a + w1 * b) >> 8;
        if (weighted)
            v = (v * rw) >> 8;
        H bytes = __builtin_convertvector(v, H);
        std::memcpy(output + o, &bytes, L / 2);
    }
}

#ifdef OPENSHIINA_AVX2
[[gnu::target("avx2")]] void Enlarge32RowAvx2(const Enlarge32Columns& c, const uint32_t* upper, const uint32_t* lower, bool two, bool weighted,
                                              uint64_t wUpper, uint64_t wLower, uint64_t rowWeight, uint16_t* p, int sourcePixels,
                                              uint32_t* output, int outPixels)
{
    Enlarge32RowVectors<32>(c, upper, lower, two, weighted, wUpper, wLower, rowWeight, p, sourcePixels, output, outPixels);
}
#endif
#endif

#if defined(__wasm_simd128__)
static void Enlarge32RowWasmSimd(const Enlarge32Columns& c, const uint8_t* upper, const uint8_t* lower, bool two, bool weighted, uint64_t wUpper,
                                 uint64_t wLower, uint64_t rowWeight, uint64_t* p64, int sourcePixels, uint8_t* output, int outPixels)
{
    const uint32_t* fPtr = c.First.data();
    const uint32_t* sPtr = c.Second.data();
    const uint16_t* w0Ptr = c.W0.data();
    const uint16_t* w1Ptr = c.W1.data();
    const int* fullRun = c.FullCopyRun.data();
    // Fast direct WholeSingle path (no vertical blend, no row weight): skip unpacking the whole
    // source row into p64 and memcpy contiguous FullCopyRun spans straight from upper -> output!
    if (!two && !weighted)
    {
        for (int o = 0; o < outPixels;)
        {
            int run = fullRun[o];
            if (run > 0)
            {
                std::memcpy(output + o * 4, upper + fPtr[o] * 4, size_t(run) * 4);
                o += run;
                continue;
            }
            v128_t a = wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(upper + fPtr[o] * 4));
            v128_t b = wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(upper + sPtr[o] * 4));
            v128_t w0 = wasm_v128_load64_zero(w0Ptr + o * 4);
            v128_t w1 = wasm_v128_load64_zero(w1Ptr + o * 4);
            v128_t v = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(w0, a), wasm_i16x8_mul(w1, b)), 8);
            wasm_v128_store32_lane(output + o * 4, wasm_u8x16_narrow_i16x8(v, v), 0);
            o++;
        }
        return;
    }
    int x = 0;
    if (two)
    {
        v128_t vWu = wasm_i64x2_splat(int64_t(wUpper));
        v128_t vWl = wasm_i64x2_splat(int64_t(wLower));
        for (; x + 4 <= sourcePixels; x += 4)
        {
            v128_t u = wasm_v128_load(upper + x * 4);
            v128_t l = wasm_v128_load(lower + x * 4);
            v128_t lo = wasm_u16x8_shr(
                wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(u), vWu), wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(l), vWl)), 8);
            v128_t hi = wasm_u16x8_shr(
                wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(u), vWu), wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(l), vWl)), 8);
            wasm_v128_store(p64 + x, lo);
            wasm_v128_store(p64 + x + 2, hi);
        }
        for (; x < sourcePixels; x++)
        {
            v128_t u = wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(upper + x * 4));
            v128_t l = wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(lower + x * 4));
            v128_t m = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(u, vWu), wasm_i16x8_mul(l, vWl)), 8);
            wasm_v128_store64_lane(p64 + x, m, 0);
        }
    }
    else
    {
        for (; x + 4 <= sourcePixels; x += 4)
        {
            v128_t u = wasm_v128_load(upper + x * 4);
            wasm_v128_store(p64 + x, wasm_u16x8_extend_low_u8x16(u));
            wasm_v128_store(p64 + x + 2, wasm_u16x8_extend_high_u8x16(u));
        }
        for (; x < sourcePixels; x++)
        {
            v128_t u = wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(upper + x * 4));
            wasm_v128_store64_lane(p64 + x, u, 0);
        }
    }

    const v128_t vRw = wasm_i64x2_splat(int64_t(rowWeight));
    if (!weighted)
    {
        int o = 0;
        if (!c.HasLongFullRun)
        {
            // Branchless 4-pixel-at-a-time Wasm SIMD128 pass: handles 100% of zoom rows (Full + Mixed).
            // Since W1==0 on Full columns and sPtr[o]==fPtr[o]+1 on Mixed columns, b = p64[fPtr[o]+1]
            // is always exact; contiguous 4-pixel runs (fPtr[o+3]==fPtr[o]+3) use 3 vector loads!
            for (; o + 4 <= outPixels; o += 4)
            {
                uint32_t p0 = fPtr[o], p1 = fPtr[o + 1], p2 = fPtr[o + 2], p3 = fPtr[o + 3];
                v128_t a01, b01, a23, b23;
                if (p1 == p0 + 1 && p2 == p0 + 2 && p3 == p0 + 3)
                {
                    a01 = wasm_v128_load(p64 + p0);
                    a23 = wasm_v128_load(p64 + p0 + 2);
                    v128_t v45 = wasm_v128_load(p64 + p0 + 4);
                    b01 = wasm_i64x2_shuffle(a01, a23, 1, 2);
                    b23 = wasm_i64x2_shuffle(a23, v45, 1, 2);
                }
                else
                {
                    a01 = wasm_i64x2_make(int64_t(p64[p0]), int64_t(p64[p1]));
                    b01 = wasm_i64x2_make(int64_t(p64[p0 + 1]), int64_t(p64[p1 + 1]));
                    a23 = wasm_i64x2_make(int64_t(p64[p2]), int64_t(p64[p3]));
                    b23 = wasm_i64x2_make(int64_t(p64[p2 + 1]), int64_t(p64[p3 + 1]));
                }
                v128_t v01 = wasm_u16x8_shr(
                    wasm_i16x8_add(wasm_i16x8_mul(wasm_v128_load(w0Ptr + o * 4), a01), wasm_i16x8_mul(wasm_v128_load(w1Ptr + o * 4), b01)), 8);
                v128_t v23 = wasm_u16x8_shr(
                    wasm_i16x8_add(wasm_i16x8_mul(wasm_v128_load(w0Ptr + (o + 2) * 4), a23), wasm_i16x8_mul(wasm_v128_load(w1Ptr + (o + 2) * 4), b23)),
                    8);

                wasm_v128_store(output + o * 4, wasm_u8x16_narrow_i16x8(v01, v23));
            }
        }
        else
        {
            while (o < outPixels)
            {
                int run = fullRun[o];
                if (run >= 8)
                {
                    int end = o + run;
                    int f = int(fPtr[o]);
                    for (; o + 4 <= end; o += 4, f += 4)
                        wasm_v128_store(output + o * 4, wasm_u8x16_narrow_i16x8(wasm_v128_load(p64 + f), wasm_v128_load(p64 + f + 2)));
                    for (; o < end; o++, f++)
                    {
                        v128_t v = wasm_v128_load64_zero(p64 + f);
                        wasm_v128_store32_lane(output + o * 4, wasm_u8x16_narrow_i16x8(v, v), 0);
                    }
                    continue;
                }
                if (o + 4 <= outPixels)
                {
                    uint32_t p0 = fPtr[o], p1 = fPtr[o + 1], p2 = fPtr[o + 2], p3 = fPtr[o + 3];
                    v128_t a01 = wasm_i64x2_make(int64_t(p64[p0]), int64_t(p64[p1]));
                    v128_t b01 = wasm_i64x2_make(int64_t(p64[p0 + 1]), int64_t(p64[p1 + 1]));
                    v128_t v01 = wasm_u16x8_shr(
                        wasm_i16x8_add(wasm_i16x8_mul(wasm_v128_load(w0Ptr + o * 4), a01), wasm_i16x8_mul(wasm_v128_load(w1Ptr + o * 4), b01)), 8);

                    v128_t a23 = wasm_i64x2_make(int64_t(p64[p2]), int64_t(p64[p3]));
                    v128_t b23 = wasm_i64x2_make(int64_t(p64[p2 + 1]), int64_t(p64[p3 + 1]));
                    v128_t v23 = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_v128_load(w0Ptr + (o + 2) * 4), a23),
                                                               wasm_i16x8_mul(wasm_v128_load(w1Ptr + (o + 2) * 4), b23)),
                                                8);

                    wasm_v128_store(output + o * 4, wasm_u8x16_narrow_i16x8(v01, v23));
                    o += 4;
                    continue;
                }
                break;
            }
        }
        for (; o < outPixels; o++)
        {
            v128_t a = wasm_v128_load64_zero(p64 + fPtr[o]);
            v128_t b = wasm_v128_load64_zero(p64 + sPtr[o]);
            v128_t w0 = wasm_v128_load64_zero(w0Ptr + o * 4);
            v128_t w1 = wasm_v128_load64_zero(w1Ptr + o * 4);
            v128_t v = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(w0, a), wasm_i16x8_mul(w1, b)), 8);
            wasm_v128_store32_lane(output + o * 4, wasm_u8x16_narrow_i16x8(v, v), 0);
        }
        return;
    }
    int o = 0;
    for (; o + 4 <= outPixels; o += 4)
    {
        v128_t a01 = wasm_i64x2_make(int64_t(p64[fPtr[o]]), int64_t(p64[fPtr[o + 1]]));
        v128_t b01 = wasm_i64x2_make(int64_t(p64[sPtr[o]]), int64_t(p64[sPtr[o + 1]]));
        v128_t v01 = wasm_u16x8_shr(
            wasm_i16x8_add(wasm_i16x8_mul(wasm_v128_load(w0Ptr + o * 4), a01), wasm_i16x8_mul(wasm_v128_load(w1Ptr + o * 4), b01)), 8);

        v128_t a23 = wasm_i64x2_make(int64_t(p64[fPtr[o + 2]]), int64_t(p64[fPtr[o + 3]]));
        v128_t b23 = wasm_i64x2_make(int64_t(p64[sPtr[o + 2]]), int64_t(p64[sPtr[o + 3]]));
        v128_t v23 = wasm_u16x8_shr(
            wasm_i16x8_add(wasm_i16x8_mul(wasm_v128_load(w0Ptr + (o + 2) * 4), a23), wasm_i16x8_mul(wasm_v128_load(w1Ptr + (o + 2) * 4), b23)), 8);

        v01 = wasm_u16x8_shr(wasm_i16x8_mul(v01, vRw), 8);
        v23 = wasm_u16x8_shr(wasm_i16x8_mul(v23, vRw), 8);
        wasm_v128_store(output + o * 4, wasm_u8x16_narrow_i16x8(v01, v23));
    }
    for (; o < outPixels; o++)
    {
        v128_t a = wasm_v128_load64_zero(p64 + fPtr[o]);
        v128_t b = wasm_v128_load64_zero(p64 + sPtr[o]);
        v128_t w0 = wasm_v128_load64_zero(w0Ptr + o * 4);
        v128_t w1 = wasm_v128_load64_zero(w1Ptr + o * 4);
        v128_t v = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(w0, a), wasm_i16x8_mul(w1, b)), 8);
        v = wasm_u16x8_shr(wasm_i16x8_mul(v, vRw), 8);
        wasm_v128_store32_lane(output + o * 4, wasm_u8x16_narrow_i16x8(v, v), 0);
    }
}
#endif

/// A destination row by the vectors; false where they cannot (no vectors, or columns they do not take).
bool Enlarge32RowFast(Simd::Level level, const Enlarge32Columns& c, const Enlarge32RowWork& row, const uint32_t* upper, const uint32_t* lower,
                      uint16_t* p, int sourcePixels, uint32_t* output, int outPixels)
{
    if (!c.Valid || level == Simd::Level::Plain)
        return false;
    bool two = row.Kind == Enlarge32Row::Two || row.Kind == Enlarge32Row::WholeTwo;
    bool weighted = row.Kind == Enlarge32Row::Single;
#ifdef OPENSHIINA_AVX2
    if (level == Simd::Level::Avx2)
    {
        Enlarge32RowAvx2(c, upper, lower, two, weighted, row.Upper, row.Lower, row.Weight, p, sourcePixels, output, outPixels);
        return true;
    }
#endif
#if defined(__wasm_simd128__)
    Enlarge32RowWasmSimd(c, reinterpret_cast<const uint8_t*>(upper), reinterpret_cast<const uint8_t*>(lower), two, weighted, row.Upper, row.Lower,
                         row.Weight, reinterpret_cast<uint64_t*>(p), sourcePixels, reinterpret_cast<uint8_t*>(output), outPixels);
    return true;
#elif defined(OPENSHIINA_VECTORS)
    Enlarge32RowVectors<16>(c, upper, lower, two, weighted, row.Upper, row.Lower, row.Weight, p, sourcePixels, output, outPixels);
    return true;
#else
    return false;
#endif
}

struct Enlarge32Scratch
{
    Enlarge32Table Table;
    std::vector<Enlarge32RowWork> Rows;
    std::vector<Enlarge32Step> Steps;
    Enlarge32Columns ColumnsOne, ColumnsTwo;
};

thread_local Enlarge32Scratch t_enlargeScratch;
thread_local std::vector<uint64_t> t_enlargeLanes;
thread_local openshiina::Bytes t_enlargeSpare0, t_enlargeSpare1;
} // namespace

bool ScnVm::Enlarge32(int dst, int dstPitch, int dl, int dt, int dr, int db, int src, int srcPitch, int sl, int st, int sr, int sb)
{
    int dW = dr - dl, dH = db - dt, sW = sr - sl, sH = sb - st;
    if (dW == 0 || dH == 0 || sW == 0 || sH == 0)
        return true;
    if (dW < 0 || dH < 0 || sW < 0 || sH < 0 || dl < 0 || dt < 0 || sl < 0 || st < 0)
        return false;
#ifdef OPENSHIINA_PORTABLE_MEMORY
    static constexpr int kEnlargeWatchSlots[3][2] = {{6, 7}, {8, 9}, {10, 11}};
    for (int k = 0; k < 3; k++)
    {
        auto& m = m_enlarge32Memo[k];
        if (!m.Has || !m_memory->IsWatchValid(kEnlargeWatchSlots[k][0]))
            continue;
        if (m.Src == src && m.SrcPitch == srcPitch && m.Sl == sl && m.St == st && m.Sr == sr && m.Sb == sb
            && (m.Dr - m.Dl) == dW && (m.Db - m.Dt) == dH
            && (m.Dl & 15) == (dl & 15) && (m.Dt & 15) == (dt & 15) && (m.Dr & 15) == (dr & 15) && (m.Db & 15) == (db & 15))
        {
            if (m_memory->IsWatchValid(kEnlargeWatchSlots[k][1]) && m.Dst == dst && m.DstPitch == dstPitch && m.Dl == dl && m.Dt == dt)
                return true;
            if (!m.Output.empty() && m.OutRows > 0 && m.OutRowBytes > 0 && dstPitch > 0)
            {
                int dstStart = dst + (dt >> 4) * dstPitch + (dl >> 4) * 4;
                int64_t totalDst = int64_t(m.OutRows - 1) * dstPitch + m.OutRowBytes;
                uint64_t dStart = uint32_t(dstStart), dEnd = dStart + uint64_t(totalDst);
                if (totalDst > 0 && dEnd <= uint64_t(ScnAddressSpace::Size))
                {
                    EnsureRows(dstStart, dstPitch, m.OutRows, m.OutRowBytes);
                    if (uint8_t* base = m_memory->TryBlockMutable(uint32_t(dstStart), totalDst))
                    {
                        for (int r = 0; r < m.OutRows; r++)
                            std::memcpy(base + int64_t(r) * dstPitch, m.Output.data() + size_t(r) * size_t(m.OutRowBytes), size_t(m.OutRowBytes));
                    }
                    else
                    {
                        for (int r = 0; r < m.OutRows; r++)
                            WriteBytes(dstStart + r * dstPitch, m.Output.data() + size_t(r) * size_t(m.OutRowBytes), m.OutRowBytes);
                    }
                    m_memory->SetWatch(kEnlargeWatchSlots[k][1], dStart, dEnd);
                    m.Dst = dst;
                    m.DstPitch = dstPitch;
                    m.Dl = dl;
                    m.Dt = dt;
                    m.Dr = dr;
                    m.Db = db;
                    return true;
                }
            }
        }
    }
#endif
    int wholeColumns = (dr >> 4) - ((dl + 15) >> 4), wholeRows = (db >> 4) - ((dt + 15) >> 4);
    if (wholeColumns <= 0 || wholeRows <= 0 || wholeColumns > 0x10000 || wholeRows > 0x10000)
        return false;
    uint32_t left = uint32_t(16 - (dl & 15)), right = uint32_t(dr & 15), top = uint32_t(16 - (dt & 15)), bottom = uint32_t(db & 15);
    int start = int(uint32_t((16 - (sl & 15)) * dW) >> 4);
    bool hasLeft = (left & 15) != 0, hasRight = (right & 15) != 0;

    // The column table, made as the x86 code makes it (reusing scratch vectors to avoid per-call malloc churn)
    ScaleDivider columns(uint32_t(sW), 257);
    auto& scratch = t_enlargeScratch;
    Enlarge32Table& table = scratch.Table;
    table.Left.reset();
    table.LeftTwo = false;
    table.Middle.clear();
    table.Right.reset();
    table.RightTwo = false;
    table.Start = start;
    table.DW = dW;
    table.SW = sW;
    table.WholeColumns = wholeColumns;
    int ebp = start;
    if (hasLeft)
    {
        uint32_t covered = uint32_t(left * uint32_t(sW)) >> 4;
        if (uint32_t(ebp) >= covered)
        {
            table.Left = Enlarge32Column{Lanes0x101 | uint64_t(((257 * left) >> 4) & 0xFFFF) << 48, 0, int(covered)};
            ebp -= int(covered);
            if (ebp == 0)
                ebp = dW;
        }
        else
        {
            table.LeftTwo = true;
            if (covered == 0)
                return false;
            uint64_t w1 = PartWeight(covered - uint32_t(ebp), covered, left);
            uint64_t w0 = PartWeight(uint32_t(ebp), covered, left);
            ebp = ebp + dW - int(covered);
            table.Left = Enlarge32Column{w0, w1, ebp};
        }
    }
    for (int c = 0; c < wholeColumns; c++)
    {
        if (ebp >= sW)
        {
            ebp -= sW;
            if (ebp == 0)
                ebp = dW;
            continue;
        }
        table.Middle.push_back({Broadcast(columns.Divide(uint32_t(ebp))), Broadcast(columns.Divide(uint32_t(sW - ebp))), 0});
        ebp += dW - sW;
    }
    if (hasRight)
    {
        uint32_t covered = uint32_t(right * uint32_t(sW)) >> 4;
        if (uint32_t(ebp) >= covered)
            table.Right = Enlarge32Column{Lanes0x101 | uint64_t(((257 * right) >> 4) & 0xFFFF) << 48, 0, 0};
        else
        {
            table.RightTwo = true;
            if (covered == 0)
                return false;
            table.Right = Enlarge32Column{PartWeight(uint32_t(ebp), covered, right), PartWeight(covered - uint32_t(ebp), covered, right), 0};
        }
    }

    // The rows, made as the x86 code goes down the picture
    ScaleDivider rowsDivider(uint32_t(sH), 257);
    auto& rows = scratch.Rows;
    rows.clear();
    int srcRow = src + (st >> 4) * srcPitch + (sl >> 4) * 4;
    int dstRow = dst + (dt >> 4) * dstPitch + (dl >> 4) * 4;
    int acc = int(uint32_t((16 - (st & 15)) * dH) >> 4);
    auto partRow = [&](uint32_t part, bool last) {
        uint32_t covered = uint32_t(part * uint32_t(sH)) >> 4;
        if (uint32_t(acc) >= covered)
        {
            rows.push_back({Enlarge32Row::Single, srcRow, Lanes0x101 | uint64_t(((257 * part) >> 4) & 0xFFFF) << 48, 0, 0, dstRow});
            if (!last)
            {
                acc -= int(covered);
                if (acc == 0)
                {
                    acc = dH;
                    srcRow += srcPitch;
                }
            }
        }
        else
        {
            if (covered == 0)
                return false;
            rows.push_back({Enlarge32Row::Two, srcRow, 0, PartWeight(uint32_t(acc), covered, part), PartWeight(covered - uint32_t(acc), covered, part),
                            dstRow});
            if (!last)
            {
                srcRow += srcPitch;
                acc = acc + dH - int(covered);
            }
        }
        dstRow += dstPitch;
        return true;
    };
    if ((top & 15) != 0 && !partRow(top, false))
        return false;
    for (int r = 0; r < wholeRows; r++)
    {
        if (acc >= sH)
        {
            acc -= sH;
            rows.push_back({Enlarge32Row::WholeSingle, srcRow, 0, 0, 0, dstRow});
            if (acc == 0)
            {
                srcRow += srcPitch;
                acc = dH;
            }
        }
        else
        {
            rows.push_back({Enlarge32Row::WholeTwo, srcRow, 0, Broadcast(rowsDivider.Divide(uint32_t(acc))),
                            Broadcast(rowsDivider.Divide(uint32_t(sH - acc))), dstRow});
            srcRow += srcPitch;
            acc += dH - sH;
        }
        dstRow += dstPitch;
    }
    if ((bottom & 15) != 0 && !partRow(bottom, true))
        return false;

    // The source pixels a row reads (and one more, as the walk reads the next of a pair), and the
    // destination pixels it writes. The pixels are worked on as dwords: the rows are copied in and
    // out (unaligned in script memory)
    int sourcePixels = (sW >> 4) + 8;
    int outPixels = (hasLeft ? 1 : 0) + wholeColumns + (hasRight ? 1 : 0);
    // The vectors' columns for each kind of row (else the walk); OPENSHIINA_VERIFY_VECTORS=1 runs the
    // walk too and tells when they differ (the walk's bytes kept)
    auto level = Simd::Best();
    auto& columnsOne = scratch.ColumnsOne;
    auto& columnsTwo = scratch.ColumnsTwo;
    bool distinctColumnsTwo = table.Left && !table.LeftTwo;
    columnsOne.Valid = false;
    columnsTwo.Valid = false;
    if (level != Simd::Level::Plain)
    {
        MakeColumnsInto(table, false, outPixels, sourcePixels, columnsOne, scratch.Steps);
        if (distinctColumnsTwo)
            MakeColumnsInto(table, true, outPixels, sourcePixels, columnsTwo, scratch.Steps);
    }
    const Enlarge32Columns& colsTwoRef = distinctColumnsTwo ? columnsTwo : columnsOne;
    static const bool verify = [] {
        const char* v = std::getenv("OPENSHIINA_VERIFY_VECTORS");
        return v && std::string(v) == "1";
    }();
    int padSource = (sourcePixels + Enlarge32Pad - 1) / Enlarge32Pad * Enlarge32Pad;
    int padOut = (outPixels + Enlarge32Pad - 1) / Enlarge32Pad * Enlarge32Pad;
    // The rows on all cores where no row reads what another writes
    int64_t srcFrom = 0, srcTo = 0, dstFrom = 0, dstTo = 0;
    if (!rows.empty())
    {
        auto [minS, maxS] = std::minmax_element(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.Source < b.Source; });
        auto [minT, maxT] = std::minmax_element(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.Target < b.Target; });
        srcFrom = minS->Source;
        srcTo = maxS->Source + int64_t(srcPitch) + sourcePixels * int64_t(4);
        dstFrom = minT->Target;
        dstTo = maxT->Target + outPixels * int64_t(4);
    }
    bool apart = srcTo <= dstFrom || dstTo <= srcFrom;
    auto runRows = [&](int from, int to) {
#if defined(__wasm_simd128__)
        if (!verify && apart && level != Simd::Level::Plain && columnsOne.Valid && colsTwoRef.Valid)
        {
            if (t_enlargeLanes.size() < size_t(padSource) + 4)
                t_enlargeLanes.resize(size_t(padSource) + 4);
            uint64_t* p64 = t_enlargeLanes.data();
            const int srcRowBytes = sourcePixels * 4;
            const int outRowBytes = outPixels * 4;
            int prevSingleSrc = -1;
            const uint8_t* prevSingleDst = nullptr;
            for (size_t r = size_t(from); r < size_t(to); r++)
            {
                const auto& row = rows[r];
                uint8_t* dstPtr = Bytes(row.Target, outRowBytes);
                if (row.Kind == Enlarge32Row::WholeSingle && prevSingleDst && row.Source == prevSingleSrc)
                {
                    std::memcpy(dstPtr, prevSingleDst, size_t(outRowBytes));
                    continue;
                }
                bool twoRows = row.Kind == Enlarge32Row::Two || row.Kind == Enlarge32Row::WholeTwo;
                const uint8_t* uPtr = ReadView(row.Source, srcRowBytes, t_enlargeSpare0);
                const uint8_t* lPtr = twoRows ? ReadView(row.Source + srcPitch, srcRowBytes, t_enlargeSpare1) : nullptr;
                Enlarge32RowWasmSimd(twoRows ? colsTwoRef : columnsOne, uPtr, lPtr, twoRows, row.Kind == Enlarge32Row::Single, row.Upper, row.Lower,
                                     row.Weight, p64, sourcePixels, dstPtr, outPixels);
                if (row.Kind == Enlarge32Row::WholeSingle)
                {
                    prevSingleSrc = row.Source;
                    prevSingleDst = dstPtr;
                }
            }
            return;
        }
#endif
        std::vector<uint32_t> upper(static_cast<size_t>(padSource)), lower(static_cast<size_t>(padSource)), output(static_cast<size_t>(padOut)),
            check;
        std::vector<uint16_t> lanes(static_cast<size_t>(padSource + 4) * 4, 0);
        for (size_t r = size_t(from); r < size_t(to); r++)
        {
            const auto& row = rows[r];
            bool twoRows = row.Kind == Enlarge32Row::Two || row.Kind == Enlarge32Row::WholeTwo;
            ReadBytes(row.Source, reinterpret_cast<uint8_t*>(upper.data()), sourcePixels * 4);
            if (twoRows)
                ReadBytes(row.Source + srcPitch, reinterpret_cast<uint8_t*>(lower.data()), sourcePixels * 4);
            if (!Enlarge32RowFast(level, twoRows ? colsTwoRef : columnsOne, row, upper.data(), lower.data(), lanes.data(), padSource, output.data(),
                                  padOut))
                Enlarge32Walk(table, row, upper.data(), lower.data(), output.data());
            else if (verify)
            {
                check.assign(output.size(), 0);
                Enlarge32Walk(table, row, upper.data(), lower.data(), check.data());
                if (std::memcmp(check.data(), output.data(), size_t(outPixels) * 4) != 0)
                {
                    static std::atomic<int> told{0};
                    if (told++ < 5)
                        std::printf("  [vectors] enlarge32 (%s) differs from the walk: row %zu of %zu, %d pixels\n", Simd::Name(level), r, rows.size(),
                                    outPixels);
                    output.swap(check);
                }
            }
            WriteBytes(row.Target, reinterpret_cast<const uint8_t*>(output.data()), outPixels * 4);
        }
    };
    constexpr const char* Routine = "enlarge32";
    if (apart && srcPitch > 0 && dstPitch > 0 && !rows.empty() && UseGpu(Routine, int64_t(rows.size()) * outPixels))
    {
        // Each destination pixel on its own: the columns' steps (the same for the rows of each kind,
        // but for the source pixel after a partly covered first column), the rows' source rows and weights
        std::vector<Enlarge32Step> one, two;
        Enlarge32Steps(table, false, one);
        Enlarge32Steps(table, true, two);
        bool same = one.size() == size_t(outPixels) && two.size() == one.size();
        auto low = [](uint64_t v) { return uint32_t(v); };
        auto high = [](uint64_t v) { return uint32_t(v >> 32); };
        std::vector<std::array<uint32_t, 8>> columnEntries, rowEntries;
        int width = 0, lines = 0;
        for (size_t o = 0; same && o < one.size(); o++)
        {
            const auto& a = one[o];
            const auto& b = two[o];
            same = a.What == b.What && a.Next == b.Next && a.W0 == b.W0 && a.W1 == b.W1;
            width = std::max({width, a.Cur + 1, b.Cur + 1, a.What == Enlarge32Step::Mixed ? a.Next + 1 : 0});
            columnEntries.push_back({a.What, uint32_t(a.Cur), uint32_t(b.Cur), uint32_t(a.Next), low(a.W0), high(a.W0), low(a.W1), high(a.W1)});
        }
        for (size_t r = 0; same && r < rows.size(); r++)
        {
            const auto& row = rows[r];
            int line = (row.Source - rows[0].Source) / srcPitch;
            bool twoRows = row.Kind == Enlarge32Row::Two || row.Kind == Enlarge32Row::WholeTwo;
            same = line * srcPitch == row.Source - rows[0].Source && row.Target == rows[0].Target + int(r) * dstPitch;
            lines = std::max(lines, line + (twoRows ? 2 : 1));
            uint64_t a = twoRows ? row.Upper : row.Weight;
            rowEntries.push_back({uint32_t(row.Kind), uint32_t(line), low(a), high(a), low(row.Lower), high(row.Lower), 0, 0});
        }
        if (same && width <= sourcePixels)
        {
            if (!Enlarge32OnGpu(rowEntries, columnEntries, width, lines, rows[0].Source, srcPitch, rows[0].Target, dstPitch))
                GpuFailed(Routine);
            else if (!GpuCheck)
                return true;
        }
    }
    if (!rows.empty() && dstPitch > 0)
        EnsureRows(rows[0].Target, dstPitch, int(rows.size()), outPixels * 4);
    if (apart && srcPitch > 0 && dstPitch > 0)
        ParallelRows::For(int(rows.size()), int64_t(rows.size()) * outPixels, runRows);
    else
        runRows(0, int(rows.size()));
    GpuDone(Routine);
#ifdef OPENSHIINA_PORTABLE_MEMORY
    if (apart && !rows.empty() && srcFrom >= 0 && dstFrom >= 0 && srcTo > srcFrom && dstTo > dstFrom
        && uint64_t(srcTo) <= uint64_t(ScnAddressSpace::Size) && uint64_t(dstTo) <= uint64_t(ScnAddressSpace::Size))
    {
        static constexpr int kEnlargeWatchSlots[3][2] = {{6, 7}, {8, 9}, {10, 11}};
        int slot = -1;
        for (int k = 0; k < 3; k++)
            if (m_enlarge32Memo[k].Has && m_enlarge32Memo[k].Src == src)
            {
                slot = k;
                break;
            }
        if (slot < 0)
        {
            slot = m_enlarge32MemoNext;
            m_enlarge32MemoNext = (m_enlarge32MemoNext + 1) % 3;
        }
        m_memory->SetWatch(kEnlargeWatchSlots[slot][0], uint64_t(srcFrom), uint64_t(srcTo));
        m_memory->SetWatch(kEnlargeWatchSlots[slot][1], uint64_t(dstFrom), uint64_t(dstTo));
        auto& m = m_enlarge32Memo[slot];
        m.Has = true;
        m.Dst = dst;
        m.DstPitch = dstPitch;
        m.Dl = dl;
        m.Dt = dt;
        m.Dr = dr;
        m.Db = db;
        m.Src = src;
        m.SrcPitch = srcPitch;
        m.Sl = sl;
        m.St = st;
        m.Sr = sr;
        m.Sb = sb;
        const int outRows = int(rows.size());
        const int rowBytes = outPixels * 4;
        const size_t outTotal = size_t(outRows) * size_t(rowBytes);
        if (dstPitch > 0 && outRows > 0 && rowBytes > 0 && outTotal <= 12u * 1024u * 1024u)
        {
            m.OutRows = outRows;
            m.OutRowBytes = rowBytes;
            m.Output.resize(outTotal);
            int dstStart = rows[0].Target;
            int64_t spanLen = int64_t(outRows - 1) * dstPitch + rowBytes;
            if (const uint8_t* base = m_memory->TryBlock(uint32_t(dstStart), spanLen))
            {
                for (int r = 0; r < outRows; r++)
                    std::memcpy(m.Output.data() + size_t(r) * size_t(rowBytes), base + int64_t(r) * dstPitch, size_t(rowBytes));
            }
            else
            {
                for (int r = 0; r < outRows; r++)
                    ReadBytes(rows[size_t(r)].Target, m.Output.data() + size_t(r) * size_t(rowBytes), rowBytes);
            }
        }
        else
        {
            m.OutRows = 0;
            m.OutRowBytes = 0;
            m.Output.clear();
        }
    }
#endif
    return true;
}

} // namespace openshiina::scripting
