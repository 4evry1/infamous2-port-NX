/* test_k.c -- the generated native of job 217's enemy kernel 0x46D0 (job217_native.c + job217_k_gen.inc) against the lifted function.
 *
 *   test_k cap <dir> <mutants per state> <seed> [maxfiles]   every <dir>/46D0_*.cap (an entry state captured from a job replay): the state
 *                                                       itself and <n> mutants of it (local-store lines the lifted function reads, words
 *                                                       changed: bit flips, special floats, perturbed floats, random words), native vs lifted
 *   test_k bench <dir> <passes> [maxfiles]               time of the lifted function and of the native over the captured states
 *   test_k check <dir> <maxfiles>                       the native's own check run (PS3_NATIVE_J217_K=2) through j217k_entry on the states
 *
 * Compared after each call: r0, r1, r3, r80..r127 (the ABI-visible registers), the whole 256 KB local store, pc. A native that declines must
 * have changed nothing at all (every register, the store). The reference is the lifted function closure of work/port-switch/spu with
 * no hook (mkref.py), compiled with a read log for the fuzzer. x86-64 AVX2, MXCSR round-to-zero + flush-to-zero as the Switch's FPCR. */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <immintrin.h>

#include "spu_context.h"
#include "spu_helpers.h"

/* the engine's registry is not linked: the native registers into a counter */
static int g_reg_n;
int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*)) { (void)image_id; (void)addr; (void)fn; g_reg_n++; return 0; }

extern void ref_000046D0(spu_context* ctx);
extern void ref_00006740(spu_context* ctx);
extern void ref_00009A78(spu_context* ctx);
void jobmod_a8878f357356_e58a0_spu_func_000046D0(spu_context* ctx) { ref_000046D0(ctx); }
void jobmod_a8878f357356_e58a0_spu_func_00006740(spu_context* ctx) { ref_00006740(ctx); }
void jobmod_a8878f357356_e58a0_spu_func_00009A78(spu_context* ctx) { ref_00009A78(ctx); }
uint32_t g_rl[16384];
int g_rl_n, g_rl_on;

#include "job217_native.c"

/* the kernel under test: KERNEL=46D0 (default) or 6740 in the environment */
static int (*g_nat)(spu_context*) = k_46D0;
static void (*g_ref)(spu_context*) = ref_000046D0;
static const char* g_pfx = "46D0_";
static int g_id = K_ID_46D0;

static uint64_t rs = 0x2545F4914F6CDD1Dull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

typedef struct { spu_context* c; uint32_t addr, n; } State;
static spu_context* alloc_ctx(void)
{
    spu_context* c = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    if (!c) { fprintf(stderr, "out of memory\n"); exit(2); }
    memset(c, 0, sizeof *c);
    return c;
}
static void copy_ctx(spu_context* d, const spu_context* s) { memcpy(d, s, sizeof *d); d->ls = d->ls_store; }

static int load_cap(const char* path, spu_context* c)
{
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    char mg[8]; uint32_t h[8];
    int ok = fread(mg, 1, 8, f) == 8 && !memcmp(mg, "J217CAP1", 8) && fread(h, 4, 8, f) == 8;
    if (ok) { memset(c, 0, sizeof *c); ok = fread(c->gpr, 16, 128, f) == 128 && fread(c->ls_store, 1, SPU_LS_SIZE, f) == SPU_LS_SIZE; }
    fclose(f);
    if (!ok) return 0;
    c->ls = c->ls_store;
    c->image_id = (int)h[1]; c->resident_ovl = (int)h[2]; c->pc = h[3]; c->host_depth = h[4]; c->int_enable = (int)h[5];
    return 1;
}

