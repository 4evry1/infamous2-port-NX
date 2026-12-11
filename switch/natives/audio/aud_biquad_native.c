/* aud_biquad_native.c -- inFAMOUS 2 (BCES01143): the biquad filter bank of the audio SPURS group, natively.
 * Switch build only (switch/natives/audio/); written for this port, not derived from another project.
 *
 * Where it is. relocmod_00907980 (image 319 in relocmods_register.c; a 2 KB relocatable module the audio SPURS thread
 * streams in) has one hot function, 0x30 (1.9% of the audio thread's samples in run 91, 164 of the 190 in one loop, and
 * the 38 samples of spu__ln_fma_slow it calls: see below). It is called from three places of the module's main function
 * (0x5C0, 0x5E8, 0x62C) with
 *     r3 = P: a quadword (aligned down) that describes the work: word 0 = base address of the samples, the halfword at
 *            byte 12 = A (channel stride, in words), the halfword at byte 14 = B (samples per channel);
 *     r4 = Q: five coefficient floats c0..c4 at Q, Q+4, .. Q+16;
 *     r5 = R: the filter state, four floats per channel at R + 16 * channel: x1, x2, y1, y2;
 *     r6 = N: the number of channels.
 * For each channel i (0 <= i < N) it filters B words in place, from base + 4 * A * i, as a direct-form-I biquad:
 *     y[n] = ((((c2 * x2 + c0 * x[n]) + c1 * x1) ... in the lifted code's order:
 *            p = fm(c2, x2); a = fma(c0, x, p); a = fma(c1, x1, a); a = fma(c4, y2, a); y = fma(c3, y1, a)
 *     then x2 = x1, y2 = y1, x1 = x, y1 = y; each y replaces its sample, and the four state words go back to R + 16 * i
 *     (only when B > 0). The channels go one after the other (a channel's state is read when it starts and written when it
 *     ends), so the native does the same loads and stores of words in the same order and needs no assumption about
 *     overlaps of the sample ranges, the state and each other.
 * The function does nothing else to the local store (no stack frame) and writes only r2..r79 (the SPU ABI's volatile
 * registers); the three callers read none of them after the return (a flow check over the lifted code of the module).
 * The native leaves them alone; r0, r1 and r80.. are not touched by either.
 *
 * Why the lifted code is slow here. It does the float operations on whole quadwords although only the preferred slot
 * matters; the other three words hold whatever the rotations left there (other floats, integers) and often an exponent
 * of 255 or a result of FLT_MAX: the speculative runs fail and every operation then goes through spu__ln_fma_slow / spu__sf_sum
 * (the exact lane functions: 4 lanes of 64-bit arithmetic). Run 91: 179 + 192 + 19 + 27 + 58 samples of the audio thread were in
 * those helpers, called from this function and two like it (relocmod_00905b00, relocmod_008f4300 0x30).
 *
 * What the native does. The same operations on the preferred slot alone (the only words stored): each is the host's
 * float operation under FPCR round-toward-zero + flush-to-zero, and a result of magnitude at or above FLT_MAX (an operand of
 * exponent 255, or an overflow) is recomputed by the engine's exact lane function (spu__fm_lane, spu__fma_lane): the same rule the
 * lifted ARZ operations apply to a lane. Every result then has an exponent-0 -> +0 pass, as the lifted ops do.
 *
 * What it declines (before it writes anything; the lifted function then runs): N == 0 or over 4096; the descriptor, the
 * coefficients, the state or a sample range that is not word aligned or that reaches past the local store (the lifted
 * code would wrap or rotate within a quadword); a FPCR other than round-toward-zero + flush-to-zero.
 *
 * PS3_NATIVE_AUD (shared with aud_fdn_native.c): 1 (default) on, 0 off, 2 a check run: the call runs on a copy of the
 * local store, then the lifted function runs on the real one and the two stores are compared whole; the lifted result stays.
 * PS3_SPU_NATIVE=0 turns every native rewrite off. The stats line (every 4096 calls) counts the calls taken and declined
 * (by reason), the samples filtered and, in the check run, the calls compared and the ones that differ. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "spu_context.h"
#include "spu_helpers.h"
#include "aud_common.h"

#if defined(__aarch64__) && defined(__ARM_NEON)
static inline int bq_fp_ok(void) { return (spu__fpcr_get() & SPU_FPCR_RZFZ) == SPU_FPCR_RZFZ; }
#elif defined(__x86_64__)
#include <immintrin.h>
static inline int bq_fp_ok(void) { return (_mm_getcsr() & 0xE040u) == 0xE040u; }
#else
#error "aud_biquad_native.c: AArch64 or x86-64 (the replay test)"
#endif

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));
void relocmod_00907980_spu_func_00000030(spu_context* ctx);          /* the lifted function (the check run calls it) */

