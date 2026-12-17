/* job213_220_native.c -- inFAMOUS 2 (BCES01143): the culling loop of the collision-query tree walk shared by SPU job modules 213
 * (jobmod_8fd02a060da4_ef430, box queries; walk 0x103B8) and 220 (jobmod_cbb4b5c85d75_e59f8, ray queries; walk 0x6C64, entered through
 * 0x6BA0 and 0x6C44, which do its prologue). Switch build
 * only (switch/natives/); written for this port. The two modules are one library compiled twice: the loop below is the same lifted
 * text in both, register for register (switch/natives/enemy/patch_cull.py checks that, and writes both hooks).
 *
 * What the loop is. The walk pops a tree node (switch/natives/enemy/patch_cull.py documents the lifted labels) whose header quad sits
 * at sp+0x50: word 0 the entry count n, word 1 the address of the entries, word 2 a matrix index offset, word 3 the matrix table. An
 * entry is 32 bytes: two quads, the lanes 0..2 of the first the box minimum, of the second the maximum (x, y, z as SPU floats); lane 3
 * of the first carries the entry's type (byte 12), its matrix index (byte 13) and its child index (bytes 14, 15). The loop does, for
 * entry i = 0 .. n-1:
 *   matrix byte 13 < 0 (as a signed byte): the box is the two quads as they are;
 *   else the box is moved by a 3x4 matrix, rows R0 R1 R2 R3 at (idx << 6) + word 3 of the header, idx = byte 13 (0..127):
 *       c = (min + max) * 0.5   h = max - c   (lane by lane)
 *       centre' = R0 * cx + R1 * cy + R2 * cz + R3     (a multiply, two multiply-adds, an add)
 *       half'   = |R1| * hy + |R0| * hx + |R2| * hz    (a multiply, two multiply-adds, in that order)
 *       box = [centre' - half', centre' + half']
 *   and where (r87 & r88) != 0 a second matrix, idx + word 2 of the header, is applied to the same c and h the same way and the
 *   box becomes the union of the two (the larger maxima, the smaller minima);
 *   then the box is tested against the query (r86 = minimum, r84 = maximum, r83 = the word the test takes as the minimum's lane 3):
 *   it passes when every lane of (query max > box min) and of (box max > query min) holds, lane 3 of the box being its lane 2 again.
 *   A box that passes is a candidate: the walk then looks at the entry's type and acts on it (stores, calls, a game callback); a box
 *   that does not pass costs nothing but the registers: the loop goes on at i + 1, and leaves when i + 1 == n.
 * That second case is 112 lifted statements, about 70% of which are float helper calls, per entry that is skipped, and most
 * entries are. The native is a FAST-FORWARD hook in the loop head (spu_native_entry(ctx, head), the key being the head label's address): it sits
 * right after the branch that sends an entry WITHOUT a matrix straight to the box test, so it is called only for the entries with a matrix (the lifted
 * code takes about 120 aarch64 instructions for an entry it only compares, 400-600 with a matrix; a call costs about 250). It
 * evaluates the entries i, i+1, ... natively and leaves r81 (the loop index, a splat) at the first entry it cannot skip: a candidate, or an
 * entry whose floats are outside what it models. The lifted code then runs that entry from the loop head, exactly as if the loop had
 * arrived there. Two hand-overs skip even that: (a) a CANDIDATE at j: the registers an iteration writes up to its box test that are live at the hit
 * path's first label (liveness.py, 0x10718 / 0x6F00) are r81 and r80, so the native sets r81 = j and r80 = (j << 5) + the header quad rotated by a
 * word (what the iteration leaves; the callees spill r80 to the stack, so it must be exact) and returns 3, and the hook is `goto <hit path>`: the
 * lifted code does not evaluate the box again. (b) EVERY entry up to n - 1 skipped: the loop is over; r80 is the only register live at the loop's
 * exit label (0x10828 / 0x7010) that those iterations write; the native sets it as for the last iteration and returns 2, and the hook is `goto <exit>`.
 * PS3_NATIVE_COL_JUMP=0 turns both off (the lifted code then runs the candidate, or the last entry and the exit, itself).
 * The two hand-overs rest on one more reading of the lifted text than the head hook does: the game callback the walk calls (an indirect call, once
 * per hit budget) takes its four arguments r3..r6 (the call site sets exactly those), not the stale r7..r10 of an entry's box computation.
 *
 * Why that is exact. (1) The skipped iterations store nothing and write no memory (liveness.py: no store on the skipped path), so
 * the local store is untouched. (2) The registers: the skipped iterations write r2..r22, r25..r54, ... (74 registers and one
 * local), and of them only r81 is live at the loop head (switch/natives/enemy/liveness.py: the registers read before written on any
 * path from the head, calls taken as reading what their callees read, an indirect call as reading r3..r10, a return as reading r0,
 * r1, r3, r80..r127: r0 r1 r23 r81 r82..r127). So after the fast-forward every register that any later statement can read is as the
 * lifted loop would have left it: r81 is the new index, the rest were not written by the skipped iterations or are dead.
 * (3) Whether an entry is skipped is a function of the local store, r1, r23, r81..r88 and nothing else (the same liveness run lists
 * the path's inputs: r1 r23 r81 r82 r83 r84 r86 r87 r88). The decision the native makes for an entry must be the lifted one. It
 * computes the same floats in the same order with the host's float operations under FPCR round-toward-zero + flush-to-zero (what
 * the SPU's lean helpers rely on too, spu_helpers.h spu__arz_*), and only where those operations equal the SPU's: every float it
 * reads and every product, sum and difference below stays below 2^128 in magnitude (so no operation can overflow into the
 * exponent 255, which the SPU treats as a number and the host as Inf/NaN) -- guaranteed by taking an entry only when each input
 * float (the box lanes 0..2, the four matrix rows' lanes 0..2) is below 2^60 in magnitude: the largest value then is 4 * 2^60 *
 * 2^62 < 2^125. A box that is used as it is (matrix byte < 0) only needs no exponent 255. The query registers must not hold exponent
 * 255 either (declined for the whole call). A sign of a zero never reaches the decision (the comparisons read -0 as 0, as the SPU's
 * flushing compare does; a denormal is a zero on both sides: FPCR.FZ for the operations, an explicit flush where a loaded value is
 * compared as it is). The rest -- the shuffles, the selects, the byte tests -- is integer.
 * An entry that the model does not cover ends the fast-forward AT that entry: the lifted code runs it, then the next call of the hook
 * goes on after it.
 *
 * Declines (nothing written, the lifted loop runs): FPCR is not RZ + FZ (aarch64), r81 is not a splat, r82 is not the shuffle
 * pattern the loop assumes, the query registers hold exponent 255. Each is counted and printed.
 *
 * PS3_NATIVE_J213 / PS3_NATIVE_J220: 1 (default) on, 0 off (the lifted code), 2 a CHECK RUN: every call runs the model, and the
 * lifted loop itself (a twin of its statements, switch/natives/enemy/patch_cull.py puts it in the lifted module: it runs on the real
 * context, registers saved and restored, it has no stores) from the same state: the index it stops at must be the model's (equal
 * where the model stopped on a candidate or the last entry, not beyond it where the model stopped on an entry it does not model),
 * and a second run of the twin up to the model's index must leave every register that is live at the loop head as the model
 * leaves them. In a check run nothing is skipped (the lifted loop is what stays). PS3_SPU_NATIVE=0 turns every native rewrite off.
 * Log: one line on the first call of a module; every 10 s per SPU thread (read on every 1024th call): calls, fast-forwards, entries
 * skipped, why they stopped, declines, in a check run compared / differ; a difference prints (the first 12). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#ifdef COL_NEON_SHIM
#include "enemy_neon_x86.h"
#endif
#include "spu_context.h"
#include "spu_helpers.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));

/* the twins of the lifted loops (generated into the lifted modules by patch_cull.py): they run the lifted statements from the loop
 * head from the context's registers, with no stores, and return 1 at the first candidate (before its code), 2 at the loop's exit,
 * 3 when r81 reaches `limit` at the head (after at least one entry) */
