/* ez_harness.c -- replay harness of switch/natives/edgezlib_native.c against the lifted Edge Zlib task (SPU image 1) on the host.
 *
 * Two contexts run the SAME call sequence: B runs the lifted function without any hook (ref_*: the module text with its prefix renamed),
 * A runs the lifted function as built for the Switch (the hook at 0x3D80 put in by the lift's own patch script) through the engine's REAL
 * native dispatch (spu_native_entry, matcher included; cut out of spu_channels.c by extract_real_dispatch.py) and the REAL native
 * (edgezlib_native.c itself, its constructor registering into the engine's table). The local store holds the real SPU ELF (text, rodata,
 * data), the rest zero (bss) or junk (below the code, the stack).
 *
 * Every case: arguments r3..r6 and a random register file and stack pointer, the compressed stream in the input buffer, junk in the
 * output buffer. Both contexts run. Then:
 *   native TOOK the call    -> the lifted run must have returned 0 without any channel / stop / halt (no printf, no assert), and r0, r1, r3,
 *                              r80..r127, pc and the whole 256 KB store must be equal outside the declared dead scratch (the stack below
 *                              sp-0x60 except the back chain slot, the inflate state): the native's contract;
 *   native DECLINED         -> the hooked run is the lifted code on the same inputs: ALL 128 registers and the store (outside the same dead
 *                              scratch, which differs between A and B once A has taken calls) must equal B's: a decline changed nothing;
 *   a case built to be takeable (valid stream, canonical layout) that the native declined while the lifted code returned 0: counted and
 *   reported (it is not a wrong result, but the saving is lost).
 * A's dead scratch is poisoned with random bytes before some calls (never B's): the result of the next call must not depend on it.
 *
 *   ez_harness <generator> <cases> <seed> [args]
 *     real  <blocks.tsv>   real PSARC blocks (read in place), several input variants each (header skipped, with / without the adler trailer,
 *                          sizes off by one, header not skipped)
 *     fuzz                 host-zlib streams (levels, strategies, memLevel, windowBits, chunked flushes, deflateParams, stored / fixed / dynamic)
 *     mut                  fuzz streams, then bit flips / truncation / splices / junk tails / wrong output sizes
 *     synth                hand-built fixed-Huffman and stored-block streams: matches at every distance edge (dist == position, +1), lengths 3..258,
 *                          overlapping copies, invalid symbols (286, 287, distance 30, 31), no end-of-block, odd stored lengths
 *     dyn                  hand-built dynamic-block headers: random code length codes, incomplete / over-subscribed trees, HLIT / HDIST limits, repeat
 *                          codes crossing the table end
 *     rand                 random bytes as the stream
 *     bench <blocks.tsv>   time: lifted vs hook + native, on real blocks
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <setjmp.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <zlib.h>
#include <immintrin.h>
#include <signal.h>

#include "spu_context.h"
#include "spu_helpers.h"
#include "real_dispatch.h"

extern void spu_0000_at_007FA100_spu_func_00003D80(spu_context* ctx);   /* the lifted function as built (hook in) */
extern void ref_spu_func_00003D80(spu_context* ctx);                      /* the same code, no hook */
extern jmp_buf ez_jb;
extern int ez_jb_armed;
extern const char* ez_effect;
extern unsigned ez_effect_ch;

#include "edgezlib_native.c"       /* its constructor registers into the engine's table (rd: s_native) */

extern void spu_0000_at_007FA100_spu_recomp_register(void);
extern void ref_spu_recomp_register(void);

/* The drain the lifted call brackets rely on (spu_drain.c spu_drain_call_lite, the part a lifted function without interrupts, locks
 * or restarts reaches): a function that ends in an indirect branch (the inflate state machine's jump table) leaves its target in
 * ctx->pc and spu_indirect_branch pending; the caller's spu_drain_call runs the pending transfers until the pc is the return pc. */
/* The channel accesses of the error paths (the printf of 0xB0D0: rchcnt of the inbound mailbox, two mailbox writes, mailbox reads) are
 * recorded in a trace and answered with zero, so the lifted function runs on and returns its code; the trace (kind, channel, value, and for
 * a mailbox write the 256 bytes of LS the value points at: the printf argument block) must be the same in both machines. */
#define TRACE_MAX 64
typedef struct { uint32_t kind, ch, val, argsum; } trace_ent;
static trace_ent g_trace[2][TRACE_MAX]; static unsigned g_trace_n[2]; static int g_trace_cur;
static void trace_add(spu_context* c, uint32_t kind, uint32_t ch, uint32_t val)
{
    unsigned* n = &g_trace_n[g_trace_cur];
    if (*n >= TRACE_MAX) return;
    trace_ent* t = &g_trace[g_trace_cur][(*n)++];
    t->kind = kind; t->ch = ch; t->val = val; t->argsum = 0;
    if (kind == 1 && ch == SPU_WrOutMbox) {            /* printf: the value is the address of the saved r4..r19 */
        uint32_t h = 2166136261u; const uint32_t a = val & 0x3FFF0u;
        for (uint32_t q = 0; q < 3; q++) for (uint32_t i = 0; i < 4; i++) h = (h ^ c->ls_store[(a + 0x10u * q + i) & 0x3FFFF]) * 16777619u;   /* format pointer, the two ints (r4..r6, preferred words): the rest of the block is volatile-register junk */
        t->argsum = h;
    }
}
u128 (spu_rdch)(spu_context* c, uint32_t ch) { trace_add(c, 0, ch, 0); u128 z; memset(&z, 0, sizeof z); return z; }
void (spu_wrch)(spu_context* c, uint32_t ch, u128 v) { trace_add(c, 1, ch, v._u32[0]); }
uint32_t (spu_rchcnt)(spu_context* c, uint32_t ch) { trace_add(c, 2, ch, 0); return 0; }
static int trace_same(void)
{
    return g_trace_n[0] == g_trace_n[1] && !memcmp(g_trace[0], g_trace[1], g_trace_n[0] * sizeof(trace_ent));
}

void spu_indirect_branch(spu_context* ctx)
{
    spu_fn fn = spu_lookup(ctx->pc & SPU_LS_MASK, ctx->image_id);
    if (!fn) { ez_effect = "lookup-miss"; ez_effect_ch = ctx->pc; if (ez_jb_armed) longjmp(ez_jb, 1); abort(); }
    fn(ctx);
}
void (spu_drain_call)(spu_context* ctx, uint32_t return_pc)
{
    while (g_spu_trampoline_fn) {
        if (g_spu_trampoline_fn == spu_indirect_branch && (ctx->pc & SPU_LS_MASK) == (return_pc & SPU_LS_MASK)) { g_spu_trampoline_fn = 0; return; }
        void (*fn)(spu_context*) = g_spu_trampoline_fn;
        g_spu_trampoline_fn = 0;
        fn(ctx);
    }
    if ((ctx->pc & SPU_LS_MASK) != (return_pc & SPU_LS_MASK)) { ez_effect = "restart"; ez_effect_ch = ctx->pc; if (ez_jb_armed) longjmp(ez_jb, 1); abort(); }
}

#ifndef ELF_PATH
#define ELF_PATH "orig/spu_0000_at_007FA100.elf"
#endif

/* ------------------------------------------------------------------------------------ rng, helpers */
static uint64_t rs = 0x2545F4914F6CDD1Dull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }
static uint32_t rndn(uint32_t n) { return n ? rnd() % n : 0; }
static int chance(unsigned num, unsigned den) { return rndn(den) < num; }
static uint64_t now_ns_(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }

typedef struct { uint8_t* p; size_t n, cap; } vec;
static void vpush(vec* v, const void* d, size_t n)
{
    if (v->n + n > v->cap) { v->cap = (v->n + n) * 2 + 64; v->p = (uint8_t*)realloc(v->p, v->cap); }
    memcpy(v->p + v->n, d, n); v->n += n;
}
static void vbyte(vec* v, uint8_t b) { vpush(v, &b, 1); }

/* LSB-first bit writer (deflate bit order) */
typedef struct { vec v; uint32_t acc; int nb; } bitw;
static void putbits(bitw* w, uint32_t val, int n)           /* n <= 16, value bits LSB first */
{
    w->acc |= val << w->nb; w->nb += n;
    while (w->nb >= 8) { vbyte(&w->v, (uint8_t)w->acc); w->acc >>= 8; w->nb -= 8; }
}
static void puthuff(bitw* w, uint32_t code, int len)          /* a Huffman code is sent MSB first */
{
    uint32_t r = 0;
    for (int i = 0; i < len; i++) r |= ((code >> i) & 1u) << (len - 1 - i);
    putbits(w, r, len);
}
static void flushbits(bitw* w) { if (w->nb) { vbyte(&w->v, (uint8_t)w->acc); w->acc = 0; w->nb = 0; } }

