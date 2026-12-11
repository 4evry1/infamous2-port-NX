/* spurs_pm_native.c -- the SPURS WWS job-manager policy module's job-to-job window, natively. See spurs_pm_native.h and
 * codex-work/2026-11-20/spurs-pm-native/RESULT.md (the spec of every block below, with the lifted function it stands for).
 *
 * HOW IT IS BUILT. Each block is the lifted code of the same LS address (wwsjob_pm_at_008E5B00_spu_func_XXXXXXXX), statement
 * for statement, with the register file in locals and the calls and returns of the policy module's blocks turned into straight
 * code: same helper operations (spu_helpers.h), same local-store stores in the same order, same channel operations (spu_wrch /
 * spu_rdch / spu_rchcnt, so the recorder, the replay and the coherency/jobwait hooks of the runtime see what they saw from
 * the lifted code), same MFC atomics. What it leaves out is the work whose result nothing reads: registers r11..r79 at the job
 * call (the job's arguments are r3..r10), the SPU_DIRECT/drain/host_depth bookkeeping between blocks.
 *
 * WHAT IT TAKES. The window the lifted code walks as   3218 job-end trace -> 25D0 -> 2C20 -> 2C30 (wait tag 5) -> 3230 release
 * loop -> 32CC -> 32E8 completion walk of the slot (buffer waits 2DF8, the completion counter's GETLLAR/PUTLLC, dependency
 * decrements 2540) -> [state 2: the command interpreter 2D38] -> loop head 2BD8 -> state 3: wait tag 1 -> 3148 prologue,
 * with the job manager's own tracing and the job-slot ring off. Anything else is declined BEFORE the first change (a journal
 * of the local-store stores and the MFC latch fields is rolled back), with a counted reason, and the lifted code runs.
 * Past the first atomic nothing can be declined, so what is left of the window is either native or a call of the lifted
 * function with the link the lifted caller used (the interpreter 2D38, the dependency decrement 2540, the spin 2CA8): the
 * same calls the lifted code makes, with the registers they read in ctx->gpr.
 *
 * NO SYSTEM REGISTERS are read here (only the clock_gettime of the stats, which libnx serves from cntpct_el0). */
#include "spu_context.h"
#include "spu_helpers.h"
#include "spurs_pm_native.h"
#include "spu_jobrec.h"
#include "../syscalls/ps3_jobwait.h"   /* PS3_JOBWAIT_NOTE_JOB: PS3_MAIN_JOBWAIT_WHO's job notes */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern void (*spu_lookup(uint32_t addr, int image_id))(spu_context*);
extern void (*spu_replace_function(int image_id, uint32_t addr, void (*fn)(spu_context*)))(spu_context*);
extern void spu_halt(spu_context* ctx);
extern void spu_indirect_branch(spu_context* ctx);
extern volatile int g_spu_jobrec_mode;
extern int spu_stack_hint_blocks_native(uint32_t addr, int image_id);   /* spu_channels.c (wws, fp3) */
uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel);
#if !(defined(SPU_LS_FASTPATH) && SPU_LS_FASTPATH)   /* spu_helpers.h declares them (and redirects them to the inline forms) for the lifted TUs' flags */
void spu_wrch(spu_context* ctx, uint32_t channel, u128 value);
u128 spu_rdch(spu_context* ctx, uint32_t channel);
#endif

#ifndef PM_MUTANT
#define PM_MUTANT 0       /* test builds only (host/build_mutants.sh): a deliberate defect at one site, the replay must fail */
#endif
#define PM_MUT(n) (PM_MUTANT == (n))
#define PM_IMG     3          /* the policy module's image id in the function registry */
#define PM_RET     0x3218u    /* the job manager's return point */
#define PM_J_MAX   192        /* journaled stores: 16 release + 3 prefix + 4 per walker entry, the walker has at most ~32 entries */

volatile int g_spu_pmnat = 0;
/* replay: the number of windows this thread took natively (spu_jobrec.c's end-of-window compare reads it) */
SPU_THREAD_LOCAL unsigned g_spu_pmnat_ran;

/* ------------------------------------------------------------------------------------------------ counters and logs */
enum {
    D_NONE = -1,
    D_RECORDER = 0,   /* a recorder / replay hook is armed and this is not a native replay */
    D_CTX,            /* LS is not the context's store, an interrupt save is armed, a trampoline is pending, interrupts on */
    D_EVMASK,         /* the tag-status event is enabled (the tag waits would raise it) */
    D_RETPC,          /* LS[0x1500] is not 0x2C20: the policy module was not entered from the loop 2C00 */
    D_SLOTPEND,       /* LS[0x12F0] >= 0: the loop head has a finished slot still pending (0x2C20 -> 0x32E8) */
    D_TRACE,          /* the job manager's own trace is on (LS[0x172] == 1): 3620 would PUT trace entries */
    D_RING,           /* the trace ring is on (LS[0xDD0] != 0): 2608 would write the ring and may flush it */
    D_STATE,          /* loadJobState (LS[0x12A0]) is not 2 or 3 */
    D_TAG5,           /* the job's DMA tag (5) is not complete at 2C30 */
    D_WALKPEND,       /* the completion walk found a buffer whose tag is not complete: the slot stays pending */
    D_JOURNAL,        /* more stores than the journal holds */
    D_HINT,           /* a stack-reset hint is set at a block the window would tail-call */
    D_N
};
static const char* const k_dname[D_N] = { "recorder-armed", "ctx-state", "event-mask-bit0", "return-pc!=2C20", "slot-pending",
                                          "trace-on", "ring-on", "state-not-2/3", "tag5-incomplete", "walk-buffer-pending",
                                          "journal-full", "stack-hint" };
enum { C_TAKEN, C_NOT_ENABLED, C_N };
static volatile long s_win_tried, s_win_taken, s_decl[D_N], s_job_native, s_deleg[4], s_fatal;
static volatile long long s_next_stat_ms, s_t0_ms;
static volatile int s_first_taken;
static SPU_THREAD_LOCAL int t_in_driver;
static SPU_THREAD_LOCAL unsigned t_tick;

