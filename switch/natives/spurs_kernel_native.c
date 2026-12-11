/* spurs_kernel_native.c -- inFAMOUS 2 (BCES01143): the SPURS kernel's idle select loop, libsre_body_21480 (image 102) function
 * 0xCC8, natively. Switch build only (switch/natives/); written for this port, from the lifted text of the function, not from
 * another project.
 *
 * What the function is. The SPURS kernel calls it (kernel main 0x1230 / 0x13C4, link register 0x13FC, r3 = 0x100 the kernel
 * context) when this SPU has no workload to run. It loops:
 *   GETLLAR the 128-byte SPURS control line (EA = LS[0x1C0..0x1C7]) into LS 0x100..0x17F;
 *   decide from the line and the kernel's own tables whether a workload can be selected for this SPU (is it runnable, has it
 *   a priority, is its contention below the maximum, is it signalled / flagged / has ready SPUs requested);
 *   set (nothing selected, or the SPURS is shutting down) or clear (selected) this SPU's bit in the idle mask, the byte at
 *   line offset 0x73;
 *   when nothing was selected and the bit was already set: wait for the reservation-lost event (rdch SPU_RdEventStat, wrch
 *   SPU_WrEventAck) instead of writing the line;
 *   PUTLLC the line; a failed PUTLLC, or "nothing selected and not shutting down", runs the loop again;
 *   a selected workload returns to the kernel (bi $r0); the shutdown (popcount(idle mask) == the SPU count and the exit flag
 *   set) goes on at 0xA58, the kernel's exit path.
 * The lifted function computes, with 16-lane SIMD, a priority-weighted maximum over the 32 workloads and the lowest-numbered
 * workload with that weight; of all that the function uses ONE bit: whether any workload is eligible (an eligible workload has
 * a weight of at least 16, so the maximum is reached by an eligible workload; none eligible gives 0). The native evaluates
 * that predicate directly (spurs_kernel_ref.inc is the lifted statements, for the check run and the tests, and the checked
 * equivalence is in codex-work/2026-11-26/spurs-kernel).
 *
 * Exactness. Every channel operation of the lifted function is made, in the same order, with the same values, through the
 * runtime's own spu_wrch / spu_rdch (GETLLAR and PUTLLC are the runtime's lock-line code); the local store gets the same one
 * changed byte (line offset 0x73, written back as the quadword the lifted code rewrites); the function ends the way the lifted
 * one does (SPU_RET, or SPU_DIRECT to 0xA58, both in the hook). Registers: r0, r1, r80..r127 are not touched; r3 is left as it
 * was (the 0xA58 path needs it: the lifted code ends with ori r3, r38, the entry value); the volatile registers r2, r4..r79 are
 * not computed. A static read-before-write analysis of the lifted code (codex-work/2026-11-26/spurs-kernel/tools/deadregs.py,
 * receipts in out/deadregs.txt) finds no path that reads any of them: after the return (0x13FC -> 0x13C4 -> the select call
 * 0x2868 -> LS[0x1E4], which is the kernel image's 0x290, and that reads only r3) and from the 0xA58 exit chain nothing reads
 * r2, r4..r79 before writing it. The proof needs the call site (r0 == 0x13FC) and LS[0x1E4] == 0x290; the native tests both
 * before it does anything, and declines otherwise.
 *
 * What it declines (before it has made any operation; the lifted loop then runs): r0 != 0x13FC, r3 word 0 != 0x100, r1 not 16-byte
 * aligned, LS[0x1E4] != 0x290.
 *
 * PS3_NATIVE_SPURS_KSEL: 1 (default) on, 0 off (the lifted loop), 2 a check run: every pass also runs the lifted statements
 * (spurs_kernel_ref.inc) on the same local store and compares the decision, the idle-mask quadword and the wait; on a difference it
 * says so (first 12) and carries on with the lifted result. PS3_SPU_NATIVE=0 turns every native rewrite off. A stats line
 * about every 4096 calls on stderr: [spurs-ksel] (the counts are per thread, added up every 256 calls). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_context.h"
#include "spu_helpers.h"

#include "spurs_kernel_ref.inc"

extern SPU_THREAD_LOCAL unsigned g_spu_native_ran;   /* spu_channels.c: calls a native rewrite took (the job replay then compares the ABI-visible registers only) */

typedef uint8_t ksel_v16 __attribute__((vector_size(16)));

/* ---------------------------------------------------------------------------------- the decision */
static inline uint32_t ksel_be32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
static inline uint32_t ksel_be16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return __builtin_bswap16(v); }
static inline ksel_v16 ksel_ld(const uint8_t* p) { ksel_v16 v; memcpy(&v, p, 16); return v; }