/* ------------------------------------------------------------------------------------ the two machines */
typedef struct { spu_context* c; uint8_t* init_ls; } mach;
static spu_context* new_ctx(void)
{
    spu_context* c = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    memset(c, 0, sizeof *c);
    return c;
}
static uint8_t* g_elf;
static size_t g_elf_n;
static void load_elf(void)
{
    FILE* f = fopen(ELF_PATH, "rb");
    if (!f) { perror(ELF_PATH); exit(2); }
    fseek(f, 0, SEEK_END); g_elf_n = ftell(f); fseek(f, 0, SEEK_SET);
    g_elf = (uint8_t*)malloc(g_elf_n);
    if (fread(g_elf, 1, g_elf_n, f) != g_elf_n) exit(2);
    fclose(f);
}
static void init_ls(spu_context* c, uint32_t seed)
{
    uint64_t save = rs; rs = 0x9E3779B97F4A7C15ull * (seed + 1);
    for (uint32_t i = 0; i < SPU_LS_SIZE; i++) c->ls_store[i] = (uint8_t)rnd();    /* junk everywhere ... */
    rs = save;
    memset(c->ls_store + 0xC380, 0, 0x36D80 - 0xC380);                              /* ... but the bss */
    /* the ELF: LOAD 0x100 -> 0x3000 (0x9350), LOAD 0x9480 -> 0xC380 (0x20, bss to 0x36D80) */
    memcpy(c->ls_store + 0x3000, g_elf + 0x100, 0x9350);
    memcpy(c->ls_store + 0xC380, g_elf + 0x9480, 0x20);
}
static void init_ctx(spu_context* c, uint32_t seed)
{
    c->ls = c->ls_store;
    init_ls(c, seed);
    c->image_id = 1; c->resident_ovl = 0; c->code_base = 0; c->host_depth = 0;
    memset(c->resident_code, 0, sizeof c->resident_code);
}

/* ------------------------------------------------------------------------------------ one call */
enum { C_OK = 0, C_NZ, C_FX };       /* returned 0 / returned nonzero without an effect / a channel, stop or halt happened */
static const char* const k_rname[3] = { "ok", "nonzero", "effect" };
static unsigned g_effect_hist[8];

typedef struct { int cls; unsigned long long ns; unsigned ran; } runres;

static runres run_one(spu_context* c, void (*fn)(spu_context*), int which)
{
    runres r;
    const unsigned r0 = rd_native_ran();
    ez_effect = 0; ez_jb_armed = 1; g_trace_cur = which; g_trace_n[which] = 0;
    c->host_depth = 1; c->pc = 0; c->tramp_fn = 0; c->drain_ret_pc = 0; c->status = 0; c->stop_code = 0;   /* a previous call unwound by a stop / halt leaves these set */
    const uint64_t t0 = now_ns_();
    if (setjmp(ez_jb) == 0) {
        fn(c);
        r.cls = c->gpr[3]._u32[0] == 0 ? C_OK : C_NZ;
        if (c->host_depth != 1) r.cls = C_FX;
    } else {
        r.cls = C_FX;
    }
    r.ns = now_ns_() - t0;
    ez_jb_armed = 0;
    r.ran = rd_native_ran() - r0;
    return r;
}

typedef struct {
    uint8_t* in; uint32_t insz;           /* the stream as given to the call */
    uint32_t outsz;                       /* r4 */
    uint32_t in_addr, out_addr, sp;       /* LS addresses */
    int canonical;                        /* built to be takeable: valid stream, the game's layout */
    int expect_ok;                        /* the generator knows the lifted code must return 0 (valid stream, right size) */
    const char* gen;
} tcase;

typedef struct {
    unsigned long long cases, took, declined, ref_ok, ref_nz, ref_effect;
    unsigned long long missed_canon, missed_other;
    unsigned long long bad_took, bad_decl, bad_unexpected, poisons;
    unsigned long long decl_by[DECL_N];
    unsigned long long bytes_in, bytes_out;
    unsigned long long ns_ref_ok, ns_hook_took, n_time;
    unsigned long long mism_vol;           /* declined cases: only volatile registers differ (informational) */
    unsigned long long missed_stream, dec_stream_before, dec_stream_after;
    unsigned long long dangerous;          /* layouts the lifted code cannot run on: only the native's decision is checked */
    unsigned long long printed;            /* declined cases whose lifted run wrote the error message (mailbox trace) */
} stat_t;
static stat_t S;
static int g_verbose; static int g_footprint;
static int g_mutant_note;

static void put_be32(uint8_t* ls, uint32_t a, uint32_t v) { ls[a] = v >> 24; ls[a + 1] = v >> 16; ls[a + 2] = v >> 8; ls[a + 3] = v; }

static void setup_call(spu_context* a, spu_context* b, const tcase* tc, uint32_t regseed)
{
    spu_context* cs[2] = { a, b };
    uint64_t save = rs; rs = 0xD1B54A32D192ED03ull * (regseed + 7);
    u128 regs[128];
    for (int r = 0; r < 128; r++) for (int w = 0; w < 4; w++) regs[r]._u32[w] = rnd() ^ (rnd() << 16);
    regs[0]._u32[0] = 0x3000u + 4u * (rnd() % 0x2400);
    /* r1 = { sp, stack space left, 0, 0 }: the SPU ABI's stack register; the lifted frames halt when word 1 goes negative */
    regs[1]._u32[0] = tc->sp; regs[1]._u32[1] = tc->sp - 0x36D80u; regs[1]._u32[2] = 0; regs[1]._u32[3] = 0;
    if (chance(1, 40)) regs[1]._u32[1] = rndn(0x1000);                      /* little room: the lifted code may halt on its stack check */
    if (chance(1, 60)) regs[1]._u32[1] = rnd();                             /* anything */
    regs[3]._u32[0] = tc->out_addr; regs[4]._u32[0] = tc->outsz; regs[5]._u32[0] = tc->in_addr; regs[6]._u32[0] = tc->insz;
    /* junk for the output buffer, identical in both */
    uint8_t junk[0x10100];
    for (size_t i = 0; i < sizeof junk; i++) junk[i] = (uint8_t)rnd();
    /* the caller's live frame around sp ([sp-0x60, sp+0x40): its saved registers' slots, its link slot, its own data) identical in both: the
     * two machines' histories differ in dead scratch, not in what the caller keeps there */
    uint8_t fjunk[0xA0];
    for (size_t i = 0; i < sizeof fjunk; i++) fjunk[i] = (uint8_t)rnd();
    rs = save;
    for (int k = 0; k < 2; k++) {
        spu_context* c = cs[k];
        memcpy(c->gpr, regs, sizeof regs);
        if (tc->sp >= 0x1000 && tc->sp + 0x40u <= SPU_LS_SIZE) memcpy(c->ls_store + tc->sp - 0x60, fjunk, sizeof fjunk);
        if (tc->outsz <= 0x10100u && tc->out_addr + (uint64_t)tc->outsz <= 0x40000u) memcpy(c->ls_store + tc->out_addr, junk, tc->outsz);   /* the same junk in both, even where the input then lands over it */
        if (tc->insz && tc->in_addr + (uint64_t)tc->insz <= 0x40000u) memcpy(c->ls_store + tc->in_addr, tc->in, tc->insz);
    }
}

static void poison(spu_context* c, uint32_t sp)
{
    if (chance(3, 4)) for (uint32_t a = EZ_STATE_LO; a < EZ_STATE_DEAD; a++) c->ls_store[a] = (uint8_t)rnd();
    if (chance(1, 2)) for (uint32_t a = EZ_TEMP_LO; a < EZ_TEMP_HI; a++) c->ls_store[a] = (uint8_t)rnd();
    if (chance(1, 2) && sp >= EZ_STACK_DEAD + 0x60) for (uint32_t a = sp - EZ_STACK_DEAD; a < sp - 0x60; a++) c->ls_store[a] = (uint8_t)rnd();
}

/* The two machines' histories differ in dead scratch: A skipped (took natively) what B ran lifted, and the stack pointer moves from case to
 * case, so a byte that an EARLIER call's scratch zone covered may differ now. g_hist is the union of the earlier calls' scratch zones (the
 * inflate state and the rest of the bss up to the stack, the stack below sp-0x60 down to 0x2000 bytes); this call's own zone is ez_dead (the
 * native's contract, tight). Strict, never masked by history: this call's output buffer and its stack slots [sp-0x60, sp+0x20) and
 * [sp-0xC0, sp-0xB0) (the quadwords the native replicates). */
static uint8_t g_hist[SPU_LS_SIZE]; static int g_strict_all; static uint32_t g_diffa[6];
static void hist_mark(uint32_t sp)
{
    for (uint32_t a = EZ_STATE_LO; a < EZ_STATE_HI; a++) g_hist[a] = 1;
    if (sp >= 0x2000 + 0x60 && sp < SPU_LS_SIZE) for (uint32_t a = sp - 0x2000; a < sp - 0x60; a++) g_hist[a] = 1;
}
static int strict_byte(const tcase* tc, uint32_t k)
{
    if (k >= tc->out_addr && k < tc->out_addr + tc->outsz) return 1;
    if (k >= tc->sp - 0x60 && k < tc->sp + 0x40) return 1;
    if (k >= tc->sp - 0xC0 && k < tc->sp - 0xB0) return 1;
    return 0;
}
/* the two stores compared: dead scratch skipped; returns the first differing address or -1 */
static long ls_diff(const spu_context* x, const spu_context* y, const tcase* tc, uint32_t* nbytes)
{
    long first = -1; uint32_t n = 0;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (!memcmp(x->ls_store + i, y->ls_store + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++) {
            if (x->ls_store[k] == y->ls_store[k]) continue;
            if (!g_strict_all && !strict_byte(tc, k) && (g_hist[k] || ez_dead(tc->sp, k))) continue;
            if (first < 0) first = k; if (n < 6) g_diffa[n] = k; n++;
        }
    }
    if (nbytes) *nbytes = n;
    return first;
}

