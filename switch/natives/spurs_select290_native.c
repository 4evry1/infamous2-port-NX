/* spurs_select290_native.c -- inFAMOUS 2 (BCES01143): the SPURS kernel's workload select function, libsre_spu_20380 (image 100) function 0x290,
 * natively. Switch build only (switch/natives/); written for this port, from the lifted text of the function.
 *
 * What the function is. The kernel (0x2868 and the libsre wrappers at 0x2320 / 0x4638) and every policy module's cellSpursModulePollStatus
 * (the WWS policy module's 0x35E0: `r3 = 1; bisl LS[0x1E4]`) call it through the kernel context's slot at LS 0x1E4 with r3 = 0 (the kernel
 * choosing the workload to run) or 1 (a policy module polling). It GETLLARs the 128-byte SPURS control line, computes the contention of the
 * 32 workloads, selects the workload with the highest priority weight that is runnable, signalled / flagged / has ready SPUs requested and
 * below its maximum contention (the current workload gets a small bonus; the lowest number wins a tie), updates the line (the contention
 * counts, the signal and flag it consumed), PUTLLCs it (a lost reservation runs it all again) and returns the workload number and the poll
 * status in r3 (and writes them to the kernel context at LS 0x1D0 / 0x1E0). It is the code behind libsre_spu_20380_spu_func_00000290
 * (0.9% of all busy samples, 1.5% of the SPU worker time in the city, run102).
 *
 * Two forms of it live here.
 *   DERIVED (mode 1, the default): s2_pre / s2_post below. The semantics of the lifted function, read off its statements (the derivation is in
 *   codex-work/2026-11-27/ksel-stall/RESULT.md section 4) and written as a few vector operations instead of the 680 NEON instructions the
 *   transcription compiles to. The two forms are the same function of (local store, r3): the proof is the differential against the lifted function
 *   through the real runtime (every channel operation and atomic in order, the whole local store, the registers, the guest line), 1.2 million
 *   scenarios, mutants, and a unit test of the pure pass against the transcription (RESULT.md section 6).
 *   TRANSCRIPTION (mode 2): the lifted statements of the function, copied one for one by switch/natives/spurs_kernel/gen_sel290.py into
 *   spurs_select290_body.inc with the register file in a local array; nothing rederived. It stays as the oracle and the fallback.
 *
 * Every channel operation, atomic and local-store write is the lifted function's, in the same order, through the runtime's own spu_wrch /
 * spu_rdch: GETLLAR (LSA 0x100, EA from LS 0x1C0 / 0x1C4, size 128, tag 0), the compute, the local-store writes that go into the line, PUTLLC, a
 * retry from the GETLLAR when the reservation was lost, and after the success the writes to LS 0x180 / 0x190 / 0x1D0. Registers: only r3 is
 * stored back. Every caller reads only r3 after the call (r0, r1 and r80.. are callee-saved and the function never writes them; the volatile
 * r2, r4..r79 are dead at all call sites: the kernel's 0x2868, the library wrappers of libsre_body_23680 / 2A180 / 21480 and the WWS policy
 * module's 0x35E0 were read for it, see codex-work/2026-11-26/spurs-kernel/RESULT.md section 8).
 * It declines (before it does anything) only a call with r1 not 16-byte aligned or without the kernel image's two shuffle-pattern quadwords at LS
 * 0x850 / 0x860 in the store: the lifted function's insertion masks and interleaves depend on both (the derived form is written for them).
 *
 * PS3_NATIVE_SPURS_SEL290: 1 the derived form, 0 (default) off (the lifted function), 2 the transcription, 3 a check run (every pass also runs
 * the lifted statements on a scratch copy of the local store and compares; on a difference it says so (first 12) and carries on with the
 * lifted result). PS3_SPU_NATIVE=0 turns every native rewrite off. A stats line about every 4096 calls on stderr: [spurs-sel290]. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_context.h"
#include "spu_helpers.h"

extern SPU_THREAD_LOCAL unsigned g_spu_native_ran;   /* spu_channels.c: calls a native rewrite took (the job replay then compares the ABI-visible registers only) */