/* lane i = 0xFF when bit (15 - i) of m is set: the lifted fsmb of a halfword */
static inline ksel_v16 ksel_lanes(uint32_t m)
{
    static const ksel_v16 bit = { 0x80, 0x40, 0x20, 0x10, 8, 4, 2, 1, 0x80, 0x40, 0x20, 0x10, 8, 4, 2, 1 };
    const uint8_t hi = (uint8_t)(m >> 8), lo = (uint8_t)m;
    const ksel_v16 t = { hi, hi, hi, hi, hi, hi, hi, hi, lo, lo, lo, lo, lo, lo, lo, lo };
    const ksel_v16 z = { 0 };
    return (ksel_v16)((t & bit) != z);
}

typedef struct { uint32_t sel, r12, wait; uint8_t b73; } ksel_dec;

/* One pass of the loop, on the local store as the atomic read left it. m: the low byte of this SPU's bit (1 << LS[0x1C8], 0 for
 * 8 and over: the lifted shl by the word, whose low byte is all the code uses). Pure: reads the store, writes nothing.
 *   sel  1 = a workload is selected (lifted label 0x111C), 0 = none (0x1208)
 *   r12  the word the exits test (1 = every SPU idle and the exit flag set)
 *   wait the pass waits for the reservation-lost event before it writes the line
 *   b73  the new idle-mask byte */
static inline void ksel_decide(const uint8_t* ls, uint32_t m, ksel_dec* d)
{
    const uint8_t* const H = ls + 0x170;           /* line offsets 0x70..0x7F */
    const uint32_t h2 = H[2], h3 = H[3], h4 = H[4], h6 = H[6], h7 = H[7];
    uint32_t sel = 1;
    if (!(m & h2)) {                               /* line byte 0x72 holds this SPU's bit: selected without looking */
        /* signalled workloads, 16 + 16 (line 0x70, 0x78), and the flag receiver (word at 0x6C zero: workload byte 0x77) */
        uint32_t sig_lo = ksel_be16(H), sig_hi = ksel_be16(H + 8);
        if (!ksel_be32(ls + 0x16C)) {
            const uint32_t n = h7 & 63u;
            if (n < 16u) sig_lo |= 0x8000u >> n;
            else if (n < 32u) sig_hi |= 0x8000u >> (n - 16u);
        }
        const ksel_v16 a = ksel_ld(ls + 0x100), b = ksel_ld(ls + 0x110), c = ksel_ld(ls + 0x120);
        const ksel_v16 e = ksel_ld(ls + 0x150), f = ksel_ld(ls + 0x1A0);
        const ksel_v16 z = { 0 };
        const ksel_v16 run1 = ksel_lanes(ksel_be16(ls + 0x1EC)), run2 = ksel_lanes(ksel_be16(ls + 0x1EE));
        const ksel_v16 slo = ksel_lanes(sig_lo);
        uint8_t any;
        if (!(h4 & 0x40)) {                        /* 16 workloads */
            const ksel_v16 eight = { 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8 };
            const ksel_v16 req = __builtin_elementwise_min(a, eight) + __builtin_elementwise_min(b, eight);   /* ready + idle requested, each capped at 8 */
            const ksel_v16 want = slo | (ksel_v16)((a != z) & (req > c));
            const ksel_v16 ok = run1 & (ksel_v16)(f != z) & (ksel_v16)(e > c) & want;
            any = __builtin_reduce_or(ok);
        } else {                                   /* 32 workloads: the low nibbles are workloads 0..15, the high nibbles 16..31 */
            const ksel_v16 nib = { 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15 };
            const ksel_v16 cl = c & nib, ch = c >> 4, el = e & nib, eh = e >> 4, fl = f & nib, fh = f >> 4;
            const ksel_v16 shi = ksel_lanes(sig_hi);
            const ksel_v16 lo = run1 & (ksel_v16)(fl != z) & (ksel_v16)(el > cl) & (slo | (ksel_v16)(a > cl));
            const ksel_v16 hi = run2 & (ksel_v16)(fh != z) & (ksel_v16)(eh > ch) & (shi | (ksel_v16)(b > ch));
            any = __builtin_reduce_or(lo | hi);
        }
        sel = any != 0;
    }
    const uint32_t r12 = (uint32_t)(__builtin_popcount(h3) == (int)h6) & (h4 >> 7);
    d->sel = sel;
    d->r12 = r12;
    d->wait = !sel && !r12 && (h3 & m);
    d->b73 = (uint8_t)((sel && !r12) ? (h3 & ~m) : (h3 | m));
}

