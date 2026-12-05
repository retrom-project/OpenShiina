// C# Scripting/ScnVm.Scale32Sse.cs: Bitch Nee-chan START C7C70 (Bitch Gakuen CA1E0, the same
// signature), written out: the SSE2 build of scale32 (ScnVm.Scale32.cpp), which a START that will
// not run without SSE2 takes for its zooms and for the picture behind its menus.
//
// The same plan as the MMX build: a table per destination row and per destination column (48-byte
// entries in the work buffers: flags, the count of whole source pixels, the weights of the partly
// covered first (0x80) and last (0x40) ones), then every destination pixel the sum of its source
// pixels times their weights. Here the weights and the sums are single floats:
//   - an axis's step is r = 2 * r0 - x * r0 * r0 with r0 = rcpps(x), x the source size (the
//     interpreter's rcpps is exact 1 / x); a partial weight is (float)v * r, the whole one
//     (float)d * r, d the destination size;
//   - a pixel's channels as floats, times (column weight * row weight), added up in the order of
//     the x86 code (rows in order, in a row the columns in order), then cvtps2dq (to nearest even),
//     packssdw, packuswb. Float sums depend on their order, so the order is kept (and each product
//     rounds before its sum: the build does not fuse them).
// What the x86 code does that a plain reading would not:
//   - rows 0xC0 with no whole row or one (two or three source rows) have their own loops, which go
//     across the rows column by column; in the three-row loop the partial last column weighs the
//     first source row with the middle row's weight and the middle row with the first's;
//   - the first destination column of an axis that starts and ends inside one source pixel (a
//     weight equal to the rest) sets 0x20 in the loop counter instead of the flags, so the column
//     table runs on for 32 more entries (when its bit 5 was clear) and the entry after the last
//     whole destination column is one of those instead of the partial one made for it;
//   - a partial first column after the first is not read from memory in the first and last source
//     rows (and in the two- and three-row loops) but taken from a register holding the previous
//     column's partial last one: the same pixel when the previous column has one (it always does in
//     the tables seen), else whatever the register held: those run as x86 code.
#include "scripting/ScnVm.h"
#include "scripting/ParallelRows.h"
#include "scripting/X86Ops.h"

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <cstring>
#include <format>
#include <string>

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#elif defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

namespace openshiina::scripting {

namespace {

struct SseScaleEntry
{
    int Flags;
    uint32_t Count;
    float First, Last;
};

/// Four float lanes (a pixel's channels): the SSE2 build's own instructions on a PC, NEON's that do
/// the same on the Switch (single floats, each product rounded before its sum, as mulps then
/// addps), else one lane after the other.
#if defined(__aarch64__)
struct F4
{
    float32x4_t V = vdupq_n_f32(0);

    F4& operator+=(const F4& o)
    {
        V = vaddq_f32(V, o.V);
        return *this;
    }
};

F4 operator*(const F4& a, float w) { return {vmulq_n_f32(a.V, w)}; }
#elif defined(_M_X64) || defined(__x86_64__)
struct F4
{
    __m128 V = _mm_setzero_ps();

    F4& operator+=(const F4& o)
    {
        V = _mm_add_ps(V, o.V);
        return *this;
    }
};

F4 operator*(const F4& a, float w) { return {_mm_mul_ps(a.V, _mm_set1_ps(w))}; }
#elif defined(__wasm_simd128__)
struct F4
{
    v128_t V = wasm_f32x4_const_splat(0.0f);

    F4& operator+=(const F4& o)
    {
        V = wasm_f32x4_add(V, o.V);
        return *this;
    }
};

inline F4 operator*(const F4& a, float w) { return {wasm_f32x4_mul(a.V, wasm_f32x4_splat(w))}; }
#else
struct F4
{
    float V[4] = {};

    F4& operator+=(const F4& o)
    {
        for (int k = 0; k < 4; k++)
            V[k] += o.V[k];
        return *this;
    }
};

F4 operator*(const F4& a, float w)
{
    F4 r;
    for (int k = 0; k < 4; k++)
        r.V[k] = a.V[k] * w;
    return r;
}
#endif

/// The step of an axis: rcpps(x) (exact here) refined once by Newton's method, as the x86 code does it.
float SseScaleStep(uint32_t size)
{
    float x = float(int(size));
    float r0 = 1 / x;
    float t = x * r0 * r0;
    return r0 + r0 - t;
}

/// The table of one axis (C7C70-C7ECE for rows, C7ECE-C80BE for columns) into table and how many
/// of its entries the copy uses; false when the x86 code would not end or would make counts of billions.
bool SseScaleTable(uint32_t s, uint32_t d, uint32_t sourceStart, uint32_t destinationStart, uint32_t destinationEnd, bool columns, float step,
                   std::vector<SseScaleEntry>& table, int& used)
{
    table.clear();
    used = 0;
    constexpr uint32_t MaxCount = 1 << 20;
    uint32_t esi = (sourceStart & 15) * d >> 4;
    uint32_t lead = (0 - destinationStart) & 15;
    uint32_t n = ((d - lead) >> 4) + (lead != 0 ? 1u : 0);
    if (n == 0 || n > 0x10000)
        return false;
    used = int(n);
    uint32_t loops = n;
    uint32_t ebx = 0, ecx = 0, eax = 0;
    int dl = 0;
    float first = 0, last = 0;
    auto weight = [step](uint32_t v) { return float(int(v)) * step; };

    if (lead == 0)
        goto General;
    ebx = lead * s >> 4;
    eax = (16 - (sourceStart & 15)) * d >> 4;
    if (ebx < eax)
        goto LastPart;
    if (ebx == eax)
    {
        if (esi == 0)
            goto WholeLoop;
        if (columns)
            loops |= 0x20;
        ebx = 0;
        goto FirstPart;
    }
    if (esi == 0)
        goto WholeLoop;
    if (ebx >= d)
        goto Rest;
    ebx -= eax;
    eax = d - esi;
    if (columns)
        dl |= 0x20;
    goto FirstPart;

General:
    ecx = 0;
    dl = 0;
    ebx = s;
    if (esi == 0)
        goto WholeTest;
Rest:
    eax = d;
    ebx += esi;
    ebx -= eax;
    eax -= esi;
FirstPart:
    first = weight(eax);
    dl |= 0x80;
    esi = 0;
WholeTest:
    if (ebx < d)
        goto LastTest;
WholeLoop:
    do
    {
        ebx -= d;
        if (++ecx > MaxCount)
            return false;
    }
    while (ebx >= d);
LastTest:
    if (ebx == 0)
        goto Store;
LastPart:
    last = weight(ebx);
    dl |= 0x40;
    esi += ebx;
Store:
    table.push_back({dl, ecx, first, last});
    if (table.size() > 0x10100)
        return false;
    if (--loops != 0)
        goto General;

    // A partial last destination pixel: an entry after the others
    eax = destinationEnd & 15;
    if (eax == 0)
        return true;
    used++;
    ebx = eax * s >> 4;
    ecx = 0;
    dl = 0;
    if (esi != 0)
    {
        eax = d - esi;
        if (eax >= ebx)
        {
            first = weight(ebx);
            ebx = 0;
        }
        else
        {
            first = weight(eax);
            ebx -= eax;
        }
        dl |= 0x80;
    }
    while (ebx >= d)
    {
        ebx -= d;
        if (++ecx > MaxCount)
            return false;
    }
    if (ebx != 0)
    {
        last = weight(ebx);
        dl |= 0x40;
    }
    table.push_back({dl, ecx, first, last});
    return true;
}

/// A pixel's four bytes as floats (movd, punpcklbw, punpcklwd, cvtdq2ps).
F4 Pixel(const uint8_t* line, int p)
{
    uint32_t bytes;
    std::memcpy(&bytes, line + p * 4, 4);
#if defined(__aarch64__)
    return {vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(bytes))))))};
#elif defined(_M_X64) || defined(__x86_64__)
    __m128i zero = _mm_setzero_si128();
    return {_mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(int(bytes)), zero), zero))};
#elif defined(__wasm_simd128__)
    (void)bytes;
    v128_t b = wasm_v128_load32_zero(line + p * 4);
    v128_t w = wasm_u16x8_extend_low_u8x16(b);
    v128_t d = wasm_u32x4_extend_low_u16x8(w);
    return {wasm_f32x4_convert_u32x4(d)};
#else
    F4 r;
    for (int k = 0; k < 4; k++)
        r.V[k] = float(uint8_t(bytes >> (8 * k)));
    return r;
#endif
}

