/* job201_native.c -- inFAMOUS 2 (BCES01143): the sort of SPU job 201 (jobmod_14e77a6441c8_e6ce0, 0x6D28) natively.
 * Switch build only (switch/natives/: the PC build compiles every C file of natives/spu); written for this port, not
 * derived from another project.
 *
 * What the job does here. The job keeps a list of 36-byte records (the first three words of each a position, x y z) and,
 * before it builds its output, sorts the list by squared distance from a point, the farthest first. The point is the
 * quadword the caller (0x8C34) stores at LS 0xB9A0 just before the call. The sort is a recursive quicksort in two lifted
 * functions, 0x6D28 and 0x5DF8:
 *     0x6D28 (r3 = n, r4 = list, r5 = C, r6 a byte it does not use)
 *         while n > C: p = 0x5DF8(n, list); the part of p records before the split and the part of n - p - 1 after it
 *         are sorted by the same function, the smaller by a call, the larger by the loop (so the depth is at most
 *         log2 n); the record at the split is where the partition put the pivot. The caller passes C = 1.
 *     0x5DF8 (r3 = n, r4 = list): one partition. n == 2: the two records are swapped unless the first is strictly
 *         farther, and 0 is returned. n >= 3: the pivot is the median of the first, middle (index n / 2) and last
 *         record by key (the tests are strict, in the order the lifted code makes them: with keys a, b, c of the first,
 *         middle and last, b > a gives the first when a > c, else the middle when c > b, else the last; not b > a gives
 *         the first when c > a, else the middle when b > c, else the last); the pivot goes to a spare place and its
 *         slot takes the last record; i = 0, j = n - 1; while j > i: a record i farther than the pivot makes i grow;
 *         otherwise the record j - 1 is looked at: if it is not nearer than the pivot the records i and j - 1 are
 *         swapped and i grows and j shrinks, else j shrinks; then record i goes to the last place and the pivot to
 *         record i, and i is returned.
 *     The key of a record is the SPU's single precision (((x - cx)^2 + (y - cy)^2) + (z - cz)^2), compared with the
 *     SPU's float compare (a sign-magnitude order with denormals as zero); a swap or move copies the first 34 bytes
 *     of a record (eight words and a halfword), not the last two.
 * The module's shuffle patterns at LS 0xB020 and 0xB030 (the two rotations of the squares) are what the model builds in.
 *
 * What the native does. One call of 0x6D28 does the whole sort: the n records are read into a private array, each with
 * its key worked out once, the same quicksort runs on it (the same tests in the same order, so records of equal keys
 * end where the lifted code leaves them), and the 34 bytes of each record go back to the local store. Besides the list
 * the lifted code writes only its stack frames (below sp: dead after the return) and r0 at sp + 0x10 (the link slot of
 * the caller's frame, written at the call's entry whether or not there is anything to sort); the native writes that
 * quadword too and leaves every register as the call found it (r0, r1 and the callee-saved r80..r127 are what a caller
 * can see: it returns nothing, and no caller reads r2..r79 after it: the call at 0x8C6C of 0x8C34, the only one from
 * outside the sort, keeps what it needs across the call in r80 and above, and a liveness pass over the module's code
 * finds no register of r2..r79 read after 0x8C70 before it is written; the sort's own calls read r80..r86 only).
 *
 * What it declines (before it writes; the lifted function then runs, and its own recursive calls are offered to the
 * native again): a stack pointer that is not quadword aligned or leaves the local store, a C below 1, a list whose
 * address is not a multiple of 4 or that reaches past the local store or overlaps the stack (the 4 KB under sp and the
 * link slot) or the constants (the point at 0xB9A0, the patterns at 0xB020 / 0xB030), a stack that reaches those
 * constants (the lifted frames would write over them), patterns that are not the ones built in, a FPCR other than
 * round-toward-zero + flush-to-zero.
 *
 * Floats. A record whose three coordinates and the point's are below 2^59 in magnitude has its key computed on plain
 * floats under FPCR round-toward-zero + flush-to-zero (the SPU threads' mode; no operation can reach FLT_MAX: the squares
 * are below 2^120); a record with a larger or exponent-255 float takes the engine's float helpers (spu_fs_lean, spu_fm_lean,
 * spu_fa_lean), exact for every input. Both give the lifted code's bits.
 *
 * The same file also holds the native of the module's effect-item loop (PS3_NATIVE_J201_K, section "the item" below, generated code in job201_k_item.inc).
 *
 * PS3_NATIVE_J201: 1 (default) on, 0 off (the lifted code), 2 a check run: every call the native takes runs on a copy
 * of the local store, then the lifted function runs on the real one and the two stores are compared whole (but for the
 * dead stack under sp), with r0, r1 and r80..r127; the lifted result is what stays. PS3_SPU_NATIVE=0 turns every
 * native rewrite off. The stats line (every 10 s) counts the calls taken and declined (by reason), the records
 * sorted and, in the check run, the calls compared and the ones that differ. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#include "spu_context.h"
#include "spu_helpers.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));
void (*spu_lookup(uint32_t addr, int image_id))(spu_context*);

#define J201_IMAGE 201                  /* jobmod_14e77a6441c8_e6ce0 */
#define J201_SORT  0x6D28u
#define J201_CAM   0xB9A0u              /* the point: a quadword the caller stores before the call */
#define J201_PAT1  0xB020u              /* the module's shuffle patterns: the squares rotated by one word, by two */
#define J201_PAT2  0xB030u
#define J201_REC   36u                  /* a record */
#define J201_COPY  34u                  /* the bytes of it a move copies */
#define J201_DEAD  0x1000u              /* the stack the lifted sort can write below sp: at most 13 levels of 160 + 192 */