static int cmp_str(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }
static char** list_caps(const char* dir, int* n, int maxn)
{
    char** v = NULL; int cnt = 0, cap = 0;
    DIR* d = opendir(dir);
    if (!d) { fprintf(stderr, "cannot open %s\n", dir); exit(2); }
    struct dirent* e;
    while ((e = readdir(d))) {
        if (!strstr(e->d_name, g_pfx) || !strstr(e->d_name, ".cap")) continue;
        if (cnt == cap) { cap = cap ? cap * 2 : 64; v = (char**)realloc(v, cap * sizeof(char*)); }
        char* p = (char*)malloc(strlen(dir) + strlen(e->d_name) + 2);
        sprintf(p, "%s/%s", dir, e->d_name);
        v[cnt++] = p;
    }
    closedir(d);
    qsort(v, cnt, sizeof(char*), cmp_str);
    if (maxn > 0 && cnt > maxn) cnt = maxn;
    *n = cnt;
    return v;
}

static int same_abi(const spu_context* a, const spu_context* b, int* reg, int* lsd, uint32_t* lsfirst)
{
    *reg = -1;
    for (int r = 0; r < 128 && *reg < 0; r++) if ((r < 2 || r == 3 || r >= 80) && memcmp(&a->gpr[r], &b->gpr[r], 16)) *reg = r;
    *lsd = 0; *lsfirst = 0;
    if (memcmp(a->ls_store, b->ls_store, SPU_LS_SIZE)) {
        *lsd = 1;
        for (uint32_t i = 0; i < SPU_LS_SIZE; i++) if (a->ls_store[i] != b->ls_store[i]) { *lsfirst = i; break; }
    }
    return *reg < 0 && !*lsd && a->pc == b->pc;
}
static int unchanged(const spu_context* a, const spu_context* orig)
{
    return !memcmp(a->gpr, orig->gpr, sizeof a->gpr) && !memcmp(a->ls_store, orig->ls_store, SPU_LS_SIZE) && a->pc == orig->pc;
}

/* mutation of one word of the store */
static const uint32_t k_special[] = { 0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x00000001, 0x007FFFFF, 0x80000001, 0x7F7FFFFF, 0xFF7FFFFF,
                                      0x7F800000, 0xFF800000, 0x7FFFFFFF, 0xFFFFFFFF, 0x7E800000, 0x01000000, 0x5B800000, 0x40000000, 0x3F000000,
                                      0x3A360B60, 0x38D1B717, 0x0000FFFF, 0xFFFF0000, 0x00000010, 0x00000100 };
static uint32_t mutate_word(uint32_t w)
{
    switch (rnd() % 9) {
    case 0: return w ^ (1u << (rnd() & 31));
    case 1: return k_special[rnd() % (sizeof k_special / sizeof *k_special)];
    case 2: return w ^ (rnd() & 0xFFu);                                  /* a few low mantissa bits */
    case 3: return (w & 0x80000000u) | (((w >> 23) + (rnd() % 5) - 2) & 0xFFu) << 23 | (w & 0x7FFFFFu);     /* exponent a little off */
    case 4: return w + (rnd() % 17) - 8;
    case 5: return rnd() ^ (rnd() << 16);
    case 7: case 8: return 0x9BE0u + 16u * (rnd() % 5) - 16u + (rnd() & 12u);      /* an address at or next to the constant pool: a pointer that stores into it */
    default: return w ^ 0x80000000u;
    }
}
static void put_be32(spu_context* c, uint32_t a, uint32_t v) { c->ls[a] = v >> 24; c->ls[a + 1] = v >> 16; c->ls[a + 2] = v >> 8; c->ls[a + 3] = v; }
static uint32_t get_be32(const spu_context* c, uint32_t a) { return ((uint32_t)c->ls[a] << 24) | (c->ls[a + 1] << 16) | (c->ls[a + 2] << 8) | c->ls[a + 3]; }

typedef struct { unsigned long cases, took, declined, differ, decl_changed; unsigned long kinds[8]; } Tally;

