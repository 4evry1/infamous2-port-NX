/* edge223_rest.inc -- the glue of the generated natives of the Edge Geometry job's lifted remainder (image 223, jobmod_d0d15ec83992_ea2a0).
 * Included by edge223_native.c (and by the host tests). What the natives are, what they replace and why they are exact: the comment at the head
 * of every edge223_rest_k_<addr>.inc (written by edge223_rest/gen223k.py from the lifted function and its callees), and edge223_rest/README.md.
 * This file is their gate:
 *     PS3_NATIVE_EDGE_REST     1 on (default), 0 off (the lifted functions run), 2 a check run: for the functions that have no channel access the
 *                              native runs on the real context, the context and the local store are put back, the lifted function runs for real (its
 *                              result stays), and r0, r1, r3, r80..r127, the whole local store and pc are compared (one line a SPU thread every 10 s,
 *                              a total at exit); a function that touches a channel runs lifted in a check run (it cannot be run twice)
 *     PS3_NATIVE_EDGE_REST_FN  hex mask of the functions (bit n = the n-th function of EDGE_REST_FNS; default all), for an on-device A/B
 *     PS3_NATIVE_EDGE=0        turns every Edge native off, this one too
 * A call that does not meet an assumption is declined before anything is written and the lifted function runs: FPCR not round-toward-zero +
 * flush-to-zero, an entry assumption of the generated code (a base register not quadword aligned; for a native generated with the pool folds also a
 * stored-to base that could reach the constant pool, and the pool not holding what it held in every recording). */
#ifndef EDGE223_REST_INC
#define EDGE223_REST_INC
#include <time.h>

#ifndef EDGE_REST_DEFAULT
#define EDGE_REST_DEFAULT 1
#endif
#include "edge223_rest_tab.inc"      /* EDGE_REST_FNS(X): X(<addr hex>, <1 when the function has no channel access>) per function */

enum {
#define X(a, p) K_ID_##a,
    EDGE_REST_FNS(X)
#undef X
    K_N
};
static const struct { uint32_t addr; const char* name; int pure; } k_info[K_N] = {
#define X(a, p) { 0x##a##u, "0x" #a, p },
    EDGE_REST_FNS(X)
#undef X
};
#define X(a, p) extern void jobmod_d0d15ec83992_ea2a0_spu_func_0000##a(spu_context* ctx);
EDGE_REST_FNS(X)
#undef X
static const uint64_t k_match[K_N] = {     /* the volatile registers (< r64) each native matches besides r0 r1 r3 r80..r127: a check run compares them too */
#define X(a, m) m,
    EDGE_REST_MATCHED(X)
#undef X
};
#ifdef K_POISON_RET
/* A test build (host job replay): after a native has run, every register the lifted function may write that the native does not match (r2 .. r79 but r3) is overwritten with a
 * pattern. Nothing may read them after the call (the call-site proof, gen/callsites.py): a recorded job that does shows as a failed replay. */
static const uint64_t k_mw[K_N][2] = {
#define X(a, lo, hi) { lo, hi },
    EDGE_REST_MAYWRITE(X)
#undef X
};
static void k_poison(spu_context* ctx, int id)
{
    for (int r = 2; r < 80; r++) {
        if (r == 3) continue;                              /* the result */
        if (((k_mw[id][r >> 6] >> (r & 63)) & 1) && !(r < 64 && ((k_match[id] >> r) & 1))) memset(&ctx->gpr[r], 0xA5, 16);
    }
#ifdef K_POISON_RET_CTRL
    memset(&ctx->gpr[84], 0xA5, 16);                       /* the control: r84 is a callee-saved register the driver reads after the call (0x6138): the replay must fail */
#endif
}
#endif

