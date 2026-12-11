/* inFAMOUS 2: the BSP polygon clipper of the immediate-mode geometry job, natively.
 *
 * Ported (cpu agent, 2026-11-09) from ThiagoFraga761/infamous2-pc work/port/job220_native.c
 * (MIT, Copyright (c) 2026 the infamous2-recomp contributors; see the LICENSE note below),
 * written there for the US disc's module jobmod_d7096a8ffc1c_e60C0 (image 220). Our EU 1.04
 * module jobmod_9cb47b0cc0eb_e60c0 (image 216) has the same entry offset and the same
 * functions at 0x68D8 / 0x60A0 / 0x5A98 / 0x4A88 (the lift has all four; the BSP state
 * layout S+0x30/0x34/0x40/0x48/0x50/0x5C reads the same in our lifted 0x68D8). Game-derived:
 * lives in natives/spu of the port (published 2026-11-13), never in the engine.
 *
 * 0x68D8 pushes a list of polygons through a BSP tree in local store; 0x60A0 splits a
 * polygon list by a plane, 0x5A98 keeps only the positive side, 0x4A88 appends the planes
 * of a list as nodes. This replaces 0x68D8 and the three it calls: everything they store,
 * in the same places (the stack frames included), and the registers a caller can see as
 * they leave them (r0, r1, r80..r127; no caller reads r3 or any other volatile register: the
 * only call site, 0x6B90 statement 15, has r1 and r81..r127 live after it, machine-checked
 * by switch/natives/enemy/callsites.py's liveness). SPU single precision = host SSE
 * at MXCSR round-toward-zero + FTZ + DAZ (the SPU threads' own mode), every zero made +0;
 * an exponent-255 operand or an overflow abandons that attempt, which is undone (journal).
 * Changes from the original: our image id, SPU_THREAD_LOCAL, the compare/dump mode and the
 * stats line left out, registration through the toolkit's spu_native_register
 * (runtime/spu/spu_channels.c).
 *
 * 2026-11-27 (job 216 pass), what is new in this file:
 *  - A call is no longer declined for a float the host cannot do. SPU single precision is extended range (exponent 255 is an ordinary binade, no Inf/NaN; a result above
 *    Smax = 0x7FFFFFFF saturates, one below 2^-126 is +0), which host float cannot be made to do. The host-float run of a split (the polygon list of one BSP node) that meets
 *    such a value (an exponent-255 operand, or the sticky overflow / invalid flag) is undone back to the split's start and that one split is run again on the exact forms: every
 *    float operation by the engine's own helpers the lifted statements call (spu_fa_lean / fs / fm / fma / fnms, spu_frest / fi, spu_cfltu / cuflt) and the fcgt key compare.
 *    The exact work is that node's only. What still declines (counted by reason, lifted code runs): a layout it does not model (a pointer off a quadword, a polygon of 0 or more
 *    than 4096 vertices, a polygon (plane, header, vertex pointers) or a vertex on the split's slot quads or inside what the split writes (new polygons and lists), the constants at 0xA440 changed
 *    or the clipper's frame [r1 - 0xF0, r1 + 0x20) lying on them, the list pool starting above the frames [sp - 0xF0, sp + 0x20) or running below its floor S+0x50 word 2), a tree walk that does not end, a journal that fills (65536 stores), the constant quadwords
 *    0xA440..0xA47F (the shuffle controls the lifted dot product and edge quad go through) not holding the expected words, and the FPCR.
 *  - The journal logs every store (no de-duplication): an undo to a mark needs the value the quad had then, and the commit at the end is free. Memory: 1.25 MiB of address space a thread (calloc, touched as far as a call reaches: 25,000 stores in the fuzz); freed when the thread ends.
 *  - Registers: r0 and r80..r87 are reloaded from the frame the run saved them in, as the lifted epilogue does (a frame the run itself trampled gives what it gives).
 *  - 0x4D80 (the order of a polygon list: a selection sort whose key is the largest dot product of a candidate's plane with the planes already placed; N^3/6 dot products
 *    lifted, N^2/2 here), see its comment block below.
 *
 * PS3_NATIVE_J220=0: every native of this file off (the lifted code). PS3_SPU_NATIVE=0: every rewrite off.
 * PS3_NATIVE_J216_K (this file's sub-switch, read once, default 1): 1 on; 0 like hz-0.135 as far as what is taken goes (the clipper declines a call whose host-float run meets a
 *   value it cannot do, and 0x4D80 is off) but NOT the old native byte for byte: the constant-pool check, the pool-floor guard, the register reload and the journal cap stay active; 2 a check run: the native runs on the real context, the context and the store are put back, the lifted function runs for real (its result stays),
 *   and r0, r1, r80..r127 (r3 too for a function that returns one), the whole local store and pc are compared (a `[j216] check DIFFER` line per difference, a line per 1024
 *   compares and a total at exit).
 * PS3_NATIVE_J216_K_FN=<hex mask> (default all): bit 0 the exact retry of the clipper, bit 1 0x4D80.
 *
 * Thiago's LICENSE (MIT): Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the
 * Software, and to permit persons to whom the Software is furnished to do so, subject to
 * the following conditions: The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software. THE SOFTWARE IS PROVIDED
 * "AS IS", WITHOUT WARRANTY OF ANY KIND. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
/* aarch64 (the Nintendo Switch), or -DEDGE_FORCE_SIMDE=1 -DSIMDE_NO_NATIVE on x86: the x86 intrinsics below come
 * from SIMDe through edge_simde.h and MXCSR (control and sticky flags) becomes FPCR / FPSR (see there).
 * Everywhere else (the PC build) nothing changes: the real <immintrin.h>. */
#if defined(__aarch64__) || defined(EDGE_FORCE_SIMDE)
#  define EDGE_SIMDE 1
#else
#  define EDGE_SIMDE 0
#  include <immintrin.h>
#endif

#include "spu_context.h"
#include "spu_helpers.h"
#if EDGE_SIMDE
#  include "edge_simde.h"   /* after spu_helpers.h: it redefines __m128i & co. as SIMDe's */
#elif !defined(__SSE4_1__) || !defined(__FMA__)
#error "job216_bsp_native.c needs SSE4.1 and FMA (the SPU sources' /arch:AVX2)"
#endif
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#define J220_IMAGE 216   /* our image id of jobmod_9cb47b0cc0eb_e60c0 (Thiago: 220) */
#define J220_BSP   0x68D8u
#define LSQ        0x3FFF0u
#define CSR_FAST   0xFFC0u               /* RZ | FZ | DAZ, all exceptions masked (aarch64: edge_simde.h's FPCR value) */
#if defined(__aarch64__)
#  define FPMODE_FAST EDGE_CSR_FAST      /* the FPCR of every SPU run: edge_setcsr writes it only when it differs */
#else
#  define FPMODE_FAST CSR_FAST
#endif
/* the sticky overflow / invalid flags of the host float: read after every split (a set flag: redo that split on the exact forms), cleared before the next attempt */
#if EDGE_SIMDE
#  define FPF_BAD()   edge_fp_bad()
#  if EDGE_A64
#    define FPF_CLEAR() __asm__ volatile("msr fpsr, xzr" ::: "memory")
#  else
#    define FPF_CLEAR() edge_setcsr(0xFFC0u)
#  endif
#else
#  define FPF_BAD()   ((_mm_getcsr() & 0x9u) != 0)
#  define FPF_CLEAR() _mm_setcsr(CSR_FAST)
#endif
#define NOINL      __attribute__((noinline))
#define FI         static inline __attribute__((always_inline))
/* reasons a call is abandoned (a bit set) */
#define BAD_FLOAT   1                    /* host float cannot do it: an exponent-255 operand, an overflow or invalid result */
#define BAD_LAYOUT  2                    /* a pointer, a count or a list the native does not model */
#define BAD_RUNAWAY 4                    /* the tree walk did not end */
#define BAD_POOL    8                    /* the constant quadwords at 0xA440..0xA47F are not the expected ones */

typedef __m128i V;                       /* a quad: lane i = SPU word i */

/* Journal of the local-store quads the run stores to, to undo an abandoned run or one split of it: every store logs the quad it overwrites (no
 * de-duplication: undoing to a mark needs the value the quad had at the mark), undone in reverse order. A run that outgrows the log is abandoned (runaway). */
#define JCAP 65536u
typedef struct {
    uint32_t n;
    uint32_t addr[JCAP];
    uint8_t old[JCAP][16];
} Journal;

typedef struct {
    uint8_t* ls;
    Journal* j;
    int bad;                             /* abandon: BAD_* bits */
    uint32_t floor;                      /* S+0x50 word 2: the lowest address the list pool may reach (the pool grows down from word 3) */
    int allow_exact;                     /* a split that meets a value host float cannot do is redone on the exact forms (else: the call is abandoned) */
    int retried;                         /* a split of this call was redone on the exact forms */
    uint32_t pprev;                      /* the pool top before this walk step allocated its two lists: what the step writes lies below it */
} B;