/* ---- the lifted function's footprint: where one call writes, outside its output buffer (for the dead-scratch definition) ---- */
typedef struct { long stack_lo, stack_hi, state_lo, state_hi, runs; uint8_t other[SPU_LS_SIZE]; long other_n; uint64_t above; } fpx;
static fpx FP[3];
static void footprint_note(const tcase* tc, int cls, const uint8_t* before, const uint8_t* after)
{
    fpx* f = &FP[cls];
    if (!f->runs++) { f->stack_lo = 0x40000; f->stack_hi = -0x40000; f->state_lo = 0x40000; f->state_hi = 0; }
    const uint32_t sp = tc->sp;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (!memcmp(before + i, after + i, 16)) continue;
        for (uint32_t a = i; a < i + 16; a++) {
            if (before[a] == after[a]) continue;
            if (a >= tc->out_addr && a < tc->out_addr + tc->outsz) continue;
            if (a >= EZ_STATE_LO && a < EZ_STATE_HI) {
                if ((long)a < f->state_lo) f->state_lo = a;
                if ((long)a > f->state_hi) f->state_hi = a;
                f->other[a] |= 2;
            } else if (a >= sp - 0x2000 && a < sp + 0x40) {
                long rel = (long)a - (long)sp;
                if (rel < f->stack_lo) f->stack_lo = rel;
                if (rel > f->stack_hi) f->stack_hi = rel;
                if (rel >= 0 && rel < 64) f->above |= 1ull << rel;
            } else if (a >= EZ_STATE_LO && a < EZ_STATE_HI) {
                if ((long)a < f->state_lo) f->state_lo = a;
                if ((long)a > f->state_hi) f->state_hi = a;
                f->other[a] |= 2;
            } else { f->other[a] |= 1; f->other_n++; }
        }
    }
}
static int footprint_report(void)
{
    static const char* const nm[3] = { "returned 0", "returned nonzero", "print / assert / halt" };
    for (int c = 0; c < 3; c++) {
        fpx* f = &FP[c];
        if (!f->runs) continue;
        printf("   lifted footprint, calls that %s (%ld): stack bytes written from sp%+ld up to sp%+ld; inflate-state area 0x%lX..0x%lX; ", nm[c], f->runs,
               f->stack_lo, f->stack_hi, f->state_lo, f->state_hi);
        long cnt = 0; printf("elsewhere (outside the output, the stack and the state area): ");
        for (uint32_t a = 0, s = 0; a <= SPU_LS_SIZE; a++) {
            const int on = a < SPU_LS_SIZE && (f->other[a] & 1);
            if (on && !s) { s = a + 1; }
            if (!on && s) { printf("[0x%X..0x%X) ", s - 1, a); s = 0; cnt++; }
        }
        if (!cnt) printf("nothing");
        printf("\n");
        /* the state area: which part of it is used */
        long lo = -1; printf("      state-area bytes written, by 0x100 block:");
        for (uint32_t b = EZ_STATE_LO & ~0xFFu; b < EZ_STATE_HI; b += 0x100) {
            int any = 0; for (uint32_t a = b; a < b + 0x100 && a < SPU_LS_SIZE; a++) if (f->other[a] & 2) { any = 1; break; }
            if (any) { if (lo < 0) lo = b; } else if (lo >= 0) { printf(" [0x%lX..0x%X)", lo, b); lo = -1; }
        }
        if (lo >= 0) printf(" [0x%lX..0x%X)", lo, EZ_STATE_HI);
        printf("\n");
    }
    /* the native's contract against what the lifted code did on every call that returned 0: the replicated slots are all it writes above
     * sp (the link slot sp+0x10..0x1F), it goes no deeper than EZ_STACK_DEAD, its static scratch is the two areas ez_dead names, nothing else */
    int bad = 0;
    fpx* f = &FP[C_OK];
    if (f->runs) {
        if (f->stack_lo < -(long)EZ_STACK_DEAD) { printf("   CONTRACT: the lifted code wrote %ld bytes below sp, more than EZ_STACK_DEAD (%u)\n", -f->stack_lo, EZ_STACK_DEAD); bad++; }
        if (f->above & 0xFFFFull) { printf("   CONTRACT: the lifted code wrote sp+0..sp+0xF\n"); bad++; }
        if (f->above & ~0xFFFFFFFFull) { printf("   CONTRACT: the lifted code wrote at or above sp+0x20\n"); bad++; }
        if (f->stack_hi >= 0x20) { printf("   CONTRACT: the lifted code wrote up to sp+%ld\n", f->stack_hi); bad++; }
        for (uint32_t a = EZ_STATE_LO; a < EZ_STATE_HI; a++)
            if ((f->other[a] & 2) && !(a < EZ_STATE_DEAD || (a >= EZ_TEMP_LO && a < EZ_TEMP_HI))) { printf("   CONTRACT: the lifted code wrote 0x%X, outside the declared scratch\n", a); bad++; break; }
        if (f->other_n) { printf("   CONTRACT: the lifted code wrote %ld bytes outside the output, the stack and the state area\n", f->other_n); bad++; }
    }
    return bad;
}

static int g_stop_on_fail;
static void report(const char* what, const tcase* tc, const char* extra)
{
    fprintf(stderr, "FAIL %s [%s] in=0x%X insz=%u out=0x%X outsz=%u sp=0x%X canon=%d expect_ok=%d: %s\n", what, tc->gen, tc->in_addr, tc->insz,
            tc->out_addr, tc->outsz, tc->sp, tc->canonical, tc->expect_ok, extra);
}

static spu_context *CA, *CB;
static uint32_t g_case_no;

