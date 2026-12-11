/* test_k223.c -- the generated natives of the Edge job's lifted remainder (edge223_rest.inc + edge223_rest_k_<addr>.inc) against the lifted functions.
 *
 *   test_k223 cap <dir> <mutants per state> <seed> [maxfiles]   every <dir>/<ADDR>_*.cap (an entry state captured from a job replay): the state
 *                                                       itself and <n> mutants of it (local-store lines the lifted function reads, words changed:
 *                                                       bit flips, special floats, perturbed floats, random words, pointers aimed at the pool area),
 *                                                       native vs lifted
 *   test_k223 aim <dir> <x> <seed> [maxfiles]            pointers (r1 and the argument registers) aimed so that stores land in the constant pool area
 *   test_k223 bench <dir> <passes> [maxfiles]            time of the lifted function and of the native over the captured states
 *   test_k223 check <dir> <maxfiles>                     the native's own check run (PS3_NATIVE_EDGE_REST=2) through k_entry on the states
 *
 * KERNEL=<hex address> selects the function. Compared after each call: r0, r1, r3, r80..r127 (the ABI-visible registers), the whole 256 KB local
 * store, pc. A native that declines must have changed nothing at all (every register, the store). The reference is the lifted function closure of
 * the module with no hook (mkref.py), compiled with a read log for the fuzzer. x86-64 AVX2, MXCSR round-to-zero + flush-to-zero as the Switch's FPCR. */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <setjmp.h>
#include <sys/time.h>
#include <immintrin.h>

#include "spu_context.h"
#include "spu_helpers.h"

#define EDGE_IMAGE 223
/* the engine's registry is not linked: the native registers into a counter */
static int g_reg_n;
int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*)) { (void)image_id; (void)addr; (void)fn; g_reg_n++; return 0; }

#include "edge223_rest_tab.inc"
#include "edge223_rest_callouts.inc"
#define X(a, p) extern void ref_0000##a(spu_context* ctx); void jobmod_d0d15ec83992_ea2a0_spu_func_0000##a(spu_context* ctx) { ref_0000##a(ctx); }
EDGE_REST_FNS(X)
#undef X
#define X(a) extern void ref_##a(spu_context* ctx); void jobmod_d0d15ec83992_ea2a0_spu_func_##a(spu_context* ctx) { ref_##a(ctx); }
EDGE_REST_CALLOUTS(X)
#undef X
extern void ch_reset(void);
extern void drain_run(spu_context* ctx, uint32_t return_pc);
typedef struct { uint32_t kind, ch, v[4]; } ChEv;
extern ChEv g_chlog[1 << 16];
extern int g_chn, g_chover;
extern unsigned long g_bails;
extern int g_halted, g_badbr, g_stopped, g_bail_at, g_dispn, g_badret;
extern uint32_t g_disp[4096];
static uint32_t s_refdisp[4096];
static int s_refdispn;
static unsigned long long g_matched = 0;   /* MATCHED=2,6,7,8,9,10: volatile registers the native matches exactly (compared with r0 r1 r3 r80..r127) */
static ChEv s_reflog[1 << 16];
static int s_refn;
uint32_t g_rl[16384];
int g_rl_n, g_rl_on;

#include "edge223_rest.inc"

static int g_id = 0;
static const char* g_pfx;
static char g_pfxbuf[16];
static void (*g_ref)(spu_context*);

static uint64_t rs = 0x2545F4914F6CDD1Dull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