static void run_one(const spu_context* orig, spu_context* a, spu_context* b, Tally* t, const char* tag, int kind)
{
    copy_ctx(a, orig); copy_ctx(b, orig);
    g_rl_on = 0;
    g_ref(b);
    b->pc = b->gpr[0]._u32[0];
    const int took = g_nat(a);
    t->cases++; t->kinds[kind & 7]++;
    if (!took) {
        t->declined++;
        if (!unchanged(a, orig)) { t->decl_changed++; if (t->decl_changed <= 5) fprintf(stderr, "%s: the native declined but changed the context\n", tag); }
        return;
    }
    t->took++;
    a->pc = a->gpr[0]._u32[0];
    int reg, lsd; uint32_t lf;
    if (!same_abi(a, b, &reg, &lsd, &lf)) {
        if (++t->differ <= 8) fprintf(stderr, "%s (kind %d): DIFFER: register r%d, local store %s (first byte 0x%05X: native %02X lifted %02X), pc %x/%x\n", tag, kind, reg,
                                       lsd ? "differs" : "same", lf, a->ls_store[lf], b->ls_store[lf], a->pc, b->pc);
    }
}

int main(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: test_k cap|bench|check <dir> ...\n"); return 2; }
    const char* mode = argv[1]; const char* dir = argv[2];
    { const char* kn = getenv("KERNEL"); if (kn && !strcmp(kn, "6740")) { g_nat = k_6740; g_ref = ref_00006740; g_pfx = "6740_"; g_id = K_ID_6740; } }
    _mm_setcsr(0xE040u | 0x1F80u);
    lcg_consts();
    rs ^= (argc > 4 ? strtoull(argv[4], 0, 0) : 1) * 0x9E3779B97F4A7C15ull;
    spu_context* orig = alloc_ctx(); spu_context* a = alloc_ctx(); spu_context* b = alloc_ctx();
    int nf; char** files = list_caps(dir, &nf, argc > 5 ? atoi(argv[5]) : 0);
    if (!nf) { fprintf(stderr, "no %s*.cap files in %s\n", g_pfx, dir); return 2; }
    if (!strcmp(mode, "cap")) {
        const unsigned nmut = argc > 3 ? (unsigned)atoi(argv[3]) : 20;
        Tally t; memset(&t, 0, sizeof t);
        for (int i = 0; i < nf; i++) {
            if (!load_cap(files[i], orig)) { fprintf(stderr, "bad capture %s\n", files[i]); return 2; }
            run_one(orig, a, b, &t, files[i], 0);
            if (!nmut) continue;
            /* the lines the lifted function reads in this state */
            copy_ctx(b, orig); g_rl_n = 0; g_rl_on = 1; g_ref(b); g_rl_on = 0;
            static uint32_t lines[16384]; int nl = 0;
            for (int k = 0; k < g_rl_n; k++) { int dup = 0; for (int j = 0; j < nl; j++) if (lines[j] == g_rl[k]) { dup = 1; break; } if (!dup && nl < 16384) lines[nl++] = g_rl[k]; }
            for (unsigned m = 0; m < nmut; m++) {
                spu_context* mu = alloc_ctx(); copy_ctx(mu, orig);
                const int nch = 1 + rnd() % 4; int kind = 0;
                for (int c = 0; c < nch; c++) {
                    const uint32_t ln = lines[rnd() % nl];
                    const uint32_t wa = ln + 4 * (rnd() & 3);
                    put_be32(mu, wa, mutate_word(get_be32(mu, wa)));
                    kind = 1;
                }
                if (rnd() % 6 == 0) {                                             /* a register argument too: the float r6 (word 0) or a flag */
                    const int r = 3 + rnd() % 9;
                    mu->gpr[r]._u32[0] = mutate_word(mu->gpr[r]._u32[0]); kind = 2;
                }
                if (m % 8 == 7) {
                    /* a zero-sign storm: about half of the zero words of the lines the function reads become -0, a few a denormal (data lanes that
                     * must reach the stores as loaded; a raw float result next to them must still be flushed) */
                    for (int q = 0; q < nl; q++)
                        for (int wd = 0; wd < 4; wd++) {
                            const uint32_t wa = lines[q] + 4 * wd;
                            if (get_be32(mu, wa) == 0 && (rnd() & 1)) put_be32(mu, wa, (rnd() & 7) ? 0x80000000u : 0x00000001u);
                        }
                    kind = 4;
                }
                run_one(mu, a, b, &t, files[i], kind);
                free(mu);
            }
        }
        printf("states %d, cases %lu (state itself + mutants: kinds plain/lines/regs %lu/%lu/%lu, storm %lu), native took %lu, declined %lu (changed something: %lu), DIFFER %lu\n", nf, t.cases,
               t.kinds[0], t.kinds[1], t.kinds[2], t.kinds[4], t.took, t.declined, t.decl_changed, t.differ);
        return t.differ || t.decl_changed || !t.took;
    }
    if (!strcmp(mode, "aim")) {
        /* pointers aimed at the constant pool: for each state, each pointer argument (r3, r7, r11: the bases the generated code range-checks) is set so
         * that a store at offset o from it lands on the pool 0x9BE0..0x9C0F, for every quadword offset o up to 1040. The native must decline (the range
         * check) or compute exactly what the lifted function does. */
        Tally t; memset(&t, 0, sizeof t);
        const int nst = nf;
        for (int i = 0; i < nst; i++) {
            if (!load_cap(files[i], orig)) return 2;
            static const int regs[4] = { 3, 7, 11, 1 };
            for (int k = 0; k < 4; k++)
                for (uint32_t o = 0; o <= 1344; o += 16) {
                    static spu_context* tmp; if (!tmp) tmp = alloc_ctx();
                    copy_ctx(tmp, orig);
                    /* a stack pointer (r1) is aimed from above: the frame (sp - 1296 .. sp + 16) then covers the pool */
                    tmp->gpr[regs[k]]._u32[0] = regs[k] == 1 ? 0x9BE0u + o : 0x9BE0u - (o > 1040 ? 1040 : o);
                    run_one(tmp, a, b, &t, files[i], 3);
                }
        }
        printf("aim: %d states x 4 pointers (r3 r7 r11 r1) x 85 offsets = cases %lu, native took %lu, declined %lu (changed something: %lu), DIFFER %lu\n", nst, t.cases, t.took,
               t.declined, t.decl_changed, t.differ);
        return t.differ || t.decl_changed;
    }
    if (!strcmp(mode, "bench")) {
        const int passes = argc > 3 ? atoi(argv[3]) : 5;
        spu_context** st = (spu_context**)calloc(nf, sizeof *st);
        for (int i = 0; i < nf; i++) { st[i] = alloc_ctx(); if (!load_cap(files[i], st[i])) return 2; }
        double tl = 0, tn = 0; unsigned long n = 0, took = 0;
        for (int p = 0; p < passes; p++) {
            for (int i = 0; i < nf; i++) {
                copy_ctx(a, st[i]); double t0 = now_s(); g_ref(a); tl += now_s() - t0;
                copy_ctx(a, st[i]); t0 = now_s(); const int r = g_nat(a); tn += now_s() - t0; took += r;
                n++;
            }
        }
        printf("calls %lu: lifted %.1f us, native %.1f us (took %lu), ratio %.2f\n", n, tl / n * 1e6, tn / n * 1e6, took, tl / tn);
        return 0;
    }
    if (!strcmp(mode, "check")) {
        setenv("PS3_NATIVE_J217_K", "2", 1);
        unsigned long bad = 0, ran = 0;
        for (int i = 0; i < nf; i++) {
            if (!load_cap(files[i], orig)) return 2;
            copy_ctx(a, orig);
            const int r = j217k_entry(a, g_id);
            ran += r;
            (void)bad;
        }
        kstats(g_id);
        printf("check run: %d states, native took %lu, compared %llu, differ %llu\n", nf, ran, s_kst[g_id].cmp, s_kst[g_id].bad_all);
        return s_kst[g_id].bad_all != 0 || s_kst[g_id].cmp == 0;
    }
    return 2;
}
