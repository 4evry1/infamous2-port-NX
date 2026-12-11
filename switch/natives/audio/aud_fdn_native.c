/* aud_fdn_native.c -- inFAMOUS 2 (BCES01143): the hottest loop of the audio SPURS group, natively.
 * Switch build only (switch/natives/audio/); written for this port, not derived from another project.
 *
 * Where it is. relocmod_0090ce80 (a relocatable module the audio SPURS thread streams in; image 322 in
 * relocmods_register.c) is a four-line feedback-delay-network reverb. Its big function 0x16D8 processes the lines in
 * chunks bounded by the wrap of each line's ring buffer, and a chunk is two loops: 0x2AF8, four samples a pass, then
 * 0x2DF8, one sample a pass for what is left. Run 91 of the console (hz-0.126, audio thread, 10000 samples) had 11% of
 * the thread inside 0x16D8 and two thirds of that, 7.3% of the thread, in the 4-sample loop (lifted lines 4886..5189 of the
 * generated relocmod_0090ce80/spu_recomp.c; the 1-sample loop and what follows it are 0.2%).
 *
 * What a pass of the 4-sample loop does (read off the lifted code; every statement below is checked bit for bit by the
 * replay test, switch/natives/audio/test/). Six unaligned streams are read, 16 bytes each, 4 consecutive floats:
 * the delay lines A, B, C, D (pointers r35, r34, r33, r32), the tap E (r37) and the input F (r39); each stream moves on
 * by 16 bytes a pass. A..D are transposed (4x4) so one vector is one time step over the four lines, x0..x3. Per time
 * step a one-pole low-pass per line runs with the vectors g = r87 and d = r88 and the state s = r86:
 *     y_t = g * x_t - d * y_(t-1)       (fm, then fms: the product exact, one truncation), y_-1 = s, s' = y_3.
 * y0..y3 are transposed back to A'..D' (4 time steps of one line) and mixed with the Householder matrix:
 *     sum = D' + (C' + (A' + B')),  ws = sum * r98 (-0.5),  q = (C' + (A' - B')) - D',  E' = q + E
 *     new A = ((A' + ws) + F), likewise B, C, D;  the lines are written back ROTATED:  [A] <- newB, [B] <- newC,
 *     [C] <- newD, [D] <- newA, and [E] <- E'.
 * Four counters (the word at struct + 8 of r80, r83, r82, r81) go up by 4 a pass: the samples done.
 * A pass ends the loop when r44 + 1 == r45 (r44 counts up from 0, r45 = the number of passes).
 *
 * What the native does. A hook sits at the head of the loop body (label loc_00002AF8, in the merged body of 0x16D8 and
 * in the standalone chunk): switch/scripts/lift_post.py puts a call of spu_native_entry(ctx, 0x2AF8) there. When it
 * is reached with n >= 2 passes to go, the native does n - 1 of them (or fewer: it stops before the first pass whose
 * values it does not take) and leaves the lifted code to run the rest, at least the last pass, from the same point:
 * it sets the registers the loop carries (r32..r35, r37, r39 + 16 per pass, r44 + 1 per pass, r86 = the state) and the
 * ones the loop head 0x2AE8 would have set (r36 = 8, r38 = the first counter's word, r40, r42), puts the counters in the
 * local store, and returns nonzero. The lifted code then runs the pass it was about to run, sees r44 + 1 == r45 and
 * leaves the loop with every temporary register the lifted loop leaves (those are the last pass's, so they are the
 * lifted code's own, not a model's). A hook that takes nothing (returns 0) changes nothing; a loop it declined for its geometry, constants or coefficients is
 * not looked at again at its later passes (t_skip).
 *
 * What it declines (before it writes anything): fewer than 2 passes to go (or over 2^20); the shuffle patterns r89..r92
 * or the mask register r85 not what the module builds (0x49C0.. / il(-1)); a stream or a counter that reaches past the
 * local store, is not disjoint from the others (a pass of the lifted loop would then see the writes of the one before:
 * the native does not model that) or touches a counter's quadword (see geom_ok), or a counter word that is not word aligned; g, d or the scale r98 above 2^6 in
 * magnitude (or Inf/NaN); a FPCR other than round-toward-zero + flush-to-zero (x86 test build: MXCSR 0xE040).
 * Per pass it stops (the lifted code runs the pass) when any loaded value or the state is above 2^30 in magnitude or
 * Inf/NaN: with g, d and r98 below 2^6 no operation of the pass can then reach 2^66, so the lifted code's speculative
 * float run (spu_fm_spec ...: it falls back when a result is FLT_MAX or beyond) would have succeeded too, and its
 * results are the plain operations under FPCR truncation + flush-to-zero with the +0 rule (a result with exponent 0 is
 * +0) applied to what is stored: a zero's sign never reaches a nonzero result, so the +0 rule needs no place but the
 * stored vectors and the state.
 *
 * PS3_NATIVE_AUD: 1 (default) on, 0 off, 2 a check run on the console: the hook takes nothing, but it runs the whole
 * loop (all n passes) on a copy of the local store and keeps the result; a second hook (0x2AF9, put after the loop's
 * back-branch) compares that copy with the real store and the carried registers when the lifted loop has finished.
 * PS3_SPU_NATIVE=0 turns every native rewrite off. The stats line (every 4096 calls) counts calls, passes taken,
 * declines by reason and, in the check run, the loops compared and the ones that differ.
 *
 * Out of scope here: the 1-sample loop 0x2DF8, the other loops of 0x16D8 (the next ones by samples are the lifted lines
 * 5560..5740 and 4360..4420), the other audio modules. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_context.h"
#include "spu_helpers.h"
#include "aud_common.h"

/* Three builds: AArch64 NEON (the Switch); x86-64 AVX2 + FMA (the replay test's default); and the NEON branch itself on x86
 * (AUD_NEON_SHIM, the replay test with NEON=1: neon_x86.h, switch/natives/audio/test/, gives the NEON intrinsics this file uses on
 * SSE/FMA with the Arm definitions, so the code the Switch runs is executed and compared with the lifted loop). */