static long long pm_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void pm_stats(long long now)
{
    fprintf(stderr, "[spurs-pm] COUNT t=%.0fs windows tried %ld | native %ld (jobs run by the driver %ld) | declined %ld:", now / 1000.0,
            __atomic_load_n(&s_win_tried, __ATOMIC_RELAXED), __atomic_load_n(&s_win_taken, __ATOMIC_RELAXED),
            __atomic_load_n(&s_job_native, __ATOMIC_RELAXED),
            __atomic_load_n(&s_win_tried, __ATOMIC_RELAXED) - __atomic_load_n(&s_win_taken, __ATOMIC_RELAXED));
    for (int i = 0; i < D_N; i++)
        if (s_decl[i]) fprintf(stderr, " %s %ld", k_dname[i], __atomic_load_n(&s_decl[i], __ATOMIC_RELAXED));
    fprintf(stderr, " | lifted calls made by native windows: interpreter 0x2D38 %ld, dep-decrement 0x2540 %ld, spin 0x2CA8 %ld, "
            "walk 0x32E8 %ld | FATAL %ld\n", __atomic_load_n(&s_deleg[0], __ATOMIC_RELAXED), __atomic_load_n(&s_deleg[1], __ATOMIC_RELAXED),
            __atomic_load_n(&s_deleg[2], __ATOMIC_RELAXED), __atomic_load_n(&s_deleg[3], __ATOMIC_RELAXED),
            __atomic_load_n(&s_fatal, __ATOMIC_RELAXED));
}

static void pm_tick(void)
{
    if (((++t_tick) & 255u) != 0) return;
    const long long now = pm_ms();
    long long next = __atomic_load_n(&s_next_stat_ms, __ATOMIC_RELAXED);
    if (!next) { __atomic_compare_exchange_n(&s_next_stat_ms, &next, now + 10000, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED); return; }
    if (now >= next && __atomic_compare_exchange_n(&s_next_stat_ms, &next, now + 10000, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        pm_stats(now - s_t0_ms);
}

static void pm_final(void) { fprintf(stderr, "[spurs-pm] FINAL "); pm_stats(pm_ms() - s_t0_ms); }

static __attribute__((constructor)) void pm_init(void)
{
    const char* e = getenv("PS3_SPURS_NATIVE_PM");
    g_spu_pmnat = (e && e[0] && e[0] != '0') ? (int)strtol(e, 0, 0) & 3 : 0;
    if (g_spu_pmnat) { s_t0_ms = pm_ms(); g_spu_spursnat |= 4; atexit(pm_final); }   /* spu_indirect_branch's job-call gate and spu_jobrec_job_call test this word */
    if (g_spu_pmnat)
        fprintf(stderr, "[spurs-pm] PS3_SPURS_NATIVE_PM=%d: the policy module's job-to-job window runs natively when it can "
                "(LS 0x3218 -> next job call); a window it does not model is declined before any change and the lifted code runs. "
                "COUNT every 10 s; FIRST on the first native window; MISS on the first decline of each reason.\n", g_spu_pmnat);
}

static void pm_miss(spu_context* ctx, int reason, const uint8_t* ls)
{
    const long n = __atomic_add_fetch(&s_decl[reason], 1, __ATOMIC_RELAXED);
    if ((n & (n - 1)) == 0) {
        uint32_t w[6];
        const uint32_t a[6] = { 0x12A0, 0x12F0, 0x1500, 0x172, 0xDD0, 0x12D0 };
        for (int i = 0; i < 6; i++) { uint32_t v; memcpy(&v, ls + a[i], 4); w[i] = __builtin_bswap32(v); }
        fprintf(stderr, "[spurs-pm] MISS #%ld %s: spu=0x%X ovl=%d  LS[12A0]=%08X LS[12F0]=%08X LS[1500]=%08X LS[0172]=%08X LS[0DD0]=%08X "
                "LS[12D0]=%08X -> the lifted continuation runs\n", n, k_dname[reason], ctx->spu_id, ctx->resident_ovl, w[0], w[1], w[2], w[3], w[4], w[5]);
    }
}

/* ------------------------------------------------------------------------------------------------ channels */
/* The lifted code's inline channel forms (spu_helpers.h spu_wrch_inl / spu_rdch_inl), for a TU that is not built with the lifted
 * code's flags: with no recorder armed the MFC latch writes, the tag update, the command and the two MFC status reads do what
 * spu_wrch / spu_rdch would, minus the diagnostics checks of the generic functions (published by their first call:
 * g_spu_wrch_inline, g_spu_cmd_fast, g_spu_rdch_inline > 0). With a recorder or a replay armed every operation goes through the
 * generic functions, so the recorder sees exactly the lifted code's operation stream. */
extern int g_spu_wrch_inline, g_spu_cmd_fast, g_spu_rdch_inline;
#define PM_FLAG(f) __atomic_load_n(&(f), __ATOMIC_RELAXED)
void spu_mfc_cmd(spu_context* ctx, uint32_t cmd);
void spu_mfc_tag_update(spu_context* ctx, uint32_t v);
static inline void pm_wr(spu_context* ctx, uint32_t ch, u128 v)
{
    if (__builtin_expect(g_spu_jobrec_mode == 0, 1)) {
        const uint32_t x = v._u32[0];
        if (PM_FLAG(g_spu_cmd_fast) > 0) {
            if (ch == MFC_Cmd) { spu_mfc_cmd(ctx, x); return; }
            if (ch == MFC_WrTagUpdate) { spu_mfc_tag_update(ctx, x); return; }
        }
        if (PM_FLAG(g_spu_wrch_inline) > 0) {
            switch (ch) {
            case MFC_LSA:       ctx->mfc_lsa = x; return;
            case MFC_EAH:       ctx->mfc_eah = x; return;
            case MFC_EAL:       ctx->mfc_eal = x; return;
            case MFC_Size:      ctx->mfc_size = x; return;
            case MFC_TagID:     ctx->mfc_tag = x & 0x1F; return;
            case MFC_WrTagMask: ctx->mfc_tag_mask = x; return;
            default: break;
            }
        }
    }
    spu_wrch(ctx, ch, v);
}
static inline u128 pm_rd(spu_context* ctx, uint32_t ch)
{
    if (__builtin_expect(g_spu_jobrec_mode == 0 && PM_FLAG(g_spu_rdch_inline) > 0, 1) && (ch == MFC_RdTagStat || ch == MFC_RdAtomicStat))
        return spu_make_preferred_u32(ch == MFC_RdTagStat ? ctx->mfc_tag_status : ctx->atomic_stat);
    return spu_rdch(ctx, ch);
}
/* the count of MFC_WrTagUpdate (the tag-status update channel) is 1 in this runtime (spu_channel_count: every MFC channel) */
static inline uint32_t pm_rcnt(spu_context* ctx, uint32_t ch)
{
    if (__builtin_expect(g_spu_jobrec_mode == 0, 1) && ch == MFC_WrTagUpdate) return 1;
    return spu_rchcnt(ctx, ch);
}

/* ------------------------------------------------------------------------------------------------ LS access */
static inline u128 pm_ld(const uint8_t* ls, uint32_t a)
{
    u128 v;
    const uint8_t* p = ls + (a & SPU_LS_MASK & ~0xFu);
#if defined(__ARM_NEON)
    vst1q_u8(v._u8, vrev32q_u8(vld1q_u8(p)));
#else
    for (int i = 0; i < 4; i++) {
        uint32_t w; memcpy(&w, p + 4 * i, 4);
        v._u32[i] = __builtin_bswap32(w);
    }
#endif
    return v;
}
static inline void pm_stq(uint8_t* ls, uint32_t a, u128 v)
{
    uint8_t* p = ls + (a & SPU_LS_MASK & ~0xFu);
    for (int i = 0; i < 4; i++) {
        const uint32_t w = __builtin_bswap32(v._u32[i]);
        memcpy(p + 4 * i, &w, 4);
    }
}
static inline uint32_t pm_ldw(const uint8_t* ls, uint32_t a)
{
    uint32_t w; memcpy(&w, ls + (a & SPU_LS_MASK & ~3u), 4);
    return __builtin_bswap32(w);
}

typedef struct { uint32_t n, on; struct { uint32_t a; uint8_t old[16]; } e[PM_J_MAX]; } pm_journal;

#define PLD(a)       pm_ld(ls, (a))
#define PST(addr_, val_) do { const u128 _v = (val_); const uint32_t _ad = (addr_); \
                          if (J.on) { if (J.n >= PM_J_MAX) { reason = D_JOURNAL; goto decline; } \
                                      J.e[J.n].a = _ad & SPU_LS_MASK & ~0xFu; memcpy(J.e[J.n].old, ls + J.e[J.n].a, 16); J.n++; } \
                          pm_stq(ls, _ad, _v); } while (0)

/* the lifted 22A0: wait for the tags of mask R3 (WrTagUpdate 0, count, status, mask, update, status, compare) */
#define WAIT22A0() do { \
        R74 = spu_il(0); pm_wr(ctx, MFC_WrTagUpdate, R74); \
        do { R75 = spu_pref_u32(pm_rcnt(ctx, MFC_WrTagUpdate)); } while (R75._u32[0] == 0); \
        R75 = pm_rd(ctx, MFC_RdTagStat); pm_wr(ctx, MFC_WrTagMask, R3); pm_wr(ctx, MFC_WrTagUpdate, R74); \
        R74 = pm_rd(ctx, MFC_RdTagStat); R3 = spu_ceq(R74, R3); } while (0)