extern int jobmod_8fd02a060da4_ef430_cull_twin(spu_context* ctx, uint32_t limit);
extern int jobmod_cbb4b5c85d75_e59f8_cull_twin(spu_context* ctx, uint32_t limit);

#define J213_IMAGE 213          /* jobmod_8fd02a060da4_ef430 (jobmods_register.c) */
#define J220_IMAGE 220          /* jobmod_cbb4b5c85d75_e59f8 */
enum { M213 = 0, M220, MOD_N };
static const struct { int image; uint32_t head; const char* tag; const char* env; const char* walk;
                      int (*twin)(spu_context*, uint32_t); } k_mod[MOD_N] = {
    { J213_IMAGE, 0x105B8u, "j213", "PS3_NATIVE_J213", "0x103B8", jobmod_8fd02a060da4_ef430_cull_twin },   /* jobmod_8fd02a060da4_ef430 */
    { J220_IMAGE, 0x6DA0u,  "j220", "PS3_NATIVE_J220", "0x6C64",  jobmod_cbb4b5c85d75_e59f8_cull_twin },   /* jobmod_cbb4b5c85d75_e59f8 */
};
/* the register file lanes the loop head reads (liveness.py output, the same for both): r0 r1 r23 r81 r82..r127 */
static int live_at_head(int r) { return r == 0 || r == 1 || r == 23 || r >= 81; }

/* ---------------------------------------------------------------------------------- quads */
typedef uint32x4_t V;
static inline V W_(u128 x) { return vld1q_u32(x._u32); }
static inline V LQ(const uint8_t* ls, uint32_t a) { return vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(ls + (a & (SPU_LS_MASK & ~0xFu))))); }
#define K_(x) vdupq_n_u32(x)
#define FV_(v) vreinterpretq_f32_u32(v)
#define UV_(v) vreinterpretq_u32_f32(v)
#define ALW static inline __attribute__((always_inline))
#if defined(__aarch64__)
#define OPAQUE_(v) __asm__("" : "+w"(v))
#else
#define OPAQUE_(v) __asm__("" : "+x"(v))
#endif

#define BOUND   0x5D800000u     /* 2^60: every float the transform path reads (lanes 0..2) must be below this in magnitude */
#define EXP255  0x7F800000u

static const uint32_t k_lane012[4] = { 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0u };   /* magnitude bits of lanes 0..2 */
static const uint32_t k_exp012[4]  = { EXP255, EXP255, EXP255, 0u };

/* a float as the SPU's compare and operations read it: a denormal is a zero (the lean helpers' flush) */
ALW V flush_(V x) { return vbicq_u32(x, vceqzq_u32(vandq_u32(x, K_(EXP255)))); }
/* the operations of the model: the host's, with the compiler kept from folding them at compile time (it would round to nearest) */
ALW V fadd_(V a, V b) { float32x4_t f = FV_(a); OPAQUE_(f); return UV_(vaddq_f32(f, FV_(b))); }
ALW V fsub_(V a, V b) { float32x4_t f = FV_(a); OPAQUE_(f); return UV_(vsubq_f32(f, FV_(b))); }
ALW V fmul_(V a, V b) { float32x4_t f = FV_(a); OPAQUE_(f); return UV_(vmulq_f32(f, FV_(b))); }

/* centre' = R0 * c.x + R1 * c.y + R2 * c.z + R3 ; half' = |R1| * h.y + |R0| * h.x + |R2| * h.z   (the loop's order of operations) */
ALW void apply_(V r0, V r1, V r2, V r3, V c, V h, V* mx, V* mn)
{
    const V ab = K_(0x7FFFFFFFu);
    float32x4_t f = FV_(r0); OPAQUE_(f);
    float32x4_t t = vmulq_laneq_f32(f, FV_(c), 0);                                  /* fm(R0, splat cx) */
    t = vfmaq_laneq_f32(t, FV_(r1), FV_(c), 1);                                     /* fma(R1, splat cy, t) */
    t = vfmaq_laneq_f32(t, FV_(r2), FV_(c), 2);                                     /* fma(R2, splat cz, t) */
    const V cc = fadd_(UV_(t), r3);                                                 /* fa(t, R3) */
    float32x4_t g = FV_(vandq_u32(r1, ab)); OPAQUE_(g);
    float32x4_t u = vmulq_laneq_f32(g, FV_(h), 1);                                  /* fm(splat hy, |R1|) */
    u = vfmaq_laneq_f32(u, FV_(vandq_u32(r0, ab)), FV_(h), 0);                      /* fma(splat hx, |R0|, u) */
    u = vfmaq_laneq_f32(u, FV_(vandq_u32(r2, ab)), FV_(h), 2);                      /* fma(splat hz, |R2|, u) */
    *mx = fadd_(cc, UV_(u));                                                        /* fa(cc, half) */
    *mn = fsub_(cc, UV_(u));                                                        /* fs(cc, half) */
}

/* ---------------------------------------------------------------------------------- the fast-forward */
enum { STOP_CAND = 0, STOP_EXIT, STOP_BOUND, STOP_N };      /* exit: every entry to n - 1 is skipped */
enum { DECL_FPCR = 0, DECL_REGS, DECL_QUERY, DECL_N };
#define SCAN_CAP 65536u         /* entries one call looks at at most (a garbage count must not hold a thread: the lifted loop would take as long) */

/* What the entries of one node share: the header quad's words, whether the second matrix applies, the query as the test reads it. */
typedef struct { uint32_t base, idx2, mbase; int two; V qmin, qmax; } NodeCtx;

/* The node at sp+0x50 and the registers the loop reads. 1, or 0 with *why (nothing computed that matters). */
static int node_setup(const spu_context* ctx, NodeCtx* nc, int* why)
{
    const u128* g = ctx->gpr;
    const uint32_t i0 = g[81]._u32[0];
    if (!vminvq_u32(vceqq_u32(W_(g[81]), K_(i0))) || !vminvq_u32(vceqq_u32(W_(g[82]), K_(0x00010203u)))) { *why = DECL_REGS; return 0; }   /* r81 a splat; r82 the shufb splat pattern */
    /* the query as the test reads it: r86 lanes 0..2 and r83 word 0 as the minimum, r84 lanes 0..2 and r84 lane 2 again as the maximum */
    V qmin = W_(g[86]); qmin = vsetq_lane_u32(g[83]._u32[0], qmin, 3);
    V qmax = W_(g[84]); qmax = vcopyq_laneq_u32(qmax, 3, qmax, 2);
    if (vmaxvq_u32(vandq_u32(qmin, K_(EXP255))) == EXP255 || vmaxvq_u32(vandq_u32(qmax, K_(EXP255))) == EXP255) { *why = DECL_QUERY; return 0; }
    nc->qmin = flush_(qmin); nc->qmax = flush_(qmax);
    const V hdr = LQ(ctx->ls, g[1]._u32[0] + 0x50u);
    nc->base = vgetq_lane_u32(hdr, 1); nc->idx2 = vgetq_lane_u32(hdr, 2); nc->mbase = vgetq_lane_u32(hdr, 3);
    nc->two = (g[87]._u32[0] & g[88]._u32[0]) != 0;                                          /* the second matrix applies */
    return 1;
}

/* Entry i against the query: 1 = a candidate (the lifted code takes it), 0 = skipped, -1 = outside the model (the lifted code takes it). The box
 * (lanes as the test reads them) is given back when the result is 0 or 1. */
