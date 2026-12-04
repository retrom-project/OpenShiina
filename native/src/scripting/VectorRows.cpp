#include "scripting/VectorRows.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <cstring>
#include <string_view>

#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

namespace openshiina::scripting {

namespace Simd {

Level Best()
{
    static const Level level = [] {
        // OPENSHIINA_SIMD=plain / sse2 (or neon) / avx2: no better than that (tests)
        Level most = Level::Avx2;
        if (const char* text = std::getenv("OPENSHIINA_SIMD"))
        {
            std::string_view v = text;
            most = v == "plain" ? Level::Plain : v == "sse2" || v == "neon" ? Level::V16 : Level::Avx2;
        }
#if defined(OPENSHIINA_AVX2)
        __builtin_cpu_init();
        Level here = __builtin_cpu_supports("avx2") ? Level::Avx2 : Level::V16;
#elif defined(OPENSHIINA_VECTORS)
        Level here = Level::V16;
#else
        Level here = Level::Plain;
#endif
        return std::min(most, here);
    }();
    return level;
}

const char* Name(Level level)
{
    switch (level)
    {
    case Level::Avx2: return "avx2";
#if defined(__aarch64__) || defined(__ARM_NEON)
    case Level::V16: return "neon";
#else
    case Level::V16: return "sse2";
#endif
    default: return "plain";
    }
}

} // namespace Simd

namespace VectorRows {

namespace {

// ---- The plain loops (the bytes the x86 code gives) ----

void Blend32Plain(uint8_t* output, const uint8_t* rowA, const uint8_t* rowB, int bytes, uint32_t w, uint32_t w2)
{
    for (int p = 0; p < bytes; p += 4)
    {
        bool aClear = rowA[p] == 0, bClear = rowB[p] == 0;
        for (int k = 0; k < 4; k++)
        {
            uint32_t va = aClear && k > 0 ? rowB[p + k] : rowA[p + k];
            uint32_t vb = bClear && k > 0 ? rowA[p + k] : rowB[p + k];
            uint32_t sum = (va * w + vb * w2) & 0xFFFF;
            output[p + k] = uint8_t(std::min(255u, sum >> 8));
        }
    }
}

void Shift32Plain(uint8_t* output, const uint8_t* top, const uint8_t* bottom, int bytes, uint32_t w00, uint32_t w01, uint32_t w10, uint32_t w11)
{
    for (int k = 0; k < bytes; k++)
        output[k] = uint8_t(uint16_t(top[k] * w00 + top[k + 4] * w01 + bottom[k] * w10 + bottom[k + 4] * w11) >> 8);
}

void RuleAlphaPlain(uint8_t* output, const uint8_t* rowM, int bytes, bool invert, uint16_t q, uint16_t bias, int16_t max, int16_t min)
{
    for (int p = 0; p < bytes; p += 4)
    {
        int16_t m = int16_t(invert ? 255 - rowM[p + 3] : rowM[p + 3]);
        bool belowMax = max > m, inside = belowMax && m > min;
        int s = output[p];
        uint16_t w = inside ? uint16_t(m - bias) : uint16_t(0);
        int product = int16_t(uint16_t(uint32_t(w) * q)) * s;
        uint32_t v = uint32_t(product) >> 15;
        output[p] = uint8_t(v | (belowMax ? 0u : uint32_t(s)));
    }
}

void MaskByte0Plain(uint8_t* row, const uint8_t* mask, int bytes)
{
    for (int x = 0; x < bytes; x += 4)
        row[x] = uint8_t(row[x] * (mask[x + 1] + 1) >> 8);
}

void OverPixelsPlain(int n, const uint8_t* source, uint8_t* dst)
{
    for (int i = 0; i < n; i++, source += 4, dst += 4)
    {
        uint32_t s, d;
        std::memcpy(&s, source, 4);
        std::memcpy(&d, dst, 4);
        d = Over(d, s);
        std::memcpy(dst, &d, 4);
    }
}

void BlendByte(uint8_t* at, int source, int alpha)
{
    int d = *at;
    *at = uint8_t(((source - d) * alpha >> 8) + d);
}

void AlphaPixelsPlain(int n, const uint8_t* in, uint8_t* out, const uint8_t* table)
{
    for (int i = 0; i < n; i++, in += 4, out += 3)
    {
        int alpha = table ? table[in[0]] : in[0];
        if (alpha == 0xFF)
        {
            out[0] = in[1];
            out[1] = in[2];
            out[2] = in[3];
        }
        else if (alpha != 0)
        {
            BlendByte(out, in[1], alpha);
            BlendByte(out + 1, in[2], alpha);
            BlendByte(out + 2, in[3], alpha);
        }
    }
}

void ColourAlphaPlain(int n, uint8_t* out, uint8_t b, uint8_t g, uint8_t r, int alpha)
{
    for (int i = 0; i < n; i++, out += 3)
    {
        BlendByte(out, b, alpha);
        BlendByte(out + 1, g, alpha);
        BlendByte(out + 2, r, alpha);
    }
}

// ---- The same as vectors of L bytes; each returns how many bytes it did (the rest: the plain loop) ----

#ifdef OPENSHIINA_VECTORS

template <int L>
[[gnu::always_inline]] inline int Blend32Vectors(uint8_t* out, const uint8_t* a, const uint8_t* b, int bytes, uint32_t w, uint32_t w2)
{
    using U8 = typename Simd::Lanes<L>::U8;
    using U32 = typename Simd::Lanes<L>::U32;
    using Wide = typename Simd::Lanes<L>::Wide16;
    int p = 0;
    for (; p + L <= bytes; p += L)
    {
        U8 va, vb;
        std::memcpy(&va, a + p, L);
        std::memcpy(&vb, b + p, L);
        // a pixel whose first byte is 0 takes the other one's other three bytes
        U8 ma = (U8)((U32)(((U32)va & 0xFFu) == 0u) & 0xFFFFFF00u);
        U8 mb = (U8)((U32)(((U32)vb & 0xFFu) == 0u) & 0xFFFFFF00u);
        U8 xa = (va & ~ma) | (vb & ma);
        U8 xb = (vb & ~mb) | (va & mb);
        Wide sum = __builtin_convertvector(xa, Wide) * uint16_t(w) + __builtin_convertvector(xb, Wide) * uint16_t(w2);
        U8 r = __builtin_convertvector(sum >> 8, U8);
        std::memcpy(out + p, &r, L);
    }
    return p;
}

template <int L>
[[gnu::always_inline]] inline int Shift32Vectors(uint8_t* out, const uint8_t* top, const uint8_t* bottom, int bytes, uint32_t w00, uint32_t w01,
                                                 uint32_t w10, uint32_t w11)
{
    using U8 = typename Simd::Lanes<L>::U8;
    using Wide = typename Simd::Lanes<L>::Wide16;
    int p = 0;
    for (; p + L <= bytes; p += L)
    {
        U8 t0, t1, b0, b1;
        std::memcpy(&t0, top + p, L);
        std::memcpy(&t1, top + p + 4, L);
        std::memcpy(&b0, bottom + p, L);
        std::memcpy(&b1, bottom + p + 4, L);
        Wide sum = __builtin_convertvector(t0, Wide) * uint16_t(w00) + __builtin_convertvector(t1, Wide) * uint16_t(w01)
                   + __builtin_convertvector(b0, Wide) * uint16_t(w10) + __builtin_convertvector(b1, Wide) * uint16_t(w11);
        U8 r = __builtin_convertvector(sum >> 8, U8);
        std::memcpy(out + p, &r, L);
    }
    return p;
}

template <int L>
[[gnu::always_inline]] inline int RuleAlphaVectors(uint8_t* out, const uint8_t* mask, int bytes, bool invert, uint16_t q, uint16_t bias,
                                                   int16_t max, int16_t min)
{
    using U32 = typename Simd::Lanes<L>::U32;
    using I32 = typename Simd::Lanes<L>::I32;
    int p = 0;
    for (; p + L <= bytes; p += L)
    {
        U32 o, mk;
        std::memcpy(&o, out + p, L);
        std::memcpy(&mk, mask + p, L);
        I32 m = (I32)(mk >> 24);
        if (invert)
            m = 255 - m;
        I32 belowMax = int32_t(max) > m;
        I32 inside = belowMax & (m > int32_t(min));
        I32 s = (I32)(o & 0xFFu);
        U32 w = (U32)((m - int32_t(bias)) & inside) & 0xFFFFu;
        U32 wq = (w * uint32_t(q)) & 0xFFFFu;
        I32 product = ((I32)(wq ^ 0x8000u) - 0x8000) * s;
        U32 v = ((U32)product >> 15) | (U32)(s & ~belowMax);
        o = (o & 0xFFFFFF00u) | (v & 0xFFu);
        std::memcpy(out + p, &o, L);
    }
    return p;
}

template <int L>
[[gnu::always_inline]] inline int MaskByte0Vectors(uint8_t* row, const uint8_t* mask, int bytes)
{
    using U32 = typename Simd::Lanes<L>::U32;
    int p = 0;
    for (; p + L <= bytes; p += L)
    {
        U32 r, m;
        std::memcpy(&r, row + p, L);
        std::memcpy(&m, mask + p, L);
        U32 n = ((r & 0xFFu) * (((m >> 8) & 0xFFu) + 1u)) >> 8;
        r = (r & 0xFFFFFF00u) | n;
        std::memcpy(row + p, &r, L);
    }
    return p;
}

/// v made the colour bytes of each 16-byte part's four (alpha, b, g, r) pixels, then its last 4
/// bytes of no use; and each pixel's alpha for its three bytes (byte shuffles inside each 16-byte
/// part: SSSE3's pshufb, AVX2's vpshufb, NEON's tbl; in place, no vector returned)
template <int L>
[[gnu::always_inline]] inline void ColourBytes(typename Simd::Lanes<L>::U8& v)
{
#if defined(__clang__)
    if constexpr (L == 16)
        v = __builtin_shufflevector(v, v, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
    else
        v = __builtin_shufflevector(v, v, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0, 17, 18, 19, 21, 22, 23, 25, 26, 27, 29, 30, 31, 16,
                                       16, 16, 16);
#else
    using U8 = typename Simd::Lanes<L>::U8;
    if constexpr (L == 16)
    {
        const U8 m = {1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0};
        v = __builtin_shuffle(v, m);
    }
    else
    {
        const U8 m = {1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0, 17, 18, 19, 21, 22, 23, 25, 26, 27, 29, 30, 31, 16, 16, 16, 16};
        v = __builtin_shuffle(v, m);
    }
#endif
}

template <int L>
[[gnu::always_inline]] inline void AlphaBytes(typename Simd::Lanes<L>::U8& v)
{
#if defined(__clang__)
    if constexpr (L == 16)
        v = __builtin_shufflevector(v, v, 0, 0, 0, 4, 4, 4, 8, 8, 8, 12, 12, 12, 0, 0, 0, 0);
    else
        v = __builtin_shufflevector(v, v, 0, 0, 0, 4, 4, 4, 8, 8, 8, 12, 12, 12, 0, 0, 0, 0, 16, 16, 16, 20, 20, 20, 24, 24, 24, 28, 28, 28, 16, 16,
                                       16, 16);
#else
    using U8 = typename Simd::Lanes<L>::U8;
    if constexpr (L == 16)
    {
        const U8 m = {0, 0, 0, 4, 4, 4, 8, 8, 8, 12, 12, 12, 0, 0, 0, 0};
        v = __builtin_shuffle(v, m);
    }
    else
    {
        const U8 m = {0, 0, 0, 4, 4, 4, 8, 8, 8, 12, 12, 12, 0, 0, 0, 0, 16, 16, 16, 20, 20, 20, 24, 24, 24, 28, 28, 28, 16, 16, 16, 16};
        v = __builtin_shuffle(v, m);
    }
#endif
}

/// AlphaPixels L / 4 pixels at a time (the C# player's AlphaPixelsVector): all clear, all opaque,
/// or (s a + d (256 - a)) >> 8 in 16-bit lanes (the same number as BlendByte's), the opaque ones
/// copied. Each 16-byte part writes 12 bytes and reads 16 of out: the loop stops while 2 pixels
/// are left past the step. The pixels done
template <int L>
[[gnu::always_inline]] inline int AlphaPixelsVectors(int n, const uint8_t* in, uint8_t* out, const uint8_t* table)
{
    using U8 = typename Simd::Lanes<L>::U8;
    using U32 = typename Simd::Lanes<L>::U32;
    using Wide = typename Simd::Lanes<L>::Wide16;
    constexpr int P = L / 4;
    int i = 0;
    for (; i + P + 2 <= n; i += P, in += L, out += 3 * P)
    {
        U8 v;
        std::memcpy(&v, in, L);
        U32 lanes;
        if (table)
        {
            uint32_t alphas[P];
            for (int k = 0; k < P; k++)
                alphas[k] = table[in[4 * k]];
            std::memcpy(&lanes, alphas, L);
        }
        else
            lanes = (U32)v & 0xFFu;
        uint32_t any = 0, all = 0xFF;
        for (int k = 0; k < P; k++)
        {
            any |= lanes[k];
            all &= lanes[k];
        }
        if (any == 0)
            continue;
        U8 colours = v;
        ColourBytes<L>(colours);
        if (all != 0xFF)
        {
            U8 picture;
            for (int part = 0; part < L; part += 16)
                std::memcpy(reinterpret_cast<uint8_t*>(&picture) + part, out + part / 16 * 12, 16);
            U8 a = (U8)lanes;
            AlphaBytes<L>(a);
            Wide wa = __builtin_convertvector(a, Wide);
            Wide mixed = (__builtin_convertvector(colours, Wide) * wa + __builtin_convertvector(picture, Wide) * (uint16_t(256) - wa)) >> 8;
            U8 opaque = (U8)(a == 0xFF);
            colours = (colours & opaque) | (__builtin_convertvector(mixed, U8) & ~opaque);
        }
        for (int part = 0; part < L; part += 16)
            std::memcpy(out + part / 16 * 12, reinterpret_cast<const uint8_t*>(&colours) + part, 12);
    }
    return i;
}

/// OverPixels L / 4 pixels at a time: a source alpha of 0 keeps the pixel, 255 or a clear pixel
/// takes the source's - nearly all the games' pixels; a step with any pixel to mix is done a pixel
/// at a time (Over). The pixels done
template <int L>
[[gnu::always_inline]] inline int OverPixelsVectors(int n, const uint8_t* source, uint8_t* dst)
{
    using U32 = typename Simd::Lanes<L>::U32;
    constexpr int P = L / 4;
    int i = 0;
    for (; i + P <= n; i += P, source += L, dst += L)
    {
        U32 s, d;
        std::memcpy(&s, source, L);
        std::memcpy(&d, dst, L);
        U32 sa = s & 0xFFu, da = d & 0xFFu;
        U32 keep = (U32)(sa == 0u);
        U32 take = (U32)((sa == 0xFFu) | (da == 0u)) & ~keep;
        uint32_t mix = 0;
        for (int k = 0; k < P; k++)
            mix |= ~(keep[k] | take[k]);
        if (mix != 0)
        {
            for (int k = 0; k < P; k++)
                d[k] = Over(d[k], s[k]);
        }
        else
            d = (s & take) | (d & ~take);
        std::memcpy(dst, &d, L);
    }
    return i;
}

/// ColourAlpha 3 L bytes at a time (L pixels; the colour's bytes come round to the same places):
/// (c a + d (256 - a)) >> 8 on each byte. The pixels done
template <int L>
[[gnu::always_inline]] inline int ColourAlphaVectors(int n, uint8_t* out, uint8_t b, uint8_t g, uint8_t r, int alpha)
{
    using U8 = typename Simd::Lanes<L>::U8;
    using Wide = typename Simd::Lanes<L>::Wide16;
    uint16_t scaled[3 * L];
    const uint8_t colour[3] = {b, g, r};
    for (int q = 0; q < 3 * L; q++)
        scaled[q] = uint16_t(colour[q % 3] * alpha);
    Wide k[3];
    for (int j = 0; j < 3; j++)
        std::memcpy(&k[j], scaled + j * L, 2 * L);
    uint16_t rest = uint16_t(256 - alpha);
    int bytes = n * 3, at = 0;
    for (; at + 3 * L <= bytes; at += 3 * L)
        for (int j = 0; j < 3; j++)
        {
            U8 p;
            std::memcpy(&p, out + at + j * L, L);
            U8 m = __builtin_convertvector((__builtin_convertvector(p, Wide) * rest + k[j]) >> 8, U8);
            std::memcpy(out + at + j * L, &m, L);
        }
    return at / 3;
}

#if defined(OPENSHIINA_AVX2)
// (SSE2 alone has no byte shuffle: the 16-byte AlphaPixels takes SSSE3's)
[[gnu::target("ssse3")]] int AlphaPixelsSsse3(int n, const uint8_t* in, uint8_t* out, const uint8_t* table)
{
    return AlphaPixelsVectors<16>(n, in, out, table);
}
#endif

#ifdef OPENSHIINA_AVX2
[[gnu::target("avx2")]] int AlphaPixelsAvx2(int n, const uint8_t* in, uint8_t* out, const uint8_t* table)
{
    return AlphaPixelsVectors<32>(n, in, out, table);
}
[[gnu::target("avx2")]] int OverPixelsAvx2(int n, const uint8_t* source, uint8_t* dst) { return OverPixelsVectors<32>(n, source, dst); }
[[gnu::target("avx2")]] int ColourAlphaAvx2(int n, uint8_t* out, uint8_t b, uint8_t g, uint8_t r, int alpha)
{
    return ColourAlphaVectors<32>(n, out, b, g, r, alpha);
}
[[gnu::target("avx2")]] int Blend32Avx2(uint8_t* out, const uint8_t* a, const uint8_t* b, int bytes, uint32_t w, uint32_t w2)
{
    return Blend32Vectors<32>(out, a, b, bytes, w, w2);
}
[[gnu::target("avx2")]] int Shift32Avx2(uint8_t* out, const uint8_t* top, const uint8_t* bottom, int bytes, uint32_t w00, uint32_t w01, uint32_t w10,
                                        uint32_t w11)
{
    return Shift32Vectors<32>(out, top, bottom, bytes, w00, w01, w10, w11);
}
[[gnu::target("avx2")]] int RuleAlphaAvx2(uint8_t* out, const uint8_t* mask, int bytes, bool invert, uint16_t q, uint16_t bias, int16_t max,
                                          int16_t min)
{
    return RuleAlphaVectors<32>(out, mask, bytes, invert, q, bias, max, min);
}
[[gnu::target("avx2")]] int MaskByte0Avx2(uint8_t* row, const uint8_t* mask, int bytes) { return MaskByte0Vectors<32>(row, mask, bytes); }
#endif

#endif

/// OPENSHIINA_VERIFY_VECTORS=1: every vector row done again by the plain loop and compared (the plain
/// loop's bytes kept; the first differences told)
bool Verify()
{
    static const bool verify = [] {
        const char* v = std::getenv("OPENSHIINA_VERIFY_VECTORS");
        return v && std::string_view(v) == "1";
    }();
    return verify;
}

void Differs(const char* kernel, Simd::Level level, int bytes)
{
    static std::atomic<int> told{0};
    if (told++ < 5)
        std::printf("  [vectors] %s (%s) differs from the plain loop (%d bytes)\n", kernel, Simd::Name(level), bytes);
}

} // namespace

static void Blend32Run(Simd::Level level, uint8_t* out, const uint8_t* a, const uint8_t* b, int bytes, uint32_t w, uint32_t w2)
{
    int done = 0;
#ifdef OPENSHIINA_AVX2
    if (level == Simd::Level::Avx2)
        done = Blend32Avx2(out, a, b, bytes, w, w2);
    else
#endif
#ifdef OPENSHIINA_VECTORS
        if (level != Simd::Level::Plain)
        done = Blend32Vectors<16>(out, a, b, bytes, w, w2);
#endif
    (void)level;
    Blend32Plain(out + done, a + done, b + done, bytes - done, w, w2);
}

static void Shift32Run(Simd::Level level, uint8_t* out, const uint8_t* top, const uint8_t* bottom, int bytes, uint32_t w00, uint32_t w01, uint32_t w10,
             uint32_t w11)
{
    int done = 0;
#ifdef OPENSHIINA_AVX2
    if (level == Simd::Level::Avx2)
        done = Shift32Avx2(out, top, bottom, bytes, w00, w01, w10, w11);
    else
#endif
#ifdef OPENSHIINA_VECTORS
        if (level != Simd::Level::Plain)
        done = Shift32Vectors<16>(out, top, bottom, bytes, w00, w01, w10, w11);
#endif
    (void)level;
    Shift32Plain(out + done, top + done, bottom + done, bytes - done, w00, w01, w10, w11);
}

static void RuleAlphaRun(Simd::Level level, uint8_t* out, const uint8_t* mask, int bytes, bool invert, uint16_t q, uint16_t bias, int16_t max, int16_t min)
{
    int done = 0;
#ifdef OPENSHIINA_AVX2
    if (level == Simd::Level::Avx2)
        done = RuleAlphaAvx2(out, mask, bytes, invert, q, bias, max, min);
    else
#endif
#ifdef OPENSHIINA_VECTORS
        if (level != Simd::Level::Plain)
        done = RuleAlphaVectors<16>(out, mask, bytes, invert, q, bias, max, min);
#endif
    (void)level;
    RuleAlphaPlain(out + done, mask + done, bytes - done, invert, q, bias, max, min);
}

static void MaskByte0Run(Simd::Level level, uint8_t* row, const uint8_t* mask, int bytes)
{
    int done = 0;
#ifdef OPENSHIINA_AVX2
    if (level == Simd::Level::Avx2)
        done = MaskByte0Avx2(row, mask, bytes);
    else
#endif
#ifdef OPENSHIINA_VECTORS
        if (level != Simd::Level::Plain)
        done = MaskByte0Vectors<16>(row, mask, bytes);
#endif
    (void)level;
    MaskByte0Plain(row + done, mask + done, bytes - done);
}

#if defined(__wasm_simd128__)
static inline void Blend16BytesConstAlpha(uint8_t* out, v128_t srcBytes, v128_t vWa, v128_t vInvWa)
{
    v128_t dst = wasm_v128_load(out);
    v128_t lo = wasm_u16x8_shr(
        wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(srcBytes), vWa), wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(dst), vInvWa)), 8);
    v128_t hi = wasm_u16x8_shr(
        wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(srcBytes), vWa), wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(dst), vInvWa)), 8);
    wasm_v128_store(out, wasm_u8x16_narrow_i16x8(lo, hi));
}