#define BSW _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)
static inline V LQ(const B* b, uint32_t a) { return _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(b->ls + (a & LSQ))), BSW); }
/* word k of the quad at a, straight from the store (no vector register, no lane extract) */
static inline uint32_t LW(const B* b, uint32_t a, int k) { uint32_t x; memcpy(&x, b->ls + (a & LSQ) + 4 * k, 4); return __builtin_bswap32(x); }
#ifdef J216_TEST_HOOKS
extern uint32_t g_wn[65536][5]; extern int g_wn_n, g_wn_on;
#endif
static inline void SQ(B* b, uint32_t a, V v)
{
    const uint32_t q = a & LSQ;
    Journal* j = b->j;
#ifdef J216_TEST_HOOKS
    if (g_wn_on && g_wn_n < 65536) { g_wn[g_wn_n][0] = q; for (int k = 0; k < 4; k++) g_wn[g_wn_n][1 + k] = ((k == 0) ? (uint32_t)_mm_extract_epi32(v, 0) : k == 1 ? (uint32_t)_mm_extract_epi32(v, 1) : k == 2 ? (uint32_t)_mm_extract_epi32(v, 2) : (uint32_t)_mm_extract_epi32(v, 3)); g_wn_n++; }
#endif
    if (__builtin_expect(j->n >= JCAP, 0)) { b->bad |= BAD_RUNAWAY; return; }
    const uint32_t n = j->n++;
    j->addr[n] = q;
    memcpy(j->old[n], b->ls + q, 16);
    _mm_storeu_si128((__m128i*)(b->ls + q), _mm_shuffle_epi8(v, BSW));
}
/* undo the stores made since the journal held `mark` entries (mark 0: the whole run) */
static void j_undo_to(Journal* j, uint8_t* ls, uint32_t mark)
{
    for (uint32_t k = j->n; k-- > mark;) memcpy(ls + j->addr[k], j->old[k], 16);
    j->n = mark;
}
static void j_undo(Journal* j, uint8_t* ls) { j_undo_to(j, ls, 0); }
static void j_clear(Journal* j) { j->n = 0; }

#define W(v, i)      ((uint32_t)_mm_extract_epi32((v), (i)))
#define SETW(v, i, x) _mm_insert_epi32((v), (int)(x), (i))
#define ROT1(v)      _mm_shuffle_epi32((v), _MM_SHUFFLE(0, 3, 2, 1))   /* rotqbyi 4 */
#define ROT2(v)      _mm_shuffle_epi32((v), _MM_SHUFFLE(1, 0, 3, 2))   /* rotqbyi 8 */
#define ROT3(v)      _mm_shuffle_epi32((v), _MM_SHUFFLE(2, 1, 0, 3))   /* rotqbyi 12 */
#define SPLAT(v, i)  _mm_shuffle_epi32((v), _MM_SHUFFLE(i, i, i, i))
#define ADDI(v, k)   _mm_add_epi32((v), _mm_set1_epi32((int)(k)))
static inline V splat(uint32_t x) { return _mm_set1_epi32((int)x); }

/* replace word i of the quad at a (cwd + shufb + stqd) */
static inline void SW(B* b, uint32_t a, int i, uint32_t x)
{
    V q = LQ(b, a);
    switch (i) { case 0: q = SETW(q, 0, x); break; case 1: q = SETW(q, 1, x); break;
                 case 2: q = SETW(q, 2, x); break; default: q = SETW(q, 3, x); break; }
    SQ(b, a, q);
}

/* the constants the lifted splits read at their entry (0xA440..0xA47F, as bytes of the big-endian store) */
static const uint8_t k_pool_be[64] = {
    0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13,
    0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x00, 0x01, 0x02, 0x03, 0x10, 0x11, 0x12, 0x13, 0x04, 0x05, 0x06, 0x07, 0x14, 0x15, 0x16, 0x17,
    0x08, 0x09, 0x0A, 0x0B, 0x18, 0x19, 0x1A, 0x1B, 0x0C, 0x0D, 0x0E, 0x0F, 0x1C, 0x1D, 0x1E, 0x1F };
static inline int pool_same(const B* b) { return memcmp(b->ls + 0xA440, k_pool_be, 64) == 0; }

/* the pool pointer (S+0x50 word 3): every new value must stay inside [floor, the end of the store]; a pool that runs below its floor would trample the
 * node table and the record stack the walk also reads, which the native does not model (the lifted code does not look: declined) */
static inline void pool_set(B* b, uint32_t S, V sq, uint32_t v)
{
    if (v < b->floor || v > 0x40000u) b->bad |= BAD_LAYOUT;
    SQ(b, S + 0x50, SETW(sq, 3, v));
}

/* ------------------------------------------------------------------ SPU single precision */
#define FV(v) _mm_castsi128_ps(v)
#define IV(v) _mm_castps_si128(v)
/* The arithmetic is plain SSE: with MXCSR at CSR_FAST, x86 gives the SPU's
 * result unless an operand has exponent 255 (a number to the SPU, Inf or NaN
 * to x86) or the result overflows (the SPU goes on into exponent 255). Loads
 * that feed arithmetic are checked for exponent 255 (e255), and the run is
 * abandoned on the overflow flag (bsp_run). A zero may come out -0,
 * which the SPU never gives: canon() where a sign could be seen.
 * X = 1 is the exact form (the retry): every operation by the engine's exact lane
 * functions, no host float at all, nothing to check. X is a compile-time constant at
 * every use (the two instances of the walk below are separate functions). */
static inline __m128 fs(V x, V y) { return _mm_sub_ps(FV(x), FV(y)); }
static inline __m128 fm(V x, V y) { return _mm_mul_ps(FV(x), FV(y)); }
static inline __m128 fma_(V x, V y, V z) { return _mm_fmadd_ps(FV(x), FV(y), FV(z)); }
static inline __m128 fnms(V x, V y, V z) { return _mm_fnmadd_ps(FV(x), FV(y), FV(z)); }
static inline V canon(__m128 r)
{
    const V v = IV(r);
    return _mm_andnot_si128(_mm_cmpeq_epi32(_mm_and_si128(v, splat(0x7F800000u)), _mm_setzero_si128()), v);
}
/* exponent 255 in a lane of lm */
FI void e255(B* b, const int X, V v, int lm)
{
    if (X) return;
    const V e = _mm_cmpeq_epi32(_mm_and_si128(v, splat(0x7F800000u)), splat(0x7F800000u));
    if (__builtin_expect(_mm_movemask_ps(FV(e)) & lm, 0)) b->bad |= BAD_FLOAT;
}
#define XYZ 7
#define ALL 15
/* The exact form (X = 1) runs every float operation through the engine's own helpers, the ones the lifted statements call: spu_fa_lean / fs / fm / fma / fnms
 * (bit-identical to the exact lane forms spu__fa_s ... by the engine's contract, tests/test_spu_float_lean.c), spu_frest / spu_fi, spu_cfltu / spu_cuflt. The
 * same operations on the same quads in the same order as 0x60A0 / 0x5A98, so exponent-255 operands, overflow and underflow give what the lifted code gives; its speed
 * is the lifted code's per float operation (a fast path for ordinary operands, a per-lane slow path for the others), without the rest of its statements. */