typedef struct { unsigned long long calls, passes, declined, cmp, bad; } KCnt2;
static KCnt2 s_st2;
static _Thread_local KCnt2 t_st2;
static int s_mode2 = -1;                                   /* PS3_NATIVE_SPURS_SEL290 */
#define KADD2(f, n) __atomic_fetch_add(&(f), (n), __ATOMIC_RELAXED)

static void ksel290_flush(void)
{
    KCnt2* t = &t_st2;
    const unsigned long long was = KADD2(s_st2.calls, t->calls);
    KADD2(s_st2.passes, t->passes); KADD2(s_st2.declined, t->declined); KADD2(s_st2.cmp, t->cmp); KADD2(s_st2.bad, t->bad);
    const unsigned long long now = was + t->calls;
    memset(t, 0, sizeof *t);
    if ((was >> 12) != (now >> 12)) {
        fprintf(stderr, "[spurs-sel290] %llu calls, %llu GETLLAR passes, %llu declined (r1 not 16-aligned or the kernel image's patterns not in the store)",
                now, s_st2.passes, s_st2.declined);
        if (s_mode2 == 3) fprintf(stderr, "; check run: %llu passes compared, %llu differ", s_st2.cmp, s_st2.bad);
        fputc('\n', stderr);
    }
}

static __attribute__((noinline, cold)) void ksel290_init(void)
{
    const char* e = getenv("PS3_NATIVE_SPURS_SEL290");
    const int m = e && e[0] ? (e[0] >= '1' && e[0] <= '3' ? e[0] - '0' : 0) : 0;
    const char* g = getenv("PS3_SPU_NATIVE");
    const int off = g && g[0] == '0';
    int unset = -1;
    if (__atomic_compare_exchange_n(&s_mode2, &unset, off ? 0 : m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        fprintf(stderr, "[spurs-sel290] native SPURS kernel workload select (libsre image 100, 0x290): %s\n",
                off ? "off (PS3_SPU_NATIVE=0)" : m == 1 ? "on (derived)" : m == 2 ? "on (transcription of the lifted statements)" :
                m == 3 ? "check run against the lifted statements" : "off");
}

/* the kernel image's shuffle patterns at LS 0x850 / 0x860 (words as the SPU sees them) */
static inline u128 ksel290_q(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { u128 r; r._u32[0] = a; r._u32[1] = b; r._u32[2] = c; r._u32[3] = d; return r; }
#define KSEL290_K850 ksel290_q(0x00100212u, 0x04140616u, 0x08180A1Au, 0x0C1C0E1Eu)
#define KSEL290_K860 ksel290_q(0x01110313u, 0x05150717u, 0x09190B1Bu, 0x0D1D0F1Fu)
static inline int ksel290_consts_ok(const uint8_t* ls)
{
    static const uint8_t k[32] = { 0x00, 0x10, 0x02, 0x12, 0x04, 0x14, 0x06, 0x16, 0x08, 0x18, 0x0A, 0x1A, 0x0C, 0x1C, 0x0E, 0x1E,
                                   0x01, 0x11, 0x03, 0x13, 0x05, 0x15, 0x07, 0x17, 0x09, 0x19, 0x0B, 0x1B, 0x0D, 0x1D, 0x0F, 0x1F };
    return !memcmp(ls + 0x850, k, 32);
}

/* ================================================================================================ the transcription (mode 2, the oracle) */
#define passes (t_st2.passes)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-but-set-variable"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wuninitialized"
#pragma clang diagnostic ignored "-Wsometimes-uninitialized"
#pragma clang diagnostic ignored "-Wconditional-uninitialized"
static __attribute__((noinline)) int ksel290_body(spu_context* ctx)
{
#include "spurs_select290_body.inc"
}
/* the same statements as a pure function of a scratch context's local store (generated by tools/gen_ref290.py): for the check run */
static __attribute__((noinline, cold)) void sel290_ref_pass(spu_context* rc, u128 r3in, u128* r3out)
{
#include "spurs_select290_ref.inc"
}
#pragma clang diagnostic pop
#undef passes

/* ================================================================================================ the derived form */
typedef uint8_t  s2_v16 __attribute__((vector_size(16)));
typedef uint16_t s2_v8h __attribute__((vector_size(16)));
typedef uint32_t s2_v4w __attribute__((vector_size(16)));
typedef uint64_t s2_v2d __attribute__((vector_size(16)));

/* the two constants that are not a splat (the compiler keeps them in the merged constant pool or builds them from immediates; either way they are
 * loaded once per call) */
#define S2_BIT  ((s2_v16){ 0x80, 0x40, 0x20, 0x10, 8, 4, 2, 1, 0x80, 0x40, 0x20, 0x10, 8, 4, 2, 1 })
#define S2_IOTA ((s2_v16){ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 })

static inline uint32_t s2_be32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
static inline void s2_put32(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }
static inline s2_v16 s2_ld(const uint8_t* p) { s2_v16 v; memcpy(&v, p, 16); return v; }
static inline void s2_st(uint8_t* p, s2_v16 v) { memcpy(p, &v, 16); }
/* local-store bytes (SPU order) <-> the four words as values: the lifted code's spu_ls_read128 / write128 */
#define S2_SWAP(v) ((s2_v16)__builtin_shufflevector((s2_v16)(v), (s2_v16)(v), 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12))
static inline s2_v4w s2_words(s2_v16 b) { return (s2_v4w)S2_SWAP(b); }
/* lane i = 0xFF when bit (15 - i) of m is set: the lifted fsmb of the low halfword */
static inline s2_v16 s2_fsmb(uint32_t m)
{
    const uint8_t hi = (uint8_t)(m >> 8), lo = (uint8_t)m;
    const s2_v16 t = { hi, hi, hi, hi, hi, hi, hi, hi, lo, lo, lo, lo, lo, lo, lo, lo };
    const s2_v16 z = { 0 };
    return (s2_v16)((t & S2_BIT) != z);
}
static inline s2_v16 s2_splat(uint8_t b) { const s2_v16 v = { b, b, b, b, b, b, b, b, b, b, b, b, b, b, b, b }; return v; }

typedef struct {
    uint32_t sel;            /* the selected workload 0..15, or 32 (none / selected without looking) */
    uint32_t r3[4];          /* the returned register: {sel, status, 16, 16} or {32, 0, 0, 0} */
    s2_v16   onehot;         /* byte `sel` = 1, else all zero (the lifted g[8]) */
} S2Res;

/* One pass on the local store as the atomic read left it: every write that goes into the line (LS 0x100..0x17F) and the byte at LS 0x1EB.
 * ls: the base of a store (absolute addresses). arg: r3's preferred word. cur: the word at LS 0x1DC read before the first pass. */
static inline void s2_pre(uint8_t* ls, uint32_t arg, uint32_t cur, S2Res* o)
{
    const uint32_t sh = s2_be32(ls + 0x1C8) & 63u;
    const uint32_t m = sh < 32u ? 1u << sh : 0u;                                 /* this SPU's bit in the mask at line byte 0x72 */
    const s2_v4w A = s2_words(s2_ld(ls + 0x120)) - s2_words(s2_ld(ls + 0x180));  /* contention minus this SPU's own */
    const s2_v4w B = s2_words(s2_ld(ls + 0x130)) - s2_words(s2_ld(ls + 0x190));  /* pending minus this SPU's own pending */
    const uint32_t h2 = ls[0x172];
    s2_v16 oh = { 0 };
    uint32_t sel;
    if (h2 & m & 0xFFu) {                      /* selected without looking */
        ls[0x1EB] = 0;
        if (arg == 0 || cur == 32u) ls[0x172] = (uint8_t)(h2 & ~m);
        sel = 32;
        o->r3[0] = 32; o->r3[1] = 0; o->r3[2] = 0; o->r3[3] = 0;
    } else {
        const s2_v16 iota = S2_IOTA;
        const s2_v16 isCur = (s2_v16)(iota == s2_splat((uint8_t)(cur & 63u)));  /* the current workload's byte (only 0..15 can match) */
        /* contention per workload: A, plus (when polling) B without the current workload's byte */
        const s2_v4w D = arg == 0 ? (s2_v4w){ 0, 0, 0, 0 } : s2_words(S2_SWAP(B) & ~isCur);
        const s2_v4w Cw = A + D;
        const s2_v16 cont = S2_SWAP(Cw);
        const uint32_t flagword = s2_be32(ls + 0x16C);
        const uint32_t n = ls[0x177];
        const s2_v16 S = s2_fsmb((uint32_t)ls[0x170] << 8 | ls[0x171]);        /* signalled */
        const s2_v16 F = flagword == 0 ? (s2_v16)(iota == s2_splat((uint8_t)(n & 63u))) : (s2_v16){ 0 };   /* the flag receiver */
        const s2_v16 sf = S | F;
        const s2_v16 notRun = ~s2_fsmb((uint32_t)ls[0x1EC] << 8 | ls[0x1ED]);
        const s2_v16 R = s2_ld(ls + 0x100), I = s2_ld(ls + 0x110), P = s2_ld(ls + 0x1A0);
        const s2_v16 mx = s2_ld(ls + 0x150), lim = s2_ld(ls + 0x140), tab = s2_ld(ls + 0x220);
        const s2_v16 z = { 0 }, e8 = s2_splat(8);
        const s2_v16 req = __builtin_elementwise_min(R, e8) + __builtin_elementwise_min(I, e8);
        const s2_v16 rg = (s2_v16)(R > cont);                                  /* ready workers above the contention */
        const s2_v16 t1 = ~sf & (s2_v16)((R == z) | (req <= cont));
        const s2_v16 inel = notRun | (s2_v16)(P == z) | (s2_v16)(mx <= cont) | t1;
        const s2_v16 elig = ~inel;
        const s2_v16 Ak = elig & (((sf | rg) & s2_splat(0x80)) | (P & s2_splat(0x7F)));
        const s2_v4w X = (s2_v4w){ 0x08080808u, 0x08080808u, 0x08080808u, 0x08080808u } - Cw;
        const s2_v16 xs = S2_SWAP(X);                                          /* (8 - contention) bytes with the word borrows */
        const s2_v16 Bk = elig & ((isCur & s2_splat(0x80)) | ((s2_v16)((cont > z) & (lim > cont)) & s2_splat(0x40)) |
                                  ((xs & s2_splat(0x0F)) << 2) | ((s2_v16)(tab == s2_splat(ls[0x1DB])) & s2_splat(0x02)) | s2_splat(1));
        const s2_v8h k0 = (s2_v8h)__builtin_shufflevector(Bk, Ak, 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
        const s2_v8h k1 = (s2_v8h)__builtin_shufflevector(Bk, Ak, 8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
        const uint16_t kmax = __builtin_reduce_max(__builtin_elementwise_max(k0, k1));
        uint32_t idx = 16;
        s2_v16 stv = { 0 };
        if (kmax) {                            /* an eligible workload has bit 0 of its low key byte set: kmax == 0 means none */
            const s2_v8h mx16 = { kmax, kmax, kmax, kmax, kmax, kmax, kmax, kmax };
            const s2_v8h q0 = (s2_v8h)(k0 == mx16), q1 = (s2_v8h)(k1 == mx16);
            const s2_v16 w = __builtin_shufflevector((s2_v16)q0, (s2_v16)q1, 0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30);
            const s2_v2d d = (s2_v2d)w;
            idx = d[0] ? (uint32_t)__builtin_ctzll(d[0]) >> 3 : 8u + ((uint32_t)__builtin_ctzll(d[1]) >> 3);
            stv = (rg & s2_splat(1)) | (S & s2_splat(2)) | (F & s2_splat(4));
        }
        o->r3[0] = idx == 16 ? 32u : idx;
        o->r3[2] = idx == 16 ? 0u : 16u; o->r3[3] = o->r3[2];
        { uint8_t sb[16]; memcpy(sb, &stv, 16); o->r3[1] = idx == 16 ? 0u : sb[idx & 15]; }
        sel = o->r3[0];
        ls[0x1EB] = idx == 16;
        if (!(arg != 0 && cur != sel)) {       /* the select consumes its signal and flag (the kernel's own select, or a poll that picked the current workload) */
            if (sel < 16) {
                const uint16_t sg = (uint16_t)((uint32_t)ls[0x170] << 8 | ls[0x171]) & (uint16_t)~(0x8000u >> sel);
                ls[0x170] = (uint8_t)(sg >> 8); ls[0x171] = (uint8_t)sg;
            }
            if (sel == n && flagword != 0xFFFFFFFFu) s2_put32(ls + 0x16C, 0xFFFFFFFFu);
        }
        if (sel < 16) oh[sel] = 1;
    }
    o->sel = sel;
    o->onehot = oh;
    /* the contention words the select leaves in the line */
    const s2_v4w ohw = s2_words(oh);
    if (arg == 0) s2_st(ls + 0x120, S2_SWAP(A + ohw));
    s2_st(ls + 0x130, S2_SWAP((arg == 1 && sel != cur) ? B + ohw : B));
}

/* after a successful PUTLLC: the kernel's own copies */
static inline void s2_post(uint8_t* ls, uint32_t arg, uint32_t cur, const S2Res* o)
{
    const s2_v16 z = { 0 };
    s2_st(ls + 0x190, (arg == 1 && o->sel != cur) ? o->onehot : z);
    if (arg == 0) { s2_st(ls + 0x180, o->onehot); s2_put32(ls + 0x1DC, o->sel); }
}

static inline u128 s2_r3(const S2Res* o)
{
    u128 r;
    r._u32[0] = o->r3[0]; r._u32[1] = o->r3[1]; r._u32[2] = o->r3[2]; r._u32[3] = o->r3[3];
    return r;
}

/* ================================================================================================ the entry */
static inline void s2_getllar(spu_context* ctx, const uint8_t* ls, unsigned long long* passes)
{
    spu_wrch(ctx, MFC_LSA, spu_il(0x100));
    spu_wrch(ctx, MFC_EAH, spu_make_preferred_u32(s2_be32(ls + 0x1C0)));
    spu_wrch(ctx, MFC_EAL, spu_make_preferred_u32(s2_be32(ls + 0x1C4)));
    spu_wrch(ctx, MFC_Size, spu_il(128));
    spu_wrch(ctx, MFC_TagID, spu_il(0));
    spu_wrch(ctx, MFC_Cmd, spu_il(208));
    (void)spu_rdch(ctx, MFC_RdAtomicStat);
    spu_arch_fence();
    (*passes)++;
}
/* returns the PUTLLC status word (0 = stored) */
static inline uint32_t s2_putllc(spu_context* ctx, const uint8_t* ls)
{
    spu_arch_fence();
    spu_wrch(ctx, MFC_LSA, spu_il(0x100));
    spu_wrch(ctx, MFC_EAH, spu_make_preferred_u32(s2_be32(ls + 0x1C0)));
    spu_wrch(ctx, MFC_EAL, spu_make_preferred_u32(s2_be32(ls + 0x1C4)));
    spu_wrch(ctx, MFC_Size, spu_il(128));
    spu_wrch(ctx, MFC_TagID, spu_il(0));
    spu_wrch(ctx, MFC_Cmd, spu_il(180));
    return spu_rdch(ctx, MFC_RdAtomicStat)._u32[0];
}

static __attribute__((noinline)) int ksel290_derived(spu_context* ctx)
{
    uint8_t* const ls = SPU_LS_BASE(ctx);
    const uint32_t arg = ctx->gpr[3]._u32[0];
    const uint32_t cur = s2_be32(ls + 0x1DC);
    S2Res o;
    unsigned long long* const passes = &t_st2.passes;
    do {
        s2_getllar(ctx, ls, passes);
        s2_pre(ls, arg, cur, &o);
    } while (s2_putllc(ctx, ls) != 0);
    s2_post(ls, arg, cur, &o);
    ctx->gpr[3] = s2_r3(&o);
    return 1;
}

/* the check run: the derived pass on a scratch copy of the window, the lifted statements on another, compared; the lifted result is used */
static _Thread_local spu_context* t_ck_ref;
static _Thread_local uint8_t t_ck_win[0x240];

static unsigned long long s_ck_reports;
static __attribute__((noinline, cold)) void ksel290_check_report(const char* what, uint32_t where, uint32_t derived, uint32_t lifted)
{
    const unsigned long long nb = __atomic_add_fetch(&s_ck_reports, 1, __ATOMIC_RELAXED);
    if (nb <= 12) fprintf(stderr, "[spurs-sel290] check DIFFER #%llu: %s at LS 0x%03X (derived %02X, lifted %02X)\n", nb, what, where, derived, lifted);
}

static __attribute__((noinline, cold)) int ksel290_checked(spu_context* ctx)
{
    uint8_t* const ls = SPU_LS_BASE(ctx);
    const uint32_t arg = ctx->gpr[3]._u32[0];
    const uint32_t cur = s2_be32(ls + 0x1DC);
    if (!t_ck_ref) t_ck_ref = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~(size_t)63);
    spu_context* const rc = t_ck_ref;
    rc->ls = rc->ls_store;
    unsigned long long* const passes = &t_st2.passes;
    S2Res o;
    u128 r3ref;
    for (;;) {
        s2_getllar(ctx, ls, passes);
        memcpy(t_ck_win, ls, sizeof t_ck_win);                       /* the window as the atomic read left it */
        memcpy(rc->ls_store + 0x100, ls + 0x100, 0x140);
        sel290_ref_pass(rc, ctx->gpr[3], &r3ref);                    /* the lifted statements: every write, before and after the PUTLLC */
        s2_pre(t_ck_win, arg, cur, &o);                              /* the derived pass, on its own copy */
        {
            const S2Res o2 = o;
            uint8_t after[0x240]; memcpy(after, t_ck_win, sizeof after);
            s2_post(after, arg, cur, &o2);                           /* the writes after the PUTLLC, onto the same copy */
            t_st2.cmp++;
            int bad = 0;
            for (uint32_t i = 0x100; i < 0x240 && !bad; i++)
                if (after[i] != rc->ls_store[i]) { ksel290_check_report("local store", i, after[i], rc->ls_store[i]); bad = 1; t_st2.bad++; }
            if (!bad) {
                u128 r = s2_r3(&o2);
                if (memcmp(&r, &r3ref, 16)) { ksel290_check_report("r3", 0, r._u32[0], r3ref._u32[0]); bad = 1; t_st2.bad++; }
            }
        }
        memcpy(ls + 0x100, rc->ls_store + 0x100, 0x80);              /* the lifted result for the line ... */
        memcpy(ls + 0x1E0, rc->ls_store + 0x1E0, 0x10);              /* ... and the byte at 0x1EB */
        if (s2_putllc(ctx, ls) == 0) break;
    }
    memcpy(ls + 0x180, rc->ls_store + 0x180, 0x20);                  /* the writes after the PUTLLC (0x180, 0x190) ... */
    memcpy(ls + 0x1D0, rc->ls_store + 0x1D0, 0x10);                  /* ... and 0x1D0 */
    ctx->gpr[3] = r3ref;
    return 1;
}

/* 0 = off (the lifted function runs), 1 = done: r3 is the result, the caller continues at r0 (the hook's SPU_RET) */
int spurs_sel290_run(spu_context* ctx)
{
    int mode = __atomic_load_n(&s_mode2, __ATOMIC_RELAXED);
    if (__builtin_expect(mode < 0, 0)) { ksel290_init(); mode = __atomic_load_n(&s_mode2, __ATOMIC_ACQUIRE); }
    if (!mode) return 0;
    if (__builtin_expect(++t_st2.calls >= 256, 0)) ksel290_flush();
    if (__builtin_expect((ctx->gpr[1]._u32[0] & 15u) || !ksel290_consts_ok(SPU_LS_BASE(ctx)), 0)) { t_st2.declined++; return 0; }   /* not specialisable: the lifted function */
    const int r = __builtin_expect(mode == 1, 1) ? ksel290_derived(ctx) : mode == 2 ? ksel290_body(ctx) : ksel290_checked(ctx);
    g_spu_native_ran++;
    return r;
}