static inline void AlphaPixels4Wasm(v128_t v, const uint8_t* in, uint8_t* out, const uint8_t* table, bool zeroClear, uint8_t tblFF,
                                    v128_t kMaskA, v128_t k256, v128_t kFF8, v128_t kWaFF, v128_t kInvWaFF)
{
    v128_t a32 = wasm_v128_and(v, kMaskA);
    if (zeroClear && !wasm_v128_any_true(a32))
        return;
    if (wasm_i32x4_all_true(wasm_i32x4_eq(a32, kMaskA)))
    {
        if (tblFF == 0)
            return;
        v128_t colours = wasm_i8x16_shuffle(v, v, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
        if (tblFF == 0xFF)
        {
            wasm_v128_store64_lane(out, colours, 0);
            wasm_v128_store32_lane(out + 8, colours, 2);
            return;
        }
        v128_t picture = wasm_v128_load(out);
        v128_t lo = wasm_u16x8_shr(
            wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(colours), kWaFF),
                           wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(picture), kInvWaFF)), 8);
        v128_t hi = wasm_u16x8_shr(
            wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(colours), kWaFF),
                           wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(picture), kInvWaFF)), 8);
        v128_t mixed = wasm_u8x16_narrow_i16x8(lo, hi);
        wasm_v128_store64_lane(out, mixed, 0);
        wasm_v128_store32_lane(out + 8, mixed, 2);
        return;
    }
    v128_t lanes = a32;
    if (table)
    {
        uint32_t t0 = table[in[0]], t1 = table[in[4]], t2 = table[in[8]], t3 = table[in[12]];
        if ((t0 | t1 | t2 | t3) == 0)
            return;
        lanes = wasm_i32x4_make(int32_t(t0), int32_t(t1), int32_t(t2), int32_t(t3));
    }
    v128_t colours = wasm_i8x16_shuffle(v, v, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
    v128_t a = wasm_i8x16_shuffle(lanes, lanes, 0, 0, 0, 4, 4, 4, 8, 8, 8, 12, 12, 12, 0, 0, 0, 0);
    v128_t picture = wasm_v128_load(out);
    v128_t waLo = wasm_u16x8_extend_low_u8x16(a);
    v128_t waHi = wasm_u16x8_extend_high_u8x16(a);
    v128_t lo = wasm_u16x8_shr(
        wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(colours), waLo),
                       wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(picture), wasm_i16x8_sub(k256, waLo))), 8);
    v128_t hi = wasm_u16x8_shr(
        wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(colours), waHi),
                       wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(picture), wasm_i16x8_sub(k256, waHi))), 8);
    v128_t mixed = wasm_u8x16_narrow_i16x8(lo, hi);
    v128_t res = (table && tblFF < 0xFF) ? mixed : wasm_v128_bitselect(colours, mixed, wasm_i8x16_eq(a, kFF8));
    wasm_v128_store64_lane(out, res, 0);
    wasm_v128_store32_lane(out + 8, res, 2);
}