FI u128 v2u(V v) { u128 u; memcpy(&u, &v, 16); return u; }
FI V u2v(u128 u) { V v; memcpy(&v, &u, 16); return v; }
FI V lfm(V a, V c) { return u2v(spu_fm_lean(v2u(a), v2u(c))); }
FI V lfa(V a, V c) { return u2v(spu_fa_lean(v2u(a), v2u(c))); }
FI V lfs(V a, V c) { return u2v(spu_fs_lean(v2u(a), v2u(c))); }
FI V lfma(V a, V c, V d) { return u2v(spu_fma_lean(v2u(a), v2u(c), v2u(d))); }
FI V lfnms(V a, V c, V d) { return u2v(spu_fnms_lean(v2u(a), v2u(c), v2u(d))); }
/* fcgt lane: both operands flushed (exponent 0 -> +0), then compared as sign-magnitude (spu__ln_key) */
FI int32_t xkey(uint32_t x) { if (!(x & 0x7F800000u)) x = 0; return (int32_t)(x ^ ((uint32_t)((int32_t)x >> 31) >> 1)); }
FI int xfcgt(uint32_t a, uint32_t c) { return xkey(a) > xkey(c); }
/* fcgt on two values that are results or constants (fast form: no exponent 0 but +0, no 255) */
FI int fgt0(const int X, V x, V y)
{
    if (X) return xfcgt(W(x, 0), W(y, 0));
    return _mm_comigt_ss(FV(x), FV(y));
}
static inline V vabs(V x) { return _mm_and_si128(x, splat(0x7FFFFFFFu)); }
static inline V frest_fi(V x)
{
    u128 a, e; memcpy(&a, &x, 16);
    e = spu_frest(a);
    const u128 r = spu_fi(a, e);
    V o; memcpy(&o, &r, 16); return o;
}
/* cuflt(cfltu(x, 141), 123): x scaled to 32-bit fixed point and back */
static inline uint32_t fix32(uint32_t x)
{
    const uint32_t e = x >> 23 & 0xFF;
    if ((x & 0x80000000u) || e == 0) return 0;
    uint32_t u;
    if (e >= 127) u = 0xFFFFFFFFu;
    else {
        const uint32_t m = (x & 0x7FFFFF) | 0x800000;
        u = e >= 118 ? m << (e - 118) : (118 - e >= 32 ? 0 : m >> (118 - e));
    }
    if (!u) return 0;
    const int n = 31 - __builtin_clz(u);
    const uint32_t mant = n >= 23 ? u >> (n - 23) : u << (23 - n);
    return (uint32_t)(n + 127 - 32) << 23 | (mant & 0x7FFFFF);
}
static inline V vfix32(V x)
{
    return _mm_setr_epi32((int)fix32(W(x, 0)), (int)fix32(W(x, 1)), (int)fix32(W(x, 2)), (int)fix32(W(x, 3)));
}

/* (x*a + y*b) + z*c of two quads, as the SPU sums the products (lane 0; the
 * w lanes are left out, so they raise nothing) */
FI V dot3(const int X, V x, V y)
{
    if (X) {                                  /* the lifted sequence: the products, then (p0 + p1) + p2 in lane 0 (w zeroed: lane 3 is not used) */
        const V p = lfm(_mm_blend_epi32(x, _mm_setzero_si128(), 8), _mm_blend_epi32(y, _mm_setzero_si128(), 8));
        return lfa(lfa(p, ROT1(p)), ROT2(p));
    }
    const __m128 p = fm(_mm_blend_epi32(x, _mm_setzero_si128(), 8), _mm_blend_epi32(y, _mm_setzero_si128(), 8));
    return IV(_mm_add_ss(_mm_add_ss(p, _mm_movehdup_ps(p)), _mm_movehl_ps(p, p)));
}
/* the plane's signed distance of v (lane 0); v's x, y, z checked */
FI V pdist(B* b, const int X, V* facc, V pl, V v, V dsp)
{
    (void)b;
    if (X) return lfs(dot3(X, pl, v), dsp);
    *facc = _mm_or_si128(*facc, _mm_cmpeq_epi32(_mm_and_si128(v, splat(0x7F800000u)), splat(0x7F800000u)));   /* exponent 255 in a lane: tested once per polygon */
    return IV(_mm_sub_ss(FV(dot3(X, pl, v)), FV(dsp)));
}
/* the exponent-255 accumulator of the vertex loops: a hit in x, y or z abandons the run (float) */
FI void facc_test(B* b, const int X, V facc)
{
    if (!X && __builtin_expect(_mm_movemask_ps(FV(facc)) & XYZ, 0)) b->bad |= BAD_FLOAT;
}

/* ------------------------------------------------------------------ the four functions */
/* append entry quad e to the list at l (word 0 = count) */
static inline void l_append(B* b, uint32_t l, V e)
{
    const V h = LQ(b, l);
    const uint32_t c = W(h, 0);
    SQ(b, l, SETW(h, 0, c + 1));
    SQ(b, c * 16 + l + 16, e);
}
/* the lifted tail of a polygon: the list header is read, the plane quad of the old polygon is read and written to the new one, then the header and the entry are written. Done in that
 * order (a list header on the new polygon's plane quad is read before the plane is written). */
static inline void l_append_plane(B* b, uint32_t l, uint32_t np, uint32_t op, V e)
{
    const V h = LQ(b, l);
    const V pq = LQ(b, op);
    SQ(b, np, pq);
    const uint32_t c = W(h, 0);
    SQ(b, l, SETW(h, 0, c + 1));
    SQ(b, c * 16 + l + 16, e);
}

/* the bytes of a polygon of c vertices, lane-wise (the SPU takes c from the
 * polygon's header quad, whose other words go along in the other lanes) */
static inline V PSIZE(V c) { return ADDI(_mm_slli_epi32(ADDI(c, 2), 4), 32); }

/* copy n vertex-pointer quads */
static inline void qcopy(B* b, uint32_t dst, uint32_t src, int32_t n)
{
    for (int32_t k = 0; k < n; k++) SQ(b, dst + 16 * k, LQ(b, src + 16 * k));
}

/* Where the edges A -> C and B -> D cross the plane: the SPU computes the
 * four distances (C, A, D, B) in one quad, both parameters with one
 * reciprocal, and quantizes them to 32-bit fixed point (cfltu/cuflt). */
FI void crossings(B* b, const int X, V pl, V A, V Bv, V C, V D, V* nv1, V* nv2)
{
    if (X) {
        /* the lifted statements (0x60A0 at 0x6340), operation for operation, on the lean forms */
        const V nx = SPLAT(pl, 0), ny = SPLAT(pl, 1), nz = SPLAT(pl, 2), dsp = SPLAT(pl, 3), one = splat(0x3F800000u);
        const V CA = lfs(C, A), DB = lfs(D, Bv);
        const V Xv = _mm_setr_epi32((int)W(C, 0), (int)W(A, 0), (int)W(D, 0), (int)W(Bv, 0));
        const V Yv = _mm_setr_epi32((int)W(C, 1), (int)W(A, 1), (int)W(D, 1), (int)W(Bv, 1));
        const V Zv = _mm_setr_epi32((int)W(C, 2), (int)W(A, 2), (int)W(D, 2), (int)W(Bv, 2));
        const V dd = lfs(lfma(Zv, nz, lfma(Xv, nx, lfm(Yv, ny))), dsp);
        const V dr = ROT1(dd);
        const V den = lfs(dr, dd);
        const V e = frest_fi(den);
        const V rcp = lfma(lfnms(e, den, one), e, e);
        const V t = lfm(rcp, dr);
        const V tq = u2v(spu_cuflt(spu_cfltu(v2u(t), 141), 123));
        *nv1 = lfma(SPLAT(tq, 0), CA, A);
        *nv2 = lfma(SPLAT(tq, 2), DB, Bv);
        return;
    }
    const V nx = SPLAT(pl, 0), ny = SPLAT(pl, 1), nz = SPLAT(pl, 2), dsp = SPLAT(pl, 3), one = splat(0x3F800000u);
    e255(b, X, A, ALL); e255(b, X, Bv, ALL); e255(b, X, C, ALL); e255(b, X, D, ALL);
    const V CA = IV(fs(C, A)), DB = IV(fs(D, Bv));
    const V Xv = _mm_setr_epi32((int)W(C, 0), (int)W(A, 0), (int)W(D, 0), (int)W(Bv, 0));
    const V Yv = _mm_setr_epi32((int)W(C, 1), (int)W(A, 1), (int)W(D, 1), (int)W(Bv, 1));
    const V Zv = _mm_setr_epi32((int)W(C, 2), (int)W(A, 2), (int)W(D, 2), (int)W(Bv, 2));
    const V dd = canon(fs(IV(fma_(Zv, nz, IV(fma_(Xv, nx, IV(fm(Yv, ny)))))), dsp));
    const V dr = ROT1(dd);
    /* lanes 1 and 3 are not used: 1.0 there, so they raise nothing */
    const V den = _mm_blend_epi32(canon(fs(dr, dd)), one, 0xA);
    const V e = frest_fi(den);
    e255(b, X, e, ALL);
    const V rcp = IV(fma_(IV(fnms(e, den, one)), e, e));
    const V t = vfix32(IV(fm(rcp, dr)));
    *nv1 = canon(fma_(SPLAT(t, 0), CA, A));
    *nv2 = canon(fma_(SPLAT(t, 2), DB, Bv));
}

/* 0x60A0 (both = 1: negative side to list ln, positive to lp) and 0x5A98
 * (both = 0: positive side only). sp, r1: 0x68D8's stack pointer and r1. */
