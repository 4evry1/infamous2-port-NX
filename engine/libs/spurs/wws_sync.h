/* wws_sync.h -- the small synchronisation layer of the native WWS job runner (wws_runner.c).
 *
 * Original code for this port (upstream's runner used Windows SRW locks and condition variables). Three things, all
 * built on one 32-bit futex word so that nothing allocates and nothing spins for long:
 *
 *   wws_mutex   a three-state futex lock (0 free, 1 locked, 2 locked with waiters): a short spin, then the kernel
 *   wws_event   an eventcount: a thread notes the sequence, checks its condition, and sleeps only while the sequence is
 *               unchanged; a notifier changes the state first, then the sequence, then wakes sleepers only if there are any
 *   wws_ns()    a monotonic clock in nanoseconds (cntpct_el0 on the console, clock_gettime elsewhere)
 *
 * The kernel word wait is svcWaitForAddress / svcSignalToAddress on Horizon (the same calls as runtime/syscalls/
 * ps3_jobwait.c), SYS_futex on Linux (host tests), and a bounded poll elsewhere (correct, not efficient).
 * EL0: only cntpct_el0 and cntfrq_el0 are read (never cntvct_el0, never pm*_el0).
 */
#ifndef WWS_SYNC_H
#define WWS_SYNC_H

#include <stdint.h>
#include <time.h>
#include <limits.h>

#if defined(__SWITCH__)
extern uint32_t svcWaitForAddress(void* address, uint32_t arb_type, int32_t value, int64_t timeout);   /* libnx's types (fp2 review MINOR-3) */
extern uint32_t svcSignalToAddress(void* address, uint32_t signal_type, int32_t value, int32_t count);
#define WWS_FUTEX_SWITCH 1
#elif defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#define WWS_FUTEX_LINUX 1
#else
#include <sched.h>
#include <unistd.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- clock, relax -------------------------------------------------------------------------------------------- */
static inline uint64_t wws_ns(void)
{
#if defined(__SWITCH__) && defined(__aarch64__)
    uint64_t c, f;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(c));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (!f) f = 19200000u;
    return (c / f) * 1000000000ull + ((c % f) * 1000000000ull) / f;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}
static inline uint64_t wws_ms(void) { return wws_ns() / 1000000ull; }

static inline void wws_relax(void)
{
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    __asm__ volatile("" ::: "memory");
#endif
}

/* ---- the kernel word wait -------------------------------------------------------------------------------------
 * wws_word_wait: sleep while *a == expect, at most timeout_ns (< 0 = no limit); it may return early or late, so
 * every caller re-checks its condition. wws_word_wake: wake up to n sleepers on *a. */
static inline void wws_word_wait(uint32_t* a, uint32_t expect, int64_t timeout_ns)
{
#if defined(WWS_FUTEX_SWITCH)
    svcWaitForAddress((void*)a, 2 /* ArbitrationType_WaitIfEqual */, (int32_t)expect, timeout_ns < 0 ? -1 : timeout_ns);
#elif defined(WWS_FUTEX_LINUX)
    struct timespec ts;
    if (timeout_ns >= 0) { ts.tv_sec = (time_t)(timeout_ns / 1000000000ll); ts.tv_nsec = (long)(timeout_ns % 1000000000ll); }
    syscall(SYS_futex, a, FUTEX_WAIT_PRIVATE, expect, timeout_ns >= 0 ? &ts : NULL, NULL, 0);
#else
    const uint64_t t0 = wws_ns();
    while (__atomic_load_n(a, __ATOMIC_ACQUIRE) == expect) {
        if (timeout_ns >= 0 && (int64_t)(wws_ns() - t0) >= timeout_ns) return;
        usleep(50);
    }
#endif
}
static inline void wws_word_wake(uint32_t* a, int n)
{
#if defined(WWS_FUTEX_SWITCH)
    svcSignalToAddress((void*)a, 0 /* SignalType_Signal */, 0, n);
#elif defined(WWS_FUTEX_LINUX)
    syscall(SYS_futex, a, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0);
#else
    (void)a; (void)n;
#endif
}

/* ---- mutex ------------------------------------------------------------------------------------------------------ */
typedef struct wws_mutex { uint32_t v __attribute__((aligned(4))); } wws_mutex;
#define WWS_MUTEX_INIT { 0 }

static inline int wws_mutex_trylock(wws_mutex* m)
{
    uint32_t e = 0;
    return __atomic_compare_exchange_n(&m->v, &e, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static inline void wws_mutex_lock_slow(wws_mutex* m)
{
    /* Locks here are held for microseconds (a queue push, a prefix update): spin briefly, then queue in the kernel. */
    for (int i = 0; i < 48; i++) {
        wws_relax();
        uint32_t e = 0;
        if (__atomic_load_n(&m->v, __ATOMIC_RELAXED) == 0 &&
            __atomic_compare_exchange_n(&m->v, &e, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    }
    while (__atomic_exchange_n(&m->v, 2, __ATOMIC_ACQUIRE) != 0) wws_word_wait(&m->v, 2, -1);
}
static inline void wws_mutex_lock(wws_mutex* m)
{
    if (__builtin_expect(wws_mutex_trylock(m), 1)) return;
    wws_mutex_lock_slow(m);
}
static inline void wws_mutex_unlock(wws_mutex* m)
{
    if (__builtin_expect(__atomic_exchange_n(&m->v, 0, __ATOMIC_RELEASE) == 2, 0)) wws_word_wake(&m->v, 1);
}

/* ---- eventcount -------------------------------------------------------------------------------------------------
 * waiter:   seen = wws_event_seen(e); if (!condition()) wws_event_wait(e, seen, timeout); recheck
 * notifier: make the condition true; wws_event_notify(e, all);
 * A notify between `seen` and the wait changes the sequence, so the wait returns at once; a notify before `seen` was
 * taken is visible to the condition check. Sequentially consistent operations make the sleeper count and the sequence
 * agree (the usual store-load handshake). */
typedef struct wws_event { uint32_t seq __attribute__((aligned(4))); uint32_t sleepers; } wws_event;
#define WWS_EVENT_INIT { 0, 0 }

static inline uint32_t wws_event_seen(wws_event* e) { return __atomic_load_n(&e->seq, __ATOMIC_SEQ_CST); }
static inline void wws_event_wait(wws_event* e, uint32_t seen, int64_t timeout_ns)
{
    __atomic_add_fetch(&e->sleepers, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&e->seq, __ATOMIC_SEQ_CST) == seen) wws_word_wait(&e->seq, seen, timeout_ns);
    __atomic_sub_fetch(&e->sleepers, 1, __ATOMIC_SEQ_CST);
}
static inline int wws_event_has_sleepers(wws_event* e) { return __atomic_load_n(&e->sleepers, __ATOMIC_SEQ_CST) != 0; }
/* bump: a thread that noted the old sequence will not sleep; wake: wake sleepers (all or one) if there are any.
 * wws_event_notify = both; split so that a producer may leave the wake to a thread that is spinning anyway. */
static inline void wws_event_bump(wws_event* e) { __atomic_add_fetch(&e->seq, 1, __ATOMIC_SEQ_CST); }
static inline void wws_event_wake(wws_event* e, int all)
{
    if (__atomic_load_n(&e->sleepers, __ATOMIC_SEQ_CST)) wws_word_wake(&e->seq, all ? INT_MAX : 1);
}
static inline void wws_event_notify(wws_event* e, int all) { wws_event_bump(e); wws_event_wake(e, all); }

#ifdef __cplusplus
}
#endif

#endif /* WWS_SYNC_H */