static inline int entry_test(const uint8_t* ls, const NodeCtx* nc, uint32_t i, V* obmin, V* obmax, unsigned* npath)
{
    const V m012 = vld1q_u32(k_lane012), e012 = vld1q_u32(k_exp012);
    const uint32_t e = (i << 5) + nc->base;
    const V qa = LQ(ls, e), qb = LQ(ls, e + 16u);
    V bmin, bmax;
    if (vgetq_lane_u32(qa, 3) & 0x00800000u) {                                                /* byte 13 < 0 as a signed byte: the box as it is */
        if (vmaxvq_u32(vandq_u32(qa, e012)) == EXP255 || vmaxvq_u32(vandq_u32(qb, e012)) == EXP255) return -1;
        bmin = flush_(qa); bmax = flush_(qb);
        if (npath) npath[0]++;
    } else {
        const uint32_t idx = (vgetq_lane_u32(qa, 3) >> 16) & 0x7Fu;                    /* byte 13 (0..127 here) */
        const uint32_t m1 = (idx << 6) + nc->mbase;
        const V r0 = LQ(ls, m1), r1 = LQ(ls, m1 + 16u), r2 = LQ(ls, m1 + 32u), r3 = LQ(ls, m1 + 48u);
        V mx = vmaxq_u32(vandq_u32(qa, m012), vandq_u32(qb, m012));
        mx = vmaxq_u32(mx, vmaxq_u32(vmaxq_u32(vandq_u32(r0, m012), vandq_u32(r1, m012)), vmaxq_u32(vandq_u32(r2, m012), vandq_u32(r3, m012))));
        V s0 = mx, s1 = mx, s2 = mx, s3 = mx;
        if (nc->two) {
            const uint32_t m2 = ((idx + nc->idx2) << 6) + nc->mbase;
            s0 = LQ(ls, m2); s1 = LQ(ls, m2 + 16u); s2 = LQ(ls, m2 + 32u); s3 = LQ(ls, m2 + 48u);
            mx = vmaxq_u32(mx, vmaxq_u32(vmaxq_u32(vandq_u32(s0, m012), vandq_u32(s1, m012)), vmaxq_u32(vandq_u32(s2, m012), vandq_u32(s3, m012))));
        }
        if (vmaxvq_u32(mx) >= BOUND) return -1;
        if (npath) npath[nc->two ? 2 : 1]++;
        const V cen = fmul_(fadd_(qa, qb), K_(0x3F000000u));                                  /* fm(fa(min, max), 0.5) */
        const V hal = fsub_(qb, cen);                                                         /* fs(max, c) */
        V mx1, mn1;
        apply_(r0, r1, r2, r3, cen, hal, &mx1, &mn1);
        if (nc->two) {
            V mx2, mn2;
            apply_(s0, s1, s2, s3, cen, hal, &mx2, &mn2);
            const V gmx = vcgtq_f32(FV_(mx1), FV_(mx2)), gmn = vcgtq_f32(FV_(mn1), FV_(mn2));
            bmax = vbslq_u32(gmx, mx1, mx2);                                                  /* the larger maxima */
            bmin = vbslq_u32(gmn, mn2, mn1);                                                  /* the smaller minima */
        } else { bmax = mx1; bmin = mn1; }
    }
    bmin = vcopyq_laneq_u32(bmin, 3, bmin, 2); bmax = vcopyq_laneq_u32(bmax, 3, bmax, 2);
    if (obmin) { *obmin = bmin; *obmax = bmax; }
    const V pass = vandq_u32(vcgtq_f32(FV_(nc->qmax), FV_(bmin)), vcgtq_f32(FV_(bmax), FV_(nc->qmin)));
    return vminvq_u32(pass) != 0;
}

/* The entries i0, i0+1, ... of the node: *out = the first index the lifted loop must run itself (STOP_CAND, STOP_BOUND), or n with STOP_EXIT when every
 * entry up to n - 1 is skipped (the loop's own exit follows: the caller hands over to the exit label). Returns 1 with *out and *stop set, or 0 with *why. */
static int ff_scan(const spu_context* ctx, uint32_t* out, int* stop, int* why, unsigned* npath)
{
    const u128* g = ctx->gpr;
    const uint32_t i0 = g[81]._u32[0], n = g[23]._u32[0];
    NodeCtx nc;
    if (!node_setup(ctx, &nc, why)) return 0;
    if (i0 >= n) { *out = i0; *stop = STOP_BOUND; return 1; }                                 /* not a state the loop is in: the lifted code decides */
    uint32_t i = i0, lim = i0 + SCAN_CAP;
    if (lim < i0 || lim > n) lim = n;
    int st = STOP_EXIT;
    for (; i < lim; i++) {
        const int r = entry_test(ctx->ls, &nc, i, 0, 0, npath);
        if (r) { st = r > 0 ? STOP_CAND : STOP_BOUND; break; }
    }
    if (st == STOP_EXIT && i != n) st = STOP_BOUND;                                           /* the per-call cap: stopped early, the lifted code goes on */
    *out = i; *stop = st;
    return 1;
}

/* r80 as the loop's iteration i leaves it: r36 + r35, r36 = r81 << 5 (r81 = i in every lane), r35 = the header quad rotated left one word */
static u128 entry_r80(const spu_context* ctx, uint32_t i)
{
    const V hdr = LQ(ctx->ls, ctx->gpr[1]._u32[0] + 0x50u);
    const uint32_t w[4] = { vgetq_lane_u32(hdr, 1), vgetq_lane_u32(hdr, 2), vgetq_lane_u32(hdr, 3), vgetq_lane_u32(hdr, 0) };
    u128 r;
    for (int k = 0; k < 4; k++) r._u32[k] = (i << 5) + w[k];
    return r;
}
/* the registers live at the exit label (liveness.py on the label, the same text in both modules): r0 r1 r80 r82..r127 */
static int live_at_exit(int r) { return r == 0 || r == 1 || r == 80 || r >= 82; }
/* the registers live at the hit path's first label (liveness.py, 0x10718 / 0x6F00): r0 r1 r23 r80 r81 r82..r127 */
static int live_at_cand(int r) { return r == 0 || r == 1 || r == 23 || r >= 80; }
static int s_jump_on = -1;                                 /* PS3_NATIVE_COL_JUMP: 0 = no hand-over to the exit / hit-path labels (the lifted code runs the entry itself) */

/* ---------------------------------------------------------------------------------- entry, check run, stats */
typedef struct {
    unsigned long long calls, adv, skipped, stop[STOP_N], decl[DECL_N], cmp, bad, path[3];
} Stat;
static _Thread_local Stat t_st[MOD_N];
static _Thread_local unsigned long long t_next_ns[MOD_N];
static int s_mode[MOD_N] = { -1, -1 };

/* Per-thread counters are added to these when a thread ends (and the process prints them at exit), so a short run (a host replay, a test) says
 * what the native did without a 10 s tick. Nothing shared is written on a call. */
static Stat g_tot[MOD_N];
static pthread_key_t s_key;
static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static int s_key_ok;
static _Thread_local int t_reg;
static void thread_done(void* unused)
{
    (void)unused;
    for (int m = 0; m < MOD_N; m++) {
        const Stat* t = &t_st[m];
        __atomic_fetch_add(&g_tot[m].calls, t->calls, __ATOMIC_RELAXED); __atomic_fetch_add(&g_tot[m].adv, t->adv, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_tot[m].skipped, t->skipped, __ATOMIC_RELAXED); __atomic_fetch_add(&g_tot[m].cmp, t->cmp, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_tot[m].bad, t->bad, __ATOMIC_RELAXED);
        for (int k = 0; k < STOP_N; k++) __atomic_fetch_add(&g_tot[m].stop[k], t->stop[k], __ATOMIC_RELAXED);
        for (int k = 0; k < DECL_N; k++) __atomic_fetch_add(&g_tot[m].decl[k], t->decl[k], __ATOMIC_RELAXED);
        for (int k = 0; k < 3; k++) __atomic_fetch_add(&g_tot[m].path[k], t->path[k], __ATOMIC_RELAXED);
        memset((void*)t, 0, sizeof *t);
    }
}
static void key_make(void) { s_key_ok = pthread_key_create(&s_key, thread_done) == 0; }
static void thread_register(void)
{
    t_reg = 1;
    pthread_once(&s_once, key_make);
    if (s_key_ok) pthread_setspecific(s_key, &t_reg);
}
__attribute__((destructor)) static void cull_totals(void)
{
    thread_done(0);
    for (int m = 0; m < MOD_N; m++) {
        const Stat* s = &g_tot[m];
        if (!s->calls) continue;
        fprintf(stderr, "[%s] totals (threads that ended): calls %llu, advanced %llu, entries skipped %llu; stopped at: candidate %llu, loop exit %llu, outside the model %llu; "
                "declined: fpcr %llu, registers %llu, query %llu", k_mod[m].tag, s->calls, s->adv, s->skipped, s->stop[STOP_CAND], s->stop[STOP_EXIT], s->stop[STOP_BOUND],
                s->decl[DECL_FPCR], s->decl[DECL_REGS], s->decl[DECL_QUERY]);
        fprintf(stderr, "; entries decided: box as it is %llu, one matrix %llu, two matrices %llu", s->path[0], s->path[1], s->path[2]);
        if (s_mode[m] == 2) fprintf(stderr, ", compared %llu, differ %llu", s->cmp, s->bad);
        fputc('\n', stderr);
    }
}