FI void split(B* b, const int X, int both, uint32_t S, V pl, uint32_t L, uint32_t ln, uint32_t lp, V r1)
{
    const uint32_t sp = W(r1, 0);
    const uint32_t flo = (sp - 0x30) & LSQ;                /* the slot quads [flo, flo + 0x30) */
    SQ(b, sp - 0x50, r1);
    const int32_t cnt = (int32_t)LW(b, L, 0);
    if (cnt <= 0) return;
    if (!pool_same(b)) { b->bad |= BAD_POOL; return; }       /* the constants are read once, at the entry of every split */
    /* read intervals: the end of the highest one that starts below the pool top the walk step started from (what this split writes lies above its final pool top and below that one) */
    uint32_t rend = 0, rwrap = 0;
#define UPD(s_, e_) do { const uint32_t ss_ = (s_) & LSQ, ee_ = ss_ + (e_); rwrap |= ee_ > 0x40000u; if (ss_ < b->pprev && ee_ > rend) rend = ee_; } while (0)
    UPD(L, 16u + 16u * (uint32_t)cnt);
    const V dsp = SPLAT(pl, 3);
    e255(b, X, pl, ALL);
    const V c99 = splat(0x3F7FBE76u), c01 = splat(0x3DCCCCCCu);
    V facc = _mm_setzero_si128();
    uint32_t ea = L + 16;
    for (int32_t k = 0; k < cnt; k++, ea += 16) {
        facc_test(b, X, facc);
        if (b->bad) return;
        const V E = LQ(b, ea);
        const uint32_t p = W(E, 0);
        if (p & 15) { b->bad |= BAD_LAYOUT; return; }
        /* coplanar: parallel planes and vertex 0 within 0.1 */
        const V pp = LQ(b, p);
        const uint32_t v0p = LW(b, p + 0x20, 0);
        const V v0 = LQ(b, v0p);
        UPD(p, 0x30u); UPD(v0p, 16u);
        e255(b, X, pp, XYZ);
        const V dn = dot3(X, pl, pp);
        const V d0 = pdist(b, X, &facc, pl, v0, dsp);
        if (fgt0(X, vabs(dn), c99) && fgt0(X, c01, vabs(d0))) {
            l_append(b, lp, E);
            if (both) l_append(b, ln, E);
            continue;
        }
        if (memcmp(b->ls + 0xA440, k_pool_be, 32) != 0) { b->bad |= BAD_POOL; return; }   /* the lifted code reads 0xA440 / 0xA450 again before every vertex loop */
        const int32_t n = (int32_t)LW(b, p + 0x10, 1);
        if (n <= 0 || n > 4096) { b->bad |= BAD_LAYOUT; return; }
        const uint32_t vb = p + 0x20;
        int32_t slot[3] = { -1, -1, -1 };
        /* The lifted loop first sets its three slot quads (sp-0x30 .. sp-0x10) to -1 (before it reads the polygon's header quad) and stores each slot as the loop goes; here they are stored after
         * the loop. A polygon (plane, header, vertex pointers) or a vertex that lies on a slot quad would be read by the lifted code as it is mid-loop: declined. (Found by the re-run structure
         * fuzz, seeds 66 and 117.) */
        UPD(p, 0x20u + 16u * (uint32_t)n);
        const uint32_t pq = p & LSQ;          /* the polygon: plane quad, header quad, then the n vertex pointers */
        uint32_t hit = (((flo - pq) & LSQ) < 0x20u + 16u * (uint32_t)n) | (((pq - flo) & LSQ) < 0x30u);
        const uint32_t vl = LW(b, vb + 16 * (n - 1), 0);
        hit |= (((vl & LSQ) - flo) & LSQ) < 0x30u;
        int prev = fgt0(X, _mm_setzero_si128(), pdist(b, X, &facc, pl, LQ(b, vl), dsp));
        int cur = prev;
        for (int32_t i = 0; i < n; i++) {
            const uint32_t vp = LW(b, vb + 16 * i, 0);
            UPD(vp, 16u);
            hit |= (((vp & LSQ) - flo) & LSQ) < 0x30u;
            cur = fgt0(X, _mm_setzero_si128(), pdist(b, X, &facc, pl, LQ(b, vp), dsp));
            slot[cur + (prev ^ 1)] = i;
            prev = cur;
        }
        if (hit) { b->bad |= BAD_LAYOUT; return; }
        facc_test(b, X, facc);
        SQ(b, sp - 0x30, splat((uint32_t)slot[0]));
        SQ(b, sp - 0x20, splat((uint32_t)slot[1]));
        SQ(b, sp - 0x10, splat((uint32_t)slot[2]));
        if (b->bad) return;
        const int32_t s0 = slot[0], s2 = slot[2];
        if (s0 < 0) {                                    /* all on one side */
            if (!cur) l_append(b, lp, E);
            else if (both) l_append(b, ln, E);
            continue;
        }
        /* the two crossing edges: A -> C enters the positive side at s0, B -> D leaves it at s2 */
        const int32_t a0 = (s0 + n - 1) % n, a2 = (s2 + n - 1) % n;
        const V sq = LQ(b, S + 0x50);
        const V t32 = ADDI(ROT3(sq), -32), t16 = ADDI(ROT3(sq), -16);
        if (W(t32, 0) & 15) { b->bad |= BAD_LAYOUT; return; }
        pool_set(b, S, sq, W(t32, 0));
        const uint32_t ea0 = LW(b, vb + 16 * a0, 0), ea2 = LW(b, vb + 16 * a2, 0);
        const uint32_t ec = LW(b, vb + 16 * s0, 0), ed = LW(b, vb + 16 * s2, 0);
        const V A = LQ(b, ea0), Bv = LQ(b, ea2), C = LQ(b, ec), D = LQ(b, ed);
        V nv1, nv2;
        crossings(b, X, pl, A, Bv, C, D, &nv1, &nv2);
        if (b->bad) return;
        SQ(b, W(t32, 0), nv1);
        SQ(b, W(t16, 0), nv2);
        V P1, P2 = _mm_setzero_si128();
        if (s2 > s0) {                                   /* positive run s0..s2-1 */
            const int32_t c1 = s2 - s0;
            P1 = ADDI(t32, -(32 + 16 * (c1 + 2)));
            const uint32_t q1 = W(P1, 0);
            const V h = LQ(b, p + 0x10);
            pool_set(b, S, LQ(b, S + 0x50), q1);
            SW(b, q1 + 0x10, 0, W(h, 0));
            SW(b, q1 + 0x10, 1, (uint32_t)(c1 + 2));
            qcopy(b, q1 + 0x20, vb + 16 * s0, c1);
            SQ(b, q1 + 16 * c1 + 0x30, t32);
            SQ(b, q1 + 16 * c1 + 0x20, t16);
            if (both) {                                  /* negative: 0..s0-1, new1, new2, s2..n-1 */
                const int32_t c2 = n - c1;
                const V h2 = LQ(b, p + 0x10), sq3 = LQ(b, S + 0x50);
                P2 = _mm_sub_epi32(ROT3(sq3), PSIZE(ADDI(ROT1(h2), -c1)));
                const uint32_t q2 = W(P2, 0);
                pool_set(b, S, sq3, q2);
                SW(b, q2 + 0x10, 0, W(h2, 0));
                SW(b, q2 + 0x10, 1, (uint32_t)(c2 + 2));
                qcopy(b, q2 + 0x20, vb, s0);
                qcopy(b, q2 + 0x20 + 16 * (s0 + 2), vb + 16 * s2, n - s2);
                SQ(b, q2 + 16 * s0 + 0x30, t16);
                SQ(b, q2 + 16 * s0 + 0x20, t32);
            }
        } else {                                         /* positive run s0..n-1, 0..s2-1 */
            const int32_t c1 = n - (s0 - s2);
            const V h = LQ(b, p + 0x10);
            P1 = _mm_sub_epi32(t32, PSIZE(ADDI(ROT1(h), -(s0 - s2))));
            const uint32_t q1 = W(P1, 0);
            pool_set(b, S, LQ(b, S + 0x50), q1);
            SW(b, q1 + 0x10, 0, W(h, 0));
            SW(b, q1 + 0x10, 1, (uint32_t)(c1 + 2));
            qcopy(b, q1 + 0x20, vb, s2);
            qcopy(b, q1 + 0x20 + 16 * (s2 + 2), vb + 16 * s0, n - s0);
            if (both) {
                SQ(b, q1 + 16 * s2 + 0x30, t32);
                SQ(b, q1 + 16 * s2 + 0x20, t16);
                const int32_t c2 = s0 - s2;              /* negative: s2..s0-1, new1, new2 */
                const V sq3 = LQ(b, S + 0x50), h2 = LQ(b, p + 0x10);
                P2 = ADDI(ROT3(sq3), -(32 + 16 * (c2 + 2)));
                const uint32_t q2 = W(P2, 0);
                pool_set(b, S, sq3, q2);
                SW(b, q2 + 0x10, 0, W(h2, 0));
                SW(b, q2 + 0x10, 1, (uint32_t)(c2 + 2));
                qcopy(b, q2 + 0x20, vb + 16 * s2, c2);
                SQ(b, q2 + 16 * c2 + 0x30, t16);
                SQ(b, q2 + 16 * c2 + 0x20, t32);
            } else {
                SQ(b, q1 + 16 * s2 + 0x20, t16);
                SQ(b, q1 + 16 * s2 + 0x30, t32);
            }
        }
        l_append_plane(b, lp, W(P1, 0), p, P1);
        if (both) l_append_plane(b, ln, W(P2, 0), p, P2);
    }
    facc_test(b, X, facc);                               /* the last polygon's coplanar test and vertices */
    if (rwrap || rend > LW(b, S + 0x50, 3)) b->bad |= BAD_LAYOUT;   /* something the split read lies in what it wrote */
#undef UPD
}