static inline void Blend16BytesPerPixelAlpha(uint8_t* out, v128_t srcBytes, v128_t effAlpha, bool maskOpaque, v128_t k256, v128_t kFF8)
{
    v128_t dst = wasm_v128_load(out);
    v128_t waLo = wasm_u16x8_extend_low_u8x16(effAlpha);
    v128_t waHi = wasm_u16x8_extend_high_u8x16(effAlpha);
    v128_t lo = wasm_u16x8_shr(
        wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(srcBytes), waLo),
                       wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(dst), wasm_i16x8_sub(k256, waLo))), 8);
    v128_t hi = wasm_u16x8_shr(
        wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(srcBytes), waHi),
                       wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(dst), wasm_i16x8_sub(k256, waHi))), 8);
    v128_t mixed = wasm_u8x16_narrow_i16x8(lo, hi);
    wasm_v128_store(out, maskOpaque ? wasm_v128_bitselect(srcBytes, mixed, wasm_i8x16_eq(effAlpha, kFF8)) : mixed);
}

int AlphaPixelsWasmSimd(int n, const uint8_t* in, uint8_t* out, const uint8_t* table, int alphaScale)
{
    const v128_t kMaskA = wasm_i32x4_const_splat(0xFF);
    const v128_t k256 = wasm_i16x8_const_splat(256);
    const v128_t kFF8 = wasm_i8x16_const_splat(int8_t(0xFF));
    const v128_t k127 = wasm_i16x8_const_splat(127);
    const bool zeroClear = !table || table[0] == 0;
    const uint8_t tblFF = table ? table[255] : 255;
    const bool useSimdStep = table != nullptr && alphaScale >= 0 && alphaScale <= 256;
    const bool canUse16Mixed = !table || useSimdStep;
    const bool maskOpaque = !table || tblFF == 0xFF;
    const v128_t vAlphaScale = wasm_i16x8_splat(uint16_t(useSimdStep ? alphaScale : 0));
    const v128_t kWaFF = wasm_i16x8_splat(uint16_t(tblFF));
    const v128_t kInvWaFF = wasm_i16x8_splat(uint16_t(256 - tblFF));
    int i = 0;

    // 16-pixel (64B in -> 48B out = 3 full 16B v128 ops) fast path:
    // Handles all-255, all-0, uniform constant alpha, AND arbitrary per-pixel mixed alpha
    // (including StepTable(alphaScale, 256) via exact SIMD (a * alphaScale + 127) >> 8)
    // with 100% SIMD lane utilization and zero per-pixel table lookups!
    for (; i + 18 <= n; i += 16, in += 64, out += 48)
    {
        v128_t v0 = wasm_v128_load(in);
        v128_t v1 = wasm_v128_load(in + 16);
        v128_t v2 = wasm_v128_load(in + 32);
        v128_t v3 = wasm_v128_load(in + 48);

        v128_t aAnd = wasm_v128_and(wasm_v128_and(wasm_v128_and(v0, v1), wasm_v128_and(v2, v3)), kMaskA);
        if (wasm_i32x4_all_true(wasm_i32x4_eq(aAnd, kMaskA)))
        {
            if (tblFF == 0)
                continue;
            v128_t c0 = wasm_i8x16_shuffle(v0, v0, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t c1 = wasm_i8x16_shuffle(v1, v1, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t c2 = wasm_i8x16_shuffle(v2, v2, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t c3 = wasm_i8x16_shuffle(v3, v3, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t o0 = wasm_i8x16_shuffle(c0, c1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19);
            v128_t o1 = wasm_i8x16_shuffle(c1, c2, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19, 20, 21, 22, 23);
            v128_t o2 = wasm_i8x16_shuffle(c2, c3, 8, 9, 10, 11, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27);
            if (tblFF == 0xFF)
            {
                wasm_v128_store(out, o0);
                wasm_v128_store(out + 16, o1);
                wasm_v128_store(out + 32, o2);
            }
            else
            {
                Blend16BytesConstAlpha(out, o0, kWaFF, kInvWaFF);
                Blend16BytesConstAlpha(out + 16, o1, kWaFF, kInvWaFF);
                Blend16BytesConstAlpha(out + 32, o2, kWaFF, kInvWaFF);
            }
            continue;
        }
        v128_t aOr = wasm_v128_and(wasm_v128_or(wasm_v128_or(v0, v1), wasm_v128_or(v2, v3)), kMaskA);
        if (zeroClear && !wasm_v128_any_true(aOr))
            continue;

        // Uniform constant-alpha fast path across all 16 pixels (1 scalar lookup, 3 full 16B blends).
        v128_t a0 = wasm_v128_and(v0, kMaskA);
        v128_t aFirst = wasm_i32x4_splat(wasm_i32x4_extract_lane(a0, 0));
        v128_t diff = wasm_v128_or(
            wasm_v128_or(wasm_v128_xor(a0, aFirst), wasm_v128_xor(wasm_v128_and(v1, kMaskA), aFirst)),
            wasm_v128_or(wasm_v128_xor(wasm_v128_and(v2, kMaskA), aFirst), wasm_v128_xor(wasm_v128_and(v3, kMaskA), aFirst)));
        if (!wasm_v128_any_true(diff))
        {
            uint8_t wa = table ? table[in[0]] : in[0];
            if (wa == 0)
                continue;
            v128_t c0 = wasm_i8x16_shuffle(v0, v0, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t c1 = wasm_i8x16_shuffle(v1, v1, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t c2 = wasm_i8x16_shuffle(v2, v2, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t c3 = wasm_i8x16_shuffle(v3, v3, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t o0 = wasm_i8x16_shuffle(c0, c1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19);
            v128_t o1 = wasm_i8x16_shuffle(c1, c2, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19, 20, 21, 22, 23);
            v128_t o2 = wasm_i8x16_shuffle(c2, c3, 8, 9, 10, 11, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27);
            if (wa == 0xFF)
            {
                wasm_v128_store(out, o0);
                wasm_v128_store(out + 16, o1);
                wasm_v128_store(out + 32, o2);
            }
            else
            {
                v128_t vWa = wasm_i16x8_splat(uint16_t(wa));
                v128_t vInvWa = wasm_i16x8_splat(uint16_t(256 - wa));
                Blend16BytesConstAlpha(out, o0, vWa, vInvWa);
                Blend16BytesConstAlpha(out + 16, o1, vWa, vInvWa);
                Blend16BytesConstAlpha(out + 32, o2, vWa, vInvWa);
            }
            continue;
        }

        if (canUse16Mixed)
        {
            v128_t a01 = wasm_i8x16_shuffle(v0, v1, 0, 4, 8, 12, 16, 20, 24, 28, 0, 0, 0, 0, 0, 0, 0, 0);
            v128_t a23 = wasm_i8x16_shuffle(v2, v3, 0, 4, 8, 12, 16, 20, 24, 28, 0, 0, 0, 0, 0, 0, 0, 0);
            v128_t aAll = wasm_i64x2_shuffle(a01, a23, 0, 2);
            if (useSimdStep)
            {
                v128_t sLo = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(aAll), vAlphaScale), k127), 8);
                v128_t sHi = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(aAll), vAlphaScale), k127), 8);
                aAll = wasm_u8x16_narrow_i16x8(sLo, sHi);
                if (!wasm_v128_any_true(aAll))
                    continue;
            }
            v128_t c0 = wasm_i8x16_shuffle(v0, v0, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t c1 = wasm_i8x16_shuffle(v1, v1, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t c2 = wasm_i8x16_shuffle(v2, v2, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t c3 = wasm_i8x16_shuffle(v3, v3, 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 0, 0, 0, 0);
            v128_t o0 = wasm_i8x16_shuffle(c0, c1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19);
            v128_t o1 = wasm_i8x16_shuffle(c1, c2, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19, 20, 21, 22, 23);
            v128_t o2 = wasm_i8x16_shuffle(c2, c3, 8, 9, 10, 11, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27);
            v128_t ea0 = wasm_i8x16_shuffle(aAll, aAll, 0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5);
            v128_t ea1 = wasm_i8x16_shuffle(aAll, aAll, 5, 5, 6, 6, 6, 7, 7, 7, 8, 8, 8, 9, 9, 9, 10, 10);
            v128_t ea2 = wasm_i8x16_shuffle(aAll, aAll, 10, 11, 11, 11, 12, 12, 12, 13, 13, 13, 14, 14, 14, 15, 15, 15);
            Blend16BytesPerPixelAlpha(out, o0, ea0, maskOpaque, k256, kFF8);
            Blend16BytesPerPixelAlpha(out + 16, o1, ea1, maskOpaque, k256, kFF8);
            Blend16BytesPerPixelAlpha(out + 32, o2, ea2, maskOpaque, k256, kFF8);
            continue;
        }

        // Mixed-alpha fallback for non-StepTable arbitrary tables: reuse v0..v3 in 4-pixel groups.
        AlphaPixels4Wasm(v0, in, out, table, zeroClear, tblFF, kMaskA, k256, kFF8, kWaFF, kInvWaFF);
        AlphaPixels4Wasm(v1, in + 16, out + 12, table, zeroClear, tblFF, kMaskA, k256, kFF8, kWaFF, kInvWaFF);
        AlphaPixels4Wasm(v2, in + 32, out + 24, table, zeroClear, tblFF, kMaskA, k256, kFF8, kWaFF, kInvWaFF);
        AlphaPixels4Wasm(v3, in + 48, out + 36, table, zeroClear, tblFF, kMaskA, k256, kFF8, kWaFF, kInvWaFF);
    }

    for (; i + 6 <= n; i += 4, in += 16, out += 12)
        AlphaPixels4Wasm(wasm_v128_load(in), in, out, table, zeroClear, tblFF, kMaskA, k256, kFF8, kWaFF, kInvWaFF);
    return i;
}
#endif

static void AlphaPixelsRun(Simd::Level level, int n, const uint8_t* in, uint8_t* out, const uint8_t* table, int alphaScale)
{
    int done = 0;
#ifdef OPENSHIINA_AVX2
    static const bool ssse3 = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("ssse3") != 0;
    }();
    if (level == Simd::Level::Avx2)
        done = AlphaPixelsAvx2(n, in, out, table);
    else if (level == Simd::Level::V16 && ssse3)
        done = AlphaPixelsSsse3(n, in, out, table);
    (void)alphaScale;
#elif defined(__wasm_simd128__)
    if (level != Simd::Level::Plain)
        done = AlphaPixelsWasmSimd(n, in, out, table, alphaScale);
#elif defined(OPENSHIINA_VECTORS)
    if (level != Simd::Level::Plain)
        done = AlphaPixelsVectors<16>(n, in, out, table);
    (void)alphaScale;
#else
    (void)alphaScale;
#endif
    (void)level;
    AlphaPixelsPlain(n - done, in + done * 4, out + done * 3, table);
}

namespace {

/// 2^24 / a for each a of Over (its division done once).
struct Inverses
{
    uint32_t Of[256] = {};
    constexpr Inverses()
    {
        for (uint32_t a = 1; a < 256; a++)
            Of[a] = 0x1000000 / a;
    }
};
constexpr Inverses kInverses;

} // namespace

uint32_t Over(uint32_t dst, uint32_t source)
{
    // FUN_004436F0's blend: a = 255 - (255 - sa)(255 - da)/255 as (0xFE01 - (255 - sa)(255 - da))
    // * 0x10203 >> 24, each channel (s sa 255 + (255 - sa) da d) * (2^24 / a) >> 32
    uint32_t sa = source & 0xFF;
    if (sa == 0)
        return dst;
    uint32_t da = dst & 0xFF;
    if (sa == 0xFF || da == 0)
        return source;
    uint32_t a = ((0xFE01 - (0xFF - sa) * (0xFF - da)) * 0x10203) >> 24;
    if (a == 0)
        return dst & 0xFFFFFF00;
    uint32_t inverse = kInverses.Of[a], result = a;
    for (int k = 8; k <= 24; k += 8)
    {
        uint32_t s = (source >> k) & 0xFF, d = (dst >> k) & 0xFF;
        uint32_t sum = s * sa * 0xFF + (0xFF - sa) * da * d;
        result |= uint32_t(uint64_t(sum) * inverse >> 32) << k;
    }
    return result;
}

#if defined(__wasm_simd128__)
static int OverPixelsWasmSimd(int n, const uint8_t* source, uint8_t* dst)
{
    const v128_t kMaskA = wasm_i32x4_const_splat(0xFF);
    const v128_t kZero = wasm_i32x4_const_splat(0);
    int i = 0;
    for (; i + 4 <= n; i += 4, source += 16, dst += 16)
    {
        v128_t s = wasm_v128_load(source);
        v128_t sa = wasm_v128_and(s, kMaskA);
        if (!wasm_v128_any_true(sa))
            continue;
        v128_t sOpaque = wasm_i32x4_eq(sa, kMaskA);
        if (wasm_i32x4_all_true(sOpaque))
        {
            wasm_v128_store(dst, s);
            continue;
        }
        v128_t d = wasm_v128_load(dst);
        v128_t keep = wasm_i32x4_eq(sa, kZero);
        v128_t da = wasm_v128_and(d, kMaskA);
        v128_t take = wasm_v128_andnot(wasm_v128_or(sOpaque, wasm_i32x4_eq(da, kZero)), keep);
        if (wasm_i32x4_all_true(wasm_v128_or(keep, take)))
        {
            wasm_v128_store(dst, wasm_v128_bitselect(s, d, take));
        }
        else
        {
            for (int k = 0; k < 4; k++)
            {
                uint32_t dp, sp;
                std::memcpy(&dp, dst + k * 4, 4);
                std::memcpy(&sp, source + k * 4, 4);
                dp = Over(dp, sp);
                std::memcpy(dst + k * 4, &dp, 4);
            }
        }
    }
    return i;
}
#endif

static void OverPixelsRun(Simd::Level level, int n, const uint8_t* source, uint8_t* dst)
{
    int done = 0;
#ifdef OPENSHIINA_AVX2
    if (level == Simd::Level::Avx2)
        done = OverPixelsAvx2(n, source, dst);
    else
#endif
#if defined(__wasm_simd128__)
    if (level != Simd::Level::Plain)
        done = OverPixelsWasmSimd(n, source, dst);
#elif defined(OPENSHIINA_VECTORS)
        if (level != Simd::Level::Plain)
        done = OverPixelsVectors<16>(n, source, dst);
#endif
    (void)level;
    OverPixelsPlain(n - done, source + done * 4, dst + done * 4);
}

void OverPixels(Simd::Level level, int n, const uint8_t* source, uint8_t* dst)
{
    std::vector<uint8_t> plain;
    if (Verify() && level != Simd::Level::Plain)
        plain.assign(dst, dst + std::max(n, 0) * 4);
    OverPixelsRun(level, n, source, dst);
    if (!plain.empty())
    {
        OverPixelsRun(Simd::Level::Plain, n, source, plain.data());
        if (std::memcmp(plain.data(), dst, plain.size()) != 0)
        {
            Differs("0562 over", level, n * 4);
            std::memcpy(dst, plain.data(), plain.size());
        }
    }
}

#if defined(__wasm_simd128__)
static int ColourAlphaWasmSimd(int n, uint8_t* out, uint8_t b, uint8_t g, uint8_t r, int alpha)
{
    if (alpha == 0)
        return n;
    if (alpha < 0 || alpha > 256)
        return 0;
    uint16_t scaled[48];
    const uint8_t colour[3] = {b, g, r};
    for (int q = 0; q < 48; q++)
        scaled[q] = uint16_t(colour[q % 3] * alpha);
    v128_t k0Lo = wasm_v128_load(scaled);
    v128_t k0Hi = wasm_v128_load(scaled + 8);
    v128_t k1Lo = wasm_v128_load(scaled + 16);
    v128_t k1Hi = wasm_v128_load(scaled + 24);
    v128_t k2Lo = wasm_v128_load(scaled + 32);
    v128_t k2Hi = wasm_v128_load(scaled + 40);
    v128_t vRest = wasm_i16x8_splat(int16_t(uint16_t(256 - alpha)));
    int i = 0;
    for (; i + 16 <= n; i += 16, out += 48)
    {
        v128_t p0 = wasm_v128_load(out);
        v128_t r0Lo = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(p0), vRest), k0Lo), 8);
        v128_t r0Hi = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(p0), vRest), k0Hi), 8);
        wasm_v128_store(out, wasm_u8x16_narrow_i16x8(r0Lo, r0Hi));

        v128_t p1 = wasm_v128_load(out + 16);
        v128_t r1Lo = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(p1), vRest), k1Lo), 8);
        v128_t r1Hi = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(p1), vRest), k1Hi), 8);
        wasm_v128_store(out + 16, wasm_u8x16_narrow_i16x8(r1Lo, r1Hi));

        v128_t p2 = wasm_v128_load(out + 32);
        v128_t r2Lo = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(p2), vRest), k2Lo), 8);
        v128_t r2Hi = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(p2), vRest), k2Hi), 8);
        wasm_v128_store(out + 32, wasm_u8x16_narrow_i16x8(r2Lo, r2Hi));
    }
    return i;
}
#endif