static unsigned long long now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static __attribute__((noinline, cold)) void stats(int m)
{
    const Stat* s = &t_st[m];
    fprintf(stderr, "[%s] (this SPU thread) cull ff %s@0x%X: calls %llu, advanced %llu, entries skipped %llu (%.1f per advance); stopped at: candidate %llu, "
            "loop exit %llu, outside the model %llu; declined: fpcr %llu, registers %llu, query %llu", k_mod[m].tag, k_mod[m].walk, k_mod[m].head,
            s->calls, s->adv, s->skipped, s->adv ? (double)s->skipped / (double)s->adv : 0.0, s->stop[STOP_CAND], s->stop[STOP_EXIT], s->stop[STOP_BOUND],
            s->decl[DECL_FPCR], s->decl[DECL_REGS], s->decl[DECL_QUERY]);
    fprintf(stderr, "; entries decided: box as it is %llu, one matrix %llu, two matrices %llu", s->path[0], s->path[1], s->path[2]);
    if (s_mode[m] == 2) fprintf(stderr, ", compared %llu, differ %llu", s->cmp, s->bad);
    fputc('\n', stderr);
}

/* mode 2: the model's verdict against the lifted loop's. The twin runs from the same registers to its first candidate (code 1, r81 = its index; the registers are
 * those of the hit path's first label) or to the loop's exit (code 2). A candidate at j: it must be the twin's first, and every register live at the hit path's
 * first label (liveness.py: r0 r1 r23 r80..) must be as the model leaves them (r81 = j, r80 = r80x). An exit: the twin must reach its exit and every register
 * live at the exit label (r0 r1 r80 r82..) must be as the model leaves them (r80 = r80x). A skip to an entry the model does not take: not beyond the first
 * candidate, and a second twin run up to j must leave every register live at the loop head as the model leaves them. Registers are saved and restored around
 * the twin runs (it has no stores). */
static __attribute__((noinline, cold)) void ff_check(spu_context* ctx, int m, uint32_t j, int stop, u128 r80x)
{
    Stat* s = &t_st[m];
    u128 saved[128];
    memcpy(saved, ctx->gpr, sizeof saved);
    const uint32_t i0 = saved[81]._u32[0], n = saved[23]._u32[0];
    if (i0 >= n) return;
    char msg[200]; msg[0] = 0;
    const int code = k_mod[m].twin(ctx, 0xFFFFFFFFu);                    /* the lifted loop to its first candidate or its exit */
    const uint32_t at = ctx->gpr[81]._u32[0];
    u128 after[128];
    memcpy(after, ctx->gpr, sizeof after);
    memcpy(ctx->gpr, saved, sizeof saved);
    if (stop == STOP_EXIT) {
        int reg = -1;
        if (code != 2) snprintf(msg, sizeof msg, "model hands over to the loop exit, the lifted loop stops at candidate %u (code %d, n %u)", at, code, n);
        else {
            for (int r = 0; r < 128 && reg < 0; r++) {
                if (!live_at_exit(r)) continue;
                const u128 w = r == 80 ? r80x : saved[r];
                if (memcmp(&after[r], &w, 16)) reg = r;
            }
            if (reg >= 0) snprintf(msg, sizeof msg, "at the loop exit the live register r%d differs", reg);
        }
    } else if (stop == STOP_CAND && code == 1 && j == at) {      /* hand-over to the hit path: every register live there is the twin's */
        int reg = -1;
        for (int r = 0; r < 128 && reg < 0; r++) {
            if (!live_at_cand(r)) continue;
            u128 w = saved[r];
            if (r == 80) w = r80x;
            if (r == 81) for (int k = 0; k < 4; k++) w._u32[k] = j;
            if (memcmp(&after[r], &w, 16)) reg = r;
        }
        if (reg >= 0) snprintf(msg, sizeof msg, "at the candidate %u the live register r%d differs", j, reg);
    } else if (stop == STOP_BOUND ? !(code == 1 ? j <= at : j < n) : (code != 1 || j != at)) {
        snprintf(msg, sizeof msg, "model stopped at %u (%s), the lifted loop at %u (code %d, n %u)", j, stop == STOP_BOUND ? "outside the model" : "candidate", at, code, n);
    } else if (j > i0) {
        const int c2 = k_mod[m].twin(ctx, j);
        int reg = -1;
        if (c2 != 3 || ctx->gpr[81]._u32[0] != j) reg = 81;
        for (int r = 0; r < 128 && reg < 0; r++) {
            if (!live_at_head(r)) continue;
            u128 w = saved[r];
            if (r == 81) for (int k = 0; k < 4; k++) w._u32[k] = j;
            if (memcmp(&ctx->gpr[r], &w, 16)) reg = r;
        }
        memcpy(ctx->gpr, saved, sizeof saved);
        if (reg >= 0) snprintf(msg, sizeof msg, "after skipping %u..%u: twin code %d, live register r%d differs", i0, j - 1, c2, reg);
    }
    s->cmp++;
    if (msg[0]) {
        const unsigned long long nb = ++s->bad;
        if (nb <= 12) fprintf(stderr, "[%s] check DIFFER #%llu: %s\n", k_mod[m].tag, nb, msg);
    }
}

