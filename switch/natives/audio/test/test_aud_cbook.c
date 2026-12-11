/* test_aud_cbook.c -- replay test of switch/natives/audio/aud_cbook_native.c (the codebook builder's tree walk, chunks 0xC24 / 0xBD0, and marker loop, chunks
 * 0xDF8 / 0xDD4, of relocmod_008ff380) against the lifted chunks, through the engine's own dispatch code (real_dispatch.h: lines of spu_channels.c, cut out
 * verbatim; the native registered by its own constructor; the module resident in a context slot as a GET leaves it; the standalone chunk found by
 * spu_lifted_lookup, which sets code_base; the lifted run stops where the loop hands over to the next chunk, 0xC88 / 0xAF4). The reference run is the same
 * dispatch with the native table switched off.
 *
 * Compared after a run: the whole 256 KB store; pc and code_base; word 0 of the registers the native promises (walk r5 r10 r85, marker loop r5 r6); and every
 * register the loop does not assign, all four words (the native must not touch them). The registers the loops assign and the native does not produce (the
 * dead temporaries: chunklanes.py proves nothing after the loop reads them) are not compared; run_test_cbook.sh runs the proof too.
 * Cases: trees of 1..40 nodes with empty and non-empty child words and children past the node count (the allocation branch), a start node that is negative or
 * past the node count, codewords of 1..40 bits (bits past 31 read as 0), the tree at the end of the store (addresses wrap), a tree overlapping the bytes of the
 * module's own code image, a nonzero r13; marker chains of 1..33 passes that end by the mismatch or by the counter, the array at the end of the store.
 * Declines (misaligned base / pointer, bit count 0 or > 64, marker counter > 32) are checked on the hook directly: the lifted loop would run ~2^32 passes.
 *   test_aud_cbook <cases> <seed> [mode]   mode 0 = replay + declines + negative controls; 1 = the native's check run (PS3_NATIVE_AUD_CBOOK=2); 2 = benchmark */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "aud_cbook_native.c"
#include "real_dispatch.h"

void relocmod_008ff380_spu_recomp_register(void);
extern int g_h_stop;
#define RD_LSA 0x10000u
#define RD_SPAN 0x4A80u
#define SET_NATIVE(m) rd_native_enable(m)

static uint64_t rs = 88172645463325252ull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }
static uint32_t rr(uint32_t lo, uint32_t hi) { return lo + rnd() % (hi - lo + 1); }
static int chance(int percent) { return (int)(rnd() % 100) < percent; }
static void put32(uint8_t* ls, uint32_t a, uint32_t v) { a &= SPU_LS_MASK & ~3u; v = __builtin_bswap32(v); memcpy(ls + a, &v, 4); }

enum { W_REGS = 3 };
static const int k_entry[K_N] = { CB_WALK, CB_MARK };
static const uint32_t k_promised[K_N][W_REGS] = { { 5, 10, 85 }, { 5, 6, 5 } };
/* the registers each loop assigns (the chunks' own text): everything else must be untouched */
static const int k_assigned_walk[] = { 5, 7, 9, 10, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 49, 50, 51, 52, 54, 55, 56, 57, 58, 59, 85 };
static const int k_assigned_mark[] = { 3, 5, 6, 7, 8, 12, 13, 14, 15, 16, 17, 18, 19, 86 };

static struct { int kind, style, n; uint32_t base, r5, r10, r12, r85, r86; } g_case;

static void random_regs(spu_context* ctx)
{
    for (int i = 0; i < 128; i++)
        for (int k = 0; k < 4; k++) ctx->gpr[i]._u32[k] = chance(25) ? (chance(50) ? 0u : rnd() | 0x80000000u) : rnd();
}