/* the lifted 3508 (job-end / job-start trace tag wait; 3580 -> 3620 with the trace off). R74 = the trace record address. */
#define DO3508() do { \
        R75 = spu_il(128); pm_wr(ctx, MFC_WrTagMask, R75); R75 = spu_il(2); pm_wr(ctx, MFC_WrTagUpdate, R75); \
        R75 = pm_rd(ctx, MFC_RdTagStat); R75 = spu_il(7); \
        PST(0x1620, R0); PST(0x1630, R3); R3 = spu_ai(R74, 0); PST(0x1640, R4); R4 = spu_ai(R75, 0); R0 = spu_link(0x3598); \
        pm_wr(ctx, MFC_TagID, R4); \
        L75_1 = PLD(0x170); L75_2 = spu_rotqbyi(L75_1, 2); L75_3 = spu_andi(L75_2, 255); R75 = spu_ceqi(L75_3, 1); \
        R4 = PLD(0x1640); R3 = PLD(0x1630); R0 = PLD(0x1620); } while (0)

/* the lifted 25D8 + 2608 with the ring off */
#define DO25D8() do { \
        R77 = spu_fsmbi(0x3000); R76 = spu_shli(R76, 13); R75 = spu_and(R77, R75); R77 = spu_rdch(ctx, SPU_RdDec); \
        L74_1 = spu_or(R74, R76); L76_2 = spu_fsmbi(0xF000); L74_3 = spu_rotqmbyi(L74_1, -2); R75 = spu_rotqmbyi(R75, -4); \
        L76_4 = spu_andc(L76_2, R77); R76 = spu_or(L76_4, L74_3); R74 = spu_or(R76, R75); \
        R77 = PLD(0xDD0); R76 = PLD(0xD80); R75 = PLD(R76._u32[0] + 0); } while (0)

/* the lifted 28A0: R3 = start, R4 = count -> R3 = mask of bits [start, start+count) below 128, R4 = the part from 128 up */
static inline void pm_28A0(u128* r3, u128* r4)
{
    u128 L4_1, L73_2, L74_3, L75_4, L76_5, L77_6, L74_7, L4_8, L75_9, L76_10, L74_11, L3_12, L4_13, L3_14;
    u128 R73, R74, R75, R76, R77, R78, R79;
    L4_1 = spu_a(*r4, *r3);
    L73_2 = spu_fsmbi(0xFFFF);
    L74_3 = spu_ai(*r3, -128);
    L75_4 = spu_sfi(L4_1, 128);
    L76_5 = spu_cgti(L74_3, -1);
    L77_6 = spu_cgti(L75_4, -1);
    L74_7 = spu_and(L74_3, L76_5);
    L4_8 = spu_sfi(L4_1, 256);
    L75_9 = spu_and(L77_6, L75_4);
    L76_10 = spu_sfi(L74_7, 7);
    R77 = spu_shlqbybi(L73_2, L4_8);
    R78 = spu_sfi(*r3, 7);
    R79 = spu_shlqbybi(L73_2, L75_9);
    L74_11 = spu_sfi(L74_7, 0);
    R76 = spu_rotqmbybi(L73_2, L76_10);
    L3_12 = spu_sfi(*r3, 0);
    R73 = spu_rotqmbybi(L73_2, R78);
    L4_13 = spu_shlqbi(R77, L4_8);
    R75 = spu_shlqbi(R79, L75_9);
    R74 = spu_rotqmbi(R76, L74_11);
    L3_14 = spu_rotqmbi(R73, PM_MUT(8) ? L4_13 : L3_12);
    *r4 = spu_and(R74, L4_13);
    *r3 = spu_and(L3_14, R75);
}