static int cull_entry(spu_context* ctx, int m)
{
    if (__builtin_expect(__atomic_load_n(&s_mode[m], __ATOMIC_RELAXED) < 0, 0)) {
        const char* e = getenv(k_mod[m].env);
        const int v = e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : 1;
        fprintf(stderr, "[%s] native collision-query cull fast-forward (image %d, loop head 0x%X of %s): %s\n", k_mod[m].tag, k_mod[m].image,
                k_mod[m].head, k_mod[m].walk, v == 2 ? "check run against the lifted loop" : v ? "on" : "off");
        __atomic_store_n(&s_mode[m], v, __ATOMIC_RELEASE);
    }
    if (!s_mode[m]) return 0;
    if (__builtin_expect(!t_reg, 0)) thread_register();
    Stat* s = &t_st[m];
    const unsigned long long nc = ++s->calls;
    if (!(nc & 0x3FF)) {
        const unsigned long long now = now_ns();
        if (!t_next_ns[m]) t_next_ns[m] = now + 10000000000ull;
        else if (now >= t_next_ns[m]) { t_next_ns[m] = now + 10000000000ull; stats(m); }
    }
#ifdef COL_NEON_SHIM       /* the host test: MXCSR round toward zero + flush to zero + denormals are zero, as the Switch's FPCR */
    if ((_mm_getcsr() & 0xE040u) != 0xE040u) { s->decl[DECL_FPCR]++; return 0; }
#endif
#if SPU_A64_FPCR
    /* the operations above assume the SPU run's FPCR (RZ + FZ): under any other the lifted code decides */
    if ((spu__fpcr_get() & SPU_FPCR_RZFZ) != SPU_FPCR_RZFZ) { s->decl[DECL_FPCR]++; return 0; }
#endif
    if (__builtin_expect(__atomic_load_n(&s_jump_on, __ATOMIC_RELAXED) < 0, 0)) {
        const char* e = getenv("PS3_NATIVE_COL_JUMP");
        __atomic_store_n(&s_jump_on, e && e[0] == '0' ? 0 : 1, __ATOMIC_RELEASE);
    }
    uint32_t j = 0; int stop = STOP_BOUND, why = 0;
    unsigned np[3] = { 0, 0, 0 };
    if (!ff_scan(ctx, &j, &stop, &why, np)) { s->decl[why]++; return 0; }
    s->path[0] += np[0]; s->path[1] += np[1]; s->path[2] += np[2];
    s->stop[stop]++;
    const uint32_t i0 = ctx->gpr[81]._u32[0], n = ctx->gpr[23]._u32[0];
    if (s_mode[m] == 2) {                                      /* the lifted loop is what stays */
        ff_check(ctx, m, j, stop, stop == STOP_EXIT ? entry_r80(ctx, n - 1u) : stop == STOP_CAND ? entry_r80(ctx, j) : ctx->gpr[80]);
        return 0;
    }
    if (s_jump_on && (stop == STOP_EXIT || stop == STOP_CAND)) {
        if (stop == STOP_EXIT) {                               /* the loop is done: r80 as its last iteration leaves it, and on to the exit label */
            ctx->gpr[80] = entry_r80(ctx, n - 1u);
            s->adv++; s->skipped += n - i0;
            return 2;
        }
        for (int k = 0; k < 4; k++) ctx->gpr[81]._u32[k] = j;  /* a candidate: r81 and r80 as the iteration leaves them, and on to the hit path */
        ctx->gpr[80] = entry_r80(ctx, j);
        if (j > i0) { s->adv++; s->skipped += j - i0; }
        return 3;
    }
    if (stop == STOP_EXIT) j = n - 1u;                         /* PS3_NATIVE_COL_JUMP=0: the last entry and the exit stay the lifted code's */
    if (j == i0) return 0;
    for (int k = 0; k < 4; k++) ctx->gpr[81]._u32[k] = j;
    s->adv++; s->skipped += j - i0;
    return 1;
}
static int cull_entry_213(spu_context* ctx) { return cull_entry(ctx, M213); }
static int cull_entry_220(spu_context* ctx) { return cull_entry(ctx, M220); }

/* ---------------------------------------------------------------------------------- the ray-query function (PS3_NATIVE_J220_K) */
/* The tree walk's per-shape query: 220's 0x7470 / 213's 0x10C88 (the same 1,787 lifted lines in both modules, they differ only in local-store
 * addresses and in the numbering of the lifted code's speculative float runs). It is called by 0x8B48 / its twin, once per walk, with r3 = the query's
 * working area in the local store, r4 = flags, r6 = a count, r7 = an array of pointers, r8 = a count; it fetches shape data by DMA (the wrapper 0x91B8:
 * a tag-waiting GET), runs float code over the shape's 32-byte entries, keeps a work stack of 16-byte records in the working area, calls lifted helpers
 * for the leaf tests and sorts its hit list with a recursive quicksort whose comparison is a game callback (0x55C0 / 0x5350), and returns a count in r3.
 * It is 1.16% of the busy worker samples in the city and the fight (console run 105, profiles 1 + 2), the leaf 0x6140 another 0.35%.
 * How it is made, what stays lifted, what is declined and why it is exact: the comment block of switch/natives/job220_k_7470.inc / job213_k_10C88.inc
 * (generated by switch/natives/enemy/gen220k.py from the lifted functions). In short: the same statements in the same order on ctx->gpr[n], as the lifted
 * code has them (all 128 registers are left exactly as the lifted function leaves them); the small leaf functions (0x6140 0x9238 0x6A98 0x95B0 0x6088 0x5210
 * 0x93D8 0x9488) inlined, which drops their call brackets (link, depth count, drain, image restore); the DMA wrapper, the leaf test 0x5EE0 and the sort stay
 * lifted functions the native calls exactly as the lifted code does; constant shuffle controls (immediates, insert masks of the aligned r1 / r3) become
 * lane shuffles. After a call-out the registers its callee may rewrite and that hold a fact of the folds (the callee-saved ones) are compared with the fact; on a
 * difference the run goes on in an exact copy of the function (no folds) from the next statement. A call that does not meet an entry assumption (r1 or r3
 * not quadword aligned, FPCR not round-toward-zero + flush-to-zero) is declined before anything is written and the lifted function runs. Measured: about 15%
 * fewer aarch64 instructions per call than the lifted closure (RESULT.md of codex-work/2026-11-27/job220).
 *
 * PS3_NATIVE_J220_K: 1 on, 0 off (the lifted function runs), 2 a check run (the native runs on the real context, the whole context and the local store are put
 * back, the lifted function runs for real and its result stays; all 128 registers, the local store, pc and the call-bracket state are compared; the DMA reads
 * and the sort's comparison callback are executed twice: not for use inside a job replay, which serves each recorded operation once). PS3_NATIVE_J220_K_FN:
 * hex mask (bit 0 image 220, bit 1 image 213). PS3_NATIVE_J220_K_STATS enables counters in performance mode.
 * The native is off by default. PS3_SPU_NATIVE=0 turns every native off. */
#ifndef J220_K_DEFAULT
#define J220_K_DEFAULT 0
#endif
enum { K_ID_220_7470 = 0, K_ID_213_10C88, K_N };
static const struct { int image; uint32_t addr; const char* name; const char* tag; } k_info[K_N] = {
    { J220_IMAGE, 0x7470u, "0x7470", "j220k" }, { J213_IMAGE, 0x10C88u, "0x10C88", "j213k" } };
static _Thread_local unsigned char k_spec_fail[256];       /* Per-thread history only selects the exact float fallback. */
enum { KD_BYPASS = 0, KD_FPCR, KD_PRE, KD_N };             /* declines: re-entered by a check run; FPCR not round-toward-zero + flush-to-zero; an entry assumption */
typedef struct { unsigned long long calls, native, declined[KD_N], cmp, bad_reg, bad_ls, bad_ctx, bad_all; } KStat;
static _Thread_local KStat s_kst[K_N];
#ifdef K_PRE_NOTE_HOOK                                     /* (the host test names the entry check that failed: its line in the .inc) */
void k_pre_note(int line);
#define K_PRE_FAIL(id) (s_kst[(id)].declined[KD_PRE]++, k_pre_note(__LINE__))
#else
#define K_PRE_FAIL(id) (s_kst[(id)].declined[KD_PRE]++)
#endif
#define K_PRECONDITIONS(R) do { } while (0)
#ifndef K_BAIL
#define K_BAIL(node) ((void)0)                             /* (the host test counts the runs that leave the fast copy for the exact one) */
#endif
static int s_kmode = -1;                                   /* PS3_NATIVE_J220_K */
static unsigned s_kfn = 1u << K_ID_220_7470;               /* PS3_NATIVE_J220_K_FN */
static int s_kcollect;
static pthread_once_t s_kconfig_once = PTHREAD_ONCE_INIT;
static _Thread_local unsigned long long s_knext_ns;
static _Thread_local int t_kbypass;                        /* the lifted function re-entered by a check run */
static _Thread_local spu_context* t_ksnap;                /* the check run's copies of the whole context (entry state; native's end state) and of the store (both) */
static _Thread_local spu_context* t_knat;
static _Thread_local uint8_t* t_kls;
static _Thread_local uint8_t* t_klsn;
static inline int k_fpcr_ok(void)
{
#if SPU_A64_FPCR
    return (spu__fpcr_get() & SPU_FPCR_RZFZ) == SPU_FPCR_RZFZ;     /* what the lifted float code and the generated natives both assume */
#else
#  ifdef COL_NEON_SHIM
    return (_mm_getcsr() & 0xE040u) == 0xE040u;
#  else
    return 1;
#  endif
#endif
}
/* Plane transform reuse for the c10 copy of 0x6140. Its arithmetic reads
 * the plane, four basis rows and two shuffle controls. It overwrites every
 * register r2..r50 on both float paths. r1 is restored and its stack
 * write is still required, even if it aliases one of the inputs. */