#if !defined(_M_X64) && !defined(__x86_64__) && !defined(__wasm_simd128__)
/// f to the nearest integer, ties to even, as cvtps2dq: under 2^22 by adding and taking away
/// 1.5 * 2^23 (the float's last bit is then the units: the sum rounds as cvtps2dq does, in the
/// default rounding, which nothing here changes); nearbyint, slow (it heeds the rounding mode),
/// only for the rest
int RoundEven(float f)
{
    constexpr float Magic = 12582912.0f;
    if (f > -4194304.0f && f < 4194304.0f)
        return int((f + Magic) - Magic);
    return f >= -2147483648.0f && f < 2147483648.0f ? int(std::nearbyint(f)) : INT32_MIN;
}

/// A lane into its byte: cvtps2dq (to nearest even), packssdw, packuswb.
uint8_t StoreLane(float f) { return uint8_t(std::clamp(std::clamp(RoundEven(f), -32768, 32767), 0, 255)); }
#endif

void StorePixel(uint8_t* output, int c, const F4& v)
{
#if defined(__aarch64__)
    // fcvtns rounds to nearest even as cvtps2dq, but saturates where cvtps2dq gives 0x80000000:
    // a lane of 2^31 or more (none in the copies seen) goes the scalar way
    if (vmaxvq_f32(v.V) < 2147483648.0f)
    {
        int16x4_t words = vqmovn_s32(vcvtnq_s32_f32(v.V));
        uint32_t bytes = vget_lane_u32(vreinterpret_u32_u8(vqmovun_s16(vcombine_s16(words, words))), 0);
        std::memcpy(output + c * 4, &bytes, 4);
        return;
    }
    float lanes[4];
    vst1q_f32(lanes, v.V);
    for (int k = 0; k < 4; k++)
        output[c * 4 + k] = StoreLane(lanes[k]);
#elif defined(_M_X64) || defined(__x86_64__)
    __m128i words = _mm_packs_epi32(_mm_cvtps_epi32(v.V), _mm_setzero_si128());
    uint32_t bytes = uint32_t(_mm_cvtsi128_si32(_mm_packus_epi16(words, words)));
    std::memcpy(output + c * 4, &bytes, 4);
#elif defined(__wasm_simd128__)
    // Exact x86 cvtps2dq (round-to-nearest-even; >= 2^31 or NaN -> 0x80000000 -> 0) + packssdw + packuswb.
    v128_t ok = wasm_f32x4_lt(v.V, wasm_f32x4_const_splat(2147483648.0f));
    v128_t rounded = wasm_i32x4_trunc_sat_f32x4(wasm_f32x4_nearest(v.V));
    v128_t masked = wasm_v128_and(rounded, ok);
    v128_t words = wasm_i16x8_narrow_i32x4(masked, masked);
    v128_t bytes = wasm_u8x16_narrow_i16x8(words, words);
    wasm_v128_store32_lane(output + c * 4, bytes, 0);
#else
    for (int k = 0; k < 4; k++)
        output[c * 4 + k] = StoreLane(v.V[k]);
#endif
}

inline void StorePixels4Fast(uint8_t* output, int c, const F4& a0, const F4& a1, const F4& a2, const F4& a3)
{
#if defined(__wasm_simd128__)
    v128_t i0 = wasm_i32x4_trunc_sat_f32x4(wasm_f32x4_nearest(a0.V));
    v128_t i1 = wasm_i32x4_trunc_sat_f32x4(wasm_f32x4_nearest(a1.V));
    v128_t i2 = wasm_i32x4_trunc_sat_f32x4(wasm_f32x4_nearest(a2.V));
    v128_t i3 = wasm_i32x4_trunc_sat_f32x4(wasm_f32x4_nearest(a3.V));
    v128_t w01 = wasm_i16x8_narrow_i32x4(i0, i1);
    v128_t w23 = wasm_i16x8_narrow_i32x4(i2, i3);
    wasm_v128_store(output + c * 4, wasm_u8x16_narrow_i16x8(w01, w23));
#else
    StorePixel(output, c, a0);
    StorePixel(output, c + 1, a1);
    StorePixel(output, c + 2, a2);
    StorePixel(output, c + 3, a3);
#endif
}

/// A source row's pixels as floats, each once (the columns share them: a partly covered pixel is
/// the last of one column and the first of the next), four at a time where the vectors are.
void ConvertRow(const uint8_t* line, int count, F4* out)
{
    int p = 0;
#if defined(__aarch64__)
    for (; p + 4 <= count; p += 4)
    {
        uint8x16_t b = vld1q_u8(line + p * 4);
        uint16x8_t low = vmovl_u8(vget_low_u8(b)), high = vmovl_u8(vget_high_u8(b));
        out[p].V = vcvtq_f32_u32(vmovl_u16(vget_low_u16(low)));
        out[p + 1].V = vcvtq_f32_u32(vmovl_u16(vget_high_u16(low)));
        out[p + 2].V = vcvtq_f32_u32(vmovl_u16(vget_low_u16(high)));
        out[p + 3].V = vcvtq_f32_u32(vmovl_u16(vget_high_u16(high)));
    }
#elif defined(_M_X64) || defined(__x86_64__)
    __m128i zero = _mm_setzero_si128();
    for (; p + 4 <= count; p += 4)
    {
        __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(line + p * 4));
        __m128i low = _mm_unpacklo_epi8(b, zero), high = _mm_unpackhi_epi8(b, zero);
        out[p].V = _mm_cvtepi32_ps(_mm_unpacklo_epi16(low, zero));
        out[p + 1].V = _mm_cvtepi32_ps(_mm_unpackhi_epi16(low, zero));
        out[p + 2].V = _mm_cvtepi32_ps(_mm_unpacklo_epi16(high, zero));
        out[p + 3].V = _mm_cvtepi32_ps(_mm_unpackhi_epi16(high, zero));
    }
#elif defined(__wasm_simd128__)
    for (; p + 4 <= count; p += 4)
    {
        v128_t b = wasm_v128_load(line + p * 4);
        v128_t low = wasm_u16x8_extend_low_u8x16(b);
        v128_t high = wasm_u16x8_extend_high_u8x16(b);
        out[p].V = wasm_f32x4_convert_u32x4(wasm_u32x4_extend_low_u16x8(low));
        out[p + 1].V = wasm_f32x4_convert_u32x4(wasm_u32x4_extend_high_u16x8(low));
        out[p + 2].V = wasm_f32x4_convert_u32x4(wasm_u32x4_extend_low_u16x8(high));
        out[p + 3].V = wasm_f32x4_convert_u32x4(wasm_u32x4_extend_high_u16x8(high));
    }
#endif
    for (; p < count; p++)
        out[p] = Pixel(line, p);
}

/// One source row's part of a destination pixel: its first, whole and last columns.
F4 AddRow(F4 acc, const F4* line, int p, const SseScaleEntry& col, float wy, float wholeWeight)
{
    if ((col.Flags & 0x80) != 0)
        acc += line[p++] * (col.First * wy);
    for (uint32_t k = 0; k < col.Count; k++)
        acc += line[p++] * wholeWeight;
    if ((col.Flags & 0x40) != 0)
        acc += line[p] * (col.Last * wy);
    return acc;
}

struct SseScaleWork
{
    std::vector<SseScaleEntry> Rows, Columns;
    std::vector<int> ColX, RowY, SimpleRun;
#if defined(__wasm_simd128__)
    std::vector<int> Simple1Run, SingleRun, Box2Run, Run01, ColXMid, ColXLast;
    std::vector<uint64_t> ColQ15First, ColQ15Mid, ColQ15Last;
#endif
};

// Each core's source rows as floats, the source row each place holds, and the destination row's rows
thread_local std::vector<F4> t_sseLines;
thread_local std::vector<int> t_sseHeld;
thread_local std::vector<const F4*> t_sseLine;
#if defined(__wasm_simd128__)
thread_local std::vector<uint64_t> t_sseVertQ15;
thread_local std::vector<uint16_t> t_sseVertSumU16;
#endif

thread_local SseScaleWork t_sseScale;

} // namespace