static const tcase* g_cur_tc;
static void watchdog(int sig)
{
    (void)sig;
    fprintf(stderr, "WATCHDOG: case %u [%s] did not finish in 20 s: in=0x%X insz=%u out=0x%X outsz=%u sp=0x%X\n", g_case_no, g_cur_tc ? g_cur_tc->gen : "?",
            g_cur_tc ? g_cur_tc->in_addr : 0, g_cur_tc ? g_cur_tc->insz : 0, g_cur_tc ? g_cur_tc->out_addr : 0, g_cur_tc ? g_cur_tc->outsz : 0, g_cur_tc ? g_cur_tc->sp : 0);
    _exit(3);
}
static void do_case(const tcase* tc)
{
    g_cur_tc = tc; alarm(20);
    S.cases++;
    g_case_no++;
    const uint32_t regseed = g_case_no;
    /* A layout the lifted code cannot run on safely (a buffer over the code / rodata, the inflate state and the bss, the stack zone, or past
     * the end of the store; a stack pointer too low for its zone): the lifted function would corrupt its own tables or never end, so it is not
     * run. The test is the native's decision alone, on a copy: it must DECLINE. */
    #define OVL(a, n, lo, hi) ((a) < (hi) && (a) + (uint64_t)(n) > (lo))
    const uint64_t ie = (uint64_t)tc->in_addr + tc->insz, oe = (uint64_t)tc->out_addr + tc->outsz;
    const int dangerous = ie > 0x40000 || oe > 0x40000 || (tc->sp & 0xF) || tc->sp < EZ_SP_LO + EZ_STACK_DEAD ||
        OVL(tc->in_addr, tc->insz, EZ_CODE_LO, EZ_CODE_HI) || OVL(tc->out_addr, tc->outsz, EZ_CODE_LO, EZ_CODE_HI) ||
        OVL(tc->in_addr, tc->insz, EZ_STATE_LO, EZ_STATE_HI) || OVL(tc->out_addr, tc->outsz, EZ_STATE_LO, EZ_STATE_HI) ||
        OVL(tc->in_addr, tc->insz, tc->sp - EZ_STACK_DEAD, tc->sp + 0x20) || OVL(tc->out_addr, tc->outsz, tc->sp - EZ_STACK_DEAD, tc->sp + 0x20);
    g_strict_all = 0;
    if (dangerous) {
        static uint8_t *keepA, *keepB;
        if (!keepA) { keepA = (uint8_t*)malloc(SPU_LS_SIZE + sizeof CA->gpr); keepB = (uint8_t*)malloc(SPU_LS_SIZE); }
        memcpy(keepA, CA->ls_store, SPU_LS_SIZE); memcpy(keepA + SPU_LS_SIZE, CA->gpr, sizeof CA->gpr); memcpy(keepB, CB->ls_store, SPU_LS_SIZE);
        setup_call(CA, CB, tc, regseed);
        unsigned why = 0;
        const int t = ez_model(CA, &why);
        if (t) { report("NATIVE-TOOK-UNSAFE-LAYOUT", tc, "the native took a call whose buffers or stack the lifted code cannot run on safely"); S.bad_took++; }
        S.dangerous++;
        memcpy(CA->ls_store, keepA, SPU_LS_SIZE); memcpy(CA->gpr, keepA + SPU_LS_SIZE, sizeof CA->gpr); memcpy(CB->ls_store, keepB, SPU_LS_SIZE);
        alarm(0);
        return;
    }
    setup_call(CA, CB, tc, regseed);
    if (!g_strict_all && chance(1, 3)) { poison(CA, tc->sp); S.poisons++; }
    static uint8_t* snap;
    if (!snap) snap = (uint8_t*)malloc(SPU_LS_SIZE);
    memcpy(snap, CB->ls_store, SPU_LS_SIZE);
    runres rb = run_one(CB, ref_spu_func_00003D80, 1);
    footprint_note(tc, rb.cls, snap, CB->ls_store);                 /* where the lifted call wrote */
    const char* eff = ez_effect; const unsigned ech = ez_effect_ch;
    S.dec_stream_before = s_st.declined[DECL_STREAM]; unsigned long long dec_before[DECL_N]; memcpy(dec_before, s_st.declined, sizeof dec_before);
    runres ra = run_one(CA, spu_0000_at_007FA100_spu_func_00003D80, 0);
    S.dec_stream_after = s_st.declined[DECL_STREAM]; int dec_why = -1; for (int q = 0; q < DECL_N; q++) if (s_st.declined[q] > dec_before[q]) dec_why = q;
    if (rb.cls == C_OK) S.ref_ok++; else if (rb.cls == C_NZ) S.ref_nz++; else S.ref_effect++;
    if (rb.cls == C_FX && (g_verbose || tc->expect_ok)) {          /* what the lifted code printed (the registers at the unwind) */
        const uint32_t fmt = CB->gpr[4]._u32[0] & 0x3FFFF;
        fprintf(stderr, "  [lifted effect: %s ch %u, r3=%X r4=%X r5=%d  fmt \"%.60s\"]\n", eff ? eff : "?", ech, CB->gpr[3]._u32[0],
                CB->gpr[4]._u32[0], (int)CB->gpr[5]._u32[0], (const char*)CB->ls_store + fmt);
    }
    char msg[256];
    const int took = ra.ran != 0;
    if (ra.ran > 1) { report("NATIVE-RAN-TWICE", tc, ""); S.bad_unexpected++; }
    if (took) {
        S.took++; S.bytes_in += tc->insz; S.bytes_out += tc->outsz;
        if (rb.cls != C_OK) { snprintf(msg, sizeof msg, "the native took a call the lifted code does not finish with 0 (lifted: %s %s ch %u, r3=%d, r1.w1=%d, trace %u)", k_rname[rb.cls], eff ? eff : "-", ech, (int)CB->gpr[3]._u32[0], (int)CB->gpr[1]._u32[1], g_trace_n[1]); report("TOOK-BAD-STREAM", tc, msg); S.bad_took++; return; }
        int reg = -1;
        for (int k = 0; k < 128 && reg < 0; k++) if ((k < 2 || k == 3 || k >= 80) && memcmp(&CA->gpr[k], &CB->gpr[k], 16)) reg = k;
        uint32_t nb = 0; long first = ls_diff(CA, CB, tc, &nb);
        if (reg >= 0 || first >= 0 || CA->pc != CB->pc || g_trace_n[0] || g_trace_n[1]) {
            snprintf(msg, sizeof msg, "register r%d, %u store bytes differ (first 0x%lX: native %02X lifted %02X), pc %X/%X, channel accesses native %u lifted %u", reg, nb, first,
                     first >= 0 ? CA->ls_store[first] : 0, first >= 0 ? CB->ls_store[first] : 0, CA->pc, CB->pc, g_trace_n[0], g_trace_n[1]);
            report("TOOK-DIFFERS", tc, msg); S.bad_took++;
        }
        S.ns_hook_took += ra.ns; S.ns_ref_ok += rb.ns; S.n_time++;
    } else {
        S.declined++;
        /* what declined: the run is the lifted code; everything must equal B's (the dead scratch aside) */
        int reg = -1, vol = -1;
        for (int k = 0; k < 128; k++) if (memcmp(&CA->gpr[k], &CB->gpr[k], 16)) { if (k < 2 || k == 3 || k >= 80) { if (reg < 0) reg = k; } else if (vol < 0) vol = k; }
        uint32_t nb = 0; long first = ls_diff(CA, CB, tc, &nb);
        const int tr_same = trace_same();
        if (reg >= 0 || first >= 0 || CA->pc != CB->pc || ra.cls != rb.cls || !tr_same) {
            snprintf(msg, sizeof msg, "declined run differs from the lifted run: class %s/%s register r%d, %u store bytes (first 0x%lX), pc %X/%X, channel trace %s (%u/%u entries)",
                     k_rname[ra.cls], k_rname[rb.cls], reg, nb, first, CA->pc, CB->pc, tr_same ? "same" : "DIFFERENT", g_trace_n[0], g_trace_n[1]);
            { size_t l = strlen(msg); for (uint32_t q = 0; q < nb && q < 6 && l + 24 < sizeof msg; q++) l += snprintf(msg + l, sizeof msg - l, " [sp%+ld]", (long)g_diffa[q] - (long)tc->sp); }
            report("DECLINE-CHANGED-STATE", tc, msg); S.bad_decl++;
        } else if (vol >= 0) {
            S.mism_vol++;
            static int shown;
            if (shown < 4 && g_verbose) {
                shown++; fprintf(stderr, "  [volatile registers differing between the two lifted runs (case %llu):", S.cases);
                for (int k = 2; k < 80; k++) if (memcmp(&CA->gpr[k], &CB->gpr[k], 16)) fprintf(stderr, " r%d(%X/%X)", k, CA->gpr[k]._u32[0], CB->gpr[k]._u32[0]);
                fprintf(stderr, "]\n");
            }
        }
        if (g_trace_n[1]) S.printed++;
        if (rb.cls == C_OK) {
            if (tc->canonical) { S.missed_canon++; static int shown_c; if (shown_c++ < 8) fprintf(stderr, "MISSED-CANONICAL [%s] in=0x%X insz=%u out=0x%X outsz=%u sp=0x%X: native declined (%s)\n", tc->gen, tc->in_addr, tc->insz, tc->out_addr, tc->outsz, tc->sp, dec_why >= 0 ? k_decl_name[dec_why] : "?"); } else S.missed_other++;
            /* the lifted code accepted a stream the native declined: say why (the host zlib's verdict on the same bytes) */
            if (S.dec_stream_after > S.dec_stream_before) {
                S.missed_stream++;
                static int shown;
                if (shown++ < 12) {
                    z_stream z; memset(&z, 0, sizeof z); inflateInit2(&z, -15);
                    uint8_t* tmp = (uint8_t*)malloc(tc->outsz + 16);
                    z.next_in = (Bytef*)tc->in; z.avail_in = tc->insz; z.next_out = tmp; z.avail_out = tc->outsz;
                    const int rr = inflate(&z, Z_FINISH);
                    fprintf(stderr, "MISSED (lifted returned 0, zlib %s did not take it) [%s] insz=%u outsz=%u: zlib ret %d msg \"%s\" total_out %lu avail_in %u\n", zlibVersion(), tc->gen, tc->insz, tc->outsz, rr, z.msg ? z.msg : "-", z.total_out, z.avail_in);
                    inflateEnd(&z); free(tmp);
                }
            }
        }
        if (tc->expect_ok && rb.cls != C_OK && (int32_t)CB->gpr[1]._u32[1] >= 0x800) {
            static int shown_g;
            if (shown_g++ < 6) {                                          /* what zlib says about the generator's stream, and its first bytes */
                z_stream z; memset(&z, 0, sizeof z); inflateInit2(&z, -15);
                uint8_t* tmp = (uint8_t*)malloc(tc->outsz + 16);
                z.next_in = (Bytef*)tc->in; z.avail_in = tc->insz; z.next_out = tmp; z.avail_out = tc->outsz;
                const int rr = inflate(&z, Z_FINISH);
                fprintf(stderr, "  [zlib %s on the generator's stream: ret %d msg \"%s\" total_out %lu of %u, avail_in %u; first bytes", zlibVersion(), rr, z.msg ? z.msg : "-", z.total_out, tc->outsz, z.avail_in);
                for (uint32_t q = 0; q < 12 && q < tc->insz; q++) fprintf(stderr, " %02X", tc->in[q]);
                fprintf(stderr, "; lifted r3=%d trace %u]\n", (int)CB->gpr[3]._u32[0], g_trace_n[1]);
                inflateEnd(&z); free(tmp);
            }
            report("GENERATOR-EXPECTED-OK", tc, "the lifted code did not return 0 on a stream the generator says is valid (generator or lifted bug)"); S.bad_unexpected++; }
    }
    hist_mark(tc->sp); alarm(0);
    { /* the code and rodata must still be the ELF's, in both machines (nothing here may write them) */
        static int reported;
        for (int m = 0; m < 2 && reported < 3; m++) {
            spu_context* c = m ? CB : CA;
            if (memcmp(c->ls_store + 0x3000, g_elf + 0x100, 0x9350)) {
                uint32_t k = 0; while (c->ls_store[0x3000 + k] == g_elf[0x100 + k]) k++;
                reported++; report(m ? "IMAGE-CORRUPTED-B(lifted)" : "IMAGE-CORRUPTED-A(native)", tc, ""); fprintf(stderr, "   first differing byte 0x%X (is %02X, ELF %02X)\n", 0x3000 + k, c->ls_store[0x3000 + k], g_elf[0x100 + k]);
                memcpy(c->ls_store + 0x3000, g_elf + 0x100, 0x9350); S.bad_unexpected++;
            }
        }
    }
    if (g_stop_on_fail && (S.bad_took || S.bad_decl || S.bad_unexpected)) { fprintf(stderr, "stopping at the first failure\n"); exit(1); }
}

