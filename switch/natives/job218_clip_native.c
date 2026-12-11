/* job218_clip_native.c -- inFAMOUS 2 (BCES01143): the clip sampler of the character-animation job 218 (jobmod_ab654d30fd90_efe70,
 * LS 0x18EC0), natively -- Sony's Edge Animation "evaluate" of one compressed clip (frame set) at one time into a pose slot:
 * constant / animated rotations (48-bit smallest-three, slerp), translations, scales (variable-width bit codec, lerp) and float
 * channels, with the per-track key search over n-bit key masks.
 *
 * Ported from SamiEnazi/infamous2-port natives/spu/job218_clip_native.c (v0.6.4, commit 6958eb6), the sampler itself unchanged (the
 * code from the "shared pieces" to clip_core). Switch build only (switch/natives/: the PC build compiles every C file of natives/spu).
 * Changes for this port: the entry, the check run (every register of the ABI and the whole local store, against the lifted
 * function) and the statistics are rewritten for this tree (PS3_NATIVE_J218_CLIP, a first-use line, a stats line every 10 s, the
 * declines counted by reason, an FPCR test, thread-local state allocated on first use); clip_core reports why it declined.
 *
 * Original licence (MIT), kept as it requires:
 * Copyright (c) 2026 Sami Enazi
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files
 * (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge,
 * publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do
 * so, subject to the following conditions: The above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
 * BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * Upstream's description of the sampler:
 * Spec: work/bench/job218-decoders-spec.md; this is a line-for-line port of the reference
 * work/bench/emu218/clipref.py, which is bit-exact on all 811 recorded calls (and its native simulation on
 * all 102 recorded jobs). Integer / bit-stream work in plain C (128-bit masks as unsigned __int128); every
 * float op is the engine's exact SPU helper (per lane, lane 0 of a splat), in the reference's order.
 * Padding tracks are computed and stored, in each decoder's store order (spec 8.3).
 * The call's scratch stack [sp-0x6E0, sp-0x300) is declared dead to the job replay; the lr slot sp+0x10
 * and the r80..r127 save area [sp-0x300, sp) are written as the SPU does.
 * The integer work (key search, pointers, bit fields) per track; the float work over the 4 tracks of a group
 * in SIMD lanes (as the SPU code), speculative with the per-op exact form as the fallback.
 *
 * What it replaces. The hook is at the entry of 0x18EC0 (switch/natives-switch.txt; r3 = pose, r4 = float channels, r5 = clip header,
 * r6 = clip data, r7 = frame count n, r8 = frame f, r9 = fraction): a stub that saves eight registers, sets r126 and goes on at 0x18F08, the
 * sampler, which calls the five decoders (0x1A570, 0x19A20, 0x1C510, 0x1B5F0, 0x1D4D0, 0x1CBB0) in a fixed order. A call the native takes
 * does what the lifted function does to the local store (the pose and channel slots, the caller's lr slot sp+0x10, the r80..r127 save area
 * below sp; the scratch window [sp-0x6E0, sp-0x300) is dead, see spu_native_dead_ls) and leaves every register the caller can see as the
 * lifted function leaves it: r0, r1 and r80..r127 are restored by the lifted code, so unchanged. The registers r2..r79 are not computed: the
 * lifted code leaves its temporaries there, the native leaves them as they were. j218clip/live18ec0.py (liveproof.py of
 * switch/natives/job218_test, whole-module liveness) shows that none of them is read after either call site returns, apart from the
 * vararg spill of the assertion printf (0x1DBB0 / 0x4BB8, which ends in a stop 0x3FFF).
 * Anything it does not model declines before it writes (counted by reason below): a FPCR other than round-toward-zero + flush-to-zero, a
 * misaligned pose / header / rotation table, a frame beyond the count, more than 128 frames, a flags word other than the one the game
 * ships, a track count over 0x1000, stores that would leave the local store, a stack pointer too low or less than 0x420 bytes of stack
 * space left (word 1 of r1: the lifted driver halts there), and (clip_plan / clip_overlap, written for this port) a call whose pose or
 * channel stores meet what it reads, each other, its own frame [sp-0x6E0, sp+0x20) or the constants pool 0x1E100..0x1E4FF: the lifted code
 * then runs and decides (it reads the caller's lr slot to return through, and its own scratch). The input ranges are computed from the
 * same integer arithmetic as the decoders (key masks, key and start / end positions, field widths), so they follow what is read, not only
 * what the header declares.
 *
 * PS3_NATIVE_J218_CLIP: unset or 0 off (default: the lifted sampler runs, nothing is printed), 1 on, 2 a check run: the native runs on a copy of the local store, the
 * lifted function on the real one, the two stores are compared whole outside the dead window and r0, r1, r80..r127 against their values on
 * entry; the lifted result is what stays. PS3_SPU_NATIVE=0 turns every native rewrite off. The first call prints one line; a stats line
 * follows every 10 s (calls, native, declined by reason, the groups that left the speculative float form, in a check run the compared and
 * differing calls). A check run prints the first 8 differences. The first call that reaches the native also runs a self-test (six small
 * clips, job218_clip_selftest.inc, with the bytes the lifted function leaves for them on the host); a native that does not reproduce them on
 * this CPU switches itself off with one line (PS3_NATIVE_J218_CLIP_SELFTEST=0 skips the test). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#include "spu_context.h"
#include "spu_helpers.h"
#include "spu_jobrec.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));
void jobmod_ab654d30fd90_efe70_spu_func_00018EC0(spu_context* ctx);   /* the lifted function (check run) */

#define J218CLIP_IMAGE 218        /* jobmod_ab654d30fd90_efe70 */
#define J218CLIP_ADDR  0x18EC0u

/* why a call was declined (counted) */
enum { DECL_NONE = 0, DECL_ARGS, DECL_SP, DECL_FLAGS, DECL_COUNT, DECL_ALIGN, DECL_RANGE, DECL_FPCR, DECL_OVERLAP, DECL_N };

typedef unsigned __int128 u128i;
#define ALL128 (~(u128i)0)

/* ---- exact SPU float ops on one lane ---- */
static inline u128 S(uint32_t x) { u128 v; v._u32[0] = v._u32[1] = v._u32[2] = v._u32[3] = x; return v; }
#define ONE   0x3F800000u
#define HALF  0x3F000000u
#define MONE  0xBF800000u
#define SQ2   0x3FB504F3u
#define NSQ2H 0xBF3504F3u
#define A0 0x3FC90FDAu
#define A1 0x3E5BBFCAu
#define A2 0x3DB63A9Eu
#define A3 0x3D4D8392u
#define S1 0xBE2AAAABu
#define S2 0x3C088887u
#define S3 0xB9500C03u
#define S4 0x3638B94Fu
#define LIN 0x3F7FBE77u

/* ---- LS access, wrapping like the SPU ---- */
#ifdef J218CLIP_TEST_RD
#define RDH(a, n) J218CLIP_TEST_RD((a), (n))              /* host test only (j218clip/h): every read of the store, checked against the plan */
#else
#define RDH(a, n) ((void)0)
#endif
static inline uint32_t B8(const uint8_t* L, uint32_t a) { RDH(a, 1); return L[a & 0x3FFFFu]; }
static inline uint32_t U16(const uint8_t* L, uint32_t a) { return B8(L, a) << 8 | B8(L, a + 1); }
static inline uint32_t U32(const uint8_t* L, uint32_t a) { return B8(L, a) << 24 | B8(L, a + 1) << 16 | B8(L, a + 2) << 8 | B8(L, a + 3); }
static inline void SQ4(uint8_t* L, uint32_t a, const uint32_t w[4])
{
    uint8_t* p = L + (a & 0x3FFF0u);
    for (int k = 0; k < 4; k++) { p[4 * k] = (uint8_t)(w[k] >> 24); p[4 * k + 1] = (uint8_t)(w[k] >> 16); p[4 * k + 2] = (uint8_t)(w[k] >> 8); p[4 * k + 3] = (uint8_t)w[k]; }
}
static inline void SW(uint8_t* L, uint32_t a, uint32_t w)
{
    uint8_t* p = L + (a & 0x3FFFCu);
    p[0] = (uint8_t)(w >> 24); p[1] = (uint8_t)(w >> 16); p[2] = (uint8_t)(w >> 8); p[3] = (uint8_t)w;
}
/* the 128 bits of the LS bit string starting at bit address c (MSB first) */
static inline u128i bits128(const uint8_t* L, uint32_t c)
{
    const uint32_t a = c >> 3, sh = c & 7u;
    u128i hi = 0;
    uint32_t b16;
    RDH(a, 17);
    if (a + 17u <= SPU_LS_SIZE) {
        uint64_t x, y; memcpy(&x, L + a, 8); memcpy(&y, L + a + 8, 8);
        hi = (u128i)__builtin_bswap64(x) << 64 | __builtin_bswap64(y);
        b16 = L[a + 16];
    } else {
        for (uint32_t k = 0; k < 16; k++) hi = hi << 8 | B8(L, a + k);
        b16 = B8(L, a + 16);
    }
    return sh ? (hi << sh) | (u128i)(b16 >> (8u - sh)) : hi;
}
static inline uint32_t top32(u128i w, uint32_t sh) { return (uint32_t)((w << sh) >> 96); }
/* u16 number j of the 8-byte index group at base, rotqby semantics (wraps inside the quad) */
static inline uint32_t u16q(const uint8_t* L, uint32_t base, uint32_t j)
{
    const uint32_t q = base & ~15u, o = (base + 2u * j) & 15u;
    return B8(L, q + o) << 8 | B8(L, q + ((o + 1u) & 15u));
}
static inline int popc128(u128i x) { return __builtin_popcountll((uint64_t)x) + __builtin_popcountll((uint64_t)(x >> 64)); }
static inline int ctz128(u128i x) { const uint64_t lo = (uint64_t)x; return lo ? __builtin_ctzll(lo) : 64 + __builtin_ctzll((uint64_t)(x >> 64)); }
static inline int clz128(u128i x) { const uint64_t hi = (uint64_t)(x >> 64); return hi ? __builtin_clzll(hi) : 64 + __builtin_clzll((uint64_t)x); }