static void ColourAlphaRun(Simd::Level level, int n, uint8_t* out, uint8_t b, uint8_t g, uint8_t r, int alpha)
{
    int done = 0;
#ifdef OPENSHIINA_AVX2
    if (level == Simd::Level::Avx2)
        done = ColourAlphaAvx2(n, out, b, g, r, alpha);
    else
#endif
#if defined(__wasm_simd128__)
    if (level != Simd::Level::Plain)
        done = ColourAlphaWasmSimd(n, out, b, g, r, alpha);
#elif defined(OPENSHIINA_VECTORS)
        if (level != Simd::Level::Plain)
        done = ColourAlphaVectors<16>(n, out, b, g, r, alpha);
#endif
    (void)level;
    ColourAlphaPlain(n - done, out + done * 3, b, g, r, alpha);
}

void AlphaPixels(Simd::Level level, int n, const uint8_t* in, uint8_t* out, const uint8_t* table, int alphaScale)
{
    std::vector<uint8_t> plain;
    if (Verify() && level != Simd::Level::Plain)
        plain.assign(out, out + std::max(n, 0) * 3);
    AlphaPixelsRun(level, n, in, out, table, alphaScale);
    if (!plain.empty())
    {
        AlphaPixelsRun(Simd::Level::Plain, n, in, plain.data(), table, -1);
        if (std::memcmp(plain.data(), out, plain.size()) != 0)
        {
            Differs("04C4 alpha pixels", level, n * 3);
            std::memcpy(out, plain.data(), plain.size());
        }
    }
}

