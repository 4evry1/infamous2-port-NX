/*
 * ps3recomp - PS3_MAIN_JOBWAIT: block, do not poll, while the game waits for its SPU jobs
 *
 * inFAMOUS 2's PPU threads wait for SPU job completion in a few lifted poll loops of the form
 *
 *     while (!(min(7 u16 lane counters of a sync row) >= ticket)) usleep(1);
 *
 * (func_0038B43C "wait for token", func_0038AAB8 and func_0038AA14, see codex-work/2026-11-19/main-jobwait/RESULT.md).
 * The lane counters are written by the SPUs (the WWS job manager's policy module) with DMA PUTs and lock-line
 * commits (PUTLLC / PUTLLUC), all of which pass through the SPU runtime in this tree.
 *
 * With PS3_MAIN_JOBWAIT=1, sys_timer_usleep() recognises the poll sites by their guest return address, works out
 * which 16-byte row the loop is polling from the guest registers, and parks the thread on a host futex
 * (Linux) / svcWaitForAddress (Horizon) instead of a nanosleep.  Every write to that row that passes through the
 * SPU runtime calls ps3_jobwait_notify(); the writer wakes the waiter only when the loop's own exit condition
 * now holds (or, for the one loop whose condition is not mirrored, when the slowest lane advanced).
 *
 * EXACTNESS.  The guest is never told a completion that has not happened: this only replaces the sleep of a
 * usleep(1) poll.  The loop re-evaluates its condition itself, from guest memory, after every return, so an
 * early, late, spurious or missed wake changes timing and nothing else.  A wait never lasts longer than
 * PS3_MAIN_JOBWAIT_US (default 150 us) without returning to the guest to re-check.
 */

#ifndef PS3_JOBWAIT_H
#define PS3_JOBWAIT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ppu_context;

/* Set once, never cleared, when the first poll row is armed.  While it is 0 every writer-side hook costs one
 * relaxed load and a branch that is not taken.
 * Both symbols are weak REFERENCES outside ps3_jobwait.c: the standalone SPU tests that compile spu_dma.h without
 * linking the syscall layer keep linking (the hook then sees a null address and does nothing). */
#ifdef PS3_JW_IMPL
extern uint32_t g_ps3_jw_armed;
#elif !defined(_WIN32)
extern uint32_t g_ps3_jw_armed __attribute__((weak));
#endif

/* A guest write to [ea, ea+size) has landed.  Call it AFTER the data is in guest memory and after any lock-line
 * stripe has been released (it may make a futex wake syscall).  Safe from any thread, any time; it does nothing
 * unless a PPU thread is parked on a row that the range overlaps.
 *
 * Callers today: the SPU runtime's PUT paths (spu_dma.h) and lock-line commits (spu_channels.c) through
 * PS3_JOBWAIT_HOOK(); a host-side SPURS job dispatcher that updates completion words itself must call it too:
 *     ps3_jobwait_notify(ea_of_the_word_or_line_written, number_of_bytes_written);
 * (ea is a guest effective address, big-endian guest memory; one call per contiguous write is enough.) */
#if defined(PS3_JW_IMPL) || defined(_WIN32)
void ps3_jobwait_notify(uint32_t ea, uint32_t size);
#else
void ps3_jobwait_notify(uint32_t ea, uint32_t size) __attribute__((weak));
#endif

/* The hook the runtime embeds.  PS3_JW_NO_CALLSITES compiles every call site out: the negative control of the
 * test (runtime/ppu/tests/jobwait/run_jobwait_tests.sh) builds the runtime that way and must see the waits end by timeout only.
 * Windows has no futex here (ps3_jobwait_usleep always declines), so no hook either. */
#if defined(PS3_JW_NO_CALLSITES) || defined(_WIN32)
#  define PS3_JOBWAIT_HOOK(ea, size) ((void)0)
#else
#  define PS3_JOBWAIT_HOOK(ea, size) \
    do { if (__builtin_expect(&g_ps3_jw_armed != 0 && __atomic_load_n(&g_ps3_jw_armed, __ATOMIC_RELAXED) != 0, 0)) \
             ps3_jobwait_notify((uint32_t)(ea), (uint32_t)(size)); } while (0)
#endif

/* sys_timer_usleep's entry: returns 1 when the sleep was taken over (the caller returns CELL_OK at once), 0 when
 * the caller must sleep as before (switch off, not a poll site, registers did not decode, no futex here). */
int ps3_jobwait_usleep(struct ppu_context* ctx, uint64_t usec);