/* ---- shared pieces (clipref.py), vectorised: lane j = track j of a group of 4 ----
 * Every float op is the engine's exact SPU helper; X* below take a constant `spec`: 1 = the speculative form
 * (one range verdict for the whole group, spu_helpers.h), 0 = the per-op exact form (the fallback when the
 * verdict fails). In the speculative pass only, lanes whose values are discarded or multiplied by +0 get a
 * harmless input (marked SANITISE): the near-identical rotations of a slerp (lin lanes never use acos/sin),
 * the zero / denormal s of the w reconstruction (w = (..) * s = +0 whatever the rsqrt estimate was). */
#define XFM(a, b)      (spec ? spu_fm_spec((a), (b), acc) : spu_fm((a), (b)))
#define XFA(a, b)      (spec ? spu_fa_spec((a), (b), acc) : spu_fa((a), (b)))
#define XFS(a, b)      (spec ? spu_fs_spec((a), (b), acc) : spu_fs((a), (b)))
#define XFMA(a, b, c)  (spec ? spu_fma_spec((a), (b), (c), acc) : spu_fma((a), (b), (c)))
#define XFNMS(a, b, c) (spec ? spu_fnms_spec((a), (b), (c), acc) : spu_fnms((a), (b), (c)))
static inline u128 V4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { u128 v; v._u32[0] = a; v._u32[1] = b; v._u32[2] = c; v._u32[3] = d; return v; }
static inline u128 VA(const uint32_t x[4]) { return V4(x[0], x[1], x[2], x[3]); }
static inline u128 VEQ0(u128 x) { u128 m; for (int i = 0; i < 4; i++) m._u32[i] = x._u32[i] == 0 ? 0xFFFFFFFFu : 0u; return m; }
static inline u128 VEXP0(u128 x) { u128 m; for (int i = 0; i < 4; i++) m._u32[i] = (x._u32[i] & 0x7F800000u) == 0 ? 0xFFFFFFFFu : 0u; return m; }
#define ONEV S(ONE)