#define BQ_IMAGE 319u            /* relocmod_00907980 in relocmods_register.c (lift_post.py checks it) */
#define BQ_ENTRY 0x30u
#define BQ_MAXN  4096u

/* ------------------------------------------------------------------------------------------- single-slot SPU floats */
static inline float bits_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t f_bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
/* audio-fight 2026-11-27: the range test (|r| >= FLT_MAX or NaN: the exact lane function) and the exponent-0 -> +0 pass (+ 0.0f) on the float, so the recurrence y = f(y1, ...)
 * stays in the floating-point registers (see aud_float.h: AUD_OORF / aud_canon); the same two rules as before, no FMOV round trip per step */
#define OUT_OF_RANGE_F(r) (!(__builtin_fabsf(r) < 3.40282346638528859812e+38f))
static inline float canon_f(float r) { return r + 0.0f; }
static __attribute__((noinline, cold)) uint32_t s_fm_slow(uint32_t a, uint32_t b) { return spu__fm_lane(a, b); }
static __attribute__((noinline, cold)) uint32_t s_fma_slow(uint32_t a, uint32_t b, uint32_t c) { return spu__fma_lane(a, b, c, 0, 0); }
static inline __attribute__((always_inline)) uint32_t s_fm(uint32_t a, uint32_t b)
{
    const float r = bits_f(a) * bits_f(b);
    return f_bits(__builtin_expect(OUT_OF_RANGE_F(r), 0) ? bits_f(s_fm_slow(a, b)) : canon_f(r));
}
static inline __attribute__((always_inline)) uint32_t s_fma(uint32_t a, uint32_t b, uint32_t c)      /* a * b + c, one truncation */
{
    const float r = __builtin_fmaf(bits_f(a), bits_f(b), bits_f(c));
    return f_bits(__builtin_expect(OUT_OF_RANGE_F(r), 0) ? bits_f(s_fma_slow(a, b, c)) : canon_f(r));
}

/* ------------------------------------------------------------------------------------------------ local store words */
static inline uint32_t ld32(const uint8_t* ls, uint32_t a) { uint32_t v; memcpy(&v, ls + a, 4); return __builtin_bswap32(v); }
static inline void st32(uint8_t* ls, uint32_t a, uint32_t v) { v = __builtin_bswap32(v); memcpy(ls + a, &v, 4); }

enum { DECL_NONE = -1, DECL_ARGS = 0, DECL_ALIGN, DECL_RANGE, DECL_FPCR, DECL_N };
typedef struct { unsigned long long calls, native, samples, declined[DECL_N], cmp, bad; } Stat;
static Stat s_st;
static int s_mode = -1;
static AudLog s_log;
#define ADD(f, n) __atomic_fetch_add(&(f), (n), __ATOMIC_RELAXED)

/* the filter on the store `ls`: 1 = done, 0 = declined (nothing written; *why says why) */
static int bq_core(uint8_t* ls, uint32_t P, uint32_t Q, uint32_t R, uint32_t N, int* why, uint32_t* nsamples)
{
    *nsamples = 0;
    if (!N || N > BQ_MAXN) { *why = DECL_ARGS; return 0; }
    if (P >= SPU_LS_SIZE || Q >= SPU_LS_SIZE - 20u || R >= SPU_LS_SIZE) { *why = DECL_RANGE; return 0; }
    if ((Q & 3u) || (R & 3u)) { *why = DECL_ALIGN; return 0; }
    const uint8_t* d = ls + (P & ~15u);
    const uint32_t base = ld32(d, 0), A4 = (uint32_t)((d[12] << 8) | d[13]) << 2, B = (uint32_t)((d[14] << 8) | d[15]);
    if (base & 3u) { *why = DECL_ALIGN; return 0; }
    if ((uint64_t)R + 16ull * N > SPU_LS_SIZE) { *why = DECL_RANGE; return 0; }
    for (uint32_t i = 0; i < N; i++) {                         /* every channel's samples inside the store (the offsets wrap at 2^32) */
        const uint32_t start = base + i * A4;
        if (B && ((uint64_t)start + 4ull * B > SPU_LS_SIZE)) { *why = DECL_RANGE; return 0; }
    }
    const uint32_t c0 = ld32(ls, Q), c1 = ld32(ls, Q + 4), c2 = ld32(ls, Q + 8), c3 = ld32(ls, Q + 12), c4 = ld32(ls, Q + 16);
    uint32_t n = 0;
    for (uint32_t i = 0; i < N; i++) {
        const uint32_t sa = R + 16u * i, start = base + i * A4;
        uint32_t x1 = ld32(ls, sa), x2 = ld32(ls, sa + 4), y1 = ld32(ls, sa + 8), y2 = ld32(ls, sa + 12);
        for (uint32_t k = 0; k < B; k++) {
            const uint32_t a = start + 4u * k, x = ld32(ls, a);
            const uint32_t p = s_fm(c2, x2);
            uint32_t acc = s_fma(c0, x, p);
            acc = s_fma(c1, x1, acc);
            acc = s_fma(c4, y2, acc);
            const uint32_t y = s_fma(c3, y1, acc);
            st32(ls, a, y);
            x2 = x1; y2 = y1; x1 = x; y1 = y;
        }
        if (B) { st32(ls, sa, x1); st32(ls, sa + 4, x2); st32(ls, sa + 8, y1); st32(ls, sa + 12, y2); }
        n += B;
    }
    *nsamples = n;
    return 1;
}

