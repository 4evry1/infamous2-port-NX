/* wws_poll.h -- what the polled sites of the main thread ask the native WWS job runner (wws_runner.c).
 *
 * fp2 review MAJOR-1. With PS3_MAIN_SCAN_NATIVE=1 three scan-native hooks (runtime/ppu/ppu_scan_native.h: the completion drain
 * 0x29A8EC through idle_scan, the anim update 0x32F24, 0x323D8C) evaluate a WWS token's words inline and never call the lifted
 * token test func_0038ABF8, which is the runner's hook (claim, help, stall clock, warnings, heal). For a manager the runner owns
 * that left the main thread polling forever when an entry could only be started by a claim, with no log line.
 *
 * The fix is one call from those sites: a site that found a token NOT done calls wws_runner_poll_notyet(). For a manager the
 * runner owns it does what the runner's token-test hook does for "not yet" (claim, run the asked-for job on the calling thread,
 * stall clock, warnings) and returns 1, and the site reads the words once more; for any other manager it returns 0 at once and
 * the site goes on exactly as before. Nothing else changes in the sites: their results, registers and stores are the lifted
 * function's (the words are still read by the site).
 *
 * wws_runner_polls is 0 until the runner has installed its token-test hook with PS3_WWS_NATIVE on (and PS3_WWS_NATIVE_POLLS
 * not 0): with the runner off a site pays one load of this word and a not-taken branch, and nothing else changes.
 * Both symbols live in wws_runner.c. Include this header from C or C++.
 */
#ifndef WWS_POLL_H
#define WWS_POLL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern volatile int wws_runner_polls;

/* mgr_ea: the job manager (the object func_0038ABF8 gets in r3); tok: the token's address (r4); lr: the polling site, for the
 * runner's diagnostics (0x0029A9A4 the drain, 0x00032FFC the anim update, 0x00323E28 the entity status). Any thread. */
int wws_runner_poll_notyet(uint32_t mgr_ea, uint32_t tok, uint32_t lr);

/* test access (host harness): counters, see wws_runner.c */
void wws_runner_poll_stats(uint64_t out[8]);

/* test access: the late takeover's counters (PS3_WWS_NATIVE_LATE): [0] managers taken over, [1] watched, [2] flushes of watched
 * managers looked at, [3..8] declined: SPURS ready count, SPURS contention, a SPU word with a job in flight, entries not finished,
 * a flush passed to SPURS still running (review fp3 MAJOR-1 B), the workload's signal bit or flag set (MINOR-4); [9] cells that wake a
 * workload other than their range owner's (MINOR-R1), [10] of those not stored because an owned manager runs the workload, [11] takeovers
 * held back by such a wake (raises of a manager's pass counter), [12] such wakes finished */
void wws_runner_late_stats(uint64_t out[13]);

#ifdef __cplusplus
}
#endif

#endif /* WWS_POLL_H */