static unsigned char __attribute__((unused)) k_spec_fail[256];   /* the speculative float runs' failure counts (kept apart from the module's spu_spec_fail) */
enum { KD_BYPASS = 0, KD_FPCR, KD_PRE, KD_N };             /* declines: re-entered by a check run; FPCR not round-toward-zero + flush-to-zero; an entry assumption */
typedef struct { unsigned long long calls, native, declined[KD_N], cmp, bad_reg, bad_ls, bad_all; } KStat;
static _Thread_local KStat s_kst[K_N];
#define K_PRE_FAIL(id) (s_kst[(id)].declined[KD_PRE]++)
static int s_kmode = -1;                                   /* PS3_NATIVE_EDGE_REST */
static unsigned long long s_kfn = ~0ull;                   /* PS3_NATIVE_EDGE_REST_FN */
static _Thread_local unsigned long long s_knext_ns;
static _Thread_local int t_kbypass;
static _Thread_local uint8_t* t_kls;                       /* the check run's copies of the store: two a thread (kept for the thread's life: check runs only) */
static _Thread_local uint8_t* t_knat;
static unsigned long long k_now_ns(void)
{
    struct timespec t;
#if defined(_WIN32)
    timespec_get(&t, TIME_UTC);
#else
    clock_gettime(CLOCK_MONOTONIC, &t);
#endif
    return (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec;
}
static inline int k_fpcr_ok(void)
{
#if SPU_A64_FPCR
    return (spu__fpcr_get() & SPU_FPCR_RZFZ) == SPU_FPCR_RZFZ;     /* what the lifted float code and the generated natives both assume */
#else
    return 1;
#endif
}
#define K_PRECONDITIONS(R) do { } while (0)
/* The constant quadwords of the job's data area (edge223_rest/pool223.py: read at constant addresses by the lifted code, identical in the start
 * state of every recording; no store of the module goes there). The generated code folds shufb on them into lane shuffles; a function declines a
 * call at the entry when the store does not hold what it folded, and keeps a flag that a store may have reached the area. */
static inline int K_POOL_OK(const spu_context* ctx, const uint32_t (*tab)[5], int n)
{
    for (int q = 0; q < n; q++) {
        const u128 v = spu_ls_read128(ctx, tab[q][0]);
        if (v._u32[0] != tab[q][1] || v._u32[1] != tab[q][2] || v._u32[2] != tab[q][3] || v._u32[3] != tab[q][4]) return 0;
    }
    return 1;
}
#define K_POOL_LO 0xE740
#define K_POOL_HI 0xF560
/* stores at (entry word 0 of a register) + lo..hi (quadwords, so hi + 16 is the end) stay inside the store and clear of the pool area */
static inline int K_RANGE_OK(uint32_t b, int lo, int hi)
{
    if (b >= 0x40000u) return 0;
    const int64_t a0 = (int64_t)b + lo, a1 = (int64_t)b + hi + 16;
    return a0 >= 0 && a1 <= 0x40000 && (a1 <= K_POOL_LO || a0 >= K_POOL_HI);
}
#include "edge223_rest_k_all.inc"                           /* the generated functions k_<addr> */

typedef struct { int (*native)(spu_context*); void (*lifted)(spu_context*); } KFn;
static const KFn k_fn[K_N] = {
#define X(a, p) { k_##a, jobmod_d0d15ec83992_ea2a0_spu_func_0000##a },
    EDGE_REST_FNS(X)
#undef X
};

static unsigned long long s_gcmp, s_gbad;                  /* the check run's totals over all threads, printed at exit */
/* calls and native runs of every function over all threads, printed at exit: one slot (its own cache lines) per SPU thread, written by that thread only, summed at exit.
 * (Until 2026-11-27 two atomic adds on shared counters ran at every call of every native: the SPURS workers hit the same cache line a few thousand times a second.) */
#define K_SLOTS 64
typedef struct { unsigned long long calls[K_N], nat[K_N]; } __attribute__((aligned(128))) KSlot;      /* (the alignment pads every slot to its own cache lines) */
static KSlot s_slot[K_SLOTS];
static int s_nslots;
static _Thread_local int t_slot = -1;
static inline int k_slot(void)
{
    if (__builtin_expect(t_slot < 0, 0)) { const int s = __atomic_fetch_add(&s_nslots, 1, __ATOMIC_RELAXED); t_slot = s < K_SLOTS ? s : K_SLOTS - 1; }
    return t_slot;
}
static void kstats(int id)
{
    const KStat* t = &s_kst[id];
    fprintf(stderr, "[edge-rest] (this SPU thread) %s: calls %llu, native %llu, declined %llu (bypass %llu, fpcr %llu, entry assumptions %llu)",
            k_info[id].name, t->calls, t->native, t->declined[KD_BYPASS] + t->declined[KD_FPCR] + t->declined[KD_PRE],
            t->declined[KD_BYPASS], t->declined[KD_FPCR], t->declined[KD_PRE]);
    if (s_kmode == 2) fprintf(stderr, ", compared %llu, differ %llu (registers %llu, local store %llu)", t->cmp, t->bad_all, t->bad_reg, t->bad_ls);
    fputc('\n', stderr);
}

static inline void ktick(unsigned long long n)
{
    if (n & 0xFF) return;                                  /* the clock is read every 256th call of a function */
    const unsigned long long now = k_now_ns();
    if (!s_knext_ns) { s_knext_ns = now + 10000000000ull; return; }
    if (now >= s_knext_ns) { s_knext_ns = now + 10000000000ull; for (int i = 0; i < K_N; i++) if (s_kst[i].calls) kstats(i); }
}

/* The check run: the native on the real context; when it took the call, its registers and store are kept, the context and the store are put
 * back, the lifted function runs for real (its result stays), and r0, r1, r3, r80..r127 and the whole store are compared. */
static int k_check(spu_context* ctx, int id)
{
    KStat* st = &s_kst[id];
    if (!t_kls) {
        uint8_t* b0 = (uint8_t*)malloc(SPU_LS_SIZE);
        uint8_t* b1 = (uint8_t*)malloc(SPU_LS_SIZE);
        if (!b0 || !b1) { free(b0); free(b1); return 0; }
        t_kls = b0; t_knat = b1;
    }
    u128 g_in[128], g_nat[128];
    memcpy(g_in, ctx->gpr, sizeof g_in);
    const uint32_t pc_in = ctx->pc, hd_in = ctx->host_depth;
    memcpy(t_kls, ctx->ls, SPU_LS_SIZE);
    const int took = k_fn[id].native(ctx);                 /* the native, on the real context */
    if (!took) return 0;                                   /* declined: nothing changed, the lifted function runs as it is */
    memcpy(g_nat, ctx->gpr, sizeof g_nat);
    memcpy(t_knat, ctx->ls, SPU_LS_SIZE);
    memcpy(ctx->gpr, g_in, sizeof g_in);                   /* the context back, then the lifted function for real */
    memcpy(ctx->ls, t_kls, SPU_LS_SIZE);
    ctx->pc = pc_in; ctx->host_depth = hd_in;
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t r0 = ctx->gpr[0]._u32[0];
    t_kbypass = 1;
    ctx->host_depth++; k_fn[id].lifted(ctx); spu_drain_call(ctx, r0); ctx->host_depth--;
    spu_img_restore(ctx, si);
    t_kbypass = 0;
    int reg = -1;
    for (int k = 0; k < 128 && reg < 0; k++)
        if ((k < 2 || k == 3 || k >= 80 || (k < 64 && ((k_match[id] >> k) & 1))) && memcmp(&ctx->gpr[k], &g_nat[k], 16)) reg = k;
    uint32_t first = 0, bytes = 0;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (!memcmp(ctx->ls + i, t_knat + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++) if (ctx->ls[k] != t_knat[k]) { if (!bytes) first = k; bytes++; }
    }
    st->cmp++;
    __atomic_fetch_add(&s_gcmp, 1, __ATOMIC_RELAXED);
    if (reg >= 0) st->bad_reg++;
    if (bytes) st->bad_ls++;
    if (reg >= 0 || bytes) {
        __atomic_fetch_add(&s_gbad, 1, __ATOMIC_RELAXED);
        const unsigned long long nb = ++st->bad_all;
        if (nb <= 12)
            fprintf(stderr, "[edge-rest] check DIFFER (%s) #%llu: register r%d; %u local-store bytes differ (first at 0x%05X: lifted %02X native %02X)\n",
                    k_info[id].name, nb, reg, bytes, first, bytes ? ctx->ls[first] : 0, bytes ? t_knat[first] : 0);
    }
    ctx->pc = ctx->gpr[0]._u32[0];
    return 1;
}

static int k_entry(spu_context* ctx, int id)
{
    if (t_kbypass) { s_kst[id].declined[KD_BYPASS]++; return 0; }
    if (__builtin_expect(__atomic_load_n(&s_kmode, __ATOMIC_ACQUIRE) < 0, 0)) {
        const char* e = getenv("PS3_NATIVE_EDGE_REST");
        const char* all = getenv("PS3_NATIVE_EDGE");
        int m = e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : EDGE_REST_DEFAULT;
        if (all && all[0] == '0') m = 0;
        const char* f = getenv("PS3_NATIVE_EDGE_REST_FN");
        if (f && f[0]) s_kfn = strtoull(f, NULL, 16);
        fprintf(stderr, "[edge-rest] native Edge Geometry remainder (image %d, %d functions; mask %llX):", EDGE_IMAGE, K_N, s_kfn & ((K_N >= 64) ? ~0ull : ((1ull << K_N) - 1)));
        for (int i = 0; i < K_N; i++) fprintf(stderr, " %s", k_info[i].name);
        fprintf(stderr, ": %s\n", m == 2 ? "check run against the lifted code" : m ? "on" : "off");
        __atomic_store_n(&s_kmode, m, __ATOMIC_RELEASE);
    }
    if (!s_kmode || !((s_kfn >> id) & 1ull)) return 0;
    const unsigned long long n = ++s_kst[id].calls;
    s_slot[k_slot()].calls[id]++;
    ktick(n);
    if (!k_fpcr_ok()) { s_kst[id].declined[KD_FPCR]++; return 0; }
    if (s_kmode == 2 && k_info[id].pure) {
        const int r = k_check(ctx, id);
        if (r) s_kst[id].native++;
        return r;
    }
    if (s_kmode == 2) return 0;                            /* a function with channel access is not run twice: lifted in a check run */
#ifdef EDGE223_TRACE_H
    const int trace = g_edge241_enabled && id == K_ID_5740;
    if (trace) edge241_begin();
#endif
    const int r = k_fn[id].native(ctx);
#ifdef EDGE223_TRACE_H
    if (trace) edge241_end();
#endif
    if (r) { s_kst[id].native++; s_slot[k_slot()].nat[id]++; }
#ifdef K_POISON_RET
    if (r) k_poison(ctx, id);
#endif
    return r;
}
#define X(a, p) static int k_entry_##a(spu_context* ctx) { return k_entry(ctx, K_ID_##a); }
EDGE_REST_FNS(X)
#undef X

__attribute__((destructor)) static void k_exit(void)
{
    if (s_kmode > 0) {
        const int ns = s_nslots < K_SLOTS ? s_nslots : K_SLOTS;
        for (int i = 0; i < K_N; i++) {
            unsigned long long calls = 0, nat = 0;
            for (int s = 0; s < ns; s++) { calls += s_slot[s].calls[i]; nat += s_slot[s].nat[i]; }
            if (calls) fprintf(stderr, "[edge-rest] totals (all SPU threads) %s: %llu calls, %llu native, %llu left to the lifted code\n", k_info[i].name, calls, nat, calls - nat);
        }
    }
    if (s_kmode == 2)
        fprintf(stderr, "[edge-rest] check run totals (all SPU threads): %llu calls compared against the lifted functions, %llu differ\n", s_gcmp, s_gbad);
}

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));
__attribute__((constructor)) static void edge_rest_register(void)
{
#define X(a, p) spu_native_register(EDGE_IMAGE, 0x##a##u, k_entry_##a);
    EDGE_REST_FNS(X)
#undef X
}
#endif /* EDGE223_REST_INC */