enum { PLANE_SET_BITS=6, PLANE_SETS=1u<<PLANE_SET_BITS, PLANE_WAYS=4,
       PLANE_FAST_SET_BITS=7, PLANE_FAST_SETS=1u<<PLANE_FAST_SET_BITS,
       PLANE_OUTPUT_FIRST=2, PLANE_OUTPUT_COUNT=50-PLANE_OUTPUT_FIRST+1,
       PLANE_COMPACT_WORDS=28 };
typedef struct {
    u128 input[7];
    unsigned valid, fold;
    u128 *output;
} J220PlaneEntry;
typedef struct {
    _Alignas(J220PlaneEntry) J220PlaneEntry (*slot)[PLANE_WAYS];
    unsigned char *count, *next;
    unsigned id, hits, misses;
    unsigned compact, fast;
    uint16_t live_only, direct;  /* Preserve the aligned start of slots after this header. */
} J220Planes;
static pthread_key_t s_plane_key;
static int s_planes_enabled;
static int s_plane_compact;
static int s_plane_fast;
static int s_plane_live_only;
static int s_plane_direct;
static unsigned s_plane_threads;
static _Thread_local J220Planes *t_planes;
static _Thread_local int t_plane_attempted;

/* One allocation and the same pthread-key destructor for both sizes. Place
 * the two byte arrays last so the slot and output arrays stay aligned. */
static size_t j220_plane_bytes(unsigned sets,unsigned words)
{
    return sizeof(J220Planes)+sets*PLANE_WAYS*(sizeof(J220PlaneEntry)+words*sizeof(u128))+2*sets;
}

static void j220_plane_configure(void)
{
    const char *flag=getenv("PS3_NATIVE_J220_PLANES");
    if (!flag || strcmp(flag,"1") || pthread_key_create(&s_plane_key,free)!=0) return;
    s_planes_enabled=1;
    const char *compact=getenv("PS3_J220_COMPACT");
    s_plane_compact=compact && !strcmp(compact,"1");
    const char *fast=getenv("PS3_J220_FASTKEY");
    s_plane_fast=s_plane_compact && fast && !strcmp(fast,"1");
    const char *live=getenv("PS3_J220_238");
    s_plane_live_only=s_plane_fast && live && !strcmp(live,"1");
    if (s_plane_live_only)
        fprintf(stderr,"[j220-238] enabled live registers=37\n");
    const char *direct=getenv("PS3_J220_240");
    s_plane_direct=s_plane_live_only && direct && !strcmp(direct,"1");
    if (s_plane_direct)
        fprintf(stderr,"[j220-240] enabled direct key probe\n");
    const unsigned sets=s_plane_fast ? PLANE_FAST_SETS : PLANE_SETS;
    if (s_plane_fast)
        fprintf(stderr,"[j220-fastkey] enabled sets=%u ways=%u\n",sets,(unsigned)PLANE_WAYS);
    if (s_plane_compact)
        fprintf(stderr,"[j220-compact] enabled bytes/transform=%zu\n",PLANE_COMPACT_WORDS*sizeof(u128));
    fprintf(stderr,"[j220-plane] enabled sets=%u ways=%u bytes/thread=%zu\n",
            sets,(unsigned)PLANE_WAYS,
            j220_plane_bytes(sets,s_plane_compact?PLANE_COMPACT_WORDS:PLANE_OUTPUT_COUNT));
}

static void j220_plane_start(void)
{
    if (!s_planes_enabled || t_plane_attempted) return;
    t_plane_attempted=1;
    const unsigned words=s_plane_compact?PLANE_COMPACT_WORDS:PLANE_OUTPUT_COUNT;
    const unsigned sets=s_plane_fast ? PLANE_FAST_SETS : PLANE_SETS;
    J220Planes *p=calloc(1,j220_plane_bytes(sets,words));
    if (!p || pthread_setspecific(s_plane_key,p)!=0) {
        free(p);
        fprintf(stderr,"[j220-plane] thread cache unavailable, using original transform\n");
        return;
    }
    p->id=__atomic_add_fetch(&s_plane_threads,1,__ATOMIC_RELAXED);
    p->compact=s_plane_compact;
    p->fast=s_plane_fast;
    p->live_only=s_plane_live_only;
    p->direct=s_plane_direct;
    p->slot=(void *)(p+1);
    u128 *storage=(void *)(p->slot+sets);
    p->count=(void *)(storage+sets*PLANE_WAYS*words);
    p->next=p->count+sets;
    for (unsigned i=0;i<sets;++i)
        for (unsigned j=0;j<PLANE_WAYS;++j)
            p->slot[i][j].output=storage+(i*PLANE_WAYS+j)*words;
    t_planes=p;
}

static inline void j220_plane_report(const J220Planes *p,int first_hit)
{
    if (first_hit || !((p->hits+p->misses)%8192u)) {
        fprintf(stderr,"[j220-plane] thread hits=%u misses=%u id=%u\n",p->hits,p->misses,p->id);
        if (p->live_only && (first_hit || !((p->hits+p->misses)%131072u)))
            fprintf(stderr,"[j220-238] id=%u skipped_regs=%llu\n",p->id,12ULL*p->hits);
    }
}

/* Both arms between c10_ret and spu_spec_done_17 replace r4..6, r9..10,
 * r43 and r45..50 without reading them. Reuse the freed cache slots for
 * r13, r26, r28, r29 and r37 to eliminate shuffles on every hit. No
 * observable exit or branch around the replacements is permitted here. */
static inline void j220_store_live(u128 *restrict dst,const u128 *restrict g)
{
    dst[0]=g[2]; dst[1]=g[3]; dst[2]=g[7]; dst[3]=g[8];
    memcpy(dst+4,g+11,5*sizeof(u128));
    memcpy(dst+9,g+19,4*sizeof(u128));
    memcpy(dst+13,g+25,13*sizeof(u128));
    dst[26]=g[39]; dst[27]=g[42];
}

static inline void j220_restore_live(u128 *restrict g,const J220PlaneEntry *restrict entry)
{
    const u128 *src=entry->output, *in=entry->input;
    g[2]=src[0]; g[3]=src[1]; g[7]=src[2]; g[8]=src[3];
    memcpy(g+11,src+4,5*sizeof(u128));
    g[16]=spu_ilhu(0x3F80);
    g[17]=spu_iohl(spu_ilhu(0xDA2),0x425F);
    g[18]=spu_ila(0x10203);
    memcpy(g+19,src+9,4*sizeof(u128));
    g[23]=in[6]; g[24]=in[5];
    memcpy(g+25,src+13,13*sizeof(u128));
    g[38]=in[3]; g[39]=src[26];
    g[40]=spu_splat_u32(in[0]._u32[2]);
    g[41]=in[2]; g[42]=src[27]; g[44]=in[1];
}

/* c10 has the same output layout on the speculative and exact paths.
 * The other 21 registers are constants, original input quads or integer
 * permutations. Never recompute floating point or reread aliased LS here. */
static inline void j220_plane_store(J220PlaneEntry *entry,const u128 *g)
{
    u128 *dst=entry->output;
    if (t_planes->live_only) {
        j220_store_live(dst,g);
    } else if (!t_planes->compact) {
        memcpy(dst,g+PLANE_OUTPUT_FIRST,PLANE_OUTPUT_COUNT*sizeof(u128));
    } else {
        memcpy(dst,g+2,6*sizeof(u128));
        memcpy(dst+6,g+8,5*sizeof(u128));
        dst[11]=g[14]; dst[12]=g[15];
        memcpy(dst+13,g+19,4*sizeof(u128));
        dst[17]=g[25]; dst[18]=g[27];
        memcpy(dst+19,g+30,7*sizeof(u128));
        dst[26]=g[39]; dst[27]=g[42];
    }
    entry->valid=1;
}