bool ScnVm::Scale32Sse(int dst, int dstPitch, int dl, int dt, int dr, int db, int src, int srcPitch, int sl, int st, int sr, int sb)
{
    uint32_t dw = uint32_t(dr - dl), dh = uint32_t(db - dt), sw = uint32_t(sr - sl), sh = uint32_t(sb - st);
    if (dw == 0 || dh == 0 || sw == 0 || sh == 0)
        return true;
    if (int(dw) < 0 || int(dh) < 0 || int(sw) < 0 || int(sh) < 0)
        return false;
#ifdef OPENSHIINA_PORTABLE_MEMORY
    static constexpr int kScaleWatchSlots[2][2] = {{0, 1}, {4, 5}};
    for (int k = 0; k < 2; k++)
    {
        auto& m = m_scaleSseMemo[k];
        if (!m.Has || !m_memory->IsWatchValid(kScaleWatchSlots[k][0]))
            continue;
        if (m.Src == src && m.SrcPitch == srcPitch && m.Sl == sl && m.St == st && m.Sr == sr && m.Sb == sb
            && (m.Dr - m.Dl) == int(dw) && (m.Db - m.Dt) == int(dh)
            && (m.Dl & 15) == (dl & 15) && (m.Dt & 15) == (dt & 15) && (m.Dr & 15) == (dr & 15) && (m.Db & 15) == (db & 15))
        {
            if (m_memory->IsWatchValid(kScaleWatchSlots[k][1]) && m.Dst == dst && m.DstPitch == dstPitch && m.Dl == dl && m.Dt == dt)
                return true;
            if (!m.Output.empty() && m.OutRows > 0 && m.OutRowBytes > 0 && dstPitch > 0)
            {
                int dstStart = dst + int(uint32_t(dt) >> 4) * dstPitch + int(uint32_t(dl) >> 4) * 4;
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
                    m_memory->SetWatch(kScaleWatchSlots[k][1], dStart, dEnd);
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
    float stepY = SseScaleStep(sh), stepX = SseScaleStep(sw);
    float wholeY = float(int(dh)) * stepY, wholeX = float(int(dw)) * stepX;
    float wholeXY = wholeX * wholeY;
    auto& work = t_sseScale;
    auto& rows = work.Rows;
    auto& cols = work.Columns;
    int nr, nc;
    if (!SseScaleTable(sh, dh, uint32_t(st), uint32_t(dt), uint32_t(db), false, stepY, rows, nr)
        || !SseScaleTable(sw, dw, uint32_t(sl), uint32_t(dl), uint32_t(dr), true, stepX, cols, nc))
        return false;

    // Each destination column's first source pixel; a partial first column after the first is
    // read from memory only when the previous column's partial last one is that pixel
    auto& colX = work.ColX;
    colX.resize(size_t(nc) + 1);
    int x = 0;
    for (int c = 0; c < nc; c++)
    {
        if (c > 0 && (cols[size_t(c)].Flags & 0x80) != 0 && (cols[size_t(c) - 1].Flags & 0x40) == 0)
            return false;
        colX[size_t(c)] = x;
        x += int(cols[size_t(c)].Count) + ((cols[size_t(c)].Flags & 0x80) != 0 ? 1 : 0);
    }
    int width = x + ((cols[size_t(nc) - 1].Flags & 0x40) != 0 ? 1 : 0);
    auto& rowY = work.RowY;
    rowY.resize(size_t(nr) + 1);
    int y = 0;
    for (int r = 0; r < nr; r++)
    {
        rowY[size_t(r)] = y;
        y += int(rows[size_t(r)].Count) + ((rows[size_t(r)].Flags & 0x80) != 0 ? 1 : 0);
    }
    int height = y + ((rows[size_t(nr) - 1].Flags & 0x40) != 0 ? 1 : 0);

    int srcX = src + int(uint32_t(st) >> 4) * srcPitch + int(uint32_t(sl) >> 4) * 4;
    int dstRow = dst + int(uint32_t(dt) >> 4) * dstPitch + int(uint32_t(dl) >> 4) * 4;
    // The pixels are written as they are made: a destination that shares bytes with the source
    // would change pixels still to be read
    int64_t srcEnd = srcX + int64_t(height - 1) * srcPitch + width * int64_t(4), dstEnd = dstRow + int64_t(nr - 1) * dstPitch + nc * int64_t(4);
    if (srcPitch <= 0 || dstPitch <= 0 || (srcX < dstEnd && dstRow < srcEnd))
        return false;

    constexpr const char* Routine = "scale32 (SSE2 build)";
    if (UseGpu(Routine, int64_t(nr) * nc))
    {
        auto entry = [](const SseScaleEntry& e, int from) {
            return std::array<uint32_t, 5>{uint32_t(e.Flags), e.Count, std::bit_cast<uint32_t>(e.First), std::bit_cast<uint32_t>(e.Last), uint32_t(from)};
        };
        using Entries = std::vector<std::array<uint32_t, 5>>;
        Entries rowEntries = Entries(size_t(nr)), columnEntries = Entries(size_t(nc));
        for (int r = 0; r < nr; r++)
            rowEntries[size_t(r)] = entry(rows[size_t(r)], rowY[size_t(r)]);
        for (int c = 0; c < nc; c++)
            columnEntries[size_t(c)] = entry(cols[size_t(c)], colX[size_t(c)]);
        if (!Scale32SseOnGpu(rowEntries, columnEntries, width, height, srcX, srcPitch, dstRow, dstPitch, wholeX, wholeY, wholeXY))
            GpuFailed(Routine);
        else if (!GpuCheck)
            return true;
    }
    // Precompute consecutive simple (0xC0, Count == 0) column runs and weight bounds for branchless SIMD paths.
    auto& simpleRun = work.SimpleRun;
    simpleRun.resize(size_t(nc));
    bool colWeightsSafe = true;
#if defined(__wasm_simd128__)
    bool colQ15Safe = true;
    auto& simple1Run = work.Simple1Run;
    auto& singleRun = work.SingleRun;
    auto& box2Run = work.Box2Run;
    auto& run01 = work.Run01;
    auto& colXMid = work.ColXMid;
    auto& colXLast = work.ColXLast;
    simple1Run.resize(size_t(nc));
    singleRun.resize(size_t(nc));
    box2Run.resize(size_t(nc));
    run01.resize(size_t(nc));
    colXMid.resize(size_t(nc));
    colXLast.resize(size_t(nc));
    const bool isHalfX = std::abs(wholeX - 0.5f) < 1e-4f;
    const bool isHalfY = std::abs(wholeY - 0.5f) < 1e-4f;
    auto& colQ15First = work.ColQ15First;
    auto& colQ15Mid = work.ColQ15Mid;
    auto& colQ15Last = work.ColQ15Last;
    colQ15First.resize(size_t(nc));
    colQ15Mid.resize(size_t(nc));
    colQ15Last.resize(size_t(nc));
    auto toQ15x4 = [](float w) -> uint64_t {
        uint16_t q = uint16_t(std::clamp(int(std::lround(w * 32768.0f)), 0, 32767));
        return uint64_t(q) * 0x0001000100010001ull;
    };
    const uint64_t wholeQ15x4 = toQ15x4(wholeX);
#endif
    for (int c = nc - 1; c >= 0; c--)
    {
        const auto& col = cols[size_t(c)];
#if defined(__wasm_simd128__)
        if (colQ15Safe)
        {
            const bool hf = (col.Flags & 0x80) != 0;
            const bool hl = (col.Flags & 0x40) != 0;
            float sumW = (hf ? col.First : 0.0f) + (col.Count != 0 ? float(col.Count) * wholeX : 0.0f) + (hl ? col.Last : 0.0f);
            bool ok = (!hf || (col.First >= 0.0f && col.First <= 1.001f))
                && (!hl || (col.Last >= 0.0f && col.Last <= 1.001f))
                && (col.Count == 0 || (wholeX >= 0.0f && wholeX <= 1.001f))
                && sumW <= 1.01f;
            if (!ok)
                colQ15Safe = false;
            else
            {
                colQ15First[size_t(c)] = hf ? toQ15x4(col.First) : 0ull;
                colQ15Last[size_t(c)] = hl ? toQ15x4(col.Last) : 0ull;
                int px = colX[size_t(c)];
                if (col.Flags == 0xC0 && col.Count == 1)
                {
                    colXMid[size_t(c)] = px + 1;
                    colXLast[size_t(c)] = px + 2;
                    colQ15Mid[size_t(c)] = wholeQ15x4;
                }
                else if (col.Flags == 0xC0 && col.Count == 0)
                {
                    colXMid[size_t(c)] = px;
                    colXLast[size_t(c)] = px + 1;
                    colQ15Mid[size_t(c)] = 0ull;
                }
                else
                {
                    colXMid[size_t(c)] = px;
                    colXLast[size_t(c)] = px;
                    colQ15Mid[size_t(c)] = 0ull;
                }
            }
        }
        bool ok01 = (col.Flags == 0xC0 && col.Count <= 1) || (col.Flags == 0x80 && col.Count == 0);
        run01[size_t(c)] = ok01 ? ((c + 1 < nc) ? run01[size_t(c) + 1] + 1 : 1) : 0;
        simple1Run[size_t(c)] = (col.Flags == 0xC0 && col.Count == 1) ? ((c + 1 < nc) ? simple1Run[size_t(c) + 1] + 1 : 1) : 0;
        singleRun[size_t(c)] = (col.Flags == 0x80 && col.Count == 0 && col.First >= 0.9999f && col.First <= 1.0001f)
            ? ((c + 1 < nc) ? singleRun[size_t(c) + 1] + 1 : 1)
            : 0;
        if (isHalfX && col.Flags == 0 && col.Count == 2)
            box2Run[size_t(c)] = (c + 1 < nc && colX[size_t(c) + 1] == colX[size_t(c)] + 2) ? box2Run[size_t(c) + 1] + 1 : 1;
        else
            box2Run[size_t(c)] = 0;
#endif
        if (col.Flags == 0xC0 && col.Count == 0)
        {
            simpleRun[size_t(c)] = (c + 1 < nc) ? simpleRun[size_t(c) + 1] + 1 : 1;
            if (!(col.First >= 0.0f && col.First <= 1024.0f && col.Last >= 0.0f && col.Last <= 1024.0f))
                colWeightsSafe = false;
        }
        else
            simpleRun[size_t(c)] = 0;
    }

    // Rows are independent: they run on several cores (the result does not depend on it)
    EnsureRows(dstRow, dstPitch, nr, nc * 4);
    ParallelRows::For(nr, int64_t(nr) * nc * 4, [&](int from, int to) {
        // The source rows as floats: up to SharedLines kept from one destination row to the next
        // (they share their boundary rows), each at a place of its own (source row % SharedLines)
        constexpr int SharedLines = 4;
        auto& converted = t_sseLines;
        auto& held = t_sseHeld;
        auto& line = t_sseLine;
        openshiina::Bytes srcSpare;
#if defined(__wasm_simd128__)
        openshiina::Bytes srcSpare1, srcSpare2;
        auto& vRow = t_sseVertQ15;
        auto& vSumU16 = t_sseVertSumU16;
#endif
        held.assign(SharedLines, -1);
        for (int r = from; r < to; r++)
        {
            const auto& row = rows[size_t(r)];
            uint8_t* output = Bytes(dstRow + r * dstPitch, nc * 4);
            int first = rowY[size_t(r)];
#if defined(__wasm_simd128__)
            // Generalized separable L1-resident Q15 i16x8 Wasm SIMD128 pass (2 pixels = 8 channels per op)
            // handling ALL upscaling, 1:1, and downscaling rows (any row.Flags, row.Count <= 255):
            // 16 KB L1d scratch row, single-cycle q15mulr_sat, zero f32 conversions.
            const bool rowHasFirst = (row.Flags & 0x80) != 0;
            const bool rowHasLast = (row.Flags & 0x40) != 0;
            // Fused 1-pass Wasm SIMD128 2x2 box downscale (zero temp row buffer, zero multiplies, zero gathers)
            if (isHalfY && isHalfX && row.Flags == 0 && row.Count == 2 && box2Run[0] == nc)
            {
                const uint8_t* s0 = ReadView(srcX + first * srcPitch, width * 4, srcSpare);
                const uint8_t* s1 = ReadView(srcX + (first + 1) * srcPitch, width * 4, srcSpare1);
                const v128_t kTwo = wasm_i16x8_const_splat(2);
                int p = colX[0] * 4;
                int c = 0;
                for (; c + 4 <= nc; c += 4, p += 32)
                {
                    v128_t a0 = wasm_v128_load(s0 + p);
                    v128_t b0 = wasm_v128_load(s1 + p);
                    v128_t v01 = wasm_i16x8_add(wasm_u16x8_extend_low_u8x16(a0), wasm_u16x8_extend_low_u8x16(b0));
                    v128_t v23 = wasm_i16x8_add(wasm_u16x8_extend_high_u8x16(a0), wasm_u16x8_extend_high_u8x16(b0));
                    v128_t out01 = wasm_u16x8_shr(
                        wasm_i16x8_add(wasm_i16x8_add(wasm_i64x2_shuffle(v01, v23, 0, 2), wasm_i64x2_shuffle(v01, v23, 1, 3)), kTwo), 2);

                    v128_t a1 = wasm_v128_load(s0 + p + 16);
                    v128_t b1 = wasm_v128_load(s1 + p + 16);
                    v128_t v45 = wasm_i16x8_add(wasm_u16x8_extend_low_u8x16(a1), wasm_u16x8_extend_low_u8x16(b1));
                    v128_t v67 = wasm_i16x8_add(wasm_u16x8_extend_high_u8x16(a1), wasm_u16x8_extend_high_u8x16(b1));
                    v128_t out23 = wasm_u16x8_shr(
                        wasm_i16x8_add(wasm_i16x8_add(wasm_i64x2_shuffle(v45, v67, 0, 2), wasm_i64x2_shuffle(v45, v67, 1, 3)), kTwo), 2);

                    wasm_v128_store(output + c * 4, wasm_u8x16_narrow_i16x8(out01, out23));
                }
                for (; c < nc; c++, p += 8)
                {
                    for (int ch = 0; ch < 4; ch++)
                        output[c * 4 + ch] = uint8_t((uint32_t(s0[p + ch]) + s0[p + 4 + ch] + s1[p + ch] + s1[p + 4 + ch] + 2u) >> 2);
                }
                continue;
            }
            const float rowSumW = (rowHasFirst ? row.First : 0.0f) + (row.Count != 0 ? float(row.Count) * wholeY : 0.0f)
                + (rowHasLast ? row.Last : 0.0f);
            const bool rowQ15Safe = colQ15Safe && row.Count <= 255
                && (!rowHasFirst || (row.First >= 0.0f && row.First <= 1.001f))
                && (row.Count == 0 || (wholeY >= 0.0f && wholeY <= 1.001f))
                && (!rowHasLast || (row.Last >= 0.0f && row.Last <= 1.001f))
                && rowSumW <= 1.01f;
            if (rowQ15Safe)
            {
                if (vRow.size() < size_t(width) + 4)
                    vRow.resize(size_t(width) + 4);
                uint64_t* vp = vRow.data();
                const int totalSrcRows = (rowHasFirst ? 1 : 0) + int(row.Count) + (rowHasLast ? 1 : 0);

                if (totalSrcRows == 0)
                {
                    std::memset(vp, 0, size_t(width) * sizeof(uint64_t));
                }
                else if (totalSrcRows == 1)
                {
                    const uint8_t* s0 = ReadView(srcX + first * srcPitch, width * 4, srcSpare);
                    const float w0 = rowHasFirst ? row.First : (rowHasLast ? row.Last : wholeY);
                    int x = 0;
                    if (w0 >= 0.9999f && w0 <= 1.0001f)
                    {
                        for (; x + 4 <= width; x += 4)
                        {
                            v128_t b0 = wasm_v128_load(s0 + x * 4);
                            wasm_v128_store(vp + x, wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(b0), 7));
                            wasm_v128_store(vp + x + 2, wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(b0), 7));
                        }
                        for (; x < width; x++)
                        {
                            v128_t p0 = wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(s0 + x * 4)), 7);
                            wasm_v128_store64_lane(vp + x, p0, 0);
                        }
                    }
                    else
                    {
                        v128_t vW0 = wasm_i16x8_splat(int16_t(std::clamp(int(std::lround(w0 * 32768.0f)), 0, 32767)));
                        for (; x + 4 <= width; x += 4)
                        {
                            v128_t b0 = wasm_v128_load(s0 + x * 4);
                            wasm_v128_store(vp + x, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(b0), 7), vW0));
                            wasm_v128_store(vp + x + 2, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(b0), 7), vW0));
                        }
                        for (; x < width; x++)
                        {
                            v128_t p0 = wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(s0 + x * 4)), 7);
                            wasm_v128_store64_lane(vp + x, wasm_i16x8_q15mulr_sat(p0, vW0), 0);
                        }
                    }
                }
                else if (rowHasFirst && row.Count == 0 && rowHasLast)
                {
                    const uint8_t* s0 = ReadView(srcX + first * srcPitch, width * 4, srcSpare);
                    const uint8_t* s1 = ReadView(srcX + (first + 1) * srcPitch, width * 4, srcSpare1);
                    v128_t vW0 = wasm_i16x8_splat(int16_t(std::clamp(int(std::lround(row.First * 32768.0f)), 0, 32767)));
                    v128_t vW1 = wasm_i16x8_splat(int16_t(std::clamp(int(std::lround(row.Last * 32768.0f)), 0, 32767)));
                    int x = 0;
                    for (; x + 4 <= width; x += 4)
                    {
                        v128_t b0 = wasm_v128_load(s0 + x * 4);
                        v128_t b1 = wasm_v128_load(s1 + x * 4);
                        v128_t lo0 = wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(b0), 7);
                        v128_t lo1 = wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(b1), 7);
                        v128_t hi0 = wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(b0), 7);
                        v128_t hi1 = wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(b1), 7);
                        wasm_v128_store(vp + x, wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(lo0, vW0), wasm_i16x8_q15mulr_sat(lo1, vW1)));
                        wasm_v128_store(vp + x + 2, wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(hi0, vW0), wasm_i16x8_q15mulr_sat(hi1, vW1)));
                    }
                    for (; x < width; x++)
                    {
                        v128_t p0 = wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(s0 + x * 4)), 7);
                        v128_t p1 = wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(s1 + x * 4)), 7);
                        wasm_v128_store64_lane(vp + x, wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(p0, vW0), wasm_i16x8_q15mulr_sat(p1, vW1)), 0);
                    }
                }
                else if (row.Count == 1)
                {
                    int ry = first;
                    const uint8_t* sF = rowHasFirst ? ReadView(srcX + (ry++) * srcPitch, width * 4, srcSpare) : nullptr;
                    const uint8_t* sM = ReadView(srcX + (ry++) * srcPitch, width * 4, srcSpare1);
                    const uint8_t* sL = rowHasLast ? ReadView(srcX + ry * srcPitch, width * 4, srcSpare2) : nullptr;
                    v128_t vWF = wasm_i16x8_splat(int16_t(std::clamp(int(std::lround(row.First * 32768.0f)), 0, 32767)));
                    v128_t vWM = wasm_i16x8_splat(int16_t(std::clamp(int(std::lround(wholeY * 32768.0f)), 0, 32767)));
                    v128_t vWL = wasm_i16x8_splat(int16_t(std::clamp(int(std::lround(row.Last * 32768.0f)), 0, 32767)));
                    int x = 0;
                    if (sF && sL)
                    {
                        for (; x + 4 <= width; x += 4)
                        {
                            v128_t bf = wasm_v128_load(sF + x * 4);
                            v128_t bm = wasm_v128_load(sM + x * 4);
                            v128_t bl = wasm_v128_load(sL + x * 4);
                            v128_t accLo = wasm_i16x8_add_sat(
                                wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(bf), 7), vWF),
                                                   wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(bm), 7), vWM)),
                                wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(bl), 7), vWL));
                            v128_t accHi = wasm_i16x8_add_sat(
                                wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(bf), 7), vWF),
                                                   wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(bm), 7), vWM)),
                                wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(bl), 7), vWL));
                            wasm_v128_store(vp + x, accLo);
                            wasm_v128_store(vp + x + 2, accHi);
                        }
                    }
                    else
                    {
                        for (; x + 4 <= width; x += 4)
                        {
                            v128_t bm = wasm_v128_load(sM + x * 4);
                            v128_t accLo = wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(bm), 7), vWM);
                            v128_t accHi = wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(bm), 7), vWM);
                            if (sF)
                            {
                                v128_t bf = wasm_v128_load(sF + x * 4);
                                accLo = wasm_i16x8_add_sat(accLo, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(bf), 7), vWF));
                                accHi = wasm_i16x8_add_sat(accHi, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(bf), 7), vWF));
                            }
                            if (sL)
                            {
                                v128_t bl = wasm_v128_load(sL + x * 4);
                                accLo = wasm_i16x8_add_sat(accLo, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(bl), 7), vWL));
                                accHi = wasm_i16x8_add_sat(accHi, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(bl), 7), vWL));
                            }
                            wasm_v128_store(vp + x, accLo);
                            wasm_v128_store(vp + x + 2, accHi);
                        }
                    }
                    for (; x < width; x++)
                    {
                        v128_t acc = wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(sM + x * 4)), 7), vWM);
                        if (sF)
                            acc = wasm_i16x8_add_sat(acc, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(sF + x * 4)), 7), vWF));
                        if (sL)
                            acc = wasm_i16x8_add_sat(acc, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(sL + x * 4)), 7), vWL));
                        wasm_v128_store64_lane(vp + x, acc, 0);
                    }
                }
                else
                {
                    // General multi-row downscale (row.Count >= 2, <= 255): accumulate whole rows in u16
                    // (max 255 * 255 = 65025 <= 65535), then multiply once by qWholeY in u32 -> Q7!
                    const size_t lanes16 = size_t(width) * 4;
                    if (vSumU16.size() < lanes16 + 16)
                        vSumU16.resize(lanes16 + 16);
                    uint16_t* sumPtr = vSumU16.data();
                    const int wholeStart = first + (rowHasFirst ? 1 : 0);
                    {
                        const uint8_t* s0 = ReadView(srcX + wholeStart * srcPitch, width * 4, srcSpare);
                        int x = 0;
                        for (; x + 4 <= width; x += 4)
                        {
                            v128_t b = wasm_v128_load(s0 + x * 4);
                            wasm_v128_store(sumPtr + x * 4, wasm_u16x8_extend_low_u8x16(b));
                            wasm_v128_store(sumPtr + x * 4 + 8, wasm_u16x8_extend_high_u8x16(b));
                        }
                        for (; x < width; x++)
                            for (int k = 0; k < 4; k++)
                                sumPtr[x * 4 + k] = s0[x * 4 + k];
                    }
                    for (uint32_t k = 1; k < row.Count; k++)
                    {
                        const uint8_t* sk = ReadView(srcX + (wholeStart + int(k)) * srcPitch, width * 4, srcSpare);
                        int x = 0;
                        for (; x + 4 <= width; x += 4)
                        {
                            v128_t b = wasm_v128_load(sk + x * 4);
                            wasm_v128_store(sumPtr + x * 4, wasm_i16x8_add(wasm_v128_load(sumPtr + x * 4), wasm_u16x8_extend_low_u8x16(b)));
                            wasm_v128_store(sumPtr + x * 4 + 8, wasm_i16x8_add(wasm_v128_load(sumPtr + x * 4 + 8), wasm_u16x8_extend_high_u8x16(b)));
                        }
                        for (; x < width; x++)
                            for (int ch = 0; ch < 4; ch++)
                                sumPtr[x * 4 + ch] = uint16_t(sumPtr[x * 4 + ch] + sk[x * 4 + ch]);
                    }
                    const uint16_t qWholeU16 = uint16_t(std::clamp(int(std::lround(wholeY * 32768.0f)), 0, 32768));
                    const v128_t vQWholeU16 = wasm_i16x8_splat(int16_t(qWholeU16));
                    const v128_t kRound8 = wasm_i32x4_const_splat(128);
                    const uint8_t* sF = rowHasFirst ? ReadView(srcX + first * srcPitch, width * 4, srcSpare) : nullptr;
                    const uint8_t* sL = rowHasLast ? ReadView(srcX + (wholeStart + int(row.Count)) * srcPitch, width * 4, srcSpare1) : nullptr;
                    v128_t vWF = wasm_i16x8_splat(int16_t(std::clamp(int(std::lround(row.First * 32768.0f)), 0, 32767)));
                    v128_t vWL = wasm_i16x8_splat(int16_t(std::clamp(int(std::lround(row.Last * 32768.0f)), 0, 32767)));
                    int x = 0;
                    for (; x + 4 <= width; x += 4)
                    {
                        v128_t su0 = wasm_v128_load(sumPtr + x * 4);
                        v128_t su1 = wasm_v128_load(sumPtr + x * 4 + 8);
                        v128_t p0 = wasm_u32x4_shr(wasm_i32x4_add(wasm_u32x4_extmul_low_u16x8(su0, vQWholeU16), kRound8), 8);
                        v128_t p1 = wasm_u32x4_shr(wasm_i32x4_add(wasm_u32x4_extmul_high_u16x8(su0, vQWholeU16), kRound8), 8);
                        v128_t p2 = wasm_u32x4_shr(wasm_i32x4_add(wasm_u32x4_extmul_low_u16x8(su1, vQWholeU16), kRound8), 8);
                        v128_t p3 = wasm_u32x4_shr(wasm_i32x4_add(wasm_u32x4_extmul_high_u16x8(su1, vQWholeU16), kRound8), 8);
                        v128_t accLo = wasm_i16x8_narrow_i32x4(p0, p1);
                        v128_t accHi = wasm_i16x8_narrow_i32x4(p2, p3);
                        if (sF)
                        {
                            v128_t bf = wasm_v128_load(sF + x * 4);
                            accLo = wasm_i16x8_add_sat(accLo, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(bf), 7), vWF));
                            accHi = wasm_i16x8_add_sat(accHi, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(bf), 7), vWF));
                        }
                        if (sL)
                        {
                            v128_t bl = wasm_v128_load(sL + x * 4);
                            accLo = wasm_i16x8_add_sat(accLo, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(bl), 7), vWL));
                            accHi = wasm_i16x8_add_sat(accHi, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_high_u8x16(bl), 7), vWL));
                        }
                        wasm_v128_store(vp + x, accLo);
                        wasm_v128_store(vp + x + 2, accHi);
                    }
                    for (; x < width; x++)
                    {
                        v128_t su = wasm_v128_load64_zero(sumPtr + x * 4);
                        v128_t p = wasm_u32x4_shr(wasm_i32x4_add(wasm_u32x4_extmul_low_u16x8(su, vQWholeU16), kRound8), 8);
                        v128_t acc = wasm_i16x8_narrow_i32x4(p, p);
                        if (sF)
                            acc = wasm_i16x8_add_sat(acc, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(sF + x * 4)), 7), vWF));
                        if (sL)
                            acc = wasm_i16x8_add_sat(acc, wasm_i16x8_q15mulr_sat(wasm_i16x8_shl(wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(sL + x * 4)), 7), vWL));
                        wasm_v128_store64_lane(vp + x, acc, 0);
                    }
                }

                const SseScaleEntry* colPtr = cols.data();
                const int* colXPtr = colX.data();
                const int* colXMidPtr = colXMid.data();
                const int* colXLastPtr = colXLast.data();
                const int* runPtr = simpleRun.data();
                const int* run1Ptr = simple1Run.data();
                const int* run01Ptr = run01.data();
                const int* sngPtr = singleRun.data();
                const uint64_t* qF = colQ15First.data();
                const uint64_t* qM = colQ15Mid.data();
                const uint64_t* qL = colQ15Last.data();
                const v128_t kRound = wasm_i16x8_const_splat(64);
                const v128_t vWholeQ15 = wasm_i16x8_splat(int16_t(std::clamp(int(std::lround(wholeX * 32768.0f)), 0, 32767)));
                for (int c = 0; c < nc;)
                {
                    int run = runPtr[c];
                    if (run >= 4)
                    {
                        int end = c + run;
                        for (; c + 4 <= end; c += 4)
                        {
                            int p0 = colXPtr[c], p3 = colXPtr[c + 3];
                            v128_t a01, b01, a23, b23;
                            if (p3 == p0 + 3)
                            {
                                // Near-1:1 contiguous fast path (3 vector loads instead of 8 scalar loads + 4 inserts)
                                a01 = wasm_v128_load(vp + p0);
                                a23 = wasm_v128_load(vp + p0 + 2);
                                v128_t v45 = wasm_v128_load(vp + p0 + 4);
                                b01 = wasm_i64x2_shuffle(a01, a23, 1, 2);
                                b23 = wasm_i64x2_shuffle(a23, v45, 1, 2);
                            }
                            else
                            {
                                int p1 = colXPtr[c + 1], p2 = colXPtr[c + 2];
                                a01 = wasm_i64x2_make(int64_t(vp[p0]), int64_t(vp[p1]));
                                b01 = wasm_i64x2_make(int64_t(vp[p0 + 1]), int64_t(vp[p1 + 1]));
                                a23 = wasm_i64x2_make(int64_t(vp[p2]), int64_t(vp[p3]));
                                b23 = wasm_i64x2_make(int64_t(vp[p2 + 1]), int64_t(vp[p3 + 1]));
                            }
                            v128_t wf01 = wasm_v128_load(qF + c);
                            v128_t wl01 = wasm_v128_load(qL + c);
                            v128_t h01 = wasm_u16x8_shr(
                                wasm_i16x8_add_sat(wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(a01, wf01), wasm_i16x8_q15mulr_sat(b01, wl01)), kRound), 7);

                            v128_t wf23 = wasm_v128_load(qF + c + 2);
                            v128_t wl23 = wasm_v128_load(qL + c + 2);
                            v128_t h23 = wasm_u16x8_shr(
                                wasm_i16x8_add_sat(wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(a23, wf23), wasm_i16x8_q15mulr_sat(b23, wl23)), kRound), 7);

                            wasm_v128_store(output + c * 4, wasm_u8x16_narrow_i16x8(h01, h23));
                        }
                        continue;
                    }
                    int run1 = run1Ptr[c];
                    if (run1 >= 4)
                    {
                        int end = c + run1;
                        for (; c + 4 <= end; c += 4)
                        {
                            int p0 = colXPtr[c], p1 = colXPtr[c + 1], p2 = colXPtr[c + 2], p3 = colXPtr[c + 3];
                            v128_t a01 = wasm_i64x2_make(int64_t(vp[p0]), int64_t(vp[p1]));
                            v128_t m01 = wasm_i64x2_make(int64_t(vp[p0 + 1]), int64_t(vp[p1 + 1]));
                            v128_t b01 = wasm_i64x2_make(int64_t(vp[p0 + 2]), int64_t(vp[p1 + 2]));
                            v128_t s01 = wasm_i16x8_add_sat(
                                wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(a01, wasm_v128_load(qF + c)), wasm_i16x8_q15mulr_sat(m01, vWholeQ15)),
                                wasm_i16x8_q15mulr_sat(b01, wasm_v128_load(qL + c)));
                            v128_t h01 = wasm_u16x8_shr(wasm_i16x8_add_sat(s01, kRound), 7);

                            v128_t a23 = wasm_i64x2_make(int64_t(vp[p2]), int64_t(vp[p3]));
                            v128_t m23 = wasm_i64x2_make(int64_t(vp[p2 + 1]), int64_t(vp[p3 + 1]));
                            v128_t b23 = wasm_i64x2_make(int64_t(vp[p2 + 2]), int64_t(vp[p3 + 2]));
                            v128_t s23 = wasm_i16x8_add_sat(
                                wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(a23, wasm_v128_load(qF + c + 2)), wasm_i16x8_q15mulr_sat(m23, vWholeQ15)),
                                wasm_i16x8_q15mulr_sat(b23, wasm_v128_load(qL + c + 2)));
                            v128_t h23 = wasm_u16x8_shr(wasm_i16x8_add_sat(s23, kRound), 7);

                            wasm_v128_store(output + c * 4, wasm_u8x16_narrow_i16x8(h01, h23));
                        }
                        continue;
                    }
                    int sng = sngPtr[c];
                    if (sng >= 4)
                    {
                        int end = c + sng;
                        for (; c + 4 <= end; c += 4)
                        {
                            v128_t a01 = wasm_i64x2_make(int64_t(vp[colXPtr[c]]), int64_t(vp[colXPtr[c + 1]]));
                            v128_t a23 = wasm_i64x2_make(int64_t(vp[colXPtr[c + 2]]), int64_t(vp[colXPtr[c + 3]]));
                            v128_t h01 = wasm_u16x8_shr(wasm_i16x8_add_sat(a01, kRound), 7);
                            v128_t h23 = wasm_u16x8_shr(wasm_i16x8_add_sat(a23, kRound), 7);
                            wasm_v128_store(output + c * 4, wasm_u8x16_narrow_i16x8(h01, h23));
                        }
                        continue;
                    }
                    int r01 = run01Ptr[c];
                    if (r01 >= 4)
                    {
                        // Unified 4-pixel 3-tap SIMD pass across alternating Count==0 / Count==1 downscale
                        // columns (e.g. 1.1x..1.9x zooms where run<4 and run1<4 previously fell back to 1px).
                        int end = c + r01;
                        for (; c + 4 <= end && runPtr[c] < 4 && run1Ptr[c] < 4 && sngPtr[c] < 4; c += 4)
                        {
                            v128_t a01 = wasm_i64x2_make(int64_t(vp[colXPtr[c]]), int64_t(vp[colXPtr[c + 1]]));
                            v128_t m01 = wasm_i64x2_make(int64_t(vp[colXMidPtr[c]]), int64_t(vp[colXMidPtr[c + 1]]));
                            v128_t b01 = wasm_i64x2_make(int64_t(vp[colXLastPtr[c]]), int64_t(vp[colXLastPtr[c + 1]]));
                            v128_t s01 = wasm_i16x8_add_sat(
                                wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(a01, wasm_v128_load(qF + c)),
                                                   wasm_i16x8_q15mulr_sat(m01, wasm_v128_load(qM + c))),
                                wasm_i16x8_q15mulr_sat(b01, wasm_v128_load(qL + c)));
                            v128_t h01 = wasm_u16x8_shr(wasm_i16x8_add_sat(s01, kRound), 7);

                            v128_t a23 = wasm_i64x2_make(int64_t(vp[colXPtr[c + 2]]), int64_t(vp[colXPtr[c + 3]]));
                            v128_t m23 = wasm_i64x2_make(int64_t(vp[colXMidPtr[c + 2]]), int64_t(vp[colXMidPtr[c + 3]]));
                            v128_t b23 = wasm_i64x2_make(int64_t(vp[colXLastPtr[c + 2]]), int64_t(vp[colXLastPtr[c + 3]]));
                            v128_t s23 = wasm_i16x8_add_sat(
                                wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(a23, wasm_v128_load(qF + c + 2)),
                                                   wasm_i16x8_q15mulr_sat(m23, wasm_v128_load(qM + c + 2))),
                                wasm_i16x8_q15mulr_sat(b23, wasm_v128_load(qL + c + 2)));
                            v128_t h23 = wasm_u16x8_shr(wasm_i16x8_add_sat(s23, kRound), 7);

                            wasm_v128_store(output + c * 4, wasm_u8x16_narrow_i16x8(h01, h23));
                        }
                        continue;
                    }
                    const auto& col = colPtr[c];
                    v128_t acc = wasm_i16x8_const_splat(0);
                    int p = colXPtr[c];
                    if ((col.Flags & 0x80) != 0)
                        acc = wasm_i16x8_add_sat(acc, wasm_i16x8_q15mulr_sat(wasm_v128_load64_zero(vp + p++), wasm_v128_load64_zero(qF + c)));
                    if (col.Count >= 2)
                    {
                        v128_t pairAcc = wasm_i16x8_const_splat(0);
                        uint32_t k = 0;
                        for (; k + 2 <= col.Count; k += 2, p += 2)
                            pairAcc = wasm_i16x8_add_sat(pairAcc, wasm_i16x8_q15mulr_sat(wasm_v128_load(vp + p), vWholeQ15));
                        acc = wasm_i16x8_add_sat(acc, wasm_i16x8_add_sat(pairAcc, wasm_i64x2_shuffle(pairAcc, pairAcc, 1, 1)));
                        if (k < col.Count)
                            acc = wasm_i16x8_add_sat(acc, wasm_i16x8_q15mulr_sat(wasm_v128_load64_zero(vp + p++), vWholeQ15));
                    }
                    else if (col.Count == 1)
                        acc = wasm_i16x8_add_sat(acc, wasm_i16x8_q15mulr_sat(wasm_v128_load64_zero(vp + p++), vWholeQ15));
                    if ((col.Flags & 0x40) != 0)
                        acc = wasm_i16x8_add_sat(acc, wasm_i16x8_q15mulr_sat(wasm_v128_load64_zero(vp + p), wasm_v128_load64_zero(qL + c)));
                    v128_t h = wasm_u16x8_shr(wasm_i16x8_add_sat(acc, kRound), 7);
                    wasm_v128_store32_lane(output + c * 4, wasm_u8x16_narrow_i16x8(h, h), 0);
                    c++;
                }
                continue;
            }