void ColourAlpha(Simd::Level level, int n, uint8_t* out, uint8_t b, uint8_t g, uint8_t r, int alpha)
{
    std::vector<uint8_t> plain;
    if (Verify() && level != Simd::Level::Plain)
        plain.assign(out, out + std::max(n, 0) * 3);
    ColourAlphaRun(level, n, out, b, g, r, alpha);
    if (!plain.empty())
    {
        ColourAlphaRun(Simd::Level::Plain, n, plain.data(), b, g, r, alpha);
        if (std::memcmp(plain.data(), out, plain.size()) != 0)
        {
            Differs("04C4 colour alpha", level, n * 3);
            std::memcpy(out, plain.data(), plain.size());
        }
    }
}

void Blend32(Simd::Level level, uint8_t* out, const uint8_t* a, const uint8_t* b, int bytes, uint32_t w, uint32_t w2)
{
    Blend32Run(level, out, a, b, bytes, w, w2);
    if (Verify() && level != Simd::Level::Plain)
    {
        std::vector<uint8_t> plain(size_t(std::max(bytes, 0)));
        Blend32Run(Simd::Level::Plain, plain.data(), a, b, bytes, w, w2);
        if (std::memcmp(plain.data(), out, plain.size()) != 0)
        {
            Differs("blend32", level, bytes);
            std::memcpy(out, plain.data(), plain.size());
        }
    }
}