/* 0x4A88: the planes of list l as nodes, last entry first; word 0 of each
 * node's second quad is 0 for the last one. 0: the table is full (the
 * overflow flag is set) */
static int add_nodes(B* b, uint32_t S, uint32_t l)
{
    int32_t i = (int32_t)LW(b, l, 0) - 1;
    if (i < 0) return 1;
    const uint32_t base = LW(b, S + 0x30, 1);
    if (base & 15) { b->bad |= BAD_LAYOUT; return 0; }
    for (;; i--) {
        const uint32_t cap = LW(b, S + 0x40, 1);
        const V s30 = LQ(b, S + 0x30);
        const V e = LQ(b, l + 16 + 16 * (uint32_t)i);
        if (!((int32_t)cap > (int32_t)W(s30, 2))) {        /* full: the overflow flag, byte 0 of S+0x30 */
            const V q = LQ(b, S + 0x30);
            SQ(b, S + 0x30, SETW(q, 0, (W(q, 0) & 0x00FFFFFFu) | 0x01000000u));
            return 0;
        }
        const uint32_t c = W(s30, 2);
        SQ(b, S + 0x30, SETW(s30, 2, c + 1));
        const uint32_t rec = c * 32 + base;
        SQ(b, rec, LQ(b, W(e, 0)));
        SW(b, rec + 0x10, 0, i != 0);
        SW(b, rec + 0x10, 1, 0);
        if (i == 0) return 1;
    }
}

/* a split on host float; when a value it cannot do shows up (the exponent-255 tests of the splits, or a sticky overflow / invalid flag) the quads it wrote are put back, the flags
 * cleared and the same split is run again on the exact forms: the exact work is only that node's. The state after the retry is the one the lifted split leaves.
 * Only a split that starts with b->bad == 0 is retried (pool_set and add_nodes set BAD_LAYOUT without returning, and the next split's exponent test must not turn that
 * call into a retried, natively finished one): with a flag already set the call is declined at its end whatever the split finds. */
#define SPLIT_TRY(both, S_, pl_, L_, ln_, lp_, r1_) do {                                              \
        const int pre_ = b->bad;                          /* a layout (or other) flag set before this split stays set */ \
        const uint32_t mark_ = b->j ? b->j->n : 0;                                                      \
        split(b, 0, both, S_, pl_, L_, ln_, lp_, r1_);                                                  \
        if (FPF_BAD()) b->bad |= BAD_FLOAT;                                                             \
        if (!pre_ && (b->bad & BAD_FLOAT) && b->allow_exact) {                                          \
            j_undo_to(b->j, b->ls, mark_); b->bad = pre_; FPF_CLEAR(); b->retried = 1;                  \
            split(b, 1, both, S_, pl_, L_, ln_, lp_, r1_);                                              \
            FPF_CLEAR();                                                                                \
        }                                                                                               \
    } while (0)

/* 0x68D8 */
static NOINL void bsp_main(B* b, const u128* g)
{
    V r[128];
    memcpy(r, g, sizeof r);
    const uint32_t sp = W(r[1], 0);
    const uint32_t S = W(r[3], 0);
    SQ(b, sp - 0x30, r[82]); SQ(b, sp + 0x10, r[0]); SQ(b, sp - 0x10, r[80]); SQ(b, sp - 0x20, r[81]);
    SQ(b, sp - 0x40, r[83]); SQ(b, sp - 0x50, r[84]); SQ(b, sp - 0x60, r[85]); SQ(b, sp - 0x70, r[86]);
    SQ(b, sp - 0x80, r[87]); SQ(b, sp - 0xA0, r[1]);
    const V r1 = ADDI(r[1], -160);
    if (S & 15) { b->bad |= BAD_LAYOUT; return; }
    b->floor = LW(b, S + 0x50, 2);
    {   /* the lifted splits store their frame (r1 save, slot quads) and only then re-read 0xA440 / 0xA450: a frame on the constants makes them read their own stores */
        const uint32_t fl = (sp - 0xF0u) & LSQ;
        if ((((0xA440u - fl) & LSQ) < 0x120u) || (((fl - 0xA440u) & LSQ) < 0x40u)) { b->bad |= BAD_POOL; return; }
    }
    if ((int64_t)LW(b, S + 0x50, 3) > (int64_t)sp - 0xF0) { b->bad |= BAD_LAYOUT; return; }   /* the pool grows down from here: it must stay under the frames of this function and of its splits [sp - 0xF0, sp + 0x20) */
    V N = r[4], L = r[5];
    if (!W(N, 0)) return;
    unsigned steps = 0;
    while (!(LW(b, S + 0x30, 0) >> 24)) {             /* until the overflow flag */
        if (++steps > 1u << 20) { b->bad |= BAD_RUNAWAY; return; }
        const uint32_t n = W(N, 0);
        if (n & 15) { b->bad |= BAD_LAYOUT; return; }
        /* the positive-side list */
        const V lh = LQ(b, W(L, 0)), s50 = LQ(b, S + 0x50);
        b->pprev = W(ROT3(s50), 0);
        const V Lp = _mm_sub_epi32(ROT3(s50), ADDI(_mm_slli_epi32(lh, 4), 16));
        pool_set(b, S, s50, W(Lp, 0));
        if (W(Lp, 0) & 15) { b->bad |= BAD_LAYOUT; return; }
        SW(b, W(Lp, 0), 0, 0);
        const V kids = LQ(b, n + 0x10);
        if (!W(kids, 0)) {
            SPLIT_TRY(0, S, LQ(b, n), W(L, 0), 0, W(Lp, 0), r1);
        } else {
            const V lh2 = LQ(b, W(L, 0)), s50b = LQ(b, S + 0x50);
            const V Ln = _mm_sub_epi32(Lp, ADDI(_mm_slli_epi32(lh2, 4), 16));
            pool_set(b, S, s50b, W(Ln, 0));
            if (W(Ln, 0) & 15) { b->bad |= BAD_LAYOUT; return; }
            SW(b, W(Ln, 0), 0, 0);
            SPLIT_TRY(1, S, LQ(b, n), W(L, 0), W(Ln, 0), W(Lp, 0), r1);
            if (b->bad) return;
            if ((int32_t)LW(b, W(Ln, 0), 0) > 0) {   /* push (child 0, negative list) */
                const V s40 = LQ(b, S + 0x40);
                const uint32_t c = W(s40, 3);
                SQ(b, S + 0x40, SETW(s40, 3, c + 1));
                const uint32_t rec = c * 32 + W(s40, 2);
                SQ(b, rec + 0x10, Ln);
                const V k = LQ(b, n + 0x10);
                const V z = _mm_cmpeq_epi32(k, _mm_setzero_si128());
                SQ(b, rec, _mm_andnot_si128(z, _mm_add_epi32(N, _mm_slli_epi32(k, 5))));
            }
        }
        if (b->bad) return;
        V next = _mm_setzero_si128();
        if ((int32_t)LW(b, W(Lp, 0), 0) > 0) {
            const V k = LQ(b, n + 0x10);
            if (!W(k, 1)) {                              /* no child 1: the list becomes nodes */
                const uint32_t before = LW(b, S + 0x30, 2);
                if (add_nodes(b, S, W(Lp, 0))) {          /* the node now links to them */
                    const uint32_t base = LW(b, S + 0x30, 1);
                    const V k2 = LQ(b, n + 0x10);
                    SQ(b, n + 0x10, SETW(k2, 1, before - (uint32_t)((int32_t)(n - base) >> 5)));
                }
            } else {
                next = _mm_add_epi32(N, _mm_slli_epi32(ROT1(k), 5));
                if (W(next, 0)) { N = next; L = Lp; continue; }
            }
        }
        /* pop, or stop */
        const V s40 = LQ(b, S + 0x40);
        if ((int32_t)W(s40, 3) > 0) {
            const uint32_t c = W(s40, 3);
            SQ(b, S + 0x40, SETW(s40, 3, c - 1));
            const uint32_t rec = c * 32 + W(s40, 2);
            L = LQ(b, rec - 0x10);
            N = LQ(b, rec - 0x20);
        } else N = next;
        if (!W(N, 0)) return;
    }
}