#if (defined(__aarch64__) && defined(__ARM_NEON)) || defined(AUD_NEON_SHIM)
#define AUD_NEON 1
#ifdef AUD_NEON_SHIM
#include "neon_x86.h"
#endif
#elif defined(__AVX2__) && defined(__FMA__)
#define AUD_NEON 0
#else
#error "aud_fdn_native.c: AArch64 NEON (the Switch) or x86-64 AVX2 + FMA (the replay test)"
#endif

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));

#define AUD_IMAGE   322u            /* relocmod_0090ce80 in relocmods_register.c (lift_post.py checks it) */
#define AUD_LOOP    0x2AF8u         /* the loop body's head */
#define AUD_EXIT    0x2AF9u         /* not a code address: the key of the hook after the loop's back-branch */
#define AUD_MAXN    0x100000u       /* most passes one call takes */
#define AUD_LIM_IN  0x4E800000u     /* 2^30: data and state magnitude bits */
#define AUD_LIM_C   0x42800000u     /* 2^6: the coefficients' */

/* ------------------------------------------------------------------------------------------- vectors, both targets */
#if AUD_NEON
typedef float32x4_t v4;
typedef uint32x4_t u4;
static inline v4 v_ldbe(const uint8_t* p) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p))); }
static inline void v_stbe(uint8_t* p, v4 v) { vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v))); }
static inline v4 v_ldw(const uint32_t* w) { return vreinterpretq_f32_u32(vld1q_u32(w)); }
static inline void v_stw(uint32_t* w, v4 v) { vst1q_u32(w, vreinterpretq_u32_f32(v)); }
static inline v4 v_add(v4 a, v4 b) { return vaddq_f32(a, b); }
static inline v4 v_sub(v4 a, v4 b) { return vsubq_f32(a, b); }
static inline v4 v_mul(v4 a, v4 b) { return vmulq_f32(a, b); }
static inline v4 v_fms(v4 a, v4 b, v4 c) { return vfmaq_f32(vnegq_f32(c), a, b); }   /* a * b - c, one rounding */
static inline u4 v_abs(v4 v) { return vandq_u32(vreinterpretq_u32_f32(v), vdupq_n_u32(0x7FFFFFFFu)); }
static inline u4 u_max(u4 a, u4 b) { return vmaxq_u32(a, b); }
static inline uint32_t u_hmax(u4 a) { return vmaxvq_u32(a); }
static inline v4 v_flush(v4 v)    /* exponent 0 -> +0 (the SPU's only zero) */
{
    const uint32x4_t x = vreinterpretq_u32_f32(v);
    return vreinterpretq_f32_u32(vandq_u32(x, vtstq_u32(x, vdupq_n_u32(0x7F800000u))));
}
static inline void v_transpose(v4 a, v4 b, v4 c, v4 d, v4* o0, v4* o1, v4* o2, v4* o3)
{
    const float32x4x2_t t0 = vtrnq_f32(a, b), t1 = vtrnq_f32(c, d);
    *o0 = vcombine_f32(vget_low_f32(t0.val[0]), vget_low_f32(t1.val[0]));
    *o1 = vcombine_f32(vget_low_f32(t0.val[1]), vget_low_f32(t1.val[1]));
    *o2 = vcombine_f32(vget_high_f32(t0.val[0]), vget_high_f32(t1.val[0]));
    *o3 = vcombine_f32(vget_high_f32(t0.val[1]), vget_high_f32(t1.val[1]));
}
#ifdef AUD_NEON_SHIM
static inline int fp_mode_ok(void) { return (_mm_getcsr() & 0xE040u) == 0xE040u; }
#else
static inline int fp_mode_ok(void) { return (spu__fpcr_get() & SPU_FPCR_RZFZ) == SPU_FPCR_RZFZ; }
#endif
#else
#include <immintrin.h>
typedef __m128 v4;
typedef __m128i u4;
static inline v4 v_ldbe(const uint8_t* p)
{
    return _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)p),
                                             _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)));
}
static inline void v_stbe(uint8_t* p, v4 v)
{
    _mm_storeu_si128((__m128i*)p, _mm_shuffle_epi8(_mm_castps_si128(v),
                                                    _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)));
}
static inline v4 v_ldw(const uint32_t* w) { return _mm_loadu_ps((const float*)w); }
static inline void v_stw(uint32_t* w, v4 v) { _mm_storeu_ps((float*)w, v); }
static inline v4 v_add(v4 a, v4 b) { return _mm_add_ps(a, b); }
static inline v4 v_sub(v4 a, v4 b) { return _mm_sub_ps(a, b); }
static inline v4 v_mul(v4 a, v4 b) { return _mm_mul_ps(a, b); }
static inline v4 v_fms(v4 a, v4 b, v4 c) { return _mm_fmsub_ps(a, b, c); }
static inline u4 v_abs(v4 v) { return _mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7FFFFFFF)); }
static inline u4 u_max(u4 a, u4 b) { return _mm_max_epu32(a, b); }
static inline uint32_t u_hmax(u4 a)
{
    a = _mm_max_epu32(a, _mm_shuffle_epi32(a, 0x4E));
    a = _mm_max_epu32(a, _mm_shuffle_epi32(a, 0xB1));
    return (uint32_t)_mm_cvtsi128_si32(a);
}
static inline v4 v_flush(v4 v)
{
    const __m128i x = _mm_castps_si128(v);
    return _mm_castsi128_ps(_mm_andnot_si128(_mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128()), x));
}
static inline void v_transpose(v4 a, v4 b, v4 c, v4 d, v4* o0, v4* o1, v4* o2, v4* o3)
{
    _MM_TRANSPOSE4_PS(a, b, c, d);
    *o0 = a; *o1 = b; *o2 = c; *o3 = d;
}
static inline int fp_mode_ok(void) { return (_mm_getcsr() & 0xE040u) == 0xE040u; }
#endif