static spu_context* alloc_ctx(void)
{
    spu_context* c = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    if (!c) { fprintf(stderr, "out of memory\n"); exit(2); }
    memset(c, 0, sizeof *c);
    return c;
}
static int g_bail = 0;       /* BAIL=1: stop_request set, every const branch-indirect takes the lifted trampoline (the bail-out path) */
static int g_event = 0;      /* EVENT=1: an event is pending and enabled, so every bie (interrupt enable) takes the trampoline, every bid does not */
static int g_scrub = 1;      /* SCRUB=0: leave the dead stack below r1 as it was captured */
static void copy_ctx(spu_context* d, const spu_context* s) { memcpy(d, s, sizeof *d); d->ls = d->ls_store; }
static void scenario(spu_context* c)
{
    c->host_depth = 1; c->tramp_fn = 0; c->event_mask = 0; c->event_status = 0; c->irq_saved = 0;
    __atomic_store_n(&c->stop_request, g_bail ? 1 : 0, __ATOMIC_RELAXED);
    if (g_event) { c->event_mask = 0x2; c->event_status = 0x2; }
}
/* the dead stack below the stack pointer is scribbled over (the same in the native's run and the lifted run): a store the native leaves out shows */
static uint64_t s_scrub_seed = 1;
static void scrub_stack(spu_context* c, uint64_t seed)
{
    if (!g_scrub) return;
    const uint32_t sp = c->gpr[1]._u32[0] & SPU_LS_MASK & ~15u;
    uint64_t x = seed * 0x9E3779B97F4A7C15ull + 1;
    for (uint32_t a = sp > 0x900 ? sp - 0x900 : 0; a + 16 <= sp; a++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; c->ls_store[a] = (uint8_t)x; }
}

static int load_cap(const char* path, spu_context* c)
{
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    char mg[8]; uint32_t h[8], e[3] = { 0, 0, 0 };
    int ok = fread(mg, 1, 8, f) == 8 && !memcmp(mg, "E223CAP1", 8) && fread(h, 4, 8, f) == 8;
    if (ok) { memset(c, 0, sizeof *c); ok = fread(c->gpr, 16, 128, f) == 128 && fread(c->ls_store, 1, SPU_LS_SIZE, f) == SPU_LS_SIZE && fread(e, 4, 3, f) == 3; }
    fclose(f);
    if (!ok) return 0;
    c->ls = c->ls_store;
    c->image_id = (int)h[1]; c->resident_ovl = (int)h[2]; c->pc = h[3]; c->host_depth = h[4]; c->int_enable = (int)h[5];
    c->event_mask = e[0]; c->event_status = e[1]; c->irq_saved = (int)e[2];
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
        if (strncmp(e->d_name, g_pfx, strlen(g_pfx)) || !strstr(e->d_name, ".cap")) continue;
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
    for (int r = 0; r < 128 && *reg < 0; r++) if ((r < 2 || r == 3 || r >= 80 || (r < 64 && ((g_matched >> r) & 1))) && memcmp(&a->gpr[r], &b->gpr[r], 16)) *reg = r;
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
    case 7: case 8: return K_POOL_LO + 16u * (rnd() % 8) - 16u + (rnd() & 12u);      /* an address at or next to the pool area: a pointer that stores into it */
    default: return w ^ 0x80000000u;
    }
}
static void put_be32(spu_context* c, uint32_t a, uint32_t v) { c->ls[a] = v >> 24; c->ls[a + 1] = v >> 16; c->ls[a + 2] = v >> 8; c->ls[a + 3] = v; }
static uint32_t get_be32(const spu_context* c, uint32_t a) { return ((uint32_t)c->ls[a] << 24) | (c->ls[a + 1] << 16) | (c->ls[a + 2] << 8) | c->ls[a + 3]; }

typedef struct { unsigned long cases, took, declined, differ, decl_changed, skipped, timeouts; unsigned long kinds[8]; } Tally;

/* a mutated state can make a lifted loop run for billions of iterations: a case that takes longer than the limit is dropped (when the lifted run
 * finished and the native did not, that is a difference) */
static sigjmp_buf s_jb;
static volatile int s_armed;
static void on_alarm(int s) { (void)s; if (s_armed) { s_armed = 0; siglongjmp(s_jb, 1); } }
static void arm(int ms) { struct itimerval it; memset(&it, 0, sizeof it); it.it_value.tv_sec = ms / 1000; it.it_value.tv_usec = (ms % 1000) * 1000; setitimer(ITIMER_REAL, &it, 0); s_armed = 1; }
static void disarm(void) { struct itimerval z; memset(&z, 0, sizeof z); setitimer(ITIMER_REAL, &z, 0); s_armed = 0; }