#ifndef J201_COV
#define J201_COV(n) ((void)0)       /* the host test counts which branches its inputs reach */
#endif

enum { DECL_NONE = -1, DECL_ARGS = 0, DECL_OVERLAP, DECL_CONST, DECL_FPCR, DECL_N };

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

/* ---------------------------------------------------------------------------------- the store */
static inline uint32_t R32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline void W32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static inline u128 V4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { u128 v; v._u32[0] = a; v._u32[1] = b; v._u32[2] = c; v._u32[3] = d; return v; }
static inline u128 SPLAT(uint32_t w) { return V4(w, w, w, w); }
static inline int ovl(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) { return a0 < b1 && b0 < a1; }

/* ---------------------------------------------------------------------------------- the key */
#if defined(__aarch64__)
#define OPAQUE_F(f) __asm__("" : "+w"(f))
#else
#define OPAQUE_F(f) __asm__("" : "+x"(f))
#endif
static inline float FF(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
static inline uint32_t FU(float f) { uint32_t w; memcpy(&w, &f, 4); return w; }
static inline int small_w(uint32_t w) { return ((w >> 23) & 0xFFu) < 0xBAu; }       /* |x| < 2^59 (or a zero / denormal) */
/* spu_fcgt_lean's key: a zero (denormals too) made +0, the sign-magnitude word as a two's-complement integer */
static inline int32_t fkey(uint32_t x)
{
    const uint32_t f = (x & 0x7F800000u) ? x : 0u;
    return (int32_t)(f ^ ((uint32_t)((int32_t)f >> 31) >> 1));
}
/* the key on plain floats: ((x - cx)^2 + (y - cy)^2) + (z - cz)^2, each operation one truncation (FPCR RZ + FZ). The
 * empty asm on one operand of each keeps the compiler from folding or reassociating, which would round to nearest. */
static inline uint32_t key_fast(const uint32_t* w, const float* c)
{
    float x = FF(w[0]), y = FF(w[1]), z = FF(w[2]);
    OPAQUE_F(x); OPAQUE_F(y); OPAQUE_F(z);
    float dx = x - c[0], dy = y - c[1], dz = z - c[2];
    OPAQUE_F(dx); OPAQUE_F(dy); OPAQUE_F(dz);
    float sx = dx * dx, sy = dy * dy, sz = dz * dz;
    OPAQUE_F(sx); OPAQUE_F(sy); OPAQUE_F(sz);
    float s = sx + sy;
    OPAQUE_F(s);
    s = s + sz;
    return FU(s);
}
/* the same on the engine's float helpers (one lane of each): exact for every input including the extended range */
static inline uint32_t sx_fs(uint32_t a, uint32_t b) { return spu_fs_lean(SPLAT(a), SPLAT(b))._u32[0]; }
static inline uint32_t sx_fm(uint32_t a, uint32_t b) { return spu_fm_lean(SPLAT(a), SPLAT(b))._u32[0]; }
static inline uint32_t sx_fa(uint32_t a, uint32_t b) { return spu_fa_lean(SPLAT(a), SPLAT(b))._u32[0]; }
static uint32_t key_exact(const uint32_t* w, const uint32_t* c)
{
    uint32_t s[3];
    for (int k = 0; k < 3; k++) { const uint32_t d = sx_fs(w[k], c[k]); s[k] = sx_fm(d, d); }
    return sx_fa(sx_fa(s[0], s[1]), s[2]);
}

/* ---------------------------------------------------------------------------------- the sort */
typedef struct { int32_t k; uint8_t p[J201_REC]; } Rec;     /* the key as the compare sees it, the record's 36 bytes */

static inline void swap_rec(Rec* a, Rec* b) { const Rec t = *a; *a = *b; *b = t; }

/* 0x5DF8: one partition of the n >= 2 records at a; the split index */
static int32_t part(Rec* a, int32_t n)
{
    if (n == 2) {
        if (!(a[0].k > a[1].k)) { swap_rec(&a[0], &a[1]); J201_COV(1); } else J201_COV(0);
        return 0;
    }
    const int32_t last = n - 1, mid = n >> 1;
    const int32_t k0 = a[0].k, km = a[mid].k, kl = a[last].k;
    int32_t piv;
    if (km > k0) { if (k0 > kl) { piv = 0; J201_COV(2); } else if (kl > km) { piv = mid; J201_COV(3); } else { piv = last; J201_COV(4); } }
    else         { if (kl > k0) { piv = 0; J201_COV(5); } else if (km > kl) { piv = mid; J201_COV(6); } else { piv = last; J201_COV(7); } }
    const Rec pv = a[piv];
    a[piv] = a[last];
    const int32_t kp = pv.k;
    int32_t i = 0, j = last;
    for (;;) {
        if (a[i].k > kp) { i++; J201_COV(8); if (!(j > i)) { J201_COV(11); break; } continue; }
        for (;;) {                                          /* record i is not farther than the pivot */
            if (a[j - 1].k >= kp) { swap_rec(&a[i], &a[j - 1]); j--; i++; J201_COV(9); break; }
            j--; J201_COV(10);
            if (!(j > i)) { J201_COV(12); goto done; }
        }
        if (!(j > i)) { J201_COV(13); break; }
    }
done:
    a[last] = a[i];
    a[i] = pv;
    return i;
}

/* 0x6D28: while n > C, partition; the smaller side by a call, the larger by the loop */
static void qsort_rec(Rec* a, int32_t n, int32_t C)
{
    while (n > C) {
        const int32_t p = part(a, n);
        if (n - p > p) { J201_COV(14); qsort_rec(a, p, C); a += p + 1; n = n - p - 1; }
        else           { J201_COV(15); qsort_rec(a + p + 1, n - p - 1, C); n = p; }
    }
}

/* ---------------------------------------------------------------------------------- the model */
typedef struct { Rec* buf; size_t cap; uint8_t* ls_copy; } Tls;
static _Thread_local Tls* t_tls;
static pthread_key_t s_key;
static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static int s_key_ok;
static void tls_free(void* p) { Tls* t = (Tls*)p; if (t) { free(t->buf); free(t->ls_copy); free(t); } }
static void key_make(void) { s_key_ok = pthread_key_create(&s_key, tls_free) == 0; }
static Tls* tls_get(void)                                   /* this thread's buffers (kept for the thread's life), or null */
{
    if (t_tls) return t_tls;
    pthread_once(&s_once, key_make);
    if (!s_key_ok) return 0;
    Tls* t = (Tls*)calloc(1, sizeof *t);
    if (!t) return 0;
    if (pthread_setspecific(s_key, t)) { free(t); return 0; }
    return t_tls = t;
}

static const uint8_t k_pat[32] = { 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19,
                                   8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23 };

/* the call on (gpr, ls): 1 = done, 0 = declined and nothing written */
static int j201_core(u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t sp = gpr[1]._u32[0], base = gpr[4]._u32[0];
    const int32_t n = (int32_t)gpr[3]._u32[0], C = (int32_t)gpr[5]._u32[0];
    if ((sp & 15u) || sp < J201_DEAD || (uint64_t)sp + 0x20u > SPU_LS_SIZE) { *why = DECL_ARGS; return 0; }
    const int work = n > C;
    if (work) {
        if (C < 1 || (base & 3u)) { *why = DECL_ARGS; return 0; }
        if ((uint64_t)base + (uint64_t)n * J201_REC > SPU_LS_SIZE) { *why = DECL_ARGS; return 0; }
        const uint64_t e = (uint64_t)base + (uint64_t)n * J201_REC;
        if (ovl(base, e, sp - J201_DEAD, (uint64_t)sp + 0x20u) || ovl(base, e, J201_CAM, J201_CAM + 16u) ||
            ovl(base, e, J201_PAT1, J201_PAT1 + 32u) ||
            ovl(sp - J201_DEAD, sp, J201_CAM, J201_CAM + 16u) || ovl(sp - J201_DEAD, sp, J201_PAT1, J201_PAT1 + 32u)) {
            *why = DECL_OVERLAP; return 0;           /* the lifted frames would write over the point or the patterns */
        }
        if (memcmp(ls + J201_PAT1, k_pat, 32)) { *why = DECL_CONST; return 0; }
#if SPU_A64_FPCR
        if ((spu__fpcr_get() & SPU_FPCR_RZFZ) != SPU_FPCR_RZFZ) { *why = DECL_FPCR; return 0; }
#endif
        Tls* t = tls_get();
        if (!t) { *why = DECL_ARGS; return 0; }
        if (t->cap < (size_t)n) {
            Rec* nb = (Rec*)realloc(t->buf, (size_t)n * sizeof(Rec));
            if (!nb) { *why = DECL_ARGS; return 0; }
            t->buf = nb; t->cap = (size_t)n;
        }
        Rec* a = t->buf;
        uint32_t cw[3];
        float cf[3];
        for (int k = 0; k < 3; k++) { cw[k] = R32(ls + J201_CAM + 4 * k); cf[k] = FF(cw[k]); }
        const int cam_small = small_w(cw[0]) && small_w(cw[1]) && small_w(cw[2]);
        const uint8_t* src = ls + base;
        for (int32_t i = 0; i < n; i++, src += J201_REC) {
            uint32_t w[3] = { R32(src), R32(src + 4), R32(src + 8) };
            memcpy(a[i].p, src, J201_REC);
            if (cam_small && small_w(w[0]) && small_w(w[1]) && small_w(w[2])) { a[i].k = fkey(key_fast(w, cf)); J201_COV(16); }
            else { a[i].k = fkey(key_exact(w, cw)); J201_COV(17); }
        }
        qsort_rec(a, n, C);
        uint8_t* dst = ls + base;
        for (int32_t i = 0; i < n; i++, dst += J201_REC) memcpy(dst, a[i].p, J201_COPY);
    }
    else J201_COV(18);
    for (int k = 0; k < 4; k++) W32(ls + sp + 0x10u + 4u * (uint32_t)k, gpr[0]._u32[k]);     /* r0 into the link slot */
    return 1;
}

/* ---------------------------------------------------------------------------------- entry, check run, stats */
typedef struct { unsigned long long calls, native, declined[DECL_N], recs, cmp, bad, regbad; } Stat;
static Stat s_st;
static int s_mode = -1;                                    /* PS3_NATIVE_J201 */
static unsigned long long s_calls;
static _Thread_local int t_bypass;                         /* the lifted function runs inside a check run */

#define ADD(f, n) __atomic_fetch_add(&(f), (n), __ATOMIC_RELAXED)

static void stats(unsigned long long n)
{
    fprintf(stderr, "[j201] %llu calls: native %llu, declined %llu (args %llu, overlap %llu, const %llu, fpcr %llu), records %llu",
            n, s_st.native, s_st.declined[0] + s_st.declined[1] + s_st.declined[2] + s_st.declined[3], s_st.declined[DECL_ARGS],
            s_st.declined[DECL_OVERLAP], s_st.declined[DECL_CONST], s_st.declined[DECL_FPCR], s_st.recs);
    if (s_mode == 2) fprintf(stderr, ", compared %llu, differ %llu (%llu in registers)", s_st.cmp, s_st.bad, s_st.regbad);
    fputc('\n', stderr);
}

/* the stats line, at most once in 10 s (the clock is read on every 64th call) */
static void stats_tick(unsigned long long n)
{
    static uint64_t next;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    const uint64_t now = (uint64_t)t.tv_sec;
    uint64_t w = __atomic_load_n(&next, __ATOMIC_RELAXED);
    if (now < w || !__atomic_compare_exchange_n(&next, &w, now + 10, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    if (w) stats(n);
}

/* mode 2: the model on a copy, the lifted function on the real store, then the comparison: the store whole but for the
 * dead stack under sp, and r0, r1 and the callee-saved r80..r127 (the sort returns nothing and no caller reads r2..r79) */
static int j201_check(spu_context* ctx)
{
    void (*lifted)(spu_context*) = spu_lookup(J201_SORT, J201_IMAGE);
    if (!lifted) return 0;
    Tls* t = tls_get();
    if (!t) return 0;
    if (!t->ls_copy && !(t->ls_copy = (uint8_t*)malloc(SPU_LS_SIZE))) return 0;
    uint8_t* const cp = t->ls_copy;
    memcpy(cp, SPU_LS_BASE(ctx), SPU_LS_SIZE);
    int why = DECL_NONE;
    u128 g[128];
    memcpy(g, ctx->gpr, sizeof g);
    const int32_t n = (int32_t)g[3]._u32[0];
    const uint32_t sp = g[1]._u32[0], base = g[4]._u32[0];
    if (!j201_core(g, cp, &why)) { ADD(s_st.declined[why], 1); return 0; }
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t r0 = ctx->gpr[0]._u32[0];
    t_bypass = 1;
    ctx->host_depth++; lifted(ctx); spu_drain_call(ctx, r0); ctx->host_depth--;
    spu_img_restore(ctx, si);
    t_bypass = 0;
    uint32_t first = 0, bytes = 0;
    const uint8_t* const ls = SPU_LS_BASE(ctx);
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (i + 16 > sp - J201_DEAD && i < sp) continue;
        if (!memcmp(ls + i, cp + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++)
            if (ls[k] != cp[k]) { if (!bytes) first = k; bytes++; }
    }
    int reg = -1;
    for (int r = 0; r < 128 && reg < 0; r++)
        if ((r < 2 || r >= 80) && memcmp(&ctx->gpr[r], &g[r], 16)) reg = r;
    ADD(s_st.cmp, 1);
    if (reg >= 0) ADD(s_st.regbad, 1);
    if (bytes || reg >= 0) {
        const unsigned long long nb = __atomic_add_fetch(&s_st.bad, 1, __ATOMIC_RELAXED);
        if (nb <= 12)
            fprintf(stderr, "[j201] check DIFFER #%llu: n=%d list=%05X C=%d sp=%05X: %u bytes differ (first at %05X, lifted %02X native %02X), register r%d\n",
                    nb, (int)n, base, (int)(int32_t)g[5]._u32[0], sp, bytes, first, bytes ? ls[first] : 0, bytes ? cp[first] : 0, reg);
    }
    ADD(s_st.recs, n > 0 ? (unsigned long long)n : 0);
    ctx->pc = ctx->gpr[0]._u32[0];
    return 1;
}

static int j201_entry(spu_context* ctx)
{
    if (t_bypass) return 0;
    if (__builtin_expect(__atomic_load_n(&s_mode, __ATOMIC_ACQUIRE) < 0, 0)) {
        const char* e = getenv("PS3_NATIVE_J201");
        const int m = e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : 1;
        int unset = -1;
        if (__atomic_compare_exchange_n(&s_mode, &unset, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))   /* the first thread says so */
            fprintf(stderr, "[j201] native depth sort (image %d, 0x%X): %s\n", J201_IMAGE, J201_SORT,
                    m == 2 ? "check run against the lifted code" : m ? "on" : "off");
    }
    if (!s_mode) return 0;
    const unsigned long long n = __atomic_add_fetch(&s_calls, 1, __ATOMIC_RELAXED);
    if (!(n & 63)) stats_tick(n);
    ADD(s_st.calls, 1);
    if (s_mode == 2) {
        const int r = j201_check(ctx);
        if (r) ADD(s_st.native, 1);
        return r;
    }
    int why = DECL_NONE;
    if (!j201_core(ctx->gpr, SPU_LS_BASE(ctx), &why)) { ADD(s_st.declined[why], 1); return 0; }
    ADD(s_st.native, 1);
    { const int32_t cnt = (int32_t)ctx->gpr[3]._u32[0]; if (cnt > 0) ADD(s_st.recs, (unsigned long long)cnt); }
    return 1;
}

/* ---------------------------------------------------------------------------------- the item (PS3_NATIVE_J201_K) */
/* The module's effect-item loop. The job walks a list of 32-byte items (r90 points at the item, r102 of r110 done, loop control at 0x7830, body at 0x7840)
 * and, for each active item, runs a pipeline of 34 lifted blocks joined by tail jumps: the item's time test and half-float decode, the derived rotation
 * and scale (vector float code with a reciprocal estimate), the work-list pass 0x58C0 (the job's random number generator 0xAEB8 inside), the type switch
 * (a jump table at LS 0x8C1C: six cases, 0x9130 the one the recordings use) and the common tail 0x7FC8 .. 0x8248 that stores the item's output records.
 * It was 76% of the module's remaining lifted samples (console runs 104 + 105, 1.3% of the busy worker samples at the city spot, 2.6% in the fight).
 *
 * The native does ONE item per call: hooked at the head of block 0x7840 with the continuation 0x7830 (natives-switch.txt `0x7840:0x7830`): when it returns 1
 * the lifted code goes on at 0x7830 exactly as it would after the item. The generated function (job201_k_item.inc, switch/natives/job201_tools/gen201.py) is
 * the same statements in the same order as the lifted blocks, on local copies of the registers, with the helper functions the item calls pasted in at their
 * call sites (no call bracket), constant shuffle controls turned into lane shuffles, and the sign of float zeros made right only where something can see it.
 * ALL registers and every local-store write are left as the lifted code leaves them. What it declines, and how it stays exact: the comment of the .inc.
 * In short: before it writes anything it declines a FPCR that is not round-toward-zero + flush-to-zero and registers that do not hold the values its
 * folds assume; from its first write on it keeps an undo log of the stores that a decline can still follow (the call of 0xA418, which stays lifted, and the
 * jump table's default), and a decline rolls them back: the lifted item then runs on the state it would have had.
 *
 * v2 (2026-11-27, fight-jobs): the entry checks are only the ones a fold needs (alignment of r1 r89 r90 r94 and the four insert-control registers r95 .. r98; the eleven
 * other registers the recordings held constant -- the object's matrix rows and zeros -- are data and no longer declined for: on the console 19..29% of the items were
 * declined for them); each entry check has a number and the stats line names the checks that failed; the generated function is flattened (J201_K_FLATTEN, below);
 * PS3_NATIVE_J201_K=3: the native runs as in mode 1 and every 64th item is a check run with a timing (native, lifted, native again: the first real A57 times of this native).
 * PS3_NATIVE_J201_K: 1 (default) on, 0 off, 2 a check run (the native runs on the real context, the registers and the store are put back, the lifted item runs
 * for real up to 0x7830 -- the hook at 0x7830, registered in this mode only, stops it -- and all 128 registers and the whole store are compared; the lifted
 * result stays). The mode is read when the hooks are registered (constructor, after env.txt); a registration that fails turns the item native off (logged).
 * PS3_NATIVE_J201 keeps its meaning (the sort). PS3_SPU_NATIVE=0 turns every native off. */
#ifndef J201_K_DEFAULT
#define J201_K_DEFAULT 1
#endif
#define J201_ITEM 0x7840u                /* the loop body: the hook, with the continuation 0x7830 */
#define J201_STOP 0x7830u                /* the loop control: a hook that stops the lifted item of a check run */
enum { K_ID_201_item = 0 };
static unsigned char k_spec_fail[256];                     /* the speculative float runs' failure counts (the lifted module's spu_spec_fail, kept apart) */
enum { KD_BYPASS = 0, KD_FPCR, KD_PRE, KD_BAIL, KD_N };    /* declines: re-entered by a check run; FPCR not round-toward-zero + flush-to-zero; an entry assumption; a bail (rolled back) */
typedef struct { unsigned long long calls, native, declined[KD_N], cmp, bad_reg, bad_ls, bad_ctx, bad_all, stores_logged, pre_by[16], t_n, t_nc, t_l, t_nw; } KStat;
static _Thread_local KStat s_kst;
#ifdef K_PRE_NOTE_HOOK                                     /* (the host test names the entry check that failed: its line in the .inc) */
void k_pre_note(int line);
#define K_PRE_FAIL(id) (s_kst.declined[KD_PRE]++, s_kst.pre_by[(id) & 15]++, k_pre_note(__LINE__))
#else
#define K_PRE_FAIL(id) (s_kst.declined[KD_PRE]++, s_kst.pre_by[(id) & 15]++)         /* (id: the number of the entry check that failed, named in k_pre_names_201 of the .inc) */
#endif
#define K_PRECONDITIONS(R) do { } while (0)
#ifndef K_BAIL_NOTE
#define K_BAIL_NOTE() (s_kst.declined[KD_BAIL]++)
#endif
/* the undo log: one per SPU thread, grown on demand (a loop of the item can store a data-dependent number of times). An entry is the raw 16 bytes
 * of a quad of the local store and a pointer to it; the generated code needs `room` free entries from the entry on. */
typedef struct { uint8_t* p; uint8_t b[16]; } k201_ul;
static _Thread_local k201_ul* t_kul;
static _Thread_local uint32_t t_kulcap;
#ifndef J201_UNDO_MIN
#define J201_UNDO_MIN 1024u                                /* (the host test makes it small and, with J201_TEST_NOGROW, lets growing fail: the out-of-memory path) */
#endif
static k201_ul* k_undo_buf(uint32_t* cap, uint32_t room)
{
    if (!t_kul || t_kulcap < room + 16) {
        uint32_t n = t_kulcap ? t_kulcap : J201_UNDO_MIN;
        while (n < room + 16) n *= 2;
        k201_ul* nb = (k201_ul*)realloc(t_kul, (size_t)n * sizeof(k201_ul));
        if (!nb) return 0;
        t_kul = nb; t_kulcap = n;
    }
    *cap = t_kulcap;
    return t_kul;
}
static k201_ul* k_undo_grow(k201_ul* ul, uint32_t* cap)         /* 0 when there is no memory: the old buffer is still valid, the generated code rolls the item back */
{
    const uint32_t n = *cap * 2;
#ifdef J201_TEST_NOGROW
    (void)ul; (void)n;
    return 0;
#endif
    k201_ul* nb = (k201_ul*)realloc(ul, (size_t)n * sizeof(k201_ul));
    if (!nb) return 0;
    t_kul = nb; t_kulcap = n; *cap = n;
    return nb;
}
#define K_UNDO_BUF(capp, room) k_undo_buf((capp), (room))
#define K_UNDO_GROW(ul, capp) k_undo_grow((ul), (capp))
static int s_kmode = -1;                                   /* PS3_NATIVE_J201_K, as the registration saw it (first call: published) */
static int s_kreg_mode;                                    /* 0 off (or a registration failed), 1 on, 2 check run */
static _Thread_local unsigned long long s_knext_ns;
static _Thread_local int t_kbypass;                        /* the lifted item re-entered by a check run */
static _Thread_local int t_kstop;                          /* a check run's lifted item is running: the hook at 0x7830 stops it */
static _Thread_local int t_kstopped;                       /* ... and has done so */
static _Thread_local u128* t_kgin;                         /* the check run's copies of the registers (entry state; native's end state) and of the store (both) */
static _Thread_local u128* t_kgnat;
static _Thread_local uint8_t* t_kls;
static _Thread_local uint8_t* t_klsn;
static _Thread_local u128* t_kgl;                          /* the timing run (mode 3): the lifted result, kept while the native runs a second time */
static _Thread_local uint8_t* t_kll;
static inline int k_fpcr_ok(void)
{
#if SPU_A64_FPCR
    return (spu__fpcr_get() & SPU_FPCR_RZFZ) == SPU_FPCR_RZFZ;     /* what the lifted float code and the generated native both assume */
#else
    return 1;                                                      /* (the host test sets MXCSR round-toward-zero + flush-to-zero itself) */
#endif
}
/* The generated function is flattened: every call of a static inline helper of the engine (spu_shufb with an unknown control: 230 sites; spu_fi, spu_frest,
 * spu_frsqest, spu_chd: 120 more) is inlined. Left to its own cost model the Switch compiler keeps them out of line in a function this big (clang -O2, a64: 810 calls
 * in the 31,352 instructions), and each call then moves its three u128 arguments through six general registers, runs a 28..60 instruction body and makes the compiler
 * save the live vector registers around it: about 47 such calls an item (counted over the 866 captured items taken: 37 shufb, 4.1 fi, 2.0 frest, 2.0 frsqest, 2.1 chd),
 * and in the console profiles of the fights (run 119, 122, 123) the out-of-line helper bodies alone are 14..19% of the samples of this function (callers of spu_shufb,
 * spu_fi, spu_frest, spu_frsqest, spu_chd). No statement changes: inlining is exact. J201_K_FLATTEN=0 (a build flag) gives the old form for an A/B comparison. */
#ifndef J201_K_FLATTEN
#define J201_K_FLATTEN 1
#endif
#ifndef J201_K_SAMPLE
#define J201_K_SAMPLE 64                 /* mode 3: every 64th item is a check run with timing (the host test builds with 1) */
#endif
#if J201_K_FLATTEN
#define K_ITEM_ATTR __attribute__((noinline, flatten))
#else
#define K_ITEM_ATTR __attribute__((noinline))
#endif
#include "job201_k_item.inc"

#ifndef J201_LIFTED_ITEM
extern void jobmod_14e77a6441c8_e6ce0_spu_func_00007840(spu_context* ctx);
#define J201_LIFTED_ITEM(ctx) jobmod_14e77a6441c8_e6ce0_spu_func_00007840(ctx)
#endif

static unsigned long long s_gcmp, s_gbad;                  /* the check run's totals over all threads, printed at exit */
static unsigned long long g_kcalls, g_knative, g_kfpcr;    /* all threads: calls, calls the native took, declines for the FPCR */
/* the timing run (PS3_NATIVE_J201_K=3): the clock of the check run's measurements. aarch64: the architectural counter cntpct_el0 (readable at EL0; 19.2 MHz on the Switch), after an isb;
 * the host test: CLOCK_MONOTONIC in ns */
static inline unsigned long long k_ticks(void)
{
#if defined(__aarch64__)
    unsigned long long v;
    __asm__ __volatile__("isb\n\tmrs %0, cntpct_el0" : "=r"(v) : : "memory");
    return v;
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
#endif
}
static inline double k_tick_us(void)
{
#if defined(__aarch64__)
    unsigned long long f;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(f));
    return 1e6 / (double)(f ? f : 19200000ull);
#else
    return 1e-3;
#endif
}
static void kstats(void)
{
    const KStat* t = &s_kst;
    fprintf(stderr, "[j201k] (this SPU thread) item 0x7840: calls %llu, native %llu, declined %llu (bypass %llu, fpcr %llu, entry assumptions %llu, bail + rollback %llu)",
            t->calls, t->native, t->declined[KD_BYPASS] + t->declined[KD_FPCR] + t->declined[KD_PRE] + t->declined[KD_BAIL], t->declined[KD_BYPASS], t->declined[KD_FPCR],
            t->declined[KD_PRE], t->declined[KD_BAIL]);
    if (s_kmode >= 2) fprintf(stderr, ", compared %llu, differ %llu (registers %llu, local store %llu, call state %llu)", t->cmp, t->bad_all, t->bad_reg, t->bad_ls, t->bad_ctx);
    if (t->t_n) {                                           /* the timing run: the same item, three runs in a row on the same inputs (see j201k_check) */
        const double us = k_tick_us(), n = (double)t->t_n;
        fprintf(stderr, " [timing of %llu items: native first run %.2f us, lifted %.2f us, native second run %.2f us per item; lifted / native second run = %.2f]",
                t->t_n, (double)t->t_nc * us / n, (double)t->t_l * us / n, (double)t->t_nw * us / n, t->t_nw ? (double)t->t_l / (double)t->t_nw : 0.0);
    }
    if (t->declined[KD_PRE]) {                              /* which entry checks failed (the names are the generator's, in the .inc) */
        fprintf(stderr, " [entry checks that failed:");
        for (unsigned i = 0; i < K_PRE_N_201 && i < 16; i++)
            if (t->pre_by[i]) fprintf(stderr, " %s %llu;", k_pre_names_201[i], t->pre_by[i]);
        fprintf(stderr, "]");
    }
    fputc('\n', stderr);
}
static inline void ktick(unsigned long long n)
{
    if (n & 0xFFF) return;                                 /* the clock is read every 4096th call */
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    const unsigned long long now = (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
    if (!s_knext_ns) { s_knext_ns = now + 10000000000ull; return; }
    if (now >= s_knext_ns) { s_knext_ns = now + 10000000000ull; if (s_kst.calls) kstats(); }
}

/* the check run: the native on the real context; when it took the item, its end state (the registers and the store: all it writes) is kept, the registers and
 * the store are put back, the lifted item runs for real (up to the hook at 0x7830) and its result stays; all 128 registers, the store and the call state are
 * compared. Nothing else of the context is copied or restored (another thread may have written the stop request, the mailboxes, signals, events or the
 * reservation meanwhile). */
static int j201k_check(spu_context* ctx)
{
    KStat* st = &s_kst;
    if (!t_kgin) {
        t_kgin = (u128*)malloc(sizeof(u128) * 128); t_kgnat = (u128*)malloc(sizeof(u128) * 128);
        t_kls = (uint8_t*)malloc(SPU_LS_SIZE); t_klsn = (uint8_t*)malloc(SPU_LS_SIZE);
        if (!t_kgin || !t_kgnat || !t_kls || !t_klsn) { free(t_kgin); free(t_kgnat); free(t_kls); free(t_klsn); t_kgin = t_kgnat = 0; t_kls = t_klsn = 0; return 0; }
    }
    /* the timing run (mode 3: every 64th item goes through this check run, the others run natively as in mode 1): the item is also timed -- the native, the lifted
     * item, and the native a second time, each on the same inputs, in this order, so that the lifted item and the second native run both find the item's data in
     * the caches. The second native run is made after the comparison, on the input state, and the lifted result is put back after it (the extra copies of the store
     * are outside the timed stretches) */
    const int timed = s_kmode == 3;
    if (timed && !t_kgl) {
        t_kgl = (u128*)malloc(sizeof(u128) * 128); t_kll = (uint8_t*)malloc(SPU_LS_SIZE);
        if (!t_kgl || !t_kll) { free(t_kgl); free(t_kll); t_kgl = 0; t_kll = 0; }
    }
    const int tm = timed && t_kgl;
    unsigned long long ta0 = 0, ta1 = 0, tb0 = 0, tb1 = 0;
    uint8_t* const ls = ctx->ls;
    memcpy(t_kgin, ctx->gpr, sizeof(u128) * 128);
    memcpy(t_kls, ls, SPU_LS_SIZE);
    const __typeof__(ctx->host_depth) hd0 = ctx->host_depth;
    const __typeof__(ctx->image_id) img0 = ctx->image_id;
    const __typeof__(ctx->int_enable) ie0 = ctx->int_enable;
    void (*const tf0)(spu_context*) = g_spu_trampoline_fn;
    if (tm) ta0 = k_ticks();
    const int took = k201_item(ctx);                       /* the native, on the real context */
    if (tm) ta1 = k_ticks();
    if (!took) return 0;                                   /* declined: nothing changed (the store rolled back), the lifted item runs as it is */
    memcpy(t_kgnat, ctx->gpr, sizeof(u128) * 128);
    memcpy(t_klsn, ls, SPU_LS_SIZE);
    memcpy(ctx->gpr, t_kgin, sizeof(u128) * 128);          /* the registers and the store back, then the lifted item for real */
    memcpy(ls, t_kls, SPU_LS_SIZE);
    t_kbypass = 1; t_kstop = 1; t_kstopped = 0;
    ctx->host_depth++;
    if (tm) tb0 = k_ticks();
    J201_LIFTED_ITEM(ctx);
    /* The lifted item may come back before its end: a jump whose tail call the engine does not make (a pending interrupt, PS3_SPU_DIRECT=0, the replay's
     * step diagnostics) leaves the target in the trampoline, and the type switch's `bi $r2` returns with pc at the case. The drain loop would dispatch it;
     * this loop does the same until the hook at 0x7830 has stopped it (or pc is 0x7830: the stop is then pending in the trampoline, and is dropped). */
    for (int guard = 0; guard < 64 && !t_kstopped && ctx->pc != J201_STOP; guard++) {
        void (*fn)(spu_context*) = g_spu_trampoline_fn;
        g_spu_trampoline_fn = 0;
        if (!fn) fn = spu_lookup(ctx->pc, J201_IMAGE);
        if (!fn) break;
        fn(ctx);
    }
    if (tm) tb1 = k_ticks();
    g_spu_trampoline_fn = tf0;
    ctx->host_depth--;
    t_kstop = 0; t_kbypass = 0;
    const int ended = t_kstopped || ctx->pc == J201_STOP;  /* (the lifted item did not end at 0x7830: reported as a call-state difference) */
    int reg = -1;
    for (int k = 0; k < 128 && reg < 0; k++)
        if (memcmp(&ctx->gpr[k], &t_kgnat[k], 16)) reg = k;           /* every register: the native leaves all 128 as the lifted code does */
    uint32_t first = 0, bytes = 0;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (!memcmp(ctx->ls + i, t_klsn + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++) if (ctx->ls[k] != t_klsn[k]) { if (!bytes) first = k; bytes++; }
    }
    const int cdiff = !ended || ctx->host_depth != hd0 || ctx->image_id != img0 || ctx->int_enable != ie0;
    st->cmp++;
    __atomic_fetch_add(&s_gcmp, 1, __ATOMIC_RELAXED);
    if (reg >= 0) st->bad_reg++;
    if (bytes) st->bad_ls++;
    if (cdiff) st->bad_ctx++;
    if (reg >= 0 || bytes || cdiff) {
        __atomic_fetch_add(&s_gbad, 1, __ATOMIC_RELAXED);
        const unsigned long long nb = ++st->bad_all;
        if (nb <= 12)
            fprintf(stderr, "[j201k] check DIFFER (item) #%llu: register r%d; %u local-store bytes differ (first at 0x%05X: lifted %02X native %02X); call state %s\n",
                    nb, reg, bytes, first, bytes ? ctx->ls[first] : 0, bytes ? t_klsn[first] : 0, cdiff ? "differs" : "same");
    }
    if (tm) {
        memcpy(t_kgl, ctx->gpr, sizeof(u128) * 128);       /* the lifted result: put back after the second native run */
        memcpy(t_kll, ls, SPU_LS_SIZE);
        memcpy(ctx->gpr, t_kgin, sizeof(u128) * 128);
        memcpy(ls, t_kls, SPU_LS_SIZE);
        const unsigned long long tc0 = k_ticks();
        (void)k201_item(ctx);
        const unsigned long long tc1 = k_ticks();
        memcpy(ctx->gpr, t_kgl, sizeof(u128) * 128);
        memcpy(ls, t_kll, SPU_LS_SIZE);
        st->t_n++; st->t_nc += ta1 - ta0; st->t_l += tb1 - tb0; st->t_nw += tc1 - tc0;
    }
    return 1;
}

static int j201k_entry(spu_context* ctx)
{
    if (t_kbypass) { s_kst.declined[KD_BYPASS]++; return 0; }
    if (__builtin_expect(__atomic_load_n(&s_kmode, __ATOMIC_ACQUIRE) < 0, 0)) {
        const int m = s_kreg_mode;                         /* (the mode the registration saw: 0 when a registration failed) */
        int unset = -1;
        if (__atomic_compare_exchange_n(&s_kmode, &unset, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            fprintf(stderr, "[j201k] native effect item (image %d, 0x%X -> 0x%X): %s\n", J201_IMAGE, J201_ITEM, J201_STOP,
                    m == 3 ? "on, and every 64th item a check run against the lifted code with timing" : m == 2 ? "check run against the lifted code" : m ? "on" : "off");
    }
    if (!s_kmode) return 0;
    const unsigned long long n = ++s_kst.calls;
    ktick(n);
    __atomic_fetch_add(&g_kcalls, 1, __ATOMIC_RELAXED);
    if (!k_fpcr_ok()) { s_kst.declined[KD_FPCR]++; __atomic_fetch_add(&g_kfpcr, 1, __ATOMIC_RELAXED); return 0; }
    if (s_kmode == 2 || (s_kmode == 3 && (n % J201_K_SAMPLE) == 0)) {
        const int r = j201k_check(ctx);
        if (r) { s_kst.native++; __atomic_fetch_add(&g_knative, 1, __ATOMIC_RELAXED); }
        return r;
    }
    const int r = k201_item(ctx);
    if (r) { s_kst.native++; __atomic_fetch_add(&g_knative, 1, __ATOMIC_RELAXED); }
    return r;
}

/* the hook at 0x7830: armed only while a check run's lifted item runs (it ends it there, as a return); otherwise it declines at once */
static int j201k_stop(spu_context* ctx)
{
    (void)ctx;
    if (t_kstop) t_kstopped = 1;
    return t_kstop;
}

__attribute__((destructor)) static void j201k_exit(void)
{
    if (s_kmode >= 2)
        fprintf(stderr, "[j201k] check run totals (all SPU threads): %llu items compared against the lifted code, %llu differ\n", s_gcmp, s_gbad);
    if (s_kmode >= 0 && (s_kmode >= 2 || getenv("PS3_JOBREPLAY") || getenv("PS3_NATIVE_J201_K_STATS")) && g_kcalls)
        fprintf(stderr, "[j201k] totals (all threads) effect item 0x7840: calls %llu, native %llu, declined %llu (fpcr %llu, entry assumptions, bails or the re-entry of a check run %llu)\n",
                g_kcalls, g_knative, g_kcalls - g_knative, g_kfpcr, g_kcalls - g_knative - g_kfpcr);
}

/* The hooks are registered from this constructor, after hz_entry.c has applied env.txt (its constructor 102 runs first), so PS3_NATIVE_J201_K is known here:
 *   - the item hook 0x7840 only when the mode is not 0, the stop hook 0x7830 ONLY in mode 2 (the table of natives has 64 slots, SPU_NATIVE_MAX);
 *   - the stop hook goes first: a check run needs it, and without it the lifted item would run on past 0x7830 to the end of the job. Every registration is
 *     checked; when one of mine fails the item native is off altogether (neither hook does anything: the item hook is not registered, a registered stop hook
 *     declines) and one line says so. The sort's registration is checked too (the engine has said "REGISTRATION DROPPED" already). */
__attribute__((constructor)) static void j201_register(void)
{
    if (spu_native_register(J201_IMAGE, J201_SORT, j201_entry))
        fprintf(stderr, "[j201] the sort native could not be registered (native table full?): it is off\n");
    const char* e = getenv("PS3_NATIVE_J201_K");
    int m = e && e[0] ? (e[0] == '3' ? 3 : e[0] == '2' ? 2 : e[0] != '0') : J201_K_DEFAULT;
    if (m >= 2 && spu_native_register(J201_IMAGE, J201_STOP, j201k_stop)) m = -1;
    if (m > 0 && spu_native_register(J201_IMAGE, J201_ITEM, j201k_entry)) m = -1;
    if (m < 0) {
        fprintf(stderr, "[j201k] a hook of the effect item native could not be registered (native table full?): the effect item native is OFF\n");
        m = 0;
    }
    s_kreg_mode = m;
}
