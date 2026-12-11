/* aud_common.h -- shared pieces of the audio natives (switch/natives/audio/aud_*_native.c), header only.
 *
 *  - PS3_NATIVE_AUD: 1 (default) on, 0 off, 2 check run (the native's result is compared with the lifted code's on the console).
 *    PS3_NATIVE_AUD_<NAME> (NAME = FDN, BQ, FLT4, GAIN, ...) overrides it for one native; PS3_SPU_NATIVE=0 turns every native off.
 *  - aud_stats_due(): a native prints a stats line from its hook when 10 s have passed since its last one and it has had calls
 *    since (the clock is read once every 32 calls of a thread: the counter-timer register on the Switch, CLOCK_MONOTONIC in the
 *    x86 tests), so a quiet native prints nothing and a busy one prints one line per 10 s whatever the call rate.
 *  - The first native run of each native prints a line once (aud_first_run()).
 * Every line starts with `[aud-<name>]`; the engine's own `[spu-native]` lines (registration, first run, MISS) are separate. */
#ifndef AUD_COMMON_H
#define AUD_COMMON_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__)
/* cntpct_el0, not cntvct_el0: Horizon does not let a program read the virtual counter; reading it raised an
 * exception in the audio SPURS thread on the console (runs 95/96, hz-0.131/0.132: the game hung at the intro). */
static inline uint64_t aud_clock(void) { uint64_t v; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v)); return v; }
static inline uint64_t aud_clock_hz(void) { uint64_t v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v ? v : 19200000ull; }
#else
#include <time.h>
static inline uint64_t aud_clock(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static inline uint64_t aud_clock_hz(void) { return 1000000000ull; }
#endif

#ifndef AUD_STATS_PERIOD_S
#define AUD_STATS_PERIOD_S 10ull
#endif

typedef struct {
    uint64_t next_print;          /* 0 = not started */
    unsigned long long printed_calls;
    int first_run_done;
} AudLog;

/* 1 when the caller should print its stats line now: 10 s since the last one and `calls` has moved on since. */
static inline int aud_stats_due(AudLog* l, unsigned long long calls)
{
    static _Thread_local unsigned t_tick;
    if (__builtin_expect((++t_tick & 31u) != 0, 1)) return 0;
    const uint64_t now = aud_clock();
    uint64_t due = __atomic_load_n(&l->next_print, __ATOMIC_RELAXED);
    if (!due) {                                           /* first look: start the period */
        uint64_t zero = 0;
        __atomic_compare_exchange_n(&l->next_print, &zero, now + AUD_STATS_PERIOD_S * aud_clock_hz(), 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return 0;
    }
    if (now < due || calls == __atomic_load_n(&l->printed_calls, __ATOMIC_RELAXED)) return 0;
    if (!__atomic_compare_exchange_n(&l->next_print, &due, now + AUD_STATS_PERIOD_S * aud_clock_hz(), 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return 0;                                         /* another thread took this period's line */
    __atomic_store_n(&l->printed_calls, calls, __ATOMIC_RELAXED);
    return 1;
}

/* 1 exactly once per AudLog: the first call that did the work natively */
static inline int aud_first_run(AudLog* l)
{
    if (__builtin_expect(__atomic_load_n(&l->first_run_done, __ATOMIC_RELAXED), 1)) return 0;   /* audio-fight 2026-11-27: no LL/SC loop on every call */
    int zero = 0;
    return __atomic_compare_exchange_n(&l->first_run_done, &zero, 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

/* the mode of one native: 0 off, 1 on, 2 check run. `name` is the upper-case suffix of PS3_NATIVE_AUD_<NAME>. */
static inline int aud_mode_from_env(const char* name)
{
    char var[48];
    snprintf(var, sizeof var, "PS3_NATIVE_AUD_%s", name);
    const char* e = getenv(var);
    if (!e || !e[0]) e = getenv("PS3_NATIVE_AUD");
    return e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : 1;
}
#endif