static inline __attribute__((always_inline)) u128 v_rnr(const int spec, spu_spec_acc* acc, u128 x)
{
    const u128 r = spu_fi(x, spu_frest(x));
    return XFMA(XFNMS(x, r, ONEV), r, r);
}
static inline __attribute__((always_inline)) u128 v_wfrom(const int spec, spu_spec_acc* acc, u128 a, u128 b, u128 c, int clamp)
{
    u128 s = XFNMS(c, c, XFNMS(b, b, XFNMS(a, a, ONEV)));
    if (clamp) s = spu_selb(s, S(0), spu_fcgt_lean(S(0), s));
    const u128 se = spec ? spu_selb(s, ONEV, VEXP0(s)) : s;            /* SANITISE: s = 0 -> w = +0 anyway */
    const u128 y = spu_fi(se, spu_frsqest(se)), h = XFM(s, y), y2 = XFM(y, S(HALF));
    return XFM(XFMA(y2, XFNMS(h, y, ONEV), y), s);
}
/* reorder (a,b,c,w) by each lane's idx (q(0x1E300 + 16*idx)): idx 0 (w,a,b,c) 1 (a,w,b,c) 2 (a,b,w,c) 3 (a,b,c,w) */
static inline void v_reorder(u128 a, u128 b, u128 c, u128 w, u128 idx, u128 out[4])
{
    u128 i0, i1, i2;
    for (int j = 0; j < 4; j++) {
        const uint32_t x = idx._u32[j] & 3u;
        i0._u32[j] = x == 0 ? ~0u : 0u; i1._u32[j] = x == 1 ? ~0u : 0u; i2._u32[j] = x == 2 ? ~0u : 0u;
    }
    out[0] = spu_selb(a, w, i0);
    out[1] = spu_selb(spu_selb(b, w, i1), a, i0);
    out[2] = spu_selb(spu_selb(c, w, i2), b, spu_or(i0, i1));
    out[3] = spu_selb(w, c, spu_or(spu_or(i0, i1), i2));
}
/* 48-bit smallest-three quaternions of 4 lanes -> out[k] = component k across the lanes */
static inline __attribute__((always_inline)) void v_deq48(const int spec, spu_spec_acc* acc, const uint32_t h0[4], const uint32_t w1[4], u128 out[4])
{
    const u128 b15 = V4((w1[0] >> 17) & 0x7FFFu, (w1[1] >> 17) & 0x7FFFu, (w1[2] >> 17) & 0x7FFFu, (w1[3] >> 17) & 0x7FFFu);
    const u128 c15 = V4((w1[0] >> 2) & 0x7FFFu, (w1[1] >> 2) & 0x7FFFu, (w1[2] >> 2) & 0x7FFFu, (w1[3] >> 2) & 0x7FFFu);
    const u128 a = XFMA(spu_cuflt(VA(h0), 140), S(SQ2), S(NSQ2H));
    const u128 b = XFMA(spu_cuflt(b15, 140), S(SQ2), S(NSQ2H));
    const u128 c = XFMA(spu_cuflt(c15, 140), S(SQ2), S(NSQ2H));
    v_reorder(a, b, c, v_wfrom(spec, acc, a, b, c, 0), VA(w1), out);
}
static inline void read6(const uint8_t* L, uint32_t p, uint32_t* h0, uint32_t* w1)
{
    *h0 = B8(L, p) << 8 | B8(L, p + 1);
    *w1 = B8(L, p + 2) << 24 | B8(L, p + 3) << 16 | B8(L, p + 4) << 8 | B8(L, p + 5);
}
typedef struct { uint32_t s, e, m; } Fld;
static inline void desc_fields(uint32_t D, Fld f[3])
{
    f[0].s = (D >> 31) & 1u; f[0].e = (D >> 27) & 15u; f[0].m = (D >> 22) & 31u;
    f[1].s = (D >> 21) & 1u; f[1].e = (D >> 17) & 15u; f[1].m = (D >> 12) & 31u;
    f[2].s = (D >> 11) & 1u; f[2].e = (D >> 7) & 15u;  f[2].m = (D >> 2) & 31u;
}
static inline uint32_t rot32(uint32_t x, uint32_t n) { n &= 31u; return n ? (x << n | x >> (32u - n)) : x; }
static inline uint32_t kmask(uint32_t k) { return k ? 0xFFFFFFFFu >> (32u - k) : 0u; }
static inline uint32_t shl32(uint32_t x, uint32_t n) { n &= 63u; return n < 32u ? x << n : 0u; }
static inline uint32_t sra32(uint32_t x, uint32_t n) { n &= 63u; if (n > 31u) n = 31u; return (uint32_t)((int32_t)x >> n); }
/* the variable-width field codec (spec 3.3): the integer half per lane, the float half (fixed point) per vector */
typedef struct { uint32_t isf[4], fbits[4], iv[4], mxi[4]; } Dec;
static inline void dec_int(Dec* d, int j, uint32_t w32, uint32_t s, uint32_t e, uint32_t m)
{
    uint32_t x = rot32(w32, s); const uint32_t sign = x & kmask(s);
    x = rot32(x, e); const uint32_t E = x & kmask(e);
    x = rot32(x, m); const uint32_t Mt = x & kmask(m);
    if (e) {           /* mini float: plain bit assembly */
        d->isf[j] = ~0u; d->fbits[j] = ((E + 128u - shl32(1u, e - 1u)) << 23) | shl32(Mt, (23u - m) & 63u) | (sign << 31);
        d->iv[j] = 0; d->mxi[j] = 1;
    } else {           /* fixed point: csflt(Mt with the sign as the two's-complement top bit) * 1/(2^m - 1) */
        const uint32_t sh = (31u - m) & 63u;
        d->isf[j] = 0; d->fbits[j] = 0;
        d->iv[j] = Mt | sra32(sign << 31, sh);
        d->mxi[j] = sh < 32u ? 0x7FFFFFFFu >> sh : 0u;
    }
}
static inline __attribute__((always_inline)) u128 dec_float(const int spec, spu_spec_acc* acc, const Dec* d)
{
    const u128 mx = spu_cuflt(VA(d->mxi), 155), mx0 = VEQ0(mx);
    const u128 rc = spu_selb(v_rnr(spec, acc, spu_selb(mx, ONEV, mx0)), S(0), mx0);   /* mx == 0 -> rc = 0 */
    return spu_selb(XFM(spu_csflt(VA(d->iv), 155), rc), VA(d->fbits), VA(d->isf));
}
typedef struct { int Kb, Kt, pf, nf; } Keys;
static inline Keys key_frames(u128i W, u128i mN, u128i mF)
{
    Keys k;
    k.Kt = popc128(W & mN); k.Kb = popc128(W & mF);
    const u128i lo = W & mF;
    const int last = lo ? 127 - ctz128(lo) : -1;
    const u128i hi = (W & mN & ~mF) | ~mN;
    const int first = hi ? clz128(hi) : 128;
    k.pf = last + 1; k.nf = first + 1;
    return k;
}
static inline __attribute__((always_inline)) void v_interp(const int spec, spu_spec_acc* acc, u128 frac, const uint32_t dtA[4], const uint32_t dtB[4], u128* t, u128* omt)
{
    const u128 fA = spu_cuflt(VA(dtA), 155), fB = spu_cuflt(VA(dtB), 155);
    const u128 span = XFA(fA, fB);
    *t = XFM(XFA(frac, fA), v_rnr(spec, acc, span));
    *omt = XFS(ONEV, *t);
}
static inline __attribute__((always_inline)) u128 v_sin(const int spec, spu_spec_acc* acc, u128 x)
{
    const u128 x2 = XFM(x, x);
    return XFM(XFMA(XFMA(XFMA(XFMA(S(S4), x2, S(S3)), x2, S(S2)), x2, S(S1)), x2, ONEV), x);
}
static inline __attribute__((always_inline)) void v_slerp(const int spec, spu_spec_acc* acc, const u128 A[4], const u128 Bq[4], u128 t, u128 omt, u128 out[4])
{
    const u128 d = XFMA(A[3], Bq[3], XFMA(A[2], Bq[2], XFMA(A[1], Bq[1], XFM(A[0], Bq[0]))));
    const u128 sg = spu_selb(ONEV, S(MONE), spu_fcgt_lean(S(0), d));
    const u128 ad = XFM(d, sg);
    const u128 lin = spu_fcgt_lean(ad, S(LIN));
    const u128 adt = spec ? spu_selb(ad, S(HALF), lin) : ad;                /* SANITISE: lin lanes take (omt, t) */
    const u128 p = XFNMS(adt, XFNMS(adt, XFNMS(adt, XFM(adt, S(A3)), S(A2)), S(A1)), S(A0));
    const u128 e = XFS(ONEV, adt);
    const u128 y = spu_fi(e, spu_frsqest(e));
    const u128 th = XFM(p, XFNMS(y, adt, y));
    const u128 sth = v_sin(spec, acc, th), sa = v_sin(spec, acc, XFM(omt, th)), sb = v_sin(spec, acc, XFM(t, th));
    const u128 ri = spu_fi(sth, spu_frest(sth));
    const u128 kA = spu_selb(XFM(sa, ri), omt, lin), kB = spu_selb(XFM(sb, ri), t, lin);
    for (int k = 0; k < 4; k++) out[k] = XFMA(XFM(Bq[k], sg), kB, XFM(A[k], kA));
}
static inline __attribute__((always_inline)) u128 v_lerp(const int spec, spu_spec_acc* acc, u128 a, u128 b, u128 t) { return XFNMS(a, t, XFMA(b, t, a)); }
/* component vectors (k across lanes) -> lane j's quad */
static inline void lanes_out(const u128 v[4], uint32_t out[4][4])
{
    for (int j = 0; j < 4; j++) for (int k = 0; k < 4; k++) out[j][k] = v[k]._u32[j];
}
static unsigned long long s_fail;
#define RUN2(call) do { spu_spec_acc av_ = SPU_SPEC_INIT(); { const int spec = 1; spu_spec_acc* acc = &av_; (void)spec; call; } \
    if (!SPU_SPEC_OK(av_)) { __atomic_add_fetch(&s_fail, 1, __ATOMIC_RELAXED); const int spec = 0; spu_spec_acc dummy_ = SPU_SPEC_INIT(); spu_spec_acc* acc = &dummy_; (void)spec; (void)acc; call; } } while (0)