/* The live SPU registers and the thread's separately allocated cache cannot overlap. */
static inline void j220_plane_restore(u128 *restrict g,const J220PlaneEntry *restrict entry)
{
    const u128 *src=entry->output, *in=entry->input;
    memcpy(g+2,src,6*sizeof(u128));
    memcpy(g+8,src+6,5*sizeof(u128));
    g[13]=spu_ilhu(0x3F00);
    g[14]=src[11]; g[15]=src[12];
    g[16]=spu_ilhu(0x3F80);
    g[17]=spu_iohl(spu_ilhu(0xDA2),0x425F);
    g[18]=spu_ila(0x10203);
    memcpy(g+19,src+13,4*sizeof(u128));
    g[23]=in[6]; g[24]=in[5]; g[25]=src[17];
    g[26]=spu_fsmbi(0xF);
    g[27]=src[18];
    memcpy(g+30,src+19,7*sizeof(u128));
    g[37]=spu_fsmbi(0xFFF0);
    g[38]=in[3]; g[39]=src[26]; g[41]=in[2]; g[42]=src[27];
    g[44]=in[1]; g[49]=in[4];
    g[48]=spu_and(in[0],g[37]);
    g[47]=spu_rotqbyi(g[48],4);
    g[46]=spu_rotqbyi(g[48],8);
    g[50]=spu_rotqbyi(in[0],12);
    g[28]=spu_splat_u32(g[50]._u32[0]);
    g[29]=spu_splat_u32(g[30]._u32[0]);
    g[40]=spu_splat_u32(g[46]._u32[0]);
    g[43]=spu_splat_u32(g[47]._u32[0]);
    g[45]=spu_splat_u32(g[48]._u32[0]);
}

/* The selector is only a filter. OR together differences across all seven
 * quads, including the two arbitrary shuffle controls, before accepting. */
static inline int j220_key_equal(const u128 *a,const u128 *b)
{
    typedef uint32_t Quad __attribute__((vector_size(16)));
    Quad diff={0};
    for (unsigned i=0;i<7;++i) {
        Quad x,y;
        memcpy(&x,a+i,sizeof(x));
        memcpy(&y,b+i,sizeof(y));
        diff |= x^y;
    }
#if defined(__aarch64__) && defined(__ARM_NEON)
    return vmaxvq_u32(diff)==0;
#else
    return !(diff[0]|diff[1]|diff[2]|diff[3]);
#endif
}

/* The selector covers all four words of every basis row. Keep the
 * reduction vectorized and leave correctness to the full 112-byte key. */
static inline uint32_t j220_plane_selector(const u128 *key)
{
    typedef uint32_t Quad __attribute__((vector_size(16)));
    Quad fold={0};
    for (unsigned i=0;i<5;++i) {
        Quad row;
        memcpy(&row,key+i,sizeof(row));
        fold ^= row;
    }
    return fold[0]+fold[1]+fold[2]+fold[3];
}

/* Specialize the live path so the seven key quads can stay in SIMD
 * registers. The older layout needs an addressable key for memcmp. */
static inline __attribute__((always_inline)) int j220_probe_impl(spu_context *ctx,J220PlaneEntry **miss,
        J220Planes *p,const int direct)
{
    const int fast=direct || p->fast;
    const u128 plane=ctx->gpr[3];
    const uint32_t base=ctx->gpr[4]._u32[0];
    uint32_t fold=plane._u32[0]^plane._u32[1]^plane._u32[2]^plane._u32[3];
    const u128 key[]={plane,spu_ls_read128(ctx,base),spu_ls_read128(ctx,base+16),
        spu_ls_read128(ctx,base+32),spu_ls_read128(ctx,base+48),
        spu_ls_read128(ctx,0x9E70),spu_ls_read128(ctx,0x9E80)};
    /* A plane is shared by distinct transforms. Mix in the three diagonal
     * elements and the translation so those entries do not all evict each other. */
    if (direct) fold=j220_plane_selector(key);
    else if (fast) fold ^= key[1]._u32[0]^key[2]._u32[1]^key[3]._u32[2]^key[4]._u32[0];
    const unsigned bits=fast ? PLANE_FAST_SET_BITS : PLANE_SET_BITS;
    const unsigned set=(fold*UINT32_C(2654435761))>>(32-bits);
    const unsigned count=p->count[set];
    for (unsigned i=0;i<count;++i) {
        const J220PlaneEntry *entry=&p->slot[set][i];
        if (!entry->valid || entry->fold!=fold) continue;
        if (fast ? !j220_key_equal(entry->input,key) : memcmp(entry->input,key,sizeof(key))!=0) continue;
        /* Read all inputs before the stack write, as in the original. */
        spu_ls_write128(ctx,ctx->gpr[1]._u32[0]-48u,ctx->gpr[1]);
        if (direct || p->live_only) j220_restore_live(ctx->gpr,entry);
        else if (p->compact) j220_plane_restore(ctx->gpr,entry);
        else memcpy(ctx->gpr+PLANE_OUTPUT_FIRST,entry->output,PLANE_OUTPUT_COUNT*sizeof(u128));
        ++p->hits;
        j220_plane_report(p,p->hits==1);
        return 1;
    }
    ++p->misses;
    j220_plane_report(p,0);
    const unsigned victim=p->next[set];
    p->next[set]=(victim+1u)%PLANE_WAYS;
    if (count<PLANE_WAYS) ++p->count[set];
    *miss=&p->slot[set][victim];
    (*miss)->valid=0;
    (*miss)->fold=fold;
    memcpy((*miss)->input,key,sizeof(key));
    return 0;
}

static __attribute__((noinline)) int j220_plane_probe(spu_context *ctx,J220PlaneEntry **miss)
{
    J220Planes *p=t_planes;
    if (p->direct) return j220_probe_impl(ctx,miss,p,1);
    return j220_probe_impl(ctx,miss,p,0);
}

#include "job220_k_7470.inc"
#include "job213_k_10C88.inc"

extern void jobmod_cbb4b5c85d75_e59f8_spu_func_00007470(spu_context* ctx);
extern void jobmod_8fd02a060da4_ef430_spu_func_00010C88(spu_context* ctx);
typedef struct { int (*native)(spu_context*); void (*lifted)(spu_context*); } KFn;
static const KFn k_fn[K_N] = { { k220_7470, jobmod_cbb4b5c85d75_e59f8_spu_func_00007470 }, { k213_10C88, jobmod_8fd02a060da4_ef430_spu_func_00010C88 } };

static unsigned long long s_gcmp, s_gbad;                  /* the check run's totals over all threads, printed at exit */
static unsigned long long g_kcalls[K_N], g_knative[K_N], g_kfpcr[K_N];     /* all threads: calls, calls the native took, declines for the FPCR (printed at exit with the check run's, or in a job replay) */
static void kstats(int id)
{
    const KStat* t = &s_kst[id];
    fprintf(stderr, "[%s] (this SPU thread) ray query %s: calls %llu, native %llu, declined %llu (bypass %llu, fpcr %llu, entry assumptions %llu)", k_info[id].tag,
            k_info[id].name, t->calls, t->native, t->declined[KD_BYPASS] + t->declined[KD_FPCR] + t->declined[KD_PRE], t->declined[KD_BYPASS], t->declined[KD_FPCR],
            t->declined[KD_PRE]);
    if (s_kmode == 2) fprintf(stderr, ", compared %llu, differ %llu (registers %llu, local store %llu, call state %llu)", t->cmp, t->bad_all, t->bad_reg, t->bad_ls, t->bad_ctx);
    fputc('\n', stderr);
}
static inline void ktick(unsigned long long n)
{
    if (n & 0xFF) return;                                  /* the clock is read every 256th call */
    const unsigned long long now = now_ns();
    if (!s_knext_ns) { s_knext_ns = now + 10000000000ull; return; }
    if (now >= s_knext_ns) { s_knext_ns = now + 10000000000ull; for (int i = 0; i < K_N; i++) if (s_kst[i].calls) kstats(i); }
}

/* the check run: the native on the real context; when it took the call, its end state is kept, the context and the store are put back, the lifted
 * function runs for real (its result stays), and the ABI-visible registers, the store, pc and the call-bracket state are compared. */