static void make_walk(spu_context* ctx)
{
    uint8_t* ls = ctx->ls_store;
    const int style = (int)(rnd() % 5);                                /* 0 plain, 1 tree at the end of the store, 2 over the module's code image, 3 negative start node, 4 long codewords */
    const uint32_t cnt = chance(8) ? 1 : rr(2, 40);
    uint32_t base = (rr(0x20000, 0x30000) & ~3u);
    if (style == 1) base = SPU_LS_SIZE - 4u * rr(0, 40);
    if (style == 2) base = RD_LSA + (rr(0, 0x4000) & ~3u);
    const uint32_t n = style == 4 ? rr(20, 64) : chance(10) ? 1 : rr(1, 40);
    random_regs(ctx);
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 4) put32(ls, i, chance(50) ? rnd() : chance(50) ? 0u : rr(0, 50));
    for (uint32_t k = 0; k < 2 * (cnt + 6); k++) {                      /* the child words: empty, a node in use, a node not allocated yet */
        const uint32_t v = chance(55) ? 0u : chance(75) ? rr(0, cnt) : rr(0, cnt + 3);
        put32(ls, base + 4u * k, chance(2) ? rnd() : v);
    }
    uint32_t r5 = chance(70) ? 0u : rr(0, cnt + 3);
    if (style == 3) r5 = 0xFFFFFFF0u + rr(0, 15);
    uint32_t r85 = chance(85) ? cnt : rr(0, cnt + 3);
    if (chance(3)) r85 = 0x80000000u + rr(0, 3);
    const uint32_t r10 = chance(80) ? 1u : rnd();
    ctx->gpr[80]._u32[0] = base;  ctx->gpr[5]._u32[0] = r5; ctx->gpr[85]._u32[0] = r85;
    ctx->gpr[10]._u32[0] = r10;   ctx->gpr[12]._u32[0] = r10 + n;
    ctx->gpr[86]._u32[0] = chance(10) ? 0u : chance(5) ? 0xFFFFFFFFu : rnd();
    ctx->gpr[13]._u32[0] = chance(85) ? 0u : rnd();
    ctx->code_base = RD_LSA; ctx->gpr[0]._u32[0] = RD_LSA + 0x5C0u; ctx->host_depth = 1;
    rd_kernel_ids(ctx, 100, 0);
    rd_make_resident(ctx, rd_pick_slot(rnd()), 315, RD_LSA, RD_SPAN, 0x8FF380u);
    g_case.kind = K_WALK; g_case.style = style; g_case.n = (int)n; g_case.base = base; g_case.r5 = r5; g_case.r10 = r10; g_case.r12 = r10 + n; g_case.r85 = r85; g_case.r86 = ctx->gpr[86]._u32[0];
}

static void make_mark(spu_context* ctx)
{
    uint8_t* ls = ctx->ls_store;
    const int style = (int)(rnd() % 3);                                /* 0 plain, 1 the array at the end of the store (the pointer wraps), 2 over the module's code image */
    random_regs(ctx);
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 4) put32(ls, i, chance(50) ? rnd() : 0u);
    uint32_t r5 = chance(40) ? 1u : rr(0, 32);
    const uint32_t passes_to_end = 33u - r5;
    uint32_t p = chance(30) ? rr(1, passes_to_end) : rr(1, 12);       /* how many chain links hold before the first mismatch */
    uint32_t r6 = (rr(0x30000, 0x3F000) & ~3u);
    if (style == 1) r6 = SPU_LS_SIZE - 4u * rr(0, 34);
    if (style == 2) r6 = RD_LSA + (rr(0, 0x4000) & ~3u);
    const uint32_t head = p >= 31 ? 0u : (0x7FFFFFFFu >> p);            /* room for p left shifts, so that the chain can hold */
    uint32_t prev = chance(85) ? (rnd() & head) : rnd();
    const uint32_t r8 = prev;
    /* word at r6 + 4 * (k + 1) is the marker the pass k compares: its >> 1 must equal the previous marker for the chain to hold */
    uint32_t cur = prev;
    for (uint32_t k = 0; k < 36; k++) {
        const uint32_t w = (k < p) ? ((cur << 1) | (rnd() & 1u)) : rnd();
        put32(ls, r6 + 4u * (k + 1), w);
        cur = w;
    }
    ctx->gpr[5]._u32[0] = r5; ctx->gpr[6]._u32[0] = r6; ctx->gpr[8]._u32[0] = r8;
    ctx->gpr[7]._u32[0] = chance(10) ? 0u : chance(10) ? 0x80000000u : rnd();
    ctx->code_base = RD_LSA; ctx->gpr[0]._u32[0] = RD_LSA + 0x5C0u; ctx->host_depth = 1;
    rd_kernel_ids(ctx, 100, 0);
    rd_make_resident(ctx, rd_pick_slot(rnd()), 315, RD_LSA, RD_SPAN, 0x8FF380u);
    g_case.kind = K_MARK; g_case.style = style; g_case.n = (int)p; g_case.base = r6; g_case.r5 = r5; g_case.r10 = 0; g_case.r12 = 0; g_case.r85 = 0; g_case.r86 = 0;
}

static void make_state(spu_context* ctx, int kind)
{
    memset(ctx, 0, sizeof *ctx);
    if (kind == K_WALK) make_walk(ctx); else make_mark(ctx);
}