/* a call of a lifted function with the link the lifted caller used: what the lifted code does at a `brsl` */
typedef void (*pm_fn)(spu_context*);
static pm_fn s_fn_2D38, s_fn_2540, s_fn_2CA8, s_fn_32E8;
static inline void pm_call(spu_context* ctx, pm_fn f, uint32_t link, int which)
{
    __atomic_add_fetch(&s_deleg[which], 1, __ATOMIC_RELAXED);
    const int32_t _si = (int32_t)ctx->image_id;
    ctx->host_depth++; f(ctx); spu_drain_call(ctx, link); ctx->host_depth--; spu_img_restore(ctx, _si);
}

static int pm_resolve(void)
{
    static int s_state;   /* 0 not tried, -3 being resolved, 1 ok, -1 failed */
    int st = __atomic_load_n(&s_state, __ATOMIC_ACQUIRE);
    if (st > 0) return 1;
    if (st < 0 && st != -3) return 0;
    int zero = 0;
    if (st == 0 && __atomic_compare_exchange_n(&s_state, &zero, -3, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pm_fn a = spu_lookup(0x2D38u, PM_IMG), b = spu_lookup(0x2540u, PM_IMG), c = spu_lookup(0x2CA8u, PM_IMG), d = spu_lookup(0x32E8u, PM_IMG);
        int ok = a && b && c && d;
        /* SPU_DIRECT transfers of the window go through the hint table at every block; a hint on one of them would make the lifted
         * code call spu_check_stack_reset there, which the native does not. None is set in the game; refuse the native if one ever is.
         * (fp3, console run 136) With PS3_WWS_NATIVE set the table also has the bytes of the functions the GPU light / SSAO code swaps
         * (spu_replaced_hint_note), hashed by address alone: job 226's 0x4330 shares the byte of the window's 0x3330 and turned the window
         * off for the whole run. spu_stack_hint_blocks_native looks at what set the byte: a swap of another image or address does not
         * count, a stack-reset entry or a swap of image 3 at exactly this block does. Without PS3_WWS_NATIVE it is the byte, as before. */
        static const uint32_t k_blocks[] = { 0x2BD8, 0x2BE0, 0x2BF0, 0x2C00, 0x2C20, 0x2C30, 0x2CA8, 0x3230, 0x3258, 0x3268, 0x32CC, 0x32E4,
                                              0x32E8, 0x3330, 0x33C4, 0x3450, 0x2D38, 0x2540, 0x2DF8, 0x2E34, 0x1650, 0 };
        int hint = 0;
        for (int i = 0; k_blocks[i]; i++) if (spu_stack_hint_blocks_native(k_blocks[i], PM_IMG)) hint = 1;
        if (ok && !hint) { s_fn_2D38 = a; s_fn_2540 = b; s_fn_2CA8 = c; s_fn_32E8 = d; }
        else fprintf(stderr, "[spurs-pm] the native window is OFF: %s\n", hint ? "a stack-reset hint is set at a window block" :
                     "a lifted policy-module function (0x2D38 0x2540 0x2CA8 0x32E8) is not registered for image 3");
        __atomic_store_n(&s_state, ok && !hint ? 1 : -1, __ATOMIC_RELEASE);
        return ok && !hint;
    }
    while ((st = __atomic_load_n(&s_state, __ATOMIC_ACQUIRE)) == -3) { struct timespec ts = { 0, 100000 }; nanosleep(&ts, 0); }
    return st > 0;
}

/* =================================================================================================================== */
/* THE WINDOW                                                                                                          */
/* =================================================================================================================== */
int spurs_pm_native_window(spu_context* ctx, int32_t si)
{
    uint8_t* const ls = ctx->ls_store;
    int reason = D_NONE;
    pm_journal J; J.n = 0; J.on = 1;
    __atomic_add_fetch(&s_win_tried, 1, __ATOMIC_RELAXED);
    pm_tick();
    if (!pm_resolve()) return 0;
    /* ---- preconditions (pure) ---- */
    if (ctx->ls != ctx->ls_store || ctx->irq_saved || ctx->tramp_fn || ctx->int_enable) { reason = D_CTX; goto early; }
    if (g_spu_jobrec_mode & ~SPU_JOBREC_REPLAY) { reason = D_RECORDER; goto early; }   /* a replay is the only hook mode a native may run under */
    if (ctx->event_mask & 1u) { reason = D_EVMASK; goto early; }
    if (pm_ldw(ls, 0x1500) != 0x2C20u) { reason = D_RETPC; goto early; }
    if ((int32_t)pm_ldw(ls, 0x12F0) >= 0) { reason = D_SLOTPEND; goto early; }
    if (ls[0x172] == 1) { reason = D_TRACE; goto early; }
    if (pm_ldw(ls, 0xDD0) != 0) { reason = D_RING; goto early; }
    { const uint32_t st = pm_ldw(ls, 0x12A0) & 0xFFFFu; if (st != 2 && st != 3) { reason = D_STATE; goto early; } }

    /* ---- the undo state of the latches the tag waits write ---- */
    const uint32_t sv_lsa = ctx->mfc_lsa, sv_eah = ctx->mfc_eah, sv_eal = ctx->mfc_eal, sv_size = ctx->mfc_size, sv_tag = ctx->mfc_tag,
                   sv_mask = ctx->mfc_tag_mask, sv_stat = ctx->mfc_tag_status, sv_aet = ctx->atomic_stat;
    const int32_t sv_img = ctx->image_id;

    u128 R0 = ctx->gpr[0], R1 = ctx->gpr[1], R2, R3 = ctx->gpr[3], R4 = ctx->gpr[4], R5, R6, R7, R8, R9, R10, R11, R12, R13, R14, R15, R16,
         R17, R18, R19, R20, R21, R74, R75, R76, R77, R78, R80 = ctx->gpr[80], R81 = ctx->gpr[81];
    u128 L74_1, L76_2, L74_3, L76_4, L75_1, L75_2, L75_3, L2_1, L3_4, L5_5, L3_6, L18_7, L15_8, L18_9, L80_2, L2_3, L80_10, L3_11, L80_12,
         L3_14, L80_13, L8_15, L11_16, L80_17, L0_18, L81_19, L2_20, L15_21, L16_22, L16_23, L3_24, L2_22, L3_2, L4_9, L0_4, L5_5b, L6_6,
         L7_7, L2_8, L2_11, L3_10, L0_12, L0_13, L6_14, L0_15, L0_16, L0_17;
    (void)R1; (void)sv_aet;

    ctx->image_id = ctx->module_img_a00 ? ctx->module_img_a00 : si;   /* the lifted caller's spu_img_restore */

    /* ---- 3218: the job's end -------------------------------------------------------------------------------- */
    R74 = spu_ila(0x15F0);
    R78 = spu_link(0x3220); DO3508();
    R74 = spu_il(8); R78 = spu_link(0x3228);
    R75 = spu_il(0); R76 = spu_fsmbi(0x0);           /* 25D0 */
    DO25D8();
    R5 = PLD(0x1500);                                 /* 3228: bi r5 -> 0x2C20 (pre-checked) */

    /* ---- 2C20 / 2C30 ----------------------------------------------------------------------------------------- */
    R0 = spu_il(11312);
    L2_1 = PLD(0x12F0); R2 = spu_cgti(L2_1, -1);      /* < 0 by the precondition */
    R3 = spu_il(PM_MUT(3) ? 64 : 32); R0 = PLD(0x12F0); R2 = spu_cgti(R0, -1); R4 = spu_link(0x2C40);
    WAIT22A0();
    R0 = spu_ila(0x2C20);
    if (R2._u32[0] != 0 || R3._u32[0] == 0) { reason = D_TAG5; goto decline; }
    R0 = spu_ila(0x2BD8);

    /* ---- 3230: release the job's buffer sets ------------------------------------------------------------------ */
    {
        u128 L0_1 = spu_il(-1);
        R2 = PLD(0x12E0); R4 = spu_il(0);
        if (!PM_MUT(2)) PST(0x12E0, L0_1);
        R0 = spu_il(PM_MUT(1) ? 15 : 16);
        PST(0x1300, R2);
        R6 = spu_shli(R2, 6);
        PST(0x12B0, R4);
        PST(0x12F0, R2);
        for (;;) {                                   /* 3268 / 3258 */
            u128 L2_1b, L4_2, L4_3, L2_4;
            L2_1b = spu_ila(0x8000);
            R7 = PLD(R6._u32[0] + 0xDF0);
            R0 = spu_ai(R0, -1);
            L4_2 = spu_rotqby(R7, R6);
            R8 = spu_and(L4_2, L2_1b);
            R9 = spu_cwd(R6, 0);
            R2 = spu_andc(L4_2, L2_1b);
            R5 = spu_rotqmbyi(R2, -1);
            R4 = spu_rotmi(R2, -16);
            if (R8._u16[0] != 0) {
                R5 = spu_andi(R5, 127);
                L4_3 = spu_andi(R4, 255);
                R3 = spu_rotmi(R2, -24);
                R4 = spu_mpy(L4_3, R5);
                L2_4 = spu_shufb(R2, R7, R9);
                PST(R6._u32[0] + 0xDF0, L2_4);
                R2 = PLD(0x1270);
                R7 = PLD(0x1280);
                pm_28A0(&R3, &R4);
                R2 = spu_andc(R2, R3);
                R7 = spu_andc(R7, R4);
                PST(0x1270, R2);
                PST(0x1280, R7);
            }
            R6 = spu_ai(R6, 4);                      /* 3258 */
            if (R0._u32[0] == 0) break;
        }
    }

    /* ---- 32CC -> 32E8: the completion walk of the slot ---------------------------------------------------------- */
    R0 = spu_link(0x32D0);
    L2_1 = PLD(0x12F0);
    PST(0x1580, R0);
    R0 = spu_shli(L2_1, 5);
    PST(0x1590, R80);
    L80_2 = spu_shli(L2_1, 6);
    PST(0x15A0, R81);
    R81 = spu_ila(0x1440);
    R3 = spu_ila(0xDF0);
    L2_3 = spu_shli(L2_1, 8);
    R7 = PLD(R81._u32[0] + R0._u32[0]);
    R80 = spu_a(L80_2, R3);
    R8 = spu_ai(R0, -1);
    R9 = spu_ila(0xEB0);
    R10 = PLD(0x1330);
    R2 = spu_ai(L2_3, -8);
    R11 = spu_fsmbi(0x0);
    R12 = spu_il(0);
    R13 = spu_rotqbyi(R7, 2);
w_3330:
    R2 = spu_ai(R2, 8);
    R3 = spu_fsmbi(0xFFF);
    R8 = spu_ai(R8, 1);
    R14 = PLD(R9._u32[0] + R2._u32[0]);
    R15 = spu_cgth(R13, R8);
    if (R15._u16[0] == 0) goto w_33C4;
    R15 = spu_rotqby(R14, R2);
    R16 = spu_cdd(R2, 0);
    R17 = spu_cgti(R15, -1);
    R18 = spu_rotqbyi(R15, 4);
    R19 = spu_and(R3, R15);
    if (R15._u32[0] == 0) goto w_3330;
    if (R17._u32[0] == 0) goto w_33B8;
    L3_4 = spu_andi(R18, 15);
    L5_5 = spu_ilhu(0x800);
    L3_6 = spu_shli(L3_4, 2);
    R17 = spu_and(R15, L5_5);
    L18_7 = spu_shlqbyi(L5_5, 12);
    R5 = spu_ori(R15, 0);
    R20 = PLD(R80._u32[0] + L3_6._u32[0]);
    L15_8 = spu_andc(R15, L18_7);
    L18_9 = spu_ilhu(0x4000);
    R21 = spu_shufb(L15_8, R14, R16);
    R15 = spu_and(L18_9, L15_8);
    R3 = spu_rotqby(R20, L3_6);
    R12 = spu_or(R12, R15);
    R18 = spu_andi(R3, 255);
    if (R17._u32[0] == 0) goto w_33B4;
    R4 = spu_sf(R18, R8);
    R6 = spu_link(0x33A8);
    {   /* 2DF8: the wait for the entry's tag and its bookkeeping (args R3, R4, R5, link R6) */
        u128 R69, R70, R71, R72, R73, L69_1;
        L69_1 = spu_rotmi(R5, -22);
        R70 = spu_rotqbyi(R3, 14);
        R71 = spu_ilhu(0x4000);
        R72 = spu_rotqbyi(R4, 0);
        R73 = spu_rotmi(R3, -24);
        R3 = spu_ila(0x1);
        R69 = spu_andi(L69_1, 31);
        if (R69._u32[0] != 0) {
            R3 = spu_shl(R3, PM_MUT(9) ? spu_ai(R69, 1) : R69);
            R4 = spu_link(0x2E20);
            WAIT22A0();
            R4 = spu_ila(0x2E34);
            if (R3._u32[0] == 0) goto d_ret;
            R5 = spu_and(R71, R5);
            R3 = spu_rotqmbyi(R69, 0);
            if (R5._u32[0] == 0) {                   /* 1650: give the tag back */
                L74_1 = spu_ila(0x1);
                L74_3 = spu_shl(L74_1, R3);
                R75 = PLD(0x1290);
                R74 = spu_andc(R75, L74_3);
                PST(0x1290, R74);
            }
        }
        R69 = PLD(0x1230);                            /* 2E34 */
        R4 = spu_andi(R70, 255);
        R70 = PLD(0x1240);
        R3 = spu_mpya(R4, R72, R73);
        pm_28A0(&R3, &R4);
        R5 = spu_andc(R69, R3);
        R3 = spu_fsmbi(0xFFFF);
        R4 = spu_andc(R70, R4);
        PST(0x1230, R5);
        PST(0x1240, R4);
    d_ret: ;
    }
    R11 = spu_orc(R11, R3);
    if (R3._u32[0] == 0) goto w_3330;
    PST(R9._u32[0] + R2._u32[0], R21);
w_33B4:
    if (R15._u32[0] != 0) goto w_3330;
w_33B8:
    R3 = spu_shufb(R19, R14, R16);
    PST(R9._u32[0] + R2._u32[0], R3);
    goto w_3330;
w_33C4:
    R2 = spu_fsmbi(0xF0FF);
    L80_10 = spu_ceqi(R12, 0);
    R8 = spu_fsm(R11);
    L3_11 = spu_fsmbi(0x300);
    L80_12 = spu_fsm(L80_10);
    R9 = spu_fsmbi(0x30);
    R11 = spu_andc(R2, R8);
    L80_13 = spu_and(L80_12, L3_11);
    L3_14 = spu_selb(R7, R9, R11);
    R80 = spu_andc(L3_14, L80_13);
    PST(R81._u32[0] + R0._u32[0], R80);
    R3 = spu_il(0);
    if (R8._u32[0] != 0) { reason = D_WALKPEND; goto decline; }   /* a buffer's tag is not complete: 34F8, the slot stays pending */
#ifdef PM_TEST_DECLINE_LATE
    reason = D_WALKPEND; goto decline;   /* test build: every window that reaches the commit point is declined instead, after its LS stores */
#endif
    L8_15 = PLD(R81._u32[0] + 0x0);
    R9 = spu_ila(0x80);
    L11_16 = PLD(R81._u32[0] + 0x20);
    L80_17 = spu_ai(R0, 16);
    L0_18 = PLD(R81._u32[0] + 0x40);
    R12 = spu_ila(0xFFFF);
    R80 = PLD(R81._u32[0] + L80_17._u32[0]);
    R13 = spu_il(208);
    PST(0x12F0, R2);
    L81_19 = spu_ceq(L8_15, R7);
    L2_20 = spu_rotqbyi(L8_15, 8);
    R8 = spu_ceq(L11_16, R7);
    R11 = spu_rotqbyi(L11_16, 8);
    R14 = spu_ceq(L0_18, R7);
    R0 = spu_rotqbyi(L0_18, 8);
    R10 = PM_MUT(4) ? R10 : spu_a(R10, R10);
    L15_21 = spu_andi(R7, 3);
    R2 = spu_selb(R12, L2_20, L81_19);
    R81 = spu_rotqbyi(R7, 12);
    R7 = spu_andi(R7, -128);
    R15 = spu_shli(L15_21, 4);
    /* ---- THE COMMIT: from the first MFC command on nothing can be taken back ---- */
    J.on = 0;
w_3450:
    R16 = spu_selb(R12, R11, R8);
    pm_wr(ctx, MFC_LSA, R9);
    R17 = spu_selb(R12, R0, R14);
    pm_wr(ctx, MFC_EAL, R7);
    R18 = spu_cgt(R2, R16);
    pm_wr(ctx, MFC_Cmd, R13);
    R19 = spu_il(PM_MUT(5) ? 176 : 180);
    R20 = pm_rd(ctx, MFC_RdAtomicStat);
    L16_22 = spu_selb(R2, R16, R18);
    R18 = PLD(R15._u32[0] + 0xC0);
    R20 = spu_cgt(L16_22, R17);
    R21 = spu_chd(R10, 4);
    L16_23 = spu_selb(L16_22, R17, R20);
    R16 = spu_shufb(L16_23, R18, R21);
    pm_wr(ctx, MFC_LSA, R9);
    pm_wr(ctx, MFC_EAL, R7);
    PST(R15._u32[0] + 0xC0, R16);
    pm_wr(ctx, MFC_Cmd, R19);
    R16 = pm_rd(ctx, MFC_RdAtomicStat);
    R16 = spu_andi(R16, 1);
    if (R16._u32[0] != 0) goto w_3450;
    R0 = spu_ila(0x34B8);
    if (R81._u32[0] == 0) goto w_34F4;
    R3 = spu_ori(R80, 0);
    if (R80._u32[0] != 0) { ctx->gpr[0] = R0; ctx->gpr[3] = PM_MUT(14) ? spu_ai(R3, 128) : R3; pm_call(ctx, s_fn_2540, 0x34B8u, 1); }
    R2 = spu_ceqi(R81, 1);
    R3 = spu_rotqbyi(R80, 4);
    if (R2._u32[0] != 0) goto w_34F4;
    R0 = spu_ila(0x34CC);
    if (R3._u32[0] != 0) { ctx->gpr[0] = R0; ctx->gpr[3] = R3; pm_call(ctx, s_fn_2540, 0x34CCu, 1); }
    R2 = spu_ceqi(R81, 2);
    R3 = spu_rotqbyi(R80, 8);
    if (R2._u32[0] != 0) goto w_34F4;
    R0 = spu_ila(0x34E0);
    if (R3._u32[0] != 0) { ctx->gpr[0] = R0; ctx->gpr[3] = R3; pm_call(ctx, s_fn_2540, 0x34E0u, 1); }
    R81 = spu_ceqi(R81, 3);
    L3_24 = spu_rotqbyi(R80, 12);
    R3 = spu_andc(L3_24, R81);
    R0 = spu_ila(0x34F4);
    if (R3._u32[0] != 0) { ctx->gpr[0] = R0; ctx->gpr[3] = R3; pm_call(ctx, s_fn_2540, 0x34F4u, 1); }
w_34F4:
    R3 = spu_ilh(0xFFFF);
    R0 = PLD(0x1580);                                 /* 34F8: the walk returns (restores r0, r80, r81) */
    R80 = PLD(0x1590);
    R81 = PLD(0x15A0);
    /* 32D0: R3 != 0 here (0xFFFF.. at 34F4) */
    R0 = spu_ila(0x32E4);
    L2_22 = PLD(0x12A0);
    R2 = spu_ceqhi(L2_22, 2);
    if (R2._u16[0] != 0) { ctx->gpr[0] = PM_MUT(13) ? spu_link(0x2C00) : R0; pm_call(ctx, s_fn_2D38, 0x32E4u, 0); }

    /* ---- 2BD8 / 2BE0 / 2BF0 / 2C00: the loop head --------------------------------------------------------------- */
    for (;;) {
        R2 = PLD(0x12A0);
        if (R2._u16[0] == 0) goto fatal;             /* 2C58: the idle path, unreachable from state 2 / 3 */
        for (;;) {
            R0 = spu_ila(0x2BF0);                    /* 2BE0 */
            L2_1 = PLD(0x12F0); R2 = spu_cgti(L2_1, -1);
            if (R2._u32[0] != 0) goto fatal;         /* a pending slot at the loop head: not after the walk */
            R0 = spu_ila(0x2C00);                    /* 2BF0 */
            L2_1 = PLD(0x12A0); R2 = spu_ceqhi(L2_1, 2);
            if (R2._u16[0] != 0) { ctx->gpr[0] = R0; pm_call(ctx, s_fn_2D38, 0x2C00u, 0); }
            R0 = spu_ila(0x2BE0);                    /* 2C00 */
            L2_1 = PLD(0x12A0); R2 = spu_ceqhi(L2_1, 3);
            if (R2._u16[0] != 0) {
                R3 = spu_il(2); R4 = spu_link(0x2C18);
                WAIT22A0();
                if (R3._u32[0] != 0) goto prologue;
            }
            ctx->gpr[0] = R0; pm_call(ctx, s_fn_2CA8, 0x2BE0u, 2);   /* 2CA8: the interrupt window, then back to 2BE0 */
        }
    }

    /* ---- 2C00 -> 3148: the next job's prologue ---------------------------------------------------------------- */
prologue:
    R0 = spu_link(0x2C20);
    {
        u128 L2_1p = spu_il(1);
        L3_2 = PLD(0x1400);
        u128 L4_3 = spu_il(-1);
        PST(0x1500, R0);
        L0_4 = PLD(0x1320);
        L5_5b = PLD(0x12D0);
        L6_6 = PLD(0xDC0);
        L7_7 = spu_fsmbi(0xF00);
        PST(0x12B0, L2_1p);
        PST(0x12D0, L4_3);
        L2_8 = spu_ila(0x1440);
        L4_9 = PLD(L0_4._u32[0] + 0x10);
        R8 = spu_roti(L5_5b, 5);
        PST(0x12E0, L5_5b);
        L3_10 = spu_roti(L3_2, 16);
        if (!PM_MUT(7)) PST(0x12A0, L7_7);
        PST(0x1390, L6_6);
        L2_11 = PLD(L2_8._u32[0] + R8._u32[0]);
        R5 = PM_MUT(6) ? spu_ai(spu_a(L4_9, L0_4), 16) : spu_a(L4_9, L0_4);
        R6 = spu_rotqbyi(L2_11, 8);
        R7 = spu_or(L3_10, R6);
        R4 = PLD(0x13D0);
        R3 = spu_ila(0x1330);
        PST(0x13A0, L2_11);
        PST(0x1340, R7);
        R74 = spu_il(7);
        L0_12 = PLD(L0_4._u32[0] + 0x0);
        R76 = spu_il(1);
        R75 = spu_ori(R6, 0);
        R2 = PLD(0x1550);
        R0 = spu_shli(L0_12, 7);
        R78 = spu_link(0x31C8);
        DO25D8();
        R74 = spu_shufb(R0, R0, R2);
        R78 = spu_link(0x31D0);
        R77 = PLD(0xDD0); R76 = PLD(0xD80); R75 = PLD(R76._u32[0] + 0);       /* 2608 again */
        L0_13 = PLD(0x1320);
        R2 = PLD(0x3820);
        L6_14 = spu_rotmi(L0_13, -2);
        L0_15 = PLD(L0_13._u32[0] + 0x0);
        R7 = PLD(0x15F0);
        R8 = PLD(0x15E0);
        R9 = spu_chd(R1, 14);
        R10 = spu_cdd(R1, 8);
        L0_16 = spu_roti(L0_15, 7);
        R6 = spu_shufb(L6_14, R8, R9);
        R0 = spu_shufb(L0_16, L0_16, R2);
        PST(0x15E0, R6);
        R74 = spu_ila(0x15E0);
        R78 = spu_link(0x3208);
        DO3508();
        R0 = spu_shufb(R0, R7, R10);
        PST(0x15F0, R0);
        spu_arch_fence();
        R0 = spu_link(0x3218);
    }
    (void)L0_17; (void)R11; (void)R12; (void)R13; (void)R14; (void)R16; (void)R17; (void)R18; (void)R19; (void)R20; (void)R21;
    (void)R15; (void)R77; (void)R78; (void)L2_20; (void)L81_19; (void)L80_12;

    /* ---- commit the registers the job (and the caller of the job) can see -------------------------------------- */
    ctx->gpr[0] = R0; ctx->gpr[2] = R2; ctx->gpr[3] = R3; ctx->gpr[4] = R4; ctx->gpr[5] = R5; ctx->gpr[6] = R6; ctx->gpr[7] = R7;
    ctx->gpr[8] = R8; ctx->gpr[9] = R9; ctx->gpr[10] = R10; ctx->gpr[74] = R74; ctx->gpr[75] = R75; ctx->gpr[76] = R76;
    ctx->gpr[77] = R77; ctx->gpr[78] = R78;
    ctx->gpr[80] = R80; ctx->gpr[81] = R81;
    ctx->pc = R5._u32[0];                            /* the lifted job call: ctx->pc = _tg */
    g_spu_pmnat_ran++;
    __atomic_add_fetch(&s_win_taken, 1, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&s_first_taken, __ATOMIC_RELAXED) && !__atomic_exchange_n(&s_first_taken, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "[spurs-pm] FIRST native window: spu=0x%X prev job ovl=%d, next job entry LS 0x%05X (the lifted continuation did "
                "this window until now)\n", ctx->spu_id, ctx->resident_ovl, ctx->pc & SPU_LS_MASK);
    return 1;

fatal:
    /* After the first atomic and not at a block the native or a lifted call can continue from: the loop head found a state the
     * preconditions exclude. Never seen; stop this SPU loudly rather than continue from an unknown state. */
    __atomic_add_fetch(&s_fatal, 1, __ATOMIC_RELAXED);
    fprintf(stderr, "[spurs-pm] FATAL spu=0x%X: loop head state LS[12A0]=%08X LS[12F0]=%08X after the completion walk (committed)\n",
            ctx->spu_id, pm_ldw(ls, 0x12A0), pm_ldw(ls, 0x12F0));
    spu_halt(ctx);
    return 1;

decline:
    /* nothing irreversible happened: roll the journal back and the MFC latches, the lifted continuation runs from 0x3218 */
    if (!J.on) {   /* cannot happen: the commit is the last statement before a path that has no decline */
        fprintf(stderr, "[spurs-pm] FATAL: decline after the commit (reason %d)\n", reason);
        spu_halt(ctx);
        return 1;
    }
    if (!PM_MUT(10)) while (J.n) { J.n--; memcpy(ls + J.e[J.n].a, J.e[J.n].old, 16); }
    if (!PM_MUT(11)) { ctx->mfc_lsa = sv_lsa; ctx->mfc_eah = sv_eah; ctx->mfc_eal = sv_eal; ctx->mfc_size = sv_size; ctx->mfc_tag = sv_tag;
    ctx->mfc_tag_mask = sv_mask; ctx->mfc_tag_status = sv_stat; ctx->image_id = sv_img; }
    pm_miss(ctx, reason, ls);
    return 0;

early:
    pm_miss(ctx, reason, ls);
    return 0;
}

/* =================================================================================================================== */
/* THE DRIVER                                                                                                          */
/* =================================================================================================================== */
int spurs_pm_native_enter(void) { if (t_in_driver) return 0; t_in_driver = 1; return 1; }
void spurs_pm_native_leave(void) { t_in_driver = 0; }

/* the lifted job-call statement of 0x3148 (bisle, then the caller's own drain, depth and image restore) */
static inline void pm_job_call(spu_context* ctx, int32_t si)
{
    ctx->int_enable = 1;
    ctx->host_depth++;
    spu_indirect_branch(ctx);
    spu_drain_call(ctx, PM_RET);
    PS3_JOBWAIT_NOTE_JOB(3, 0, 0);   /* PS3_MAIN_JOBWAIT_WHO: the job the wrapper's hook noted (phase 0) has returned */
    ctx->host_depth--;
    spu_img_restore(ctx, si);
}

void spurs_pm_native_after_job(spu_context* ctx, int32_t si)
{
    /* The job the wrapper ran has returned (pc 0x3218, the wrapper's drain done); the lifted caller's epilogue is next. Do it, run
     * windows and the jobs they prepare, and put the depth back before returning to the caller that will do it again. */
    ctx->host_depth--;
    spu_img_restore(ctx, si);
    while (spurs_pm_native_window(ctx, si)) {
        __atomic_add_fetch(&s_job_native, 1, __ATOMIC_RELAXED);
        pm_job_call(ctx, si);          /* reaches the wrapper through spu_indirect_branch: it sees the thread busy and lets the dispatch go on */
    }
    ctx->host_depth++;
}

/* replay of a policy-module window: the entry registered for LS 0x3218 */
static pm_fn s_cont_3218;
void spurs_pm_native_replay_entry(spu_context* ctx)
{
    const int32_t si = (int32_t)ctx->image_id;
    if (spurs_pm_native_window(ctx, si)) { pm_job_call(ctx, si); return; }
    if (s_cont_3218) s_cont_3218(ctx);
}

void spurs_pm_native_replay_register(void)
{
    if (s_cont_3218) return;   /* idempotent: a second call would take the native entry itself for the lifted continuation (an endless loop) */
    pm_fn old = spu_replace_function(PM_IMG, 0x3218u, spurs_pm_native_replay_entry);
    if (!old) old = spu_replace_function(0, 0x3218u, spurs_pm_native_replay_entry);
    if (old != spurs_pm_native_replay_entry) s_cont_3218 = old;
}