/* ---- the leaves ---- */
static inline __attribute__((always_inline)) void g1A570(const int spec, spu_spec_acc* acc, const uint32_t h0[8], const uint32_t w1[8], uint32_t q[8][4])
{
    for (int half = 0; half < 2; half++) {
        u128 o[4]; v_deq48(spec, acc, h0 + 4 * half, w1 + 4 * half, o);
        uint32_t r[4][4]; lanes_out(o, r);
        memcpy(q[4 * half], r, sizeof r);
    }
}
static void c_1A570(uint8_t* L, uint32_t pose, uint32_t data, uint32_t n, uint32_t idx)
{
    static const int order[8] = {3, 6, 1, 7, 5, 0, 4, 2};
    data &= ~15u; idx &= ~15u;
    for (uint32_t g = 0; g < ((n + 7u) >> 3); g++) {
        uint32_t h0[8], w1[8], q[8][4];
        for (uint32_t k = 0; k < 8; k++) read6(L, data + 6u * (8u * g + k), &h0[k], &w1[k]);
        RUN2(g1A570(spec, acc, h0, w1, q));
        for (int kk = 0; kk < 8; kk++) {
            const uint32_t i = 8u * g + (uint32_t)order[kk];
            SQ4(L, pose + 48u * U16(L, idx + 2u * i), q[order[kk]]);
        }
    }
}
typedef struct { u128i mN, mF; uint32_t f, frac, n; } Com;
static inline __attribute__((always_inline)) void g19A20(const int spec, spu_spec_acc* acc, u128 frac, const uint32_t dtA[4], const uint32_t dtB[4],
                                                         const uint32_t ha[4], const uint32_t wa[4], const uint32_t hb[4], const uint32_t wb[4], uint32_t res[4][4])
{
    u128 t, omt, qa[4], qb[4], o[4];
    v_interp(spec, acc, frac, dtA, dtB, &t, &omt);
    v_deq48(spec, acc, ha, wa, qa);
    v_deq48(spec, acc, hb, wb, qb);
    v_slerp(spec, acc, qa, qb, t, omt, o);
    lanes_out(o, res);
}
static void c_19A20(uint8_t* L, const Com* c, const uint32_t cur0[4], uint32_t kbase, const uint32_t st0[4], const uint32_t en0[4],
                    uint32_t n, uint32_t pose, uint32_t idx)
{
    uint32_t cur[4], st[4], en[4];
    memcpy(cur, cur0, 16); memcpy(st, st0, 16); memcpy(en, en0, 16);
    const u128 frac = S(c->frac);
    for (uint32_t g = 0; g < ((n + 3u) >> 2); g++) {
        uint32_t res[4][4], P = 0, dtA[4], dtB[4], ha[4], wa[4], hb[4], wb[4];
        for (int j = 0; j < 4; j++) {
            const Keys k = key_frames(bits128(L, cur[j]), c->mN, c->mF);
            const uint32_t nxt = kbase + 6u * (P + (uint32_t)k.Kb);
            P += (uint32_t)k.Kt;
            const uint32_t pB = k.Kb == k.Kt ? en[j] : nxt;
            const uint32_t pA = k.Kb > 0 ? nxt - 6u : st[j];
            dtA[j] = c->f - (uint32_t)k.pf; dtB[j] = (uint32_t)k.nf - c->f;
            read6(L, pA, &ha[j], &wa[j]); read6(L, pB, &hb[j], &wb[j]);
        }
        RUN2(g19A20(spec, acc, frac, dtA, dtB, ha, wa, hb, wb, res));
        kbase += 6u * P;
        static const int order[4] = {3, 0, 2, 1};
        for (int kk = 0; kk < 4; kk++) SQ4(L, pose + 48u * u16q(L, idx, (uint32_t)order[kk]), res[order[kk]]);
        idx += 8u;
        for (int j = 0; j < 4; j++) { cur[j] += 4u * c->n; st[j] += 24u; en[j] += 24u; }
    }
}
static inline __attribute__((always_inline)) void g1C510(const int spec, spu_spec_acc* acc, const Dec* da, const Dec* db, const Dec* dc, u128 idx, uint32_t res[4][4])
{
    u128 o[4];
    v_reorder(dec_float(spec, acc, da), dec_float(spec, acc, db), dec_float(spec, acc, dc), ONEV, idx, o);
    lanes_out(o, res);
}
static void c_1C510(uint8_t* L, uint32_t data, uint32_t n, uint32_t pose, uint32_t idx, uint32_t dp)
{
    if (n == 0) return;
    const uint32_t D = U32(L, dp);
    Fld F[3]; desc_fields(D, F);
    const uint32_t w0 = F[0].s + F[0].e + F[0].m, w1 = F[1].s + F[1].e + F[1].m, w2 = F[2].s + F[2].e + F[2].m, nb = w0 + w1 + w2;
    const uint32_t bit0 = data << 3;
    for (uint32_t g = 0; g < ((n + 3u) >> 2); g++) {
        Dec da, db, dc; uint32_t res[4][4];
        for (uint32_t j = 0; j < 4; j++) {
            const u128i W = bits128(L, bit0 + (4u * g + j) * nb);
            dec_int(&da, (int)j, top32(W, 0), F[0].s, F[0].e, F[0].m);
            dec_int(&db, (int)j, top32(W, w0), F[1].s, F[1].e, F[1].m);
            dec_int(&dc, (int)j, top32(W, w0 + w1), F[2].s, F[2].e, F[2].m);
        }
        RUN2(g1C510(spec, acc, &da, &db, &dc, S(D), res));
        for (uint32_t j = 0; j < 4; j++) SQ4(L, pose + 48u * u16q(L, idx, j), res[j]);
        idx += 8u;
    }
}
static inline __attribute__((always_inline)) void g1B5F0(const int spec, spu_spec_acc* acc, u128 frac, const uint32_t dtA[4], const uint32_t dtB[4],
                                                         const Dec a[3], const Dec b[3], u128 idx, uint32_t res[4][4])
{
    u128 t, omt, A[4], Bv[4], o[4];
    v_interp(spec, acc, frac, dtA, dtB, &t, &omt);
    const u128 a0 = dec_float(spec, acc, &a[0]), a1 = dec_float(spec, acc, &a[1]), a2 = dec_float(spec, acc, &a[2]);
    const u128 b0 = dec_float(spec, acc, &b[0]), b1 = dec_float(spec, acc, &b[1]), b2 = dec_float(spec, acc, &b[2]);
    v_reorder(a0, a1, a2, v_wfrom(spec, acc, a0, a1, a2, 1), idx, A);       /* key A: clamped */
    v_reorder(b0, b1, b2, v_wfrom(spec, acc, b0, b1, b2, 0), idx, Bv);      /* key B: not */
    for (int k = 0; k < 3; k++) o[k] = v_lerp(spec, acc, A[k], Bv[k], t);
    o[3] = ONEV;
    lanes_out(o, res);
}
static void c_1B5F0(uint8_t* L, const Com* c, const uint32_t cur0[4], uint32_t kbyte, uint32_t sbyte, uint32_t ebyte,
                    uint32_t n, uint32_t pose, uint32_t idx, uint32_t dp)
{
    if (n == 0) return;
    uint32_t cur[4]; memcpy(cur, cur0, 16);
    uint32_t kb = kbyte << 3, sb = sbyte << 3, eb = ebyte << 3;
    const u128 frac = S(c->frac);
    for (uint32_t g = 0; g < ((n + 3u) >> 2); g++) {
        uint32_t res[4][4], P = 0, Wp = 0, dtA[4], dtB[4], Dv[4];
        Dec a[3], b[3];
        for (uint32_t j = 0; j < 4; j++) {
            const uint32_t D = U32(L, dp + 4u * j);
            Fld F[3]; desc_fields(D, F);
            const uint32_t wd0 = F[0].s + F[0].e + F[0].m, wd1 = F[1].s + F[1].e + F[1].m, wd2 = F[2].s + F[2].e + F[2].m;
            const uint32_t w = wd0 + wd1 + wd2;
            const Keys k = key_frames(bits128(L, cur[j]), c->mN, c->mF);
            const uint32_t nxt = kb + (uint32_t)((int32_t)(int16_t)k.Kb * (int32_t)(int16_t)w) + P;
            const uint32_t pA = k.Kb > 0 ? nxt - w : sb + Wp;
            const uint32_t pB = k.Kb == k.Kt ? eb + Wp : nxt;
            P += (uint32_t)((int32_t)(int16_t)k.Kt * (int32_t)(int16_t)w); Wp += w;
            dtA[j] = c->f - (uint32_t)k.pf; dtB[j] = (uint32_t)k.nf - c->f; Dv[j] = D;
            const u128i WA = bits128(L, pA), WB = bits128(L, pB);
            dec_int(&a[0], (int)j, top32(WA, 0), F[0].s, F[0].e, F[0].m);
            dec_int(&a[1], (int)j, top32(WA, wd0), F[1].s, F[1].e, F[1].m);
            dec_int(&a[2], (int)j, top32(WA, wd0 + wd1), F[2].s, F[2].e, F[2].m);
            dec_int(&b[0], (int)j, top32(WB, 0), F[0].s, F[0].e, F[0].m);
            dec_int(&b[1], (int)j, top32(WB, wd0), F[1].s, F[1].e, F[1].m);
            dec_int(&b[2], (int)j, top32(WB, wd0 + wd1), F[2].s, F[2].e, F[2].m);
        }
        RUN2(g1B5F0(spec, acc, frac, dtA, dtB, a, b, VA(Dv), res));
        static const int order[4] = {0, 2, 1, 3};
        for (int kk = 0; kk < 4; kk++) SQ4(L, pose + 48u * u16q(L, idx, (uint32_t)order[kk]), res[order[kk]]);
        idx += 8u; dp += 16u;
        kb += P; sb += Wp; eb += Wp;
        for (int j = 0; j < 4; j++) cur[j] += 4u * c->n;
    }
}
static inline __attribute__((always_inline)) void g1D4D0(const int spec, spu_spec_acc* acc, const Dec* d, uint32_t out[4])
{
    const u128 v = dec_float(spec, acc, d);
    for (int j = 0; j < 4; j++) out[j] = v._u32[j];
}
static void c_1D4D0(uint8_t* L, uint32_t data, uint32_t n, uint32_t out, uint32_t idx, uint32_t dp)
{
    if (n == 0) return;
    Fld F[3]; desc_fields(U32(L, dp), F);
    const uint32_t w = F[0].s + F[0].e + F[0].m, bit0 = data << 3;
    for (uint32_t g = 0; g < ((n + 3u) >> 2); g++) {
        Dec d; uint32_t r[4];
        for (uint32_t j = 0; j < 4; j++) dec_int(&d, (int)j, top32(bits128(L, bit0 + (4u * g + j) * w), 0), F[0].s, F[0].e, F[0].m);
        RUN2(g1D4D0(spec, acc, &d, r));
        for (uint32_t j = 0; j < 4; j++) SW(L, out + 4u * u16q(L, idx, j), r[j]);
        idx += 8u;
    }
}
static inline __attribute__((always_inline)) void g1CBB0(const int spec, spu_spec_acc* acc, u128 frac, const uint32_t dtA[4], const uint32_t dtB[4],
                                                         const Dec* a, const Dec* b, uint32_t out[4])
{
    u128 t, omt;
    v_interp(spec, acc, frac, dtA, dtB, &t, &omt);
    const u128 v = v_lerp(spec, acc, dec_float(spec, acc, a), dec_float(spec, acc, b), t);
    for (int j = 0; j < 4; j++) out[j] = v._u32[j];
}
static void c_1CBB0(uint8_t* L, const Com* c, const uint32_t cur0[4], uint32_t kbyte, uint32_t sbyte, uint32_t ebyte,
                    uint32_t n, uint32_t out, uint32_t idx, uint32_t dp)
{
    if (n == 0) return;
    uint32_t cur[4]; memcpy(cur, cur0, 16);
    uint32_t kb = kbyte << 3, sb = sbyte << 3, eb = ebyte << 3;
    const u128 frac = S(c->frac);
    for (uint32_t g = 0; g < ((n + 3u) >> 2); g++) {
        uint32_t res[4], P = 0, Wp = 0, dtA[4], dtB[4];
        Dec a, b;
        for (uint32_t j = 0; j < 4; j++) {
            Fld F[3]; desc_fields(U32(L, dp + 4u * j), F);
            const uint32_t w = F[0].s + F[0].e + F[0].m;
            const Keys k = key_frames(bits128(L, cur[j]), c->mN, c->mF);
            const uint32_t nxt = kb + (uint32_t)((int32_t)(int16_t)k.Kb * (int32_t)(int16_t)w) + P;
            const uint32_t pA = k.Kb > 0 ? nxt - w : sb + Wp;
            const uint32_t pB = k.Kb == k.Kt ? eb + Wp : nxt;
            P += (uint32_t)((int32_t)(int16_t)k.Kt * (int32_t)(int16_t)w); Wp += w;
            dtA[j] = c->f - (uint32_t)k.pf; dtB[j] = (uint32_t)k.nf - c->f;
            dec_int(&a, (int)j, top32(bits128(L, pA), 0), F[0].s, F[0].e, F[0].m);
            dec_int(&b, (int)j, top32(bits128(L, pB), 0), F[0].s, F[0].e, F[0].m);
        }
        RUN2(g1CBB0(spec, acc, frac, dtA, dtB, &a, &b, res));
        for (uint32_t j = 0; j < 4; j++) SW(L, out + 4u * u16q(L, idx, j), res[j]);
        idx += 8u; dp += 16u;
        kb += P; sb += Wp; eb += Wp;
        for (int j = 0; j < 4; j++) cur[j] += 4u * c->n;
    }
}
static inline u128i hmask128(uint32_t k) { return k == 0 ? 0 : (k >= 128 ? ALL128 : ALL128 << (128u - k)); }