static void run_one(const spu_context* orig, spu_context* a, spu_context* b, Tally* t, const char* tag, int kind)
{
    copy_ctx(a, orig); copy_ctx(b, orig);
    scenario(a); scenario(b);
    s_scrub_seed++;
    scrub_stack(a, s_scrub_seed); scrub_stack(b, s_scrub_seed);
    static spu_context* pre; if (!pre) pre = alloc_ctx();
    copy_ctx(pre, a);                                      /* the state the native starts from (a declined call must leave exactly this) */
    g_rl_on = 0;
    ch_reset();
    g_halted = g_badbr = g_stopped = 0; g_dispn = 0; g_badret = 0;
    if (sigsetjmp(s_jb, 1)) { disarm(); t->timeouts++; t->skipped++; return; }
    arm(300);
    g_ref(b);
    drain_run(b, orig->gpr[0]._u32[0]);                  /* a lifted function that left through the trampoline: its continuation (the real caller's drain, which waits for the return address of the call) */
    disarm();
    if (g_halted || g_badbr || g_stopped) { t->skipped++; return; }      /* garbage input: the lifted run itself halts / stops / jumps nowhere */
    b->pc = b->gpr[0]._u32[0];
    s_refn = g_chn; memcpy(s_reflog, g_chlog, sizeof(ChEv) * (size_t)g_chn);
    s_refdispn = g_dispn; memcpy(s_refdisp, g_disp, sizeof(uint32_t) * (size_t)g_dispn);
    const int refbadret = g_badret;
    const int refover = g_chover;
    ch_reset();
    g_halted = g_badbr = g_stopped = 0; g_dispn = 0; g_badret = 0;
    int took;
    if (sigsetjmp(s_jb, 1)) { disarm(); t->cases++; t->differ++; fprintf(stderr, "%s: the native ran past the time limit where the lifted run finished\n", tag); return; }
    arm(1500);
    took = k_fn[g_id].native(a);
    disarm();
    t->cases++; t->kinds[kind & 7]++;
    if (g_halted || g_badbr || g_stopped) { t->differ++; fprintf(stderr, "%s: the native halted / stopped / branched nowhere where the lifted run did not\n", tag); return; }
    if (!took) {
        t->declined++;
        if (!unchanged(a, pre) && g_chn == 0) { t->decl_changed++; if (t->decl_changed <= 5) fprintf(stderr, "%s: the native declined but changed the context\n", tag); }
        if (g_chn) { t->decl_changed++; if (t->decl_changed <= 5) fprintf(stderr, "%s: the native declined after channel operations\n", tag); }
        return;
    }
    t->took++;
    a->pc = a->gpr[0]._u32[0];
    int reg, lsd; uint32_t lf;
    int logdiff = refover || g_chover || g_chn != s_refn || memcmp(g_chlog, s_reflog, sizeof(ChEv) * (size_t)g_chn);
    const int dispdiff = g_dispn != s_refdispn || memcmp(g_disp, s_refdisp, sizeof(uint32_t) * (size_t)g_dispn);
    const int depthdiff = a->host_depth != b->host_depth;

    int firstdiff = -1;
    if (logdiff) { for (int i = 0; i < g_chn && i < s_refn; i++) if (memcmp(&g_chlog[i], &s_reflog[i], sizeof(ChEv))) { firstdiff = i; break; } }
    if (!same_abi(a, b, &reg, &lsd, &lf) || logdiff || dispdiff || depthdiff || g_badret != refbadret || a->tramp_fn != b->tramp_fn || a->int_enable != b->int_enable) {
        if (++t->differ <= 8) fprintf(stderr, "%s (kind %d%s): DIFFER: register r%d, local store %s (first byte 0x%05X: native %02X lifted %02X), pc %x/%x, channel log %s (native %d ops, lifted %d, first difference %d), dispatches %s (%d/%d), host depth %d/%d, bad return %d (lifted %d), tramp %d/%d int_enable %d/%d\n",
                                       tag, kind, g_bail ? ", bail" : "", reg, lsd ? "differs" : "same", lf, a->ls_store[lf], b->ls_store[lf], a->pc, b->pc,
                                       logdiff ? "DIFFERS" : "same", g_chn, s_refn, firstdiff, dispdiff ? "DIFFER" : "same", g_dispn, s_refdispn, a->host_depth, b->host_depth, g_badret, refbadret, a->tramp_fn != 0, b->tramp_fn != 0, a->int_enable, b->int_enable);
    }
}

