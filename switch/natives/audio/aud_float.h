/* aud_float.h -- the SPU single-precision operations on one word (the preferred slot), for the audio natives; header only.
 *
 * The lifted code runs every float operation on a whole quadword although the audio modules' scalar code only uses the
 * preferred slot (the other three words are rotated neighbours: samples, integers, addresses), and the lifted fast path gives up
 * and runs the exact integer lane functions on all four lanes as soon as one lane's result reaches FLT_MAX (an exponent-255
 * word). These are the same operations on one word:
 *   - the host float operation under FPCR round-toward-zero + flush-to-zero (arm64: FPCR bits RMode=3, FZ=1; x86 tests: MXCSR
 *     0xE040), which is the SPU's: truncating result, a denormal operand read as zero, a denormal result flushed;
 *   - a result whose magnitude is >= FLT_MAX (an operand of exponent 255, i.e. an SPU value of 2^128 and above that the host sees
 *     as Inf/NaN, or an overflow) goes to the engine's exact lane function (spu__fa_lane / spu__fm_lane / spu__fma_lane), the
 *     very function the lifted slow path applies per lane: so the result is the engine's, whatever the operands;
 *   - every result of exponent 0 becomes +0 (the SPU has no -0 and no denormals).
 * The caller must have checked bq_fp_ok() (the rounding mode) once per call. */
#ifndef AUD_FLOAT_H
#define AUD_FLOAT_H
#include <stdint.h>
#include <string.h>
#include "spu_context.h"
#include "spu_helpers.h"

#if defined(__aarch64__) && defined(__ARM_NEON)
static inline int aud_fp_ok(void) { return (spu__fpcr_get() & SPU_FPCR_RZFZ) == SPU_FPCR_RZFZ; }
#elif defined(__x86_64__)
#include <immintrin.h>
static inline int aud_fp_ok(void) { return (_mm_getcsr() & 0xE040u) == 0xE040u; }
#else
#error "aud_float.h: AArch64 or x86-64 (the replay test)"
#endif

static inline float aud_bits_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t aud_f_bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline uint32_t aud_flush0(uint32_t u) { return (u & 0x7F800000u) ? u : 0u; }
#define AUD_OOR(u) (((u) & 0x7FFFFFFFu) >= 0x7F7FFFFFu)
/* The same two tests on the float itself, so that a chain of operations stays in the floating-point registers (audio-fight 2026-11-27).
 * Before, every result was moved to a general register for AUD_OOR and aud_flush0 and back for the next operation (two FMOVs of ~5-8
 * cycles each on the Cortex-A57, on the dependency chain of every step: the gain block, the four-state filter's recurrence).
 *   AUD_OORF(r): |r| >= FLT_MAX or r is a NaN, i.e. AUD_OOR(bits of r) on every float (the branch is predicted: it is off the chain).
 *   aud_canon(r): bits of the result of exponent 0 -> +0, i.e. flush0 for a r that is not out of range. Under FPCR flush-to-zero (arm64) /
 *     MXCSR FTZ+DAZ (the x86 tests) the operation itself never returns a denormal, so the only exponent-0 results left are +0 and -0, and
 *     (-0) + (+0) = +0 in round-toward-zero (IEEE 754 6.3: a sum of exact zero of opposite signs is +0 in every mode but round-down), every other r is unchanged
 *     by an addition of +0. aud_fp_ok() is checked per call, so the flush mode holds; test_aud_ops.c compares every operation with the engine's lane
 *     functions over the edge classes (denormals, -0, exponent 255, FLT_MAX).
 *   The two outcomes are merged as FLOATS (the exact path's word is moved into a float register on the cold path): the merge in the integer domain made the
 *   compiler move every result to a general register and back (FMOV x2 per step, on the chain) even with the tests off the chain. */
#define AUD_OORF(r) (!(__builtin_fabsf(r) < 3.40282346638528859812e+38f))
static inline float aud_canon(float r) { return r + 0.0f; }
static __attribute__((noinline, cold)) uint32_t aud_fa_slow(uint32_t a, uint32_t b) { return spu__fa_lane(a, b); }
static __attribute__((noinline, cold)) uint32_t aud_fm_slow(uint32_t a, uint32_t b) { return spu__fm_lane(a, b); }
static __attribute__((noinline, cold)) uint32_t aud_fma_slow(uint32_t a, uint32_t b, uint32_t c) { return spu__fma_lane(a, b, c, 0, 0); }
static __attribute__((noinline, cold)) uint32_t aud_fms_slow(uint32_t a, uint32_t b, uint32_t c) { return spu__fma_lane(a, b, c, 0, 0x80000000u); }
static __attribute__((noinline, cold)) uint32_t aud_fnms_slow(uint32_t a, uint32_t b, uint32_t c) { return spu__fma_lane(a, b, c, 0x80000000u, 0); }
/* fa, fs (a - b), fm, fma (a * b + c), fms (a * b - c), fnms (c - a * b), as spu_fa .. spu_fnms on the preferred slot */
static inline __attribute__((always_inline)) uint32_t aud_fa(uint32_t a, uint32_t b)
{
    const float r = aud_bits_f(a) + aud_bits_f(b);
    return aud_f_bits(__builtin_expect(AUD_OORF(r), 0) ? aud_bits_f(aud_fa_slow(a, b)) : aud_canon(r));
}
static inline __attribute__((always_inline)) uint32_t aud_fs(uint32_t a, uint32_t b)
{
    const float r = aud_bits_f(a) - aud_bits_f(b);
    return aud_f_bits(__builtin_expect(AUD_OORF(r), 0) ? aud_bits_f(aud_fa_slow(a, b ^ 0x80000000u)) : aud_canon(r));
}
static inline __attribute__((always_inline)) uint32_t aud_fm(uint32_t a, uint32_t b)
{
    const float r = aud_bits_f(a) * aud_bits_f(b);
    return aud_f_bits(__builtin_expect(AUD_OORF(r), 0) ? aud_bits_f(aud_fm_slow(a, b)) : aud_canon(r));
}
static inline __attribute__((always_inline)) uint32_t aud_fma(uint32_t a, uint32_t b, uint32_t c)
{
    const float r = __builtin_fmaf(aud_bits_f(a), aud_bits_f(b), aud_bits_f(c));
    return aud_f_bits(__builtin_expect(AUD_OORF(r), 0) ? aud_bits_f(aud_fma_slow(a, b, c)) : aud_canon(r));
}
static inline __attribute__((always_inline)) uint32_t aud_fms(uint32_t a, uint32_t b, uint32_t c)
{
    const float r = __builtin_fmaf(aud_bits_f(a), aud_bits_f(b), -aud_bits_f(c));
    return aud_f_bits(__builtin_expect(AUD_OORF(r), 0) ? aud_bits_f(aud_fms_slow(a, b, c)) : aud_canon(r));
}
static inline __attribute__((always_inline)) uint32_t aud_fnms(uint32_t a, uint32_t b, uint32_t c)
{
    const float r = __builtin_fmaf(-aud_bits_f(a), aud_bits_f(b), aud_bits_f(c));
    return aud_f_bits(__builtin_expect(AUD_OORF(r), 0) ? aud_bits_f(aud_fnms_slow(a, b, c)) : aud_canon(r));
}

/* local store words (big endian) */
static inline uint32_t aud_ld32(const uint8_t* ls, uint32_t a) { uint32_t v; memcpy(&v, ls + a, 4); return __builtin_bswap32(v); }
static inline void aud_st32(uint8_t* ls, uint32_t a, uint32_t v) { v = __builtin_bswap32(v); memcpy(ls + a, &v, 4); }
#endif