/* ------------------------------------------------------------------------------------ generators */
static tcase canon_case(uint8_t* in, uint32_t insz, uint32_t outsz, const char* gen, int expect_ok)
{
    tcase t;
    t.in = in; t.insz = insz; t.outsz = outsz;
    t.in_addr = 0xC480u + rndn(128); t.out_addr = 0x1C500u + rndn(128);
    t.sp = 0x3FE40u - 16u * rndn(0x80);
    if (rndn(4) == 0) t.sp = 0x37400u + 16u * rndn(0x8BC);              /* anywhere in the stack area */
    t.canonical = 1; t.expect_ok = expect_ok; t.gen = gen;
    return t;
}
static void odd_layout(tcase* t)
{
    t->canonical = 0; t->expect_ok = 0;
    switch (rndn(12)) {
    case 0: t->in_addr = rndn(0x40000); break;
    case 1: t->out_addr = rndn(0x40000); break;
    case 2: t->in_addr = 0x3FFFFu - rndn(40); break;
    case 3: t->out_addr = 0x3FFFFu - rndn(40); break;
    case 4: t->out_addr = t->in_addr + rndn(t->insz + 8); break;                 /* overlapping */
    case 5: t->in_addr = t->out_addr + rndn(t->outsz + 8); break;
    case 6: t->out_addr = 0x34000u + rndn(0x3000); break;                        /* over the inflate state */
    case 7: t->in_addr = 0x2000u + rndn(0x9000); break;                          /* over the code / rodata */
    case 8: t->sp = (t->sp & ~0xFu) + 1 + rndn(15); break;                        /* misaligned sp */
    case 10: t->in_addr = 0; break;                                              /* NULL next_in with a non-empty input */
    case 11: t->out_addr = 0; break;                                             /* NULL next_out */
    default: t->sp = 0x30000u + 16u * rndn(0x500); break;                         /* sp low / high */
    }
    if (chance(1, 4)) t->in_addr = 0xC480u + rndn(0x1000) * 16;
    if (chance(1, 8)) t->out_addr = 0x3F000u + rndn(0x1000);
}

/* data makers */
static void make_data(uint8_t* d, size_t n, int kind)
{
    static const char* words[] = { "the ", "inFAMOUS ", "Cole ", "McGrath ", "blast ", "shard ", "city ", "New Marais ", "Empire ", "City ", "power ", "karma ", "\n", "0.0 ", "1.0 ", "texture/", "mesh_", "anim_", ".dds", ".psarc" };
    switch (kind) {
    case 0: for (size_t i = 0; i < n; i++) d[i] = (uint8_t)rnd(); break;                                       /* random */
    case 1: for (size_t i = 0; i < n; ) { const char* w = words[rndn(20)]; size_t l = strlen(w); for (size_t k = 0; k < l && i < n; k++) d[i++] = w[k]; } break;
    case 2: { size_t i = 0; while (i < n) { uint8_t b = (uint8_t)rnd(); size_t run = 1 + rndn(rndn(4) == 0 ? 3000 : 40); for (size_t k = 0; k < run && i < n; k++) d[i++] = b; } } break;
    case 3: { size_t per = 1 + rndn(rndn(3) ? 64 : 40000); for (size_t i = 0; i < n; i++) d[i] = i < per ? (uint8_t)rnd() : d[i - per]; } break;   /* periodic: long matches at distance per */
    case 4: memset(d, 0, n); break;
    case 5: for (size_t i = 0; i + 4 <= n; i += 4) { float f = (float)((int)rndn(2000) - 1000) / 8.0f; memcpy(d + i, &f, 4); } for (size_t i = n & ~3ull; i < n; i++) d[i] = 0; break;   /* float data */
    case 6: for (size_t i = 0; i < n; i++) d[i] = (uint8_t)(rndn(8) == 0 ? rnd() : (i >> (rndn(3))) + rndn(3)); break;
    case 7: { /* matches at edge distances: copy from 32767 / 32768 / 32769 back with 1-in-N noise */
        for (size_t i = 0; i < n; i++) d[i] = (uint8_t)rnd();
        size_t dists[] = { 1, 2, 3, 258, 259, 32767, 32768 };
        for (size_t i = 0; i < n; ) { size_t dd = dists[rndn(7)]; size_t l = 3 + rndn(300); for (size_t k = 0; k < l && i < n; k++, i++) if (i >= dd) d[i] = d[i - dd]; i += rndn(40); }
    } break;
    default: for (size_t i = 0; i < n; i++) d[i] = (uint8_t)(rnd() & 0x0F); break;
    }
}
static size_t pick_size(void)
{
    static const uint32_t edge[] = { 0, 1, 2, 3, 4, 5, 255, 256, 257, 258, 259, 260, 511, 512, 4095, 4096, 32767, 32768, 32769, 65535, 65536, 65537 };
    switch (rndn(6)) {
    case 0: return edge[rndn(22)] > 0x10000 ? 0x10000 : edge[rndn(22)];
    case 1: return rndn(300);
    case 2: return 0x10000 - rndn(100);
    case 3: return rndn(0x10001);
    default: return 1 + rndn(0x10000);
    }
}

/* a raw deflate stream of `data` by host zlib with random parameters */
static void deflate_raw(vec* out, const uint8_t* d, size_t n)
{
    z_stream z; memset(&z, 0, sizeof z);
    int level = rndn(12) == 0 ? 0 : (int)rndn(10);
    int strat = rndn(4) ? Z_DEFAULT_STRATEGY : (int)rndn(5);   /* 0 default, 1 filtered, 2 huffman only, 3 rle, 4 fixed */
    int wbits = rndn(4) ? 15 : 9 + (int)rndn(7);
    int mem = rndn(3) ? 8 : 1 + (int)rndn(9);
    if (deflateInit2(&z, level, Z_DEFLATED, -wbits, mem, strat) != Z_OK) { fprintf(stderr, "deflateInit2\n"); exit(2); }
    uint8_t chunk[70000];
    size_t pos = 0;
    const int multi = rndn(3) == 0;
    while (pos < n) {
        size_t step = multi ? 1 + rndn(n - pos) : n - pos;
        z.next_in = (Bytef*)d + pos; z.avail_in = (uInt)step;
        int flush = multi ? (int[]){ Z_NO_FLUSH, Z_SYNC_FLUSH, Z_FULL_FLUSH, Z_PARTIAL_FLUSH, Z_BLOCK }[rndn(5)] : Z_NO_FLUSH;
        if (multi && chance(1, 4)) {
            z.next_out = chunk; z.avail_out = sizeof chunk; z.next_in = (Bytef*)d + pos; z.avail_in = 0;
            deflateParams(&z, (int)rndn(10), (int)rndn(5));
            vpush(out, chunk, sizeof chunk - z.avail_out);
            z.next_in = (Bytef*)d + pos; z.avail_in = (uInt)step;
        }
        do { z.next_out = chunk; z.avail_out = sizeof chunk; deflate(&z, flush); vpush(out, chunk, sizeof chunk - z.avail_out); } while (z.avail_out == 0);
        pos += step;
    }
    int rc;
    do { z.next_out = chunk; z.avail_out = sizeof chunk; rc = deflate(&z, Z_FINISH); vpush(out, chunk, sizeof chunk - z.avail_out); } while (rc != Z_STREAM_END);
    deflateEnd(&z);
}

static uint8_t g_data[0x10200], g_scratch[0x10400];
static void gen_fuzz(unsigned long cases, int mutate)
{
    for (unsigned long c = 0; c < cases; c++) {
        size_t n = pick_size();
        make_data(g_data, n, (int)rndn(9));
        vec s = { 0 };
        deflate_raw(&s, g_data, n);
        uint32_t insz = (uint32_t)s.n, outsz = (uint32_t)n;
        int expect_ok = 1;
        if (chance(1, 5)) { for (int k = 0; k < 1 + (int)rndn(6); k++) vbyte(&s, (uint8_t)rnd()); }   /* a tail after the stream (the adler of a zlib wrapper, junk) */
        insz = (uint32_t)s.n;
        if (mutate) {
            expect_ok = 0;
            switch (rndn(10)) {
            case 0: case 1: for (int k = 0; k < 1 + (int)rndn(3); k++) s.p[rndn(s.n)] ^= (uint8_t)(1u << rndn(8)); break;
            case 2: for (int k = 0; k < 1 + (int)rndn(4); k++) s.p[rndn(s.n < 120 ? s.n : 120)] ^= (uint8_t)(1u << rndn(8)); break;   /* the header: trees */
            case 3: insz = (uint32_t)(s.n ? rndn(s.n) : 0); break;                            /* truncated */
            case 4: outsz = n ? outsz - 1 - rndn(n < 4 ? n : 4) : 1; break;                  /* output too small */
            case 5: outsz = outsz + 1 + rndn(4); break;                                       /* output too big */
            case 6: { size_t at = rndn(s.n); size_t l = rndn(8) + 1; for (size_t k = 0; k < l && at + k < s.n; k++) s.p[at + k] = (uint8_t)rnd(); } break;
            case 7: if (s.n > 2) { size_t at = rndn(s.n - 1); uint8_t t0 = s.p[at]; s.p[at] = s.p[at + 1]; s.p[at + 1] = t0; } break;
            case 9: if (s.n > 4) insz = (uint32_t)(s.n - 1 - rndn(3)); break;                 /* the last 1-3 bytes gone: the end-of-block code may be cut off with the output complete */
            default: s.p[rndn(s.n ? s.n : 1)] = (uint8_t)rnd(); break;
            }
            if (!s.n) { vbyte(&s, 0); insz = 1; }
        }
        tcase t = canon_case(s.p, insz, outsz, mutate ? "mut" : "fuzz", expect_ok && insz <= 0x10000);
        if (!mutate && chance(1, 6)) odd_layout(&t);
        if (!mutate && t.insz > 0x10000) { free(s.p); continue; }
        if (mutate && chance(1, 20)) odd_layout(&t);
        do_case(&t);
        free(s.p);
    }
}