/* ---- what a call reads and writes (added for this port: the sampler above is exact when its stores do not touch what it reads) ----
 * The pose and channel slots, the call's own frame [sp-0x6E0, sp+0x20) (the lifted function's scratch, the register save area, the caller's
 * lr slot, which the lifted epilogue returns through) and the constants pool are what a call writes or depends on; the clip's header and index
 * lists, section tables, key masks, key and start / end streams, constant tracks and descriptors are what it reads. plan_* walk the same
 * integer arithmetic as the decoders (without the float work) and collect the byte ranges the decoders will read, one range for each kind of
 * input; a call whose written ranges meet a read range, each other, the frame or the pool is declined (the lifted code then decides). A range
 * that leaves the local store (the SPU would wrap) is declined too. */
typedef struct { uint32_t lo, hi; } Rg;
enum { RG_HDR, RG_CTAB, RG_SEC, RG_MASK, RG_KEYS, RG_ENDS, RG_CR, RG_CT, RG_CS, RG_CF, RG_DESC, RG_N };
#define POOL_LO 0x1E100u                                   /* the job's constants: 0x1E140 .. 0x1E4E0 are read */
#define POOL_HI 0x1E500u
static inline void rg_add(Rg* r, uint32_t a, uint32_t len) { if (a < r->lo) r->lo = a; if (a + len > r->hi) r->hi = a + len; }
static inline int rg_hit(const Rg* a, const Rg* b) { return a->lo < a->hi && b->lo < b->hi && a->lo < b->hi && b->lo < a->hi; }
#define WIN(r, i, bit) rg_add(&(r)[i], (bit) >> 3, 17u)    /* the 128 bits a bits128() reads */
static uint32_t desc_w(const uint8_t* L, uint32_t a, int all)
{
    Fld F[3]; desc_fields(U32(L, a), F);
    const uint32_t w0 = F[0].s + F[0].e + F[0].m;
    return all ? w0 + F[1].s + F[1].e + F[1].m + F[2].s + F[2].e + F[2].m : w0;
}
/* the keyframed tracks of 0x1B5F0 (three fields a track) and 0x1CBB0 (one field): the mask windows, the start / key / end positions */
static void plan_keys(const uint8_t* L, Rg* r, uint32_t nt, uint32_t n, u128i mN, u128i mF, uint32_t bm, uint32_t dp, uint32_t kbyte,
                      uint32_t sbyte, uint32_t ebyte, int all)
{
    uint32_t kb = kbyte << 3, sb = sbyte << 3, eb = ebyte << 3;
    for (uint32_t g = 0; g < ((nt + 3u) >> 2); g++) {
        uint32_t P = 0, Wp = 0;
        for (uint32_t j = 0; j < 4; j++) {
            const uint32_t t = 4u * g + j, w = desc_w(L, dp + 4u * t, all), mb = bm + n * t;
            WIN(r, RG_MASK, mb);
            const Keys k = key_frames(bits128(L, mb), mN, mF);
            const uint32_t nxt = kb + (uint32_t)((int32_t)(int16_t)k.Kb * (int32_t)(int16_t)w) + P;
            const uint32_t pA = k.Kb > 0 ? nxt - w : sb + Wp, pB = k.Kb == k.Kt ? eb + Wp : nxt;
            P += (uint32_t)((int32_t)(int16_t)k.Kt * (int32_t)(int16_t)w); Wp += w;
            if (k.Kb > 0) WIN(r, RG_KEYS, pA); else WIN(r, RG_SEC, pA);
            if (k.Kb == k.Kt) WIN(r, RG_ENDS, pB); else WIN(r, RG_KEYS, pB);
        }
        kb += P; sb += Wp; eb += Wp;
    }
}
/* the rotation keys of 0x19A20 (6-byte records) */
static void plan_rkeys(const uint8_t* L, Rg* r, uint32_t nt, uint32_t n, u128i mN, u128i mF, uint32_t bm, uint32_t kbyte, uint32_t sbyte, uint32_t ebyte)
{
    for (uint32_t g = 0; g < ((nt + 3u) >> 2); g++) {
        uint32_t P = 0;
        for (uint32_t j = 0; j < 4; j++) {
            const uint32_t t = 4u * g + j, mb = bm + n * t;
            WIN(r, RG_MASK, mb);
            const Keys k = key_frames(bits128(L, mb), mN, mF);
            const uint32_t nxt = kbyte + 6u * (P + (uint32_t)k.Kb);
            P += (uint32_t)k.Kt;
            if (k.Kb > 0) rg_add(&r[RG_KEYS], nxt - 6u, 6u); else rg_add(&r[RG_SEC], sbyte + 6u * t, 6u);
            if (k.Kb == k.Kt) rg_add(&r[RG_ENDS], ebyte + 6u * t, 6u); else rg_add(&r[RG_KEYS], nxt, 6u);
        }
        kbyte += 6u * P;
    }
}
typedef struct {
    uint32_t pose, chan, H, C, n, f, sp, nCR, nCT, nCS, nCF, nAR, nAT, nAS, nAF, iend, cR, cT, cS, cF, dsc, sR, sT, sS, sF, mask, kR, kT, kS, kF, eR, eT, eS, eF;
    uint32_t minb, maxb, minc, maxc;                       /* the slot indices stored to (min > max: none) */
} Geo;
/* the byte ranges the decoders read, one for each kind of input (lo >= hi: none) */
static void clip_plan(const uint8_t* L, const Geo* G, Rg r[RG_N])
{
    for (int i = 0; i < RG_N; i++) { r[i].lo = ~0u; r[i].hi = 0; }
    const uint32_t n = G->n;
    const u128i mN = hmask128(n), mF = hmask128(G->f);
    rg_add(&r[RG_HDR], G->H, G->iend - G->H + 16u);
    rg_add(&r[RG_CTAB], G->C, 16u);
    const uint32_t bR = G->mask << 3, bT = bR + n * G->nAR, bS = bT + n * G->nAT, bF = bS + n * G->nAS;
    const uint32_t dS0 = G->dsc + 4u * G->nAT + 4u, dF0 = dS0 + 4u * G->nAS + 4u;
    plan_rkeys(L, r, G->nAR, n, mN, mF, bR, G->kR, G->sR, G->eR);
    if (G->nAT) { rg_add(&r[RG_DESC], G->dsc + 4u, 16u * ((G->nAT + 3u) >> 2)); plan_keys(L, r, G->nAT, n, mN, mF, bT, G->dsc + 4u, G->kT, G->sT, G->eT, 1); }
    if (G->nAS) { rg_add(&r[RG_DESC], dS0 + 4u, 16u * ((G->nAS + 3u) >> 2)); plan_keys(L, r, G->nAS, n, mN, mF, bS, dS0 + 4u, G->kS, G->sS, G->eS, 1); }
    if (G->nAF) { rg_add(&r[RG_DESC], dF0 + 4u, 16u * ((G->nAF + 3u) >> 2)); plan_keys(L, r, G->nAF, n, mN, mF, bF, dF0 + 4u, G->kF, G->sF, G->eF, 0); }
    if (G->nCR) rg_add(&r[RG_CR], G->cR & ~15u, 48u * ((G->nCR + 7u) >> 3));
    if (G->nCT) {
        const uint32_t nb = desc_w(L, G->dsc, 1), e = 4u * ((G->nCT + 3u) >> 2) - 1u;
        rg_add(&r[RG_DESC], G->dsc, 4u); WIN(r, RG_CT, (G->cT << 3)); WIN(r, RG_CT, (G->cT << 3) + e * nb);
    }
    if (G->nCS) {
        const uint32_t nb = desc_w(L, dS0, 1), e = 4u * ((G->nCS + 3u) >> 2) - 1u;
        rg_add(&r[RG_DESC], dS0, 4u); WIN(r, RG_CS, (G->cS << 3)); WIN(r, RG_CS, (G->cS << 3) + e * nb);
    }
    if (G->nCF) {
        const uint32_t nb = desc_w(L, dF0, 0), e = 4u * ((G->nCF + 3u) >> 2) - 1u;
        rg_add(&r[RG_DESC], dF0, 4u); WIN(r, RG_CF, (G->cF << 3)); WIN(r, RG_CF, (G->cF << 3) + e * nb);
    }
}
/* 0 = no overlap, 1 = overlap, 2 = a range leaves the local store */
static int clip_overlap(const uint8_t* L, const Geo* G)
{
    Rg r[RG_N];
    clip_plan(L, G, r);
    Rg w[4];                                               /* the written ranges: pose slots, channel slots, the frame, the constants */
    w[0].lo = G->minb <= G->maxb ? G->pose + 48u * G->minb : 0; w[0].hi = G->minb <= G->maxb ? G->pose + 48u * G->maxb + 48u : 0;
    w[1].lo = G->minc <= G->maxc ? G->chan + 4u * G->minc : 0; w[1].hi = G->minc <= G->maxc ? G->chan + 4u * G->maxc + 4u : 0;
    w[2].lo = G->sp - 0x6E0u; w[2].hi = G->sp + 0x20u;
    w[3].lo = POOL_LO; w[3].hi = POOL_HI;
    for (int i = 0; i < RG_N; i++) if (r[i].lo < r[i].hi && r[i].hi > SPU_LS_SIZE) return 2;
    for (int a = 0; a < 4; a++) {
        for (int i = 0; i < RG_N; i++) if (rg_hit(&r[i], &w[a])) return 1;
        for (int b = a + 1; b < 4; b++) if (rg_hit(&w[a], &w[b])) return 1;
    }
#ifdef J218CLIP_TEST_PLAN
    J218CLIP_TEST_PLAN(r);                                 /* host test only: from here on every read must lie inside a planned range */
#endif
    return 0;
}