/* ------------------------------------------------------------------------------------------------ the loop kernel */
typedef struct { uint32_t a, b, c, d, e, f; } Ptrs;      /* byte addresses of the six streams */

/* up to nmax passes of the loop on the store `ls`, the state in *s (flushed on the way out); the passes done. A pass is
 * left to the lifted code (and nothing of it is done) when a loaded value or the state is out of the range above. */
static uint32_t fdn_kernel(uint8_t* ls, Ptrs* p, v4 g, v4 d, v4 w, v4* state, uint32_t nmax)
{
    v4 s = *state;
    uint32_t pa = p->a, pb = p->b, pc = p->c, pd = p->d, pe = p->e, pf = p->f, j = 0;
    for (; j < nmax; j++) {
        const v4 A = v_ldbe(ls + pa), B = v_ldbe(ls + pb), C = v_ldbe(ls + pc), D = v_ldbe(ls + pd);
        const v4 E = v_ldbe(ls + pe), F = v_ldbe(ls + pf);
        u4 m = u_max(u_max(v_abs(A), v_abs(B)), u_max(v_abs(C), v_abs(D)));
        m = u_max(m, u_max(u_max(v_abs(E), v_abs(F)), v_abs(s)));
        if (u_hmax(m) > AUD_LIM_IN) break;
        v4 x0, x1, x2, x3;
        v_transpose(A, B, C, D, &x0, &x1, &x2, &x3);
        const v4 y0 = v_fms(g, x0, v_mul(d, s));
        const v4 y1 = v_fms(g, x1, v_mul(d, y0));
        const v4 y2 = v_fms(g, x2, v_mul(d, y1));
        const v4 y3 = v_fms(g, x3, v_mul(d, y2));
        s = y3;
        v4 A2, B2, C2, D2;
        v_transpose(y0, y1, y2, y3, &A2, &B2, &C2, &D2);
        const v4 t1 = v_add(A2, B2), t2 = v_sub(A2, B2);
        const v4 t3 = v_add(C2, t1), t4 = v_add(C2, t2);
        const v4 sum = v_add(D2, t3), q = v_sub(t4, D2);
        const v4 ws = v_mul(sum, w);
        const v4 nB = v_add(v_add(B2, ws), F), nC = v_add(v_add(C2, ws), F);
        const v4 nD = v_add(v_add(D2, ws), F), nA = v_add(v_add(A2, ws), F);
        v_stbe(ls + pa, v_flush(nB));
        v_stbe(ls + pb, v_flush(nC));
        v_stbe(ls + pc, v_flush(nD));
        v_stbe(ls + pd, v_flush(nA));
        v_stbe(ls + pe, v_flush(v_add(q, E)));
        pa += 16; pb += 16; pc += 16; pd += 16; pe += 16; pf += 16;
    }
    *state = v_flush(s);
    p->a = pa; p->b = pb; p->c = pc; p->d = pd; p->e = pe; p->f = pf;
    return j;
}

