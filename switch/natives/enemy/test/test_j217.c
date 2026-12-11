/* test_j217.c -- the native of job 217's random number generator (switch/natives/job217_native.c) against the lifted function,
 * through the engine's REAL dispatch code.
 *
 * What is the engine's: the function registry, spu_lookup, spu_lifted_lookup (how a job module's pc is resolved: the resident overlay
 * the job's GET marked), spu_native_register / spu_native_entry and its image matcher -- cut out of engine/runtime/spu/spu_channels.c
 * by extract_real_dispatch.py (see real_dispatch.h). What the test builds the way the job dispatch leaves a context: image_id = the
 * policy module's id, resident_ovl = 217 (spu_overlay_note_get / ovl_try_source: `ctx->resident_ovl = o->image_id`), no resident code
 * slot (a job module is registered by signature, not as a code region), code_base whatever the previous module left. The lifted
 * function is the one of work/port-switch/spu/jobmod_a8878f357356_e58a0 with its hook patched in by patch_hooks.py (the same text the
 * lifter emits); the reference is the same function WITHOUT a hook (a second extraction, renamed). The native is job217_native.c
 * itself, its constructor registering into the engine's table.
 *
 * Each case: a random local store and register file, the table either unfilled (init path) or filled with random words, a random
 * "last output". Both run from the same state; r0, r1, r3, r80..r127, the whole 256 KB store and pc are compared, and the native must
 * have run (g_spu_native_ran). Negative controls (the matcher broken, as run92's audio natives hit it): resident_ovl another
 * module's id and image_id likewise: the native must NOT run and the result must still match.
 *
 *   test_j217 <cases> <seed> [mode]   mode 0 = replay; 1 = the native's own check run (PS3_NATIVE_J217=2 is set here);
 *                                     2 = benchmark (lifted without hook, lifted + native, ns a call) */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <immintrin.h>

#include "spu_context.h"
#include "spu_helpers.h"
#include "real_dispatch.h"

#define MOD "jobmod_a8878f357356_e58a0"
extern void jobmod_a8878f357356_e58a0_spu_func_00009A78(spu_context* ctx);    /* hooked: the lift as it is built */
extern void ref_9A78(spu_context* ctx);                                       /* the same function, no hook */

/* the enemy kernels' lifted functions (the native's check run calls them; this test never reaches them) */
void jobmod_a8878f357356_e58a0_spu_func_000046D0(spu_context* ctx) { (void)ctx; }
void jobmod_a8878f357356_e58a0_spu_func_00006740(spu_context* ctx) { (void)ctx; }
#include "job217_native.c"                  /* its constructor registers into the engine's table (rd: s_native) */

static uint64_t rs = 0x2545F4914F6CDD1Dull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }
static void put_be32(spu_context* c, uint32_t a, uint32_t v) { c->ls[a] = v >> 24; c->ls[a + 1] = v >> 16; c->ls[a + 2] = v >> 8; c->ls[a + 3] = v; }

static void make_state(spu_context* c, int init)
{
    c->ls = c->ls_store;
    memset(c->gpr, 0, sizeof c->gpr);
    for (int r = 0; r < 128; r++) for (int w = 0; w < 4; w++) c->gpr[r]._u32[w] = rnd() ^ (rnd() << 16);
    c->gpr[1]._u32[0] = 0x3E000u - 16u * (rnd() & 0xFF);
    c->gpr[0]._u32[0] = 0x4000u + 4u * (rnd() & 0x1FFF);
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 4) put_be32(c, i, rnd() ^ (rnd() << 16));
    c->ls[0x9F60] = init ? 0 : (uint8_t)(1 + rnd() % 255);                 /* byte 0 of the flag quad */
    if (init && (rnd() & 1)) c->ls[0x9F60 + 1] = 0;
    c->pc = 0x9A78; c->host_depth = 1;
    c->image_id = 2;                         /* the policy module's image (any id that is not the job's) */
    c->resident_ovl = 217;                   /* what the job module's GET leaves */
    c->code_base = 0xDEAD0000u;
    memset(c->resident_code, 0, sizeof c->resident_code);
}

static int same(const spu_context* a, const spu_context* b, int* reg, int* lsd)
{
    *reg = -1;
    for (int r = 0; r < 128 && *reg < 0; r++) if ((r < 2 || r == 3 || r >= 80) && memcmp(&a->gpr[r], &b->gpr[r], 16)) *reg = r;
    *lsd = memcmp(a->ls_store, b->ls_store, SPU_LS_SIZE) != 0;
    return *reg < 0 && !*lsd && a->pc == b->pc;
}

/* the job dispatch as the lifted code does it: spu_lifted_lookup resolves the pc, the function runs; the lifted function's own hook
 * reaches the real spu_native_entry */
static void dispatch_run(spu_context* c)
{
    spu_lifted_fn f = spu_lifted_lookup(c, 0x9A78);
    if (!f) { fprintf(stderr, "dispatch: spu_lifted_lookup found no function at 0x9A78 (resident_ovl %d image %d)\n", c->resident_ovl, c->image_id); exit(3); }
    f(c);
}

