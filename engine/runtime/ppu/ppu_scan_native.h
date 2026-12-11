/*
 * ppu_scan_native -- native bodies for the main thread's "is this SPU job done" scan (PS3_MAIN_SCAN_NATIVE)
 *
 * Included once by ppu_loader.cpp (after ppu_hook_call) and by the real-path test
 * (runtime/ppu/tests/scan/).  Needs the lifted ppu_recomp.h (the guest accessors: ppu_mm, vm_read*_mm, the page map).
 *
 * inFAMOUS 2 v1.04 polls its SPU jobs from game code in four lifted functions, all on MAIN:
 *
 *   func_0038ABF8(r3 object, r4 token)   one check.  The token is {s8 slot, u8 generation, u16 ticket}.  The object
 *       keeps the generation of its two sync rows (+0xB8, +0xD4) and the address of the sync block (+0x80).  No row
 *       with the token's generation: the token is stale = done.  Else row = sync + 0x40 + 16*i, a u16 header and
 *       seven u16 lane counters (one per SPU); done = min(lanes) >= ticket.  Returns 0 / 1 in r3.
 *   func_00032F24(r3 job)                status 1 running / 2 done: byte +0x66C counts the tokens, the token is at
 *       +0x610 (slot byte, -1 = none); slot -> object table[slot] (0x180 each) -> func_0038ABF8.  Done clears +0x66C.
 *       With the count 0 it runs a virtual call and two guest functions (declined: the lifted body does it).
 *   func_00323D8C(r3 entity)             +0x1D8 != 0 or +0x190 == 0: a virtual call (declined); else func_00032F24 on
 *       the job at +0x190; 2 = done -> the completion calls (declined: the lifted body does it).
 *   func_0029A8EC(r3 manager)            drain: walks the pending-token list (head at +0x40144, link at node +0x20,
 *       token at node +0x18) and completes the finished ones, and starts over until the list is empty.  It never
 *       sleeps: a busy wait on the SPU workers.
 *
 * The lifter leaves a hook slot at each entry (PPU_HOOK_FILE_EXTRA, switch/hooks-switch.txt; include/ps3emu/ppu_hooks.h).
 * A hook here either finishes the call natively or DECLINES: ppu_hook_call runs the lifted body, so everything it does
 * not handle is the lifted code, unchanged.  A native result is the lifted function's result exactly:
 *   - every register the lifted exits write back to the context, with the values they write (r3 result, r4, r5, r8, r9,
 *     r10 as func_0038ABF8 leaves them); every other register keeps its entry value, as in the lifted function;
 *   - every guest store, with the lifted function's value and address (the dead stack frames included: a game that
 *     reads a stale stack slot must see the same word), and the page-map / reservation protocol of vm_write*_mm;
 *   - the guest loads through the same accessors (vm_read*_mm: a pointer outside the inline range takes the
 *     out-of-line accessor), in the lifted order wherever an order is observable: the lane word read before the lwsync,
 *     the barrier (PPU_FENCE(acq_rel), a dmb ish on arm64: the same acquire the lifted loads have), then the rest of
 *     the row.  Lanes are read as ONE 16-byte load after the barrier (each lane is still one aligned halfword access).
 * What it must not be: a different order of a store and a load that touch the same word.  Loads the lifted code issues
 * between its frame stores are therefore tested against the frame (the whole span of the stack frames the lifted call
 * chain writes) and the call declines if one lands in it.
 *
 * Switches (read once, in ppu_scan_native_init, called from ppu_run):
 *   PS3_MAIN_SCAN_NATIVE=1           on.  Default OFF (until the hardware has run it): the slots stay empty, the lifted code
 *                                    runs as before, at the cost of a slot load and a branch per call
 *   PS3_MAIN_SCAN_NATIVE_FUNCS=<m>   1 func_0038ABF8, 2 func_00032F24, 4 func_00323D8C, 8 func_0029A8EC (default 15)
 *   PS3_MAIN_SCAN_NATIVE_LOG=<s>     seconds between counter lines (default 10, 0 = none)
 *   PS3_MAIN_SCAN_IDLE_SLEEP_US=<n>  func_0029A8EC only: while the drain finds nothing to complete, sleep n us between
 *                                    passes (after PS3_MAIN_SCAN_IDLE_SPIN passes, default 64) instead of re-scanning
 *                                    flat out.  Default 0 = never sleep.  A different CPU profile, the same results.
 *   PS3_MAIN_DRAIN_WAIT=<0|1>        the same wait for the LIFTED half of the drain (see "drain wait" below).  0 = off (the
 *                                    lifted drain spins, as before); 1 = on; unset = on exactly when PS3_MAIN_SCAN_IDLE_SLEEP_US > 0.
 *   PS3_MAIN_DRAIN_WAIT_US=<n>       sleep per pass once the drain has gone quiet (default: PS3_MAIN_SCAN_IDLE_SLEEP_US, or 50)
 *   PS3_MAIN_DRAIN_WAIT_SPIN=<n>     quiet passes before the first sleep (default 8)
 *   HZ_ANIM_LOD=<0|1|2>              rate LOD of the animation submit (see "Animation LOD" below).  0 = off (default: the count-0
 *                                    call is declined as before), 2 = shadow (decide and count, skip nothing), 1 = on.  Needs the
 *                                    hook of func_00032F24 (PS3_MAIN_SCAN_NATIVE=1, FUNCS with bit 2)
 *   HZ_ANIM_LOD_TIMEBASE_OK=<0|1>    1 = the clip time is known not to depend on this call.  HZ_ANIM_LOD=1 without it stays in
 *                                    shadow mode (logged once), so no run skips before the "[anim-lod]" counters said it is safe
 *   HZ_ANIM_LOD_NEAR_M=<m>           metres to Cole inside which a character is evaluated every tick (default 20)
 *   HZ_ANIM_LOD_FAR_M=<m>            metres beyond which it is evaluated every 4th tick; between NEAR and FAR every 2nd (default 50)
 *   HZ_ANIM_LOD_DEBUG_ALL=<0|1>      test only: every object except Cole's own at the half rate, whatever its distance
 *
 * Animation LOD.  func_00032F24 with the count 0 submits one Edge Animation job for one skeleton (the lifted body: a virtual call, the
 * tree build, the job submit).  The game has no distance test there: every animated entity gets a job every tick.  With the
 * LOD on, a count-0 call of an object that is far from Cole finishes natively with what the lifted function returns when it has no job
 * to submit (r3 = 2, r4 = job + 0x610) and writes nothing: the caller takes "pose ready" and runs its post-animation step on the pose of
 * the last evaluation.  It never skips an object more than 3 ticks in a row, never the first call of an object (a host table of 256
 * slots, keyed by the job address, checked against its owner and skeleton), never one whose last tick submitted nothing (token byte
 * 0xFF), never Cole's own, never with Cole absent, never with a guest word it cannot read.  A tick is a change of the game's frame stamp
 * ([[toc-0x7FE8]+4]); distance is owner + 0xE0 (the world matrix's translation, game units about 1 cm) to Cole + 0x1560.
 * Counters: the "[anim-lod]" line with the scan-native one.  Two numbers decide whether skipping can slow the game down: the clip
 * time is a per-call accumulator (func_0002E644, reached only through func_000323C8), so the skip is safe only if func_000323C8 still
 * runs on the ticks that are skipped.  func_000323C8 reports every call (ppu_anim_lod_note_323c8, a gated call at its entry), and
 * for each would-skip decision the line says whether it ran for that object on the same tick OUTSIDE the lifted count-0 body (then
 * it does not depend on it), on the next tick only, or only INSIDE the body (then a skip would lose its time step).
 * MAIN thread only: the first thread that reaches the decision is MAIN; any other thread's call is evaluated and counted.
 * Off path: hook_32f24, report() and ppu_scan_native_init() keep every statement they had; the count-0 decline, the line of the
 * report and the two exits of the init each became a call into a noinline helper (lod_site, lod_report, lod_init) that tests the mode first.
 * Their control-flow shape, and so their PGO record, is the same as without the LOD.
 *
 * Drain wait.  func_0029A8EC walks its list, completes every finished node, and starts over until the list is empty.
 * hook_29a8ec's idle scan only covers the time until the FIRST node finishes; from then on the lifted drain runs and re-walks
 * the nodes that are still running flat out, calling func_0038ABF8 (hook_abf8, lr 0x0029A9A4) 1.0-1.3 million times a second
 * (run105: 5.5% of MAIN's samples, a core taken from the priority-59 SPU workers it waits for).  hook_abf8 therefore counts
 * the passes of the lifted walk: the first running node it sees is the anchor, the anchor coming round again is one more pass
 * in which no node finished, a node that finished (or was stale) starts the count over.  After PS3_MAIN_DRAIN_WAIT_SPIN such
 * passes it sleeps before each further pass, BEFORE it evaluates the anchor, so the evaluation that follows the sleep reads
 * fresh rows.  Nothing the guest can see changes: the hook returns exactly what it returned before, for the memory it reads;
 * only the time between two polls grows (the same as if the thread had been descheduled), and a job that finishes during a
 * sleep is noticed on the pass after it.
 *
 * The WWS job runner (PS3_WWS_NATIVE, libs/spurs/wws_runner.c; fp2 review MAJOR-1).  The runner's token test is a hook at func_0038ABF8: it
 * claims the entries of a manager it owns, runs the job the poller waits for on the polling thread, keeps the stall clock and heals.
 * idle_scan, hook_32f24 and hook_323d8c read the words themselves and never call func_0038ABF8, so with this file's hooks on and the runner
 * on, a poll of an owned manager's token never reached that test (an entry only a claim could start: MAIN polled forever, with no log line).
 * They now ask the runner (wws_assist, wws_poll.h) whenever a token is NOT done: for an owned manager it does the test's work and the site
 * reads the words again; for any other manager, or with the runner off (one load of wws_runner_polls and a branch), nothing changes.
 * PS3_WWS_NATIVE_POLLS=0 (runner side) takes it out again; PS3_MAIN_SCAN_NATIVE_FUNCS=1 was the fp2 workaround.
 */