static int j220k_check(spu_context* ctx, int id)
{
    KStat* st = &s_kst[id];
    if (!t_ksnap) {
        t_ksnap = (spu_context*)malloc(sizeof(spu_context)); t_knat = (spu_context*)malloc(sizeof(spu_context));
        t_kls = (uint8_t*)malloc(SPU_LS_SIZE); t_klsn = (uint8_t*)malloc(SPU_LS_SIZE);
        if (!t_ksnap || !t_knat || !t_kls || !t_klsn) { free(t_ksnap); free(t_knat); free(t_kls); free(t_klsn); t_ksnap = t_knat = 0; t_kls = t_klsn = 0; return 0; }
    }
    uint8_t* const ls = ctx->ls;
    memcpy(t_ksnap, ctx, sizeof(spu_context));
    memcpy(t_kls, ls, SPU_LS_SIZE);
    const int took = k_fn[id].native(ctx);                 /* the native, on the real context */
    if (!took) return 0;                                   /* declined: nothing changed, the lifted function runs as it is */
    memcpy(t_knat, ctx, sizeof(spu_context));
    memcpy(t_klsn, ls, SPU_LS_SIZE);
    memcpy(ctx, t_ksnap, sizeof(spu_context));             /* the context back (the store too when it lives inside the context), then the lifted function for real */
    ctx->ls = ls;
    memcpy(ls, t_kls, SPU_LS_SIZE);
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t r0 = ctx->gpr[0]._u32[0];
    t_kbypass = 1;
    ctx->host_depth++; k_fn[id].lifted(ctx); spu_drain_call(ctx, r0); ctx->host_depth--;
    spu_img_restore(ctx, si);
    t_kbypass = 0;
    int reg = -1;
    for (int k = 0; k < 128 && reg < 0; k++)
        if (memcmp(&ctx->gpr[k], &t_knat->gpr[k], 16)) reg = k;       /* every register: the native leaves all 128 as the lifted function does */
    uint32_t first = 0, bytes = 0;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (!memcmp(ctx->ls + i, t_klsn + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++) if (ctx->ls[k] != t_klsn[k]) { if (!bytes) first = k; bytes++; }
    }
    /* (the ring of the last drain pcs is a diagnostic: the native makes no drain at the calls it inlines, so it is not compared) */
    const int cdiff = ctx->host_depth != t_knat->host_depth || ctx->image_id != t_knat->image_id || ctx->int_enable != t_knat->int_enable ||
                      ctx->mfc_tag_status != t_knat->mfc_tag_status || ctx->mfc_tag_mask != t_knat->mfc_tag_mask || ctx->mfc_lsa != t_knat->mfc_lsa ||
                      ctx->mfc_eal != t_knat->mfc_eal || ctx->mfc_eah != t_knat->mfc_eah || ctx->mfc_size != t_knat->mfc_size || ctx->mfc_tag != t_knat->mfc_tag;
    st->cmp++;
    __atomic_fetch_add(&s_gcmp, 1, __ATOMIC_RELAXED);
    if (reg >= 0) st->bad_reg++;
    if (bytes) st->bad_ls++;
    if (cdiff) st->bad_ctx++;
    if (reg >= 0 || bytes || cdiff) {
        __atomic_fetch_add(&s_gbad, 1, __ATOMIC_RELAXED);
        const unsigned long long nb = ++st->bad_all;
        if (nb <= 12)
            fprintf(stderr, "[%s] check DIFFER (ray query %s) #%llu: register r%d; %u local-store bytes differ (first at 0x%05X: lifted %02X native %02X); call state %s\n",
                    k_info[id].tag, k_info[id].name, nb, reg, bytes, first, bytes ? ctx->ls[first] : 0, bytes ? t_klsn[first] : 0, cdiff ? "differs" : "same");
    }
    ctx->pc = ctx->gpr[0]._u32[0];
    return 1;
}

static void j220k_init_config(void)
{
    const char* value = getenv("PS3_NATIVE_J220_K");
    const int mode = value && value[0] ? (value[0] == '2' ? 2 : value[0] == '1') : J220_K_DEFAULT;
    const char* mask = getenv("PS3_NATIVE_J220_K_FN");
    if (mask && mask[0]) s_kfn = (unsigned)strtoul(mask, NULL, 16) & ((1u << K_N) - 1u);
    s_kcollect = mode == 2 || getenv("PS3_NATIVE_J220_K_STATS");
    if (mode && (s_kfn & (1u<<K_ID_220_7470))) j220_plane_configure();
    fprintf(stderr, "[j220k] native ray query (images %d 0x7470 and %d 0x10C88; mask %X): %s\n",
            J220_IMAGE, J213_IMAGE, s_kfn, mode == 2 ? "check run against the lifted code" : mode ? "on" : "off");
    __atomic_store_n(&s_kmode, mode, __ATOMIC_RELEASE);
}

static int j220k_entry(spu_context* ctx, int id)
{
    int mode = __atomic_load_n(&s_kmode, __ATOMIC_ACQUIRE);
    if (__builtin_expect(mode < 0, 0)) {
        pthread_once(&s_kconfig_once, j220k_init_config);
        mode = __atomic_load_n(&s_kmode, __ATOMIC_ACQUIRE);
    }
    if (!mode || !((s_kfn >> id) & 1u)) return 0;
    if (mode == 2 && t_kbypass) { s_kst[id].declined[KD_BYPASS]++; return 0; }
    if (id==K_ID_220_7470) j220_plane_start();

    /* A timing run needs no per-call diagnostics or shared counters. */
    if (!s_kcollect) return k_fpcr_ok() && k_fn[id].native(ctx);

    const unsigned long long n = ++s_kst[id].calls;
    ktick(n);
    __atomic_fetch_add(&g_kcalls[id], 1, __ATOMIC_RELAXED);
    if (!k_fpcr_ok()) { s_kst[id].declined[KD_FPCR]++; __atomic_fetch_add(&g_kfpcr[id], 1, __ATOMIC_RELAXED); return 0; }
    if (mode == 2) {
        const int r = j220k_check(ctx, id);
        if (r) { s_kst[id].native++; __atomic_fetch_add(&g_knative[id], 1, __ATOMIC_RELAXED); }
        return r;
    }
    const int r = k_fn[id].native(ctx);
    if (r) { s_kst[id].native++; __atomic_fetch_add(&g_knative[id], 1, __ATOMIC_RELAXED); }
    return r;
}
static int j220k_entry_220(spu_context* ctx) { return j220k_entry(ctx, K_ID_220_7470); }
static int j220k_entry_213(spu_context* ctx) { return j220k_entry(ctx, K_ID_213_10C88); }

__attribute__((destructor)) static void j220k_exit(void)
{
    const int mode = __atomic_load_n(&s_kmode, __ATOMIC_ACQUIRE);
    if (mode == 2)
        fprintf(stderr, "[j220k] check run totals (all SPU threads): %llu calls compared against the lifted function, %llu differ\n", s_gcmp, s_gbad);
    if (mode >= 0 && s_kcollect)
        for (int i = 0; i < K_N; i++)
            if (g_kcalls[i])
                fprintf(stderr, "[j220k] totals (all threads) ray query %s: calls %llu, native %llu, declined %llu (fpcr %llu, entry assumptions or the re-entry of a check run %llu)\n", k_info[i].name,
                        g_kcalls[i], g_knative[i], g_kcalls[i] - g_knative[i], g_kfpcr[i], g_kcalls[i] - g_knative[i] - g_kfpcr[i]);
}

__attribute__((constructor)) static void cull_register(void)
{
    spu_native_register(k_mod[M213].image, k_mod[M213].head, cull_entry_213);
    spu_native_register(k_mod[M220].image, k_mod[M220].head, cull_entry_220);
    spu_native_register(k_info[K_ID_220_7470].image, k_info[K_ID_220_7470].addr, j220k_entry_220);
    spu_native_register(k_info[K_ID_213_10C88].image, k_info[K_ID_213_10C88].addr, j220k_entry_213);
}