/* the constant quadwords of the data area the lifted 0x60A0 / 0x5A98 read (0xA440..0xA47F: shuffle controls; the dot product sums
 * lanes 0, 1, 2 in that order through them, the edge quad is built through 0xA460 / 0xA470) */
static const uint32_t k_pool[4][4] = {
    { 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u }, { 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u, 0x14151617u },
    { 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u }, { 0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu } };
static int pool_ok(const uint8_t* ls, int nq)
{
    for (int q = 0; q < nq; q++) {
        const uint8_t* p = ls + 0xA440 + 16 * q;
        for (int w = 0; w < 4; w++)
            if ((uint32_t)(p[4 * w] << 24 | p[4 * w + 1] << 16 | p[4 * w + 2] << 8 | p[4 * w + 3]) != k_pool[q][w]) return 0;
    }
    return 1;
}

/* Run 0x68D8 on (gpr, ls). 1: done, the state is the function's result; 0:
 * nothing changed (the lifted function must run). allow_exact: the retry on
 * exact float forms after an attempt abandoned for a float reason. */
static SPU_THREAD_LOCAL Journal* t_j;
static pthread_key_t s_tkey_j, s_tkey_c;      /* the thread's buffers (the journal; the check-run copies, one allocation) are freed by the pthread destructor, from its argument, when the thread ends */
static pthread_once_t s_tonce = PTHREAD_ONCE_INIT;
static int s_tkey_ok;
static void tkey_make(void) { s_tkey_ok = pthread_key_create(&s_tkey_j, free) == 0 && pthread_key_create(&s_tkey_c, free) == 0; }
static SPU_THREAD_LOCAL int t_why;       /* BAD_* bits of the last decline (0 after a call that ran) */
static SPU_THREAD_LOCAL int t_exact;     /* the last call that ran needed the exact retry */
#ifdef J216_TEST_HOOKS
unsigned long j216_t_exact, j216_t_jmax;
#endif
static int bsp_run(u128* gpr, uint8_t* ls, int allow_exact)
{
    if (!t_j) {
        t_j = (Journal*)calloc(1, sizeof *t_j); if (!t_j) return 0;
        pthread_once(&s_tonce, tkey_make);
        if (s_tkey_ok) pthread_setspecific(s_tkey_j, t_j);
    }
    t_exact = 0;
    if (!pool_ok(ls, 4)) { t_why = BAD_POOL; return 0; }
    B b = { ls, t_j, 0, 0, allow_exact, 0, 0 };
#if EDGE_SIMDE
    edge_fp_saved fp;
    edge_fp_enter(&fp);                          /* FPCR = the SPU's mode, FPSR flags cleared */
#else
    const unsigned csr = _mm_getcsr();
    _mm_setcsr(CSR_FAST);
#endif
    bsp_main(&b, gpr);
    if (!b.bad && FPF_BAD()) b.bad |= BAD_FLOAT;  /* (every split is tested after its run; this is the last word) */
#if EDGE_SIMDE
    edge_fp_leave(&fp);
#else
    _mm_setcsr(csr);
#endif
    t_why = b.bad;
    if (b.bad) { j_undo(t_j, ls); t_exact = 0; return 0; }
    t_exact = b.retried;
#ifdef J216_TEST_HOOKS
    if (t_j->n > j216_t_jmax) j216_t_jmax = t_j->n;
#endif
    j_clear(t_j);
    {   /* the lifted epilogue reloads r0 and the callee-saved r80..r87 from the frame it saved them in (a frame the run itself trampled gives what it gives) */
        B rb = { ls, NULL, 0, 0, 0, 0, 0 };
        const uint32_t sp = W(_mm_loadu_si128((const __m128i*)&gpr[1]), 0);
        const V q0 = LQ(&rb, sp + 0x10), q80 = LQ(&rb, sp - 0x10), q81 = LQ(&rb, sp - 0x20), q82 = LQ(&rb, sp - 0x30), q83 = LQ(&rb, sp - 0x40),
                q84 = LQ(&rb, sp - 0x50), q85 = LQ(&rb, sp - 0x60), q86 = LQ(&rb, sp - 0x70), q87 = LQ(&rb, sp - 0x80);
        memcpy(&gpr[0], &q0, 16); memcpy(&gpr[80], &q80, 16); memcpy(&gpr[81], &q81, 16); memcpy(&gpr[82], &q82, 16); memcpy(&gpr[83], &q83, 16);
        memcpy(&gpr[84], &q84, 16); memcpy(&gpr[85], &q85, 16); memcpy(&gpr[86], &q86, 16); memcpy(&gpr[87], &q87, 16);
    }
    return 1;
}
int j220_bsp_run(u128* gpr, uint8_t* ls) { return bsp_run(gpr, ls, 1); }
int j220_bsp_why(void) { return t_why; }

/* ---------------------------------------------------------------------------------- 0x4D80: the order of a polygon list
 * 0x4D80(r3 = Q, r4 = L): L's quad has the entry count N in word 0, the entries (word 0 a polygon pointer, the other words carried along) follow
 * at L+16+16k. A selection sort: for i = 0 .. N-2 the entry at i is exchanged with the best of the entries i .. N-1, best being the one
 *   (1) with the smaller count (word 0 of the quad at polygon+0x10) among those that do not exceed the best count so far (start 4), and
 *   (2) whose largest dot product of its plane normal (xyz of the quad at polygon+0) with the planes of the entries 0 .. i-1 (for i = 0: with the
 *       plane quad at Q) is the smaller (start: Smax); an entry is taken when (key so far > its key) or (count so far > its count).
 * The dot product is the SPU's (a0*b0 + a1*b1) + a2*b2, the comparison its fcgt (flush, sign-magnitude key). The lifted code recomputes the
 * maxima for every candidate at every i (N^3/6 dot products); this keeps them, a maximum over a set being independent of the order it is
 * built in (fcgt is a total preorder on the flushed values, and a dot product is symmetric: fm is commutative, the sum order is fixed), so
 * the work is N^2/2. All reads are done first (the list's entries, the planes and counts they point to, Q's plane); the exchanges are
 * stored last, in the lifted order. Declined (nothing stored): N > K4D_MAX, a polygon quad inside the list's own quads (the lifted loop would
 * read what the exchanges wrote), the list wrapping the end of the store, and the case the lifted code takes with no candidate (best stays -1:
 * it exchanges entry i with the list's header quad). The registers: the lifted function writes only r2..r54, none live after any call site
 * (callsites216.py on 7C40 and 8648: r1 and r80..r127 only), so none is written. */
#define K4D_MAX 256
static inline float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
/* the SPU dot product of the xyz of two planes (lane 0), host float in the SPU's FPCR mode (X = 0; every |component| below 2^62, so no operation can
 * overflow: 3 * 2^124 < 2^126) or the exact lane forms (X = 1) */