static int run(spu_context* c, int native, int kind)
{
    SET_NATIVE(native); g_h_stop = 1; c->tramp_fn = 0;
    const unsigned ran = rd_native_ran();
    spu_lifted_fn f = rd_dispatch(c, RD_LSA + (uint32_t)k_entry[kind]);
    if (!f) { fprintf(stderr, "REAL_DISPATCH: spu_lifted_lookup found no function for pc 0x%X\n", RD_LSA + (uint32_t)k_entry[kind]); abort(); }
    if (c->code_base != RD_LSA) { fprintf(stderr, "REAL_DISPATCH: code_base 0x%X after dispatch\n", c->code_base); abort(); }
    f(c);
    return (int)(rd_native_ran() - ran);
}

/* 1 when a and b agree on everything the native promises */
static int same_result(const spu_context* a, const spu_context* b, int kind, int* reg, int with_pc)
{
    const int* asg = kind == K_WALK ? k_assigned_walk : k_assigned_mark;
    const int nasg = kind == K_WALK ? (int)(sizeof k_assigned_walk / sizeof *k_assigned_walk) : (int)(sizeof k_assigned_mark / sizeof *k_assigned_mark);
    for (int r = 0; r < 128; r++) {
        int assigned = 0;
        for (int i = 0; i < nasg; i++) assigned |= asg[i] == r;
        if (!assigned && memcmp(&a->gpr[r], &b->gpr[r], 16)) { *reg = r; return 0; }
    }
    for (int i = 0; i < W_REGS; i++)
        if (a->gpr[k_promised[kind][i]]._u32[0] != b->gpr[k_promised[kind][i]]._u32[0]) { *reg = (int)k_promised[kind][i]; return 0; }
    if (memcmp(a->ls_store, b->ls_store, SPU_LS_SIZE)) { *reg = -2; return 0; }
    if (with_pc && (a->pc != b->pc || a->code_base != b->code_base)) { *reg = -3; return 0; }
    return 1;
}

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

static void bench(unsigned long reps)
{
    spu_context* master = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    spu_context* work = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    static const unsigned lens[] = { 6, 12, 32 };
    for (int kind = 0; kind < 2; kind++)
        for (unsigned q = 0; q < 3; q++) {
            make_state(master, kind);
            uint8_t* ls = master->ls_store;
            if (kind == K_WALK) {                                      /* a full-height tree: every pass takes the existing-node branch or allocates, as a real codebook does */
                memset(ls, 0, SPU_LS_SIZE);
                const uint32_t base = 0x20000;
                master->gpr[80]._u32[0] = base; master->gpr[5]._u32[0] = 0; master->gpr[85]._u32[0] = 1; master->gpr[10]._u32[0] = 1; master->gpr[12]._u32[0] = 1 + lens[q];
                master->gpr[86]._u32[0] = 0x5A5A5A5Au; master->gpr[13]._u32[0] = 0;
            } else {
                const unsigned n = lens[q] > 32 ? 32 : lens[q];
                memset(ls, 0, SPU_LS_SIZE);
                master->gpr[5]._u32[0] = 33u - n; master->gpr[6]._u32[0] = 0x30000; master->gpr[7]._u32[0] = 1; master->gpr[8]._u32[0] = 0x100;
                uint32_t cur = 0x100;
                for (unsigned k = 0; k < 36; k++) { cur = cur << 1; put32(ls, 0x30000 + 4u * (k + 1), cur); }
            }
            double best[2] = { 1e30, 1e30 };
            for (int mode = 0; mode < 2; mode++)
                for (unsigned long r = 0; r < reps; r++) {
                    memcpy(work, master, sizeof *work);
                    SET_NATIVE(mode); g_h_stop = 1; work->tramp_fn = 0;
                    spu_lifted_fn f = rd_dispatch(work, RD_LSA + (uint32_t)k_entry[kind]);
                    const uint64_t t0 = now_ns();
                    f(work);
                    const double d = (double)(now_ns() - t0);
                    if (d < best[mode]) best[mode] = d;
                }
            printf("%s, %2u passes: lifted best %7.0f ns (%.1f ns/pass) | native best %6.0f ns (%.1f ns/pass) | %.1fx\n", kind ? "marker loop" : "tree walk  ", lens[q], best[0], best[0] / lens[q], best[1],
                   best[1] / lens[q], best[0] / best[1]);
        }
}