/* ----------------------------------------------------------------------------------------- the call: checks, hand-over */
enum { DECL_NONE = -1, DECL_PASSES = 0, DECL_CONST, DECL_GEOM, DECL_COEF, DECL_FPCR, DECL_RANGE, DECL_N };
typedef struct { unsigned long long calls, native, passes, declined[DECL_N], cmp, bad, unver, skipped; } Stat;
static Stat s_st;
static int s_mode = -1;                                     /* PS3_NATIVE_AUD, PS3_NATIVE_AUD_FDN */
/* 1 in the check run (mode 2): the lifted loop's exit hook (0x2AF9) is only called then (patch_lifted.py guards the call with
 * it: run 93 had 2M idle calls of it). Set when the mode is read, at the first entry-hook call, which always comes before the
 * first exit. */
int g_aud_check;
static AudLog s_log;
#define ADD(f, n) __atomic_fetch_add(&(f), (n), __ATOMIC_RELAXED)

static uint32_t be32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
static void put_be32(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }

static void stats(unsigned long long n)
{
    fprintf(stderr, "[aud-fdn] 10s stats: %llu calls: native %llu (passes %llu), declined %llu (passes %llu, const %llu, geom %llu, coef %llu, fpcr %llu, range %llu), skipped %llu",
            n, s_st.native, s_st.passes, s_st.calls - s_st.native, s_st.declined[DECL_PASSES], s_st.declined[DECL_CONST],
            s_st.declined[DECL_GEOM], s_st.declined[DECL_COEF], s_st.declined[DECL_FPCR], s_st.declined[DECL_RANGE], s_st.skipped);
    if (s_mode == 2) fprintf(stderr, ", check: compared %llu, differ %llu, unverified %llu", s_st.cmp, s_st.bad, s_st.unver);
    fputc('\n', stderr);
}