FI uint32_t dot3w(const int X, const uint32_t* a, const uint32_t* c)
{
    if (X) {
        const V p = lfm(_mm_setr_epi32((int)a[0], (int)a[1], (int)a[2], 0), _mm_setr_epi32((int)c[0], (int)c[1], (int)c[2], 0));
        return W(lfa(lfa(p, ROT1(p)), ROT2(p)), 0);
    }
    return f2u((u2f(a[0]) * u2f(c[0]) + u2f(a[1]) * u2f(c[1])) + u2f(a[2]) * u2f(c[2]));
}
static inline void st_ls(uint8_t* ls, uint32_t a, V v) { _mm_storeu_si128((__m128i*)(ls + (a & LSQ)), _mm_shuffle_epi8(v, BSW)); }
FI int k4D80_core(const int X, uint8_t* ls, uint32_t L, int32_t N, uint32_t (*pl)[4], int32_t* cnt, const uint32_t* Qp, uint32_t* mx, int32_t* swp)
{
    for (int32_t j = 0; j < N; j++) mx[j] = 0xFFFFFFFFu;
    for (int32_t i = 0; i < N - 1; i++) {
        int32_t bi = -1, bc = 4; uint32_t bk = 0x7FFFFFFFu;
        for (int32_t j = i; j < N; j++) {
            if (cnt[j] > bc) continue;                                  /* the lifted loop skips a candidate whose count exceeds the best so far */
            const uint32_t key = i ? mx[j] : dot3w(X, pl[j], Qp);
            if (xkey(bk) > xkey(key) || bc > cnt[j]) { bi = j; bc = cnt[j]; bk = key; }
        }
        if (bi < 0) return 0;                                           /* the lifted code exchanges entry i with the header quad here */
        swp[i] = bi;
        if (bi != i) {
            uint32_t t4[4]; memcpy(t4, pl[i], 16); memcpy(pl[i], pl[bi], 16); memcpy(pl[bi], t4, 16);
            const int32_t tc = cnt[i]; cnt[i] = cnt[bi]; cnt[bi] = tc;
            const uint32_t tm = mx[i]; mx[i] = mx[bi]; mx[bi] = tm;
        }
        for (int32_t j = i + 1; j < N; j++) {                            /* the maxima over the entries 0..i for the next round */
            const uint32_t d = dot3w(X, pl[j], pl[i]);
            if (xkey(d) > xkey(mx[j])) mx[j] = d;
        }
    }
    (void)ls; (void)L;
    return 1;
}
static NOINL int k4D80_fast(uint8_t* ls, uint32_t L, int32_t N, uint32_t (*pl)[4], int32_t* cnt, const uint32_t* Qp, uint32_t* mx, int32_t* swp)
{ return k4D80_core(0, ls, L, N, pl, cnt, Qp, mx, swp); }
static NOINL int k4D80_exact(uint8_t* ls, uint32_t L, int32_t N, uint32_t (*pl)[4], int32_t* cnt, const uint32_t* Qp, uint32_t* mx, int32_t* swp)
{ return k4D80_core(1, ls, L, N, pl, cnt, Qp, mx, swp); }
enum { KD_OK = 0, KD_SIZE, KD_ALIAS, KD_QUIRK, KD_POOL, KD_N };
static SPU_THREAD_LOCAL int t_kdecl;        /* KD_* of the last decline of a kernel */
static SPU_THREAD_LOCAL int t_kexact;       /* the last kernel call that ran took the exact lane forms */
static int k4D80(spu_context* ctx)
{
    uint8_t* ls = ctx->ls;
    B bb = { ls, NULL, 0, 0, 0, 0, 0 };
    const uint32_t Q = ctx->gpr[3]._u32[0], L = ctx->gpr[4]._u32[0];
    t_kexact = 0;
    const int32_t N = (int32_t)W(LQ(&bb, L), 0);
    if (N <= 1) return 1;                                               /* the lifted function returns at once */
    if (N > K4D_MAX) { t_kdecl = KD_SIZE; return 0; }
    const uint32_t Lq = L & LSQ;
    if ((uint64_t)Lq + 16u * ((uint64_t)N + 1) > 0x40000u) { t_kdecl = KD_SIZE; return 0; }
    if (!pool_ok(ls, 2)) { t_kdecl = KD_POOL; return 0; }
    uint32_t pl[K4D_MAX][4], mx[K4D_MAX], Qp[4];
    int32_t cnt[K4D_MAX], swp[K4D_MAX];
    uint32_t bound = 0;                                                  /* the largest biased exponent of any xyz word read */
    for (int32_t k = 0; k < N; k++) {
        const uint32_t p = W(LQ(&bb, L + 16u + 16u * (uint32_t)k), 0);
        const uint32_t pa = p & LSQ, ha = (p + 0x10u) & LSQ;
        if (pa - Lq < 16u * ((uint32_t)N + 1) || ha - Lq < 16u * ((uint32_t)N + 1)) { t_kdecl = KD_ALIAS; return 0; }
        const V v = LQ(&bb, p);
        pl[k][0] = W(v, 0); pl[k][1] = W(v, 1); pl[k][2] = W(v, 2); pl[k][3] = W(v, 3);
        cnt[k] = (int32_t)W(LQ(&bb, p + 0x10u), 0);
        for (int c = 0; c < 3; c++) { const uint32_t e = pl[k][c] >> 23 & 0xFFu; if (e > bound) bound = e; }
    }
    { const V v = LQ(&bb, Q); Qp[0] = W(v, 0); Qp[1] = W(v, 1); Qp[2] = W(v, 2); Qp[3] = W(v, 3);
      for (int c = 0; c < 3; c++) { const uint32_t e = Qp[c] >> 23 & 0xFFu; if (e > bound) bound = e; } }
    const int X = bound > 188u;                                          /* every |component| below 2^62: a product below 2^124, a sum of three below 2^126, no overflow */
    const unsigned csr = _mm_getcsr(); _mm_setcsr(FPMODE_FAST);
    const int ok = X ? k4D80_exact(ls, L, N, pl, cnt, Qp, mx, swp) : k4D80_fast(ls, L, N, pl, cnt, Qp, mx, swp);
    _mm_setcsr(csr);
    if (!ok) { t_kdecl = KD_QUIRK; return 0; }
    for (int32_t i = 0; i < N - 1; i++) {                               /* the exchanges, in the lifted order */
        const uint32_t ai = L + 16u * (uint32_t)i + 16u, ab = L + 16u * (uint32_t)swp[i] + 16u;
        const V qi = LQ(&bb, ai), qb = LQ(&bb, ab);
        st_ls(ls, ai, qb); st_ls(ls, ab, qi);
    }
    t_kexact = X;
    return 1;
}

/* ---------------------------------------------------------------------------------- the gate: switches, declines, the check run, statistics */
int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));
extern void jobmod_9cb47b0cc0eb_e60c0_spu_func_000068D8(spu_context* ctx);
extern void jobmod_9cb47b0cc0eb_e60c0_spu_func_00004D80(spu_context* ctx);
static int s_mode = -1;                 /* PS3_NATIVE_J220 */
static int s_kmode = 1;                 /* PS3_NATIVE_J216_K */
static unsigned s_kfn = 0xFFFFu;        /* PS3_NATIVE_J216_K_FN: bit 0 the clipper's exact retry, bit 1 0x4D80 */
static unsigned s_j220_fpcr;            /* declines: SPU thread not in RZ + FZ (hz-0.131 counter) */
static unsigned s_dec_float, s_dec_layout, s_dec_runaway, s_dec_pool, s_ran_exact, s_dec_bypass;
static SPU_THREAD_LOCAL int t_bypass;   /* the lifted function re-entered by a check run */
static SPU_THREAD_LOCAL uint8_t* t_chk_ls;
static SPU_THREAD_LOCAL uint8_t* t_chk_nat;
static unsigned long long s_chk_cmp, s_chk_bad, s_chk_bad_reg, s_chk_bad_ls;

/* the natives of this file, for the gate: the clipper (its own entry, its log format since hz-0.131) and the kernels */
enum { KID_4D80 = 0, KID_N };
static const struct { uint32_t addr; const char* name; int ret3; int (*nat)(spu_context*); void (*lifted)(spu_context*); } k_info[KID_N] = {
    { 0x4D80u, "0x4D80", 0, k4D80, jobmod_9cb47b0cc0eb_e60c0_spu_func_00004D80 },
};
static unsigned long long ks_calls[KID_N], ks_native[KID_N], ks_exact[KID_N], ks_decl[KID_N][KD_N], ks_fpcr[KID_N];
static const char* const kd_name[KD_N] = { "ok", "size", "alias", "quirk", "pool" };

/* The check run (the clipper: id -1, a kernel: its id): the native on the real context; when it took the call its registers and store are kept,
 * the context and the store are put back, the lifted function runs for real (its result stays), and r0, r1, r80..r127 (r3 where the function
 * returns a value), pc and the whole store are compared. */
static int j216_check(spu_context* ctx, int id)
{
    if (!t_chk_ls) {
        t_chk_ls = (uint8_t*)malloc(2u * SPU_LS_SIZE);
        if (!t_chk_ls) return 0;
        t_chk_nat = t_chk_ls + SPU_LS_SIZE;
        pthread_once(&s_tonce, tkey_make);
        if (s_tkey_ok) pthread_setspecific(s_tkey_c, t_chk_ls);
    }
    u128 g_in[128], g_nat[128];
    memcpy(g_in, ctx->gpr, sizeof g_in);
    const uint32_t pc_in = ctx->pc, hd_in = ctx->host_depth;
    memcpy(t_chk_ls, ctx->ls, SPU_LS_SIZE);
    const int took = id < 0 ? bsp_run(ctx->gpr, ctx->ls, (s_kfn & 1u) != 0) : k_info[id].nat(ctx);
    if (!took) return 0;                                   /* declined: nothing changed, the lifted function runs as it is */
    memcpy(g_nat, ctx->gpr, sizeof g_nat);
    memcpy(t_chk_nat, ctx->ls, SPU_LS_SIZE);
    const int was_exact = id < 0 ? t_exact : t_kexact;
    memcpy(ctx->gpr, g_in, sizeof g_in);                   /* the context back, then the lifted function for real */
    memcpy(ctx->ls, t_chk_ls, SPU_LS_SIZE);
    ctx->pc = pc_in; ctx->host_depth = hd_in;
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t r0 = ctx->gpr[0]._u32[0];
    t_bypass = 1;
    ctx->host_depth++;
    if (id < 0) jobmod_9cb47b0cc0eb_e60c0_spu_func_000068D8(ctx); else k_info[id].lifted(ctx);
    spu_drain_call(ctx, r0); ctx->host_depth--;
    spu_img_restore(ctx, si);
    t_bypass = 0;
    const int ret3 = id >= 0 && k_info[id].ret3;
    int reg = -1;
    for (int k = 0; k < 128 && reg < 0; k++)
        if ((k < 2 || (k == 3 && ret3) || k >= 80) && memcmp(&ctx->gpr[k], &g_nat[k], 16)) reg = k;
    uint32_t first = 0, bytes = 0;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (!memcmp(ctx->ls + i, t_chk_nat + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++) if (ctx->ls[k] != t_chk_nat[k]) { if (!bytes) first = k; bytes++; }
    }
    const unsigned long long n = __atomic_add_fetch(&s_chk_cmp, 1, __ATOMIC_RELAXED);
    if (reg >= 0) __atomic_add_fetch(&s_chk_bad_reg, 1, __ATOMIC_RELAXED);
    if (bytes) __atomic_add_fetch(&s_chk_bad_ls, 1, __ATOMIC_RELAXED);
    if (reg >= 0 || bytes) {
        const unsigned long long nb = __atomic_add_fetch(&s_chk_bad, 1, __ATOMIC_RELAXED);
        if (nb <= 12)
            fprintf(stderr, "[j216] check DIFFER #%llu (%s, %s): register r%d; %u local-store bytes differ (first at 0x%05X: lifted %02X native %02X)\n", nb,
                    id < 0 ? "clipper" : k_info[id].name, was_exact ? "exact forms" : "host float", reg, bytes, first, bytes ? ctx->ls[first] : 0, bytes ? t_chk_nat[first] : 0);
    }
    if ((n & 1023) == 0) fprintf(stderr, "[j216] check run: %llu calls compared against the lifted functions, %llu differ\n", n, __atomic_load_n(&s_chk_bad, __ATOMIC_RELAXED));
    ctx->pc = ctx->gpr[0]._u32[0];
    return 1;
}