#endif
            // the destination row's source rows as floats
            int lines = ((row.Flags & 0x80) != 0 ? 1 : 0) + int(row.Count) + ((row.Flags & 0x40) != 0 ? 1 : 0);
            bool shared = lines <= SharedLines;
            size_t places = size_t(shared ? SharedLines : lines);
            if (converted.size() < places * size_t(width))
            {
                converted.resize(places * size_t(width));
                held.assign(SharedLines, -1);
            }
            line.resize(size_t(lines));
            for (int k = 0; k < lines; k++)
            {
                int y = first + k, place = shared ? y % SharedLines : k;
                F4* at = converted.data() + size_t(place) * size_t(width);
                if (!shared || held[size_t(place)] != y)
                {
                    ConvertRow(ReadView(srcX + y * srcPitch, width * 4, srcSpare), width, at);
                    if (shared)
                        held[size_t(place)] = y;
                }
                line[size_t(k)] = at;
            }
            if (!shared)
                held.assign(SharedLines, -1);
            if (row.Flags == 0xC0 && row.Count <= 1)
            {
                const F4* r0 = line[0];
                const F4* r1 = line[1];
                if (row.Count == 0)
                {
                    // Rows 0xC0 with no whole row: across the two rows, column by column
                    float w0 = row.First, w1 = row.Last;
                    float whole0 = wholeX * w0, whole1 = wholeX * w1;
                    bool fast4 = colWeightsSafe && w0 >= 0.0f && w0 <= 1024.0f && w1 >= 0.0f && w1 <= 1024.0f;
                    const SseScaleEntry* colPtr = cols.data();
                    const int* colXPtr = colX.data();
                    const int* runPtr = simpleRun.data();
                    for (int c = 0; c < nc;)
                    {
                        int run = runPtr[c];
                        if (run > 0)
                        {
                            int end = c + run;
                            if (fast4)
                            {
                                for (; c + 4 <= end; c += 4)
                                {
                                    int p0 = colXPtr[c], p1 = colXPtr[c + 1], p2 = colXPtr[c + 2], p3 = colXPtr[c + 3];
                                    float f0 = colPtr[c].First, l0 = colPtr[c].Last;
                                    float f1 = colPtr[c + 1].First, l1 = colPtr[c + 1].Last;
                                    float f2 = colPtr[c + 2].First, l2 = colPtr[c + 2].Last;
                                    float f3 = colPtr[c + 3].First, l3 = colPtr[c + 3].Last;

                                    F4 a0 = r0[p0] * (w0 * f0);
                                    a0 += r1[p0] * (f0 * w1);
                                    a0 += r0[p0 + 1] * (w0 * l0);
                                    a0 += r1[p0 + 1] * (l0 * w1);

                                    F4 a1 = r0[p1] * (w0 * f1);
                                    a1 += r1[p1] * (f1 * w1);
                                    a1 += r0[p1 + 1] * (w0 * l1);
                                    a1 += r1[p1 + 1] * (l1 * w1);

                                    F4 a2 = r0[p2] * (w0 * f2);
                                    a2 += r1[p2] * (f2 * w1);
                                    a2 += r0[p2 + 1] * (w0 * l2);
                                    a2 += r1[p2 + 1] * (l2 * w1);

                                    F4 a3 = r0[p3] * (w0 * f3);
                                    a3 += r1[p3] * (f3 * w1);
                                    a3 += r0[p3 + 1] * (w0 * l3);
                                    a3 += r1[p3 + 1] * (l3 * w1);

                                    StorePixels4Fast(output, c, a0, a1, a2, a3);
                                }
                            }
                            for (; c < end; c++)
                            {
                                int p = colXPtr[c];
                                float f = colPtr[c].First, l = colPtr[c].Last;
                                F4 acc = r0[p] * (w0 * f);
                                acc += r1[p] * (f * w1);
                                acc += r0[p + 1] * (w0 * l);
                                acc += r1[p + 1] * (l * w1);
                                StorePixel(output, c, acc);
                            }
                            continue;
                        }
                        const auto& col = colPtr[c];
                        F4 acc;
                        int p = colXPtr[c];
                        if ((col.Flags & 0x80) != 0)
                        {
                            acc += r0[p] * (w0 * col.First);
                            acc += r1[p] * (col.First * w1);
                            p++;
                        }
                        for (uint32_t k = 0; k < col.Count; k++, p++)
                        {
                            acc += r0[p] * whole0;
                            acc += r1[p] * whole1;
                        }
                        if ((col.Flags & 0x40) != 0)
                        {
                            acc += r0[p] * (w0 * col.Last);
                            acc += r1[p] * (col.Last * w1);
                        }
                        StorePixel(output, c, acc);
                        c++;
                    }
                }
                else
                {
                    // Rows 0xC0 with one whole row: across the three rows, column by column (the partial
                    // last column with the first two rows' weights swapped, as the x86 code has them)
                    const F4* r2 = line[2];
                    float w0 = row.First, w2 = row.Last;
                    float whole0 = wholeX * w0, whole1 = wholeXY, whole2 = wholeX * w2;
                    bool fast4 = colWeightsSafe && w0 >= 0.0f && w0 <= 1024.0f && wholeY >= 0.0f && wholeY <= 1024.0f && w2 >= 0.0f && w2 <= 1024.0f;
                    const SseScaleEntry* colPtr = cols.data();
                    const int* colXPtr = colX.data();
                    const int* runPtr = simpleRun.data();
                    for (int c = 0; c < nc;)
                    {
                        int run = runPtr[c];
                        if (run > 0)
                        {
                            int end = c + run;
                            if (fast4)
                            {
                                for (; c + 4 <= end; c += 4)
                                {
                                    int p0 = colXPtr[c], p1 = colXPtr[c + 1], p2 = colXPtr[c + 2], p3 = colXPtr[c + 3];
                                    float f0 = colPtr[c].First, l0 = colPtr[c].Last;
                                    float f1 = colPtr[c + 1].First, l1 = colPtr[c + 1].Last;
                                    float f2 = colPtr[c + 2].First, l2 = colPtr[c + 2].Last;
                                    float f3 = colPtr[c + 3].First, l3 = colPtr[c + 3].Last;

                                    F4 a0 = r0[p0] * (w0 * f0);
                                    a0 += r1[p0] * (wholeY * f0);
                                    a0 += r2[p0] * (f0 * w2);
                                    a0 += r0[p0 + 1] * (wholeY * l0);
                                    a0 += r1[p0 + 1] * (w0 * l0);
                                    a0 += r2[p0 + 1] * (l0 * w2);

                                    F4 a1 = r0[p1] * (w0 * f1);
                                    a1 += r1[p1] * (wholeY * f1);
                                    a1 += r2[p1] * (f1 * w2);
                                    a1 += r0[p1 + 1] * (wholeY * l1);
                                    a1 += r1[p1 + 1] * (w0 * l1);
                                    a1 += r2[p1 + 1] * (l1 * w2);

                                    F4 a2 = r0[p2] * (w0 * f2);
                                    a2 += r1[p2] * (wholeY * f2);
                                    a2 += r2[p2] * (f2 * w2);
                                    a2 += r0[p2 + 1] * (wholeY * l2);
                                    a2 += r1[p2 + 1] * (w0 * l2);
                                    a2 += r2[p2 + 1] * (l2 * w2);

                                    F4 a3 = r0[p3] * (w0 * f3);
                                    a3 += r1[p3] * (wholeY * f3);
                                    a3 += r2[p3] * (f3 * w2);
                                    a3 += r0[p3 + 1] * (wholeY * l3);
                                    a3 += r1[p3 + 1] * (w0 * l3);
                                    a3 += r2[p3 + 1] * (l3 * w2);

                                    StorePixels4Fast(output, c, a0, a1, a2, a3);
                                }
                            }
                            for (; c < end; c++)
                            {
                                int p = colXPtr[c];
                                float f = colPtr[c].First, l = colPtr[c].Last;
                                F4 acc = r0[p] * (w0 * f);
                                acc += r1[p] * (wholeY * f);
                                acc += r2[p] * (f * w2);
                                acc += r0[p + 1] * (wholeY * l);
                                acc += r1[p + 1] * (w0 * l);
                                acc += r2[p + 1] * (l * w2);
                                StorePixel(output, c, acc);
                            }
                            continue;
                        }
                        const auto& col = colPtr[c];
                        F4 acc;
                        int p = colXPtr[c];
                        if ((col.Flags & 0x80) != 0)
                        {
                            acc += r0[p] * (w0 * col.First);
                            acc += r1[p] * (wholeY * col.First);
                            acc += r2[p] * (col.First * w2);
                            p++;
                        }
                        for (uint32_t k = 0; k < col.Count; k++, p++)
                        {
                            acc += r0[p] * whole0;
                            acc += r1[p] * whole1;
                            acc += r2[p] * whole2;
                        }
                        if ((col.Flags & 0x40) != 0)
                        {
                            acc += r0[p] * (wholeY * col.Last);
                            acc += r1[p] * (w0 * col.Last);
                            acc += r2[p] * (col.Last * w2);
                        }
                        StorePixel(output, c, acc);
                        c++;
                    }
                }
                continue;
            }
            // The general loops: the source rows one after the other, in each the pixel's columns
            if (lines == 0)
            {
                for (int c = 0; c < nc; c++)
                    StorePixel(output, c, F4{});
                continue;
            }
            float wholeFirst = wholeX * row.First, wholeLast = wholeX * row.Last;
            for (int c = 0; c < nc; c++)
            {
                const auto& col = cols[size_t(c)];
                F4 acc;
                size_t at = 0;
                if ((row.Flags & 0x80) != 0)
                    acc = AddRow(acc, line[at++], colX[size_t(c)], col, row.First, wholeFirst);
                for (uint32_t k = 0; k < row.Count; k++)
                    acc = AddRow(acc, line[at++], colX[size_t(c)], col, wholeY, wholeXY);
                if ((row.Flags & 0x40) != 0)
                    acc = AddRow(acc, line[at], colX[size_t(c)], col, row.Last, wholeLast);
                StorePixel(output, c, acc);
            }
        }
    });
    GpuDone(Routine);
