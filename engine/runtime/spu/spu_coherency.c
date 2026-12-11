/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line spinlock. Everything that WRITES it runs
 * with the lock-line lock held (the SPU's GETLLAR, the PPU's coherent store),
 * so the read-modify-write on a shared bitmap byte is serialized. Only
 * spu_coh_is_reserved reads without the lock, which is the entire point: it is
 * on every PPU store.
 */

#include <stdlib.h>
#include "../../include/ps3emu/log_first.h"   /* PS3_LOG_FIRST */
#include "spu_coherency.h"
#include "../../include/ps3emu/ps3_limits.h"   /* PS3RECOMP_LIMITS: runtime gauges */
#ifndef _WIN32
#include <execinfo.h>
#include <dlfcn.h>
#endif

#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

extern uint8_t* vm_base;   /* the guest address space (the lock-line commands' memory) */

/* PS3_COH_FAST (default 1 under __SWITCH__, 0 elsewhere; -DPS3_COH_FAST=1 turns it on in a host build; build the unit tests both ways):
 * the reservation walks that every lock-line command makes, without the cost the Switch's Cortex-A57 charges for them.
 *   - A walker of the context registry or of the PPU reservation records (a PUTLLC / PUTLLUC commit, a PPU store to a
 *     reserved line) read every slot with a load-ACQUIRE. On AArch64 that is an LDAR, and LDARs do not overlap each other,
 *     so a pass over 9 contexts and up to a few dozen PPU records was one serialized chain of L1 hits per commit. The
 *     loads need no acquire: what orders them is the full fence the walker issues first (ppu_resv_clear) or the lock-line
 *     stripe it holds (notify_spus: a slot is cleared only under every stripe, and filled by a release compare-and-swap),
 *     and a context pointer is dereferenced through an address dependency. They are relaxed loads now: the same values, the same order of
 *     decisions, pipelined.
 *   - A GETLLAR asked "is my context in the registry?" with a scan of every slot. Each thread remembers the slot it was
 *     found or put in last and looks there first (a plain load of that one slot, compared with the context's address): a
 *     hit is the same answer the scan gives; a miss runs the old scan. */
#ifndef PS3_COH_FAST
#  ifdef __SWITCH__
#    define PS3_COH_FAST 1
#  else
#    define PS3_COH_FAST 0
#  endif
#endif
#if PS3_COH_FAST
#  define COH_SCAN_ORDER __ATOMIC_RELAXED
#else
#  define COH_SCAN_ORDER __ATOMIC_ACQUIRE
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * spinlock, same semantics, now shared. _InterlockedExchange is a clang-cl/MSVC
 * intrinsic (no runtime library symbol needed); elsewhere use the C11
 * equivalent, which lowers to the same LL/SC or lock-xchg on every target.
 * ===========================================================================*/
