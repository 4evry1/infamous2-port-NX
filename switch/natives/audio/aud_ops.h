/* aud_ops.h -- the integer / compare / conversion operations the generated scalar blocks (blocktool.py gen) use, on one 32-bit word; header only.
 * Each is the engine's definition (engine/runtime/spu/spu_helpers.h) for word 0; the conversions and the reciprocal estimate/interpolation call the
 * engine's own functions on a splatted word (every word equal, so no neighbour word can send the operation to a slower path). Float add/sub/mul/fma
 * are in aud_float.h. The replay tests compare each generated block with the lifted code, so a wrong definition here is a failing test. */
#ifndef AUD_OPS_H
#define AUD_OPS_H
#include <stdint.h>
#include "spu_context.h"
#include "spu_helpers.h"
#include "aud_float.h"

static inline u128 aud_splat(uint32_t v) { u128 r; r._u32[0] = r._u32[1] = r._u32[2] = r._u32[3] = v; return r; }
static inline uint32_t aud_shl(uint32_t a, int sh) { sh &= 0x3F; return sh > 31 ? 0u : a << sh; }                 /* spu_shli */
static inline uint32_t aud_rotm(uint32_t a, int i7) { const int sh = (0 - i7) & 0x3F; return sh > 31 ? 0u : a >> sh; }   /* spu_rotmi */
static inline uint32_t aud_rotma(uint32_t a, int i7)                                                                /* spu_rotmai */
{
    const int sh = (0 - i7) & 0x3F;
    return sh > 31 ? ((int32_t)a < 0 ? ~0u : 0u) : (uint32_t)((int32_t)a >> sh);
}
/* the key of a float word for the signed compare spu_fcgt makes (spu__ln_key): flush, then sign-magnitude -> two's complement order */
static inline int32_t aud_fkey(uint32_t x)
{
    const uint32_t f = aud_flush0(x);
    return (int32_t)(f ^ ((uint32_t)((int32_t)f >> 31) >> 1));
}
/* The conversions and estimates as scalar lane code. The bodies are the engine's lane code, copied (spu_helpers.h: spu_csflt, spu__cfl_lane's
 * callers, spu_frest, spu_fi_exact) or called per lane; test_aud_ops.c compares each with the engine's own function (spu_csflt, spu_cflts,
 * spu_cfltu, spu_frest over all 2^32 inputs, spu_fi over 10^8 random pairs and the edge classes) on this host, and the replay tests compare the
 * whole blocks with the lifted code. */
static inline uint32_t aud_csflt(uint32_t a, int i8)                                  /* spu_csflt, one lane */
{
    /* scale 0 (i8 = 155, what every audio block uses): the integer converted to a float, truncated -- the host conversion under FPCR round-toward-zero
     * (callers have checked aud_fp_ok()); exact for |v| < 2^24, a truncation of the magnitude above it, +0 for 0: test_aud_ops.c compares all 2^32 inputs */
    if (__builtin_expect(i8 == 155, 1)) return aud_f_bits((float)(int32_t)a);
    const int32_t v = (int32_t)a;
    return v ? spu__sf_pack(v < 0 ? 0x80000000u : 0, v < 0 ? 0u - (uint32_t)v : (uint32_t)v, -(155 - (i8 & 0xFF))) : 0;
}
/* spu_cflts / spu_cfltu, one lane: the engine's NEON fast path for scale 0 (i8 = 173) and a finite operand whose product is inside the integer
 * range (truncating conversion of a float: exact, FCVTZS/FCVTZU would give the same), the exact lane function otherwise */