#ifdef OPENSHIINA_PORTABLE_MEMORY
    {
        uint64_t sStart = uint32_t(srcX), sEnd = sStart + uint64_t(std::max(0, height - 1)) * uint64_t(srcPitch) + uint64_t(width) * 4u;
        uint64_t dStart = uint32_t(dstRow), dEnd = dStart + uint64_t(std::max(0, nr - 1)) * uint64_t(dstPitch) + uint64_t(nc) * 4u;
        if (sEnd > sStart && sEnd <= uint64_t(ScnAddressSpace::Size) && dEnd > dStart && dEnd <= uint64_t(ScnAddressSpace::Size))
        {
            static constexpr int kScaleWatchSlots[2][2] = {{0, 1}, {4, 5}};
            int slot = -1;
            for (int k = 0; k < 2; k++)
                if (m_scaleSseMemo[k].Has && m_scaleSseMemo[k].Src == src)
                {
                    slot = k;
                    break;
                }
            if (slot < 0)
            {
                slot = m_scaleSseMemoNext;
                m_scaleSseMemoNext = (m_scaleSseMemoNext + 1) & 1;
            }
            m_memory->SetWatch(kScaleWatchSlots[slot][0], sStart, sEnd);
            m_memory->SetWatch(kScaleWatchSlots[slot][1], dStart, dEnd);
            auto& m = m_scaleSseMemo[slot];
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
            const int rowBytes = nc * 4;
            const size_t outTotal = size_t(nr) * size_t(rowBytes);
            if (nr > 0 && rowBytes > 0 && outTotal <= 12u * 1024u * 1024u)
            {
                m.OutRows = nr;
                m.OutRowBytes = rowBytes;
                m.Output.resize(outTotal);
                int64_t spanLen = int64_t(nr - 1) * dstPitch + rowBytes;
                if (const uint8_t* base = m_memory->TryBlock(uint32_t(dstRow), spanLen))
                {
                    for (int r = 0; r < nr; r++)
                        std::memcpy(m.Output.data() + size_t(r) * size_t(rowBytes), base + int64_t(r) * dstPitch, size_t(rowBytes));
                }
                else
                {
                    for (int r = 0; r < nr; r++)
                        ReadBytes(dstRow + r * dstPitch, m.Output.data() + size_t(r) * size_t(rowBytes), rowBytes);
                }
            }
            else
            {
                m.OutRows = 0;
                m.OutRowBytes = 0;
                m.Output.clear();
            }
        }
    }