#ifndef PPU_SCAN_NATIVE_H
#define PPU_SCAN_NATIVE_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../libs/spurs/wws_poll.h"    /* wws_runner_polls, wws_runner_poll_notyet (libs/spurs/wws_runner.c) */

extern "C" unsigned long long ps3_qpc_us(void);
/* The gate of the call at the entry of func_000323C8 (port-switch-i/recompiled/ppu_recomp_000.cpp): 1 while HZ_ANIM_LOD is 1 or 2. */
extern "C" { volatile uint32_t ppu_anim_lod_diag = 0; }

namespace ppsn {

#define PPSN_LIKELY(x)   __builtin_expect(!!(x), 1)
#define PPSN_UNLIKELY(x) __builtin_expect(!!(x), 0)

typedef uint16_t u16x8 __attribute__((vector_size(16)));
typedef uint8_t  u8x16 __attribute__((vector_size(16)));
typedef u8x16    u8x16u __attribute__((aligned(1)));

enum { F_ABF8 = 0, F_32F24 = 1, F_323D8C = 2, F_29A8EC = 3, NF = 4 };
static const uint32_t kAddr[NF] = { 0x0038ABF8u, 0x00032F24u, 0x00323D8Cu, 0x0029A8ECu };
static const char* const kName[NF] = { "func_0038ABF8", "func_00032F24", "func_00323D8C", "func_0029A8EC" };
/* why a call was declined (the lifted body ran) */
enum { D_STACK = 0, D_ALIAS, D_COUNT0, D_VIRT, D_DONE, ND };
static const char* const kWhy[ND] = { "stack", "alias", "count0", "virtual", "done" };

/* counters: plain relaxed load + store (no read-modify-write: no ldxr loop on arm64; a lost count is harmless) */
static uint64_t g_calls[NF], g_decl[NF][ND];                  /* native = calls - declines (29A8EC: every call) */
static uint64_t g_abf8_out[3];                                /* the row check of a hooked call: stale token, done, still running */
static uint64_t g_drain_idle_calls, g_drain_idle_passes, g_drain_idle_sleeps, g_drain_nodes;
static uint64_t g_wws_polls[3];                               /* polls of a token of a manager the WWS runner owns that went to the runner: drain, 32f24, 323d8c */
static uint32_t g_first;                                      /* bit per function: its first-call line is out */
static unsigned long long g_t0_us, g_next_us, g_log_us = 10000000ull;
static uint32_t g_enabled_mask, g_idle_sleep_us, g_idle_spin = 64;

/* drain wait: the lifted drain's calls of func_0038ABF8 return to this lr (the instruction after its bl) */
static const uint32_t kDrainRet = 0x0029A9A4u;
static uint32_t g_dw_on, g_dw_sleep_us = 50, g_dw_spin = 8;
static uint64_t g_dw_polls, g_dw_passes, g_dw_sleeps, g_dw_sleep_total_us, g_dw_finished, g_dw_reanchor;
struct DrainWait { uint32_t anchor, run, passes; };           /* per guest thread: nothing is shared */
static __thread DrainWait t_dw;
enum { kDwRunCap = 4096 };    /* running results in a row without the anchor coming round: take a new anchor */

static inline void bump(uint64_t& c) { __atomic_store_n(&c, __atomic_load_n(&c, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED); }
static inline void bump_n(uint64_t& c, uint64_t n) { __atomic_store_n(&c, __atomic_load_n(&c, __ATOMIC_RELAXED) + n, __ATOMIC_RELAXED); }
static inline uint64_t ld(const uint64_t& c) { return __atomic_load_n(&c, __ATOMIC_RELAXED); }
static inline uint32_t first_bits() { return __atomic_load_n(&g_first, __ATOMIC_RELAXED); }   /* set by first_call on any thread */

/* ---- guest access: the lifted code's own accessors -------------------------------------------------------------- */
static inline uint8_t  rd8 (const ppu_mm& m, uint64_t a) { return vm_read8_mm(&m, a); }
static inline uint16_t rd16(const ppu_mm& m, uint64_t a) { return vm_read16_mm(&m, a); }
static inline uint32_t rd32(const ppu_mm& m, uint64_t a) { return vm_read32_mm(&m, a); }
static inline void     wr8 (const ppu_mm& m, uint64_t a, uint8_t v) { vm_write8_mm(&m, a, v); }
static inline void     wr64(const ppu_mm& m, uint64_t a, uint64_t v) { vm_write64_mm(&m, a, v); }
static inline int      in  (const ppu_mm& m, uint32_t ea, uint32_t n) { return vm_mm_in(&m, ea, n); }
static inline uint32_t rotl32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

/* [a, a + n) meets [lo, lo + size) (no wrap: the caller tested the span with in()) */
static inline int hit(uint32_t a, uint32_t n, uint32_t lo, uint32_t size)
{
    return (uint32_t)(a + (n - 1u) - lo) < size + (n - 1u);
}

/* PPU_TOC_LD32 (ppu_recomp.h) with the accessor of this file */
static inline uint32_t toc_ld32(const ppu_mm& m, uint64_t r2, int64_t d, int k, uint32_t val)
{
    if (r2 == PPU_TOC_BASE && PPU_TOC_OK(k)) return val;
    return rd32(m, r2 + (uint64_t)d);
}
static inline int toc_folded(uint64_t r2, int k) { return r2 == PPU_TOC_BASE && PPU_TOC_OK(k); }

/* N doubleword stores of one stack frame chain, in distinct slots (so their order is not observable), as
 * vm_write64_mm does them one by one: on a page whose store fast path is on, plain stores, one signal fence, one
 * re-check of the page map (a page that lost the fast path meanwhile gets ppu_store_pm_recheck for every store,
 * which only notifies lines an SPU has reserved); anything else store by store through the accessor.
 * Precondition: every [ea, ea + 8) is inside the gate range (the caller tested the whole frame). */
template <int N>
static inline void st_run(const ppu_mm& m, const uint32_t (&ea)[N], const uint64_t (&v)[N], uint32_t lo, uint32_t hi)
{   /* lo / hi: the lowest and the highest slot of the run */
    if (PPSN_LIKELY(((lo ^ (hi + 7u)) >> 12) == 0 && vm_pm_fast(lo))) {
        for (int i = 0; i < N; i++) VM_MM_ST(uint64_t, &m, ea[i], __builtin_bswap64(v[i]));
        __atomic_signal_fence(__ATOMIC_SEQ_CST);
        if (PPSN_UNLIKELY(!vm_pm_fast(lo))) for (int i = 0; i < N; i++) ppu_store_pm_recheck(ea[i], 8);
        return;
    }
    for (int i = 0; i < N; i++) wr64(m, ea[i], v[i]);
}

/* ---- func_0038ABF8 ----------------------------------------------------------------------------------------------- */
struct Row {
    uint32_t result;     /* r3 / r10: 1 = done */
    uint32_t r4;         /* the row address (1 for a stale token) */
    uint32_t r5;         /* the ticket (row path only) */
    uint32_t r9;         /* min of the first six lanes (row path) / the token's generation (stale) */
    uint32_t early;      /* 1: no row has the token's generation */
};

/* The lifted function's reads, in its order, and its result registers.  obj = r3, tok = r4 (full 64 bits). */
static inline __attribute__((always_inline)) void abf8_eval(const ppu_mm& m, uint64_t obj, uint64_t tok, Row& o)
{
    const uint32_t g0 = rd8(m, obj + 0xB8);
    const uint32_t gt = rd8(m, tok + 1);
    uint32_t row = 0;
    if (g0 != gt) {
        const uint32_t g1 = rd8(m, obj + 0xD4);
        if (g1 != gt) { o.early = 1; o.result = 1; o.r4 = 1; o.r5 = 0; o.r9 = gt; return; }
        row = 1;
    }
    o.early = 0;
    const uint32_t ticket = rd16(m, tok + 2);
    const uint32_t base = rd32(m, (uint32_t)(obj + 0x80));
    const uint32_t row_ea = (uint32_t)(((uint64_t)row << 4) + (uint64_t)base + 0x40u);
    const uint32_t lane0 = rd16(m, (uint64_t)row_ea + 2);      /* read before the barrier */
    PPU_FENCE(acq_rel);                                         /* lwsync */
    uint32_t r9, fin;
    if (PPSN_LIKELY(in(m, row_ea, 16))) {
        /* the other six lanes (+4 .. +0xE) in one load, after the barrier; the header (+0) and lane 0 (+2) are masked */
        const u8x16 raw = *(const volatile u8x16u*)(m.vb + row_ea);
        const u16x8 h = (u16x8)__builtin_shufflevector(raw, raw, 1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
        const u16x8 keep = { 0xFFFF, 0xFFFF, 0, 0, 0, 0, 0, 0xFFFF };              /* h0 header, h1 lane 0, h7 lane 6 */
        const uint32_t mid = (uint32_t)__builtin_reduce_min(h | keep);               /* lanes 1..5 */
        r9 = lane0 < mid ? lane0 : mid;                                              /* lanes 0..5 */
        const uint32_t l6 = h[7];
        fin = r9 < l6 ? r9 : l6;                                                     /* all seven */
    } else {                                                                         /* the lifted per-lane reads */
        uint32_t r0 = lane0, v;
        v = rd16(m, (uint64_t)row_ea + 4);  if (v < r0) r0 = v;
        v = rd16(m, (uint64_t)row_ea + 6);  if (r0 > v) r0 = v;
        v = rd16(m, (uint64_t)row_ea + 8);  if (r0 > v) r0 = v;
        v = rd16(m, (uint64_t)row_ea + 10); if (r0 > v) r0 = v;
        v = rd16(m, (uint64_t)row_ea + 12); r9 = r0 > v ? v : r0;
        v = rd16(m, (uint64_t)row_ea + 14); fin = v < r9 ? v : r9;
    }
    o.result = fin >= ticket ? 1u : 0u;
    o.r4 = row_ea; o.r5 = ticket; o.r9 = r9;
}

/* the registers func_0038ABF8's two exits write back (r1 is unchanged: the frame is popped) */
static inline void abf8_commit(ppu_context* ctx, const Row& o, uint64_t tok)
{
    ctx->gpr[3] = o.result; ctx->gpr[4] = o.r4; ctx->gpr[8] = tok; ctx->gpr[9] = o.r9; ctx->gpr[10] = o.result;
    if (!o.early) ctx->gpr[5] = o.r5;
}

/* The native WWS job runner (libs/spurs/wws_runner.c, PS3_WWS_NATIVE; fp2 review MAJOR-1).  The three sites below (hook_32f24, hook_323d8c,
 * idle_scan) read a token's words with abf8_eval and never call func_0038ABF8, which is where the runner claims the entries of a manager it
 * owns, runs the job the poller waits for on the polling thread, keeps the stall clock and heals.  A site that found the token NOT done
 * therefore asks the runner: for an owned manager it does its token test's work for "not yet" and returns true, and the site reads the words
 * again (the result, the registers and the stores of the site are the same as without it: only the words may have moved).  For every other
 * manager, and with the runner off (wws_runner_polls == 0: one load and a branch), it returns false at once and the site goes on as before.
 * lr = the call site the lifted code would have shown the runner's hook (diagnostics only). */
static inline bool wws_assist(uint32_t obj, uint32_t tok, uint32_t lr, int site)
{
    if (PPSN_LIKELY(wws_runner_polls == 0)) return false;
    if (!wws_runner_poll_notyet(obj, tok, lr)) return false;
    bump(g_wws_polls[site]);
    return true;
}

static void first_call(int f, const ppu_context* ctx);
static inline void tick(int f);
static inline uint64_t native_of(int f);
static inline void decline(ppu_context* ctx, ppu_hook_body body, int f, int why)
{
    bump(g_decl[f][why]);
    ppu_hook_call(ctx, body);
}

/* ---- drain wait: pace the lifted drain's re-walks ------------------------------------------------------------------- */
static inline void dw_sleep(void)
{
    const unsigned long long t0 = ps3_qpc_us();
    struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = (long)g_dw_sleep_us * 1000L;
    nanosleep(&ts, 0);
    bump_n(g_dw_sleep_total_us, ps3_qpc_us() - t0);
    bump(g_dw_sleeps);
}

/* Before the evaluation of one poll of the lifted drain (tok = the call's r4, the token's address).  The anchor is the first
 * node found running after the last finished one; the lifted walk visits every node once per pass in list order, so the
 * anchor coming round again means one whole pass in which nothing finished. */
static inline void dw_before(uint32_t tok)
{
    DrainWait& d = t_dw;
    if (d.run == 0 || tok != d.anchor) return;
    bump(g_dw_passes);
    if (d.passes < 0xFFFFu) d.passes++;
    if (d.passes >= g_dw_spin) dw_sleep();          /* the evaluation that follows reads the rows after the sleep */
}

/* After it.  result 1 = the node finished or its token is stale: the lifted drain completes it now and the count starts over. */
static inline void dw_after(uint32_t tok, uint32_t result)
{
    DrainWait& d = t_dw;
    bump(g_dw_polls);
    if (result) { if (d.run) bump(g_dw_finished); d.run = 0; d.passes = 0; return; }
    if (d.run >= (uint32_t)kDwRunCap) { bump(g_dw_reanchor); d.run = 0; }    /* the anchor left the list without a poll saying so */
    if (d.run == 0) d.anchor = tok;
    d.run++;
}

static void hook_abf8(ppu_context* ctx, ppu_hook_body body)
{
    if (PPSN_UNLIKELY(!(first_bits() & 1u))) first_call(F_ABF8, ctx);
    bump(g_calls[F_ABF8]);
    const bool drain = PPSN_UNLIKELY(g_dw_on) && (uint32_t)ctx->lr == kDrainRet;     /* called by the lifted func_0029A8EC */
    if (drain) dw_before((uint32_t)ctx->gpr[4]);
    const ppu_mm m = ppu_mm_take();
    const uint64_t r1 = ctx->gpr[1];
    const uint32_t fc = (uint32_t)(r1 - 0x80u);
    if (PPSN_UNLIKELY(!in(m, fc, 0x98))) { decline(ctx, body, F_ABF8, D_STACK); return; }
    { const uint32_t ea[2] = { fc, fc + 0x90u }; const uint64_t v[2] = { r1, ctx->lr }; st_run<2>(m, ea, v, fc, fc + 0x90u); }
    const uint64_t tok = ctx->gpr[4];
    Row o;
    abf8_eval(m, ctx->gpr[3], tok, o);
    abf8_commit(ctx, o, tok);
    bump(g_abf8_out[o.early ? 0 : o.result ? 1 : 2]);
    if (drain) dw_after((uint32_t)tok, o.result);
    tick(F_ABF8);
}

/* ---- func_00032F24 ------------------------------------------------------------------------------------------------ */
static inline uint32_t slot_to_object(uint32_t tab, int32_t idx)
{   /* rlwinm 9,0,22 minus rlwinm 7,0,24 on the sign-extended slot byte (idx * 0x180), plus the table, mod 2^32 */
    const uint32_t w = (uint32_t)idx;
    const uint64_t r11 = (uint64_t)(rotl32(w, 9) & 0xFFFFFE00u) - (uint64_t)(rotl32(w, 7) & 0xFFFFFF80u);
    return (uint32_t)(r11 + (uint64_t)tab);
}

/* ---- animation LOD (HZ_ANIM_LOD): the decision at the count-0 call of func_00032F24 ------------------------------------- */
enum { LOD_OFF = 0, LOD_ON = 1, LOD_SHADOW = 2 };
enum { LT_NEAR = 0, LT_MID, LT_FAR, NLT };
enum { LF_NEW = 0, LF_STALE, LF_STREAK, LF_TOKEN, LF_NOCOLE, LF_COLEOWN, LF_BAD, LF_THREAD, NLF };    /* why an object was evaluated though it could have been skipped */
static const char* const kLodForced[NLF] = { "new", "stale", "streak", "token-none", "no-cole", "cole-own", "bad-read", "other-thread" };
static const uint32_t kLodColePtr = 0x00A6E9E4u;     /* [..] = Cole's object, 0 outside play (cheats.cpp kPlayerChar) */
static const uint32_t kLodColePos = 0x1560u, kLodColeAnim = 0x190u;   /* Cole + 0x1560: x y z floats; Cole + 0x190: his animation job */
static const uint32_t kLodOwnerPos = 0xE0u;          /* owner + 0xE0: row 3 of the world matrix func_004AB698 builds = the translation */
static const uint32_t kLodJobToken = 0x610u, kLodJobSkeleton = 0x614u, kLodJobOwner = 0x618u;
static const uint32_t kLodStampCellOff = 0x7FE8u;    /* [TOC entry 34 - 0x7FE8] = the frame stamp record, stamp at +4 */
enum { kLodSlots = 256, kLodMaxSkips = 3, kLodNoToken = 0xFF };
static const double kLodUnitsPerMetre = 100.0;       /* the game's unit is about 1 cm (to be read off the cole-own distance, which must be about 0) */

struct LodEntry {
    uint32_t anim, owner, skeleton;                  /* the object and what it was seen with: a different owner or skeleton = the address was reused */
    uint32_t eval_tick, dec_tick;                    /* last tick it was evaluated; last tick a decision was made */
    uint32_t c8_out_tick, c8_in_tick, ws_tick;       /* last tick func_000323C8 ran for it outside / inside a count-0 body; last would-skip tick */
    uint8_t dec_skip, streak, ws_hit, pad;           /* the decision of dec_tick; skips in a row; ws_hit: 1 same tick, 2 next tick, 4 inside the body */
};
static LodEntry g_lod_tab[kLodSlots];
static uint32_t g_lod_mode, g_lod_refused, g_lod_debug_all;
static double g_lod_near_sq, g_lod_far_sq, g_lod_near_m, g_lod_far_m;
static uint32_t g_lod_tick, g_lod_stamp, g_lod_main_tid;
static __thread uint32_t t_lod_body;                 /* the job whose lifted count-0 body this thread is running (0 = none) */
static uint64_t g_lod_c0, g_lod_real, g_lod_eval[NLT], g_lod_skip[NLT], g_lod_forced[NLF];
static uint64_t g_lod_c8_out, g_lod_c8_in, g_lod_c8_noent, g_lod_c8_other, g_lod_c8_bad;
static uint64_t g_lod_ws_same, g_lod_ws_next, g_lod_ws_in;
static uint64_t g_lod_cole_n, g_lod_cole_far, g_lod_cole_last_milli, g_lod_cole_max_milli;

static inline uint32_t lod_hash(uint32_t job) { return ((job >> 4) * 2654435761u) >> 24; }   /* 0..255: table set and phase */

/* MAIN only: the first thread that reaches a count-0 decision latches its id; any other thread is evaluated by the lifted code and does
 * not touch the table.  func_000323C8 only compares (latch = false): a thread seen there before the latch is not MAIN yet. */
static inline bool lod_is_main(uint64_t thread_id, bool latch)
{
    const uint32_t id = (uint32_t)thread_id + 1u;    /* 0 = not latched yet */
    uint32_t cur = __atomic_load_n(&g_lod_main_tid, __ATOMIC_RELAXED);
    if (cur == 0) {
        if (!latch) return false;
        if (__atomic_compare_exchange_n(&g_lod_main_tid, &cur, id, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return true;   /* a failure leaves cur = the latched id */
    }
    return cur == id;
}

static inline bool lod_stamp(const ppu_mm& m, uint64_t r2, uint32_t& stamp)
{
    const uint32_t cell = toc_ld32(m, r2, -0x7F78, 34, 0x009A75F8u) - kLodStampCellOff;
    if (!in(m, cell, 4)) return false;
    const uint32_t rec = rd32(m, cell);
    if (!in(m, rec + 4u, 4)) return false;
    stamp = rd32(m, rec + 4u);
    return true;
}
static inline uint32_t lod_tick_of(uint32_t stamp)
{   /* a tick = a change of the game's frame stamp; not host time */
    if (g_lod_tick == 0 || stamp != g_lod_stamp) { g_lod_stamp = stamp; g_lod_tick++; }
    return g_lod_tick;
}

static inline LodEntry* lod_find(uint32_t job)
{   /* two ways per set: a hash collision of two live jobs does not make either of them evaluate every tick */
    const uint32_t h = lod_hash(job);
    LodEntry* a = &g_lod_tab[h];
    if (a->anim == job) return a;
    LodEntry* b = &g_lod_tab[h ^ 1u];
    return b->anim == job ? b : 0;
}
static inline LodEntry* lod_claim(uint32_t job)
{   /* an empty way, else the one decided longest ago */
    const uint32_t h = lod_hash(job);
    LodEntry* a = &g_lod_tab[h];
    LodEntry* b = &g_lod_tab[h ^ 1u];
    LodEntry* v = !a->anim ? a : !b->anim ? b : (int32_t)(a->dec_tick - b->dec_tick) <= 0 ? a : b;
    *v = LodEntry{};
    v->anim = job;
    return v;
}

/* squared distance between owner + 0xE0 and Cole + 0x1560; false for a word outside the mapped range, a NaN or an absurd value */
static inline bool lod_dist2(const ppu_mm& m, uint32_t owner, uint32_t cole, double& d2)
{
    if (!in(m, owner + kLodOwnerPos, 12) || !in(m, cole + kLodColePos, 12)) return false;
    double s = 0.0;
    for (uint32_t k = 0; k < 12; k += 4) {
        const uint32_t a = rd32(m, owner + kLodOwnerPos + k), b = rd32(m, cole + kLodColePos + k);
        float fa, fb; memcpy(&fa, &a, 4); memcpy(&fb, &b, 4);
        const double d = (double)fa - (double)fb;
        s += d * d;
    }
    if (!(s >= 0.0) || s > 1e30) return false;
    d2 = s;
    return true;
}

/* Cole's own object: owner and Cole are the same entity, so the distance must be about 0 (validates the offsets and the units) */
static void lod_cole_own(const ppu_mm& m, uint32_t owner, uint32_t cole)
{
    double d2;
    if (!lod_dist2(m, owner, cole, d2)) return;
    const double d = __builtin_sqrt(d2);
    const uint64_t milli = (uint64_t)(d * 1000.0);
    bump(g_lod_cole_n);
    __atomic_store_n(&g_lod_cole_last_milli, milli, __ATOMIC_RELAXED);
    if (milli > ld(g_lod_cole_max_milli)) __atomic_store_n(&g_lod_cole_max_milli, milli, __ATOMIC_RELAXED);
    if (d > 100.0) bump(g_lod_cole_far);
}

static inline bool lod_forced(int why, LodEntry* e, uint32_t tick)
{   /* evaluated though it might have been skipped: a real evaluation, so the entry starts its count again */
    bump(g_lod_forced[why]);
    if (e) { e->eval_tick = tick; e->dec_tick = tick; e->dec_skip = 0; e->streak = 0; }
    return false;
}

/* A would-skip decision (in shadow mode a real skip never happens): did func_000323C8 already run for this object this tick? */
static inline void lod_would_skip(LodEntry* e, uint32_t tick)
{
    e->ws_tick = tick; e->ws_hit = 0;
    if (e->c8_out_tick == tick) { bump(g_lod_ws_same); e->ws_hit |= 1; }
    if (e->c8_in_tick == tick) { bump(g_lod_ws_in); e->ws_hit |= 4; }
}

/* true = skip this call (HZ_ANIM_LOD=1 with HZ_ANIM_LOD_TIMEBASE_OK=1 only); false = the lifted body runs.  Reads guest memory, writes none. */
static bool lod_count0(const ppu_context* ctx, const ppu_mm& m, uint32_t job)
{
    bump(g_lod_c0);
    if (!lod_is_main(ctx->thread_id, true)) { bump(g_lod_forced[LF_THREAD]); return false; }
    uint32_t stamp;
    if (!lod_stamp(m, ctx->gpr[2], stamp) || !in(m, job + kLodJobToken, 16)) { bump(g_lod_forced[LF_BAD]); return false; }
    const uint32_t tick = lod_tick_of(stamp);
    const uint32_t owner = rd32(m, job + kLodJobOwner), skeleton = rd32(m, job + kLodJobSkeleton);
    LodEntry* e = lod_find(job);
    if (rd8(m, job + kLodJobToken) == kLodNoToken) return lod_forced(LF_TOKEN, e, tick);       /* the last tick submitted nothing: idle or fresh */
    if (!in(m, kLodColePtr, 4)) return lod_forced(LF_BAD, e, tick);
    const uint32_t cole = rd32(m, kLodColePtr);
    if (cole == 0) return lod_forced(LF_NOCOLE, e, tick);
    if (!in(m, cole + kLodColeAnim, 4)) return lod_forced(LF_BAD, e, tick);
    if (rd32(m, cole + kLodColeAnim) == job) { lod_cole_own(m, owner, cole); return lod_forced(LF_COLEOWN, e, tick); }
    double d2;
    if (!lod_dist2(m, owner, cole, d2)) return lod_forced(LF_BAD, e, tick);
    if (!e) e = lod_claim(job);
    if (e->owner != owner || e->skeleton != skeleton) {                                         /* new, or the address was reused */
        *e = LodEntry{}; e->anim = job; e->owner = owner; e->skeleton = skeleton;
        return lod_forced(LF_NEW, e, tick);
    }
    if (e->dec_tick == tick) {                                                                  /* a second call this tick: the same decision, */
        if (!e->dec_skip) return false;                                                         /* and a skip counts against the limit, so a frame stamp that */
        if (e->streak >= kLodMaxSkips) return lod_forced(LF_STREAK, e, tick);                   /* never changes cannot keep an object skipped for good */
        e->streak++;
        return g_lod_mode == LOD_ON;
    }
    const int tier = g_lod_debug_all ? LT_MID : d2 < g_lod_near_sq ? LT_NEAR : d2 < g_lod_far_sq ? LT_MID : LT_FAR;
    const uint32_t period = tier == LT_MID ? 2u : 4u;
    if (tier == LT_NEAR || (tick + lod_hash(job)) % period == 0) {                               /* its turn: the per-object phase spreads the load */
        e->eval_tick = tick; e->dec_tick = tick; e->streak = 0; e->dec_skip = 0;
        bump(g_lod_eval[tier]);
        return false;
    }
    if (e->streak >= kLodMaxSkips) return lod_forced(LF_STREAK, e, tick);                       /* the skip limits: only reached when calls were missed */
    if (tick - e->eval_tick > (uint32_t)kLodMaxSkips + 1u) return lod_forced(LF_STALE, e, tick);
    e->dec_tick = tick; e->streak++; e->dec_skip = 1;
    bump(g_lod_skip[tier]);
    lod_would_skip(e, tick);
    return g_lod_mode == LOD_ON;
}

/* Called at the entry of func_000323C8 (r3 = the job) while the LOD is on: where does the clip time advance, relative to the count-0 body? */
static void lod_note_323c8(const ppu_context* ctx)
{
    if (!lod_is_main(ctx->thread_id, false)) { bump(g_lod_c8_other); return; }
    const ppu_mm m = ppu_mm_take();
    uint32_t stamp;
    if (!lod_stamp(m, ctx->gpr[2], stamp)) { bump(g_lod_c8_bad); return; }
    const uint32_t tick = lod_tick_of(stamp), job = (uint32_t)ctx->gpr[3];
    const bool inside = t_lod_body != 0;
    bump(inside ? g_lod_c8_in : g_lod_c8_out);
    LodEntry* e = lod_find(job);
    if (!e) { bump(g_lod_c8_noent); return; }
    if (inside) {
        e->c8_in_tick = tick;
        if (e->ws_tick == tick && !(e->ws_hit & 4)) { e->ws_hit |= 4; bump(g_lod_ws_in); }
        return;
    }
    e->c8_out_tick = tick;
    if (e->ws_tick == tick && !(e->ws_hit & 1)) { e->ws_hit |= 1; bump(g_lod_ws_same); }
    else if (e->ws_tick != 0 && e->ws_tick + 1u == tick && !(e->ws_hit & 3)) { e->ws_hit |= 2; bump(g_lod_ws_next); }
}

/* The count-0 exit of hook_32f24, out of line and noinline: hook_32f24 keeps its original statements (and so its PGO record) and
   the off path adds one call here, which tests g_lod_mode first and declines to the lifted body exactly as before. */
__attribute__((noinline)) static void lod_site(ppu_context* ctx, ppu_hook_body body, const ppu_mm& m, uint32_t job)
{
    if (PPSN_LIKELY(!g_lod_mode)) { decline(ctx, body, F_32F24, D_COUNT0); return; }
    if (lod_count0(ctx, m, job)) {
        bump(g_lod_real);
        ctx->gpr[3] = 2; ctx->gpr[4] = (uint32_t)(job + kLodJobToken);    /* what the lifted exit leaves: r3 = 2, r4 = the token's address */
        tick(F_32F24);
        return;
    }
    const uint32_t outer = t_lod_body;
    t_lod_body = job;                                                      /* func_000323C8 called from inside the lifted body is told apart */
    decline(ctx, body, F_32F24, D_COUNT0);
    t_lod_body = outer;
}

/* called by report() every time; it does nothing while HZ_ANIM_LOD is off, so report() keeps its original control flow */
__attribute__((noinline)) static void lod_report(unsigned long long now)
{
    if (!g_lod_mode) return;
    static uint64_t prev_c0, prev_c8;
    const uint64_t c0 = ld(g_lod_c0), c8 = ld(g_lod_c8_out) + ld(g_lod_c8_in);
    const uint64_t ws = ld(g_lod_skip[LT_MID]) + ld(g_lod_skip[LT_FAR]);
    fprintf(stderr, "[anim-lod] t=%llus %s | count0 %llu (+%llu), 323C8 %llu (+%llu), would-skip %llu, of which 323C8 ran on the same tick %llu "
            "(next tick only %llu, inside the count-0 body %llu) | evaluated near %llu mid %llu far %llu, skipped mid %llu far %llu (real %llu) | "
            "forced: %s %llu, %s %llu, %s %llu, %s %llu, %s %llu, %s %llu, %s %llu, %s %llu | 323C8 outside %llu inside %llu no-entry %llu "
            "other-thread %llu bad-read %llu | cole-own dist last %.2f max %.2f units (%llu seen, %llu beyond 100) | tick %u\n",
            (now - g_t0_us) / 1000000ull, g_lod_mode == LOD_ON ? "on" : "shadow", (unsigned long long)c0, (unsigned long long)(c0 - prev_c0),
            (unsigned long long)c8, (unsigned long long)(c8 - prev_c8), (unsigned long long)ws, (unsigned long long)ld(g_lod_ws_same),
            (unsigned long long)ld(g_lod_ws_next), (unsigned long long)ld(g_lod_ws_in),
            (unsigned long long)ld(g_lod_eval[LT_NEAR]), (unsigned long long)ld(g_lod_eval[LT_MID]), (unsigned long long)ld(g_lod_eval[LT_FAR]),
            (unsigned long long)ld(g_lod_skip[LT_MID]), (unsigned long long)ld(g_lod_skip[LT_FAR]), (unsigned long long)ld(g_lod_real),
            kLodForced[0], (unsigned long long)ld(g_lod_forced[0]), kLodForced[1], (unsigned long long)ld(g_lod_forced[1]),
            kLodForced[2], (unsigned long long)ld(g_lod_forced[2]), kLodForced[3], (unsigned long long)ld(g_lod_forced[3]),
            kLodForced[4], (unsigned long long)ld(g_lod_forced[4]), kLodForced[5], (unsigned long long)ld(g_lod_forced[5]),
            kLodForced[6], (unsigned long long)ld(g_lod_forced[6]), kLodForced[7], (unsigned long long)ld(g_lod_forced[7]),
            (unsigned long long)ld(g_lod_c8_out), (unsigned long long)ld(g_lod_c8_in), (unsigned long long)ld(g_lod_c8_noent),
            (unsigned long long)ld(g_lod_c8_other), (unsigned long long)ld(g_lod_c8_bad),
            (double)ld(g_lod_cole_last_milli) / 1000.0, (double)ld(g_lod_cole_max_milli) / 1000.0, (unsigned long long)ld(g_lod_cole_n),
            (unsigned long long)ld(g_lod_cole_far), g_lod_tick);
    prev_c0 = c0; prev_c8 = c8;
}

/* HZ_ANIM_LOD*, read once (ppu_scan_native_init, both when scan-native is off and, after the hooks are installed, when it is on) */
__attribute__((noinline)) static void lod_init(void)
{
    const char* e = getenv("HZ_ANIM_LOD");
    const long want = (e && *e) ? strtol(e, 0, 10) : 0;
    if (want != LOD_ON && want != LOD_SHADOW) {
        if (e && *e && want != LOD_OFF) fprintf(stderr, "[anim-lod] HZ_ANIM_LOD=%s is not 0, 1 or 2: off\n", e);
        return;
    }
    if (!(g_enabled_mask & (1u << F_32F24))) {
        fprintf(stderr, "[anim-lod] HZ_ANIM_LOD=%ld ignored: the decision lives in the hook of func_00032F24 (PS3_MAIN_SCAN_NATIVE=1, FUNCS with bit 2)\n", want);
        return;
    }
    double near_m = 20.0, far_m = 50.0;
    if ((e = getenv("HZ_ANIM_LOD_NEAR_M")) && *e) near_m = strtod(e, 0);
    if ((e = getenv("HZ_ANIM_LOD_FAR_M")) && *e) far_m = strtod(e, 0);
    if (!(near_m >= 0.0 && near_m <= 100000.0)) near_m = 20.0;
    if (!(far_m >= near_m && far_m <= 100000.0)) far_m = near_m;
    g_lod_near_m = near_m; g_lod_far_m = far_m;
    g_lod_near_sq = near_m * kLodUnitsPerMetre * near_m * kLodUnitsPerMetre;
    g_lod_far_sq = far_m * kLodUnitsPerMetre * far_m * kLodUnitsPerMetre;
    e = getenv("HZ_ANIM_LOD_DEBUG_ALL");
    g_lod_debug_all = e && e[0] == '1';
    e = getenv("HZ_ANIM_LOD_TIMEBASE_OK");
    const bool timebase_ok = e && e[0] == '1';
    g_lod_refused = want == LOD_ON && !timebase_ok;
    g_lod_mode = want == LOD_ON && timebase_ok ? LOD_ON : LOD_SHADOW;
    __atomic_store_n(&ppu_anim_lod_diag, 1u, __ATOMIC_RELEASE);
    if (g_lod_refused)
        fprintf(stderr, "[anim-lod] HZ_ANIM_LOD=1 refused: HZ_ANIM_LOD_TIMEBASE_OK=1 is not set, so the clip time is not known to be independent of this call. "
                "Shadow mode (2) instead: decide and count, skip nothing\n");
    fprintf(stderr, "[anim-lod] %s (HZ_ANIM_LOD=%ld): near %.1f m, far %.1f m, debug-all %u; every 2nd tick between, every 4th beyond, at most %d skips in a row\n",
            g_lod_mode == LOD_ON ? "ON" : "shadow", want, near_m, far_m, g_lod_debug_all, (int)kLodMaxSkips);
}

static void hook_32f24(ppu_context* ctx, ppu_hook_body body)
{
    if (PPSN_UNLIKELY(!(first_bits() & 2u))) first_call(F_32F24, ctx);
    bump(g_calls[F_32F24]);
    const ppu_mm m = ppu_mm_take();
    const uint64_t r1 = ctx->gpr[1], r2 = ctx->gpr[2], r3 = ctx->gpr[3];
    const uint32_t fb = (uint32_t)(r1 - 0x90u);                  /* this frame; func_0038ABF8's is 0x80 below it */
    const uint32_t lo = fb - 0x80u, size = 0x128u;
    if (PPSN_UNLIKELY(!in(m, lo, size))) { decline(ctx, body, F_32F24, D_STACK); return; }
    const uint32_t a_cnt = (uint32_t)(r3 + 0x66C), a_idx = (uint32_t)(r3 + 0x610);
    if (PPSN_UNLIKELY(hit(a_cnt, 1, lo, size) || hit(a_idx, 1, lo, size))) { decline(ctx, body, F_32F24, D_ALIAS); return; }
    if (rd8(m, a_cnt) == 0) { lod_site(ctx, body, m, (uint32_t)r3); return; }
    const int32_t idx = (int32_t)(int8_t)rd8(m, a_idx);
    const uint32_t r4 = (uint32_t)(r3 + 0x610);                  /* the token's address, also r4 on return */
    if (idx == -1) {                                             /* no token: done */
        const uint32_t ea[5] = { fb, fb + 0xA0u, fb + 0x78u, fb + 0x80u, fb + 0x88u };
        const uint64_t v[5] = { r1, ctx->lr, ctx->gpr[29], ctx->gpr[30], ctx->gpr[31] };
        st_run<5>(m, ea, v, fb, fb + 0xA0u);
        wr8(m, r3 + 0x66C, 0);
        ctx->gpr[3] = 2; ctx->gpr[4] = r4;
        tick(F_32F24);
        return;
    }
    if (!toc_folded(r2, 34)) {                                   /* the TOC entry is a load: it must not meet the frame */
        if (hit((uint32_t)(r2 - 0x7F78), 4, lo, size)) { decline(ctx, body, F_32F24, D_ALIAS); return; }
    }
    const uint32_t r30 = toc_ld32(m, r2, -0x7F78, 34, 0x009A75F8u);
    const uint32_t a_tab = (uint32_t)((uint64_t)r30 - 0x7F60u);
    if (PPSN_UNLIKELY(hit(a_tab, 4, lo, size))) { decline(ctx, body, F_32F24, D_ALIAS); return; }
    const uint32_t obj2 = slot_to_object(rd32(m, a_tab), idx);
    {
        const uint32_t ea[7] = { fb, fb + 0xA0u, fb + 0x78u, fb + 0x80u, fb + 0x88u, fb - 0x80u, fb + 0x10u };
        const uint64_t v[7] = { r1, ctx->lr, ctx->gpr[29], ctx->gpr[30], ctx->gpr[31], (uint64_t)(r1 - 0x90u), 0x00032FFCull };
        st_run<7>(m, ea, v, fb - 0x80u, fb + 0xA0u);
    }
    Row o;
    abf8_eval(m, obj2, r4, o);
    if (!o.result && wws_assist(obj2, r4, 0x00032FFCu, 1)) abf8_eval(m, obj2, r4, o);   /* an owned manager: claim, help; then the words again */
    bump(g_abf8_out[o.early ? 0 : o.result ? 1 : 2]);
    abf8_commit(ctx, o, r4);
    if (o.result) { wr8(m, r3 + 0x66C, 0); ctx->gpr[3] = 2; } else ctx->gpr[3] = 1;   /* r4 stays what func_0038ABF8 left: its r4 is reloaded after the call */
    tick(F_32F24);
}

/* ---- func_00323D8C ------------------------------------------------------------------------------------------------ */
static void hook_323d8c(ppu_context* ctx, ppu_hook_body body)
{
    if (PPSN_UNLIKELY(!(first_bits() & 4u))) first_call(F_323D8C, ctx);
    bump(g_calls[F_323D8C]);
    const ppu_mm m = ppu_mm_take();
    const uint64_t r1 = ctx->gpr[1], r2 = ctx->gpr[2], r3 = ctx->gpr[3];
    const uint32_t fa = (uint32_t)(r1 - 0xA0u), fb = fa - 0x90u, fc = fb - 0x80u;   /* the three frames, top to bottom */
    const uint32_t lo = fc, size = 0x1C8u;                                           /* [r1 - 0x1B0, r1 + 0x18) */
    if (PPSN_UNLIKELY(!in(m, lo, size))) { decline(ctx, body, F_323D8C, D_STACK); return; }
    const uint32_t a_1d8 = (uint32_t)(r3 + 0x1D8), a_190 = (uint32_t)(r3 + 0x190);
    if (PPSN_UNLIKELY(hit(a_1d8, 4, lo, size) || hit(a_190, 4, lo, size))) { decline(ctx, body, F_323D8C, D_ALIAS); return; }
    if ((int32_t)rd32(m, a_1d8) != 0) { decline(ctx, body, F_323D8C, D_VIRT); return; }
    const uint32_t P = rd32(m, a_190);                                              /* the job: func_00032F24's r3 */
    if ((int32_t)P == 0) { decline(ctx, body, F_323D8C, D_VIRT); return; }
    const uint32_t a_cnt = (uint32_t)(P + 0x66Cu), a_idx = (uint32_t)(P + 0x610u);
    if (PPSN_UNLIKELY(hit(a_cnt, 1, lo, size) || hit(a_idx, 1, lo, size))) { decline(ctx, body, F_323D8C, D_ALIAS); return; }
    if (rd8(m, a_cnt) == 0) { decline(ctx, body, F_323D8C, D_COUNT0); return; }
    const int32_t idx = (int32_t)(int8_t)rd8(m, a_idx);
    if (idx == -1) { decline(ctx, body, F_323D8C, D_DONE); return; }
    if (!toc_folded(r2, 34)) {
        if (hit((uint32_t)(r2 - 0x7F78), 4, lo, size)) { decline(ctx, body, F_323D8C, D_ALIAS); return; }
    }
    const uint32_t r30 = toc_ld32(m, r2, -0x7F78, 34, 0x009A75F8u);
    const uint32_t a_tab = (uint32_t)((uint64_t)r30 - 0x7F60u);
    if (PPSN_UNLIKELY(hit(a_tab, 4, lo, size))) { decline(ctx, body, F_323D8C, D_ALIAS); return; }
    const uint32_t obj2 = slot_to_object(rd32(m, a_tab), idx);
    const uint32_t r4 = (uint32_t)(P + 0x610u);
    {   /* func_00323D8C's frame, func_00032F24's (its callee-saves are the values 323D8C leaves in the context:
         * r29 / r30 its own, r31 = the entity), func_0038ABF8's */
        const uint32_t ea[13] = { fa, fa + 0x78u, fa + 0xB0u, fa + 0x80u, fa + 0x98u, fa + 0x88u,
                                  fb, fb + 0xA0u, fb + 0x78u, fb + 0x80u, fb + 0x88u,
                                  fc, fc + 0x90u };
        const uint64_t v[13] = { r1, ctx->gpr[27], ctx->lr, ctx->gpr[28], ctx->gpr[31], ctx->gpr[29],
                                 (uint64_t)(r1 - 0xA0u), 0x00323E28ull, ctx->gpr[29], ctx->gpr[30], r3,
                                 (uint64_t)(r1 - 0xA0u - 0x90u), 0x00032FFCull };
        st_run<13>(m, ea, v, fc, fa + 0xB0u);
    }
    Row o;
    abf8_eval(m, obj2, r4, o);
    if (!o.result && wws_assist(obj2, r4, 0x00323E28u, 2)) abf8_eval(m, obj2, r4, o);   /* an owned manager: claim, help; then the words again */
    if (o.result) { decline(ctx, body, F_323D8C, D_DONE); return; }   /* 2 = done: the completion calls are the lifted body's */
    abf8_commit(ctx, o, r4);
    ctx->gpr[3] = 1;                                                  /* r4: func_0038ABF8's, which func_00032F24 passes on */
    bump(g_abf8_out[o.early ? 0 : 2]);
    tick(F_323D8C);
}

/* ---- func_0029A8EC ------------------------------------------------------------------------------------------------ */
/* The drain loop re-walks the pending list until it is empty, so with nothing finished it only reads.  This runs the
 * walk natively, with no stores at all, until an entry needs the lifted body's work (a token of slot -1, or a finished
 * one) or the list is empty, and then hands the call to the lifted body from its entry (the head of the list again).
 * The lifted passes it replaces wrote only a stack cursor and the cursor chain, both pushed and popped each pass. */
static void idle_scan(ppu_context* ctx)
{
    const ppu_mm m = ppu_mm_take();
    const uint64_t r2 = ctx->gpr[2], obj = ctx->gpr[3];
    const uint32_t head_ea = (uint32_t)(obj + 0x40144ull);
    uint32_t node = rd32(m, head_ea);
    if ((int32_t)node == 0) return;                                  /* nothing pending: the lifted body returns at once */
    const uint32_t r30 = toc_ld32(m, r2, -0x7BEC, 261, 0x009B0C78u);
    const uint32_t a_tab = (uint32_t)((uint64_t)r30 - 0x7FC0u);
    uint32_t passes = 0, nodes = 0;
    for (;;) {
        const uint32_t tab = rd32(m, a_tab);
        bool ready = false;
        while ((int32_t)node != 0) {
            const uint32_t tok = (uint32_t)(node + 0x18u);
            const int32_t idx = (int32_t)(int8_t)rd8(m, tok);
            if (idx == -1) { ready = true; break; }
            const uint32_t obj = slot_to_object(tab, idx);
            Row o;
            abf8_eval(m, obj, tok, o);
            nodes++;
            if (!o.result && wws_assist(obj, tok, kDrainRet, 0)) abf8_eval(m, obj, tok, o);   /* an owned manager: claim, help; then the words again */
            if (o.result) { ready = true; break; }
            node = rd32(m, (uint32_t)(node + 0x20u));
        }
        if (ready) break;
        passes++;
        if (g_idle_sleep_us && passes >= g_idle_spin) {
            struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = (long)g_idle_sleep_us * 1000L;
            nanosleep(&ts, 0);
            bump(g_drain_idle_sleeps);
        }
        node = rd32(m, head_ea);
        if ((int32_t)node == 0) break;                               /* drained meanwhile */
    }
    bump_n(g_drain_idle_passes, passes);
    bump_n(g_drain_nodes, nodes);
    if (passes) bump(g_drain_idle_calls);
}

static void hook_29a8ec(ppu_context* ctx, ppu_hook_body body)
{
    if (PPSN_UNLIKELY(!(first_bits() & 8u))) first_call(F_29A8EC, ctx);
    bump(g_calls[F_29A8EC]);
    idle_scan(ctx);
    tick(F_29A8EC);
    if (PPSN_UNLIKELY(g_dw_on)) {
        t_dw = DrainWait{ 0, 0, 0 };                                  /* a new drain: its first pass is not the old one's */
        ppu_hook_call(ctx, body);
        t_dw = DrainWait{ 0, 0, 0 };                                  /* and the thread's next poll site is not a drain */
        return;
    }
    ppu_hook_call(ctx, body);
}

/* ---- log, switches ------------------------------------------------------------------------------------------------- */
static ppu_hook_fn const kHook[NF] = { hook_abf8, hook_32f24, hook_323d8c, hook_29a8ec };

static void first_call(int f, const ppu_context* ctx)
{
    if (__atomic_fetch_or(&g_first, 1u << f, __ATOMIC_RELAXED) & (1u << f)) return;
    fprintf(stderr, "[scan-native] first call %s: native hook live (lr=0x%08X r1=0x%08X r3=0x%08X r4=0x%08X)\n", kName[f],
            (uint32_t)ctx->lr, (uint32_t)ctx->gpr[1], (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4]);
}

static void report(int force)
{
    const unsigned long long now = ps3_qpc_us();
    if (!force && (g_log_us == 0 || now < __atomic_load_n(&g_next_us, __ATOMIC_RELAXED))) return;
    __atomic_store_n(&g_next_us, now + g_log_us, __ATOMIC_RELAXED);        /* any guest thread that calls a hook may get here */
    char d[400]; int p = 0;
    for (int f = 0; f < 3; f++) {
        uint64_t sum = 0; for (int w = 0; w < ND; w++) sum += ld(g_decl[f][w]);
        if (sum && p < (int)sizeof d - 120) {
            p += snprintf(d + p, sizeof d - p, " %s:", kName[f] + 5);
            for (int w = 0; w < ND; w++) if (ld(g_decl[f][w]) && p < (int)sizeof d - 60) p += snprintf(d + p, sizeof d - p, " %s %llu", kWhy[w], (unsigned long long)ld(g_decl[f][w]));
        }
    }
    if (!p) snprintf(d, sizeof d, " none");
    const uint64_t dws = ld(g_dw_sleeps);
    char wp[96]; wp[0] = 0;       /* the WWS runner's share of the polls (nothing while the runner is off: the line is as before) */
    if (ld(g_wws_polls[0]) | ld(g_wws_polls[1]) | ld(g_wws_polls[2]))
        snprintf(wp, sizeof wp, " | wws runner polls: drain %llu, 32f24 %llu, 323d8c %llu", (unsigned long long)ld(g_wws_polls[0]),
                 (unsigned long long)ld(g_wws_polls[1]), (unsigned long long)ld(g_wws_polls[2]));
    fprintf(stderr, "[scan-native] t=%llus abf8 %llu native (early %llu, done %llu, wait %llu) | 32f24 %llu of %llu | 323d8c %llu of %llu | "
            "29a8ec %llu calls, idle %llu passes in %llu calls, %llu nodes, %llu sleeps | "
            "drain-wait %s: %llu polls, %llu quiet passes, %llu sleeps (%llu us, avg %llu us), %llu finished, %llu re-anchored | declined:%s%s\n",
            (now - g_t0_us) / 1000000ull, (unsigned long long)native_of(F_ABF8), (unsigned long long)ld(g_abf8_out[0]),
            (unsigned long long)ld(g_abf8_out[1]), (unsigned long long)ld(g_abf8_out[2]),
            (unsigned long long)native_of(F_32F24), (unsigned long long)ld(g_calls[F_32F24]),
            (unsigned long long)native_of(F_323D8C), (unsigned long long)ld(g_calls[F_323D8C]),
            (unsigned long long)ld(g_calls[F_29A8EC]), (unsigned long long)ld(g_drain_idle_passes),
            (unsigned long long)ld(g_drain_idle_calls), (unsigned long long)ld(g_drain_nodes),
            (unsigned long long)ld(g_drain_idle_sleeps), g_dw_on ? "on" : "off",
            (unsigned long long)ld(g_dw_polls), (unsigned long long)ld(g_dw_passes), (unsigned long long)dws,
            (unsigned long long)ld(g_dw_sleep_total_us), (unsigned long long)(dws ? ld(g_dw_sleep_total_us) / dws : 0),
            (unsigned long long)ld(g_dw_finished), (unsigned long long)ld(g_dw_reanchor), d, wp);
    lod_report(now);
}

static inline void tick(int f)
{
    if (PPSN_UNLIKELY((ld(g_calls[f]) & 0x3FFFu) == 0)) report(0);
}
static inline uint64_t native_of(int f)
{
    uint64_t d = 0;
    if (f != F_29A8EC) for (int w = 0; w < ND; w++) d += ld(g_decl[f][w]);
    return ld(g_calls[f]) - d;
}

} /* namespace ppsn */

/* After the lift's slots are registered and env.txt is applied (ppu_run), before any guest code. */
extern "C" void ppu_scan_native_init(void)
{
    using namespace ppsn;
    static int done = 0;
    if (done++) return;
    const char* e = getenv("PS3_MAIN_SCAN_NATIVE");
    g_t0_us = ps3_qpc_us();
    if (!(e && e[0] == '1')) {
        fprintf(stderr, "[scan-native] off (PS3_MAIN_SCAN_NATIVE is not 1): the lifted job-status scan runs as lifted\n");
        lod_init();
        return;
    }
    uint32_t mask = 15;
    if ((e = getenv("PS3_MAIN_SCAN_NATIVE_FUNCS")) && *e) mask = (uint32_t)strtoul(e, 0, 0) & 15u;
    if ((e = getenv("PS3_MAIN_SCAN_NATIVE_LOG")) && *e) g_log_us = (unsigned long long)strtoul(e, 0, 10) * 1000000ull;
    if ((e = getenv("PS3_MAIN_SCAN_IDLE_SLEEP_US")) && *e) g_idle_sleep_us = (uint32_t)strtoul(e, 0, 10);
    if ((e = getenv("PS3_MAIN_SCAN_IDLE_SPIN")) && *e) g_idle_spin = (uint32_t)strtoul(e, 0, 10);
    char list[160]; int p = 0, missing = 0;
    for (int f = 0; f < NF; f++) {
        if (!(mask & (1u << f))) continue;
        if (!ppu_hook_exists(kAddr[f])) { missing++; fprintf(stderr, "[scan-native] %s: this lift has no hook slot (lift with switch/hooks-switch.txt): native off\n", kName[f]); continue; }
        if (ppu_hook_set(kAddr[f], kHook[f])) { g_enabled_mask |= 1u << f; p += snprintf(list + p, sizeof list - p, " %s", kName[f] + 5); }
    }
    /* drain wait: needs both the hook that sees the drain start (29a8ec) and the one that sees its polls (abf8) */
    const char* w = getenv("PS3_MAIN_DRAIN_WAIT");
    const bool want = (w && *w) ? (w[0] != '0') : g_idle_sleep_us > 0;
    if ((e = getenv("PS3_MAIN_DRAIN_WAIT_US")) && *e) g_dw_sleep_us = (uint32_t)strtoul(e, 0, 10);
    else if (g_idle_sleep_us) g_dw_sleep_us = g_idle_sleep_us;
    if ((e = getenv("PS3_MAIN_DRAIN_WAIT_SPIN")) && *e) g_dw_spin = (uint32_t)strtoul(e, 0, 10);
    if (g_dw_spin < 1) g_dw_spin = 1;
    if (g_dw_sleep_us > 100000) g_dw_sleep_us = 100000;
    const uint32_t need = (1u << F_ABF8) | (1u << F_29A8EC);
    g_dw_on = want && g_dw_sleep_us > 0 && (g_enabled_mask & need) == need;
    char dw[200];
    if (g_dw_on) snprintf(dw, sizeof dw, "ON (the lifted drain sleeps %u us before each pass after %u quiet ones; PS3_MAIN_DRAIN_WAIT=0 kills it)", g_dw_sleep_us, g_dw_spin);
    else snprintf(dw, sizeof dw, "off (%s)", want ? "it needs the 0038ABF8 and 0029A8EC hooks and a sleep above 0 us" : "PS3_MAIN_DRAIN_WAIT=1 turns it on");
    fprintf(stderr, "[scan-native] ON (PS3_MAIN_SCAN_NATIVE=1): native bodies for%s%s; idle sleep %u us after %u passes; counters every %llu s; drain wait %s\n",
            p ? list : " nothing", missing ? " (some slots missing)" : "", g_idle_sleep_us, g_idle_spin, g_log_us / 1000000ull, dw);
    lod_init();
}

/* test access: every counter */
extern "C" void ppu_scan_native_stats(uint64_t out[48])
{
    using namespace ppsn;
    memset(out, 0, 48 * sizeof(uint64_t));
    for (int f = 0; f < NF; f++) { out[f] = ld(g_calls[f]); out[4 + f] = native_of(f); for (int w = 0; w < ND; w++) out[8 + f * 5 + w] = ld(g_decl[f][w]); }
    out[28] = ld(g_abf8_out[0]); out[29] = ld(g_abf8_out[1]); out[30] = ld(g_abf8_out[2]);
    out[31] = ld(g_drain_idle_calls); out[32] = ld(g_drain_idle_passes); out[33] = ld(g_drain_idle_sleeps); out[34] = ld(g_drain_nodes);
    out[35] = ld(g_dw_polls); out[36] = ld(g_dw_passes); out[37] = ld(g_dw_sleeps); out[38] = ld(g_dw_sleep_total_us);
    out[39] = ld(g_dw_finished); out[40] = ld(g_dw_reanchor); out[41] = g_dw_on;
    out[42] = ld(g_wws_polls[0]); out[43] = ld(g_wws_polls[1]); out[44] = ld(g_wws_polls[2]);
}
/* test access: the animation LOD counters */
extern "C" void ppu_scan_native_lod_stats(uint64_t out[32])
{
    using namespace ppsn;
    memset(out, 0, 32 * sizeof(uint64_t));
    out[0] = ld(g_lod_c0); out[1] = ld(g_lod_real); out[2] = ld(g_lod_skip[LT_MID]) + ld(g_lod_skip[LT_FAR]);
    out[3] = ld(g_lod_c8_out); out[4] = ld(g_lod_c8_in); out[5] = ld(g_lod_c8_noent);
    out[6] = ld(g_lod_ws_same); out[7] = ld(g_lod_ws_next); out[8] = ld(g_lod_ws_in);
    for (int t = 0; t < NLT; t++) { out[9 + t] = ld(g_lod_eval[t]); out[12 + t] = ld(g_lod_skip[t]); }
    for (int w = 0; w < NLF; w++) out[15 + w] = ld(g_lod_forced[w]);
    out[23] = g_lod_mode; out[24] = g_lod_refused; out[25] = g_lod_tick;
    out[26] = ld(g_lod_cole_n); out[27] = ld(g_lod_cole_far); out[28] = ld(g_lod_cole_max_milli); out[29] = ld(g_lod_c8_other);
}
/* the call at the entry of func_000323C8 (its lifted unit tests ppu_anim_lod_diag first) */
extern "C" void ppu_anim_lod_note_323c8(ppu_context* ctx) { ppsn::lod_note_323c8(ctx); }
extern "C" void ppu_scan_native_report(void) { ppsn::report(1); }

#endif /* PPU_SCAN_NATIVE_H */