/* ---------------------------------------------------------------------------------- entry, check run, stats */
/* Counters are per thread (plain increments on the call path: six SPU worker threads call this and a shared counter line would cost more than
 * the loop) and are added to the shared ones every 256 calls and when a thread ends a test. */
typedef struct { unsigned long long calls, native, passes, retries, waits, ret, a58, dec[4]; } KCnt;
typedef struct { unsigned long long calls, native, passes, retries, waits, ret, a58, dec[4], cmp, bad; } KStat;
static KStat s_st;
static _Thread_local KCnt t_st;
static _Thread_local u128 t_g[128];
static int s_mode = -1;                                    /* PS3_NATIVE_SPURS_KSEL */
#define KADD(f, n) __atomic_fetch_add(&(f), (n), __ATOMIC_RELAXED)

static void ksel_stats(unsigned long long n)
{
    fprintf(stderr, "[spurs-ksel] %llu calls: native %llu (passes %llu, retried %llu, event waits %llu, returned %llu, exit path %llu), "
            "declined r0 %llu r3 %llu r1 %llu LS[1E4] %llu", n, s_st.native, s_st.passes, s_st.retries, s_st.waits, s_st.ret, s_st.a58,
            s_st.dec[0], s_st.dec[1], s_st.dec[2], s_st.dec[3]);
    if (s_mode == 2) fprintf(stderr, "; check run: %llu passes compared, %llu differ", s_st.cmp, s_st.bad);
    fputc('\n', stderr);
}

/* this thread's counters into the shared ones; a stats line each time the shared call count passes a multiple of 4096 */
static void ksel_flush(void)
{
    KCnt* t = &t_st;
    const unsigned long long was = KADD(s_st.calls, t->calls);
    KADD(s_st.native, t->native); KADD(s_st.passes, t->passes); KADD(s_st.retries, t->retries); KADD(s_st.waits, t->waits);
    KADD(s_st.ret, t->ret); KADD(s_st.a58, t->a58);
    for (int i = 0; i < 4; i++) KADD(s_st.dec[i], t->dec[i]);
    const unsigned long long now = was + t->calls;
    memset(t, 0, sizeof *t);
    if ((was >> 12) != (now >> 12)) ksel_stats(now);
}