#endif
    return true;
}

std::string ScnVm::CheckVectorLanes()
{
    // one lane as the x86 code makes it: cvtps2dq (0x80000000 out of range), packssdw, packuswb
    auto lane = [](float f) {
        int i = f >= -2147483648.0f && f < 2147483648.0f ? int(std::nearbyint(f)) : INT32_MIN;
        return uint8_t(std::clamp(std::clamp(i, -32768, 32767), 0, 255));
    };
    uint64_t seed = 0x9E3779B97F4A7C15ull;
    auto next = [&] {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        return seed;
    };
    // a float of the kinds a sum can be: ordinary, a tie (k + 0.5), small, huge or negative
    auto value = [&] {
        uint64_t r = next();
        float f = float(r >> 40) / float(1 << 16);
        switch (r & 7)
        {
        case 0: return float(int(r >> 8 & 511) - 128) + 0.5f;
        case 1: return f * 1e-3f;
        case 2: return f * 1e7f + 2147483520.0f;
        case 3: return -f * 1e5f;
        case 4: return float(int64_t(r >> 33)) * 4.0f;
        default: return f;
        }
    };
    std::string report;
    int floats = 0, bytes = 0, words = 0;
    for (int n = 0; n < 200000; n++)
    {
        float in[4] = {value(), value(), value(), value()};
        F4 v;
        for (int k = 0; k < 4; k++)
        {
            // each lane put in as a sum of products of ones: exact, the lanes apart
            uint8_t one[16] = {};
            one[k * 4 + k] = 1;
            v += Pixel(one, k) * in[k];
        }
        uint8_t out[4];
        StorePixel(out, 0, v);
        for (int k = 0; k < 4; k++)
            if (out[k] != lane(in[k]) && floats++ < 3)
                report += std::format(" store {} -> {} (x86 {});", in[k], out[k], lane(in[k]));
        uint32_t pixel = uint32_t(next());
        F4 p = Pixel(reinterpret_cast<const uint8_t*>(&pixel), 0) * 1.0f;
        uint8_t back[4];
        StorePixel(back, 0, p);
        if (std::memcmp(back, &pixel, 4) != 0 && bytes++ < 3)
            report += std::format(" pixel {:08X};", pixel);
        uint64_t a = next(), b = n % 3 == 0 ? 0xFFFF'8000'7FFF'0001ull : next();
        auto lanes = [&](auto f) {
            uint64_t r = 0;
            for (int k = 0; k < 4; k++)
                r |= uint64_t(uint16_t(f(uint32_t(X86Ops::W(a, k)), uint32_t(X86Ops::W(b, k))))) << (16 * k);
            return r;
        };
        if ((X86Ops::Pmullw(a, b) != lanes([](uint32_t x, uint32_t y) { return x * y; })
             || X86Ops::Paddw(a, b) != lanes([](uint32_t x, uint32_t y) { return x + y; })
             || X86Ops::Psubw(a, b) != lanes([](uint32_t x, uint32_t y) { return x - y; }))
            && words++ < 3)
            report += std::format(" words {:016X} {:016X};", a, b);
    }
    if (floats + bytes + words != 0)
        report = std::format("{} stores, {} pixels, {} word operations differed:", floats, bytes, words) + report;
    return report + CheckSpriteLanes();
}

} // namespace openshiina::scripting