static int aud_mode(void)
{
    int m = __atomic_load_n(&s_mode, __ATOMIC_ACQUIRE);
    if (__builtin_expect(m < 0, 0)) {
        m = aud_mode_from_env("FDN");
        int unset = -1;
        __atomic_store_n(&g_aud_check, m == 2, __ATOMIC_RELEASE);
        if (__atomic_compare_exchange_n(&s_mode, &unset, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            fprintf(stderr, "[aud-fdn] native 4-sample reverb loop (image %u at 0x%X): %s\n", AUD_IMAGE, AUD_LOOP,
                    m == 2 ? "check run against the lifted loop" : m ? "on" : "off");
    }
    return m;
}

typedef struct {
    Ptrs p;                 /* the streams' addresses, then after the passes */
    uint32_t cnt[4];        /* byte address of each counter word */
    uint32_t n;             /* passes to go */
} Geom;

/* the checks that do not depend on the data: 1 = ok */
static int geom_ok(const spu_context* ctx, Geom* g)
{
    const u128* r = ctx->gpr;
    const uint32_t sp[6] = { r[35]._u32[0], r[34]._u32[0], r[33]._u32[0], r[32]._u32[0], r[37]._u32[0], r[39]._u32[0] };
    const uint32_t n = r[45]._u32[0] - r[44]._u32[0];
    g->n = n;
    if (n < 2 || n > AUD_MAXN) return 0;
    uint32_t lo[10], len[10];
    for (int i = 0; i < 6; i++) {
        if (sp[i] >= SPU_LS_SIZE || (uint64_t)sp[i] + 16ull * n + 16 > SPU_LS_SIZE) return 0;
        lo[i] = sp[i]; len[i] = 16u * n;
    }
    const uint32_t cs[4] = { r[80]._u32[0], r[83]._u32[0], r[82]._u32[0], r[81]._u32[0] };
    for (int i = 0; i < 4; i++) {
        const uint32_t a = cs[i] + 8u;
        if ((a & 3u) || a >= SPU_LS_SIZE - 16u) return 0;
        g->cnt[i] = a; lo[6 + i] = a; len[6 + i] = 4;
    }
    for (int i = 0; i < 10; i++)
        for (int k = i + 1; k < 10; k++)
            if (lo[i] < lo[k] + len[k] && lo[k] < lo[i] + len[i]) return 0;
    /* A counter's quadword is read, changed and written back by the lifted code, and for r83, r82, r81 the read is before
     * the store of the stream B, C, D (lifted lines 5153 / 5165 / 5177 against 5159 / 5171 / 5183): a stream byte in that
     * quadword would be written back stale. The native does not model that: no stream may touch a counter's quadword. */
    for (int i = 0; i < 4; i++) {
        const uint32_t qlo = g->cnt[i] & ~15u, qhi = qlo + 16u;
        for (int k = 0; k < 6; k++) {
            const uint32_t slo = lo[k] & ~15u, shi = ((lo[k] + len[k] - 1u) | 15u) + 1u;
            if (qlo < shi && slo < qhi) return 0;
        }
    }
    g->p.a = sp[0]; g->p.b = sp[1]; g->p.c = sp[2]; g->p.d = sp[3]; g->p.e = sp[4]; g->p.f = sp[5];
    return 1;
}

static int consts_ok(const u128* r)
{
    static const uint32_t k89[4] = { 0x00010203u, 0x04050607u, 0x10111213u, 0x14151617u };
    static const uint32_t k90[4] = { 0x08090A0Bu, 0x0C0D0E0Fu, 0x18191A1Bu, 0x1C1D1E1Fu };
    static const uint32_t k91[4] = { 0x00010203u, 0x08090A0Bu, 0x10111213u, 0x18191A1Bu };
    static const uint32_t k92[4] = { 0x04050607u, 0x0C0D0E0Fu, 0x14151617u, 0x1C1D1E1Fu };
    for (int i = 0; i < 4; i++)
        if (r[89]._u32[i] != k89[i] || r[90]._u32[i] != k90[i] || r[91]._u32[i] != k91[i] || r[92]._u32[i] != k92[i] ||
            r[85]._u32[i] != 0xFFFFFFFFu) return 0;
    return 1;
}

static int coef_ok(const u128* r)
{
    for (int i = 0; i < 4; i++)
        if ((r[87]._u32[i] & 0x7FFFFFFFu) > AUD_LIM_C || (r[88]._u32[i] & 0x7FFFFFFFu) > AUD_LIM_C ||
            (r[98]._u32[i] & 0x7FFFFFFFu) > AUD_LIM_C) return 0;
    return 1;
}

/* what the loop leaves the registers it carries as after `k` passes (and the head 0x2AE8's own, so the lifted body can
 * go on from here), the counters in the store */
static void commit(spu_context* ctx, uint8_t* ls, const Geom* g, uint32_t k, v4 state, uint32_t cnt0)
{
    u128* r = ctx->gpr;
    for (int i = 0; i < 4; i++) {
        r[35]._u32[i] += 16u * k; r[34]._u32[i] += 16u * k; r[33]._u32[i] += 16u * k; r[32]._u32[i] += 16u * k;
        r[37]._u32[i] += 16u * k; r[39]._u32[i] += 16u * k; r[44]._u32[i] += k;
    }
    v_stw(r[86]._u32, state);
    put_be32(ls + g->cnt[0], cnt0 + 4u * k);
    for (int i = 1; i < 4; i++) put_be32(ls + g->cnt[i], be32(ls + g->cnt[i]) + 4u * k);
}
static void head_regs(spu_context* ctx)    /* r36, r40, r42, r38 as the loop head 0x2AE8 sets them */
{
    ctx->gpr[36] = spu_il(8);
    ctx->gpr[42] = spu_ai(ctx->gpr[80], 8);
    ctx->gpr[40] = spu_ls_read128(ctx, ctx->gpr[80]._u32[0] + ctx->gpr[36]._u32[0]);
    ctx->gpr[38] = spu_rotqby(ctx->gpr[40], ctx->gpr[42]);
}

/* the check run's record of what the whole loop should leave */
typedef struct {
    int valid;
    uint32_t r44_0, r45_0;      /* the loop it was recorded at (r44, r45 at its first hook call) */
    uint32_t n, k;
    uint32_t regs[7][4];        /* r35 r34 r33 r32 r37 r39 r44 after the loop */
    uint32_t state[4];
    uint8_t* ls;                /* a copy of the local store with the loop run on it */
} Shadow;
static _Thread_local Shadow t_sh;
/* a loop whose geometry, constants or coefficients the native declined stays declined: the lifted loop calls the hook again at
 * every pass, and the checks would only be repeated (r45 = the passes of the loop, r44 > the pass the decline was made at) */
static _Thread_local struct { int valid; uint32_t r44, r45; } t_skip;

int aud_fdn_hook(spu_context* ctx)
{
    const int mode = aud_mode();
    if (!mode) return 0;
    if (mode == 1 && t_skip.valid && t_skip.r45 == ctx->gpr[45]._u32[0] && ctx->gpr[44]._u32[0] > t_skip.r44) {
        ADD(s_st.skipped, 1);
        return 0;
    }
    const unsigned long long call = __atomic_add_fetch(&s_st.calls, 1, __ATOMIC_RELAXED);
    if (aud_stats_due(&s_log, call)) stats(call);
    if (mode == 2) {      /* the check run records once a loop (the lifted loop calls the hook again at every pass) */
        if (t_sh.valid && (ctx->gpr[45]._u32[0] != t_sh.r45_0 || ctx->gpr[44]._u32[0] <= t_sh.r44_0)) t_sh.valid = 0;
        if (t_sh.valid) return 0;
    }
    Geom g;
    int why = DECL_NONE;
    if (!geom_ok(ctx, &g)) why = g.n < 2 || g.n > AUD_MAXN ? DECL_PASSES : DECL_GEOM;
    else if (!consts_ok(ctx->gpr)) why = DECL_CONST;
    else if (!coef_ok(ctx->gpr)) why = DECL_COEF;
    else if (!fp_mode_ok()) why = DECL_FPCR;
    if (why != DECL_NONE) {
        ADD(s_st.declined[why], 1);
        if (mode == 1 && why != DECL_PASSES) { t_skip.valid = 1; t_skip.r44 = ctx->gpr[44]._u32[0]; t_skip.r45 = ctx->gpr[45]._u32[0]; }
        return 0;
    }
    t_skip.valid = 0;
    const v4 gc = v_ldw(ctx->gpr[87]._u32), dc = v_ldw(ctx->gpr[88]._u32), wc = v_ldw(ctx->gpr[98]._u32);
    v4 state = v_ldw(ctx->gpr[86]._u32);
    const uint32_t cnt0 = ctx->gpr[38]._u32[0];
    uint8_t* const ls = SPU_LS_BASE(ctx);
    if (mode == 2) {                                    /* run it all on a copy; the exit hook compares */
        if (!t_sh.ls && !(t_sh.ls = (uint8_t*)malloc(SPU_LS_SIZE))) return 0;
        memcpy(t_sh.ls, ls, SPU_LS_SIZE);
        Ptrs p = g.p;
        const uint32_t k = fdn_kernel(t_sh.ls, &p, gc, dc, wc, &state, g.n);
        t_sh.valid = 1; t_sh.n = g.n; t_sh.k = k; t_sh.r44_0 = ctx->gpr[44]._u32[0]; t_sh.r45_0 = ctx->gpr[45]._u32[0];
        if (k == g.n) {
            spu_context* c = ctx;                      /* the registers the loop will carry, off a copy of them */
            for (int i = 0; i < 4; i++) {
                t_sh.regs[0][i] = c->gpr[35]._u32[i] + 16u * k; t_sh.regs[1][i] = c->gpr[34]._u32[i] + 16u * k;
                t_sh.regs[2][i] = c->gpr[33]._u32[i] + 16u * k; t_sh.regs[3][i] = c->gpr[32]._u32[i] + 16u * k;
                t_sh.regs[4][i] = c->gpr[37]._u32[i] + 16u * k; t_sh.regs[5][i] = c->gpr[39]._u32[i] + 16u * k;
                t_sh.regs[6][i] = c->gpr[44]._u32[i] + k;
            }
            v_stw(t_sh.state, state);
            put_be32(t_sh.ls + g.cnt[0], cnt0 + 4u * k);
            for (int i = 1; i < 4; i++) put_be32(t_sh.ls + g.cnt[i], be32(t_sh.ls + g.cnt[i]) + 4u * k);
        }
        return 0;
    }
    Ptrs p = g.p;
    const uint32_t k = fdn_kernel(ls, &p, gc, dc, wc, &state, g.n - 1u);
    if (!k) { ADD(s_st.declined[DECL_RANGE], 1); return 0; }
    commit(ctx, ls, &g, k, state, cnt0);
    head_regs(ctx);
    ADD(s_st.native, 1);
    ADD(s_st.passes, k);
    if (aud_first_run(&s_log)) fprintf(stderr, "[aud-fdn] first native run: %u passes (%u samples) of a %u-pass loop\n", k, 4u * k, g.n);
    return 1;
}

/* the hook after the loop's back-branch: only the check run has anything to do */
int aud_fdn_exit(spu_context* ctx)
{
    if (aud_mode() != 2 || !t_sh.valid) return 0;
    t_sh.valid = 0;
    if (t_sh.k != t_sh.n) { ADD(s_st.unver, 1); return 0; }
    const u128* r = ctx->gpr;
    int bad = 0;
    for (int i = 0; i < 4; i++)
        bad |= r[35]._u32[i] != t_sh.regs[0][i] || r[34]._u32[i] != t_sh.regs[1][i] || r[33]._u32[i] != t_sh.regs[2][i] ||
               r[32]._u32[i] != t_sh.regs[3][i] || r[37]._u32[i] != t_sh.regs[4][i] || r[39]._u32[i] != t_sh.regs[5][i] ||
               r[44]._u32[i] != t_sh.regs[6][i] || r[86]._u32[i] != t_sh.state[i];
    const int ls_bad = memcmp(SPU_LS_BASE(ctx), t_sh.ls, SPU_LS_SIZE) != 0;
    ADD(s_st.cmp, 1);
    if (aud_first_run(&s_log)) fprintf(stderr, "[aud-fdn] first check run: native and lifted loop compared (%u passes)\n", t_sh.n);
    if (bad || ls_bad) {
        const unsigned long long nb = __atomic_add_fetch(&s_st.bad, 1, __ATOMIC_RELAXED);
        if (nb <= 12) fprintf(stderr, "[aud-fdn] check DIFFER #%llu (%u passes): registers %s, local store %s\n", nb, t_sh.n,
                              bad ? "differ" : "same", ls_bad ? "differs" : "same");
    }
    return 0;
}

/* ---- PS3_AUD_NOREVERB (default off): the reverb module's whole job is skipped ------------------------------------------------------------
 * The merged body of 0x16D8 (the module's one real function; the entries 0x0..0x1C only set constants and call it through 0x16C8) has an own
 * "nothing to do" exit: after reading the buffer header of its argument it tests the halfword at byte 12 (the valid-frame count, by the look of an
 * AkAudioBuffer: pData, channel mask, uMaxFrames at 10, uValidFrames at 12) and, when it is 0, jumps to the epilogue loc_000042D0 (stack restored,
 * return) before any DMA, loop or state write. patch_lifted.py noreverb puts one statement before that test: `if (aud_noreverb_skip()) goto
 * loc_000042D0;`, so with PS3_AUD_NOREVERB=1 every call of the reverb takes that exit. Nothing of the effect runs: no delay-line DMA, no 4-sample /
 * 1-sample / all-pass loop, no coefficient code (0xB50). The module's buffers and delay memory stay as they were (valid, just not advanced) and the
 * dry path is not touched; what the effect would have written into its output is not written (see RESULT.md for what that means to the ear).
 * The value is read once, at the first reverb call; one stderr line then, and a count line every 10 s. */
static int s_noreverb = -1;
static AudLog s_nrv_log;
static unsigned long long s_nrv_calls;

int aud_noreverb_skip(void)
{
    int on = __atomic_load_n(&s_noreverb, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char* e = getenv("PS3_AUD_NOREVERB");
        on = e && e[0] && e[0] != '0';
        __atomic_store_n(&s_noreverb, on, __ATOMIC_RELAXED);
        if (on) fprintf(stderr, "[aud-reverb] PS3_AUD_NOREVERB=1: the reverb module (relocmod_0090ce80, image 322, function 0x16D8) is skipped at its no-frames exit, its buffers are left as they are\n");
    }
    if (!on) return 0;
    const unsigned long long n = __atomic_add_fetch(&s_nrv_calls, 1, __ATOMIC_RELAXED);
    if (aud_stats_due(&s_nrv_log, n)) fprintf(stderr, "[aud-reverb] 10s stats: %llu reverb call(s) skipped so far\n", n);
    return 1;
}

__attribute__((constructor)) static void aud_fdn_register(void)
{
    spu_native_register((int)AUD_IMAGE, AUD_LOOP, aud_fdn_hook);
    spu_native_register((int)AUD_IMAGE, AUD_EXIT, aud_fdn_exit);
}