static void bench(unsigned long n)
{
    spu_context* a = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    memset(a, 0, sizeof *a);
    make_state(a, 0);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (unsigned long i = 0; i < n; i++) ref_9A78(a);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double tl = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / n;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (unsigned long i = 0; i < n; i++) jobmod_a8878f357356_e58a0_spu_func_00009A78(a);   /* direct call, as the lifted callers do: hook + native */
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double tn = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / n;
    printf("steady calls: lifted %.1f ns, through the hook + native %.1f ns, ratio %.2f\n", tl, tn, tl / tn);
    make_state(a, 1);
    const unsigned long m = n / 20;
    double ti = 0, tj = 0;
    for (unsigned long i = 0; i < m; i++) { a->ls[0x9F60] = 0; clock_gettime(CLOCK_MONOTONIC, &t0); ref_9A78(a); clock_gettime(CLOCK_MONOTONIC, &t1); ti += (t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec); }
    for (unsigned long i = 0; i < m; i++) { a->ls[0x9F60] = 0; clock_gettime(CLOCK_MONOTONIC, &t0); jobmod_a8878f357356_e58a0_spu_func_00009A78(a); clock_gettime(CLOCK_MONOTONIC, &t1); tj += (t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec); }
    printf("first calls (table fill): lifted %.1f ns, native %.1f ns, ratio %.2f\n", ti / m, tj / m, ti / tj);
}

int main(int argc, char** argv)
{
    const unsigned long cases = argc > 1 ? strtoul(argv[1], 0, 0) : 20000;
    rs ^= (argc > 2 ? strtoull(argv[2], 0, 0) : 1) * 0x9E3779B97F4A7C15ull;
    const int mode = argc > 3 ? atoi(argv[3]) : 0;
    _mm_setcsr(0xE040u | 0x1F80u);
    setenv("PS3_NATIVE_J217", mode == 1 ? "2" : "1", 1);
    /* the job module as jobmods_register.c registers it: spu_begin_image(217); <module>_spu_recomp_register(); (by signature, no region) */
    spu_begin_image(217);
    spu_register_function(0x9A78, jobmod_a8878f357356_e58a0_spu_func_00009A78);
    spu_begin_image(0);
    if (s_native_n != 3 || s_native[0].image_id != J217_IMAGE || s_native[0].addr != J217_PRNG) {
        fprintf(stderr, "REGISTRATION: the constructor left %d table entries (want 3: the generator, then the two kernels; image %d at 0x%X first)\n", s_native_n, J217_IMAGE, J217_PRNG);
        return 2;
    }
    rd_native_enable(1);
    if (mode == 2) { bench(cases); return 0; }
    spu_context* a = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    spu_context* b = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    memset(a, 0, sizeof *a); memset(b, 0, sizeof *b);
    unsigned long bad = 0, ran_ok = 0, init_cases = 0;
    for (unsigned long c = 0; c < cases; c++) {
        const int init = (c % 5) < 2;
        make_state(a, init);
        memcpy(b, a, sizeof *a); a->ls = a->ls_store; b->ls = b->ls_store;
        const unsigned r0 = rd_native_ran();
        dispatch_run(a);                     /* the real path: hook -> spu_native_entry -> matcher -> native */
        ref_9A78(b);                         /* the reference: the lifted function, no hook */
        int reg, lsd;
        const int ok = same(a, b, &reg, &lsd);
        const int ran = rd_native_ran() - r0;
        if (mode == 0 && ran != 1) { if (bad++ < 6) fprintf(stderr, "case %lu: the native did not run through the real dispatch (ran %d)\n", c, ran); continue; }
        if (ran == 1) ran_ok++;
        init_cases += init;
        if (!ok) { if (bad++ < 6) fprintf(stderr, "case %lu DIFFER (init %d): register r%d, store %s, pc %x/%x\n", c, init, reg, lsd ? "differs" : "same", a->pc, b->pc); }
    }
    printf("cases %lu (%lu on the first-call path), native ran through the real dispatch in %lu, FAILED %lu\n", cases, init_cases, ran_ok, bad);
    /* negative controls: the image match broken in the ways a real context can differ */
    unsigned ncb = 0, nran = 0, ndiff = 0;
    for (int variant = 0; variant < 3; variant++) {
        for (unsigned long c = 0; c < 200; c++) {
            make_state(a, c & 1);
            if (variant == 0) a->resident_ovl = 216;                    /* another job module resident */
            if (variant == 1) { a->resident_ovl = 0; a->image_id = 2; }  /* no overlay noted */
            if (variant == 2) { a->resident_ovl = 218; a->image_id = 223; }
            memcpy(b, a, sizeof *a); a->ls = a->ls_store; b->ls = b->ls_store;
            const unsigned r1 = rd_native_ran();
            spu_lifted_fn f = spu_lifted_lookup(a, 0x9A78);
            if (!f) f = jobmod_a8878f357356_e58a0_spu_func_00009A78;    /* the lifted function still runs (its own branches do not read the ids) */
            f(a);
            ref_9A78(b);
            int reg, lsd;
            ncb++;
            nran += rd_native_ran() - r1;
            ndiff += !same(a, b, &reg, &lsd);
        }
    }
    printf("negative controls (matcher broken: other overlay / none / other ids): %u runs, native ran %u times (must be 0), result differs %u (must be 0), misses counted %u\n",
           ncb, nran, ndiff, rd_native_misses(0x9A78));
    if (mode == 1) stats();
    return bad != 0 || nran != 0 || ndiff != 0 || (mode == 0 && ran_ok != cases);
}