__attribute__((destructor)) static void j216_exit(void)
{
    if (s_kmode == 2)
        fprintf(stderr, "[j216] check run totals (all SPU threads): %llu calls compared against the lifted functions, %llu differ (registers %llu, local store %llu)\n",
                s_chk_cmp, s_chk_bad, s_chk_bad_reg, s_chk_bad_ls);
}

/* the switches, read once (the first call of any native of this file) */
static void gate_init(void)
{
    if (__builtin_expect(__atomic_load_n(&s_mode, __ATOMIC_ACQUIRE) >= 0, 1)) return;
    const char* e = getenv("PS3_NATIVE_J220");
    const int m = !(e && e[0] == '0');
    const char* k = getenv("PS3_NATIVE_J216_K");
    if (k && k[0]) s_kmode = k[0] == '2' ? 2 : k[0] != '0';
    const char* f = getenv("PS3_NATIVE_J216_K_FN");
    if (f && f[0]) s_kfn = (unsigned)strtoul(f, NULL, 16) & 0xFFFFu;
    fprintf(stderr, "[j220] native BSP clipper (image %d, 0x68D8) and kernels (0x4D80): %s%s (mask %X)\n", J220_IMAGE, m ? "on" : "off",
            !m ? "" : s_kmode == 2 ? ", check run against the lifted code" : s_kmode ? ", exact float retry and the kernels on" : ", like hz-0.135 (no exact retry, no kernels; the guards, the reload and the journal stay)", s_kfn);
    __atomic_store_n(&s_mode, m, __ATOMIC_RELEASE);
}

static int j220_entry(spu_context* ctx)
{
    if (t_bypass) { __atomic_add_fetch(&s_dec_bypass, 1, __ATOMIC_RELAXED); return 0; }
    gate_init();
    if (!s_mode) return 0;
#if defined(__aarch64__)
    /* the helpers of this TU (SPU_FLOAT_RZ_ONLY) assume the SPU run's FPCR (RZ + FZ): any other, the lifted code decides */
    if ((edge_getcsr() & EDGE_CSR_FAST) != EDGE_CSR_FAST) { __atomic_add_fetch(&s_j220_fpcr, 1, __ATOMIC_RELAXED); return 0; }
#endif
    {   /* hz-0.131 (audit): calls and declines were never counted; log-spaced totals by reason */
        static unsigned s_calls, s_declined;
        unsigned* const s_fpcr_p = &s_j220_fpcr;
        int r;
        if (s_kmode == 2) r = j216_check(ctx, -1);
        else r = bsp_run(ctx->gpr, ctx->ls, s_kmode && (s_kfn & 1u));
        if (r) {
            if (t_exact) { __atomic_add_fetch(&s_ran_exact, 1, __ATOMIC_RELAXED);
#ifdef J216_TEST_HOOKS
                j216_t_exact++;
#endif
            }
        } else {
            const int w = t_why;
            __atomic_add_fetch(&s_declined, 1, __ATOMIC_RELAXED);
            if (w & BAD_FLOAT) __atomic_add_fetch(&s_dec_float, 1, __ATOMIC_RELAXED);
            else if (w & BAD_LAYOUT) __atomic_add_fetch(&s_dec_layout, 1, __ATOMIC_RELAXED);
            else if (w & BAD_RUNAWAY) __atomic_add_fetch(&s_dec_runaway, 1, __ATOMIC_RELAXED);
            else if (w & BAD_POOL) __atomic_add_fetch(&s_dec_pool, 1, __ATOMIC_RELAXED);
        }
        const unsigned c = __atomic_add_fetch(&s_calls, 1, __ATOMIC_RELAXED);
        if ((c & (c - 1)) == 0 && c >= 64)
            fprintf(stderr, "[j220] %u call(s): native %u (exact float retry %u), declined %u (float %u, layout %u, runaway %u, pool %u; lifted ran), fpcr %u\n", c,
                    c - __atomic_load_n(&s_declined, __ATOMIC_RELAXED), __atomic_load_n(&s_ran_exact, __ATOMIC_RELAXED), __atomic_load_n(&s_declined, __ATOMIC_RELAXED),
                    __atomic_load_n(&s_dec_float, __ATOMIC_RELAXED), __atomic_load_n(&s_dec_layout, __ATOMIC_RELAXED), __atomic_load_n(&s_dec_runaway, __ATOMIC_RELAXED),
                    __atomic_load_n(&s_dec_pool, __ATOMIC_RELAXED), __atomic_load_n(s_fpcr_p, __ATOMIC_RELAXED));
        return r;
    }
}

/* a kernel's entry: the gate of every native of this file but the clipper */
static int j216k_entry(spu_context* ctx, int id)
{
    if (t_bypass) { __atomic_add_fetch(&s_dec_bypass, 1, __ATOMIC_RELAXED); return 0; }
    gate_init();
    if (!s_mode || !s_kmode || !((s_kfn >> (1 + id)) & 1u)) return 0;
    const unsigned long long c = __atomic_add_fetch(&ks_calls[id], 1, __ATOMIC_RELAXED);
#if defined(__aarch64__)
    if ((edge_getcsr() & EDGE_CSR_FAST) != EDGE_CSR_FAST) { __atomic_add_fetch(&ks_fpcr[id], 1, __ATOMIC_RELAXED); return 0; }
#endif
    const int r = s_kmode == 2 ? j216_check(ctx, id) : k_info[id].nat(ctx);
    if (r) {
        __atomic_add_fetch(&ks_native[id], 1, __ATOMIC_RELAXED);
        if (t_kexact) __atomic_add_fetch(&ks_exact[id], 1, __ATOMIC_RELAXED);
    } else __atomic_add_fetch(&ks_decl[id][t_kdecl], 1, __ATOMIC_RELAXED);
    if ((c & (c - 1)) == 0 && c >= 64) {
        fprintf(stderr, "[j216k] kernel %s: %llu call(s): native %llu (exact lane forms %llu), declined %llu (", k_info[id].name, c,
                __atomic_load_n(&ks_native[id], __ATOMIC_RELAXED), __atomic_load_n(&ks_exact[id], __ATOMIC_RELAXED), c - __atomic_load_n(&ks_native[id], __ATOMIC_RELAXED));
        for (int d = 1; d < KD_N; d++) fprintf(stderr, "%s%s %llu", d > 1 ? ", " : "", kd_name[d], __atomic_load_n(&ks_decl[id][d], __ATOMIC_RELAXED));
        fprintf(stderr, ", fpcr %llu; lifted ran)\n", __atomic_load_n(&ks_fpcr[id], __ATOMIC_RELAXED));
    }
    return r;
}
static int j216k_entry_4D80(spu_context* ctx) { return j216k_entry(ctx, KID_4D80); }

__attribute__((constructor)) static void j220_register(void)
{
    spu_native_register(J220_IMAGE, J220_BSP, j220_entry);
    spu_native_register(J220_IMAGE, k_info[KID_4D80].addr, j216k_entry_4D80);
}