typedef void (*RefFn)(spu_context*);
static RefFn ref_for(uint32_t addr)
{
#define X(a, p) if (addr == 0x##a##u) return ref_0000##a;
    EDGE_REST_FNS(X)
#undef X
    return 0;
}

int main(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: test_k223 cap|aim|bench|check <dir> ...\n"); return 2; }
    const char* mode = argv[1]; const char* dir = argv[2];
    g_bail = getenv("BAIL") && getenv("BAIL")[0] == '1';
    g_event = getenv("EVENT") && getenv("EVENT")[0] == '1';
    g_scrub = !(getenv("SCRUB") && getenv("SCRUB")[0] == '0');
    if (getenv("MATCHED")) { for (const char* m = getenv("MATCHED"); *m; ) { char* e; const long v = strtol(m, &e, 10); if (e == m) break; if (v >= 0 && v < 64) g_matched |= 1ull << v; m = *e == ',' ? e + 1 : e; } }
    const char* kn = getenv("KERNEL");
    if (!kn) { fprintf(stderr, "set KERNEL=<hex address>\n"); return 2; }
    { const uint32_t ka = (uint32_t)strtoul(kn, 0, 16); g_id = -1; for (int i = 0; i < K_N; i++) if (k_info[i].addr == ka) g_id = i;
      if (g_id < 0) { fprintf(stderr, "KERNEL %s is not in the table\n", kn); return 2; }
      g_ref = ref_for(ka); snprintf(g_pfxbuf, sizeof g_pfxbuf, "%04X_", ka); g_pfx = g_pfxbuf; }
    _mm_setcsr(0xE040u | 0x1F80u);
    { struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_alarm; sigaction(SIGALRM, &sa, 0); }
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
            if (!nl) continue;
            for (unsigned m = 0; m < nmut; m++) {
                spu_context* mu = alloc_ctx(); copy_ctx(mu, orig);
                const int nch = 1 + rnd() % 4; int kind = 0;
                for (int c = 0; c < nch; c++) {
                    const uint32_t ln = lines[rnd() % nl];
                    const uint32_t wa = ln + 4 * (rnd() & 3);
                    put_be32(mu, wa, mutate_word(get_be32(mu, wa)));
                    kind = 1;
                }
                if (rnd() % 6 == 0) {                                             /* a register argument too: a float or a flag in word 0 */
                    const int r = 3 + rnd() % 9;
                    mu->gpr[r]._u32[0] = mutate_word(mu->gpr[r]._u32[0]); kind = 2;
                }
                if (m % 8 == 3) {                                                    /* an alignment storm: a base register that the generated code assumes quadword aligned is not */
                    static const int bases[] = { 1, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
                    mu->gpr[bases[rnd() % 10]]._u32[0] += 4 * (1 + rnd() % 3);
                    kind = 6;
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
        printf("%s: states %d, cases %lu (state itself + mutants: kinds plain/lines/regs %lu/%lu/%lu, storm %lu), native took %lu, declined %lu (changed something: %lu), skipped %lu (the lifted run halts, stops or runs over the time limit: %lu of them), DIFFER %lu\n",
               k_info[g_id].name, nf, t.cases, t.kinds[0], t.kinds[1], t.kinds[2], t.kinds[4], t.took, t.declined, t.decl_changed, t.skipped, t.timeouts, t.differ);
        return t.differ || t.decl_changed || !t.took;
    }
    if (!strcmp(mode, "bail")) {
        /* bail-outs at chosen points: stop_request is set after K channel operations of the run (K from 0 by the stride), so the next constant
         * branch-indirect of the lifted code, and of the native, takes the trampoline. The native hands the continuation to the (stub) drain, which
         * runs the lifted entry function; the run must end as the lifted function's own does (registers, store, channel log). */
        const int stride = argc > 3 ? atoi(argv[3]) : 4;
        Tally t; memset(&t, 0, sizeof t);
        for (int i = 0; i < nf; i++) {
            if (!load_cap(files[i], orig)) return 2;
            copy_ctx(a, orig); scenario(a); ch_reset(); g_bail_at = -1; g_ref(a); drain_run(a, a->gpr[0]._u32[0]);
            const int nops = g_chn;
            for (int k = 0; k < nops; k += stride) { g_bail_at = k; run_one(orig, a, b, &t, files[i], 5); }
            g_bail_at = -1;
        }
        printf("%s bail: %d states, cases %lu, native took %lu, declined %lu (changed something: %lu), skipped %lu, DIFFER %lu, lifted entries dispatched %lu\n",
               k_info[g_id].name, nf, t.cases, t.took, t.declined, t.decl_changed, t.skipped, t.differ, g_bails);
        return t.differ || t.decl_changed;
    }
    if (!strcmp(mode, "aim")) {
        /* pointers aimed at the pool area: for each state, each pointer argument (r3..r11 and the stack pointer r1) is set so that a store at offset o
         * from it lands inside the pool area, for every quadword offset o up to 1344. The native must decline (the range check) or compute exactly
         * what the lifted function does. */
        Tally t; memset(&t, 0, sizeof t);
        for (int i = 0; i < nf; i++) {
            if (!load_cap(files[i], orig)) return 2;
            static const int regs[10] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 1 };
            for (int k = 0; k < 10; k++)
                for (uint32_t o = 0; o <= 1344; o += 16) {
                    static spu_context* tmp; if (!tmp) tmp = alloc_ctx();
                    copy_ctx(tmp, orig);
                    /* a stack pointer (r1) is aimed from above: the frame (sp - 1296 .. sp + 16) then covers the pool */
                    tmp->gpr[regs[k]]._u32[0] = regs[k] == 1 ? K_POOL_LO + o : K_POOL_LO + 0x40u - (o > 1040 ? 1040 : o);
                    run_one(tmp, a, b, &t, files[i], 3);
                }
        }
        printf("%s aim: %d states x 10 pointers x 85 offsets = cases %lu, native took %lu, declined %lu (changed something: %lu), DIFFER %lu\n", k_info[g_id].name, nf, t.cases, t.took,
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
                copy_ctx(a, st[i]); t0 = now_s(); const int r = k_fn[g_id].native(a); tn += now_s() - t0; took += r;
                n++;
            }
        }
        printf("%s calls %lu: lifted %.2f us, native %.2f us (took %lu), ratio %.2f\n", k_info[g_id].name, n, tl / n * 1e6, tn / n * 1e6, took, tl / tn);
        return 0;
    }
    if (!strcmp(mode, "check")) {
        setenv("PS3_NATIVE_EDGE_REST", "2", 1);
        unsigned long ran = 0;
        for (int i = 0; i < nf; i++) {
            if (!load_cap(files[i], orig)) return 2;
            copy_ctx(a, orig);
            ran += (unsigned long)k_entry(a, g_id);
        }
        kstats(g_id);
        printf("%s check run: %d states, native took %lu, compared %llu, differ %llu\n", k_info[g_id].name, nf, ran, s_kst[g_id].cmp, s_kst[g_id].bad_all);
        return s_kst[g_id].bad_all != 0 || (k_info[g_id].pure && s_kst[g_id].cmp == 0);
    }
    return 2;
}
