/* Horizon layer: one stderr line every 10 s with the CPU time of each thread group and the per-core busy figures (audit 5.1).
 *
 * PS3_HZ_CPU_LOG (default 1; 0 = off), read once. Called by the main loop of hz_entry.c next to its "cores busy" line. It reads
 * each remembered thread's kernel tick count (svcGetInfo, a few dozen calls per 10 s) and nothing else: no thread is paused, moved
 * or touched. Threads that ended drop out of the sums. The time of a sampling profile is not special-cased: the main loop does not
 * tick while a profile runs, so the line after one covers the whole window, and says so in its "window" figure.
 *
 * Reading the line: "cores of CPU" is kernel CPU time of our threads divided by wall time (1.00 = one core fully busy). "core busy"
 * is the kernel's per-core non-idle share over the same window (hz_entry.c core_usage_sample, which the line shares), so
 * "not our threads" = busy cores minus our threads' cores: the system services (GPU driver service, display, audio), this
 * program's status thread and sampling profiler, plus timing skew between the two figures. */
#include "hz_place_table.h"
#include "hz_slab_arena.h"
#include <switch.h>
#include <stdio.h>
#include <stdlib.h>

uint32_t hz_thread_cpu_snapshot(uint64_t *ticks, uint8_t *cls, uint32_t max);   /* hz_tls.c */

enum { HZ_CPU_SLOTS = 160 };
static uint64_t s_epoch;    /* process start, so the first line covers the start-up */
__attribute__((constructor(103))) static void hz_cpu_log_epoch(void) { s_epoch = armGetSystemTick(); }

void hz_cpu_log_10s(unsigned seconds, const int busy[4])
{
    static int enabled = -1;
    static uint64_t prev[HZ_CPU_SLOTS], prev_at;
    uint64_t ticks[HZ_CPU_SLOTS], delta[HZ_CPU_SLOTS], now;
    uint8_t cls[HZ_CPU_SLOTS], live_cls[HZ_CPU_SLOTS];
    char line[640];
    uint32_t n, i;
    int live = 0;
    if (hz_slab_arena_stats(line, sizeof line)) fprintf(stderr, "%s\n", line);   /* PS3_HZ_SLAB_ALIGN=2m only */
    if (enabled < 0) {
        const char *e = getenv("PS3_HZ_CPU_LOG");
        enabled = e && *e ? atoi(e) != 0 : 1;
    }
    if (!enabled) return;
    n = hz_thread_cpu_snapshot(ticks, cls, HZ_CPU_SLOTS);
    now = armGetSystemTick();
    if (!prev_at) prev_at = s_epoch ? s_epoch : now;
    for (i = 0; i < n; ++i) {
        if (ticks[i] == UINT64_MAX) continue;   /* the thread has ended */
        delta[live] = ticks[i] >= prev[i] ? ticks[i] - prev[i] : ticks[i];
        live_cls[live] = cls[i];
        ++live;
        prev[i] = ticks[i];
    }
    hz_cpu_format(line, sizeof line, seconds, now - prev_at, armGetSystemTickFreq(), delta, live_cls, live, busy);
    prev_at = now;
    fprintf(stderr, "%s\n", line);
}