static inline uint32_t aud_cflts(uint32_t a, int i8)
{
    const int scale = 173 - (i8 & 0xFF);
    const uint32_t e = (a >> 23) & 0xFFu;
    if (scale == 0 && e != 0xFFu) {
        if (e == 0) return 0;
        const float f = aud_bits_f(a);
        if (f > -2147483648.0f && f < 2147483648.0f) return (uint32_t)(int32_t)f;
    }
    return spu__cfl_lane(a, scale, 0);
}
static inline uint32_t aud_cfltu(uint32_t a, int i8)
{
    const int scale = 173 - (i8 & 0xFF);
    const uint32_t e = (a >> 23) & 0xFFu;
    if (scale == 0 && e != 0xFFu) {
        if (e == 0) return 0;
        const float f = aud_bits_f(a);
        if (f <= 0.0f) return 0;
        if (f < 4294967296.0f) return (uint32_t)f;
    }
    return spu__cfl_lane(a, scale, 1);
}
static inline uint32_t aud_frest(uint32_t bits)                                       /* spu_frest, one lane */
{
    const uint32_t sign = bits & 0x80000000u, exp = (bits >> 23) & 0xFFu, frac_idx = (bits >> 18) & 0x1Fu;
    const uint32_t rexp = (exp == 0u) ? 255u : (exp >= 253u) ? 0u : (253u - exp);
    return sign | (rexp << 23) | (spu_frest_fraction_lut[frac_idx] & 0x7FFFFFu);
}
static inline uint32_t aud_fi(uint32_t a, uint32_t est_bits)                          /* spu_fi_exact, one lane */
{
    const uint32_t sign = est_bits & 0x80000000u;
    int exp = (int)((est_bits >> 23) & 0xFFu);
    const uint64_t base = (est_bits >> 10) & 0x1FFFu, step = est_bits & 0x3FFu, y = a & 0x7FFFFu;
    if (exp == 0) return 0;
    uint64_t m = ((((uint64_t)1 << 13) | base) << 19) - step * y;
    if (m < ((uint64_t)1 << 32)) {
        m <<= 1;
        if (--exp == 0) return 0;
    }
    return sign | ((uint32_t)exp << 23) | (uint32_t)((m >> 9) & 0x7FFFFFu);
}

/* ------------------------------------------------------------------------------------------------------------------------------------
 * The double-precision step of the gain curve, doubleword 0 only: spu_fesd -> spu_dfm (by the constant quad r71) -> spu_frds, audio-fight 2026-11-27.
 * The engine runs spu_dfm and spu_frds with FPCR switched to round-to-nearest / no flush (SPU__DP_RN: two MSR FPCR and a call each, MSR FPCR
 * costs a pipeline flush on the Cortex-A57, and the gain block runs once per channel: the two steps were a quarter of its samples). Both steps are
 * IEEE round-to-nearest-even, so the common case is plain integer arithmetic here:
 *   aud_dfm1:  two normal doubles, or a zero / denormal (reads as a zero of its sign, spu__d_in): the exact 106-bit product of the 53-bit significands
 *              rounded to nearest even to 53 bits; a product whose exponent leaves 1..2046 (overflow, denormal result), an Inf or a NaN operand
 *              go to the engine's spu_dfm on the same operands (the old path, whatever the FPCR).
 *   aud_frds1: a zero / denormal double (the zero of its sign), or a normal double whose single has biased exponent 1..253 before rounding (so that
 *              a carry stays normal): the 53-bit significand rounded to nearest even to 24 bits; everything else (Inf, NaN, overflow, a denormal
 *              single) goes to the engine's spu_frds.
 *   aud_fesd1: spu_fesd's lane 0 (integer code; the engine's text).
 * test_aud_ops.c compares each with the engine's own functions (spu_fesd, spu_dfm, spu_frds) over the operand classes and 10^8 random pairs.
 * g_aud_dp_fast (per translation unit; the gain native sets it from PS3_NATIVE_AUD_GAINDP, default on) = 0 sends every call to the engine. */