static void stats(unsigned long long n)
{
    fprintf(stderr, "[aud-bq] 10s stats: %llu calls: native %llu (samples %llu), declined %llu (args %llu, align %llu, range %llu, fpcr %llu)", n,
            s_st.native, s_st.samples, s_st.calls - s_st.native, s_st.declined[DECL_ARGS], s_st.declined[DECL_ALIGN],
            s_st.declined[DECL_RANGE], s_st.declined[DECL_FPCR]);
    if (s_mode == 2) fprintf(stderr, ", check: compared %llu, differ %llu", s_st.cmp, s_st.bad);
    fputc('\n', stderr);
}

static _Thread_local int t_in_check;
static _Thread_local uint8_t* t_ls;

int aud_bq_hook(spu_context* ctx)
{
    int m = __atomic_load_n(&s_mode, __ATOMIC_ACQUIRE);
    if (__builtin_expect(m < 0, 0)) {
        m = aud_mode_from_env("BQ");
        int unset = -1;
        if (__atomic_compare_exchange_n(&s_mode, &unset, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            fprintf(stderr, "[aud-bq] native biquad filter bank (image %u at 0x%X): %s\n", BQ_IMAGE, BQ_ENTRY,
                    m == 2 ? "check run against the lifted function" : m ? "on" : "off");
    }
    if (!m || t_in_check) return 0;
    const unsigned long long call = __atomic_add_fetch(&s_st.calls, 1, __ATOMIC_RELAXED);
    if (aud_stats_due(&s_log, call)) stats(call);
    if (!bq_fp_ok()) { ADD(s_st.declined[DECL_FPCR], 1); return 0; }
    const u128* r = ctx->gpr;
    const uint32_t P = r[3]._u32[0], Q = r[4]._u32[0], R = r[5]._u32[0], N = r[6]._u32[0];
    int why = DECL_NONE;
    uint32_t ns = 0;
    if (m == 2) {                                             /* the native on a copy, then the lifted function on the real store */
        if (!t_ls && !(t_ls = (uint8_t*)malloc(SPU_LS_SIZE))) return 0;
        memcpy(t_ls, SPU_LS_BASE(ctx), SPU_LS_SIZE);
        if (!bq_core(t_ls, P, Q, R, N, &why, &ns)) { ADD(s_st.declined[why], 1); return 0; }
        t_in_check = 1;
        relocmod_00907980_spu_func_00000030(ctx);             /* returns here: its SPU_RET only publishes the link register */
        t_in_check = 0;
        ADD(s_st.cmp, 1);
        if (aud_first_run(&s_log)) fprintf(stderr, "[aud-bq] first check run: native and lifted function compared (%u channel(s))\n", N);
        if (memcmp(SPU_LS_BASE(ctx), t_ls, SPU_LS_SIZE)) {
            const unsigned long long nb = __atomic_add_fetch(&s_st.bad, 1, __ATOMIC_RELAXED);
            if (nb <= 12) fprintf(stderr, "[aud-bq] check DIFFER #%llu: N=%u P=%X Q=%X R=%X: local store differs\n", nb, N, P, Q, R);
        }
        return 1;
    }
    if (!bq_core(SPU_LS_BASE(ctx), P, Q, R, N, &why, &ns)) { ADD(s_st.declined[why], 1); return 0; }
    ADD(s_st.native, 1);
    ADD(s_st.samples, ns);
    if (aud_first_run(&s_log)) fprintf(stderr, "[aud-bq] first native run: %u channel(s), %u samples\n", N, ns);
    return 1;
}

__attribute__((constructor)) static void aud_bq_register(void)
{
    spu_native_register((int)BQ_IMAGE, BQ_ENTRY, aud_bq_hook);
}