/* ---- the sampler: 1 = done, 0 = declined (nothing written) ---- */
static int clip_core(uint8_t* L, const u128* gpr, int* why)
{
#ifdef J218CLIP_TEST_BEGIN
    J218CLIP_TEST_BEGIN();                                 /* host test only */
#endif
    const uint32_t pose = gpr[3]._u32[0], chan = gpr[4]._u32[0], H = gpr[5]._u32[0], C = gpr[6]._u32[0];
    const uint32_t n = gpr[7]._u32[0], f = gpr[8]._u32[0], frac = gpr[9]._u32[0], sp = gpr[1]._u32[0];
    if ((pose & 15u) || f > n || n > 128u || (H & 15u) || (C & 1u)) { *why = DECL_ARGS; return 0; }
    /* word 1 of r1 is the stack space left: the lifted driver (0x18F08) allocates 0x420 bytes and halts (heqi at 0x18FC8) when that is more than is left */
    if (sp < 0x700u || sp + 0x20u > SPU_LS_SIZE || (sp & 15u) || (int32_t)(gpr[1]._u32[1] - 0x420u) < 0) { *why = DECL_SP; return 0; }
    const uint32_t nCR = U16(L, H + 0x16), nCT = U16(L, H + 0x18), nCS = U16(L, H + 0x1A), nCF = U16(L, H + 0x1C);
    const uint32_t nAR = U16(L, H + 0x1E), nAT = U16(L, H + 0x20), nAS = U16(L, H + 0x22), nAF = U16(L, H + 0x24);
    const uint32_t flags = U32(L, H + 0x24) & 0xFu;
    if ((flags & 1u) || !(flags & 2u) || !(flags & 4u) || !(flags & 8u)) { *why = DECL_FLAGS; return 0; }
    if (nCR > 0x1000u || nCT > 0x1000u || nCS > 0x1000u || nCF > 0x1000u ||
        nAR > 0x1000u || nAT > 0x1000u || nAS > 0x1000u || nAF > 0x1000u) { *why = DECL_COUNT; return 0; }
#define SELFREL(a) (U32(L, (a)) ? (a) + U32(L, (a)) : 0u)
    const uint32_t cR = SELFREL(H + 0x40), cT = SELFREL(H + 0x44), cS = SELFREL(H + 0x48), cF = SELFREL(H + 0x4C);
    const uint32_t dsc = SELFREL(H + 0x50);
#undef SELFREL
    if ((cR & 15u)) { *why = DECL_ALIGN; return 0; }            /* 1A570 reads 16-aligned quads (spec 8.3.9) */
    const uint32_t iCR = H + 0x60, iCT = iCR + 2u * ((nCR + 7u) & ~7u), iCS = iCT + 2u * ((nCT + 3u) & ~3u);
    const uint32_t iCF = iCS + 2u * ((nCS + 3u) & ~3u), iAR = iCF + 2u * ((nCF + 3u) & ~3u);
    const uint32_t iAT = iAR + 2u * ((nAR + 3u) & ~3u), iAS = iAT + 2u * ((nAT + 3u) & ~3u), iAF = iAS + 2u * ((nAS + 3u) & ~3u);
    uint32_t h[8];
    for (int k = 0; k < 8; k++) h[k] = U16(L, C + 2u * (uint32_t)k);
    const uint32_t sR = C + 16u, sT = sR + h[0], sS = sT + h[1], sF = sS + h[2], mask = sF + h[3];
    const uint32_t NA = nAR + nAT + nAS + nAF;
    const uint32_t kR = mask + ((n * NA + 7u) >> 3), kT = kR + h[4], kS = kT + h[5], kF = (kS + h[6] + 3u) & ~3u;
    const uint32_t e0 = (kF + h[7] + 15u) & ~15u;
    const uint32_t eR = e0 + 16u, eT = eR + U16(L, e0), eS = eT + U16(L, e0 + 2), eF = eS + U16(L, e0 + 4);
    /* the bones / channels the decoders will store to must be inside the LS (the SPU would wrap) */
    uint32_t maxb = 0, maxc = 0, minb = ~0u, minc = ~0u;
    { const uint32_t lists[6][2] = {{iCR, (nCR + 7u) & ~7u}, {iCT, (nCT + 3u) & ~3u}, {iCS, (nCS + 3u) & ~3u},
                                   {iAR, (nAR + 3u) & ~3u}, {iAT, (nAT + 3u) & ~3u}, {iAS, (nAS + 3u) & ~3u}};
      for (int l = 0; l < 6; l++) for (uint32_t i = 0; i < lists[l][1]; i++) { const uint32_t v = U16(L, lists[l][0] + 2u * i); if (v > maxb) maxb = v; if (v < minb) minb = v; }
      const uint32_t fl[2][2] = {{iCF, (nCF + 3u) & ~3u}, {iAF, (nAF + 3u) & ~3u}};
      for (int l = 0; l < 2; l++) for (uint32_t i = 0; i < fl[l][1]; i++) { const uint32_t v = U16(L, fl[l][0] + 2u * i); if (v > maxc) maxc = v; if (v < minc) minc = v; } }
    if (pose + 48u * maxb + 48u > SPU_LS_SIZE || chan + 4u * maxc + 4u > SPU_LS_SIZE) { *why = DECL_RANGE; return 0; }
    {   /* the stores meet no read, the frame or the constants (the lifted code then decides what happens) */
        const Geo geo = { pose, chan, H, C, n, f, sp, nCR, nCT, nCS, nCF, nAR, nAT, nAS, nAF, iAF + 2u * ((nAF + 3u) & ~3u), cR, cT, cS, cF, dsc,
                          sR, sT, sS, sF, mask, kR, kT, kS, kF, eR, eT, eS, eF, minb, maxb, minc, maxc };
        const int ov = clip_overlap(L, &geo);
        if (ov) { *why = ov == 2 ? DECL_RANGE : DECL_OVERLAP; return 0; }
    }
    /* what 0x18EC0 writes in its own frame: the caller's lr slot and the r80..r127 save area */
    SQ4(L, sp + 0x10u, gpr[0]._u32);
    for (int k = 80; k < 128; k++) SQ4(L, sp - 16u * (uint32_t)(k - 79), gpr[k]._u32);
    Com c; c.mN = hmask128(n); c.mF = hmask128(f); c.f = f; c.frac = frac; c.n = n;
    const uint32_t nl = n & 0xFFFFu;
    uint32_t b = mask << 3, cuR[4], cuT[4], cuS[4], cuF[4];
    for (uint32_t k = 0; k < 4; k++) cuR[k] = b + nl * k;
    b += n * nAR; for (uint32_t k = 0; k < 4; k++) cuT[k] = b + nl * k;
    b += n * nAT; for (uint32_t k = 0; k < 4; k++) cuS[k] = b + nl * k;
    b += n * nAS; for (uint32_t k = 0; k < 4; k++) cuF[k] = b + nl * k;
    const uint32_t stR[4] = {sR, sR + 6u, sR + 12u, sR + 18u}, enR[4] = {eR, eR + 6u, eR + 12u, eR + 18u};
    c_1A570(L, pose, cR, nCR, iCR);
    c_19A20(L, &c, cuR, kR, stR, enR, nAR, pose, iAR);
    uint32_t d = dsc;
    c_1C510(L, cT, nCT, pose + 16u, iCT, d);
    c_1B5F0(L, &c, cuT, kT, sT, eT, nAT, pose + 16u, iAT, d + 4u);
    d = d + 4u * nAT + 4u;
    c_1C510(L, cS, nCS, pose + 32u, iCS, d);
    c_1B5F0(L, &c, cuS, kS, sS, eS, nAS, pose + 32u, iAS, d + 4u);
    d = d + 4u * nAS + 4u;
    c_1D4D0(L, cF, nCF, chan, iCF, d);
    c_1CBB0(L, &c, cuF, kF, sF, eF, nAF, chan, iAF, d + 4u);
#ifdef J218CLIP_TEST_BEGIN
    J218CLIP_TEST_BEGIN();                                 /* host test only: the plan check ends here */
#endif
    return 1;
}