typedef uint64_t aud_dw;                                 /* the bits of a double: doubleword 0 of a register */
static int g_aud_dp_fast = 1;
static inline u128 aud_dw_quad(aud_dw d) { u128 r; r._u32[0] = (uint32_t)(d >> 32); r._u32[1] = (uint32_t)d; r._u32[2] = r._u32[3] = 0; return r; }
static inline aud_dw aud_fesd1(uint32_t w)
{
    const uint32_t be = (w >> 23) & 0xFFu, f = w & 0x7FFFFFu;
    const uint64_t sign = (uint64_t)(w >> 31) << 63;
    if (be == 0) return f ? 0 : sign;
    if (be == 255) return f ? 0x7FF8000000000000ull : (sign | 0x7FF0000000000000ull);
    return sign | ((uint64_t)(be - 127 + 1023) << 52) | ((uint64_t)f << 29);
}
static __attribute__((noinline, cold)) aud_dw aud_dfm1_slow(aud_dw x, u128 c)
{
    const u128 q = spu_dfm(aud_dw_quad(x), c);
    return ((uint64_t)q._u32[0] << 32) | q._u32[1];
}
static __attribute__((noinline, cold)) uint32_t aud_frds1_slow(aud_dw d) { return spu_frds(aud_dw_quad(d))._u32[0]; }
static inline aud_dw aud_dfm1(aud_dw x, u128 c)
{
    const aud_dw y = ((uint64_t)c._u32[0] << 32) | c._u32[1];
    const uint64_t ex = (x >> 52) & 0x7FFu, ey = (y >> 52) & 0x7FFu;
    if (__builtin_expect(g_aud_dp_fast && ex != 0x7FFu && ey != 0x7FFu, 1)) {
        const uint64_t sign = (x ^ y) & 0x8000000000000000ull;
        if (ex == 0 || ey == 0) return sign;                                    /* a zero (a denormal reads as one) times a finite number */
        const unsigned __int128 P = (unsigned __int128)((x & 0xFFFFFFFFFFFFFull) | 0x10000000000000ull) *
                                    (unsigned __int128)((y & 0xFFFFFFFFFFFFFull) | 0x10000000000000ull);   /* [2^104, 2^106) */
        const unsigned hi = (unsigned)(P >> 105);                                /* 1: the product is in [2, 4) */
        const unsigned sh = 52 + hi;
        uint64_t q = (uint64_t)(P >> sh);                                        /* 53 bits, leading one at bit 52 */
        const unsigned __int128 rem = P & (((unsigned __int128)1 << sh) - 1), half = (unsigned __int128)1 << (sh - 1);
        int64_t e = (int64_t)ex + (int64_t)ey - 1023 + (int64_t)hi;
        if (rem > half || (rem == half && (q & 1))) {
            q++;
            if (q >> 53) { q >>= 1; e++; }
        }
        if (__builtin_expect(e >= 1 && e <= 2046, 1)) return sign | ((uint64_t)e << 52) | (q & 0xFFFFFFFFFFFFFull);
    }
    return aud_dfm1_slow(x, c);
}
static inline uint32_t aud_frds1(aud_dw d)
{
    const uint32_t sign = (uint32_t)(d >> 32) & 0x80000000u;
    const int64_t e = (int64_t)((d >> 52) & 0x7FFu);
    if (__builtin_expect(g_aud_dp_fast, 1)) {
        if (e == 0) return sign;                                                 /* a zero or a denormal double (reads as zero): the single zero of its sign */
        const int64_t ef = e - 896;                                              /* the single's biased exponent before rounding: e - 1023 + 127 */
        if (__builtin_expect(e != 0x7FF && ef >= 1 && ef <= 253, 1)) {
            const uint64_t q = (d & 0xFFFFFFFFFFFFFull) | 0x10000000000000ull;
            uint32_t m = (uint32_t)(q >> 29);                                    /* 24 bits, leading one at bit 23 */
            const uint32_t rem = (uint32_t)(q & 0x1FFFFFFFu);
            uint32_t ex = (uint32_t)ef;
            if (rem > 0x10000000u || (rem == 0x10000000u && (m & 1))) {
                m++;
                if (m >> 24) { m >>= 1; ex++; }
            }
            return sign | (ex << 23) | (m & 0x7FFFFFu);
        }
    }
    return aud_frds1_slow(d);
}
#endif