void Shift32(Simd::Level level, uint8_t* out, const uint8_t* top, const uint8_t* bottom, int bytes, uint32_t w00, uint32_t w01, uint32_t w10,
             uint32_t w11)
{
    Shift32Run(level, out, top, bottom, bytes, w00, w01, w10, w11);
    if (Verify() && level != Simd::Level::Plain)
    {
        std::vector<uint8_t> plain(size_t(std::max(bytes, 0)));
        Shift32Run(Simd::Level::Plain, plain.data(), top, bottom, bytes, w00, w01, w10, w11);
        if (std::memcmp(plain.data(), out, plain.size()) != 0)
        {
            Differs("shift32", level, bytes);
            std::memcpy(out, plain.data(), plain.size());
        }
    }
}

void RuleAlpha(Simd::Level level, uint8_t* out, const uint8_t* mask, int bytes, bool invert, uint16_t q, uint16_t bias, int16_t max, int16_t min)
{
    std::vector<uint8_t> plain;
    if (Verify() && level != Simd::Level::Plain)
        plain.assign(out, out + std::max(bytes, 0));
    RuleAlphaRun(level, out, mask, bytes, invert, q, bias, max, min);
    if (!plain.empty())
    {
        RuleAlphaRun(Simd::Level::Plain, plain.data(), mask, bytes, invert, q, bias, max, min);
        if (std::memcmp(plain.data(), out, plain.size()) != 0)
        {
            Differs("rulealpha", level, bytes);
            std::memcpy(out, plain.data(), plain.size());
        }
    }
}

void MaskByte0(Simd::Level level, uint8_t* row, const uint8_t* mask, int bytes)
{
    std::vector<uint8_t> plain;
    if (Verify() && level != Simd::Level::Plain)
        plain.assign(row, row + std::max(bytes, 0));
    MaskByte0Run(level, row, mask, bytes);
    if (!plain.empty())
    {
        MaskByte0Run(Simd::Level::Plain, plain.data(), mask, bytes);
        if (std::memcmp(plain.data(), row, plain.size()) != 0)
        {
            Differs("mask byte 0", level, bytes);
            std::memcpy(row, plain.data(), plain.size());
        }
    }
}

// ---- scale32's columns (ScnVm.Scale32.cpp) ----