/* ---------------------------------------------------------------------------------- entry, check run, stats */
static int s_mode = -1;                                    /* PS3_NATIVE_J218_CLIP: unset / 0 off (the default), 1 on, 2 check run */
static _Thread_local uint8_t* t_ls;                        /* the check run's copy of the store: one a thread */
static _Thread_local int t_bypass;                         /* the lifted function runs inside a check run */
static pthread_key_t s_ls_key;
static pthread_once_t s_ls_once = PTHREAD_ONCE_INIT;
static int s_ls_key_ok;
static void ls_key_make(void) { s_ls_key_ok = pthread_key_create(&s_ls_key, free) == 0; }   /* the copy is freed when its thread ends */

/* this thread's copy buffer (allocated once, kept for the thread's life), or null */
static uint8_t* check_buf(void)
{
    if (t_ls) return t_ls;
    pthread_once(&s_ls_once, ls_key_make);
    if (!s_ls_key_ok) return 0;                            /* no key: no check run */
    uint8_t* b = (uint8_t*)malloc(SPU_LS_SIZE);
    if (!b) return 0;
    if (pthread_setspecific(s_ls_key, b)) { free(b); return 0; }
    return t_ls = b;
}

static struct { unsigned long long calls, native, declined[DECL_N], cmp, bad, regbad; } s_st;
#define ADD(f, n) ((void)__atomic_add_fetch(&(f), (n), __ATOMIC_RELAXED))

static void stats(void)
{
    static const char* const name[DECL_N] = { "", "args", "sp", "flags", "counts", "align", "range", "fpcr", "overlap" };
    char line[560], why[200] = "";
    int w = 0, l;
    unsigned long long dec = 0;
    for (int i = 1; i < DECL_N; i++) {
        const unsigned long long v = __atomic_load_n(&s_st.declined[i], __ATOMIC_RELAXED);
        dec += v;
        if (v) w += snprintf(why + w, sizeof why - (size_t)w, " %s:%llu", name[i], v);
    }
    l = snprintf(line, sizeof line, "[j218clip] %llu calls: native %llu, declined %llu (%s), %llu groups redone on the exact float forms",
                 __atomic_load_n(&s_st.calls, __ATOMIC_RELAXED), __atomic_load_n(&s_st.native, __ATOMIC_RELAXED), dec, w ? why + 1 : "none",
                 __atomic_load_n(&s_fail, __ATOMIC_RELAXED));
    if (s_mode == 2 && l > 0 && l < (int)sizeof line)
        snprintf(line + l, sizeof line - (size_t)l, "; compared %llu, differ %llu (%llu in registers)", __atomic_load_n(&s_st.cmp, __ATOMIC_RELAXED),
                 __atomic_load_n(&s_st.bad, __ATOMIC_RELAXED), __atomic_load_n(&s_st.regbad, __ATOMIC_RELAXED));
    fprintf(stderr, "%s\n", line);                         /* one write: other threads print too */
}