/* the hook declines, before it changes anything, what the lifted loop would run for ~2^32 passes or would do at a byte offset: checked on the hook directly */
static int decline_checks(spu_context* ctx)
{
    int bad = 0;
    struct { int kind; int reg; uint32_t val; int reg2; uint32_t val2; } t[] = {
        { K_WALK, 80, 0x20001, 0, 0 }, { K_WALK, 80, 0x20002, 0, 0 }, { K_WALK, 80, 0x20003, 0, 0 },
        { K_WALK, 12, 1, 10, 1 },                                       /* r12 - r10 = 0 */
        { K_WALK, 12, 66, 10, 1 },                                      /* 65 bits */
        { K_MARK, 6, 0x30001, 0, 0 }, { K_MARK, 6, 0x30002, 0, 0 }, { K_MARK, 6, 0x30003, 0, 0 },
        { K_MARK, 5, 33, 0, 0 }, { K_MARK, 5, 0xFFFFFFFFu, 0, 0 },
    };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
        make_state(ctx, t[i].kind);
        ctx->gpr[t[i].reg]._u32[0] = t[i].val;
        if (t[i].reg2) ctx->gpr[t[i].reg2]._u32[0] = t[i].val2;
        spu_context* copy = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
        memcpy(copy, ctx, sizeof *ctx);
        SET_NATIVE(1);
        const int taken = t[i].kind == K_WALK ? aud_cbook_walk_hook(ctx) : aud_cbook_mark_hook(ctx);
        if (taken || memcmp(copy, ctx, sizeof *ctx)) { fprintf(stderr, "DECLINE CHECK FAILED #%u: hook %s, state %s\n", i, taken ? "took it" : "declined", memcmp(copy, ctx, sizeof *ctx) ? "changed" : "unchanged"); bad++; }
        free(copy);
    }
    printf("decline checks: %u cases, FAILED %d\n", (unsigned)(sizeof t / sizeof *t), bad);
    return bad;
}

static int negative_controls(spu_context* orig, spu_context* ref, spu_context* t, unsigned want)
{
    unsigned done = 0, bad = 0;
    for (unsigned guard = 0; done < want && guard < want * 60; guard++) {
        const int kind = (int)(done & 1);
        make_state(orig, kind);
        memcpy(ref, orig, sizeof *orig); memcpy(t, orig, sizeof *orig);
        if (!run(t, 1, kind)) continue;
        done++;
        run(ref, 0, kind);
        for (int v = 0; v < 3; v++) {
            memcpy(t, orig, sizeof *orig);
            SET_NATIVE(1); t->tramp_fn = 0; g_h_stop = 1;
            const unsigned ran0 = rd_native_ran(), miss0 = rd_native_misses((uint32_t)k_entry[kind]);
            spu_lifted_fn f = rd_dispatch(t, RD_LSA + (uint32_t)k_entry[kind]);
            rd_break(t, v, 315);
            f(t);
            int reg = 0;
            const int same = same_result(t, ref, kind, &reg, v != 0);
            if (rd_native_ran() != ran0 || rd_native_misses((uint32_t)k_entry[kind]) == miss0 || !same) {
                if (bad++ < 5) fprintf(stderr, "NEGATIVE CONTROL FAILED (%s, %s): native ran %u, misses +%u, result %s\n", kind ? "marker loop" : "tree walk", rd_break_name[v],
                                       rd_native_ran() - ran0, rd_native_misses((uint32_t)k_entry[kind]) - miss0, same ? "same" : "differs from the lifted one");
            }
        }
    }
    printf("negative controls (real matcher, broken image match): %u cases x 3 breaks, FAILED %u\n", done, bad);
    return bad != 0 || done < want / 2;
}