/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with
 * a pause, and yield after a long wait. The bare exchange loop let GH3's four
 * idle job-policy pollers saturate the line and delay every other SPU atomic
 * -- FMOD's mixer task among them, 25-40 ms at a time -- and on POSIX, where
 * it lasted longest, it was 10% of all busy CPU in inFamous (T-0015).
 *
 * Striped since T-0015: one global lock for every atomic in the process
 * serialized SPUs and PPU threads working on unrelated lines. Each stripe
 * sits on its own 128-byte host line (Apple silicon's line size), so two
 * stripes never share one. */
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
typedef struct { __declspec(align(128)) volatile long v; volatile long seq; char pad[120]; } ll_stripe;
static ll_stripe g_ll[SPU_LL_STRIPES];
/* After ~1 ms of spinning (six rounds of 4096 pauses) the waiter sleeps instead
 * (upstream ps3recomp 61186bef, MaChInEgUn3, MIT). SwitchToThread only hands the
 * core to a thread queued on this same processor, and Sleep(0) only to one of
 * equal or higher priority -- neither reaches a lower-priority holder that is
 * waiting for a core, which waiters above its priority could keep off the CPU
 * for tens of milliseconds. A normal wait is far under a microsecond and never
 * gets here. SPU_LOCKLINE_SLEEP=0 keeps the plain spin. */
static int s_ll_sleep = -1;
/* PS3_SPU_LL_SPIN_US=<n> (default 50; 0 = the count-based spin below) and
 * PS3_SPU_LL_SLEEP_MS=<m> (default 2): a waiter's yields are paced by the time
 * it has waited, not by a pause count that runs on across every handoff it
 * loses. It spins (PAUSE) until it has waited n us, then yields once per n us,
 * and only after m ms of waiting does it Sleep(1) (the priority-inversion case
 * above). The count-based loop reached its Sleep(1) -- 1-2 ms of a stalled SPU
 * or main thread -- after six rounds of 4096 pauses, a few hundred
 * microseconds on these cores, which a busy line (the SPURS control line under
 * a wake storm, its holders making wake syscalls) can reach without anything
 * being wrong; in the fight profiles the lock-line lock was 1.5-2% of all SPU
 * busy time with a third of it inside the yield. A seqlock reader waiting for
 * a writer to leave (ll_seq_begin) yields on the same clock: it spun without
 * one, so a reader could spin for as long as a writer stayed descheduled. */
static int     s_ll_spin_us = -1;
static int64_t s_ll_spin_qpc, s_ll_sleep_qpc;
static __attribute__((noinline, cold)) int ll_spin_init(void)
{
    const char* e = getenv("PS3_SPU_LL_SPIN_US");
    int us = e ? atoi(e) : 50;
    if (us < 0) us = 0;
    if (us > 100000) us = 100000;
    const char* m = getenv("PS3_SPU_LL_SLEEP_MS");
    int ms = m ? atoi(m) : 2;
    if (ms < 1) ms = 1;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    s_ll_spin_qpc  = (int64_t)us * f.QuadPart / 1000000;
    s_ll_sleep_qpc = (int64_t)ms * f.QuadPart / 1000;
    if (s_ll_spin_qpc < 1) s_ll_spin_qpc = 1;
    if (s_ll_sleep < 0) { const char* z = getenv("SPU_LOCKLINE_SLEEP"); s_ll_sleep = !(z && z[0] == '0'); }
    __atomic_store_n(&s_ll_spin_us, us, __ATOMIC_RELEASE);
    return us;
}
static inline int ll_spin_us(void)
{
    const int v = __atomic_load_n(&s_ll_spin_us, __ATOMIC_ACQUIRE);
    return __builtin_expect(v >= 0, 1) ? v : ll_spin_init();
}
static inline int64_t ll_qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
/* One wait step of the timed spin: `t0` = when the wait began, `next` = the
 * next yield deadline (both QPC ticks). Called every 32 pauses. */
static inline void ll_wait_step(int64_t t0, int64_t* next)
{
    const int64_t now = ll_qpc();
    if (now < *next) return;
    if (s_ll_sleep && now - t0 >= s_ll_sleep_qpc) Sleep(1); else SwitchToThread();
    *next = ll_qpc() + s_ll_spin_qpc;
}
static __attribute__((noinline)) void ll_take_timed(ll_stripe* s)
{
    /* Most waits are a holder's few hundred nanoseconds: no clock for those. */
    for (int k = 0; k < 64; k++) {
        _mm_pause();
        if (!s->v && !_InterlockedExchange(&s->v, 1)) return;
    }
    const int64_t t0 = ll_qpc();
    int64_t next = t0 + s_ll_spin_qpc;
    do {
        while (s->v) {
            for (int k = 0; k < 32; k++) { _mm_pause(); if (!s->v) break; }
            if (s->v) ll_wait_step(t0, &next);
        }
    } while (_InterlockedExchange(&s->v, 1));
}
static void ll_take(ll_stripe* s)
{
    if (__builtin_expect(_InterlockedExchange(&s->v, 1) == 0, 1)) goto got;
    if (ll_spin_us()) { ll_take_timed(s); goto got; }
    {
        unsigned spins = 0, rounds = 0;
        do {
            do {
                _mm_pause();
                if (++spins >= 4096) {
                    spins = 0;
                    if (s_ll_sleep < 0) { const char* e = getenv("SPU_LOCKLINE_SLEEP"); s_ll_sleep = !(e && e[0] == '0'); }
                    if (rounds++ < 6 || !s_ll_sleep) SwitchToThread(); else Sleep(1);
                }
            } while (s->v);
        } while (_InterlockedExchange(&s->v, 1));
    }
got:
    _InterlockedIncrement(&s->seq);                  /* odd: a writer is in */
}
static void ll_drop(ll_stripe* s) { _InterlockedIncrement(&s->seq); _InterlockedExchange(&s->v, 0); }
static __attribute__((noinline)) long ll_seq_wait(ll_stripe* s)
{
    long q;
    if (!ll_spin_us()) {
        while ((q = s->seq) & 1) _mm_pause();
        return q;
    }
    for (int k = 0; k < 64; k++) { _mm_pause(); if (!((q = s->seq) & 1)) return q; }
    const int64_t t0 = ll_qpc();
    int64_t next = t0 + s_ll_spin_qpc;
    for (;;) {
        for (int k = 0; k < 32; k++) { if (!((q = s->seq) & 1)) return q; _mm_pause(); }
        ll_wait_step(t0, &next);
    }
}
static uint32_t ll_seq_begin(ll_stripe* s)
{
    long q = s->seq;
    if (__builtin_expect(q & 1, 0)) q = ll_seq_wait(s);
    MemoryBarrier();
    return (uint32_t)q;
}
static int ll_seq_valid(ll_stripe* s, uint32_t q) { MemoryBarrier(); return (uint32_t)s->seq == q; }
#else
#include <stdatomic.h>
#include <sched.h>
typedef struct { _Alignas(128) atomic_int v; atomic_uint seq; char pad[120]; } ll_stripe;
static ll_stripe g_ll[SPU_LL_STRIPES];
static inline void ll_pause(void)
{
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
static void ll_take(ll_stripe* s)
{
    unsigned spins = 0;
    while (atomic_exchange_explicit(&s->v, 1, memory_order_acquire)) {
        do {
            ll_pause();
            if (++spins >= 4096) { spins = 0; sched_yield(); }
        } while (atomic_load_explicit(&s->v, memory_order_relaxed));
    }
    /* Seqlock writer: odd while held, and the increment ordered before any
     * write the holder makes (Boehm's seqlock pattern). */
    const unsigned q = atomic_load_explicit(&s->seq, memory_order_relaxed);
    atomic_store_explicit(&s->seq, q + 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
}
static void ll_drop(ll_stripe* s)
{
    const unsigned q = atomic_load_explicit(&s->seq, memory_order_relaxed);
    atomic_store_explicit(&s->seq, q + 1u, memory_order_release);
    atomic_store_explicit(&s->v, 0, memory_order_release);
}
/* PS3_SPU_LL_SEQ_YIELD=<n> (default 512 in the Switch build, 0 elsewhere; 0 = never yield, the old loop): a seqlock reader waits for a
 * writer to leave its stripe. The writer's critical section is a few hundred nanoseconds, so a reader
 * that has spun this many pauses is waiting for a writer that is not running -- preempted while it held
 * the stripe, which with five SPU threads, the PPU threads and the RSX thread on four cores is not rare.
 * The old loop kept the reader on its core for the rest of its time slice (on AArch64 `yield` is a hint
 * that most cores execute as a NOP, so the loop is also an uninterrupted stream of loads of the line the
 * writer needs back); it was 1.2-2.4% of all busy CPU time in the gameplay profiles (spu_lockline_read_begin).
 * Now the reader offers its core to a runnable thread every n pauses, as ll_take already does for
 * writers every 4096. It changes when a waiting reader runs, not what it reads or in what order: the
 * acquire load of the sequence word and the retry loop are as before. (The Windows build of this file
 * yields on a clock, ll_wait_step.) */
static int s_ll_seq_yield = -1;
static __attribute__((noinline, cold)) int ll_seq_yield_init(void)
{
    const char* e = getenv("PS3_SPU_LL_SEQ_YIELD");
#ifdef __SWITCH__
    int n = e ? atoi(e) : 512;      /* the Switch build */
#else
    int n = e ? atoi(e) : 0;        /* the PC builds: upstream's loop, no yield, unless asked for */
#endif
    if (n < 0) n = 0;
    __atomic_store_n(&s_ll_seq_yield, n, __ATOMIC_RELAXED);
    return n;
}
static __attribute__((noinline)) unsigned ll_seq_wait(ll_stripe* s)
{
    int n = __atomic_load_n(&s_ll_seq_yield, __ATOMIC_RELAXED);
    if (__builtin_expect(n < 0, 0)) n = ll_seq_yield_init();
    unsigned q, spins = 0;
    while ((q = atomic_load_explicit(&s->seq, memory_order_acquire)) & 1u) {
        ll_pause();
        if (n && ++spins >= (unsigned)n) { spins = 0; sched_yield(); }
    }
    return q;
}
static uint32_t ll_seq_begin(ll_stripe* s)
{
    const unsigned q = atomic_load_explicit(&s->seq, memory_order_acquire);
    return __builtin_expect(!(q & 1u), 1) ? q : ll_seq_wait(s);
}
static int ll_seq_valid(ll_stripe* s, uint32_t q)
{
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(&s->seq, memory_order_relaxed) == q;
}
#endif

/* Which stripe guards a line: neighbouring lines and lines a power-of-two
 * apart (job lists, per-SPU arrays) spread out. */
static inline unsigned ll_stripe_of(uint32_t ea)
{
    const uint32_t line = ea >> 7;
    return (line ^ (line >> 6) ^ (line >> 12) ^ (line >> 18)) & (SPU_LL_STRIPES - 1u);
}

/* SPU_LL_GLOBAL=1: every transaction takes one single lock -- exactly the
 * global lock this replaced (not all 64 stripes, which costs far more), for
 * an A/B in the same binary. */
/* The read of the environment is out of line: with it inline, every function that asks which lock to take had a frame
 * and saved registers for a call it makes once. Same switch, same answer. */
static int s_ll_global = -1;   /* plain int: __atomic builtins below */
static __attribute__((noinline, cold)) int ll_global_init(void)
{
    const int v = getenv("SPU_LL_GLOBAL") ? 1 : 0;
    __atomic_store_n(&s_ll_global, v, __ATOMIC_RELAXED);
    return v;
}
static inline int ll_global(void)
{
    const int v = __atomic_load_n(&s_ll_global, __ATOMIC_RELAXED);
    return __builtin_expect(v >= 0, 1) ? v : ll_global_init();
}

uint64_t spu_lockline_mask_ea(uint32_t ea)
{
    return ll_global() ? ~0ull : 1ull << ll_stripe_of(ea);
}

uint64_t spu_lockline_mask_range(uint32_t ea, uint32_t len)
{
    if (!len) return 0;
    if (ll_global()) return ~0ull;
    const uint32_t first = ea & ~127u, last = (uint32_t)(ea + (len - 1u)) & ~127u;
    if (last - first >= 128u * 4u * SPU_LL_STRIPES) return ~0ull;
    uint64_t m = 0;
    for (uint32_t line = first; ; line += 128u) {
        m |= 1ull << ll_stripe_of(line);
        if (line == last) break;
    }
    return m;
}

static ll_stripe g_ll_single;     /* SPU_LL_GLOBAL: the one lock */
static int ll_global(void);

/* ---------------------------------------------------------------------------
 * PS3_SPU_WAKE_DEFER (default 1; 0 = wake inside the lock as before)
 *
 * A notifier (a PUTLLC/PUTLLUC commit, an SPU DMA PUT, a coherent PPU store)
 * breaks reservations and raises SPU_EVENT_LR with the line's stripe held --
 * that is the guest-visible part and it stays exactly where it was. The HOST
 * wake of a parked SPU thread (WakeAllConditionVariable -> a kernel call, ~1-3
 * us, once per parked SPU) used to run there too, so every SPU woken by the
 * notifier, and every other SPU waiting for the same stripe -- the five SPURS
 * kernels all reserve the one control line the main thread's job kick writes --
 * waited for the notifier's remaining wake syscalls before it could even read
 * the line (a GETLLAR spins while the stripe's sequence is odd). Now the wakes
 * are queued per notifying thread and issued when it drops its last stripe:
 * the line is free again before the first woken SPU gets there.
 *
 * A queued wake goes to the OS only if the SPU thread is in the sleeping part of
 * its wait (spu_context.coh_parked); a running or spinning SPU (PS3_SPU_SPIN_US)
 * sees its event bit by itself, and its notifier -- often the main thread's
 * job kick -- no longer pays a wake call for it. The wake goes through the
 * waiter's lock (spu_ch_wake_sync), which also closes the window between a
 * waiter's readiness test and its sleep. A context
 * on the queue is pinned by coh_wake_ref (spu_coh_unregister waits for zero),
 * because a transient job context may be unregistered and freed as soon as the
 * notifier lets go of the stripes. A notify made without a stripe held (none
 * today) wakes at once, as before.
 * -------------------------------------------------------------------------*/
#define COH_DEFER_MAX 32
typedef struct { int depth, n; spu_context* c[COH_DEFER_MAX]; } coh_defer_t;
#ifdef _WIN32
static __declspec(thread) coh_defer_t t_coh_defer;
#else
static __thread coh_defer_t t_coh_defer;
#endif
static int s_wake_defer = -1;
static __attribute__((noinline, cold)) int wake_defer_init(void)
{
    const char* e = getenv("PS3_SPU_WAKE_DEFER");
    const int on = !(e && e[0] == '0');
    __atomic_store_n(&s_wake_defer, on, __ATOMIC_RELAXED);
    return on;
}
static inline int wake_defer_on(void)
{
    const int v = __atomic_load_n(&s_wake_defer, __ATOMIC_RELAXED);
    return __builtin_expect(v >= 0, 1) ? v : wake_defer_init();
}
/* ---------------------------------------------------------------------------
 * PS3_SPU_WAKE_ELIDE (default 0; 1 = on; 2 = count only)
 * hz-0.159: default off on the Switch too. Console A/B run122 (on) vs run123 (off), hz-0.158: spu_mfc_atomic_body was
 * 2.2% / 2.6% of SPU worker busy with this and PS3_SPU_PUTLLC_SAME on, 1.6% / 2.0% with both off -- they cost more than
 * they save on the A57.
 * It acts only with PS3_SPU_PUTLLC_SAME=1: the owed mark is set by spu_coh_notify_write_same, which only a skipped
 * (no-change) PUTLLC calls. With PUTLLC_SAME off, 1 and 2 print their mode below but change and count nothing.
 *
 * A PUTLLC that commits the bytes the line already holds (the SPURS kernel's workload select and poll write their
 * line back unchanged in about nine passes of ten) still breaks every peer's reservation and raises SPU_EVENT_LR on
 * it: that is guest-visible and stays exactly as it was (spu_coh_notify_write_same). What this switch changes is the
 * HOST wake of a peer that is asleep in spu_ch_wait waiting for that event. The peer's reservation was valid, so the
 * line held the bytes the peer had read when it went to sleep, and it holds them now: the pass the peer would run
 * on waking reads the bytes it already decided on. The wake costs a syscall in the writer (about a third of the
 * worker samples of the wake / yield classes in the console profiles) and a cold restart of the sleeper, which
 * finds nothing to do and sleeps again.
 *
 * So the writer does not wake it. It records, in bit 1 of the peer's coh_parked word (bit 0 = asleep, see spu_ch_wait),
 * that a wake is OWED, under the line's stripe. Every other notify of that line -- a PUTLLC that changes bytes, a
 * PUTLLUC, a DMA PUT, a PPU store, a store-conditional, anything that goes through spu_coh_notify_write /
 * _except / _from_ppu -- finds the mark on a context whose broken reservation still names the line (the dropped
 * reservation word keeps its address), clears it and queues the usual deferred wake; and the sleeper's own 10 ms
 * re-poll (spu_ch_wait) reads the event bit it already holds. The event bit, the dropped reservation, the order of
 * every operation and the memory contents are as before; only WHEN a parked host thread resumes can differ, which
 * is a legal schedule of a peer that was slow to run (a peer descheduled by the OS for a few milliseconds, as on a
 * four-core console running eight threads, behaves the same way).
 *
 * The mark is set only after a full fence that follows the event raise, and only when the peer is seen parked: the
 * same store-then-test pairing the deferred wake uses (spu_ch_wait stores coh_parked, fences, then tests the event;
 * a notifier that sees the peer not parked is therefore seen by it, and the peer does not sleep).
 * 2 = the old behaviour, plus a count of the wakes that 1 would have elided (a check for a first console run).
 * -------------------------------------------------------------------------*/
unsigned long g_spu_wake_same_brk;     /* reservations broken by a no-change PUTLLC (counted in mode 2 only) */
unsigned long g_spu_wake_elided;       /* ... of which the peer was parked: host wake replaced by an owed mark (mode 1) / counted (mode 2) */
unsigned long g_spu_wake_owed;         /* owed marks consumed: the wake a later notify of the line issued */
static int s_wake_elide = -1;
static __attribute__((noinline, cold)) int wake_elide_init(void)
{
    const char* e = getenv("PS3_SPU_WAKE_ELIDE");
    int v = (e && *e) ? atoi(e) : 0;   /* hz-0.159: 0 on every build (was 1 under __SWITCH__; see above) */
    if (v < 0 || v > 2) v = 0;
    static int s_said;
    if (!__atomic_exchange_n(&s_said, 1, __ATOMIC_ACQ_REL))
        fprintf(stderr, "[spu-coh] wake elide (PS3_SPU_WAKE_ELIDE): %s\n",
                v == 1 ? "on (a no-change PUTLLC marks a parked peer owed instead of waking it)" :
                v == 2 ? "count only (every wake as before)" : "off");
    __atomic_store_n(&s_wake_elide, v, __ATOMIC_RELAXED);
    return v;
}
static inline int wake_elide_mode(void)
{
    const int v = __atomic_load_n(&s_wake_elide, __ATOMIC_RELAXED);
    return __builtin_expect(v >= 0, 1) ? v : wake_elide_init();
}
static void coh_elide_report(void)
{
    fprintf(stderr, "[spu-coh] wake elide: %lu reservations broken by no-change PUTLLCs (mode 2 only), %lu of them with the peer parked (%s), %lu owed wakes issued by later notifies\n",
            __atomic_load_n(&g_spu_wake_same_brk, __ATOMIC_RELAXED), __atomic_load_n(&g_spu_wake_elided, __ATOMIC_RELAXED),
            wake_elide_mode() == 1 ? "elided" : "counted, still woken", __atomic_load_n(&g_spu_wake_owed, __ATOMIC_RELAXED));
}
static inline void coh_elide_count(unsigned long* ctr)
{
    const unsigned long n = __atomic_add_fetch(ctr, 1ul, __ATOMIC_RELAXED);
    if (ctr == &g_spu_wake_elided && (n & 0xFFFFul) == 1) coh_elide_report();   /* the first one, then every 65536 */
}

static inline void coh_relax(void)
{
#if defined(_MSC_VER)
    _mm_pause();
#else
    ll_pause();
#endif
}
static __attribute__((noinline)) void coh_defer_flush(void)
{
    coh_defer_t* d = &t_coh_defer;
    /* The event raises (under the stripes just dropped) before the reads of
     * coh_parked: the other half of the waiter's store-then-test. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (d->n > 0) {
        spu_context* c = d->c[--d->n];
        /* Only a thread that may be asleep needs the OS: a running or
         * spinning SPU reads its event bit itself (spu_ch_wait). */
        if (__atomic_load_n(&c->coh_parked, __ATOMIC_SEQ_CST) & 1) spu_ch_wake_sync(c);
        __atomic_fetch_sub(&c->coh_wake_ref, 1, __ATOMIC_RELEASE);
    }
}
/* The host wake for a context whose reservation a notifier just broke. */
static inline void coh_wake(spu_context* c)
{
    coh_defer_t* d = &t_coh_defer;
    if (d->depth > 0 && wake_defer_on()) {
        for (int i = 0; i < d->n; i++) if (d->c[i] == c) return;   /* already queued */
        if (d->n < COH_DEFER_MAX) {
            __atomic_fetch_add(&c->coh_wake_ref, 1, __ATOMIC_ACQ_REL);
            d->c[d->n++] = c;
            return;
        }
    }
    spu_ch_wake(c);
}
/* After `ctx` left the registry: no notifier still holds a queued wake for it. */
static void coh_wait_unpinned(spu_context* ctx)
{
    while (__atomic_load_n(&ctx->coh_wake_ref, __ATOMIC_ACQUIRE)) coh_relax();
}

void spu_lockline_lock_mask(uint64_t mask)
{
    if (!mask) return;
    if (ll_global()) ll_take(&g_ll_single);
    else
        while (mask) {                   /* ascending: the deadlock-free order */
            const int i = __builtin_ctzll(mask);
            ll_take(&g_ll[i]);
            mask &= mask - 1u;
        }
    t_coh_defer.depth++;
}

void spu_lockline_unlock_mask(uint64_t mask)
{
    if (!mask) return;
    if (ll_global()) ll_drop(&g_ll_single);
    else
        while (mask) {
            const int i = __builtin_ctzll(mask);
            ll_drop(&g_ll[i]);
            mask &= mask - 1u;
        }
    coh_defer_t* d = &t_coh_defer;
    if (--d->depth <= 0) { d->depth = 0; if (d->n) coh_defer_flush(); }
}

static ll_stripe* ll_for_read(uint32_t ea)
{
    return ll_global() ? &g_ll_single : &g_ll[ll_stripe_of(ea)];
}
uint32_t spu_lockline_read_begin(uint32_t ea)          { return ll_seq_begin(ll_for_read(ea)); }
int      spu_lockline_read_valid(uint32_t ea, uint32_t q) { return ll_seq_valid(ll_for_read(ea), q); }

void spu_lockline_lock(void)   { spu_lockline_lock_mask(~0ull); }
void spu_lockline_unlock(void) { spu_lockline_unlock_mask(~0ull); }

/* The single-line forms the SPU atomics use (spu_coherency.h). Same stripe, same take / drop, same deferred-wake
 * depth as spu_lockline_lock_mask / unlock_mask with spu_lockline_mask_ea(ea): without the mask round trip (a call,
 * a shift, a count-trailing-zeros loop) on either side of a PUTLLC / PUTLLUC. */
void spu_lockline_lock_ea(uint32_t ea)
{
    ll_take(ll_global() ? &g_ll_single : &g_ll[ll_stripe_of(ea)]);
    t_coh_defer.depth++;
}

void spu_lockline_unlock_ea(uint32_t ea)
{
    ll_drop(ll_global() ? &g_ll_single : &g_ll[ll_stripe_of(ea)]);
    coh_defer_t* d = &t_coh_defer;
    if (--d->depth <= 0) { d->depth = 0; if (d->n) coh_defer_flush(); }
}

/* The sequence word spu_lockline_read_begin / _valid read for `ea`, and the wait read_begin makes when it is odd. */
const uint32_t* spu_lockline_seq_ptr(uint32_t ea)
{
    return (const uint32_t*)(const void*)&ll_for_read(ea)->seq;
}

uint32_t spu_lockline_seq_wait(const uint32_t* seq)
{
    ll_stripe* s = (ll_stripe*)(void*)((char*)(void*)(uintptr_t)seq - offsetof(ll_stripe, seq));
    return (uint32_t)ll_seq_wait(s);
}

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
#define SPU_COH_LINE_SHIFT  7                                  /* 128-byte lines */
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

static unsigned char s_coh_bitmap[SPU_COH_BITMAP_SZ];

/* Zero until the first GETLLAR anywhere. Keeps the PPU fast path off the
 * bitmap entirely for a title that runs no SPU code, and keeps every existing
 * test that stores through vm_write* paying one compare against a hot global.
 * Written once, under the lock; read unlocked, where a stale zero costs at most
 * one missed event on the very first reservation of the run. */
/* On a cache line of its own: every PPU store reads it, and a neighbour that is
 * written (a counter, a pointer table) would take that line away from the PPU. */
static struct { int v; char pad[60]; } __attribute__((aligned(64))) s_coh_armed_line;
#define s_coh_armed (s_coh_armed_line.v)
/* The lifted code's inline store fast path (ppu_lifter.py's header) reads
 * the same two objects spu_coh_is_reserved does. */
int* const           g_spu_coh_armed  = &s_coh_armed_line.v;
unsigned char* const g_spu_coh_bitmap = s_coh_bitmap;

/* The lifted code's store page map (PPU_ST_PMAP, ppu-mem 2026-11-10; tools/ppu_fastpath.py):
 * one byte per 4 KB guest page. 1 = the store fast path (filled once by spu_coh_pmap_init,
 * by CAS from 0); bit 1 (2) = a line of the page has been reserved, set by coh_mark_line
 * before the line's bit and before its barrier, never cleared; 4 = a page the TOC folding
 * watches. Anything but exactly 1 sends a store down the old path (range, line bit, store,
 * re-check). All zero until the fill, so before it every store is careful. */
__attribute__((aligned(64))) unsigned char g_ppu_st_pmap[1u << 20];

void spu_coh_pmap_init(uint32_t lo, uint32_t hi, uint32_t wlo, uint32_t whi)
{
    /* fast: pages wholly at or above lo whose last byte + 7 is still below hi (no fast
     * store of up to 8 bytes can run past the inline range) */
    const uint32_t p0 = (uint32_t)(((uint64_t)lo + 4095u) >> 12);
    const uint32_t p1 = hi > 4096u + 7u ? (hi - 7u) >> 12 : 0u;
    uint32_t nfast = 0, nwatch = 0, nresv = 0;
    for (uint32_t p = p0; p < p1; p++) {
        const uint64_t a = (uint64_t)p << 12;
        const int watched = whi > wlo && a < whi && a + 4096u > wlo;
        unsigned char z = 0;
        if (__atomic_compare_exchange_n(&g_ppu_st_pmap[p], &z, (unsigned char)(watched ? 4u : 1u), 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
            watched ? nwatch++ : nfast++;
        else
            nresv++;                       /* a reservation got there first: stays careful */
    }
    fprintf(stderr, "[ppu-mem] store page map: %u fast pages (0x%08X..0x%08X), %u watched, %u reserved first\n",
            nfast, p0 << 12, p1 << 12, nwatch, nresv);
}

/* The SPU contexts that have reserved a line. (limits, 2026-11-09) Was 8, and
 * inFAMOUS 2 runs 7 SPU contexts at once (the SPURS group's 5 + two one-SPU
 * groups): one more -- a transient job context -- and the 9th "will not
 * receive lock-line events", a lost wake-up of the kind that hung the loading
 * screen. Now 32, and the hot walkers stop at the highest slot ever used
 * (s_coh_ctx_hi, raised by CAS like s_ppu_resv_hi), so a pass costs what it
 * did. PS3_COH_CTX_MAX=8 = the old size. */
#define SPU_COH_MAX_CTX 32
static spu_context* s_coh_ctxs[SPU_COH_MAX_CTX];
static int s_coh_ctx_hi;                          /* slots in use are below this */
static int s_coh_ctx_cap = -1;                    /* PS3_COH_CTX_MAX, read once */
static ps3_lim s_lim_coh_ctx = PS3_LIM_INIT("spu_coh_ctx", SPU_COH_MAX_CTX);
static ps3_lim s_lim_coh_ppu = PS3_LIM_INIT("spu_coh_ppu", 256);
#define COH_CTX_HI() __atomic_load_n(&s_coh_ctx_hi, __ATOMIC_ACQUIRE)

unsigned long g_spu_lr_raise = 0;

/* ---------------------------------------------------------------------------
 * PS3_SPU_COH_FILTER (default 0 = off, behaviour as before; 1 = on; read once at the first use and cached): a presence filter in
 * front of the context walk of a PPU store (spu_coh_notify_write_from_ppu -> notify_spus). The walk reads the reservation word of
 * every registered context, cache lines those contexts' own cores write at every GETLLAR, and it runs on every PPU store to a
 * line that was ever reserved (the bitmap is never cleared), most of them lines no context holds any more. The filter is a
 * table of counters indexed by a hash of the 128-byte line: a context holds one token, the counter of the bucket of its latest
 * GETLLAR. A PPU store whose line's counter is zero skips the walk.
 *   - A token is taken (coh_filter_take) in spu_coh_reserve, which every GETLLAR calls before it reads the line and before it
 *     publishes the reservation word: a read-modify-write of the bucket's counter, a swap of the context's held bucket, a full
 *     fence, then the release of the bucket held before. Taking the same bucket again costs one load.
 *   - A token is released only by the same context's next GETLLAR of another bucket (which dropped the old reservation first, RESV_DROP
 *     precedes spu_coh_reserve at both GETLLAR sites), or when the context leaves the registry (spu_coh_unregister, spu_coh_forget_range).
 *     A reservation that a notify broke keeps its token until then, so a counter is never below the number of live reservations
 *     of its bucket; an unreleased token only makes later stores walk when they need not.
 *   - Why a skipped walk is safe. A PPU store S writes the data, runs a full fence (the first statement of ppu_resv_clear, which
 *     spu_coh_notify_write_from_ppu runs just before), then loads the counter. A GETLLAR G does its counter read-modify-write and a full
 *     fence, then reads the line, then publishes. The two fences are totally ordered. G's fence first: S's load follows it and
 *     sees G's token (still held, see above), so S walks as it always did. S's fence first: G's read of the line follows it and
 *     sees S's data, so the reservation starts after the store and there is nothing to break, which is what a GETLLAR that follows
 *     a store gets on the hardware. A counter that reads zero therefore never hides a reservation whose snapshot predates the store.
 *     A GETLLAR that finds its bucket already held takes nothing and runs no fence of its own: the token has been held since an earlier
 *     GETLLAR of the same context, whose read-modify-write and fence precede this read, so the counter was not zero at any point since.
 *     This does not use the stripe, so it holds for stores made with or without it. The PUTLLC value compare against the snapshot and the
 *     lost-reservation poll (spu_resv_lost_poll) stay behind it as before.
 *   - The held-bucket cell of a slot is written by the context's own thread (take) and, with every stripe held, by the thread that removes
 *     the context from the registry, as the registry slot itself is; the counters are atomics.
 *   - Off whenever PS3_SPU_WAKE_ELIDE is 1: the owed wake a no-change PUTLLC leaves is paid by the next walk of the line.
 * Only the walk of a PPU store is filtered; the notifies an SPU's PUTLLC / PUTLLUC / DMA PUT make walk as before.
 * With the filter on, spu_coh_filter_stats counts the walks done and skipped, and a "[spu-coh] presence filter" line says so every 10 s.
 * ---------------------------------------------------------------------------*/
#define COH_FILTER_BUCKETS_LOG2  10u
#define COH_FILTER_BUCKETS       (1u << COH_FILTER_BUCKETS_LOG2)
#define COH_FILTER_REPORT_MS     10000
#define COH_FILTER_FLUSH_MASK    63u
static uint32_t s_coh_filter_cnt[COH_FILTER_BUCKETS];
/* the bucket (plus one; 0 = none) a registry slot's context holds a token for, one host line per slot */
static struct { uint32_t bucket_plus_one; char pad[124]; } __attribute__((aligned(128))) s_coh_held[SPU_COH_MAX_CTX];
static struct { int v; char pad[60]; } __attribute__((aligned(64))) s_coh_filter_line = { -1, { 0 } };   /* -1 = not read yet */
#ifdef _WIN32
static __declspec(thread) unsigned t_coh_filter_calls, t_coh_filter_walked, t_coh_filter_skipped;
#else
static __thread unsigned t_coh_filter_calls, t_coh_filter_walked, t_coh_filter_skipped;
#endif
static unsigned long s_coh_filter_walked_total, s_coh_filter_skipped_total;     /* the threads' tallies, flushed */
static unsigned long s_coh_filter_walked_last, s_coh_filter_skipped_last;       /* the totals at the previous report */
static long long s_coh_filter_next_report_ms;

static __attribute__((noinline, cold)) int coh_filter_init(void)
{
    const char* e = getenv("PS3_SPU_COH_FILTER");
    int on = e && atoi(e) == 1;
    const int elide_owes_wakes = on && wake_elide_mode() == 1;
    if (elide_owes_wakes) on = 0;
    static int s_said;
    if (e && *e && !__atomic_exchange_n(&s_said, 1, __ATOMIC_ACQ_REL))
        fprintf(stderr, "[spu-coh] presence filter (PS3_SPU_COH_FILTER): %s\n",
                on ? "on (a PPU store to a line no context holds a token for skips the context walk)" :
                elide_owes_wakes ? "off (PS3_SPU_WAKE_ELIDE=1: the walk pays the wakes it owes)" : "off");
    __atomic_store_n(&s_coh_filter_line.v, on, __ATOMIC_RELAXED);
    return on;
}
static inline int coh_filter_on(void)
{
    const int v = __atomic_load_n(&s_coh_filter_line.v, __ATOMIC_RELAXED);
    return __builtin_expect(v >= 0, 1) ? v : coh_filter_init();
}
static inline uint32_t coh_filter_bucket(uint32_t ea)
{
    return ((ea >> SPU_COH_LINE_SHIFT) * 0x9E3779B1u) >> (32u - COH_FILTER_BUCKETS_LOG2);
}
/* The context in registry slot `slot` is about to read and reserve the line at `ea`: hold the line's bucket (see above). */
static void coh_filter_take_slot(int slot, uint32_t ea)
{
    const uint32_t want = coh_filter_bucket(ea) + 1u;
    if (__atomic_load_n(&s_coh_held[slot].bucket_plus_one, __ATOMIC_RELAXED) == want) return;
    __atomic_fetch_add(&s_coh_filter_cnt[want - 1u], 1u, __ATOMIC_SEQ_CST);
    const uint32_t old = __atomic_exchange_n(&s_coh_held[slot].bucket_plus_one, want, __ATOMIC_ACQ_REL);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (old) __atomic_fetch_sub(&s_coh_filter_cnt[old - 1u], 1u, __ATOMIC_RELEASE);
}
/* The context of registry slot `slot` has just been removed from the registry: it holds no token any more. */
static __attribute__((noinline)) void coh_filter_release(int slot)
{
    if (__builtin_expect(!coh_filter_on(), 1)) return;
    const uint32_t old = __atomic_exchange_n(&s_coh_held[slot].bucket_plus_one, 0u, __ATOMIC_ACQ_REL);
    if (old) __atomic_fetch_sub(&s_coh_filter_cnt[old - 1u], 1u, __ATOMIC_RELEASE);
}
static long long coh_filter_now_ms(void)
{
#ifdef _WIN32
    return (long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}
/* Add this thread's tallies to the totals; the thread whose flush finds the report time past prints the line. */
static __attribute__((noinline, cold)) void coh_filter_flush(void)
{
    const unsigned long walked = __atomic_add_fetch(&s_coh_filter_walked_total, t_coh_filter_walked, __ATOMIC_RELAXED);
    const unsigned long skipped = __atomic_add_fetch(&s_coh_filter_skipped_total, t_coh_filter_skipped, __ATOMIC_RELAXED);
    t_coh_filter_walked = 0;
    t_coh_filter_skipped = 0;
    const long long now = coh_filter_now_ms();
    long long next = __atomic_load_n(&s_coh_filter_next_report_ms, __ATOMIC_RELAXED);
    if (!next) { __atomic_compare_exchange_n(&s_coh_filter_next_report_ms, &next, now + COH_FILTER_REPORT_MS, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED); return; }
    if (now < next || !__atomic_compare_exchange_n(&s_coh_filter_next_report_ms, &next, now + COH_FILTER_REPORT_MS, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    fprintf(stderr, "[spu-coh] presence filter: PPU-store notifies in the last %.1f s: %lu walked the contexts, %lu skipped the walk (totals %lu / %lu)\n",
            (double)(COH_FILTER_REPORT_MS + (now - next)) / 1000.0, walked - s_coh_filter_walked_last, skipped - s_coh_filter_skipped_last, walked, skipped);
    s_coh_filter_walked_last = walked;
    s_coh_filter_skipped_last = skipped;
}
void spu_coh_filter_stats(unsigned long* walked, unsigned long* skipped)
{
    coh_filter_flush();
    *walked = __atomic_load_n(&s_coh_filter_walked_total, __ATOMIC_RELAXED);
    *skipped = __atomic_load_n(&s_coh_filter_skipped_total, __ATOMIC_RELAXED);
}

/* A memory barrier executed on behalf of every thread of the process: when it
 * returns, each thread has passed a full barrier since this call began. The
 * asymmetric half of the store-then-check handshake in VM_WRITE_COH, which
 * keeps the PPU's common store path free of a hardware fence. */
#if defined(_WIN32)
void spu_process_barrier(void) { FlushProcessWriteBuffers(); }
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_state.h>   /* thread_get_register_pointer_values */
void spu_process_barrier(void)
{
    /* Reading a thread's register state forces it to a context-synchronising
     * point. (On ARM64 an mprotect TLB shootdown is broadcast in hardware and
     * does not serialise the other cores, so that trick is not a barrier.) */
    thread_act_array_t th; mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &th, &n) != KERN_SUCCESS) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return;
    }
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        uintptr_t sp, regs[128]; size_t cnt = 128;
        (void)thread_get_register_pointer_values(th[i], &sp, &cnt, regs);
        mach_port_deallocate(mach_task_self(), th[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)th, n * sizeof(th[0]));
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
#elif defined(__linux__)
#include <linux/membarrier.h>
#include <sys/syscall.h>
#include <unistd.h>
void spu_process_barrier(void)
{
    static _Atomic int s_ok = -1;
    if (s_ok < 0)
        s_ok = syscall(__NR_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0;
    if (!s_ok || syscall(__NR_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) != 0)
        syscall(__NR_membarrier, MEMBARRIER_CMD_GLOBAL, 0, 0);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
#elif defined(__SWITCH__)
/* hz-0.131 (audit 2026-11-20): the Switch had only a local fence here, so a PPU store still in another
 * core's store buffer could slip past a line's first reservation (a rare lost update or hang, never
 * logged). hz_process_barrier (switch/horizon/src/hz_tls.c) pauses and resumes every other thread,
 * which takes each core through the kernel. PS3_SPU_PROC_BARRIER=0 = the old local fence. */
void hz_process_barrier(void) __attribute__((weak));
void spu_process_barrier(void)
{
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) {
        const char* e = getenv("PS3_SPU_PROC_BARRIER");
        on = !(e && e[0] == '0') && hz_process_barrier;
        fprintf(stderr, "[spu-coh] process-wide barrier on first line reservation: %s\n",
                on ? "on (pause/resume every thread)" : "off (local fence only)");
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (on) hz_process_barrier();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
#else
void spu_process_barrier(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#endif

static int s_coh_mark_once = -1;
static __attribute__((noinline, cold)) int coh_mark_once_init(void)
{
    const char* e = getenv("PS3_SPU_COH_MARK_ONCE");
    const int on = !(e && e[0] == '0');
    __atomic_store_n(&s_coh_mark_once, on, __ATOMIC_RELAXED);
    return on;
}
static inline int coh_mark_once_on(void)
{
    const int v = __atomic_load_n(&s_coh_mark_once, __ATOMIC_RELAXED);
    return __builtin_expect(v >= 0, 1) ? v : coh_mark_once_init();
}
#if PS3_COH_FAST
/* The early return of coh_mark_line (below), in the caller: a line already marked with the bitmap armed is the
 * common GETLLAR, and its answer is three loads -- the flag, the bitmap byte, the armed word, in that order, as
 * before. The rest (the first reservation of a line) stays out of line. */
static void coh_mark_line_slow(uint32_t ea);
static inline __attribute__((always_inline)) void coh_mark_line(uint32_t ea)
{
    const uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    const unsigned char bit = (unsigned char)(1u << (line & 7));
    if (__builtin_expect(coh_mark_once_on(), 1) &&
        (__atomic_load_n(&s_coh_bitmap[line >> 3], __ATOMIC_ACQUIRE) & bit) &&
        __atomic_load_n(&s_coh_armed, __ATOMIC_ACQUIRE))
        return;
    coh_mark_line_slow(ea);
}
static __attribute__((noinline)) void coh_mark_line_slow(uint32_t ea)
#else
static void coh_mark_line(uint32_t ea)
#endif
{
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    /* Atomic, though the writers hold the lock-line lock: spu_coh_is_reserved
     * reads these with no lock on every PPU store. A line's first reservation
     * is the one moment a PPU store can slip past: its writer checked the bit
     * (still 0), and its unlocked store may land after this SPU's snapshot.
     * The PPU side stores first and re-checks (VM_WRITE_COH); a process-wide
     * barrier here, before the caller snapshots the line, orders the two --
     * every PPU thread either has its store visible to the snapshot or sees
     * the bit on its re-check and breaks the reservation. Bits are never
     * cleared, so the barrier runs once per line, ever. */
    const unsigned char bit = (unsigned char)(1u << (line & 7));
    /* PS3_SPU_COH_MARK_ONCE (default 1; spu3 2026-11-08): a line already marked, with the
     * bitmap armed, needs neither write -- bits are never cleared and armed is set once --
     * and each was a locked write on every GETLLAR to cache lines every PPU store reads
     * (armed, and the bitmap bytes of the SPURS/job-queue lines the PPU itself writes),
     * taking them away from the main thread ~100k times a second. The atomic's own
     * fences (spu_mfc_atomic) still order this GETLLAR. 0 = mark on every reservation. */
    if (__builtin_expect(coh_mark_once_on(), 1) &&
        (__atomic_load_n(&s_coh_bitmap[line >> 3], __ATOMIC_ACQUIRE) & bit) &&
        __atomic_load_n(&s_coh_armed, __ATOMIC_ACQUIRE))
        return;
    /* PPU_ST_PMAP: the page's "reserved line" bit first -- the lifted store fast path reads
     * only that byte, so it has to be set before the barrier below like the line's bit. A
     * marked line has its page marked (this runs before every first bit), so the early
     * return above is right for it too. */
    { unsigned char* pm = &g_ppu_st_pmap[ea >> 12];
      if (!(__atomic_load_n(pm, __ATOMIC_ACQUIRE) & 2u)) __atomic_fetch_or(pm, (unsigned char)2u, __ATOMIC_SEQ_CST); }
    const unsigned char was = __atomic_fetch_or(&s_coh_bitmap[line >> 3], bit, __ATOMIC_SEQ_CST);
    __atomic_store_n(&s_coh_armed, 1, __ATOMIC_SEQ_CST);
    if (!(was & bit)) spu_process_barrier();
}

/* ---------------------------------------------------------------------------
 * PPU reservations (lwarx/ldarx), held to the same rule as an SPU's GETLLAR:
 * the reservation is the whole 128-byte granule, and ANY store to the granule
 * by another agent -- an SPU DMA PUT, PUTLLC or PUTLLUC, another PPU thread's
 * store or store-conditional -- clears it. Comparing values cannot express
 * that (a store of identical bytes still clears a reservation), so a PPU
 * reservation marks its line in the bitmap like an SPU's does, which routes
 * every writer of the line through the notify below, and the notify clears
 * the record. A thread's own plain stores leave its own reservation alone.
 *
 * Records live in this static table, indexed by a per-thread slot claimed on
 * the thread's first lwarx and released at its exit: nothing points into a
 * thread's stack, so a thread that dies without releasing leaks a slot, not
 * a dangling pointer. Every access holds the lock-line lock.
 * -------------------------------------------------------------------------*/
#define SPU_COH_MAX_PPU 256
/* line/valid: written by the owner under the stripe(s) of the line(s) it
 * reserves, cleared by a notifier under the stripe of the line it writes,
 * read by every notifier -- so accessed atomically. used: claimed by CAS. */
/* lv: line (low 32) and valid (bit 32) in one word, cleared by CAS from the
 * exact value a notifier saw -- the same protocol as spu_context.resv_word. */
static struct { uint64_t lv; uint32_t used; uint32_t pad; } s_ppu_resv[SPU_COH_MAX_PPU];
static int s_ppu_resv_hi;                         /* slots in use are below this */
#define PSLOT_LV(i)     __atomic_load_n(&s_ppu_resv[i].lv, __ATOMIC_ACQUIRE)
#define PSLOT_LINE(i)   ((uint32_t)PSLOT_LV(i))
#define PSLOT_VALID(i)  ((int)(PSLOT_LV(i) >> 32))
#ifdef _WIN32
static __declspec(thread) int t_ppu_slot = -1;
#else
static __thread int t_ppu_slot = -1;
#endif

static void ppu_resv_clear(uint32_t line, int except)
{
    /* The writer's half of the Dekker pair in spu_coh_ppu_reserve: the
     * caller has just stored into the line (a PUTLLC/PUTLLUC commit, a DMA
     * PUT, a coherent PPU store), and those stores must be globally visible
     * before the reservation records are read -- otherwise a PPU that
     * published its reservation and then read the line can miss both the
     * store and the break. A release store (RESV_DROP) orders nothing here. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const int hi = __atomic_load_n(&s_ppu_resv_hi, __ATOMIC_ACQUIRE);
    for (int i = 0; i < hi; i++) {
        if (i == except) continue;
        /* PS3_COH_FAST: relaxed -- the fence above is what orders these loads after the caller's stores, and the
         * only thing done with a record is the compare-exchange below, which carries its own ordering. */
        uint64_t v = __atomic_load_n(&s_ppu_resv[i].lv, COH_SCAN_ORDER);
        if ((v >> 32) && (uint32_t)v == line)
            __atomic_compare_exchange_n(&s_ppu_resv[i].lv, &v, v & 0xFFFFFFFFull, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
}

void spu_coh_ppu_reserve(uint32_t ea)
{
    coh_mark_line(ea);
    if (t_ppu_slot < 0) {
        for (int i = 0; i < SPU_COH_MAX_PPU; i++) {
            uint32_t z = 0;
            if (__atomic_compare_exchange_n(&s_ppu_resv[i].used, &z, 1u, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                t_ppu_slot = i;
                int hi = __atomic_load_n(&s_ppu_resv_hi, __ATOMIC_RELAXED);
                while (hi < i + 1 &&
                       !__atomic_compare_exchange_n(&s_ppu_resv_hi, &hi, i + 1, 0,
                                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED)) { }
                if (i + 1 > s_lim_coh_ppu.peak) ps3_lim_set(&s_lim_coh_ppu, i + 1);   /* highest slot */
                break;
            }
        }
        if (t_ppu_slot < 0) {
            ps3_lim_full(&s_lim_coh_ppu, "more than %d PPU threads hold reservations", SPU_COH_MAX_PPU);
            return;
        }
    }
    /* SEQ_CST, not RELEASE: this is one half of a Dekker pair. The PPU
     * publishes "I hold the line" and then READS other words of it; a writer
     * (an SPU PUTLLC) stores into the line and then READS this record to break
     * it (ppu_resv_clear). On x86 a release store is a plain mov that can sit
     * in the store buffer while the PPU's next loads run -- so the SPU finds no
     * reservation to break, the PPU reads the line from before the SPU's
     * commit, and the store-conditional succeeds on stale reads. inFAMOUS 2
     * deadlocked there: libsre's _cellSpursSendSignal read `waiting` as 0 just
     * as the fios decompression task set it, committed `signalled` without the
     * workload signal, and the task slept forever with waiting=signalled=1
     * (taskset 0x47E7E380, wid 3) -- the title never left its loading screen.
     * The matching fence on the writer side is in ppu_resv_clear. */
    __atomic_store_n(&s_ppu_resv[t_ppu_slot].lv, (uint64_t)(ea & ~127u) | (1ull << 32), __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* The line this thread holds a PPU reservation on, or ~0u: a new lwarx elsewhere
 * has to hold that line's stripe as well (spu_coherency.h). */
uint32_t spu_coh_ppu_held_line(void)
{
    if (t_ppu_slot < 0 || !PSLOT_VALID(t_ppu_slot)) return ~0u;
    return PSLOT_LINE(t_ppu_slot);
}

int spu_coh_ppu_holds(uint32_t ea)
{
    return t_ppu_slot >= 0 && PSLOT_VALID(t_ppu_slot) &&
           PSLOT_LINE(t_ppu_slot) == (ea & ~127u);
}

void spu_coh_ppu_drop(void)
{
    if (t_ppu_slot >= 0)
        __atomic_store_n(&s_ppu_resv[t_ppu_slot].lv, PSLOT_LV(t_ppu_slot) & 0xFFFFFFFFull, __ATOMIC_RELEASE);
}

void spu_coh_ppu_thread_exit(void)
{
    if (t_ppu_slot < 0) return;
    spu_lockline_lock();
    __atomic_store_n(&s_ppu_resv[t_ppu_slot].lv, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&s_ppu_resv[t_ppu_slot].used, 0u, __ATOMIC_RELEASE);
    spu_lockline_unlock();
    t_ppu_slot = -1;
}

#if PS3_COH_FAST
/* The slot this thread last found its context in, or put it in (PS3_COH_FAST): a thread runs one SPU context at
 * a time, so the slot is nearly always the same one. */
#ifdef _WIN32
static __declspec(thread) int t_coh_slot_hint;
#else
static __thread int t_coh_slot_hint;
#endif
static void coh_register(spu_context* ctx);
static __attribute__((noinline)) void coh_filter_take(spu_context* ctx, uint32_t ea);
static inline __attribute__((always_inline)) void coh_reserve_inl(spu_context* ctx, uint32_t ea)
{
    coh_mark_line(ea);
    if (!ctx) return;
    coh_filter_take(ctx, ea);   /* PS3_SPU_COH_FILTER: a plain call, so that this function's control flow stays what it was */
    /* The hint is a slot index below SPU_COH_MAX_CTX (it is only ever set from one); this is a plain read of that one
     * slot. Found = the context is a member, which is all the scan below answers before it goes on to look for a free
     * slot. */
    if (__atomic_load_n(&s_coh_ctxs[t_coh_slot_hint], __ATOMIC_RELAXED) == ctx) return;
    coh_register(ctx);
}
void spu_coh_reserve(spu_context* ctx, uint32_t ea) { coh_reserve_inl(ctx, ea); }
const uint32_t* spu_coh_getllar_enter(spu_context* ctx, uint32_t ea)
{
    coh_reserve_inl(ctx, ea);
    return spu_lockline_seq_ptr(ea);
}
static __attribute__((noinline)) void coh_register(spu_context* ctx)
#else
static void coh_reserve_register(spu_context* ctx, uint32_t ea)
#endif
{
#if !PS3_COH_FAST
    coh_mark_line(ea);

    if (!ctx) return;
#endif
    /* Already a member anywhere? Look at every slot before taking a free one:
     * stopping at the first free slot re-added a context that sat in a later
     * slot (an earlier context's slot had since been freed), and unregister
     * then removed one copy and left the other pointing at a dead stack. */
    /* Only this context's own thread adds it, so the membership check cannot
     * race another add of the same context; the slot is claimed by CAS because
     * other contexts join under other lines' stripes. */
    const int hi0 = COH_CTX_HI();
    for (int i = 0; i < hi0; i++)
        if (__atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE) == ctx) {
#if PS3_COH_FAST
            t_coh_slot_hint = i;
#endif
            return;
        }
    if (s_coh_ctx_cap < 0) {
        const char* e = getenv("PS3_COH_CTX_MAX");
        const int v = e ? atoi(e) : 0;
        s_lim_coh_ctx.cap = (v > 0 && v < SPU_COH_MAX_CTX) ? v : SPU_COH_MAX_CTX;
        __atomic_store_n(&s_coh_ctx_cap, (int)s_lim_coh_ctx.cap, __ATOMIC_RELEASE);
    }
    for (int i = 0; i < s_coh_ctx_cap; i++) {
        spu_context* none = NULL;
        if (__atomic_compare_exchange_n(&s_coh_ctxs[i], &none, ctx, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
#if PS3_COH_FAST
            t_coh_slot_hint = i;
#endif
            { int hi = __atomic_load_n(&s_coh_ctx_hi, __ATOMIC_RELAXED);
              while (hi < i + 1 &&
                     !__atomic_compare_exchange_n(&s_coh_ctx_hi, &hi, i + 1, 0,
                                                  __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) { }
              int n = 0;
              for (int k = 0; k < s_coh_ctx_cap; k++) n += __atomic_load_n(&s_coh_ctxs[k], __ATOMIC_RELAXED) != NULL;
              ps3_lim_set(&s_lim_coh_ctx, n); }
            /* SPU_COH_LOG=1: name each context as it joins the reserving set,
             * with the host call chain that reserved, so an entry that outlives
             * its context can be traced to the path that skipped unregister. */
#ifndef _WIN32
            { static _Atomic int s_l = -1; if (s_l < 0) s_l = getenv("SPU_COH_LOG") ? 1 : 0;
              if (s_l) {
                  void* bt[8]; int n = backtrace(bt, 8);
                  fprintf(stderr, "[spu-coh] + ctx %p img=%d spu=0x%X slot %d:", (void*)ctx,
                          ctx->image_id, ctx->spu_id, i);
                  for (int k = 1; k < n; k++) { Dl_info di;
                      if (dladdr(bt[k], &di) && di.dli_sname) fprintf(stderr, " %s", di.dli_sname); }
                  fprintf(stderr, "\n"); } }
#endif
            return;
        }
    }
    /* More live SPU contexts than the registry holds. The ones already in it
     * still get their events; this one would silently never wake, so say so. */
    ps3_lim_full(&s_lim_coh_ctx, "more than %d reserving SPU contexts -- spu=0x%X will not "
                 "receive lock-line events", s_coh_ctx_cap, ctx->spu_id);
}

/* PS3_SPU_COH_FILTER: the context is about to read and reserve the line at `ea`; it holds the line's bucket from here (see the comment at the
 * filter). The first reservation of a context joins it to the registry first (the caller's own registration then finds it a member). */
static __attribute__((noinline)) void coh_filter_take(spu_context* ctx, uint32_t ea)
{
    if (__builtin_expect(!coh_filter_on(), 1)) return;
#if PS3_COH_FAST
    if (__atomic_load_n(&s_coh_ctxs[t_coh_slot_hint], __ATOMIC_RELAXED) != ctx) coh_register(ctx);
    const int slot = t_coh_slot_hint;
    if (__atomic_load_n(&s_coh_ctxs[slot], __ATOMIC_RELAXED) != ctx) return;   /* the registry is full: nobody walks this context either */
#else
    int slot = 0;
    while (slot < SPU_COH_MAX_CTX && __atomic_load_n(&s_coh_ctxs[slot], __ATOMIC_ACQUIRE) != ctx) slot++;
    if (slot == SPU_COH_MAX_CTX) return;
#endif
    coh_filter_take_slot(slot, ea);
}

#if !PS3_COH_FAST
void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    coh_reserve_register(ctx, ea);
    if (ctx) coh_filter_take(ctx, ea);
}
const uint32_t* spu_coh_getllar_enter(spu_context* ctx, uint32_t ea)
{
    spu_coh_reserve(ctx, ea);
    return spu_lockline_seq_ptr(ea);
}
#endif

/* What a GETLLAR leaves behind, for PS3_SPU_ATOM_VERIFY to look at (spu_channels.c): the context is in the
 * registry, and the line is marked with the bitmap armed. */
int spu_coh_is_registered(spu_context* ctx)
{
    for (int i = 0; i < SPU_COH_MAX_CTX; i++)
        if (__atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE) == ctx) return 1;
    return 0;
}

int spu_coh_line_marked(uint32_t ea)
{
    const uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    return __atomic_load_n(&s_coh_armed, __ATOMIC_ACQUIRE) &&
           ((__atomic_load_n(&s_coh_bitmap[line >> 3], __ATOMIC_ACQUIRE) >> (line & 7)) & 1u);
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    /* Under the lock-line lock, which every walker of s_coh_ctxs holds: a
     * notifier that loaded this pointer just before the NULL store would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack. */
    spu_lockline_lock();
    for (int i = 0; i < SPU_COH_MAX_CTX; i++)
        if (__atomic_load_n(&s_coh_ctxs[i], __ATOMIC_RELAXED) == ctx) {
            __atomic_store_n(&s_coh_ctxs[i], NULL, __ATOMIC_RELEASE);
            coh_filter_release(i);
        }
    spu_lockline_unlock();
    /* PS3_SPU_WAKE_DEFER: a notifier that found ctx before it left (under a
     * stripe this lock waited for) may still be about to wake it. */
    coh_wait_unpinned(ctx);
}

/* Drop every registered context that lies in [lo, hi) -- a host thread's
 * stack, called as that thread exits. A stack-local context still registered
 * then has leaked past its unregister; the next walker would read an unmapped
 * stack (GH3 at the end of a Havok task: spu_coh_notify_write faulting).
 * ponytail: safety net that also names the leak; find the path that skips
 * spu_coh_unregister if it keeps firing. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        uintptr_t c = (uintptr_t)__atomic_load_n(&s_coh_ctxs[i], __ATOMIC_RELAXED);
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 16))
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, ((spu_context*)c)->image_id);
            __atomic_store_n(&s_coh_ctxs[i], NULL, __ATOMIC_RELEASE);
            coh_filter_release(i);
            spu_lockline_unlock();
            coh_wait_unpinned((spu_context*)c);   /* PS3_SPU_WAKE_DEFER, as in unregister */
            spu_lockline_lock();
        }
    }
    spu_lockline_unlock();
}

int spu_coh_is_reserved(uint32_t addr)
{
    if (!__atomic_load_n(&s_coh_armed, __ATOMIC_ACQUIRE)) return 0;
    uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    return (__atomic_load_n(&s_coh_bitmap[line >> 3], __ATOMIC_RELAXED) >> (line & 7)) & 1u;
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
#if PS3_COH_FAST
/* spu_resv_break (spu_context.h) with a relaxed first read: the walkers below call it for every registered context on
 * every commit, and the owner's reservation word is written (released) by its own thread on every GETLLAR, so the
 * load-acquire it started with was one more serialized LDAR per context. The caller's fence (ppu_resv_clear, or the
 * stripe it holds) is what orders the read after its own stores; the compare-exchange below is unchanged. */
static inline int coh_resv_break(spu_context* c, uint32_t line)
{
    uint64_t v = __atomic_load_n(&c->resv_word, __ATOMIC_RELAXED);
    if (!(v >> 32) || ((uint32_t)v & ~127u) != line) return 0;
    return __atomic_compare_exchange_n(&c->resv_word, &v, v & 0xFFFFFFFFull, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
#else
#  define coh_resv_break spu_resv_break
#endif

/* PS3_SPU_WAKE_ELIDE: a context that a no-change PUTLLC of this line broke and left asleep carries an owed-wake mark
 * (bit 1 of coh_parked) and a dropped reservation word that still names the line. A notify of the line that is not
 * itself a no-change PUTLLC pays the wake it owes: clear the mark (once: the first notify to find it) and queue the
 * deferred wake, which reaches the OS only if the context is still asleep when the notifier drops its stripes. */
static inline void coh_owed_wake(spu_context* c, uint32_t line)
{
    if (((uint32_t)__atomic_load_n(&c->resv_word, __ATOMIC_RELAXED) & ~127u) != line) return;
    if (!(__atomic_load_n(&c->coh_parked, __ATOMIC_RELAXED) & 2)) return;
    if (__atomic_fetch_and(&c->coh_parked, ~2L, __ATOMIC_ACQ_REL) & 2) {
        coh_elide_count(&g_spu_wake_owed);
        coh_wake(c);
    }
}

void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    uint32_t line = ea & ~127u;
    ppu_resv_clear(line, -1);
    const int owed_on = wake_elide_mode() == 1;
    const int hi = COH_CTX_HI();
    for (int i = 0; i < hi; i++) {
        spu_context* c = __atomic_load_n(&s_coh_ctxs[i], COH_SCAN_ORDER);
        if (!c || (const void*)c == self) continue;
        if (coh_resv_break(c, line)) {
            spu_ev_raise(c, SPU_EVENT_LR);
            __atomic_fetch_add(&g_spu_lr_raise, 1ul, __ATOMIC_RELAXED);   /* raised under different stripes */
            coh_wake(c);
        } else if (owed_on) {
            coh_owed_wake(c, line);
        }
    }
}

static void notify_spus(uint32_t line);
static void notify_spus_same(uint32_t line);

void spu_coh_notify_write(uint32_t ea)
{
    ppu_resv_clear(ea & ~127u, -1);
    notify_spus(ea & ~127u);
}

/* A PUTLLC that committed the bytes the line already held (spu_channels.c, atom_putllc): the same notify, and the
 * same event, reservation and PPU-reservation effects as spu_coh_notify_write; only the host wake of a parked peer
 * may be replaced by an owed mark (see PS3_SPU_WAKE_ELIDE above). */
void spu_coh_notify_write_same(uint32_t ea)
{
    ppu_resv_clear(ea & ~127u, -1);
    notify_spus_same(ea & ~127u);
}

/* PS3_SPU_COH_FILTER: the context walk of a PPU store, unless no context holds a token for the line's bucket (see the comment at
 * the filter). Reached only from spu_coh_notify_write_from_ppu, right after ppu_resv_clear's full fence: the writer's half of the pair. */
static __attribute__((noinline)) void notify_spus_from_ppu(uint32_t line)
{
    if (__builtin_expect(coh_filter_on(), 0)) {
        const int nobody_holds_the_line = __atomic_load_n(&s_coh_filter_cnt[coh_filter_bucket(line)], __ATOMIC_RELAXED) == 0u;
        if (nobody_holds_the_line) t_coh_filter_skipped++; else t_coh_filter_walked++;
        if ((++t_coh_filter_calls & COH_FILTER_FLUSH_MASK) == 0) coh_filter_flush();
        if (nobody_holds_the_line) return;
    }
    notify_spus(line);
}

/* A store by the current PPU thread: its own reservation survives it. */
void spu_coh_notify_write_from_ppu(uint32_t ea)
{
    ppu_resv_clear(ea & ~127u, t_ppu_slot);
    notify_spus_from_ppu(ea & ~127u);
}

/* The notify of a write that may have changed the line: break every live reservation of the line and raise SPU_EVENT_LR
 * (guest-visible), queue the host wakes, and pay the wakes that earlier no-change notifies left owed (PS3_SPU_WAKE_ELIDE). */
static void notify_spus(uint32_t line)
{
    const int owed_on = wake_elide_mode() == 1;
    const int hi = COH_CTX_HI();
    for (int i = 0; i < hi; i++) {
        /* A slot is cleared only under every stripe (spu_coh_unregister) and the caller holds this line's, so a
         * pointer read here stays valid for the rest of the pass. A slot is filled under one stripe only (the
         * registering line's), but the filling compare-and-swap publishes the pointer with release, and the context
         * behind it is reached through an address dependency on the load; that is why PS3_COH_FAST may read it
         * relaxed. */
        spu_context* c = __atomic_load_n(&s_coh_ctxs[i], COH_SCAN_ORDER);
        if (!c) continue;
        if (coh_resv_break(c, line)) {        /* lost: PUTLLC must fail */
            spu_ev_raise(c, SPU_EVENT_LR);
            /* SPU_PUTLLC_WHY=1: name the agent that killed it. A PUTLLC that
             * always fails for "no reservation" is useless without knowing who
             * took it away -- a peer SPU, or the PPU committing to the line. */
            { static _Atomic int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((__atomic_add_fetch(&n, 1ull, __ATOMIC_RELAXED) % 200000) == 1)
                      fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                              n, line, c->image_id, (void*)c); } }
            __atomic_fetch_add(&g_spu_lr_raise, 1ul, __ATOMIC_RELAXED);   /* raised under different stripes */
            /* The event_status store has to be visible before the wake. The
             * waiter re-polls its predicate on a timeout as well, so a
             * straggling store costs latency and not the wakeup itself.
             * PS3_SPU_WAKE_DEFER: issued once this thread drops its stripes. */
            coh_wake(c);
        } else if (owed_on) {
            coh_owed_wake(c, line);
        }
    }
}

/* The same notify for a PUTLLC that committed the bytes the line already held. Same break, same event, same counters; for a context that is
 * ASLEEP and whose snapshot is the line, the host wake is replaced by an owed mark (mode 1) -- see PS3_SPU_WAKE_ELIDE. Mode 2 counts
 * those and wakes as before; mode 0 is notify_spus. (SPU_PUTLLC_WHY sends every command down the full path, which never calls this.) */
static void notify_spus_same(uint32_t line)
{
    const int mode = wake_elide_mode();
    spu_context* brk[COH_DEFER_MAX];                  /* the contexts whose reservation this notify broke */
    int nbrk = 0;
    const int hi = COH_CTX_HI();
    for (int i = 0; i < hi; i++) {
        spu_context* c = __atomic_load_n(&s_coh_ctxs[i], COH_SCAN_ORDER);   /* see notify_spus */
        if (!c) continue;
        if (coh_resv_break(c, line)) {
            spu_ev_raise(c, SPU_EVENT_LR);
            __atomic_fetch_add(&g_spu_lr_raise, 1ul, __ATOMIC_RELAXED);   /* raised under different stripes */
            if (mode == 2) {                      /* the check mode: count what mode 1 would have done, wake as before */
                __atomic_fetch_add(&g_spu_wake_same_brk, 1ul, __ATOMIC_RELAXED);
                if (__atomic_load_n(&c->coh_parked, __ATOMIC_RELAXED) & 1) coh_elide_count(&g_spu_wake_elided);
            }
            if (mode == 1 && nbrk < COH_DEFER_MAX) brk[nbrk++] = c;
            else coh_wake(c);
        }
    }
    if (nbrk) {
        /* The event raises above, then a full fence, then the reads of coh_parked: the other half of spu_ch_wait's
         * store-then-test (it stores coh_parked, fences, then reads the event). A context seen parked is owed a wake;
         * one seen not parked finds the event itself before it sleeps. */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        for (int k = 0; k < nbrk; k++) {
            spu_context* c = brk[k];
            if (!(__atomic_load_n(&c->coh_parked, __ATOMIC_RELAXED) & 1)) continue;       /* not asleep: it reads its event itself */
            /* Owe the wake only if the line holds what the sleeper last read. Its reservation was valid, so nobody else wrote
             * the line since its GETLLAR -- but its OWN DMA PUT does not break its own reservation (spu_coh_notify_write_except),
             * so the snapshot can be older than the line; then the pass a wake starts would read different bytes: wake it. */
            if (!memcmp(c->resv_line, vm_base + line, 128)) {
                __atomic_fetch_or(&c->coh_parked, 2L, __ATOMIC_ACQ_REL);
                coh_elide_count(&g_spu_wake_elided);
            } else {
                coh_wake(c);
            }
        }
    }
}

#ifdef __cplusplus
}
#endif