namespace {

void ScaleColumnsPlain(int from, int to, const int* shape, const ScaleKind* kinds, int count, uint8_t* out)
{
    for (int c = from; c < to; c++)
    {
        int f = shape[4 * c], a = shape[4 * c + 1], b = shape[4 * c + 2];
        uint16_t acc[4] = {};
        for (int k = 0; k < count; k++)
        {
            const ScaleKind& kind = kinds[k];
            uint32_t first = uint16_t(kind.Weights[2 * c]), last = uint16_t(kind.Weights[2 * c + 1]), full = kind.Whole;
            for (int i = 0; i < 4; i++)
            {
                uint32_t whole = 0;
                for (int x = a; x < b; x++)
                    whole += kind.Lanes[4 * x + i];
                acc[i] = uint16_t(acc[i] + kind.Lanes[4 * f + i] * first + (whole & 0xFFFF) * full + kind.Lanes[4 * b + i] * last);
            }
        }
        for (int i = 0; i < 4; i++)
            out[4 * c + i] = uint8_t(acc[i] >> 8);
    }
}

// (three loops with no branch inside: the compiler makes each of them vectors itself - SSE2 /
// AVX2 / NEON at -O3 - faster here than the same written as vector types, 0.47 against 0.89 ms
// a call on Sorcery Jokers' zoom)
void SubpixelMiddlePlain(SubpixelKind kind, const uint8_t* __restrict p, const uint8_t* __restrict q, uint8_t* __restrict out, int bytes, uint16_t w0,
                         uint16_t w1, uint16_t w2, uint16_t w3)
{
    auto clamp = [](uint32_t x) { return uint8_t(x > 255 ? 255 : x); };
    int j = 0;
#if defined(__wasm_simd128__)
    if (kind == SubpixelKind::Across)
    {
        v128_t vw0 = wasm_i16x8_splat(w0), vw1 = wasm_i16x8_splat(w1);
        for (; j + 16 <= bytes; j += 16)
        {
            v128_t a = wasm_v128_load(p + j), b = wasm_v128_load(p + j + 4);
            v128_t lo = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(a), vw0),
                                                      wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(b), vw1)), 4);
            v128_t hi = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(a), vw0),
                                                      wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(b), vw1)), 4);
            wasm_v128_store(out + j, wasm_u8x16_narrow_i16x8(lo, hi));
        }
    }
    else if (kind == SubpixelKind::Vertical)
    {
        v128_t vw0 = wasm_i16x8_splat(w0), vw2 = wasm_i16x8_splat(w2);
        for (; j + 16 <= bytes; j += 16)
        {
            v128_t a = wasm_v128_load(p + j), c = wasm_v128_load(q + j);
            v128_t lo = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(a), vw0),
                                                      wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(c), vw2)), 4);
            v128_t hi = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(a), vw0),
                                                      wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(c), vw2)), 4);
            wasm_v128_store(out + j, wasm_u8x16_narrow_i16x8(lo, hi));
        }
    }
    else
    {
        v128_t vw0 = wasm_i16x8_splat(w0), vw1 = wasm_i16x8_splat(w1), vw2 = wasm_i16x8_splat(w2), vw3 = wasm_i16x8_splat(w3);
        for (; j + 16 <= bytes; j += 16)
        {
            v128_t a = wasm_v128_load(p + j), b = wasm_v128_load(p + j + 4);
            v128_t c = wasm_v128_load(q + j), d = wasm_v128_load(q + j + 4);
            v128_t lo = wasm_u16x8_shr(
                wasm_i16x8_add(
                    wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(a), vw0), wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(b), vw1)),
                    wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(c), vw2), wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(d), vw3))),
                8);
            v128_t hi = wasm_u16x8_shr(
                wasm_i16x8_add(
                    wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(a), vw0), wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(b), vw1)),
                    wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(c), vw2), wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(d), vw3))),
                8);
            wasm_v128_store(out + j, wasm_u8x16_narrow_i16x8(lo, hi));
        }
    }
#endif
    if (kind == SubpixelKind::Across)
        for (; j < bytes; j++)
            out[j] = clamp(uint16_t(p[j] * w0 + p[j + 4] * w1) >> 4);
    else if (kind == SubpixelKind::Vertical)
        for (; j < bytes; j++)
            out[j] = clamp(uint16_t(p[j] * w0 + q[j] * w2) >> 4);
    else
        for (; j < bytes; j++)
            out[j] = clamp(uint16_t(p[j] * w0 + p[j + 4] * w1 + q[j] * w2 + q[j + 4] * w3) >> 8);
}

void SumRowPlain(const uint8_t* row, int bytes, uint16_t* sum, uint8_t* mask)
{
    for (int i = 0; i < bytes; i++)
    {
        sum[i] = uint16_t(sum[i] + row[i]);
        mask[i] &= row[i];
    }
}

/// The words, and into all / any the AND and the OR of each fourth byte's "is 0xFF".
void WidenBytesPlain(const uint8_t* in, int bytes, uint16_t* out, bool& all, bool& any)
{
    for (int i = 0; i < bytes; i++)
    {
        out[i] = in[i];
        if ((i & 3) == 3)
        {
            all &= in[i] == 0xFF;
            any |= in[i] == 0xFF;
        }
    }
}

#ifdef OPENSHIINA_VECTORS

/// L / 8 columns a step (a column's four words loaded as one 64-bit lane).
template <int L>
[[gnu::always_inline]] inline int ScaleColumnsVectors(int from, int to, const int* shape, const ScaleKind* kinds, int count, uint8_t* out)
{
    using U16 = typename Simd::Lanes<L>::U16;
    using U64 = typename Simd::Lanes<L>::U64;
    using Half = typename Simd::Lanes<L>::Half;
    constexpr int Columns = L / 8;
    // (the lanes are put together here, in the function built for the vectors: a lambda returning a
    // 32-byte vector would be built without AVX)
    int c = from;
    for (; c + Columns <= to; c += Columns)
    {
        const int* s = shape + 4 * c;
        U16 acc = {};
        for (int k = 0; k < count; k++)
        {
            const uint16_t* lanes = kinds[k].Lanes;
            const uint16_t* prefix = kinds[k].Prefix;
            const uint64_t* weights = kinds[k].Weights + 2 * c;
            uint64_t f[Columns], l[Columns], pa[Columns], pb[Columns], fw[Columns], lw[Columns];
            for (int j = 0; j < Columns; j++)
            {
                const int* sj = s + 4 * j;
                std::memcpy(&f[j], lanes + 4 * sj[0], 8);
                std::memcpy(&l[j], lanes + 4 * sj[2], 8);
                std::memcpy(&pa[j], prefix + 4 * sj[1], 8);
                std::memcpy(&pb[j], prefix + 4 * sj[2], 8);
                fw[j] = weights[2 * j];
                lw[j] = weights[2 * j + 1];
            }
            U64 vf, vl, va, vb, wf, wl;
            if constexpr (Columns == 2)
            {
                vf = U64{f[0], f[1]};
                vl = U64{l[0], l[1]};
                va = U64{pa[0], pa[1]};
                vb = U64{pb[0], pb[1]};
                wf = U64{fw[0], fw[1]};
                wl = U64{lw[0], lw[1]};
            }
            else
            {
                vf = U64{f[0], f[1], f[2], f[3]};
                vl = U64{l[0], l[1], l[2], l[3]};
                va = U64{pa[0], pa[1], pa[2], pa[3]};
                vb = U64{pb[0], pb[1], pb[2], pb[3]};
                wf = U64{fw[0], fw[1], fw[2], fw[3]};
                wl = U64{lw[0], lw[1], lw[2], lw[3]};
            }
            acc += (U16)vf * (U16)wf + ((U16)vb - (U16)va) * kinds[k].Whole + (U16)vl * (U16)wl;
        }
        Half r = __builtin_convertvector(acc >> 8, Half);
        std::memcpy(out + 4 * c, &r, L / 2);
    }
    return c;
}