/* the stats line, at most once in 10 s (the clock is read on every 64th call) */
static void stats_tick(void)
{
    static uint64_t next;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    const uint64_t now = (uint64_t)t.tv_sec;
    uint64_t w = __atomic_load_n(&next, __ATOMIC_RELAXED);
    if (now < w || !__atomic_compare_exchange_n(&next, &w, now + 10, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    if (w) stats();
}

/* mode 2: the native on a copy of the store, the lifted function on the real one, then the comparison. The registers a caller can rely on
 * (r0, r1, the callee-saved r80..r127: the function returns void) are compared against their values on entry, the store whole except the
 * dead window. The lifted result is what stays. */
static int clip_check(spu_context* ctx, uint32_t sp)
{
    uint8_t* const cp = check_buf();
    if (!cp) return 0;
    memcpy(cp, ctx->ls, SPU_LS_SIZE);
    int why = DECL_NONE;
    if (!clip_core(cp, ctx->gpr, &why)) { ADD(s_st.declined[why], 1); return 0; }
    u128 g0[128];
    memcpy(g0, ctx->gpr, sizeof g0);
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t r0 = ctx->gpr[0]._u32[0];
    t_bypass = 1;
    ctx->host_depth++; jobmod_ab654d30fd90_efe70_spu_func_00018EC0(ctx); spu_drain_call(ctx, r0); ctx->host_depth--;
    spu_img_restore(ctx, si);
    t_bypass = 0;
    const uint32_t lo = sp - 0x6E0u, hi = sp - 0x300u;      /* the scratch window: not compared */
    uint32_t first = SPU_LS_SIZE, bytes = 0;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if ((i + 16 > lo && i < hi) || !memcmp(ctx->ls + i, cp + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++)
            if (ctx->ls[k] != cp[k]) { if (first == SPU_LS_SIZE) first = k; bytes++; }
    }
    int reg = -1;
    for (int r = 0; r < 128 && reg < 0; r++)
        if ((r < 2 || r >= 80) && memcmp(&ctx->gpr[r], &g0[r], 16)) reg = r;
    ADD(s_st.cmp, 1);
    if (reg >= 0) ADD(s_st.regbad, 1);
    if (bytes || reg >= 0) {
        const unsigned long long nb = __atomic_add_fetch(&s_st.bad, 1, __ATOMIC_RELAXED);
        if (nb <= 8)
            fprintf(stderr, "[j218clip] check DIFFER #%llu: sp=%05X pose=%05X chan=%05X hdr=%05X data=%05X n=%u f=%u: %u bytes differ, first 0x%05X (lifted %02X native %02X), register r%d\n",
                    nb, sp, g0[3]._u32[0], g0[4]._u32[0], g0[5]._u32[0], g0[6]._u32[0], g0[7]._u32[0], g0[8]._u32[0], bytes, first,
                    bytes ? ctx->ls[first] : 0, bytes ? cp[first] : 0, reg);
    }
    ctx->pc = ctx->gpr[0]._u32[0];
    return 1;
}

/* ---- start-up self-test (added for this port) ----
 * A few small clips of random bytes, and the pose and channel bytes the LIFTED function 0x18EC0 left for them on the host (job218_clip_selftest.inc,
 * made by j218clip/h/fuzz_clip.c). The first call that reaches the native runs them through clip_core on a zeroed store, in the thread and the
 * FPCR the real calls run in: a native built for another CPU (the Switch's AArch64: its float helpers, the compiler's code for the 128-bit masks)
 * that does not give the lifted function's bytes is switched off for the run, with one line. PS3_NATIVE_J218_CLIP_SELFTEST=0 skips it. */
#include "job218_clip_selftest.inc"

static int s_selftest;                                     /* 0 not run, 1 running (the other threads' calls take the lifted code), 2 passed or off, 3 failed */

/* 1 = every vector gives the lifted function's bytes, 0 = not (vector and address in *bv, *at; *at 0xFFFFFFFF: declined), -1 = no memory */
static int clip_selftest(unsigned* bv, uint32_t* at, unsigned long long* nbytes)
{
    uint8_t* L = (uint8_t*)malloc(SPU_LS_SIZE);
    if (!L) return -1;
    int ok = 1;
    for (unsigned v = 0; v < K_VEC_N && ok; v++) {
        memset(L, 0, SPU_LS_SIZE);
        memcpy(L + k_vec[v].base, k_vec[v].in, k_vec[v].len);
        u128 g[128];
        memset(g, 0, sizeof g);
        g[1]._u32[0] = K_VEC_SP; g[1]._u32[1] = K_VEC_STACK;
        g[3]._u32[0] = k_vec[v].pose; g[4]._u32[0] = k_vec[v].chan; g[5]._u32[0] = k_vec[v].H; g[6]._u32[0] = k_vec[v].C;
        g[7]._u32[0] = k_vec[v].n; g[8]._u32[0] = k_vec[v].f; g[9]._u32[0] = k_vec[v].frac;
        int why = DECL_NONE;
        *bv = v; *at = 0xFFFFFFFFu;
        if (!clip_core(L, g, &why)) { ok = 0; break; }
        for (uint32_t i = 0; ok && i < k_vec[v].plen; i++) if (L[k_vec[v].pose + i] != k_vec[v].pose_out[i]) { ok = 0; *at = k_vec[v].pose + i; }
        for (uint32_t i = 0; ok && i < k_vec[v].clen; i++) if (L[k_vec[v].chan + i] != k_vec[v].chan_out[i]) { ok = 0; *at = k_vec[v].chan + i; }
        *nbytes += k_vec[v].plen + k_vec[v].clen;
    }
    free(L);
    return ok;
}

/* the first call that reaches the native runs the self-test (the calls of other threads meanwhile take the lifted code): 1 = the native may run */
static __attribute__((noinline, cold)) int clip_selftest_gate(void)
{
    int zero = 0;
    if (!__atomic_compare_exchange_n(&s_selftest, &zero, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return __atomic_load_n(&s_selftest, __ATOMIC_ACQUIRE) == 2;
    const char* e = getenv("PS3_NATIVE_J218_CLIP_SELFTEST");
    if (e && e[0] == '0') {
        fprintf(stderr, "[j218clip] self-test off (PS3_NATIVE_J218_CLIP_SELFTEST=0)\n");
        __atomic_store_n(&s_selftest, 2, __ATOMIC_RELEASE);
        return 1;
    }
    unsigned bv = 0; uint32_t at = 0; unsigned long long nb = 0;
    const int r = clip_selftest(&bv, &at, &nb);
    if (r < 0) fprintf(stderr, "[j218clip] self-test skipped (no memory)\n");
    else if (r) fprintf(stderr, "[j218clip] self-test: %u vectors, %llu result bytes compared with the lifted function's, 0 differ\n", (unsigned)K_VEC_N, nb);
    else {
        if (at == 0xFFFFFFFFu) fprintf(stderr, "[j218clip] SELF-TEST FAILED: vector %u was declined: native clip sampler off\n", bv);
        else fprintf(stderr, "[j218clip] SELF-TEST FAILED: vector %u differs from the lifted function's result at LS 0x%05X: native clip sampler off\n", bv, at);
        __atomic_store_n(&s_mode, 0, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&s_selftest, r == 0 ? 3 : 2, __ATOMIC_RELEASE);
    return r != 0;
}

static __attribute__((noinline, cold)) void clip_init(void)
{
    const char* e = getenv("PS3_NATIVE_J218_CLIP");
    const int m = e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : 0;      /* off unless asked for */
    int unset = -1;
    if (__atomic_compare_exchange_n(&s_mode, &unset, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && e && e[0])
        fprintf(stderr, "[j218clip] native clip sampler (image %d, 0x%X): %s\n", J218CLIP_IMAGE, J218CLIP_ADDR,
                m == 2 ? "check run against the lifted function" : m ? "on" : "off (PS3_NATIVE_J218_CLIP=0)");
}

static int j218clip_entry(spu_context* ctx)
{
    if (t_bypass) return 0;
    if (__builtin_expect(__atomic_load_n(&s_mode, __ATOMIC_ACQUIRE) < 0, 0)) clip_init();
    if (!s_mode || (g_spu_jobrec_mode & SPU_JOBREC_RECORD)) return 0;     /* a recording run records the lifted function's operations */
    const unsigned long long n = __atomic_add_fetch(&s_st.calls, 1, __ATOMIC_RELAXED);
    if (!(n & 63)) stats_tick();
#if SPU_A64_FPCR
    /* the helpers of this TU assume the SPU run's FPCR (RZ + FZ): any other, the lifted code decides */
    if ((spu__fpcr_get() & SPU_FPCR_RZFZ) != SPU_FPCR_RZFZ) { ADD(s_st.declined[DECL_FPCR], 1); return 0; }
#endif
    if (__builtin_expect(__atomic_load_n(&s_selftest, __ATOMIC_ACQUIRE) != 2, 0) && !clip_selftest_gate()) return 0;
#ifdef J218CLIP_TEST_HOOK
    J218CLIP_TEST_HOOK(ctx);                                /* host test only (j218clip/h): differential fuzz round */
#endif
    const uint32_t sp = ctx->gpr[1]._u32[0] & SPU_LS_MASK;
    if (s_mode == 2) {
        const int r = clip_check(ctx, sp);
        if (r) ADD(s_st.native, 1);
        return r;
    }
    int why = DECL_NONE;
    if (!clip_core(ctx->ls, ctx->gpr, &why)) { ADD(s_st.declined[why], 1); return 0; }
    spu_native_dead_ls(sp - 0x6E0u, sp - 0x300u);
#ifdef J218CLIP_TEST_POISON
    /* host test only: r2..r79 (every register the liveness proof calls dead after the call, j218clip/live18ec0.py) are filled with garbage
     * after a native call; a replay that still passes shows (for the executions it covers) that nothing reads them */
#ifndef J218CLIP_POISON_ALSO
#define J218CLIP_POISON_ALSO                                /* a control: -DJ218CLIP_POISON_ALSO='|| r == 85' poisons a register that is live, the replay must then fail */
#endif
    for (int r = 0; r < 128; r++)
        if (((r >= 2 && r <= 79) J218CLIP_POISON_ALSO))
            for (int k = 0; k < 4; k++) ctx->gpr[r]._u32[k] = 0xA5000000u ^ ((uint32_t)r << 16) ^ (0x1234u * (uint32_t)(k + 1)) ^ (uint32_t)(n & 0xFFFF);
#endif
    ADD(s_st.native, 1);
    return 1;
}

__attribute__((constructor)) static void j218clip_register(void)
{
    spu_native_register(J218CLIP_IMAGE, J218CLIP_ADDR, j218clip_entry);
}

/* the stats line at the end of a run too (a check run on a host: its counts are what the test reads) */
__attribute__((destructor)) static void j218clip_at_exit(void)
{
    if (s_mode == 2 || (s_mode > 0 && getenv("PS3_NATIVE_J218_CLIP_STATS"))) stats();
}