/* ---- synthetic fixed-Huffman / stored streams ---- */
static void fixed_lit(bitw* w, int sym)             /* literal/length symbol 0..287 of the fixed code */
{
    if (sym < 144) puthuff(w, 0x30 + sym, 8);
    else if (sym < 256) puthuff(w, 0x190 + sym - 144, 9);
    else if (sym < 280) puthuff(w, sym - 256, 7);
    else puthuff(w, 0xC0 + sym - 280, 8);
}
static const uint16_t lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const uint8_t lext[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const uint8_t dext[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
static void fixed_match(bitw* w, int len, int dist)
{
    int ls = 0; while (ls < 28 && lbase[ls + 1] <= len) ls++;
    if (len == 258) ls = rndn(4) ? 28 : 27;                 /* 258 as code 285, or (the spec's other spelling) code 284 with all five extra bits */
    fixed_lit(w, 257 + ls); putbits(w, len - lbase[ls], lext[ls]);
    int ds = 0; while (ds < 29 && dbase[ds + 1] <= dist) ds++;
    puthuff(w, ds, 5); putbits(w, dist - dbase[ds], dext[ds]);
}
static void gen_synth(unsigned long cases)
{
    for (unsigned long c = 0; c < cases; c++) {
        bitw w; memset(&w, 0, sizeof w);
        uint8_t* ref = (uint8_t*)malloc(0x12000); size_t pos = 0;           /* what the stream decodes to (as far as it is valid) */
        int valid = 1;
        const int blocks = 1 + (int)rndn(4);
        for (int b = 0; b < blocks && valid; b++) {
            const int last = b == blocks - 1;
            if (rndn(5) == 0) {                                              /* stored block */
                putbits(&w, last, 1); putbits(&w, 0, 2); flushbits(&w);
                uint32_t len = rndn(4) == 0 ? rndn(3) : rndn(2000);
                if (pos + len > 0x10000) len = 0;
                uint32_t nlen = ~len & 0xFFFF;
                int bad = rndn(12) == 0;
                if (bad) { nlen ^= 1u << rndn(16); valid = 0; }
                putbits(&w, len, 16); putbits(&w, nlen, 16);
                for (uint32_t k = 0; k < len; k++) { uint8_t v = (uint8_t)rnd(); vbyte(&w.v, v); if (pos < 0x12000) ref[pos++] = v; }
                continue;
            }
            putbits(&w, last, 1); putbits(&w, 1, 2);                          /* fixed Huffman */
            const int items = rndn(6) == 0 ? 0 : 1 + rndn(400);
            for (int i = 0; i < items && valid; i++) {
                int kind = rndn(10);
                if (kind < 5 || pos == 0) { uint8_t v = (uint8_t)rnd(); fixed_lit(&w, v); ref[pos++] = v; }
                else {
                    int len = rndn(3) == 0 ? 258 - rndn(3) : 3 + rndn(rndn(2) ? 8 : 255);
                    int maxd = pos > 32768 ? 32768 : (int)pos;
                    int dist = rndn(3) == 0 ? maxd : 1 + (int)rndn(maxd);
                    if (rndn(40) == 0 && (int)pos + 1 <= 32768) { dist = (int)pos + 1 + (int)rndn(4 < 32768 - (int)pos ? 4 : 1); valid = 0; }   /* further back than the output reaches */
                    if (rndn(60) == 0) { fixed_lit(&w, 286 + rndn(2)); valid = 0; break; }          /* invalid length symbol */
                    if (rndn(60) == 0) { int ls = rndn(29); fixed_lit(&w, 257 + ls); putbits(&w, 0, lext[ls]); puthuff(&w, 30 + rndn(2), 5); valid = 0; break; }   /* invalid distance symbol */
                    if (pos + len > 0x10000) { fixed_lit(&w, 0x41); ref[pos++] = 0x41; continue; }
                    if (valid && dist <= (int)pos && dist <= 32768) { fixed_match(&w, len, dist); for (int k = 0; k < len; k++, pos++) ref[pos] = ref[pos - dist]; }
                    else { fixed_match(&w, len < 3 ? 3 : len, dist > 32768 ? 32768 : dist); valid = 0; }
                }
                if (pos >= 0x10000) break;
            }
            if (rndn(40) != 0) fixed_lit(&w, 256); else if (last) valid = 0;      /* end of block (sometimes missing) */
        }
        flushbits(&w);
        uint32_t outsz = (uint32_t)pos;
        if (!valid || rndn(15) == 0) { if (rndn(2)) outsz += 1 + rndn(3); else if (outsz) outsz -= 1 + rndn(outsz < 3 ? outsz : 3); valid = 0; }
        if (chance(1, 8)) vbyte(&w.v, (uint8_t)rnd());
        tcase t = canon_case(w.v.p, (uint32_t)w.v.n, outsz, "synth", 0);   /* expect_ok off: a few generator streams are invalid for both zlib and the lifted code (distance code) */
        if (chance(1, 16)) odd_layout(&t);
        do_case(&t);
        free(ref); free(w.v.p);
    }
}

/* ---- dynamic-block headers, hand built ---- */
static void gen_dyn(unsigned long cases)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    for (unsigned long c = 0; c < cases; c++) {
        bitw w; memset(&w, 0, sizeof w);
        const int last = 1;
        int hlit = rndn(8) == 0 ? 29 + (int)rndn(3) : (int)rndn(30);         /* nlen = hlit + 257 (> 286 invalid) */
        int hdist = rndn(8) == 0 ? 30 + (int)rndn(2) : (int)rndn(30);        /* ndist = hdist + 1 (> 30 invalid) */
        int hclen = rndn(3) ? 15 : (int)rndn(16);                            /* ncode = hclen + 4 */
        putbits(&w, last, 1); putbits(&w, 2, 2); putbits(&w, hlit, 5); putbits(&w, hdist, 5); putbits(&w, hclen, 4);
        int clen[19]; memset(clen, 0, sizeof clen);
        /* code length code: complete prefix code over a random subset (Kraft = 1), or damaged */
        { int nsym = 2 + (int)rndn(18); int len[19]; int used[19]; memset(used, 0, sizeof used);
          for (int k = 0; k < nsym; k++) used[rndn(19)] = 1;
          int ns = 0; for (int k = 0; k < 19; k++) ns += used[k];
          if (ns < 2) { used[0] = used[8] = 1; ns = 2; }
          /* lengths: start all at ceil(log2 ns), then split to make Kraft complete */
          int l0 = 1; while ((1 << l0) < ns) l0++;
          int idx[19], m = 0; for (int k = 0; k < 19; k++) if (used[k]) idx[m++] = k;
          for (int k = 0; k < m; k++) len[k] = l0;
          /* adjust lengths until the Kraft sum (in units of 2^-7) is exactly 128: a complete code */
          int sum; for (int tries = 0; tries < 200; tries++) {
              sum = 0; for (int k = 0; k < m; k++) sum += 128 >> len[k];
              if (sum == 128) break;
              int k = rndn(m);
              if (sum > 128 && len[k] < 7) len[k]++;
              else if (sum < 128 && len[k] > 1) len[k]--;
          }
          for (int k = 0; k < m; k++) clen[idx[k]] = len[k];
          if (rndn(4) == 0) clen[rndn(19)] = (int)rndn(8);                   /* damage: incomplete / over-subscribed */
        }
        for (int k = 0; k < hclen + 4; k++) putbits(&w, clen[order[k]], 3);
        /* canonical codes of the code length code */
        int cnt[8] = { 0 }; for (int k = 0; k < 19; k++) cnt[clen[k]]++; cnt[0] = 0;
        uint32_t next[9] = { 0 }, code = 0; for (int b = 1; b <= 7; b++) { code = (code + cnt[b - 1]) << 1; next[b] = code; }
        uint32_t cc[19]; for (int k = 0; k < 19; k++) cc[k] = clen[k] ? next[clen[k]]++ : 0;
        int total = hlit + 257 + hdist + 1;
        int nsent = 0, prev = -1, valid_syms = 0;
        for (int tries = 0; nsent < total + (rndn(20) == 0 ? 3 : 0) && tries < 700; tries++) {
            int s = rndn(19); if (!clen[s]) continue;
            if (s == 16 && prev < 0 && rndn(4)) continue;
            puthuff(&w, cc[s], clen[s]);
            if (s < 16) { nsent++; prev = s; valid_syms++; }
            else if (s == 16) { putbits(&w, rnd() & 3, 2); nsent += 3 + 0; }
            else if (s == 17) { putbits(&w, rnd() & 7, 3); nsent += 3; }
            else { putbits(&w, rnd() & 127, 7); nsent += 11; }
            if (rndn(5) == 0) nsent += 0;
        }
        for (int k = 0; k < 40; k++) putbits(&w, rnd() & 0xFFFF, 16);       /* whatever follows */
        flushbits(&w);
        tcase t = canon_case(w.v.p, (uint32_t)w.v.n, rndn(3) ? rndn(2000) : rndn(0x10001), "dyn", 0);
        do_case(&t);
        free(w.v.p);
    }
}

/* ---- dynamic blocks with valid, deliberately odd trees (and now and then a defect), the data really encoded ---- */
/* a prefix code over k symbols picked from n, as lengths (<= maxlen): complete (Kraft = 1) unless k == 1 (one code of length 1: incomplete) */
static void make_code(int* lens, int n, int k, int maxlen)
{
    int idx[320], nn = 0;
    for (int i = 0; i < n; i++) lens[i] = 0;
    if (k <= 0) return;
    for (int i = 0; i < n; i++) idx[nn++] = i;
    for (int i = n - 1; i > 0; i--) { int j = (int)rndn(i + 1); int t = idx[i]; idx[i] = idx[j]; idx[j] = t; }
    if (k == 1) { lens[idx[0]] = 1; return; }
    int L[320]; int m = 2; L[0] = L[1] = 1;                           /* split leaves until there are k */
    while (m < k) {
        int j = (int)rndn(m), tries = 0;
        while (L[j] >= maxlen && tries++ < 4 * m) j = (int)rndn(m);
        if (L[j] >= maxlen) { j = 0; while (j < m && L[j] >= maxlen) j++; if (j == m) break; }
        L[j]++; L[m++] = L[j];
    }
    for (int i = 0; i < m; i++) lens[idx[i]] = L[i];
}
static void canon_codes(const int* lens, int n, uint32_t* codes, int maxlen)
{
    int cnt[17] = { 0 }; uint32_t next[17] = { 0 };
    for (int i = 0; i < n; i++) cnt[lens[i]]++;
    cnt[0] = 0; uint32_t code = 0;
    for (int b = 1; b <= maxlen; b++) { code = (code + cnt[b - 1]) << 1; next[b] = code; }
    for (int i = 0; i < n; i++) codes[i] = lens[i] ? next[lens[i]]++ : 0;
}
static void gen_dynv(unsigned long cases)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    for (unsigned long c = 0; c < cases; c++) {
        int nlen = 257 + (int)rndn(rndn(8) ? 30 : 4), ndist = 1 + (int)rndn(30);
        int ll[320], dl[32];
        const int lk = rndn(10) == 0 ? 1 : 2 + (int)rndn(rndn(2) ? 8 : nlen - 1), dk = rndn(6) == 0 ? (rndn(2) ? 0 : 1) : 1 + (int)rndn(rndn(2) ? 4 : ndist);
        make_code(ll, nlen, lk > nlen ? nlen : lk, rndn(3) ? 15 : 3 + (int)rndn(12));
        if (!ll[256]) {                                         /* the end-of-block symbol must have a code: swap it in */
            int j = 0; while (j < nlen && !ll[j]) j++;
            if (j < nlen) { ll[256] = ll[j]; ll[j] = 0; }
        }
        make_code(dl, ndist, dk > ndist ? ndist : dk, rndn(3) ? 15 : 2 + (int)rndn(13));
        const int defect = rndn(7) == 0;
        if (defect) { if (rndn(2)) ll[rndn(nlen)] = (int)rndn(16); else dl[rndn(ndist)] = (int)rndn(16); }
        /* the code length sequence, run-length coded */
        int seq[400], sn = 0; for (int i = 0; i < nlen; i++) seq[sn++] = ll[i]; for (int i = 0; i < ndist; i++) seq[sn++] = dl[i];
        int sym[400], ext[400], extn[400], mn = 0;
        for (int i = 0; i < sn; ) {
            int v = seq[i], run = 1; while (i + run < sn && seq[i + run] == v) run++;
            if (v == 0 && run >= 11) { int r = run > 138 ? 138 : run; sym[mn] = 18; ext[mn] = r - 11; extn[mn++] = 7; i += r; }
            else if (v == 0 && run >= 3 && rndn(4)) { int r = run > 10 ? 10 : run; sym[mn] = 17; ext[mn] = r - 3; extn[mn++] = 3; i += r; }
            else if (v != 0 && run >= 4 && rndn(3)) { sym[mn] = v; ext[mn] = 0; extn[mn++] = 0; i++; int r = run - 1 > 6 ? 6 : run - 1; sym[mn] = 16; ext[mn] = r - 3; extn[mn++] = 2; i += r; }
            else { sym[mn] = v; ext[mn] = 0; extn[mn++] = 0; i++; }
        }
        int clen[19]; int used[19] = { 0 }; for (int i = 0; i < mn; i++) used[sym[i]] = 1;
        int ku = 0; for (int i = 0; i < 19; i++) ku += used[i];
        if (ku < 2) { used[(sym[0] + 1) % 19] = 1; ku++; }
        { int tmp[19]; make_code(tmp, 19, ku, 7); /* assign the lengths to the used symbols only */
          int pool[19], pn = 0; for (int i = 0; i < 19; i++) if (tmp[i]) pool[pn++] = tmp[i];
          for (int i = 0; i < 19; i++) clen[i] = 0; int q = 0; for (int i = 0; i < 19; i++) if (used[i]) clen[i] = pool[q++ % pn]; }
        /* the pool above is a permutation of a complete code's lengths: complete (Kraft = 1) when ku == pn */
        uint32_t ccode[19]; canon_codes(clen, 19, ccode, 7);
        bitw w; memset(&w, 0, sizeof w);
        int hclen = 15; while (hclen > 0 && !clen[order[hclen + 3]]) hclen--;   /* ncode - 4 */
        if (rndn(5) == 0 && hclen < 15) hclen += (int)rndn(16 - hclen);
        putbits(&w, 1, 1); putbits(&w, 2, 2); putbits(&w, nlen - 257, 5); putbits(&w, ndist - 1, 5); putbits(&w, hclen, 4);
        for (int k = 0; k < hclen + 4; k++) putbits(&w, clen[order[k]], 3);
        for (int i = 0; i < mn; i++) { puthuff(&w, ccode[sym[i]], clen[sym[i]]); if (extn[i]) putbits(&w, ext[i], extn[i]); }
        uint32_t lcode[320], dcode[32]; canon_codes(ll, nlen, lcode, 15); canon_codes(dl, ndist, dcode, 15);
        /* the data: literals and matches from the symbols that have codes; the output is tracked */
        uint8_t* ref = (uint8_t*)malloc(0x12000); size_t pos = 0; const int items = rndn(8) == 0 ? 0 : 1 + (int)rndn(600);
        for (int it = 0; it < items && pos < 0xF000; it++) {
            int s = (int)rndn(nlen);
            if (s == 256 || !ll[s]) continue;
            if (s < 256) { puthuff(&w, lcode[s], ll[s]); ref[pos++] = (uint8_t)s; continue; }
            if (s > 285) continue;
            const int ls = s - 257; int dsym = -1;
            for (int t = 0; t < 8 && dsym < 0; t++) { int q = (int)rndn(ndist); if (q < 30 && dl[q] && (size_t)dbase[q] <= pos) dsym = q; }
            if (dsym < 0) continue;
            int len = lbase[ls] + (lext[ls] ? (int)rndn(1u << lext[ls]) : 0); if (len > 258) len = 258;
            int dist = dbase[dsym] + (dext[dsym] ? (int)rndn(1u << dext[dsym]) : 0); if ((size_t)dist > pos) dist = (int)pos;
            if (dist < dbase[dsym]) continue;
            puthuff(&w, lcode[s], ll[s]); putbits(&w, len - lbase[ls] > (1 << lext[ls]) - 1 ? (1 << lext[ls]) - 1 : len - lbase[ls], lext[ls]);
            puthuff(&w, dcode[dsym], dl[dsym]); putbits(&w, dist - dbase[dsym], dext[dsym]);
            for (int k = 0; k < len; k++, pos++) ref[pos] = ref[pos - dist];
        }
        if (ll[256]) puthuff(&w, lcode[256], ll[256]);
        flushbits(&w);
        uint32_t outsz = (uint32_t)pos;
        if (rndn(12) == 0) outsz += rndn(2) ? 1 : (uint32_t)-1;
        tcase t = canon_case(w.v.p, (uint32_t)w.v.n, outsz, "dynv", 0);
        do_case(&t);
        free(ref); free(w.v.p);
    }
}