/* PS3_MAIN_JOBWAIT_WHO=1 (default off; needs PS3_MAIN_JOBWAIT=1): name the SPU job that ends each wait.
 *
 * A wait episode is one guest poll loop: the polls of one thread on one row with less than 1 ms between them. The
 * SPU runtime tells this file which job module (resident overlay id, 200+) each SPU host thread is running or ran
 * last (PS3_JOBWAIT_NOTE_JOB from spu_jobrec.c's job-call wrapper, spurs_pm_native.c's driver loop and spu_channels.c's
 * halt/restart unwinding). The wrapper names jobs only while one of PS3_SPURS_NATIVE_PM, PS3_JOBSTAT (or another
 * PS3_JOBREC mode) or PS3_SPURS_NATIVE_JOBS is on; with none, every wait shows as "nojob". Every write that lands on an armed row is tagged with its writer's
 * job; when the episode ends it is charged to the job of the last write the waiter saw: the job the guest waited
 * for. Every PS3_MAIN_JOBWAIT_LOG seconds a [jobwait-who] line gives the window's episodes and wait time by site
 * and ending job, with that job's own run time. Measurement only: no wait, wake or guest-visible value changes.
 *
 * phase 0: the job `ovl` starts on this thread; phase 1: it returned after `ns` host nanoseconds; phase 2: it was
 * unwound without returning (a halt or restart); phase 3: the job of the last phase-0 note returned, timed from that note
 * (`ovl` and `ns` unused; nothing if that job already ended). Phase 3 serves callers that never see the job's id, such as
 * the native policy module's driver loop (spurs_pm_native.c pm_job_call), whose job calls only the wrapper's hook names. */
#if defined(PS3_JW_IMPL) || defined(_WIN32)
extern uint32_t g_ps3_jw_who;
void ps3_jobwait_note_job(int phase, uint32_t ovl, uint64_t ns);
#else
extern uint32_t g_ps3_jw_who __attribute__((weak));
void ps3_jobwait_note_job(int phase, uint32_t ovl, uint64_t ns) __attribute__((weak));
#endif
#if defined(_WIN32)
#  define PS3_JOBWAIT_WHO_ON() 0
#  define PS3_JOBWAIT_NOTE_JOB(phase, ovl, ns) ((void)0)
#else
#  define PS3_JOBWAIT_WHO_ON() (&g_ps3_jw_who != 0 && __atomic_load_n(&g_ps3_jw_who, __ATOMIC_RELAXED) != 0)
#  define PS3_JOBWAIT_NOTE_JOB(phase, ovl, ns) \
    do { if (PS3_JOBWAIT_WHO_ON() && ps3_jobwait_note_job) ps3_jobwait_note_job((phase), (uint32_t)(ovl), (uint64_t)(ns)); } while (0)
#endif

/* Explicit configuration (tests, a future settings screen).  Without a call the environment decides:
 *   PS3_MAIN_JOBWAIT=1        on (default off)
 *   PS3_MAIN_JOBWAIT_US=<n>   longest wait before the guest re-checks, microseconds (default 150, at most 100000)
 *   PS3_MAIN_JOBWAIT_MAX_US=<n>  the timeout grows (doubling after 32 waits in a row that ended by a write, back to the base after a
 *                             missed write) up to this (default 2000)
 *   PS3_MAIN_JOBWAIT_SITES=<mask>  1 token wait (func_0038B43C), 2 func_0038AAB8 phase 1, 4 phase 2, 8 func_0038AA14
 *                             (default 15)
 *   PS3_MAIN_JOBWAIT_LOG=<s>  seconds between counter lines (default 10, 0 = none)
 *   PS3_MAIN_JOBWAIT_MISS_S=<s>  seconds without any armed poll site before a MISS line names the short usleeps seen (30)
 * Returns 0 when called after the first poll (the settings are then fixed). */
int ps3_jobwait_configure(int enable, uint32_t timeout_us, uint32_t site_mask, uint32_t log_seconds);

/* Test access: the counters (all since start). */
typedef struct ps3_jobwait_stats {
    uint64_t waits, early, woke_write, timeouts, timeouts_missed, passthrough, decode_miss;
    uint64_t notify_overlap, notify_signal, notify_filtered, wait_ns;
    uint64_t site_waits[4];
} ps3_jobwait_stats;
void ps3_jobwait_get_stats(ps3_jobwait_stats* out);
/* The timeout the next wait at `site` (0..3) will use, microseconds. */
uint32_t ps3_jobwait_timeout_us(int site);

/* Test access to PS3_MAIN_JOBWAIT_WHO (all since start).  Episodes at `site` (0..3) charged to job `ovl` (0 = no
 * write seen, 1..510 = the job's overlay id, 511 = a write from a thread with no job known ("nojob" in the log) or
 * an id out of range) and their wait time; `job_ns` sums the ending job's own run time.
 * ps3_jobwait_who_flush() ends the calling thread's open episode (the next poll would). Configure with
 * ps3_jobwait_configure_who(1) before the first poll, or PS3_MAIN_JOBWAIT_WHO=1. */
void ps3_jobwait_who_get(int site, uint32_t ovl, uint64_t* episodes, uint64_t* wait_ns, uint64_t* job_ns);
void ps3_jobwait_who_flush(void);
/* Print the [jobwait-who] window line now (what the log tick prints every PS3_MAIN_JOBWAIT_LOG seconds). Test access
 * only: it does not take the log tick's ownership, so call it only with PS3_MAIN_JOBWAIT_LOG=0. */
void ps3_jobwait_who_print(void);
void ps3_jobwait_configure_who(int on);

#ifdef __cplusplus
}
#endif

#endif /* PS3_JOBWAIT_H */