template <int L>
[[gnu::always_inline]] inline int SumRowVectors(const uint8_t* row, int bytes, uint16_t* sum, uint8_t* mask)
{
    using U8 = typename Simd::Lanes<L>::U8;
    using Wide = typename Simd::Lanes<L>::Wide16;
    int i = 0;
    for (; i + L <= bytes; i += L)
    {
        U8 v, m;
        Wide s;
        std::memcpy(&v, row + i, L);
        std::memcpy(&m, mask + i, L);
        std::memcpy(&s, sum + i, 2 * L);
        s += __builtin_convertvector(v, Wide);
        m &= v;
        std::memcpy(sum + i, &s, 2 * L);
        std::memcpy(mask + i, &m, L);
    }
    return i;
}

template <int L>
[[gnu::always_inline]] inline int WidenBytesVectors(const uint8_t* in, int bytes, uint16_t* out, bool& all, bool& any)
{
    using U8 = typename Simd::Lanes<L>::U8;
    using Wide = typename Simd::Lanes<L>::Wide16;
    U8 every, some = {};
    std::memset(&every, 0xFF, L);
    int i = 0;
    for (; i + L <= bytes; i += L)
    {
        U8 v;
        std::memcpy(&v, in + i, L);
        Wide w = __builtin_convertvector(v, Wide);
        std::memcpy(out + i, &w, 2 * L);
        U8 full = (U8)(v == 0xFF);
        every &= full;
        some |= full;
    }
    uint8_t e[L], s[L];
    std::memcpy(e, &every, L);
    std::memcpy(s, &some, L);
    if (i > 0)
        for (int k = 3; k < L; k += 4)
        {
            all &= e[k] != 0;
            any |= s[k] != 0;
        }
    return i;
}

#ifdef OPENSHIINA_AVX2
[[gnu::target("avx2")]] int ScaleColumnsAvx2(int from, int to, const int* shape, const ScaleKind* kinds, int count, uint8_t* out)
{
    return ScaleColumnsVectors<32>(from, to, shape, kinds, count, out);
}
[[gnu::target("avx2")]] int SumRowAvx2(const uint8_t* row, int bytes, uint16_t* sum, uint8_t* mask)
{
    return SumRowVectors<32>(row, bytes, sum, mask);
}
[[gnu::target("avx2")]] int WidenBytesAvx2(const uint8_t* in, int bytes, uint16_t* out, bool& all, bool& any)
{
    return WidenBytesVectors<32>(in, bytes, out, all, any);
}
#endif

#endif

void ScaleColumnsRun(Simd::Level level, int from, int to, const int* shape, const ScaleKind* kinds, int count, uint8_t* out)
{
    int done = from;
#ifdef OPENSHIINA_AVX2
    if (level == Simd::Level::Avx2)
        done = ScaleColumnsAvx2(from, to, shape, kinds, count, out);
    else
#endif
#ifdef OPENSHIINA_VECTORS
        if (level != Simd::Level::Plain)
        done = ScaleColumnsVectors<16>(from, to, shape, kinds, count, out);
#endif
    (void)level;
    ScaleColumnsPlain(done, to, shape, kinds, count, out);
}

void SumRowRun(Simd::Level level, const uint8_t* row, int bytes, uint16_t* sum, uint8_t* mask)
{
    int done = 0;
#ifdef OPENSHIINA_AVX2
    if (level == Simd::Level::Avx2)
        done = SumRowAvx2(row, bytes, sum, mask);
    else
#endif
#ifdef OPENSHIINA_VECTORS
        if (level != Simd::Level::Plain)
        done = SumRowVectors<16>(row, bytes, sum, mask);
#endif
    (void)level;
    SumRowPlain(row + done, bytes - done, sum + done, mask + done);
}

int WidenBytesRun(Simd::Level level, const uint8_t* in, int bytes, uint16_t* out)
{
    bool all = true, any = false;
    int done = 0;
#ifdef OPENSHIINA_AVX2
    if (level == Simd::Level::Avx2)
        done = WidenBytesAvx2(in, bytes, out, all, any);
    else
#endif
#ifdef OPENSHIINA_VECTORS
        if (level != Simd::Level::Plain)
        done = WidenBytesVectors<16>(in, bytes, out, all, any);
#endif
    (void)level;
    WidenBytesPlain(in + done, bytes - done, out + done, all, any);
    std::memset(out + bytes, 0, 4 * sizeof(uint16_t));
    return (all ? AllOpaque : 0) | (any ? 0 : NoneOpaque);
}

} // namespace

bool Verifying() { return Verify(); }

void ScaleColumns(Simd::Level level, int from, int to, const int* shape, const ScaleKind* kinds, int count, uint8_t* out)
{
    if (to <= from)
        return;
    ScaleColumnsRun(level, from, to, shape, kinds, count, out);
    if (Verify() && level != Simd::Level::Plain)
    {
        std::vector<uint8_t> plain(size_t(to) * 4);
        ScaleColumnsPlain(from, to, shape, kinds, count, plain.data());
        if (std::memcmp(plain.data() + 4 * from, out + 4 * from, size_t(to - from) * 4) != 0)
        {
            Differs("scale32 columns", level, (to - from) * 4);
            std::memcpy(out + 4 * from, plain.data() + 4 * from, size_t(to - from) * 4);
        }
    }
}

void ScalePrefix(const uint16_t* lanes, int pixels, uint16_t* prefix)
{
#ifdef OPENSHIINA_VECTORS
    typedef uint16_t Pixel __attribute__((vector_size(8)));
    Pixel sum = {};
    std::memcpy(prefix, &sum, 8);
    for (int x = 0; x < pixels; x++)
    {
        Pixel p;
        std::memcpy(&p, lanes + 4 * x, 8);
        sum += p;
        std::memcpy(prefix + 4 * (x + 1), &sum, 8);
    }
#else
    uint16_t sum[4] = {};
    std::memcpy(prefix, sum, 8);
    for (int x = 0; x < pixels; x++)
        for (int i = 0; i < 4; i++)
            prefix[4 * (x + 1) + i] = sum[i] = uint16_t(sum[i] + lanes[4 * x + i]);
#endif
}

void SubpixelMiddle(SubpixelKind kind, const uint8_t* p, const uint8_t* q, uint8_t* out, int n, uint16_t w0, uint16_t w1, uint16_t w2, uint16_t w3)
{
    SubpixelMiddlePlain(kind, p, q, out, std::max(n, 0) * 4, w0, w1, w2, w3);
}

void SumRow(Simd::Level level, const uint8_t* row, int bytes, uint16_t* sum, uint8_t* mask)
{
    std::vector<uint16_t> plainSum;
    std::vector<uint8_t> plainMask;
    if (Verify() && level != Simd::Level::Plain)
    {
        plainSum.assign(sum, sum + std::max(bytes, 0));
        plainMask.assign(mask, mask + std::max(bytes, 0));
    }
    SumRowRun(level, row, bytes, sum, mask);
    if (!plainSum.empty())
    {
        SumRowRun(Simd::Level::Plain, row, bytes, plainSum.data(), plainMask.data());
        if (std::memcmp(plainSum.data(), sum, plainSum.size() * sizeof(uint16_t)) != 0 || std::memcmp(plainMask.data(), mask, plainMask.size()) != 0)
        {
            Differs("scale32 sum", level, bytes);
            std::memcpy(sum, plainSum.data(), plainSum.size() * sizeof(uint16_t));
            std::memcpy(mask, plainMask.data(), plainMask.size());
        }
    }
}

int WidenBytes(Simd::Level level, const uint8_t* in, int bytes, uint16_t* out)
{
    int opaque = WidenBytesRun(level, in, bytes, out);
    if (Verify() && level != Simd::Level::Plain)
    {
        std::vector<uint16_t> plain(size_t(bytes) + 4);
        int plainOpaque = WidenBytesRun(Simd::Level::Plain, in, bytes, plain.data());
        if (plainOpaque != opaque || std::memcmp(plain.data(), out, plain.size() * sizeof(uint16_t)) != 0)
        {
            Differs("scale32 widen", level, bytes);
            std::memcpy(out, plain.data(), plain.size() * sizeof(uint16_t));
            opaque = plainOpaque;
        }
    }
    return opaque;
}

} // namespace VectorRows

} // namespace openshiina::scripting