static void gen_rand(unsigned long cases)
{
    for (unsigned long c = 0; c < cases; c++) {
        uint32_t n = 1 + rndn(rndn(2) ? 64 : 3000);
        uint8_t buf[3100];
        for (uint32_t i = 0; i < n; i++) buf[i] = (uint8_t)rnd();
        if (rndn(2)) buf[0] = (buf[0] & ~7u) | (1u | (uint32_t)(rndn(3) << 1)) % 8;   /* BFINAL, a block type */
        tcase t = canon_case(buf, n, rndn(2) ? rndn(300) : rndn(0x10000), "rand", 0);
        do_case(&t);
    }
}

/* ---- real PSARC blocks ---- */
typedef struct { char* path; long off; uint32_t cs, us; } blk;
static blk* g_blk; static size_t g_nblk;
static void load_blocks(const char* tsv)
{
    FILE* f = fopen(tsv, "r"); if (!f) { perror(tsv); exit(2); }
    char line[1024]; size_t cap = 0;
    while (fgets(line, sizeof line, f)) {
        char* p[5]; int k = 0; char* s = line;
        for (; k < 5; k++) { p[k] = s; char* t = strchr(s, k < 4 ? '\t' : '\n'); if (!t) break; *t = 0; s = t + 1; }
        if (k < 5) continue;
        if (g_nblk == cap) { cap = cap * 2 + 1024; g_blk = (blk*)realloc(g_blk, cap * sizeof *g_blk); }
        g_blk[g_nblk].path = strdup(p[0]); g_blk[g_nblk].off = atol(p[1]); g_blk[g_nblk].cs = (uint32_t)atol(p[2]); g_blk[g_nblk].us = (uint32_t)atol(p[3]); g_nblk++;
    }
    fclose(f);
}
static int g_fd = -1; static char* g_fd_path;
static int read_block(const blk* b, uint8_t* dst)
{
    if (!g_fd_path || strcmp(g_fd_path, b->path)) { if (g_fd >= 0) close(g_fd); g_fd = open(b->path, O_RDONLY); free(g_fd_path); g_fd_path = strdup(b->path); }
    return g_fd >= 0 && pread(g_fd, dst, b->cs, b->off) == (ssize_t)b->cs;
}
static void gen_real(unsigned long cases)
{
    static uint8_t buf[0x10100];
    for (unsigned long c = 0; c < cases; c++) {
        const char* seq = getenv("EZ_SEQ");     /* EZ_SEQ=<first block>: every block in order, 8 variants each (case c = block c/8, variant c%8) */
        const blk* b = seq ? &g_blk[((unsigned long)atol(seq) + c / 8) % g_nblk] : &g_blk[rndn((uint32_t)g_nblk)];
        if (b->cs > 0x10100 || !read_block(b, buf)) continue;
        /* a PSARC block is a zlib stream: 2 header bytes, the deflate stream, 4 bytes adler32 */
        uint32_t v = c % 8;
        uint8_t* in = buf + 2; uint32_t insz = b->cs - 2; uint32_t outsz = b->us; int ok = 1; const char* g = "real";
        if (v == 1) insz = b->cs - 6;                                   /* without the trailer */
        else if (v == 2) { insz = b->cs - 2 - rndn(4); }
        else if (v == 3) { outsz = b->us - 1; ok = 0; g = "real-1"; }
        else if (v == 4) { outsz = b->us + 1; ok = 0; g = "real+1"; }
        else if (v == 5) { in = buf; insz = b->cs; ok = 0; g = "real-hdr"; }   /* the zlib header not skipped: not a raw stream */
        else if (v == 6) { insz = b->cs - 6 - (rndn(40) + 1); ok = 0; g = "real-cut"; }   /* cut into the stream */
        else if (v == 7) { uint8_t t0 = buf[2 + rndn(b->cs - 2)]; (void)t0; buf[2 + rndn(b->cs - 2)] ^= (uint8_t)(1u << rndn(8)); ok = 0; g = "real-flip"; }
        tcase t = canon_case(in, insz, outsz, g, ok);
        do_case(&t);
    }
}