static __attribute__((noinline, cold)) void ksel_init(void)
{
    const char* e = getenv("PS3_NATIVE_SPURS_KSEL");
    const int m = e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : 1;
    const char* g = getenv("PS3_SPU_NATIVE");
    const int off = g && g[0] == '0';
    int unset = -1;
    if (__atomic_compare_exchange_n(&s_mode, &unset, off ? 0 : m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        fprintf(stderr, "[spurs-ksel] native SPURS kernel idle select loop (libsre image 102, 0xCC8): %s\n",
                off ? "off (PS3_SPU_NATIVE=0)" : m == 2 ? "check run against the lifted statements" : m ? "on" : "off");
}

/* the check run: the lifted statements of the pass on the same store, then the native's; 1 = they agree (what stays is the lifted result) */
static __attribute__((noinline)) int ksel_check_pass(spu_context* ctx, u128* g, uint32_t m, ksel_dec* d)
{
    uint8_t* const ls = SPU_LS_BASE(ctx);
    uint8_t q0[16], qref[16], qnat[16];
    memcpy(q0, ls + 0x170, 16);
    ksel_ref_out o;
    ksel_ref_pass(ctx, g, &o);                      /* the lifted statements: they write the idle-mask quadword */
    memcpy(qref, ls + 0x170, 16);
    memcpy(ls + 0x170, q0, 16);
    ksel_decide(ls, m, d);
    memcpy(qnat, q0, 16);
    qnat[3] = d->b73;
    const int same = o.sel == d->sel && o.r12 == d->r12 && (o.wait != 0) == (d->wait != 0) && !memcmp(qref, qnat, 16);
    KADD(s_st.cmp, 1);
    if (!same) {
        const unsigned long long nb = __atomic_add_fetch(&s_st.bad, 1, __ATOMIC_RELAXED);
        if (nb <= 12)
            fprintf(stderr, "[spurs-ksel] check DIFFER #%llu: lifted sel %u r12 %u wait %u byte73 %02X, native sel %u r12 %u wait %u byte73 %02X "
                    "(old %02X, m %02X)\n", nb, o.sel, o.r12, o.wait, qref[3], d->sel, d->r12, d->wait, d->b73, q0[3], m);
        d->sel = o.sel; d->r12 = o.r12; d->wait = o.wait != 0; d->b73 = qref[3];
    }
    memcpy(ls + 0x170, qref, 16);                   /* the lifted store (the same as the native's when they agree) */
    return same;
}

/* 0 = declined (nothing done), 1 = returns to the caller (bi $r0), 2 = continues at 0xA58 */
int spurs_ksel_run(spu_context* ctx)
{
    int mode = __atomic_load_n(&s_mode, __ATOMIC_RELAXED);
    if (__builtin_expect(mode < 0, 0)) { ksel_init(); mode = __atomic_load_n(&s_mode, __ATOMIC_ACQUIRE); }
    if (!mode) return 0;
    KCnt* const cnt = &t_st;
    if (__builtin_expect(++cnt->calls >= 256, 0)) ksel_flush();      /* this call is in the 256 */
    uint8_t* const ls = SPU_LS_BASE(ctx);
    if (ctx->gpr[0]._u32[0] != 0x13FCu) { cnt->dec[0]++; return 0; }
    if (ctx->gpr[3]._u32[0] != 0x100u) { cnt->dec[1]++; return 0; }
    if (ctx->gpr[1]._u32[0] & 15u) { cnt->dec[2]++; return 0; }
    if (ksel_be32(ls + 0x1E4) != 0x290u) { cnt->dec[3]++; return 0; }

    /* before the loop: the line's address (the quad at 0x1C0 as the lifted code reads it) and this SPU's bit */
    const uint32_t eah = ksel_be32(ls + 0x1C0), eal = ksel_be32(ls + 0x1C4);
    const uint32_t sh = ksel_be32(ls + 0x1C8) & 0x3Fu;
    const uint32_t m = sh < 32u ? ((1u << sh) & 0xFFu) : 0u;
    u128* const g = t_g;                            /* the check run's register file: thread-local, not on the stack of every call */
    if (__builtin_expect(mode == 2, 0)) { g[1] = ctx->gpr[1]; g[3] = ctx->gpr[3]; ksel_ref_init(ctx, g); }

    spu_wrch(ctx, SPU_WrEventMask, spu_il(1024));
    unsigned long long passes = 0, retries = 0, waits = 0;
    int ret;
    for (;;) {
        /* GETLLAR */
        spu_wrch(ctx, MFC_LSA, spu_il(0x100));
        spu_wrch(ctx, MFC_EAH, spu_make_preferred_u32(eah));
        spu_wrch(ctx, MFC_EAL, spu_make_preferred_u32(eal));
        spu_wrch(ctx, MFC_Size, spu_il(128));
        spu_wrch(ctx, MFC_TagID, spu_il(0));
        spu_wrch(ctx, MFC_Cmd, spu_il(208));
        (void)spu_rdch(ctx, MFC_RdAtomicStat);
        spu_arch_fence();
        passes++;

        ksel_dec d;
        if (__builtin_expect(mode == 2, 0)) (void)ksel_check_pass(ctx, g, m, &d);
        else {
            ksel_decide(ls, m, &d);
            ls[0x173] = d.b73;                      /* the lifted code rewrites the quadword at 0x170 with this byte changed */
        }
        if (d.wait) {                               /* idle already: wait for someone to change the line */
            (void)spu_rdch(ctx, SPU_RdEventStat);
            spu_wrch(ctx, SPU_WrEventAck, spu_il(1024));
            waits++;
        }
        spu_arch_fence();

        /* PUTLLC */
        spu_wrch(ctx, MFC_LSA, spu_il(0x100));
        spu_wrch(ctx, MFC_EAH, spu_make_preferred_u32(eah));
        spu_wrch(ctx, MFC_EAL, spu_make_preferred_u32(eal));
        spu_wrch(ctx, MFC_Size, spu_il(128));
        spu_wrch(ctx, MFC_TagID, spu_il(0));
        spu_wrch(ctx, MFC_Cmd, spu_il(180));
        if (spu_rdch(ctx, MFC_RdAtomicStat)._u32[0] != 0) { retries++; continue; }   /* the line changed under us */
        if (!d.sel && !d.r12) { retries++; continue; }                                /* nothing to run, not shutting down */
        ret = d.r12 ? 2 : 1;
        break;
    }
    g_spu_native_ran++;
    cnt->native++; cnt->passes += passes; cnt->retries += retries; cnt->waits += waits;
    if (ret == 1) cnt->ret++; else cnt->a58++;
    return ret;
}