int main(int argc, char** argv)
{
    const unsigned long cases = argc > 1 ? strtoul(argv[1], 0, 0) : 10000;
    rs ^= (argc > 2 ? strtoull(argv[2], 0, 0) : 1) * 0x9E3779B97F4A7C15ull;
    const int mode = argc > 3 ? atoi(argv[3]) : 0;
    setenv("PS3_NATIVE_AUD_CBOOK", mode == 1 ? "2" : "1", 1);        /* the mode is read from the environment by the native itself */
    rd_register_module(315, relocmod_008ff380_spu_recomp_register);   /* relocmods_register.c */
    if (s_native_n != 4 || s_native[0].addr != CB_WALK || s_native[1].addr != CB_WALK_EXIT || s_native[2].addr != CB_MARK || s_native[3].addr != CB_MARK_EXIT) {
        fprintf(stderr, "REGISTRATION: the native's constructor left %d table entries (want 4)\n", s_native_n);
        return 2;
    }
    rd_native_enable(1);
    if (mode == 2) { bench(cases); return 0; }
    spu_context* a = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    spu_context* b = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    unsigned long taken[K_N] = { 0, 0 }, declined[K_N] = { 0, 0 }, bad = 0, by_style[2][5] = { { 0 } };
    unsigned long long passes_seen[K_N] = { 0, 0 };
    for (unsigned long c = 0; c < cases; c++) {
        const int kind = (int)(c & 1);
        make_state(a, kind);
        memcpy(b, a, sizeof *a);
        const unsigned long long cb = s_st[kind].bad, pb = s_st[kind].passes;
        run(a, 0, kind);
        const int h = run(b, 1, kind);
        if (h || mode == 1) { taken[kind]++; by_style[kind][g_case.style]++; passes_seen[kind] += s_st[kind].passes - pb; } else declined[kind]++;
        int reg = 0;
        if (!same_result(a, b, kind, &reg, 1) || s_st[kind].bad != cb) {
            if (bad++ < 6) {
                fprintf(stderr, "case %lu DIFFER: %s reg %d, hook %d, check-bad %llu  n %d style %d base %X r5 %X r10 %X r12 %X r85 %X r86 %X\n", c, kind ? "marker loop" : "tree walk", reg, h,
                        s_st[kind].bad - cb, g_case.n, g_case.style, g_case.base, g_case.r5, g_case.r10, g_case.r12, g_case.r85, g_case.r86);
                if (reg >= 0) fprintf(stderr, "   r%d lifted %08X %08X %08X %08X native %08X %08X %08X %08X\n", reg, a->gpr[reg]._u32[0], a->gpr[reg]._u32[1], a->gpr[reg]._u32[2], a->gpr[reg]._u32[3],
                                      b->gpr[reg]._u32[0], b->gpr[reg]._u32[1], b->gpr[reg]._u32[2], b->gpr[reg]._u32[3]);
                int shown = 0;
                for (uint32_t i = 0; reg == -2 && i < SPU_LS_SIZE && shown < 6; i++)
                    if (a->ls_store[i] != b->ls_store[i]) { fprintf(stderr, "   ls[%05X] lifted %02X native %02X\n", i, a->ls_store[i], b->ls_store[i]); shown++; }
            }
        }
    }
    printf("cases %lu: native took %lu (walk) + %lu (marker), declined %lu + %lu, DIFFER %lu\n", cases, taken[0], taken[1], declined[0], declined[1], bad);
    printf("taken by style: walk %lu %lu %lu %lu %lu | marker %lu %lu %lu; passes natively %llu + %llu\n", by_style[0][0], by_style[0][1], by_style[0][2], by_style[0][3], by_style[0][4],
           by_style[1][0], by_style[1][1], by_style[1][2], passes_seen[0], passes_seen[1]);
    for (int k = 0; k < K_N; k++)
        printf("%s stats: calls %llu native %llu passes %llu; declines: alignment %llu count %llu%s", k ? "marker" : "walk", s_st[k].calls, s_st[k].native, s_st[k].passes, s_st[k].declined[DECL_ALIGN],
               s_st[k].declined[DECL_COUNT], k ? "\n" : "; ");
    if (mode == 1) printf("check: compared %llu + %llu, differ %llu + %llu\n", s_st[0].cmp, s_st[1].cmp, s_st[0].bad, s_st[1].bad);
    printf("real dispatch: native table entries %d, misses %u + %u\n", s_native_n, rd_native_misses(CB_WALK), rd_native_misses(CB_MARK));
    if (mode == 0) {
        if (taken[0] == 0 || taken[1] == 0) { fprintf(stderr, "REAL_DISPATCH: a native never ran (taken %lu / %lu)\n", taken[0], taken[1]); bad++; }
        const unsigned long long own = s_st[0].native + s_st[1].native;
        if (rd_native_ran() != own) { fprintf(stderr, "REAL_DISPATCH: g_spu_native_ran %u, the natives' own count %llu\n", rd_native_ran(), own); bad++; }
        printf("g_spu_native_ran %u == natives' own %llu\n", rd_native_ran(), own);
    } else if (!g_aud_cbook_check || s_st[0].cmp == 0 || s_st[1].cmp == 0) { fprintf(stderr, "check run: g_aud_cbook_check %d, compared %llu + %llu\n", g_aud_cbook_check, s_st[0].cmp, s_st[1].cmp); bad++; }
    if (mode == 0) {
        bad += (unsigned long)decline_checks(a);
        if (negative_controls(a, b, (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull), 300)) bad++;
    }
    printf("%s\n", bad ? "RESULT: FAIL" : "RESULT: PASS");
    return bad ? 1 : 0;
}