/* ---- benchmark: lifted vs native on real blocks ---- */
static void bench(unsigned long cases)
{
    static uint8_t buf[0x10100];
    unsigned long long ns_ref = 0, ns_nat = 0, bytes_out = 0, bytes_in = 0, n = 0;
    for (unsigned long c = 0; c < cases; c++) {
        const blk* b = &g_blk[rndn((uint32_t)g_nblk)];
        if (b->cs > 0x10100 || !read_block(b, buf)) continue;
        tcase t = canon_case(buf + 2, b->cs - 2, b->us, "bench", 1);
        setup_call(CA, CB, &t, c);
        runres rb = run_one(CB, ref_spu_func_00003D80, 1);
        runres ra = run_one(CA, spu_0000_at_007FA100_spu_func_00003D80, 0);
        if (rb.cls != C_OK || ra.ran != 1) continue;
        ns_ref += rb.ns; ns_nat += ra.ns; bytes_out += b->us; bytes_in += b->cs - 2; n++;
    }
    printf("bench: %llu real blocks, %.1f MB compressed -> %.1f MB\n", n, bytes_in / 1e6, bytes_out / 1e6);
    printf("  lifted     %10.1f us/block  %8.2f MB/s output\n", ns_ref / 1e3 / n, bytes_out / (ns_ref / 1e3));
    printf("  hook+native%10.1f us/block  %8.2f MB/s output   (lifted / native = %.1fx)\n", ns_nat / 1e3 / n, bytes_out / (ns_nat / 1e3), (double)ns_ref / ns_nat);
}

/* ------------------------------------------------------------------------------------ main */
struct args { int argc; char** argv; int rc; };
static void* worker(void* p)
{
    struct args* a = (struct args*)p;
    const char* gen = a->argv[1];
    unsigned long cases = strtoul(a->argv[2], 0, 0);
    rs ^= strtoull(a->argv[3], 0, 0) * 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 8; i++) rnd();
    signal(SIGALRM, watchdog); g_verbose = getenv("EZ_VERBOSE") != 0; g_stop_on_fail = getenv("EZ_STOP") != 0; g_footprint = getenv("EZ_FOOTPRINT") ? atoi(getenv("EZ_FOOTPRINT")) : 0;
    _mm_setcsr(0xE040u | 0x1F80u);
    setenv("PS3_NATIVE_EDGEZLIB", getenv("EZ_MODE") ? getenv("EZ_MODE") : "1", 1);
    load_elf();
    spu_begin_image(1); spu_0000_at_007FA100_spu_recomp_register();     /* the lifted module as the Switch build has it (image 1) */
    spu_begin_image(2); ref_spu_recomp_register();                        /* the reference copy (its own image id: same addresses) */
    spu_begin_image(0);
    if (s_native_n != 1 || s_native[0].image_id != EZ_IMAGE || s_native[0].addr != EZ_INFLATE) {
        fprintf(stderr, "REGISTRATION: the constructor left %d table entries (want 1: image %d at 0x%X)\n", s_native_n, EZ_IMAGE, EZ_INFLATE);
        a->rc = 2; return 0;
    }
    rd_native_enable(1);
    CA = new_ctx(); CB = new_ctx();
    init_ctx(CA, 1); init_ctx(CB, 1); CB->image_id = 2;
    if (!strcmp(gen, "real") || !strcmp(gen, "bench")) {
        if (a->argc < 5) { fprintf(stderr, "needs blocks.tsv\n"); a->rc = 2; return 0; }
        load_blocks(a->argv[4]);
        fprintf(stderr, "%zu blocks\n", g_nblk);
    }
    const uint64_t t0 = now_ns_();
    if (!strcmp(gen, "real")) gen_real(cases);
    else if (!strcmp(gen, "bench")) { bench(cases); return 0; }
    else if (!strcmp(gen, "fuzz")) gen_fuzz(cases, 0);
    else if (!strcmp(gen, "mut")) gen_fuzz(cases, 1);
    else if (!strcmp(gen, "synth")) gen_synth(cases);
    else if (!strcmp(gen, "dyn")) gen_dyn(cases);
    else if (!strcmp(gen, "dynv")) gen_dynv(cases);
    else if (!strcmp(gen, "rand")) gen_rand(cases);
    else { fprintf(stderr, "unknown generator %s\n", gen); a->rc = 2; return 0; }
    const double secs = (now_ns_() - t0) / 1e9;
    printf("%s: cases %llu | native took %llu, declined %llu (lifted returned 0 in %llu of the %llu cases; nonzero %llu, effect/print %llu)\n", gen, S.cases,
           S.took, S.declined, S.ref_ok, S.cases, S.ref_nz, S.ref_effect);
    printf("   missed (lifted ok, native declined): canonical layout %llu, odd layout %llu (of them the stream was not taken by zlib: %llu) | decline reasons per thread: ", S.missed_canon, S.missed_other, S.missed_stream);
    for (int i = 0; i < DECL_N; i++) printf("%s %llu ", k_decl_name[i], s_st.declined[i]);
    printf("\n   poisoned scratch before %llu calls | declined runs that printed an error message (channel trace compared) %llu | declined runs whose only difference to the lifted run is a volatile register: %llu | unsafe layouts (native decision only) %llu\n", S.poisons, S.printed, S.mism_vol, S.dangerous);
    if (S.n_time) printf("   timing on taken cases: lifted %.1f us/call, hook+native %.1f us/call (ratio %.1fx)\n", S.ns_ref_ok / 1e3 / S.n_time, S.ns_hook_took / 1e3 / S.n_time,
                         (double)S.ns_ref_ok / (S.ns_hook_took ? S.ns_hook_took : 1));
    { const int fb = footprint_report(); if (fb) { S.bad_unexpected += fb; } }
    printf("   FAILURES: took-but-wrong %llu, decline-changed-state %llu, other %llu   (%.1f s)\n", S.bad_took, S.bad_decl, S.bad_unexpected, secs);
    if (s_mode == 2) { printf("   native check run (PS3_NATIVE_EDGEZLIB=2): compared %llu, differ %llu (registers %llu, local store %llu)\n", s_st.cmp, s_st.bad_all, s_st.bad_reg, s_st.bad_ls); if (s_st.bad_all) S.bad_unexpected++; }
    a->rc = (S.bad_took || S.bad_decl || S.bad_unexpected) ? 1 : 0;
    if (getenv("EZ_REQUIRE_TAKEN") && S.took == 0) { printf("   FAILURE: no case was taken by the native\n"); a->rc = 1; }
    return 0;
}

int main(int argc, char** argv)
{
    if (argc < 4) { fprintf(stderr, "usage: ez_harness <real|fuzz|mut|synth|dyn|rand|bench> <cases> <seed> [blocks.tsv]\n"); return 2; }
    struct args a = { argc, argv, 0 };
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 512u << 20);
    pthread_t th; pthread_create(&th, &at, worker, &a); pthread_join(th, 0);
    return a.rc;
}
