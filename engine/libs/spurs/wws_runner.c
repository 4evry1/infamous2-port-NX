/* wws_runner.c -- inFAMOUS 2's native job runner for the Switch: the WWS job managers' jobs on a small host thread
 * pool, completed through the same words the game's waits read. The title side of wws_native.c.
 *
 * Derived from SamiEnazi/infamous2-port (engine/libs/spurs/wws_runner.c, v0.6.0 and its tuning commits), MIT License:
 *
 *   Copyright (c) 2026 Sami Enazi
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 *   documentation files (the "Software"), to deal in the Software without restriction, including without limitation
 *   the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
 *   to permit persons to whom the Software is furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all copies or substantial portions of
 *   the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 *   THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
 *   CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 *   IN THE SOFTWARE.
 *
 * What changed for the Switch (wws worker, 2026-12-06; see FP/wws/DESIGN.md): Windows SRW locks, condition variables,
 * Sleep / SwitchToThread loops and PAUSE spins are replaced by wws_sync.h (futex-style locks and eventcounts, time-bounded
 * spins, svcWaitForAddress on Horizon); the bench and diagnosis machinery (PS3_JOBDELAY, KICKDELAY, FTRACE, LIVEAB, the
 * priority classes, kick-wake, edge timer, physics scopes, Track D seam) is not ported; the hooks are installed by
 * wws_runner_install() (called from ppu_run) and chain to the hooks that are already there; the control words are
 * written with single stores; a waiter sleeps on its manager's publish counter instead of polling.
 *
 * The game's job manager (PPU, 384-byte objects "mgr"):
 *   kick 0x38B644 appends `(len<<16|type) : desc` to the current array of the manager (two arrays,
 *   headers at mgr+164+28*s: base +0, cap +4, widx +8, seq byte +20); the flush 0x38AC78 tells SPURS
 *   (cellSpursReadyCountStore). Waits read, per array s, the u16 words of the quad at mgr+0x40+16*s:
 *   token t of array s is done when min(+2, +4..+0xE) >= t (0x54C730); the array is drained when that
 *   minimum reaches its zero-terminated end (0x54CE30, which for the active array u32[mgr+8] also wants
 *   the workload's readyCount and contention at 0).
 *
 * The runner hooks the flush. A manager is OWNED from a flush on (PS3_WWS_NATIVE: "1" = every manager, from its first flush,
 * or a list of job modules, e.g. "220,213": a manager that runs one of them, see "late takeover" below); for an owned
 * manager the flush never reaches SPURS, so its readyCount stays 0 and no policy module ever runs it. A flush (and a finished job, and a
 * barrier cell reaching 0) claims the new entries in the policy module's order:
 *   type 1 a job: queued for the pool;
 *   type 2 a barrier on the u16 cell at desc: passed when the cell is 0, else nothing after it is claimed;
 *   type 4 a marker (array switch): claiming it sets u32[mgr+8] = its array and u32[mgr+0xC] -= 1, and
 *          the claim continues in that array;
 *   type 3: claimed, nothing else.
 * Jobs of one manager run concurrently and finish in any order; the runner publishes, per array, the
 * length k of the finished prefix: +2 = k (and +0 = max(+0, k)) in one lock-line update after the jobs'
 * outputs are written. The six per-SPU words stay 0xFFFF (the PPU's reset), so min(...) = k. After a job
 * the cells its ReqDepDec commands name are decremented (the policy module's retire); a cell that
 * reaches 0 opens the barriers waiting on it.
 *
 * Waits (PS3_WWS_NATIVE_WAIT, default on): the token wait 0x38B43C, the array wait 0x38AA14 (and so the
 * swap 0x38AE0C and the reset 0x38BA78, which call it) and the arena wait 0x38AAB8 of an owned manager
 * do not poll with the guest's 1 ms yields: the waiting thread runs that manager's queued jobs itself and
 * otherwise sleeps on the manager's publish counter. The words stay exact, so every reader that is not hooked still works.
 *
 * Switches (environment / env.txt, read once in wws_runner_install):
 *   PS3_WWS_NATIVE=0|1|2|hot|<modules>  0 = off (default): nothing is installed, every job goes to SPURS as before;
 *                                   1 = every manager; "220,213" = managers that run one of these modules (a job of one of them in
 *                                   a manager's first flush, or later: see PS3_WWS_NATIVE_LATE);
 *                                   "hot" = 216,204,213, the jobs the main thread waits for longest (console run 133:
 *                                   216 BSP 14.9 ms/frame, 204 render-list builder 11.7, 213 6.3); "hot,225" adds more;
 *                                   2 = every manager and check mode (each job's staging is compared with the lifted
 *                                   policy module's on a copy of the local store: "[wws] VERIFY" lines, counted; where
 *                                   the two differ the job runs on the policy module's staging, so check mode never
 *                                   changes what a job sees)
 *   PS3_WWS_NATIVE_CHECK=0|1        check mode with a module list ("hot" + check is the careful first step on the console)
 *   PS3_WWS_NATIVE_CHECK_EVERY=<n>  compare every n-th job of a worker (default 1 = all; the copy and the second staging
 *                                   cost about 256 KB of memcpy and a few microseconds per compared job)
 *   PS3_WWS_NATIVE_THREADS=<n>      pool threads (default: the cores of the process, 2..4)
 *   PS3_WWS_NATIVE_SPIN=<us>        how long a pool thread or a waiter spins before it sleeps (default 10)
 *   PS3_WWS_NATIVE_WAIT=0|1         the wait hooks (default 1)
 *   PS3_WWS_NATIVE_HELP=0|1|2       waiters run queued jobs: never / only the ones they wait for (default) / any
 *   PS3_WWS_NATIVE_STICKY=0|1       a pool thread takes the next job of the manager it just ran first (default 1)
 *   PS3_WWS_NATIVE_READY_REUSE=0|1  reuse still-queued ready tickets for new jobs of the same manager (default 0)
 *   PS3_WWS_NATIVE_STACK_MB=<n>     pool thread stack (default 8: the Horizon layer caps thread stacks at 8 MiB)
 *   PS3_WWS_NATIVE_STATS=0|1|<s>    a line per 10 s (or every <s> s, 2..60) from the main thread's flushes (default 1)
 *   PS3_WWS_NATIVE_LOG=1            managers as they are first seen, ownership
 *   PS3_WWS_NATIVE_HEAL=0|1         the stall repair (default 1): a wait that makes no progress for 1 s with nothing
 *                                   of its manager queued or running re-reads the manager from guest memory
 *   PS3_WWS_NATIVE_NODETECT=1       tests only: a manager re-created in place is seen by its workload id and array
 *                                   bases alone
 *   PS3_WWS_NATIVE_POLLS=0|1        (fp3, fp2 review MAJOR-1) default 1: the polled sites of the main thread that
 *                                   PS3_MAIN_SCAN_NATIVE=1 evaluates inline (0x29A8EC drain, 0x32F24, 0x323D8C) call
 *                                   wws_runner_poll_notyet() (wws_poll.h) for a token of an owned manager that is not done: claim,
 *                                   help, stall clock, warnings, as the token-test hook does. 0 = the fp2 behaviour (those sites
 *                                   never reach the runner: then run with PS3_MAIN_SCAN_NATIVE_FUNCS=1)
 *   PS3_WWS_NATIVE_POLL_GATE_US=<n> those polls, and the token test polled by the lifted drain 0x29A8EC (lr 0x0029A9A4), claim a
 *                                   manager at most once per n us (default 8; 0 = every poll claims, as in fp2): they poll in a tight
 *                                   loop and every claim takes the manager's lock, which the pool threads need to publish a job
 *   PS3_WWS_NATIVE_POLL_WAIT_US=<n> (fps3 round 4) default 0 = off: the token test of the lifted drain 0x29A8EC (lr 0x0029A9A4) re-walks its
 *                                   running nodes flat out, a core held at the main thread's priority while a pool thread that could finish
 *                                   the job has none. With n > 0 (1..10000) one poll per pass of that walk, the pass's first not-done token
 *                                   coming round again (its anchor), claims and helps as before and then sleeps on the manager's publish
 *                                   event for at most n us instead of spinning, and tests the token again when it wakes. The other polls
 *                                   of the pass, a token that is done, and the other callers of the test (the polled sites, the Edge kicker,
 *                                   0x32F24) never sleep. The stats line gets the waits taken, the time slept and wakes by publish / timeout
 *   PS3_WWS_NATIVE_RESIDENT=<k>     (fps3 round 6) default 0 = off: one worker (context and local store) per executor thread, as before.
 *                                   k = 1..8: every executor thread (pool threads, and the main thread while it helps) keeps up to k
 *                                   workers, one per job module, and runs a job on the worker of its module (a module it has no worker
 *                                   for takes a free one, else the least recently used is rebound). The keep rule of the staging
 *                                   (wws_native.c cmd_use: the code buffer of the job right before on this worker) then holds for nearly
 *                                   every job and the module's code image is not loaded again. Each context permanently takes one of the
 *                                   128 MFC engine slots, so cfg_init_round6 lowers k until the contexts of all executor threads (twice
 *                                   in check mode) are at most 64. wws_native.c reads the same setting (any value above 0) and then also
 *                                   skips the staging wait when it would change nothing and repeats no module signature match when the
 *                                   code header is the one matched last. The stats line gets the code image MB/s loaded; a second line
 *                                   the workers' table misses and evictions
 *   PS3_WWS_NATIVE_FAST=0|1         (fps3 round 6) default 0 = off: a finished job without dependency cells does its done flag, finished
 *                                   prefix, running count, claim and (pool threads) the pop of the manager's next job in ONE hold of the
 *                                   manager's lock, in the order they had as three; a waiter registers what it waits for (its array and
 *                                   token index, or "drained"), a finished job or a claim wakes it only when that is met or it could run
 *                                   the queue's head job (several waiters on one manager: all are woken, as before; the 200 us bound of
 *                                   the sleep stays); a claim that queued n >= 2 jobs wakes min(n, sleepers) pool threads at once; a pool
 *                                   thread no longer stamps its heartbeat when a job ends (the heartbeat's age then counts from the job's start)
 *   PS3_WWS_NATIVE_SWEEP_MS=<n>     (fp3) default 0 = off: pool thread 0 wakes every n ms (1..1000) and claims the managers that
 *                                   have had entries waiting for a claim, or a barrier cell at 0, for two ticks in a row (a claim
 *                                   then never depends on a flush, a poll or a wait). It also samples the SPURS ready count of
 *                                   owned managers (the MAJOR-2 detector). Recommended while the runner is new: 2
 *   PS3_WWS_NATIVE_LATE=0|1|2       (fp3, console run 136) default 1: with a module list, the hot jobs are not in the first batch of the
 *                                   managers that run them (run 136: "hot" owned nothing, the managers began with 219, 218, 212,
 *                                   221). A manager is owned when ANY entry it has shown the runner so far is a listed module: at its
 *                                   first flush, or at a later flush if SPURS runs it and is QUIET at that flush: every entry
 *                                   flushed before is finished and published (finished prefix at +2 >= the write index of the previous
 *                                   flush, both arrays), the six per-SPU words at +4..+0xE are all 0xFFFF (no job in flight), and the
 *                                   workload's SPURS bytes are 0: readyCount (CellSpurs + wid), contention (+0x20 + wid, SPUs running
 *                                   it: a policy module still loaded counts), pending contention (+0x30 + wid), and neither the
 *                                   workload's signal bit (be u16 at +0x70, bit 0x8000 >> wid) nor its workload flag (+0x77 = wid with
 *                                   the word at +0x6C = 0) is set (review fp3 MINOR-4: the SPURS kernel starts a workload for those
 *                                   with readyCount 0, spurs_kernel.c kselect). Those are the conditions of the game's own "array
 *                                   drained" (0x54CE30) plus the lanes. And no flush of the manager that the runner passed to SPURS is
 *                                   still inside the game's cellSpursReadyCountStore (review fp3 MAJOR-1 path B). Not quiet: the flush
 *                                   goes to SPURS as before and the next flush looks again; the declines are counted by reason (stats
 *                                   line, PS3_WWS_NATIVE_LOG=1 lines). Ownership never changes while a job of the manager is in flight
 *                                   and is never given back. 0 = the first job decides, at the first flush (fp3 before run 136);
 *                                   2 = as 1 without the SPURS bytes (ready count, contention, signal bit and flag; the lanes, the prefix
 *                                   and the passes in flight still must be quiet; a policy module still resident could pick an entry
 *                                   up: use it only to learn what the bytes show)
 * Always on (cheap): a loud first-occurrence warning ([wws] WARN, the first 8 of each kind, then every 1000th) for
 * anything the runner does not expect: an unknown entry type, a wait or a barrier stalled for more than 2 s (with the
 * manager's state), a cell of no known manager, an array reset with work left.
 */
#include "wws_native.h"
#ifdef __SWITCH__
#include <hz_bertrand.h>
#include <hz_jump_flow.h>
#include <hz_input_probe.h>
#endif
#include "../../runtime/spu/job204_capture.h"
#include "wws_poll.h"
#include "wws_collision.h"
#include "wws_sync.h"
#include "spurs_instance.h"                  /* the CellSpurs layout: SPURS_WKL_SIGNAL1 etc. (late takeover looks at the signal bit) */
#include "../../runtime/ppu/ppu_context.h"
#include "../../runtime/platform/host_place.h"
#include "../../runtime/syscalls/ps3_jobwait.h"
#include "../../include/ps3emu/ppu_hooks.h"
#include "ps3emu/hz_occl.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern uint8_t* vm_base;
extern int spu_overlay_match_sig(const uint8_t hdr[16]);
extern void spurs_kernel_notify(uint32_t ea);
/* (fps3 round 6) from wws_native.c; weak, so that a test or build with another native unit still links (the stats then show 0) */
extern uint64_t wws_native_code_load_stats(uint64_t* bytes_by_module, uint64_t* loads_by_module) __attribute__((weak));
extern uint64_t wws_native_staging_waits_skipped(void) __attribute__((weak));

#define LD(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)   /* counters other threads write: diagnostics read them with loads */

/* ---- guest memory, big-endian ---------------------------------------------------------------- */
static inline uint32_t G32(uint32_t ea)
{
    return __builtin_bswap32(__atomic_load_n((const uint32_t*)(vm_base + ea), __ATOMIC_RELAXED));
}
static inline uint32_t G16(uint32_t ea)
{
    return __builtin_bswap16(__atomic_load_n((const uint16_t*)(vm_base + ea), __ATOMIC_RELAXED));
}
static inline uint32_t G8(uint32_t ea) { return __atomic_load_n(vm_base + ea, __ATOMIC_RELAXED); }
static inline void S32(uint8_t* p, uint32_t v) { __atomic_store_n((uint32_t*)p, __builtin_bswap32(v), __ATOMIC_RELAXED); }
static inline void S16(uint8_t* p, uint32_t v) { __atomic_store_n((uint16_t*)p, __builtin_bswap16((uint16_t)v), __ATOMIC_RELAXED); }

/* the game's manager layout (v1.04) */
enum {
    MGR_CTRL_SLOT = 8, MGR_CTRL_VER = 0xC, MGR_QUAD = 0x40,
    MGR_SPURS = 132, MGR_WID = 136, MGR_ARR0 = 164, MGR_ARR_STRIDE = 28, MGR_CUR = 256, MGR_SEQ = 260,
    ARR_BASE = 0, ARR_CAP = 4, ARR_WIDX = 8, ARR_SEQ = 20,
    MGR_CELLS = 280,
};
#define HOOK_FLUSH      0x0038AC78u
#define HOOK_TOKEN_WAIT 0x0038B43Cu
#define HOOK_ARRAY_WAIT 0x0038AA14u
#define HOOK_ARENA_WAIT 0x0038AAB8u
#define HOOK_TOKEN_TEST 0x0038ABF8u

/* ---- configuration ----------------------------------------------------------------------------- */
static int s_on, s_all, s_check, s_check_every, s_threads, s_wait, s_stats, s_log, s_help, s_sticky, s_heal, s_nodetect, s_stack_mb;
static int s_collision_assist, s_service_trace;
static int s_polls, s_sweep_ms, s_late, s_watch, s_ready_reuse;
static int s_stats_sec = 10;
static uint64_t s_spin_ns = 10000;
static uint64_t s_poll_gate_ns = 8000;
static uint64_t s_poll_wait_ns;
static unsigned char s_mod_on[256];
#define POLL_WAIT_MAX_US 10000
static int s_resident, s_fast;           /* (fps3 round 6) PS3_WWS_NATIVE_RESIDENT (workers per thread), PS3_WWS_NATIVE_FAST; read by cfg_init_round6 */
#define RESIDENT_MAX 8
#define RESIDENT_CONTEXT_BUDGET 64       /* contexts of resident workers: at most half of the 128 MFC engine slots (SPU_MAX_CONTEXTS); a context past them shares one engine */

static int env_int(const char* n, int dflt) { const char* e = getenv(n); return e && *e ? atoi(e) : dflt; }

static void cfg_init(void)
{
    const char* e = getenv("PS3_WWS_NATIVE");
    s_on = s_all = s_check = 0;
    if (e && *e && strcmp(e, "0") != 0) {
        s_on = 1;
        if (!strcmp(e, "1") || !strcmp(e, "all")) s_all = 1;
        else if (!strcmp(e, "2")) { s_all = 1; s_check = 1; }
        else {
            int n = 0;
            for (const char* p = e; *p; ) {
                if (!strncmp(p, "hot", 3)) { s_mod_on[216] = s_mod_on[204] = s_mod_on[213] = 1; n += 3; p += 3; continue; }
                char* q; const long m = strtol(p, &q, 10);
                if (q == p) { p++; continue; }
                if (m >= 200 && m < 256) { s_mod_on[m] = 1; n++; }
                p = q;
            }
            if (!n) { fprintf(stderr, "[wws] PS3_WWS_NATIVE=%s: no job module 200..255 in it: off\n", e); s_on = 0; }
        }
    }
    if (env_int("PS3_WWS_NATIVE_CHECK", 0)) s_check = 1;
    s_check_every = env_int("PS3_WWS_NATIVE_CHECK_EVERY", 1);
    if (s_check_every < 1) s_check_every = 1;
    s_threads = env_int("PS3_WWS_NATIVE_THREADS", 0);
    if (s_threads <= 0) { s_threads = ps3_host_cores(); if (s_threads > 4) s_threads = 4; if (s_threads < 2) s_threads = 2; }
    if (s_threads > 16) s_threads = 16;
    { const int us = env_int("PS3_WWS_NATIVE_SPIN", 10); s_spin_ns = us > 0 ? (uint64_t)us * 1000u : 0; }
    s_wait = env_int("PS3_WWS_NATIVE_WAIT", 1);
    s_help = env_int("PS3_WWS_NATIVE_HELP", 1);
    s_sticky = env_int("PS3_WWS_NATIVE_STICKY", 1);
    s_ready_reuse = env_int("PS3_WWS_NATIVE_READY_REUSE", 0);
    s_stack_mb = env_int("PS3_WWS_NATIVE_STACK_MB", 8);
    if (s_stack_mb < 1) s_stack_mb = 1;
    s_stats = env_int("PS3_WWS_NATIVE_STATS", 1);
    s_stats_sec = s_stats > 1 ? (s_stats > 60 ? 60 : s_stats) : 10;
    s_log = env_int("PS3_WWS_NATIVE_LOG", 0);
    s_heal = env_int("PS3_WWS_NATIVE_HEAL", 1);
    s_nodetect = env_int("PS3_WWS_NATIVE_NODETECT", 0);
    s_polls = env_int("PS3_WWS_NATIVE_POLLS", 1);
    { const int us = env_int("PS3_WWS_NATIVE_POLL_GATE_US", 8); s_poll_gate_ns = us > 0 ? (uint64_t)us * 1000u : 0; }
    { const int us = env_int("PS3_WWS_NATIVE_POLL_WAIT_US", 0); s_poll_wait_ns = us > 0 ? (uint64_t)(us > POLL_WAIT_MAX_US ? POLL_WAIT_MAX_US : us) * 1000u : 0; }
    s_sweep_ms = env_int("PS3_WWS_NATIVE_SWEEP_MS", 0);
    if (s_sweep_ms < 0) s_sweep_ms = 0;
    if (s_sweep_ms > 1000) s_sweep_ms = 1000;
    s_watch = env_int("PS3_WWS_NATIVE_WATCH", 0);
    s_late = env_int("PS3_WWS_NATIVE_LATE", 1);
    if (s_late < 0) s_late = 0;
    if (s_late > 2) s_late = 2;
}

/* The round 6 settings (called by wws_runner_install after cfg_init, which stays as the profile build had it). A thread's workers: one per
 * module up to k, and in check mode each has a second context for the policy module's staging. Every thread that can run jobs counts: the
 * pool threads and the main thread. */
static __attribute__((noinline, cold)) void cfg_init_round6(void)
{
    s_resident = env_int("PS3_WWS_NATIVE_RESIDENT", 0);
    if (s_resident < 0) s_resident = 0;
    if (s_resident > RESIDENT_MAX) s_resident = RESIDENT_MAX;
    while (s_resident > 1 && (s_threads + 1) * s_resident * (s_check ? 2 : 1) > RESIDENT_CONTEXT_BUDGET) s_resident--;
    s_fast = env_int("PS3_WWS_NATIVE_FAST", 0) > 0;
    s_collision_assist = s_threads>=2 && s_fast && s_sticky && s_ready_reuse &&
                         env_int("PS3_WWS_220_ASSIST",0)==1;
    s_service_trace = s_stats && env_int("PS3_WWS_220_TRACE",0)==1;
}

/* ---- managers ------------------------------------------------------------------------------------- */
#define MAX_MGRS 256
#define SLOT_MAX 2048                  /* entries per array (the game's arrays hold a few hundred) */
#define MQ_CAP   2048                  /* queued jobs per manager (a power of two) */

typedef struct qjob { uint32_t slot, index, hi, lo; int module; unsigned pose_event; uint64_t t_push; } qjob;

typedef struct slot_state {
    uint32_t seq;                      /* the array's sequence byte this state belongs to (0x100 = none) */
    uint32_t claimed;                  /* entries [0, claimed) claimed */
    uint32_t k;                        /* entries [0, k) finished and published */
    uint8_t  done[SLOT_MAX];
} slot_state;

typedef struct mgr_state {
    uint32_t ea;
    int      owned;
    int      module;                   /* of its first job */
    uint32_t wid, spurs;
    wws_mutex lock;                    /* claims, completion, the queue */
    wws_event pub;                     /* bumped after every publish and every claim that queued jobs: waiters sleep on it */
    uint32_t active;                   /* the array claims come from (mirrors u32[mgr+8]) */
    uint32_t base[2];                  /* the arrays' bases as last seen: a change = re-initialized in place */
    uint32_t ver;                      /* u32[mgr+0xC] as this runner left it (only a marker claim and the game's
                                          manager init write it: another value = re-initialized in place) */
    uint64_t idle_since;               /* wws_ms() of the first token test that found work left and nothing
                                          queued or running (0 = none): the polled waits' stall clock */
    uint32_t blocked_cell;             /* the barrier cell the claim waits on (0 = none) */
    uint64_t blocked_since;            /* wws_ms() when the claim first stopped at it */
    uint64_t poll_claim_ns;            /* wws_ns() of the last claim a polled site made (the gate; racy by design) */
    uint32_t sw_seen, sw_widx, sw_claimed, sw_cell;   /* the claim sweep: what the last tick saw pending (under lock) */
    /* late takeover (PS3_WWS_NATIVE_LATE; a manager SPURS runs that the runner still watches; under `lock`) */
    int      late;                     /* set at creation: watched (never changes) */
    int      want_mod;                 /* the first listed module seen in an entry (0 = none yet) */
    uint32_t sc_seq[2], sc_base[2], sc_idx[2];   /* the look at the entries: array state it was made for, entries looked at */
    uint32_t fl_seq[2], fl_base[2], fl_widx[2];  /* each array's write index at this manager's previous flush */
    uint32_t late_flushes, late_declined;
    int      passing;                  /* flushes this runner passed to SPURS (the game's cellSpursReadyCountStore) that have not returned
                                          yet: raised under `lock` by the late_flush that declined, lowered after the pass (review fp3 MAJOR-1 B) */
    slot_state s[2];
    qjob     q[MQ_CAP];
    uint32_t qh, qt;                   /* the queue: changed under lock, peeked without it */
    uint32_t ready_tickets;            /* unpopped tickets in the global ring, under s_rlock */
    long     running;                  /* jobs queued or running */
    /* PS3_WWS_NATIVE_FAST, under `lock`: the waiters registered on `pub` (want_register); the array and token index (WANT_DRAINED = the
     * array's end) of the one registered while want_multi is 0; want_multi stays set until the last one has left */
    uint32_t want_n, want_multi, want_slot, want_below;
    uint32_t animation_slot, animation_below; /* helper's requested prefix, under lock */
} mgr_state;

/* Manager allocations live for the runner's lifetime. This advisory pointer
 * never grants ownership. Only a locked FIFO pop may take a job. */
static mgr_state *s_collision_hint;
static int s_animation_assist, s_animation_queue;
static mgr_state *s_animation_hint;
enum { ANIMATION_MODULE=218, ANIMATION_MIN_QUEUE=2, ANIMATION_BURST=4, ANIMATION_WORKER=1 };
enum { EDGE_TURN_MODULE=223, EDGE_TURN_MIN_THREADS=3, EDGE_TURN_REPORT_INTERVAL=1024 };
static struct {
    uint64_t published, mixed, short_queue, different_module, token_boundary, old_eligible;
    uint64_t edges, preclaimed, empty, same, peer, solo, edge_busy, demand, changed, target_busy, stale, taken, idle_origin;
} s_anim_stats;

static inline void animation_count(uint64_t *field)
{
    if (s_animation_queue) __atomic_add_fetch(field,1,__ATOMIC_RELAXED);
}
static mgr_state* s_mgr[MAX_MGRS];
static long s_nmgr;
static wws_mutex s_mgr_lock = WWS_MUTEX_INIT;
static mgr_state* volatile s_mgr_hash[1024];   /* open addressing by (ea >> 7): the hot hooks find their manager in a load or two */

static mgr_state* mgr_find(uint32_t ea)
{
    uint32_t i = (ea >> 7) & 1023;
    for (int n = 0; n < 1024; n++, i = (i + 1) & 1023) {
        mgr_state* h = __atomic_load_n(&s_mgr_hash[i], __ATOMIC_ACQUIRE);
        if (!h) return NULL;
        if (h->ea == ea) return h;
    }
    return NULL;
}

/* the module of a job: its descriptor's code buffer (UseBuffer of set 0 with load), by its signature */
static uint32_t s_img_ea[64]; static int s_img_mod[64]; static long s_nimg;
static wws_mutex s_img_lock = WWS_MUTEX_INIT;
static int module_of_desc(uint32_t desc, uint32_t len)
{
    for (uint32_t o = 0; o + 8 <= len; o += 8) {
        const uint32_t F = G32(desc + o), D = G32(desc + o + 4);
        const uint32_t cmd = (F >> 9) & 7;
        if (cmd == 5) break;
        if (cmd != 2 || ((F >> 5) & 15) != 0 || !(F & 0x8000u)) continue;
        const uint32_t ea = D & ~15u;
        const long n = __atomic_load_n(&s_nimg, __ATOMIC_ACQUIRE);
        for (long i = 0; i < n; i++) if (s_img_ea[i] == ea) return s_img_mod[i];
        const int m = spu_overlay_match_sig(vm_base + ea);
        wws_mutex_lock(&s_img_lock);      /* not s_mgr_lock: mgr_get holds that one when it asks */
        if (s_nimg < 64) { s_img_ea[s_nimg] = ea; s_img_mod[s_nimg] = m; __atomic_store_n(&s_nimg, s_nimg + 1, __ATOMIC_RELEASE); }
        wws_mutex_unlock(&s_img_lock);
        return m;
    }
    return 0;
}

static uint32_t arr_hdr(uint32_t mgr, uint32_t s) { return mgr + MGR_ARR0 + MGR_ARR_STRIDE * s; }

static inline int mod_listed(int module) { return s_all || (module >= 200 && module < 256 && s_mod_on[module]); }
/* `owned` is written once at creation and, for a watched manager, once more by a late takeover (under its lock, release); every
 * other thread reads it with this */
static inline int is_owned(const mgr_state* m) { return __atomic_load_n(&m->owned, __ATOMIC_ACQUIRE); }

/* what a watched manager's flush leaves behind for the next one: each array's write index (late takeover wants everything flushed
 * before to be finished). Caller holds m->lock, or the manager is not yet visible to other threads. */
static void late_note(mgr_state* m)
{
    for (uint32_t s = 0; s < 2; s++) {
        const uint32_t h = arr_hdr(m->ea, s);
        m->fl_seq[s] = G8(h + ARR_SEQ);
        m->fl_base[s] = G32(h + ARR_BASE);
        m->fl_widx[s] = G32(h + ARR_WIDX);
    }
}

static volatile uint64_t s_decl_mgrs;   /* managers left to SPURS because their first job is not in the module list */
static volatile uint64_t s_late_taken, s_late_watched, s_late_flushes, s_late_declined[8];   /* late takeover (below): by LD_* reason */
static mgr_state* mgr_get(uint32_t ea)
{
    mgr_state* m = mgr_find(ea);
    if (m) return m;
    wws_mutex_lock(&s_mgr_lock);
    m = mgr_find(ea);
    if (!m && s_nmgr < MAX_MGRS) {
        m = (mgr_state*)calloc(1, sizeof *m);
        if (!m) { wws_mutex_unlock(&s_mgr_lock); fprintf(stderr, "[wws] FATAL: out of memory (manager state)\n"); fflush(stderr); abort(); }
        m->ea = ea;
        m->wid = G32(ea + MGR_WID);
        m->spurs = G32(ea + MGR_SPURS);
        m->active = G32(ea + MGR_CTRL_SLOT) & 1;
        m->ver = G32(ea + MGR_CTRL_VER);
        m->s[0].seq = m->s[1].seq = 0x100;
        m->base[0] = G32(arr_hdr(ea, 0) + ARR_BASE);
        m->base[1] = G32(arr_hdr(ea, 1) + ARR_BASE);
        /* ownership, first decision: here, at the manager's first flush. PS3_WWS_NATIVE_LATE=0: the first job's module decides, for good.
         * Otherwise (the default) any job of a listed module among the entries visible now (the first 256 of the active array) does; a
         * manager that shows none is watched, and taken over at a later quiet flush when one appears (late_flush). */
        const uint32_t h = arr_hdr(ea, m->active);
        const uint32_t base = G32(h + ARR_BASE), widx = G32(h + ARR_WIDX);
        const uint32_t cap = s_late ? 256u : 64u;
        uint32_t seen = 0;
        for (; seen < widx && seen < cap; seen++) {
            const uint32_t hi = G32(base + 8 * seen), lo = G32(base + 8 * seen + 4);
            if ((hi & 0xFFFF) != 1) continue;
            const int md = module_of_desc(lo, (hi >> 16) & 511);
            if (!m->module) m->module = md;
            if (!s_late) { if (m->module) { seen++; break; } continue; }
            if (mod_listed(md)) { m->want_mod = md; seen++; break; }
        }
        m->owned = s_all || (s_late ? m->want_mod != 0 : mod_listed(m->module));
        if (!m->owned) __atomic_add_fetch(&s_decl_mgrs, 1, __ATOMIC_RELAXED);
        if (!m->owned && s_late) {
            m->late = 1;
            __atomic_add_fetch(&s_late_watched, 1, __ATOMIC_RELAXED);
            m->sc_seq[m->active] = G8(h + ARR_SEQ); m->sc_base[m->active] = base; m->sc_idx[m->active] = seen;
            m->sc_seq[m->active ^ 1] = 0x100;
            late_note(m);
        }
        /* The words the runner publishes (quad at mgr+0x40) are the ones the game's token test reads at u32[mgr+0x80]+0x40, and
         * the polled sites' own reads (wws_poll.h) too: that is only the same place when the sync block is the manager. */
        if (G32(ea + 0x80) != ea) {
            static volatile long s_sync_warn;
            if (__atomic_add_fetch(&s_sync_warn, 1, __ATOMIC_RELAXED) <= 8)
                fprintf(stderr, "[wws] WARN manager %08X: u32[+0x80] = %08X, not the manager: the finished-prefix words the game's token "
                        "test reads (u32[+0x80] + 0x40) are not the ones this runner publishes (+0x40). Please report this line.\n", ea, G32(ea + 0x80));
        }
        s_mgr[s_nmgr] = m;
        __atomic_store_n(&s_nmgr, s_nmgr + 1, __ATOMIC_RELEASE);
        for (uint32_t i = (ea >> 7) & 1023;; i = (i + 1) & 1023)
            if (!s_mgr_hash[i]) { __atomic_store_n(&s_mgr_hash[i], m, __ATOMIC_RELEASE); break; }
        if (s_log)
            fprintf(stderr, "[wws] manager %08X (wid %u, first job module %d): %s\n", ea, m->wid, m->module,
                    m->owned ? "native runner" : m->late ? "SPURS (watched: the runner takes it at a quiet flush once it runs a listed module)" : "SPURS");
    }
    wws_mutex_unlock(&s_mgr_lock);
    return m;
}

/* ---- the ready ring: one ticket (the manager) per queued job ---------------------------------------
 * A claim adds its tickets under one lock and wakes ONE sleeping thread, and only when no thread is spinning (a
 * spinner takes the first ticket itself); a thread that takes a ticket and sees more wakes the next sleeper. The
 * producer (usually the main thread, at a flush) so pays at most one wake per claim. A ticket whose job a waiter or a
 * sticky thread already ran is available for a new job of the same manager, or is popped with an empty queue. */
#define RING_CAP (1u << 15)
static mgr_state* s_ready[RING_CAP];
static uint32_t s_rh, s_rt;
static wws_mutex s_rlock = WWS_MUTEX_INIT;
static wws_event s_rev = WWS_EVENT_INIT;
static long s_rspin;
static volatile uint64_t s_wake_claim, s_wake_chain;
static uint64_t s_ticket_requests, s_ticket_reused; /* under s_rlock */
static volatile uint64_t s_ring_parallel;           /* (PS3_WWS_NATIVE_FAST) claims that woke several sleepers at once */

/* The wake of ready_add_n for n new tickets. PS3_WWS_NATIVE_FAST: n >= 2 wakes min(n, sleepers) threads in one call, where the chain
 * (ready_pop) wakes one more after each pop, every link waiting for a core. Otherwise one, as before. */
static __attribute__((noinline)) void ring_wake(uint32_t n)
{
    const uint32_t sleepers = __atomic_load_n(&s_rev.sleepers, __ATOMIC_SEQ_CST);
    if (!s_fast || n < 2 || sleepers < 2) { wws_event_wake(&s_rev, 0); return; }
    wws_word_wake(&s_rev.seq, (int)(n < sleepers ? n : sleepers));
    __atomic_add_fetch(&s_ring_parallel, 1, __ATOMIC_RELAXED);
}

static inline int ready_empty(void)
{
    return __atomic_load_n(&s_rh, __ATOMIC_ACQUIRE) == __atomic_load_n(&s_rt, __ATOMIC_ACQUIRE);
}
static void ready_add_n(mgr_state* m, uint32_t n)   /* caller holds m->lock: n tickets for jobs just queued */
{
    if (!n) return;
    wws_mutex_lock(&s_rlock);
    if (s_ready_reuse) {
        const uint32_t pending = m->qt - m->qh;
        const uint32_t needed = pending > m->ready_tickets ? pending - m->ready_tickets : 0;
        const uint32_t issued = n < needed ? n : needed;
        if (s_stats) {
            s_ticket_requests += n;
            s_ticket_reused += n - issued;
        }
        m->ready_tickets += issued;
        n = issued;
        if (!n) {
            /* The tickets still in the ring already participate in the wake chain. */
            wws_mutex_unlock(&s_rlock);
            return;
        }
    }
    if (s_rt - s_rh + n > RING_CAP) { wws_mutex_unlock(&s_rlock); fprintf(stderr, "[wws] FATAL: ready ring full\n"); fflush(stderr); abort(); }
    for (uint32_t i = 0; i < n; i++) s_ready[(s_rt + i) & (RING_CAP - 1)] = m;
    __atomic_store_n(&s_rt, s_rt + n, __ATOMIC_RELEASE);
    wws_mutex_unlock(&s_rlock);
    wws_event_bump(&s_rev);                       /* a thread about to sleep on the old sequence will not */
    if (__atomic_load_n(&s_rspin, __ATOMIC_ACQUIRE) == 0 && wws_event_has_sleepers(&s_rev)) {
        __atomic_add_fetch(&s_wake_claim, 1, __ATOMIC_RELAXED);
        ring_wake(n);
    }
}

/* sweeper (PS3_WWS_NATIVE_SWEEP_MS, pool thread 0): the sleep is bounded; NULL = the bound passed with nothing ticketed, and the
 * caller sweeps the owned managers (sweep_owned). Everyone else, and the sweeper with the switch off, sleeps until a ticket. */
static mgr_state* ready_pop(int sweeper)
{
    if (s_spin_ns) {
        __atomic_add_fetch(&s_rspin, 1, __ATOMIC_ACQ_REL);
        const uint64_t t0 = wws_ns();
        for (unsigned n = 1; ready_empty(); n++) {
            wws_relax();
            if (!(n & 31) && wws_ns() - t0 >= s_spin_ns) break;
        }
        __atomic_sub_fetch(&s_rspin, 1, __ATOMIC_ACQ_REL);
    }
    for (;;) {
        wws_mutex_lock(&s_rlock);
        if (s_rh != s_rt) {
            mgr_state* m = s_ready[s_rh & (RING_CAP - 1)];
            if (s_ready_reuse) --m->ready_tickets;
            __atomic_store_n(&s_rh, s_rh + 1, __ATOMIC_RELEASE);
            const int more = s_rh != s_rt;
            wws_mutex_unlock(&s_rlock);
            if (more && wws_event_has_sleepers(&s_rev)) {   /* the chain: the next sleeper for the next ticket */
                __atomic_add_fetch(&s_wake_chain, 1, __ATOMIC_RELAXED);
                wws_event_wake(&s_rev, 0);
            }
            return m;
        }
        const uint32_t seen = wws_event_seen(&s_rev);
        wws_mutex_unlock(&s_rlock);
        if (sweeper) {
            wws_event_wait(&s_rev, seen, (int64_t)s_sweep_ms * 1000000);
            if (ready_empty()) return NULL;
        } else
            wws_event_wait(&s_rev, seen, -1);
    }
}

/* A manager can carry several modules. Detect both the threshold crossing
 * on push and a new collision head exposed by popping another module. */
static void collision_refresh_locked(mgr_state *m)
{
    mgr_state *hint=__atomic_load_n(&s_collision_hint,__ATOMIC_RELAXED);
    if (m->qt!=m->qh && collision_ready(m->q[m->qh & (MQ_CAP-1)].module,m->qt-m->qh)) {
        if (hint!=m) __atomic_store_n(&s_collision_hint,m,__ATOMIC_RELEASE);
    } else if (hint==m) {
        __atomic_compare_exchange_n(&s_collision_hint,&hint,NULL,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED);
    }
}

/* The helper has already taken the oldest job it needs. Keep only the
 * remaining animation prefix in this slot eligible for an early turn. */
static int animation_pending_locked(const mgr_state *m)
{
    if (m->qt-m->qh < ANIMATION_MIN_QUEUE) return 0;
    const qjob *head=&m->q[m->qh & (MQ_CAP-1)];
    return head->module==ANIMATION_MODULE && head->slot==m->animation_slot &&
           head->index<m->animation_below;
}

static void animation_clear_locked(mgr_state *m)
{
    mgr_state *hint=__atomic_load_n(&s_animation_hint,__ATOMIC_RELAXED);
    if (hint==m)
        __atomic_compare_exchange_n(&s_animation_hint,&hint,NULL,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED);
}

/* A token limits what the waiting thread may help with. A pool worker may
 * take any claimed FIFO head. Track how often the old request was possible
 * without letting a narrow token erase the worker's queue hint. */
static inline void animation_request_locked(mgr_state *m,uint32_t slot,uint32_t below)
{
    if (s_animation_queue) {
        const qjob *head=&m->q[m->qh & (MQ_CAP-1)];
        if (m->qt-m->qh<ANIMATION_MIN_QUEUE) animation_count(&s_anim_stats.short_queue);
        else if (head->module!=ANIMATION_MODULE) animation_count(&s_anim_stats.different_module);
        else if (head->slot!=slot || head->index>=below) animation_count(&s_anim_stats.token_boundary);
        else animation_count(&s_anim_stats.old_eligible);
        return;
    }
    m->animation_slot=slot;
    m->animation_below=below;
    if (!animation_pending_locked(m)) animation_clear_locked(m);
    else if (__atomic_load_n(&s_animation_hint,__ATOMIC_RELAXED)!=m)
        __atomic_store_n(&s_animation_hint,m,__ATOMIC_RELEASE);
}

/* Called only on an empty-to-ready transition or when a pop exposes a
 * new animation head. Jobs past a barrier have not entered this FIFO. */
static void animation_publish_locked(mgr_state *m,int mixed)
{
    m->animation_slot=m->q[m->qh & (MQ_CAP-1)].slot;
    if (__atomic_load_n(&s_animation_hint,__ATOMIC_RELAXED)!=m) {
        __atomic_store_n(&s_animation_hint,m,__ATOMIC_RELEASE);
        animation_count(&s_anim_stats.published);
        if (mixed) animation_count(&s_anim_stats.mixed);
    }
}

#ifdef __SWITCH__
#include <hz_pose_link.h>
#endif
static void mq_push_locked(mgr_state* m, const qjob* j)   /* the claim adds the tickets (ready_add_n) */
{
    if (m->qt - m->qh >= MQ_CAP) { fprintf(stderr, "[wws] FATAL: queue of %08X full\n", m->ea); fflush(stderr); abort(); }
    __atomic_store_n(&m->q[m->qt & (MQ_CAP - 1)].slot, j->slot, __ATOMIC_RELAXED);
    __atomic_store_n(&m->q[m->qt & (MQ_CAP - 1)].index, j->index, __ATOMIC_RELAXED);
    m->q[m->qt & (MQ_CAP - 1)].hi = j->hi; m->q[m->qt & (MQ_CAP - 1)].lo = j->lo;
    m->q[m->qt & (MQ_CAP - 1)].module = j->module; m->q[m->qt & (MQ_CAP - 1)].t_push = j->t_push;
#ifdef __SWITCH__
    if (hz_bertrand_enabled && j->module == 220) hz_bertrand_claim(j->module);
    if (hz_flow_enabled && j->module == 218) hz_flow_job(0);
    m->q[m->qt & (MQ_CAP - 1)].pose_event =
        j->module==218 && hz_link_enabled ? hz_link_owner() : 0;
#endif
    __atomic_store_n(&m->qt, m->qt + 1, __ATOMIC_RELEASE);
    if (s_collision_assist && m->qt-m->qh>=COLLISION_BACKLOG &&
        m->q[m->qh & (MQ_CAP-1)].module==COLLISION_MODULE) collision_refresh_locked(m);
    if (s_animation_queue && j->module==ANIMATION_MODULE && m->qt-m->qh==1)
        animation_publish_locked(m,0);
}
/* take the oldest job of m (caller holds m->lock) */
static int mq_pop_locked(mgr_state* m, qjob* out)
{
    if (m->qh == m->qt) return 0;
    *out = m->q[m->qh & (MQ_CAP - 1)];
    __atomic_store_n(&m->qh, m->qh + 1, __ATOMIC_RELEASE);
    if (s_collision_assist && (out->module==COLLISION_MODULE ||
        (m->qt!=m->qh && m->q[m->qh & (MQ_CAP-1)].module==COLLISION_MODULE))) collision_refresh_locked(m);
    if (s_animation_queue) {
        if (m->qt!=m->qh && m->q[m->qh & (MQ_CAP-1)].module==ANIMATION_MODULE)
            animation_publish_locked(m,out->module!=ANIMATION_MODULE);
        else if (out->module==ANIMATION_MODULE) animation_clear_locked(m);
    } else if (s_animation_assist && out->module==ANIMATION_MODULE && !animation_pending_locked(m))
        animation_clear_locked(m);
    return 1;
}

/* the SPU numbers a job reads at API+0 (only Edge 223 does): 0..5, one per running Edge job */
static uint32_t s_spu_tokens = 0x3F;
static uint32_t token_take(void)
{
    for (;;) {
        uint32_t t = __atomic_load_n(&s_spu_tokens, __ATOMIC_ACQUIRE);
        if (t) {
            const uint32_t b = (uint32_t)__builtin_ctz(t);
            if (__atomic_compare_exchange_n(&s_spu_tokens, &t, t & ~(1u << b), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return b;
        } else wws_word_wait(&s_spu_tokens, 0, 200000);
    }
}
static void token_give(uint32_t b)
{
    __atomic_fetch_or(&s_spu_tokens, 1u << b, __ATOMIC_ACQ_REL);
    wws_word_wake(&s_spu_tokens, 1);
}

/* ---- statistics ------------------------------------------------------------------------------------- */
static volatile uint64_t s_mod_jobs[256], s_mod_ns[256], s_busy_ns, s_jobs_total, s_help_jobs, s_help_ns, s_wait_ns, s_waits, s_test_help;
static volatile uint64_t s_lat_ns, s_lat_n, s_lat_b[4], s_flushes;
enum { W_TYPE, W_WAIT, W_BARRIER, W_CELL, W_RESET, W_REINIT, W_HEAL, W_SWEEP, W_CELLWID, W_N };
static const char* const s_warn_name[W_N] = { "unknown entry type", "stalled wait", "stalled barrier",
                                              "cell of no known manager", "array reset with work left",
                                              "manager re-initialized", "stall repaired", "claimed by the sweep",
                                              "cell wakes another workload" };
static volatile long s_warn_n[W_N];
/* 1 = print this one: the first 8 of a kind, then every 1000th */
static int warn_take(int kind)
{
    const long n = __atomic_add_fetch(&s_warn_n[kind], 1, __ATOMIC_RELAXED);
    return n <= 8 || n % 1000 == 0;
}

/* ---- publishing --------------------------------------------------------------------------------- */
typedef struct pub_arg { uint32_t quad_off, k; int marker; uint32_t marker_slot; } pub_arg;
static void pub_fn(uint8_t* line, void* a)
{
    const pub_arg* p = (const pub_arg*)a;
    if (p->marker) {                   /* the claim of a marker: active array, table version */
        const uint32_t ver = __builtin_bswap32(__atomic_load_n((const uint32_t*)(line + MGR_CTRL_VER), __ATOMIC_RELAXED));
        S32(line + MGR_CTRL_SLOT, p->marker_slot);
        S32(line + MGR_CTRL_VER, ver - 1);
        return;
    }
    uint8_t* q = line + p->quad_off;
    const uint32_t h0 = __builtin_bswap16(__atomic_load_n((const uint16_t*)q, __ATOMIC_RELAXED));
    if (p->k > h0) S16(q, p->k);
    S16(q + 2, p->k);                  /* the finished prefix: the word every wait reads */
}
static void publish_k(mgr_state* m, uint32_t s, uint32_t k)
{
    pub_arg a = { MGR_QUAD + 16 * s, k, 0, 0 };
    __atomic_thread_fence(__ATOMIC_RELEASE);   /* the jobs' outputs before the word */
    wws_line_update(m->ea, pub_fn, &a);
    PS3_JOBWAIT_HOOK(m->ea & ~127u, 128);      /* PS3_MAIN_JOBWAIT: a parked PPU thread polls this line */
}
static void publish_marker(mgr_state* m, uint32_t slot)
{
    pub_arg a = { 0, 0, 1, slot };
    wws_line_update(m->ea, pub_fn, &a);
    PS3_JOBWAIT_HOOK(m->ea & ~127u, 128);
    m->ver = G32(m->ea + MGR_CTRL_VER);     /* caller holds m->lock */
}

/* entries [0, k) done -> publish (caller holds m->lock) */
static void advance_locked(mgr_state* m, uint32_t s)
{
    slot_state* ss = &m->s[s];
    uint32_t k = ss->k;
    while (k < ss->claimed && ss->done[k]) k++;
    if (k != ss->k) { ss->k = k; publish_k(m, s, k); }
}

/* a slot whose sequence byte changed was reset by the producer (0x38AE0C). So was one whose finished-prefix
 * word (quad +2) is not the value this runner published: only the runner and the game's slot reset 0x54C6D0
 * (the swap, the manager init) write it, and a manager created again at the same address can come back with
 * the same sequence byte. Only for the array the claim reads: the other one may be inside a swap. */
static int slot_check_locked(mgr_state* m, uint32_t s, int force)
{
    const uint32_t seq = G8(arr_hdr(m->ea, s) + ARR_SEQ);
    slot_state* ss = &m->s[s];
    if (ss->seq == seq && G32(arr_hdr(m->ea, s) + ARR_WIDX) >= ss->claimed
        && ((s_nodetect && !force) || G16(m->ea + MGR_QUAD + 16 * s + 2) == ss->k)) return 0;
    if (ss->seq != 0x100 && ss->k != ss->claimed && warn_take(W_RESET))
        fprintf(stderr, "[wws] WARN #%ld %s: manager %08X array %u reset (seq %02X -> %02X) with %u of %u claimed "
                "entries unfinished\n", LD(s_warn_n[W_RESET]), s_warn_name[W_RESET], m->ea, s, ss->seq & 0xFF, seq,
                ss->claimed - ss->k, ss->claimed);
    if (s_animation_assist && m->animation_slot==s) animation_clear_locked(m);
    ss->seq = seq;
    ss->claimed = 0;
    ss->k = 0;
    memset(ss->done, 0, sizeof ss->done);
    {   /* The game's reset leaves the word at 0. Should it ever not be: the entries below it are finished for
         * the game and are not run again, and the check above holds from here on (no reset per claim). */
        uint32_t w = G16(m->ea + MGR_QUAD + 16 * s + 2);
        const uint32_t widx = G32(arr_hdr(m->ea, s) + ARR_WIDX);
        if (w > widx) w = widx;
        if (w > SLOT_MAX) w = SLOT_MAX;
        if (w && !(s_nodetect && !force)) { memset(ss->done, 1, w); ss->claimed = ss->k = w; }
    }
    return 1;
}

/* A manager re-initialized in place (0x38B10C again at the same address: a checkpoint / game-state change
 * re-creates a manager with a new SPURS workload and fresh arrays, whose sequence bytes may equal the old ones).
 * The old claim count stayed above the new write index, nothing was claimed and the next wait never returned.
 * Seen by the workload id or an array base changing; everything per instance starts over (the game waited for the
 * old instance's jobs before it destroyed it).
 *
 * The new instance can get the SAME workload id and the SAME two array addresses (the allocator hands the
 * blocks just freed back in the same order). The old instance had swapped to array 1, the new one starts in array 0
 * (the init writes u32[mgr+8] = 0), the runner kept claiming from array 1 and no job of the new instance ever ran.
 * So also: the two control words only a marker claim of this runner and the game's manager init write, the active
 * array u32[mgr+8] and the table version u32[mgr+0xC] (the init decrements it), must be what the runner left there. */
static int reinit_check_locked(mgr_state* m, int force)
{
    const uint32_t wid = G32(m->ea + MGR_WID);
    const uint32_t b0 = G32(arr_hdr(m->ea, 0) + ARR_BASE), b1 = G32(arr_hdr(m->ea, 1) + ARR_BASE);
    const uint32_t act = G32(m->ea + MGR_CTRL_SLOT) & 1, ver = G32(m->ea + MGR_CTRL_VER);
    if (wid == m->wid && b0 == m->base[0] && b1 == m->base[1]) {
        if ((s_nodetect && !force) || (act == m->active && ver == m->ver)) return 0;
        /* the game waits for every job of an instance before it destroys it, and a job leaves `running` under
         * this lock: with a job queued or running this is no new instance, and nothing is touched */
        if (m->qh != m->qt || __atomic_load_n(&m->running, __ATOMIC_ACQUIRE)) return 0;
    }
    if (warn_take(W_REINIT))
        fprintf(stderr, "[wws] WARN #%ld %s: manager %08X wid %u -> %u, arrays %08X/%08X -> %08X/%08X, active %u -> %u,"
                " version %08X -> %08X; old instance: queued %u, running %ld, claimed %u/%u, prefix %u/%u\n",
                LD(s_warn_n[W_REINIT]), s_warn_name[W_REINIT],
                m->ea, m->wid, wid, m->base[0], m->base[1], b0, b1, m->active, act, m->ver, ver, m->qt - m->qh,
                m->running, m->s[0].claimed, m->s[1].claimed, m->s[0].k, m->s[1].k);
    if (s_animation_assist) animation_clear_locked(m);
    m->wid = wid;
    m->spurs = G32(m->ea + MGR_SPURS);
    m->base[0] = b0; m->base[1] = b1;
    m->active = act;
    m->ver = ver;
    m->blocked_cell = 0; m->blocked_since = 0;
    for (int s = 0; s < 2; s++) {
        m->s[s].seq = 0x100; m->s[s].claimed = 0; m->s[s].k = 0;
        memset(m->s[s].done, 0, sizeof m->s[s].done);
    }
    return 1;
}

/* ---- PS3_WWS_NATIVE_FAST: targeted wakes ----------------------------------------------------------------------------------
 * A waiter (wait_until, poll_wait) registers what it waits for under m->lock before it reads the event's sequence and tests its condition,
 * and leaves when done. A publisher decides under the same lock, from the words it has just written, whether a registered waiter's
 * condition now holds, or whether it could run the queue's head job; it always bumps the sequence (a waiter about to sleep then does not
 * sleep) and wakes sleepers only when the decision says so. A waiter that registers after a publisher's decision tests its condition after
 * registering and finds the words already written. Several waiters on one manager (want_multi): every wake is a wake of all, as without FAST.
 * The sleep stays bounded (200 us), so a wrong decision costs a delay, never a hang. */
#define WANT_DRAINED 0xFFFFFFFFu
static volatile uint64_t s_wake_sent, s_wake_skipped, s_want_multi, s_wait_timeouts;
static uint32_t words_min(uint32_t mgr, uint32_t s);
static __attribute__((noinline)) void want_register(mgr_state* m, int is_token, uint32_t slot, uint32_t below)
{
    if (!s_fast) return;
    wws_mutex_lock(&m->lock);
    if (m->want_n++) { m->want_multi = 1; __atomic_add_fetch(&s_want_multi, 1, __ATOMIC_RELAXED); }
    m->want_slot = slot & 1;
    m->want_below = is_token ? below : WANT_DRAINED;
    wws_mutex_unlock(&m->lock);
}
static __attribute__((noinline)) void want_release(mgr_state* m)
{
    if (!s_fast) return;
    wws_mutex_lock(&m->lock);
    if (!--m->want_n) m->want_multi = 0;
    wws_mutex_unlock(&m->lock);
}
/* the registered waiter's condition holds now (caller holds m->lock; the words are the ones the waiter reads) */
static int want_met_locked(const mgr_state* m)
{
    if (!m->want_n) return 0;
    if (m->want_multi || m->want_below == WANT_DRAINED) return 1;
    return words_min(m->ea, m->want_slot) >= m->want_below;
}
/* the registered waiter would run the head job of the queue (the test help_one makes) */
static int want_can_help_locked(const mgr_state* m)
{
    if (!m->want_n) return 0;
    if (m->want_multi || s_help >= 2) return 1;
    if (!s_help || m->qh == m->qt) return 0;
    const qjob* head = &m->q[m->qh & (MQ_CAP - 1)];
    return head->slot == m->want_slot && head->index < m->want_below;
}
/* the wake of a claim that queued jobs (caller holds m->lock) */
static __attribute__((noinline)) void claim_wake(mgr_state* m)
{
    if (!s_fast) { wws_event_notify(&m->pub, 1); return; }
    wws_event_bump(&m->pub);
    if (!wws_event_has_sleepers(&m->pub)) return;
    if (want_met_locked(m) || want_can_help_locked(m)) {
        __atomic_add_fetch(&s_wake_sent, 1, __ATOMIC_RELAXED);
        wws_event_wake(&m->pub, 1);
    } else __atomic_add_fetch(&s_wake_skipped, 1, __ATOMIC_RELAXED);
}

/* claim what can be claimed (caller holds m->lock) */
static void claim_locked(mgr_state* m)
{
    reinit_check_locked(m, 0);
    uint32_t pushed = 0;
    for (int guard = 0; guard < 4; guard++) {
        const uint32_t s = m->active;
        slot_check_locked(m, s, 0);
        slot_state* ss = &m->s[s];
        const uint32_t h = arr_hdr(m->ea, s);
        const uint32_t base = G32(h + ARR_BASE);
        const uint32_t widx = G32(h + ARR_WIDX);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        int switched = 0;
        while (ss->claimed < widx) {
            const uint32_t i = ss->claimed;
            if (i >= SLOT_MAX) { fprintf(stderr, "[wws] FATAL: array of %08X longer than %u\n", m->ea, SLOT_MAX); fflush(stderr); abort(); }
            const uint32_t hi = G32(base + 8 * i), lo = G32(base + 8 * i + 4);
            const uint32_t type = hi & 0xFFFF;
            if (type == 0) break;                      /* not visible yet */
            if (type == 2) {                           /* barrier */
                if (G16(lo) != 0) {
                    if (m->blocked_cell != lo) m->blocked_since = wws_ms();
                    m->blocked_cell = lo;
                    break;
                }
                m->blocked_cell = 0; m->blocked_since = 0;
                ss->done[i] = 1; ss->claimed++;
                continue;
            }
            if (type == 4) {                           /* marker: the claim moves to array `lo` */
                ss->done[i] = 1; ss->claimed++;
                publish_marker(m, lo & 1);
                m->active = lo & 1;
                switched = 1;
                break;
            }
            if (type > 4 && warn_take(W_TYPE))
                fprintf(stderr, "[wws] WARN #%ld %s: manager %08X array %u entry %u = %08X:%08X (claimed as type 3)\n",
                        LD(s_warn_n[W_TYPE]), s_warn_name[W_TYPE], m->ea, s, i, hi, lo);
            if (type == 1) {
                qjob j = { s, i, hi, lo, module_of_desc(lo, (hi >> 16) & 511), 0, s_stats ? wws_ns() : 0 };
                __atomic_add_fetch(&m->running, 1, __ATOMIC_ACQ_REL);
                mq_push_locked(m, &j);
                pushed++;
            } else {
                ss->done[i] = 1;                       /* type 3: claimed, nothing else */
            }
            ss->claimed++;
        }
        advance_locked(m, s);
        if (!switched) break;
    }
    ready_add_n(m, pushed);
    if (pushed) claim_wake(m);                         /* a waiter may run them itself */
}
static void claim(mgr_state* m)
{
    wws_mutex_lock(&m->lock);
    claim_locked(m);
    wws_mutex_unlock(&m->lock);
}

/* a dependency cell reached 0 (already stored): barriers waiting on it may pass. The look at blocked_cell is under the
 * manager's lock, as the claim's read of the cell and its setting of blocked_cell are: a claim that read the old value
 * has set blocked_cell before this look gets the lock, and one that comes later reads 0. (A look without the lock could
 * run between the claim's read and its setting of blocked_cell and leave the manager waiting for the next claim.)
 *
 * Who owns the cell's manager is decided under THAT manager's lock (review fp3 MAJOR-1 path A). The wake the policy module would give
 * (the ready count of the cell's workload, and the kick of the SPURS kernel) is for a manager SPURS runs; a watched manager can be taken
 * over by a late takeover at any time, which late_flush decides under the same lock. With the decision read first and the store made
 * later, a takeover in between left SPURS a ready count for a manager the runner now owned (its policy module walks the same entries:
 * jobs run twice). Now the owner is locked, `owned` is read under the lock, and the store is made before it is unlocked: a takeover
 * comes before it (this claims instead) or after it (the quiet test sees the ready count and declines until SPURS has consumed it).
 * A watched manager that is not the cell's but is taken over just now, with a barrier on this cell: the fence below and the one late_flush
 * makes after it sets `owned` order the cell's store (made by the caller before this) against that flag, whichever side comes second sees
 * the other (a Dekker pair): either this look sees `owned` and claims, or the takeover's own claim reads the cell as 0.
 *
 * The lock is the cell's range owner's, but the workload the store wakes is the one the cell names (its byte +2) on the opener's SPURS instance.
 * They are the same manager when the cell belongs to its own workload, and then the lock above is the right one. When they are not (review fp3
 * MINOR-R1: the cell's wid is not the range owner's, or it is another SPURS instance), the manager that runs the woken workload (wake_other) is
 * the one a takeover can race: the range owner's lock says nothing about it. That case is counted and warned about (W_CELLWID), and its store
 * is made by wake_other, after this loop, with no lock held. */
static void wake_other(uint32_t spurs, uint32_t wid, uint32_t count);
static volatile uint64_t s_cell_other, s_cell_other_owned, s_cell_other_held, s_cell_other_done;
static void cell_opened(uint32_t cell, mgr_state* from)
{
    int any = 0, other = 0;
    const uint32_t cwid = G8(cell + 2), count = G8(cell + 3);
    const uint32_t fsp = from ? from->spurs : 0;
    const int waking = count && cwid < 16 && fsp;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const long n = __atomic_load_n(&s_nmgr, __ATOMIC_ACQUIRE);
    for (long i = 0; i < n; i++) {
        mgr_state* m = s_mgr[i];
        const int mine = cell >= m->ea + MGR_CELLS && cell < m->ea + MGR_CELLS + 16;
        const int pre = is_owned(m);                 /* an owned manager stays owned: only the cell's own manager needs the lock to decide */
        if (mine) any = 1;
        if (!mine && !pre) continue;
        wws_mutex_lock(&m->lock);
        const int mo = pre ? 1 : is_owned(m);
        const int same = !mine || !waking || (m->wid == cwid && m->spurs == fsp);   /* the cell wakes its range owner's own workload (read under its lock) */
        if (!same) {
            __atomic_add_fetch(&s_cell_other, 1, __ATOMIC_RELAXED);
            if (__atomic_add_fetch(&s_warn_n[W_CELLWID], 1, __ATOMIC_RELAXED) == 1)
                fprintf(stderr, "[wws] WARN #1 %s: cell %08X of manager %08X (wid %u, SPURS %08X) wakes workload %u of SPURS %08X, not its own; the first one is "
                        "printed, the others are counted (health and late takeover lines). The store goes to the manager that runs that workload.\n",
                        s_warn_name[W_CELLWID], cell, m->ea, m->wid, m->spurs, cwid, fsp);
        }
        if (mo) {
            if (m->blocked_cell == cell) claim_locked(m);
        } else if (mine && waking) {
            if (same) {
                /* the cell belongs to a manager SPURS runs: wake its workload as the policy module did */
                __atomic_store_n(vm_base + fsp + cwid, (uint8_t)count, __ATOMIC_SEQ_CST);
                spurs_kernel_notify(fsp);
            } else other = 1;                        /* a workload that is not this manager's: see wake_other */
        }
        wws_mutex_unlock(&m->lock);
    }
    if (other) wake_other(fsp, cwid, count);
    if (!any) {
        /* no manager the runner knows has this cell: nothing it could take over, the wake is as it always was */
        if (count && cwid < 16 && from && from->spurs) {
            __atomic_store_n(vm_base + from->spurs + cwid, (uint8_t)count, __ATOMIC_SEQ_CST);
            spurs_kernel_notify(from->spurs);
        }
        if (warn_take(W_CELL))
            fprintf(stderr, "[wws] WARN #%ld %s: cell %08X reached 0 (wid byte %02X, wake %02X); from manager %08X\n",
                    LD(s_warn_n[W_CELL]), s_warn_name[W_CELL], cell, G8(cell + 2), G8(cell + 3), from ? from->ea : 0);
    }
}

/* The ready-count wake of a cell that names a workload other than its range owner's (review fp3 MINOR-R1). The managers that run workload
 * `wid` of SPURS instance `spurs` are looked for with each one's lock held in turn (never two at once: no lock order to get wrong), and
 *  - an owned one: the store is not made. The runner runs that workload's entries; a ready count would start SPURS's policy module on
 *    them as well (counted: s_cell_other_owned);
 *  - a watched one that is not owned: its pass counter `passing` is raised under ITS lock, as late_flush does for a flush it passes to SPURS.
 *    A takeover needs `passing` 0 (late_quiet), so from here until the store is made the manager cannot be taken over; after the store it
 *    sees the ready count (or SPURS's contention) and declines. Either the takeover came first and the check above saw `owned`, or it is
 *    held back until the store is made: the store never lands after a takeover.
 * The raise is lowered when the store and the kernel kick are done. Called with no lock held. */
static void wake_other(uint32_t spurs, uint32_t wid, uint32_t count)
{
    uint8_t held[MAX_MGRS];
    int skip = 0;
    const long n = __atomic_load_n(&s_nmgr, __ATOMIC_ACQUIRE);
    for (long i = 0; i < n; i++) {
        mgr_state* m = s_mgr[i];
        held[i] = 0;
        wws_mutex_lock(&m->lock);
        if (m->spurs == spurs && m->wid == wid) {
            if (is_owned(m)) skip = 1;
            else {
                __atomic_add_fetch(&m->passing, 1, __ATOMIC_ACQ_REL);
                __atomic_add_fetch(&s_cell_other_held, 1, __ATOMIC_RELAXED);
                held[i] = 1;
            }
        }
        wws_mutex_unlock(&m->lock);
    }
    if (skip) __atomic_add_fetch(&s_cell_other_owned, 1, __ATOMIC_RELAXED);
    else {
        __atomic_store_n(vm_base + spurs + wid, (uint8_t)count, __ATOMIC_SEQ_CST);
        spurs_kernel_notify(spurs);
    }
    for (long i = 0; i < n; i++)
        if (held[i]) __atomic_sub_fetch(&s_mgr[i]->passing, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&s_cell_other_done, 1, __ATOMIC_RELEASE);
}

/* ---- race watch (PS3_WWS_NATIVE_WATCH=1, default off; fp3d, console runs 142-150: the whole console froze with two or more executors) ------
 * The freeze needs parallel owned jobs (run 151 with one pool thread and no helpers passed) and the cause is not proven. This watch costs a short
 * spin lock and a walk of at most 32 entries per job start, and only when it is on. Each job that starts is entered in a table of the jobs that are
 * running now (all executors: pool threads and helping waiters). At the start of a job:
 *   dup   the same manager, array and entry is running on another executor already (a job run twice at once)
 *   same  another running job has the same descriptor and module (the same job body twice at once)
 *   bar   a barrier entry of the same array below this job still has a non-zero cell: the job started although the claim order says the
 *         barrier had passed (a cell raised again, or a lost update, or a claim that skipped a barrier)
 * and counters: starts, the most jobs running at once, 204 jobs that started while another 204 ran (the command-block ring has several writers
 * then) or while any other job ran. The first hits are kept as text; wws_hb_state hands them to the heartbeat thread, which writes and fsyncs
 * them in hb.log (the same line as the pool state), at most two per line, each once. */
#define WATCH_EX 16
#define WATCH_MSG 6
typedef struct { uint32_t ea, slot, index, lo, module, used; } watch_ex;
static watch_ex s_wex[WATCH_EX];
static uint64_t s_w_starts, s_w_hits, s_w_dup, s_w_same, s_w_bar, s_w_max, s_w_204x204, s_w_204xoth;
static uint32_t s_w_msg_n, s_w_msg_rep;
static char s_w_msg[WATCH_MSG][120];
static uint8_t s_w_msg_ok[WATCH_MSG];
static void watch_hit(uint64_t* counter, const char* tag, const mgr_state* m, const qjob* q, uint32_t other, uint32_t val)
{
    __atomic_add_fetch(&s_w_hits, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
    const uint32_t n = __atomic_fetch_add(&s_w_msg_n, 1, __ATOMIC_RELAXED);
    if (n >= WATCH_MSG) return;
    snprintf(s_w_msg[n], sizeof s_w_msg[n], "%s m=%08X s%u i%u mod%u lo=%08X other=%u val=%X", tag, m->ea, q->slot, q->index, q->module, q->lo, other, val);
    __atomic_store_n(&s_w_msg_ok[n], 1, __ATOMIC_RELEASE);
    if (n < 4) fprintf(stderr, "[wws] WATCH hit #%u: %s\n", n + 1, s_w_msg[n]);
}
/* a condition a job module reports (job204_native.c publish: ring clamp, block that jumps to itself); counted as hits, the first ones kept as text */
static uint64_t s_w_ext;
void wws_watch_note(const char* tag, uint32_t a, uint32_t b)
{
    if (!LD(s_watch)) return;
    __atomic_add_fetch(&s_w_hits, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_w_ext, 1, __ATOMIC_RELAXED);
    const uint32_t n = __atomic_fetch_add(&s_w_msg_n, 1, __ATOMIC_RELAXED);
    if (n >= WATCH_MSG) return;
    snprintf(s_w_msg[n], sizeof s_w_msg[n], "%s a=%08X b=%08X", tag, a, b);
    __atomic_store_n(&s_w_msg_ok[n], 1, __ATOMIC_RELEASE);
    if (n < 4) fprintf(stderr, "[wws] WATCH hit #%u: %s\n", n + 1, s_w_msg[n]);
}
/* (coordinator, hz-0.171) a real mutex, not a spin lock: on Horizon a waiter of higher priority (MAIN 58) spinning on the core where a pool
 * thread (59) holds the lock never lets it run again, and that hang would look like the freeze this watch is for */
static wws_mutex s_wex_mutex = WWS_MUTEX_INIT;
static void watch_lock(void) { wws_mutex_lock(&s_wex_mutex); }
static void watch_unlock(void) { wws_mutex_unlock(&s_wex_mutex); }
static int watch_begin(const mgr_state* m, const qjob* q, uint32_t base)
{
    int me = -1, live = 0, dup = 0, same = 0, n204 = 0, noth = 0;
    uint32_t other = 0;
    watch_lock();
    for (int i = 0; i < WATCH_EX; i++) {
        const watch_ex* e = &s_wex[i];
        if (!e->used) { if (me < 0) me = i; continue; }
        live++;
        if (e->module == 204) n204++; else noth++;
        if (e->ea == m->ea && e->slot == q->slot && e->index == q->index) { dup = 1; other = e->module; }
        else if (e->lo == q->lo && e->module == (uint32_t)q->module) { same = 1; other = e->index; }
    }
    if (me >= 0) { s_wex[me] = (watch_ex){ m->ea, q->slot, q->index, q->lo, q->module, 1 }; }
    watch_unlock();
    __atomic_add_fetch(&s_w_starts, 1, __ATOMIC_RELAXED);
    if ((uint64_t)(live + 1) > LD(s_w_max)) __atomic_store_n(&s_w_max, (uint64_t)(live + 1), __ATOMIC_RELAXED);
    if (q->module == 204) { if (n204) __atomic_add_fetch(&s_w_204x204, 1, __ATOMIC_RELAXED); if (noth) __atomic_add_fetch(&s_w_204xoth, 1, __ATOMIC_RELAXED); }
    else if (n204) __atomic_add_fetch(&s_w_204xoth, 1, __ATOMIC_RELAXED);
    if (dup) watch_hit(&s_w_dup, "dup", m, q, other, 0);
    if (same) watch_hit(&s_w_same, "same", m, q, other, 0);
    for (uint32_t b = q->index, k = 0; b > 0 && k < 32; k++) {
        b--;
        const uint32_t hi = G32(base + 8 * b), lo = G32(base + 8 * b + 4);
        if ((hi & 0xFFFF) == 2 && G16(lo) != 0) { watch_hit(&s_w_bar, "bar", m, q, b, (uint32_t)G16(lo)); break; }
    }
    return me;
}
static void watch_end(int me)
{
    if (me < 0) return;
    watch_lock();
    s_wex[me].used = 0;
    watch_unlock();
}

/* ---- PS3_WWS_NATIVE_RESIDENT: a thread's workers, one per job module ------------------------------------------------------- */
typedef struct resident_slot { int module; uint64_t last_use; wws_worker* worker; } resident_slot;
typedef struct resident_table { resident_slot slot[RESIDENT_MAX]; uint32_t used; uint64_t clock; } resident_table;
static volatile uint64_t s_resident_misses, s_resident_evictions;
static __thread resident_table t_resident;   /* of a pool thread, or of a game thread that helps */
/* The worker of this thread that runs a job of `module`. Off: `home`, the thread's one worker, as before. On: the table's worker of that
 * module; a module the thread has no worker for takes a new one while fewer than k exist (the first is `home`), else the least recently
 * used worker is rebound to it (its local store still holds the old module's code: the staging loads the new one, as it always did). A
 * table, and every worker in it, belongs to one thread: no worker is ever run by two threads. */
static __attribute__((noinline)) wws_worker* worker_for(resident_table* t, wws_worker* home, int module, uint32_t own_spu)
{
    if (!s_resident) return home;
    resident_slot* least_recent = NULL;
    for (uint32_t i = 0; i < t->used; i++) {
        resident_slot* r = &t->slot[i];
        if (r->module == module) { r->last_use = ++t->clock; return r->worker; }
        if (!least_recent || r->last_use < least_recent->last_use) least_recent = r;
    }
    __atomic_add_fetch(&s_resident_misses, 1, __ATOMIC_RELAXED);
    if (t->used < (uint32_t)s_resident) {
        resident_slot* r = &t->slot[t->used++];
        r->worker = t->used == 1 ? home : wws_worker_create(own_spu);
        r->module = module;
        r->last_use = ++t->clock;
        return r->worker;
    }
    __atomic_add_fetch(&s_resident_evictions, 1, __ATOMIC_RELAXED);
    least_recent->module = module;
    least_recent->last_use = ++t->clock;
    return least_recent->worker;
}

/* ---- PS3_WWS_NATIVE_FAST: the completion of a job ---------------------------------------------------------------------------
 * A job without dependency cells does its done flag, finished prefix, running count, claim and, on a sticky pool thread, the pop of the
 * manager's next job in one hold of the manager's lock, in the order the three holds had; the wake follows the unlock. Jobs with cells
 * keep the three holds (the cells must be decremented between the publish and the claim, and cell_opened takes other managers' locks). */
static __thread int t_pop_next;          /* this thread is a sticky pool thread: its completions pop the manager's next job */
static __thread int t_next_valid;
static __thread qjob t_next;
static __thread int t_animation_worker;
/* Only the collision volunteer can arm this check. Consume it before the
 * next pool iteration, including the path that completes dependency cells. */
enum collision_finish { FINISH_OFF, FINISH_WATCH, FINISH_READY };
static __thread enum collision_finish t_collision_finish;
static uint64_t s_finish_ready, s_finish_taken;
static volatile uint64_t s_fast_deps;    /* completions of jobs with cells while FAST is on (the rest are the merged ones) */
static __attribute__((noinline)) void pool_thread_init(void) { t_pop_next = s_fast && s_sticky; hz_occl_thread_may_build(); }
static __attribute__((noinline)) void job_done(mgr_state* m, const qjob* q, uint32_t n_deps)
{
    if (!s_fast || n_deps) {
        if (s_fast) __atomic_add_fetch(&s_fast_deps, 1, __ATOMIC_RELAXED);
        wws_mutex_lock(&m->lock);
        m->s[q->slot].done[q->index] = 1;
        advance_locked(m, q->slot);
        __atomic_sub_fetch(&m->running, 1, __ATOMIC_ACQ_REL);   /* under the lock: "queue empty and running 0" there
                                                                   means no job of this manager is anywhere */
        wws_mutex_unlock(&m->lock);
        wws_event_notify(&m->pub, 1);                           /* the words moved: a sleeping waiter looks again */
        return;
    }
    wws_mutex_lock(&m->lock);
    m->s[q->slot].done[q->index] = 1;
    advance_locked(m, q->slot);
    __atomic_sub_fetch(&m->running, 1, __ATOMIC_ACQ_REL);
    claim_locked(m);
    /* A producer may have queued animation while this Edge job ran.
     * Decide before claiming another job. An existing preclaim is final. */
    const int check_animation=t_animation_worker && q->module==EDGE_TURN_MODULE &&
        __atomic_load_n(&s_animation_hint,__ATOMIC_RELAXED);
    /* Backlog can arrive during an expensive Edge job. Defer the next
     * preclaim only for an unrequested Edge head, never mixed work. The
     * target hint has no ownership and must be rechecked under its lock. */
    if (t_collision_finish==FINISH_WATCH && !m->want_n && m->qh!=m->qt &&
        m->q[m->qh & (MQ_CAP-1)].module==EDGE_TURN_MODULE &&
        __atomic_load_n(&s_collision_hint,__ATOMIC_RELAXED))
        t_collision_finish=FINISH_READY;
    t_next_valid = t_pop_next && !check_animation && t_collision_finish!=FINISH_READY &&
                   mq_pop_locked(m, &t_next);
    const int met = want_met_locked(m);
    wws_mutex_unlock(&m->lock);
    wws_event_bump(&m->pub);
    if (!wws_event_has_sleepers(&m->pub)) return;
    if (met) { __atomic_add_fetch(&s_wake_sent, 1, __ATOMIC_RELAXED); wws_event_wake(&m->pub, 1); }
    else __atomic_add_fetch(&s_wake_skipped, 1, __ATOMIC_RELAXED);
}
/* the claim after a job's cells (with FAST the completion of a job without cells has made it) */
static __attribute__((noinline)) void job_claim(mgr_state* m, uint32_t n_deps)
{
    if (s_fast && !n_deps) return;
    claim(m);
}
/* the next job of the manager this pool thread just ran: the one its completion popped, else the head of the queue */
static __attribute__((noinline)) int sticky_pop(mgr_state* last, qjob* q)
{
    if (t_next_valid) { *q = t_next; t_next_valid = 0; return 1; }
    wws_mutex_lock(&last->lock);
    const int got = mq_pop_locked(last, q);
    wws_mutex_unlock(&last->lock);
    return got;
}

/* ---- running a job ----------------------------------------------------------------------------- */
#define POOL_MAX 8
static volatile uint32_t s_pool_state[POOL_MAX];
static volatile uint64_t s_pool_since[POOL_MAX];
#include "wws_service.inc"

static inline void report_job_service(uint64_t now)
{
    service_report(now);
    if (LD(s_finish_ready))
        fprintf(stderr,"[wws-finish] tick_ns=%llu ready=%llu taken=%llu\n",
            (unsigned long long)now, (unsigned long long)LD(s_finish_ready),
            (unsigned long long)LD(s_finish_taken));
    if (!s_animation_queue) return;
#define ANIM_TOTAL(field) (unsigned long long)LD(s_anim_stats.field)
    fprintf(stderr,"[wws-anim-queue] tick_ns=%llu published=%llu mixed=%llu short=%llu different=%llu boundary=%llu eligible=%llu "
        "edges=%llu preclaimed=%llu empty=%llu same=%llu peer=%llu solo=%llu edge_busy=%llu demand=%llu "
        "changed=%llu target_busy=%llu stale=%llu taken=%llu idle_origin=%llu\n",
        (unsigned long long)now,ANIM_TOTAL(published),ANIM_TOTAL(mixed),ANIM_TOTAL(short_queue),
        ANIM_TOTAL(different_module),ANIM_TOTAL(token_boundary),ANIM_TOTAL(old_eligible),ANIM_TOTAL(edges),
        ANIM_TOTAL(preclaimed),ANIM_TOTAL(empty),ANIM_TOTAL(same),ANIM_TOTAL(peer),ANIM_TOTAL(solo),
        ANIM_TOTAL(edge_busy),ANIM_TOTAL(demand),ANIM_TOTAL(changed),ANIM_TOTAL(target_busy),
        ANIM_TOTAL(stale),ANIM_TOTAL(taken),ANIM_TOTAL(idle_origin));
#undef ANIM_TOTAL
}

/* Edge jobs occupy a worker much longer than ordinary queue entries. When
 * all peers are serving other modules, let the existing collision volunteer
 * check the backlog after one Edge job. A hint alone never owns a job. */
static int edge_turn_enabled(void)
{
    const char *setting=getenv("PS3_WWS_220_EDGE_TURN");
    return s_threads>=EDGE_TURN_MIN_THREADS && setting && setting[0]=='1' && !setting[1];
}

static int collision_peer_running(void)
{
    for (int w=1;w<s_threads && w<POOL_MAX;++w)
        if (LD(s_pool_state[w])==COLLISION_MODULE+1u) return 1;
    return 0;
}

static inline void animation_turn_configure(int reuse,int help)
{
    const char *flag=getenv("PS3_WWS_218_EDGE_TURN");
    s_animation_assist=s_threads>=EDGE_TURN_MIN_THREADS && s_fast && s_sticky &&
        reuse && help==1 && flag && flag[0]=='1' && !flag[1];
    const char *queue=getenv("PS3_WWS_218_QUEUE_TURN");
    s_animation_queue=s_animation_assist && queue && queue[0]=='1' && !queue[1];
}

static mgr_state *animation_reject(uint64_t *reason)
{
    animation_count(reason);
    return NULL;
}

/* A registered waiter may need a different array or an already claimed
 * prefix. Preserve the head it actually needs and all ambiguous waits. */
static int animation_may_yield_locked(const mgr_state *last)
{
    if (last->qh==last->qt) {
        if (last->want_n) animation_count(&s_anim_stats.demand);
        return s_animation_queue && !last->want_n;
    }
    const qjob *head=&last->q[last->qh & (MQ_CAP-1)];
    if (head->module!=EDGE_TURN_MODULE) {
        animation_count(&s_anim_stats.changed);
        return 0;
    }
    if (last->want_n && (!s_animation_queue || last->want_multi ||
        (head->slot==last->want_slot && head->index<last->want_below))) {
        animation_count(&s_anim_stats.demand);
        return 0;
    }
    return 1;
}

/* Peer states are scheduling hints only. Never hold both managers' locks. */
static mgr_state *animation_pop(mgr_state *last,qjob *q)
{
    mgr_state *m=__atomic_load_n(&s_animation_hint,__ATOMIC_ACQUIRE);
    if (!m || !last) return animation_reject(&s_anim_stats.empty);
    if (m==last) return animation_reject(&s_anim_stats.same);
    int edge_peer=0;
    for (int i=0;i<s_threads && i<POOL_MAX;++i) {
        if (i==ANIMATION_WORKER) continue;
        unsigned state=LD(s_pool_state[i]);
        if (state==ANIMATION_MODULE+1u) return animation_reject(&s_anim_stats.peer);
        if (state==EDGE_TURN_MODULE+1u) edge_peer=1;
    }
    if (!edge_peer) return animation_reject(&s_anim_stats.solo);
    if (!wws_mutex_trylock(&last->lock)) return animation_reject(&s_anim_stats.edge_busy);
    const int origin_empty=last->qh==last->qt;
    const int may_yield=animation_may_yield_locked(last);
    wws_mutex_unlock(&last->lock);
    if (!may_yield) return NULL;
    if (!wws_mutex_trylock(&m->lock)) return animation_reject(&s_anim_stats.target_busy);
    const int eligible=s_animation_queue ?
        m->qh!=m->qt && m->q[m->qh & (MQ_CAP-1)].module==ANIMATION_MODULE :
        animation_pending_locked(m);
    const int got=__atomic_load_n(&s_animation_hint,__ATOMIC_RELAXED)==m && eligible && mq_pop_locked(m,q);
    wws_mutex_unlock(&m->lock);
    animation_count(got ? &s_anim_stats.taken : &s_anim_stats.stale);
    if (got && origin_empty) animation_count(&s_anim_stats.idle_origin);
    return got ? m : NULL;
}

static void run_one(wws_worker* w, uint32_t own_spu, mgr_state* m, const qjob* q, enum service_path path)
{
    const uint32_t base = G32(arr_hdr(m->ea, q->slot) + ARR_BASE);
    const uint32_t pair = base + 8 * (q->index ^ 1);
    wws_job j = { m->ea, q->slot, q->index, q->hi, q->lo, G32(pair), G32(pair + 4), m->wid, m->spurs };
    uint32_t tok = 0xFF;
    if (q->module == 223) { tok = token_take(); wws_worker_set_spu_num(w, tok); }
    else wws_worker_set_spu_num(w, own_spu);
    const uint64_t t0 = s_stats ? wws_ns() : 0;
    if (s_stats && q->t_push) {
        const uint64_t l = t0 - q->t_push;
        __atomic_add_fetch(&s_lat_ns, l, __ATOMIC_RELAXED); __atomic_add_fetch(&s_lat_n, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&s_lat_b[l < 20000 ? 0 : l < 100000 ? 1 : l < 1000000 ? 2 : 3], 1, __ATOMIC_RELAXED);
    }
    wws_result r;
    if (s_service_trace && q->module==COLLISION_MODULE && path==HELPER_PATH) collision_workers();
    const int wex = s_watch ? watch_begin(m, q, base) : -1;
#if defined(__SWITCH__)
    if (q->pose_event) hz_link_begin(q->pose_event,q->index);
    if (q->module == 204) wws_native_run_204(w, &j, &r);
    else
#endif
    wws_native_run(w, &j, &r);
#ifdef __SWITCH__
    if (q->pose_event) hz_link_end();
#endif
    if (wex >= 0) watch_end(wex);
    if (tok != 0xFF) token_give(tok);
    const uint64_t d = s_stats ? wws_ns() - t0 : 0;
    if (s_service_trace && (q->module==218 || q->module==220) && q->t_push && t0>=q->t_push)
        service_note(q->module,path,d,t0-q->t_push);
#ifdef __SWITCH__
    if (hz_flow_enabled && q->module == 218) hz_flow_job(1);
    if (hz_bertrand_enabled && (q->module == 218 || q->module == 220)) {
        const int timed = s_stats && q->t_push && t0 >= q->t_push;
        hz_bertrand_job_done(q->module, d, timed ? t0 - q->t_push : 0, timed);
    }
#endif
    if (s_stats) {
        __atomic_add_fetch(&s_busy_ns, d, __ATOMIC_RELAXED);
        __atomic_add_fetch(&s_mod_ns[r.module & 255], d, __ATOMIC_RELAXED);
    }
    if (!r.ok) {
        fprintf(stderr, "[wws] FATAL: job %08X:%u #%u (desc %08X, module %d) not run: %s "
                "(an owned manager cannot go back to SPURS: start without PS3_WWS_NATIVE)\n",
                m->ea, q->slot, q->index, q->lo, r.module, r.why ? r.why : "?");
        fflush(stderr);
        abort();
    }
    __atomic_add_fetch(&s_mod_jobs[r.module & 255], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_jobs_total, 1, __ATOMIC_RELAXED);
    /* completion: the prefix, then the dependency cells (the policy module's order), then the next
     * claim: a policy module that finishes a job claims the next entry, flushed or not (221's kick has
     * no flush of its own) */
    job_done(m, q, r.n_deps);               /* done flag, prefix, running count, wake (PS3_WWS_NATIVE_FAST: and the claim, for a job without cells) */
    for (uint32_t d = 0; d < r.n_deps; d++) {
        const uint32_t was = wws_cell_dec(r.dep_ea[d]);
        PS3_JOBWAIT_HOOK(r.dep_ea[d] & ~127u, 128);
        if (was == 1) cell_opened(r.dep_ea[d], m);
    }
    job_claim(m, r.n_deps);
}

static void sweep_owned(void);

/* hz-0.169 flight recorder (hz_tls.c hz_hb_main reads this through wws_hb_state): what each pool thread is doing right now.
 * 0 = looking for a job or asleep, n = running a job of module n-1; since = wws_ns() of the last change. Two relaxed stores a job. */

/* the time the heartbeat is given when a job ends: the clock, or with PS3_WWS_NATIVE_FAST the time it already holds (the job's start) */
static __attribute__((noinline)) uint64_t pool_since_after_job(uint32_t idx)
{
    return s_fast ? __atomic_load_n(&s_pool_since[idx], __ATOMIC_RELAXED) : wws_ns();
}

/* As for sticky_pop, the queued ticket can go stale. Ready reuse already
 * tracks unconsumed tickets. No ring lock or second manager lock is held. */
static mgr_state *collision_pop(mgr_state *last, qjob *q)
{
    mgr_state *m=__atomic_load_n(&s_collision_hint,__ATOMIC_ACQUIRE);
    if (!m || m==last) return NULL;
    wws_mutex_lock(&m->lock);
    const int got=m->qt!=m->qh && collision_ready(m->q[m->qh & (MQ_CAP-1)].module,m->qt-m->qh)
                  && mq_pop_locked(m,q);
    wws_mutex_unlock(&m->lock);
    return got ? m : NULL;
}

static void* pool_main(void* arg)
{
    const uint32_t idx = (uint32_t)(uintptr_t)arg;
    ps3_host_place_self(PS3_PLACE_SPU);
    pool_thread_init();
    wws_worker* w = wws_worker_create(idx % 6);
    mgr_state* last = NULL;
    collision_turn turn={0};
    const int volunteer=s_collision_assist && idx==0;
    const int edge_turn=volunteer && edge_turn_enabled();
    const char *finish_flag=edge_turn ? getenv("PS3_WWS_220_FINISH") : NULL;
    const int finish_enabled=finish_flag && finish_flag[0]=='1' && !finish_flag[1];
    if (finish_enabled) fprintf(stderr,"[wws-finish] enabled worker=%u\n",idx);
    const int animation_worker=s_animation_assist && idx==ANIMATION_WORKER;
    t_animation_worker=animation_worker && s_animation_queue;
    unsigned animation_left=0, animation_bursts=0;
    if (animation_worker)
        fprintf(stderr,"[wws-anim-turn] enabled worker=%u cap=%u\n",idx,(unsigned)ANIMATION_BURST);
    if (t_animation_worker)
        fprintf(stderr,"[wws-anim-queue] enabled worker=%u cap=%u\n",idx,(unsigned)ANIMATION_BURST);
    int check_after_edge=0;
    unsigned early_bursts=0;
    const int sweeper = idx == 0 && s_sweep_ms > 0;
    for (;;) {
        /* PS3_WWS_NATIVE_STICKY (default on): the next job of the manager this thread just ran first -- a manager is
         * one module, so its code stays in this worker's local store (the module's shareable reuse); its ticket goes
         * stale and the thread that pops it moves on. Fan-out is the tickets'. */
        mgr_state* m = NULL;
        qjob q;
        int report_animation=0, report_burst=0;
        const int late=t_collision_finish==FINISH_READY;
        t_collision_finish=FINISH_OFF;
        if (animation_left && t_next_valid) animation_count(&s_anim_stats.preclaimed);
        if (animation_left && !t_next_valid) {
            m=animation_pop(last,&q);
            if (!m) animation_left=0;
            else if (animation_left==ANIMATION_BURST)
                report_animation=++animation_bursts==1 || !(animation_bursts%EDGE_TURN_REPORT_INTERVAL);
        } else if (collision_due(&turn,volunteer,idx,t_next_valid)) m=collision_pop(last,&q);
        else if ((check_after_edge || late) && !t_next_valid && !collision_peer_running()) {
            m=collision_pop(last,&q);
            if (m) {
                turn.ordinary=ORDINARY_QUOTA;
                report_burst=++early_bursts==1 || !(early_bursts%EDGE_TURN_REPORT_INTERVAL);
            }
        }
        if (late) {
            __atomic_add_fetch(&s_finish_ready,1,__ATOMIC_RELAXED);
            if (m) __atomic_add_fetch(&s_finish_taken,1,__ATOMIC_RELAXED);
        }
        check_after_edge=0;
        const int redirected=m!=NULL;
        int got=redirected;
        if (!got && last && s_sticky) {
            got = sticky_pop(last, &q);
            if (got) m = last;
        }
        if (!got) {
            m = ready_pop(sweeper);
            if (!m) { sweep_owned(); continue; }
            wws_mutex_lock(&m->lock);
            got = mq_pop_locked(m, &q);
            wws_mutex_unlock(&m->lock);
        }
        if (got) {
            if (idx < POOL_MAX) {
                __atomic_store_n(&s_pool_since[idx], wws_ns(), __ATOMIC_RELAXED);
                __atomic_store_n(&s_pool_state[idx], 1u + (uint32_t)q.module, __ATOMIC_RELAXED);
            }
            if (volunteer) {
                collision_account(&turn,redirected);
                /* A preclaim belongs to 'last'. Never preclaim from a
                 * redirected queue or abandon a job taken before a hint. */
                const int full_turn=turn.ordinary>=ORDINARY_QUOTA;
                const int edge_candidate=edge_turn && q.module==EDGE_TURN_MODULE && !full_turn;
                const int backlog=(full_turn || edge_candidate) &&
                    __atomic_load_n(&s_collision_hint,__ATOMIC_RELAXED);
                check_after_edge=edge_candidate && backlog;
                if (finish_enabled && edge_candidate && !backlog)
                    t_collision_finish=FINISH_WATCH;
                t_pop_next=!redirected && !backlog;
            } else if (animation_worker) {
                if (redirected) --animation_left;
                else animation_left=q.module==EDGE_TURN_MODULE &&
                    (t_animation_worker || __atomic_load_n(&s_animation_hint,__ATOMIC_RELAXED)) ? ANIMATION_BURST : 0;
                if (!redirected && animation_left) animation_count(&s_anim_stats.edges);
                /* A redirected job must never preclaim. A fresh quota
                 * requires running another ordinary Edge job first. */
                t_pop_next=!redirected && (t_animation_worker || !animation_left);
            }
            run_one(worker_for(&t_resident, w, q.module, idx % 6), idx % 6, m, &q,
                    redirected ? REDIRECT_PATH : POOL_PATH);
            if (!redirected) last=m;
            if (idx < POOL_MAX) {
                __atomic_store_n(&s_pool_since[idx], pool_since_after_job(idx), __ATOMIC_RELAXED);
                __atomic_store_n(&s_pool_state[idx], 0, __ATOMIC_RELAXED);
            }
            if (report_burst)
                fprintf(stderr,"[wws-edge-turn] early collision bursts=%u\n",early_bursts);
            if (report_animation)
                fprintf(stderr,"[wws-anim-turn] bursts=%u\n",animation_bursts);
        }
    }
    return NULL;
}

/* ---- helping: a thread that waits for a manager runs its queued jobs ------------------------------- */
static __thread wws_worker* t_helper;
/* The waiter runs the manager's oldest queued job only if it needs it: a job of the array it waits on,
 * below the index it waits for (PS3_WWS_NATIVE_HELP=1). Any other job would only delay it: a pool thread
 * runs it. The queue is in claim order, so its head is the lowest such index. The look at the queue is without the
 * lock first (head and tail only change under it; a stale look skips one turn or takes the lock for nothing, and the
 * locked test below still decides). */
static int help_one(mgr_state* m, uint32_t slot, uint32_t below)
{
    if (!s_help) return 0;
    const int any = s_help >= 2;
    {
        const uint32_t qh = __atomic_load_n(&m->qh, __ATOMIC_ACQUIRE), qt = __atomic_load_n(&m->qt, __ATOMIC_ACQUIRE);
        if (qh == qt) return 0;
        if (!any) {
            const qjob* h = &m->q[qh & (MQ_CAP - 1)];
            if (__atomic_load_n(&h->slot, __ATOMIC_RELAXED) != slot || __atomic_load_n(&h->index, __ATOMIC_RELAXED) >= below) return 0;
        }
    }
    qjob q;
    int got = 0;
    wws_mutex_lock(&m->lock);
    if (m->qh != m->qt) {
        const qjob* h = &m->q[m->qh & (MQ_CAP - 1)];
        if (any || (h->slot == slot && h->index < below)) got = mq_pop_locked(m, &q);
        if (got && s_animation_assist && q.module==ANIMATION_MODULE)
            animation_request_locked(m,slot,below);
    }
    wws_mutex_unlock(&m->lock);
    if (!got) return 0;
    if (!t_helper) t_helper = wws_worker_create(5);
    const uint64_t t0 = s_stats ? wws_ns() : 0;
    run_one(worker_for(&t_resident, t_helper, q.module, 5), 5, m, &q, HELPER_PATH);
    if (s_stats) __atomic_add_fetch(&s_help_ns, wws_ns() - t0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_help_jobs, 1, __ATOMIC_RELAXED);
    return 1;
}

/* the words, as 0x54C730 reads them */
static uint32_t words_min(uint32_t mgr, uint32_t s)
{
    const uint32_t q = mgr + MGR_QUAD + 16 * s;
    uint32_t v = G16(q + 2);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    for (uint32_t o = 4; o <= 0xE; o += 2) { const uint32_t x = G16(q + o); if (x < v) v = x; }
    return v;
}
/* array s drained (0x54CE30 with readyCount = contention = 0): the entry at the words' minimum is the end */
static int array_drained(uint32_t mgr, uint32_t s)
{
    const uint32_t base = G32(arr_hdr(mgr, s) + ARR_BASE);
    const uint32_t k = words_min(mgr, s);
    return (G32(base + 8 * k) & 0xFFFF) == 0 && G32(base + 8 * k + 4) == 0;
}

typedef int (*wait_pred)(mgr_state* m, uint32_t a, uint32_t b);
static int pred_token(mgr_state* m, uint32_t s, uint32_t t) { return words_min(m->ea, s) >= t; }
static int pred_drained(mgr_state* m, uint32_t s, uint32_t unused) { (void)unused; return array_drained(m->ea, s); }

/* one line about a manager that is stuck (takes the manager's lock; the caller does not hold it) */
static void mgr_dump(const char* why, mgr_state* m, uint32_t a, uint32_t b, uint64_t ms)
{
    const uint32_t s = a & 1, h = arr_hdr(m->ea, s);
    wws_mutex_lock(&m->lock);
    const slot_state* ss = &m->s[s];
    fprintf(stderr, "[wws] WARN %s: manager %08X (module %d) array %u for %llu ms: wants %s%u, words min %u, claimed %u,"
            " prefix %u, widx %u, seq %02X/%02X, active %u (u32[+8] %u), queued %u, running %ld, barrier cell %08X = %u\n",
            why, m->ea, m->module, s, (unsigned long long)ms, b == 0xFFFFFFFFu ? "drained " : "index ",
            b == 0xFFFFFFFFu ? 0u : b, words_min(m->ea, s), ss->claimed, ss->k, G32(h + ARR_WIDX), ss->seq & 0xFF,
            G8(h + ARR_SEQ), m->active, G32(m->ea + 8), m->qt - m->qh, m->running, m->blocked_cell,
            m->blocked_cell ? G16(m->blocked_cell) : 0);
    wws_mutex_unlock(&m->lock);
}

/* The stall repair (PS3_WWS_NATIVE_HEAL, default on). A wait made no progress for a second. If a job of the
 * manager is queued or running, that is a long job and nothing is done. Otherwise the runner's picture of
 * the manager may be wrong, and the game would wait forever (a frozen picture with the sound still playing):
 * the picture is taken again from guest memory, which is the truth the game's own waits read:
 *   1. the manager checks of the claim, without exceptions (re-created in place; an array reset);
 *   2. a claimed entry that is neither finished nor queued nor running (nothing is, here) is queued again;
 *   3. the claim runs.
 * If none of this changes anything (the claim stands at a barrier whose cell another manager still holds,
 * or at an entry the game has not written yet), nothing is reported and the wait goes on.
 * What keeps the game state exact: nothing is completed by decree. Every entry the game still waits for
 * runs through the same job code as always, and the finished-prefix word is published in order as always;
 * entries below the word the game already reads as finished are never run again. The one case that is not
 * bit-for-bit the normal run is a job that ran without the runner recording it, which would run twice; the
 * runner records a job under the same lock that publishes it, so no known path leads there. */
static int heal(mgr_state* m, const char* where, uint32_t a, uint32_t b, uint64_t ms)
{
    if (!s_heal) return 0;
    int what = 0; uint32_t lost = 0;
    char before[400];
    wws_mutex_lock(&m->lock);
    if (m->qh != m->qt || __atomic_load_n(&m->running, __ATOMIC_ACQUIRE)) { wws_mutex_unlock(&m->lock); return 0; }
    const uint32_t k0 = m->s[0].k, k1 = m->s[1].k, c0 = m->s[0].claimed, c1 = m->s[1].claimed, qt0 = m->qt;
    {   /* the state the stall was in, for the report */
        const uint32_t s = a & 1, h = arr_hdr(m->ea, s);
        snprintf(before, sizeof before, "array %u wants %s%u, words min %u, claimed %u, prefix %u, widx %u, seq %02X/%02X,"
                 " active %u (u32[+8] %u), version %08X (u32[+C] %08X), barrier cell %08X = %u", s,
                 b == 0xFFFFFFFFu ? "drained " : "index ", b == 0xFFFFFFFFu ? 0u : b, words_min(m->ea, s),
                 m->s[s].claimed, m->s[s].k, G32(h + ARR_WIDX), m->s[s].seq & 0xFF, G8(h + ARR_SEQ), m->active,
                 G32(m->ea + MGR_CTRL_SLOT), m->ver, G32(m->ea + MGR_CTRL_VER), m->blocked_cell,
                 m->blocked_cell ? G16(m->blocked_cell) : 0);
    }
    if (reinit_check_locked(m, 1)) what |= 1;
    if (slot_check_locked(m, m->active, 1)) what |= 2;
    for (uint32_t s = 0; s < 2; s++) {
        slot_state* ss = &m->s[s];
        const uint32_t h = arr_hdr(m->ea, s), base = G32(h + ARR_BASE);
        uint32_t n = 0;
        if (ss->seq != G8(h + ARR_SEQ)) continue;
        for (uint32_t i = ss->k; i < ss->claimed; i++) {
            if (ss->done[i]) continue;
            const uint32_t hi = G32(base + 8 * i), lo = G32(base + 8 * i + 4);
            if ((hi & 0xFFFF) == 1) {
                qjob j = { s, i, hi, lo, module_of_desc(lo, (hi >> 16) & 511), 0, s_stats ? wws_ns() : 0 };
                __atomic_add_fetch(&m->running, 1, __ATOMIC_ACQ_REL);
                mq_push_locked(m, &j);
            } else ss->done[i] = 1;
            n++;
        }
        if (n) advance_locked(m, s);
        lost += n;
    }
    if (lost) { what |= 4; ready_add_n(m, m->qt - qt0); }
    claim_locked(m);
    const int moved = what || m->qt != qt0 || m->s[0].k != k0 || m->s[1].k != k1 || m->s[0].claimed != c0 || m->s[1].claimed != c1;
    const uint32_t queued = m->qt - qt0;
    wws_mutex_unlock(&m->lock);
    if (moved && warn_take(W_HEAL)) {
        fprintf(stderr, "[wws] WARN #%ld %s: manager %08X (module %d): %s made no progress for %llu ms with nothing"
                " queued or running. The manager was read again from the game's memory (%s%s%s%s), %u jobs queued;"
                " the game goes on. Please report this line. Before: %s\n", LD(s_warn_n[W_HEAL]), s_warn_name[W_HEAL],
                m->ea, m->module, where, (unsigned long long)ms,
                (what & 1) ? "re-created in place; " : "", (what & 2) ? "array reset; " : "",
                (what & 4) ? "claimed entries lost; " : "", what ? "" : "entries not claimed; ", queued, before);
        fflush(stderr);
    }
    return moved;
}

/* the waiter's sleep on the manager's publish event. PS3_WWS_NATIVE_FAST also counts the sleeps that lasted as long as the bound (a
 * publish bumps the sequence even when it wakes nobody, so the sequence cannot tell a timeout from a wake). */
#define WAIT_BOUND_NS 200000
#define WAIT_TIMEOUT_MIN_NS (WAIT_BOUND_NS / 10 * 9)
static __attribute__((noinline)) void bounded_sleep(mgr_state* m, uint32_t seen)
{
    if (!s_fast) { wws_event_wait(&m->pub, seen, WAIT_BOUND_NS); return; }
    const uint64_t t0 = wws_ns();
    wws_event_wait(&m->pub, seen, WAIT_BOUND_NS);
    __atomic_add_fetch(&s_wait_timeouts, wws_ns() - t0 >= WAIT_TIMEOUT_MIN_NS, __ATOMIC_RELAXED);
}

/* A wait: until `p` holds. The waiter runs the jobs it waits for itself; when there are none it spins for a moment
 * (PS3_WWS_NATIVE_SPIN) and then sleeps on the manager's publish counter, which every publish bumps. The sleep is
 * bounded (200 us) so the stall repair and the warnings keep their clock. */
static void wait_until(mgr_state* m, wait_pred p, uint32_t a, uint32_t b)
{
    if (p(m, a, b)) return;
    const uint64_t t0 = s_stats ? wws_ns() : 0;
    const uint64_t w0 = wws_ms();
    uint64_t next_warn = 2000, next_heal = 1000;
    const uint32_t below = p == pred_token ? b : 0xFFFFFFFFu;
    claim(m);                                  /* entries kicked but not flushed yet */
    want_register(m, p == pred_token, a, b);   /* PS3_WWS_NATIVE_FAST: before the first look at the sequence and at the words, so a publish is not missed */
    uint64_t spin_t0 = 0;
    for (;;) {
        const uint32_t seen = wws_event_seen(&m->pub);
        if (p(m, a, b)) break;
        if (help_one(m, a, below)) { spin_t0 = 0; continue; }
        if (s_spin_ns) {                        /* a short spin first: most jobs of a frame finish within microseconds */
            if (!spin_t0) spin_t0 = wws_ns();
            if (wws_ns() - spin_t0 < s_spin_ns) { wws_relax(); continue; }
        }
        bounded_sleep(m, seen);
        if (p(m, a, b)) break;
        claim(m);
        const uint64_t waited = wws_ms() - w0;
        if (waited >= next_heal) {              /* nothing moved for a second: is the runner's picture wrong? */
            next_heal = waited + 1000;
            if (heal(m, "a wait", a, below, waited)) { spin_t0 = 0; continue; }
        }
        if (waited >= next_warn) {              /* a stall: say what the manager looks like, once per doubling */
            next_warn *= 2;
            if (warn_take(W_WAIT)) mgr_dump("stalled wait", m, a, below, waited);
        }
    }
    want_release(m);
    if (s_stats) { __atomic_add_fetch(&s_wait_ns, wws_ns() - t0, __ATOMIC_RELAXED); __atomic_add_fetch(&s_waits, 1, __ATOMIC_RELAXED); }
}

/* the token's array: by its sequence byte; -1 = an older generation (done) */
static int token_slot(uint32_t mgr, uint32_t tok)
{
    const uint32_t seq = G8(tok + 1);
    if (G8(mgr + 184) == seq) return 0;
    if (G8(mgr + 212) == seq) return 1;
    return -1;
}

/* ---- the hooks ---------------------------------------------------------------------------------- */
static long s_started;
static void pool_start(void)
{
    if (__atomic_exchange_n(&s_started, 1, __ATOMIC_ACQ_REL)) return;
    int made = 0;
    for (int i = 0; i < s_threads; i++) {
        pthread_attr_t attr;
        pthread_t th;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, (size_t)s_stack_mb << 20);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, pool_main, (void*)(uintptr_t)i) == 0) made++;
        pthread_attr_destroy(&attr);
    }
    fprintf(stderr, "[wws] native job runner: %d of %d pool threads (%d MB stacks, spin %llu us, help %d), managers: %s, waits %s%s\n",
            made, s_threads, s_stack_mb, (unsigned long long)(s_spin_ns / 1000u), s_help, s_all ? "all" : getenv("PS3_WWS_NATIVE"),
            s_wait ? "native" : "the game's", s_check ? ", check mode" : "");
    if (!made) { fprintf(stderr, "[wws] FATAL: no pool thread could be created\n"); fflush(stderr); abort(); }
}

/* hz-0.169 flight recorder: one line about the runner for hz_tls.c's heartbeat thread (hz_hb_main, 4 times a second, its own file).
 * It takes no lock and calls nothing of the runner: relaxed loads of counters, queue ends and the pool states above. A torn read
 * only makes one line odd. Empty when the runner is off. oldest = age of the head job of the longest-waiting owned queue. */
void wws_hb_state(char* buf, size_t n)
{
    if (!buf || n < 2) return;
    buf[0] = 0;
    if (!LD(s_on)) return;
    const uint64_t now = wws_ns();
    uint32_t qsum = 0, qmax = 0;
    long running = 0;
    uint64_t oldest = 0;
    const long nm = __atomic_load_n(&s_nmgr, __ATOMIC_ACQUIRE);
    for (long i = 0; i < nm && i < MAX_MGRS; i++) {
        mgr_state* m = s_mgr[i];
        if (!m || !is_owned(m)) continue;
        const uint32_t qh = __atomic_load_n(&m->qh, __ATOMIC_ACQUIRE), qt = __atomic_load_n(&m->qt, __ATOMIC_ACQUIRE);
        const uint32_t q = qt - qh;
        if (q > MQ_CAP) continue;
        qsum += q;
        if (q > qmax) qmax = q;
        running += __atomic_load_n(&m->running, __ATOMIC_RELAXED);
        if (q) {
            const uint64_t tp = __atomic_load_n(&m->q[qh & (MQ_CAP - 1)].t_push, __ATOMIC_RELAXED);
            if (tp && now > tp && now - tp > oldest) oldest = now - tp;
        }
    }
    int len = snprintf(buf, n, "wws jobs=%llu flushes=%llu waits=%llu rdy=%u q=%u(max %u) running=%ld oldest=%llums pool=",
                       (unsigned long long)LD(s_jobs_total), (unsigned long long)LD(s_flushes), (unsigned long long)LD(s_waits),
                       __atomic_load_n(&s_rt, __ATOMIC_RELAXED) - __atomic_load_n(&s_rh, __ATOMIC_RELAXED), qsum, qmax, running,
                       (unsigned long long)(oldest / 1000000u));
    for (int i = 0; i < s_threads && i < POOL_MAX && len > 0 && (size_t)len + 32 < n; i++) {
        const uint32_t st = __atomic_load_n(&s_pool_state[i], __ATOMIC_RELAXED);
        const uint64_t since = __atomic_load_n(&s_pool_since[i], __ATOMIC_RELAXED);
        len += snprintf(buf + len, n - (size_t)len, "%s%d:%s%u/%llums", i ? "," : "", i, st ? "run" : "idle", st ? st - 1u : 0u,
                        (unsigned long long)(since && now > since ? (now - since) / 1000000u : 0u));
    }
    if (LD(s_watch) && len > 0 && (size_t)len + 80 < n) {          /* race watch: counters every line, each kept hit once (two a line) */
        len += snprintf(buf + len, n - (size_t)len, " watch=%llu/%llu(d%llu,s%llu,b%llu,x%llu) max=%llu 204x204=%llu 204xo=%llu", (unsigned long long)LD(s_w_starts),
                        (unsigned long long)LD(s_w_hits), (unsigned long long)LD(s_w_dup), (unsigned long long)LD(s_w_same), (unsigned long long)LD(s_w_bar),
                        (unsigned long long)LD(s_w_ext),
                        (unsigned long long)LD(s_w_max), (unsigned long long)LD(s_w_204x204), (unsigned long long)LD(s_w_204xoth));
        for (int k = 0; k < 2 && len > 0 && (size_t)len + 140 < n; k++) {
            const uint32_t r = __atomic_load_n(&s_w_msg_rep, __ATOMIC_RELAXED);
            if (r >= WATCH_MSG || !__atomic_load_n(&s_w_msg_ok[r], __ATOMIC_ACQUIRE)) break;
            len += snprintf(buf + len, n - (size_t)len, " HIT[%s]", s_w_msg[r]);
            __atomic_store_n(&s_w_msg_rep, r + 1, __ATOMIC_RELAXED);
        }
    }
}

static mgr_state* owned(uint32_t ea)
{
    mgr_state* m = mgr_find(ea);
    return m && is_owned(m) ? m : NULL;
}

/* the hook that was in a slot before ours (ppu_scan_native.h's), for the managers the runner does not own */
enum { H_FLUSH, H_TOKEN_WAIT, H_ARRAY_WAIT, H_ARENA_WAIT, H_TOKEN_TEST, H_N };
static ppu_hook_fn s_prev[H_N];

/* fp2 review MAJOR-2: with a module list (hot) a job SPURS runs can open a dependency cell of an owned manager, and the policy
 * module's completion walk then stores a ready count for that manager's workload: the SPURS kernel would run the policy module on
 * an owned manager next to this runner (jobs run twice, two writers of the finished words). Nothing prevents that yet. This says so
 * whenever an owned manager's ready count byte (CellSpurs offset wid, as cell_opened stores it) is seen non-zero: at its flushes, its
 * token waits and every stats period. A run whose health lines keep "SPURS ready count on owned 0" never met the case. */
static volatile uint64_t s_ready_owned;
static void ready_owned_check(const mgr_state* m, const char* where)
{
    if (!is_owned(m) || !m->spurs || m->wid >= 16) return;
    const uint32_t rc = __atomic_load_n(vm_base + m->spurs + m->wid, __ATOMIC_RELAXED);
    if (!rc) return;
    const uint64_t k = __atomic_add_fetch(&s_ready_owned, 1, __ATOMIC_RELAXED);
    if (k <= 16 || !(k & (k - 1)))
        fprintf(stderr, "[wws] WARN SPURS ready count %u set for owned manager %08X (wid %u, first job module %d), seen at %s (#%llu): "
                "a job SPURS runs opened one of its cells, so the policy module may run its jobs as well\n",
                rc, m->ea, m->wid, m->module, where, (unsigned long long)k);
}

/* ---- the claim sweep (PS3_WWS_NATIVE_SWEEP_MS; default off) --------------------------------------------------
 * fp2 review MAJOR-1, second fix (defence in depth): a claim never depends on a poll. Pool thread 0 sleeps at most s_sweep_ms
 * when nothing is ticketed and then looks at every owned manager. What only a claim can start: entries the game wrote that were
 * not claimed (u32[array+8] above the claimed count: a kick without a flush), and a barrier whose cell is already 0 (a SPURS-side
 * decrement or any cell write that went no way through cell_opened). Such a state seen at two ticks in a row, unchanged, is claimed
 * and counted ("claimed by the sweep" warning: nothing else claimed it in that time). A state seen once is left alone: the game's
 * flush or a finished job usually claims it within microseconds, and the sweep must not change the runner's order of events.
 * The look is under the manager's lock when it is free at once (a busy manager is being claimed or finished: skipped). The sweep
 * also samples the SPURS ready count of owned managers (MAJOR-2 detector), independently of the main thread's flushes. */
static volatile uint64_t s_sweep_ticks, s_sweep_found;
static void sweep_owned(void)
{
    __atomic_add_fetch(&s_sweep_ticks, 1, __ATOMIC_RELAXED);
    const long n = __atomic_load_n(&s_nmgr, __ATOMIC_ACQUIRE);
    for (long i = 0; i < n; i++) {
        mgr_state* m = s_mgr[i];
        if (!is_owned(m)) continue;
        if (!wws_mutex_trylock(&m->lock)) continue;
        ready_owned_check(m, "sweep");
        const uint32_t act = m->active & 1, widx = G32(arr_hdr(m->ea, act) + ARR_WIDX), claimed = m->s[act].claimed;
        const uint32_t cell = m->blocked_cell;
        const int stopped = cell && G16(cell) != 0;                 /* the claim stands at a barrier that is still closed: nothing to do */
        const int pending = !stopped && (widx > claimed || cell);   /* new entries, or a barrier whose cell is 0 now */
        if (pending && m->sw_seen && m->sw_widx == widx && m->sw_claimed == claimed && m->sw_cell == cell) {
            const uint32_t qt0 = m->qt, c0 = m->s[0].claimed + m->s[1].claimed;
            claim_locked(m);
            const uint32_t started = m->qt - qt0, advanced = m->s[0].claimed + m->s[1].claimed - c0;
            m->sw_seen = 0;
            if (started || advanced) {
                __atomic_add_fetch(&s_sweep_found, 1, __ATOMIC_RELAXED);
                if (warn_take(W_SWEEP))
                    fprintf(stderr, "[wws] WARN #%ld %s: manager %08X (module %d) had %u entries (array %u: write index %u, claimed %u%s)"
                            " waiting for a claim for at least %d ms; the sweep claimed them (%u jobs queued). No flush, token test, wait or"
                            " finished job had claimed them. Please report this line.\n",
                            LD(s_warn_n[W_SWEEP]), s_warn_name[W_SWEEP], m->ea, m->module, widx > claimed ? widx - claimed : 0, act, widx,
                            claimed, cell ? ", barrier cell open" : "", s_sweep_ms, started);
            }
        } else if (pending) {
            m->sw_seen = 1; m->sw_widx = widx; m->sw_claimed = claimed; m->sw_cell = cell;
        } else {
            m->sw_seen = 0;
        }
        wws_mutex_unlock(&m->lock);
    }
}

static inline void pass(int which, ppu_context* ctx, ppu_hook_body body)
{
    if (s_prev[which]) s_prev[which](ctx, body); else ppu_hook_call(ctx, body);
}

static void stats_tick(void);

/* ---- late takeover (PS3_WWS_NATIVE_LATE; console run 136) ----------------------------------------------------------------------
 * With a module list the first job of a manager decided: 00B02F00 began with 219, 00B01D00 with 218, the others with 212 / 221, and the
 * hot jobs (204, 216, 213) came in later flushes of those managers: "hot" owned nothing. Now every flush of a manager SPURS runs
 * (and the runner watches: m->late) looks at the entries written since the last look; when one is a listed module (m->want_mod) the
 * manager is taken over at the first flush at which SPURS is quiet, and never given back.
 *
 * What makes a takeover safe (all under the manager's lock, on the flushing thread, before the flush could tell SPURS anything):
 *  - nothing of the manager is in flight on the SPURS side. The words the game's own waits trust: every finished-prefix word at +2 has
 *    reached the write index the PREVIOUS flush saw (so everything flushed before is finished and published), the six per-SPU words
 *    at +4..+0xE read 0xFFFF in both arrays (a SPU that claimed an entry shows its index there until it has published the prefix:
 *    a job that is running, or finished with the prefix not yet published, makes the minimum of the words fall short of the
 *    entry), and the workload's SPURS bytes read 0: readyCount (CellSpurs + wid), contention (+0x20 + wid: a policy module still
 *    loaded on a SPU counts) and pending contention (+0x30 + wid), and nothing else the kernel starts a workload for is set: the signal
 *    bit (be u16 at CellSpurs +0x70, bit 0x8000 >> wid: SPURS_WKL_SIGNAL1 in spurs_instance.h, read by kselect in spurs_kernel.c) and the
 *    workload flag (byte +0x77 = wid with the be u32 at +0x6C = 0, the same function). Those are the conditions of the game's "array
 *    drained" (0x54CE30) plus the kernel's other start conditions;
 *  - no pass is in flight (review fp3 MAJOR-1 path B). A flush this runner did not take over is passed to the game's own
 *    cellSpursReadyCountStore, which runs OUTSIDE the lock. m->passing counts those: it is raised under the lock by the late_flush that
 *    declined and lowered after the pass returned, and a takeover needs it 0. So a ready count the game's function stores can never come
 *    after a takeover: it is either already stored when the takeover looks (ready count, or the SPURS words the kernel then moves) or the
 *    takeover waits for the next flush;
 *  - the flush that takes over is the one that would have told SPURS: it is not passed on, and the new entries (written after the previous
 *    flush) were never visible to a policy module (its readyCount was 0).
 * The runner's own other store of a ready count, cell_opened's wake of a cell's workload, is made under the lock of the manager that runs it
 * when that is the cell's range owner, and otherwise (the cell names another workload) behind a raise of that manager's `passing`
 * (wake_other, review fp3 MINOR-R1; see there).
 * What the runner cannot see: a ready count the game itself stores around the hooks (its inlined SDK code stores ready counts and signal
 * bits directly): ready_owned_check reports it.
 * Then the runner adopts the manager as at a first flush: the finished prefix at +2 is the point the claim starts from
 * (slot_check_locked), the active array and the table version are read as they are now.
 * Not quiet: the flush goes to SPURS as before (its jobs run there once, as without the runner) and the next flush looks again.
 * Residual risk (counted, not provable on the host): the policy module of a job that just finished may still be running its retire
 * walk (decrementing dependency cells) when the contention byte is read; such a walk can store a ready count for a manager only
 * through a cell of that manager, and an owned manager that shows a ready count is reported by ready_owned_check (MAJOR-2). */
enum { LD_READY = 1, LD_CONT, LD_LANES, LD_PREFIX, LD_PASSING, LD_SIGNAL, LD_N };
static const char* const s_late_why[LD_N] = { "", "the SPURS ready count is not 0", "SPURS runs or is about to run its workload (contention)",
                                              "a SPU word shows a job in flight", "entries flushed before are not finished",
                                              "a flush passed to SPURS has not returned yet", "the workload's SPURS signal bit or workload flag is set" };
void wws_runner_late_stats(uint64_t out[13])
{
    out[0] = LD(s_late_taken); out[1] = LD(s_late_watched); out[2] = LD(s_late_flushes);
    for (int k = LD_READY; k < LD_N; k++) out[2 + k] = LD(s_late_declined[k]);
    out[9] = LD(s_cell_other);          /* cells that wake a workload other than their range owner's (review fp3 MINOR-R1) */
    out[10] = LD(s_cell_other_owned);   /* of those: wakes not stored, an owned manager runs the workload */
    out[11] = LD(s_cell_other_held);    /* takeovers held back by such a wake: raises of a watched manager's `passing` */
    out[12] = LD(s_cell_other_done);    /* such wakes finished (stored, or not stored for an owned manager; the raises lowered) */
}

/* the entries since the last look: a listed module sets m->want_mod. Caller holds m->lock. */
static void late_scan(mgr_state* m)
{
    if (m->want_mod) return;
    {   /* the manager re-created in place (same address): its entries start over */
        const uint32_t wid = G32(m->ea + MGR_WID), b0 = G32(arr_hdr(m->ea, 0) + ARR_BASE), b1 = G32(arr_hdr(m->ea, 1) + ARR_BASE);
        if (wid != m->wid || b0 != m->base[0] || b1 != m->base[1]) {
            m->wid = wid; m->spurs = G32(m->ea + MGR_SPURS); m->base[0] = b0; m->base[1] = b1;
            m->sc_seq[0] = m->sc_seq[1] = 0x100;
        }
    }
    for (uint32_t s = 0; s < 2 && !m->want_mod; s++) {
        const uint32_t h = arr_hdr(m->ea, s), seq = G8(h + ARR_SEQ), base = G32(h + ARR_BASE), widx = G32(h + ARR_WIDX);
        if (m->sc_seq[s] != seq || m->sc_base[s] != base || widx < m->sc_idx[s]) { m->sc_seq[s] = seq; m->sc_base[s] = base; m->sc_idx[s] = 0; }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t i = m->sc_idx[s];
        for (; i < widx && i < SLOT_MAX; i++) {
            const uint32_t hi = G32(base + 8 * i), lo = G32(base + 8 * i + 4);
            const uint32_t type = hi & 0xFFFF;
            if (type == 0) break;                      /* not visible yet: looked at again at the next flush */
            if (type != 1) continue;
            const int md = module_of_desc(lo, (hi >> 16) & 511);
            if (mod_listed(md)) { m->want_mod = md; i++; break; }
        }
        m->sc_idx[s] = i;
    }
}

/* 0 = SPURS is quiet for this manager (see above); else the LD_* reason. Caller holds m->lock. */
static int late_quiet(const mgr_state* m)
{
    /* first: a flush passed to SPURS that has not returned (the acquire pairs with the release that lowers it after the pass: the ready
     * count the game's function stored is then visible to the loads below) */
    if (__atomic_load_n(&m->passing, __ATOMIC_ACQUIRE)) return LD_PASSING;
    if (s_late < 2) {
        if (!m->spurs || m->wid >= 16) return LD_READY;           /* cannot look: not quiet */
        const uint8_t* S = vm_base + m->spurs;
        if (__atomic_load_n(S + m->wid, __ATOMIC_ACQUIRE)) return LD_READY;
        if (__atomic_load_n(S + 0x20 + m->wid, __ATOMIC_ACQUIRE) || __atomic_load_n(S + 0x30 + m->wid, __ATOMIC_ACQUIRE)) return LD_CONT;
        /* what else makes the SPURS kernel start the workload (spurs_kernel.c kselect: `wflag || wsig || ready`): its signal bit (be u16 at
         * SPURS_WKL_SIGNAL1 = 0x70, wid 0 is bit 0x8000) and its workload flag (SPURS_WKL_FLAG_RCV = 0x77 names the workload, the be u32 at
         * SPURS_WKL_FLAG + 0x0C = 0x6C is 0 while the flag is pending). Offsets: engine/libs/spurs/spurs_instance.h (the real libsre
         * layout, cross-checked against RPCS3 by tests/conformance/spurs). */
        const uint32_t sig = (uint32_t)__atomic_load_n(S + SPURS_WKL_SIGNAL1, __ATOMIC_ACQUIRE) << 8 | __atomic_load_n(S + SPURS_WKL_SIGNAL1 + 1, __ATOMIC_ACQUIRE);
        if (sig & (0x8000u >> m->wid)) return LD_SIGNAL;
        if (__atomic_load_n(S + SPURS_WKL_FLAG_RCV, __ATOMIC_ACQUIRE) == m->wid && G32(m->spurs + SPURS_WKL_FLAG + 0x0C) == 0) return LD_SIGNAL;
    }
    for (uint32_t s = 0; s < 2; s++) {
        const uint32_t q = m->ea + MGR_QUAD + 16 * s;
        for (uint32_t o = 4; o <= 0xE; o += 2) if (G16(q + o) != 0xFFFF) return LD_LANES;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    for (uint32_t s = 0; s < 2; s++) {
        const uint32_t h = arr_hdr(m->ea, s), seq = G8(h + ARR_SEQ), base = G32(h + ARR_BASE), widx = G32(h + ARR_WIDX);
        const uint32_t prefix = G16(m->ea + MGR_QUAD + 16 * s + 2);
        /* an array reset since the previous flush (sequence byte, base, or a write index that went down) starts at 0 */
        const uint32_t prev = (m->fl_seq[s] == seq && m->fl_base[s] == base && m->fl_widx[s] <= widx) ? m->fl_widx[s] : 0;
        if (prefix < prev || prefix > widx) return LD_PREFIX;
    }
    return 0;
}

/* the flush of a watched manager that is not owned (yet): 1 = it is owned now (this flush is the runner's), 0 = SPURS gets it: the
 * caller then passes the flush to the game's function and MUST call late_pass_done(m) when that returns (the count of passes in flight
 * was raised here, under the lock, before anyone else can look at the manager) */
static int late_flush(mgr_state* m)
{
    int got = 0;
    wws_mutex_lock(&m->lock);
    if (is_owned(m)) got = 1;                         /* another thread took it between our check and the lock */
    else {
        __atomic_add_fetch(&s_late_flushes, 1, __ATOMIC_RELAXED);
        m->late_flushes++;
        late_scan(m);
        if (m->want_mod) {
            const int why = late_quiet(m);
            if (!why) {
                m->wid = G32(m->ea + MGR_WID);        /* as at a first flush: the instance as it is now */
                m->spurs = G32(m->ea + MGR_SPURS);
                m->active = G32(m->ea + MGR_CTRL_SLOT) & 1;
                m->ver = G32(m->ea + MGR_CTRL_VER);
                m->base[0] = G32(arr_hdr(m->ea, 0) + ARR_BASE);
                m->base[1] = G32(arr_hdr(m->ea, 1) + ARR_BASE);
                for (int s = 0; s < 2; s++) {
                    m->s[s].seq = 0x100; m->s[s].claimed = 0; m->s[s].k = 0;
                    memset(m->s[s].done, 0, sizeof m->s[s].done);
                }
                m->blocked_cell = 0; m->blocked_since = 0;
                __atomic_add_fetch(&s_late_taken, 1, __ATOMIC_RELAXED);
                __atomic_sub_fetch(&s_decl_mgrs, 1, __ATOMIC_RELAXED);
                fprintf(stderr, "[wws] manager %08X (wid %u, first job module %d): taken over by the native runner at flush #%u: a job of "
                        "module %d is listed and SPURS is quiet (finished prefix %u/%u of %u/%u entries written, ready count %u, contention "
                        "%u/%u, active array %u)\n", m->ea, m->wid, m->module, m->late_flushes, m->want_mod,
                        G16(m->ea + MGR_QUAD + 2), G16(m->ea + MGR_QUAD + 18), G32(arr_hdr(m->ea, 0) + ARR_WIDX), G32(arr_hdr(m->ea, 1) + ARR_WIDX),
                        m->wid < 16 && m->spurs ? G8(m->spurs + m->wid) : 0, m->wid < 16 && m->spurs ? G8(m->spurs + 0x20 + m->wid) : 0,
                        m->wid < 16 && m->spurs ? G8(m->spurs + 0x30 + m->wid) : 0, m->active);
                __atomic_store_n(&m->owned, 1, __ATOMIC_RELEASE);
                __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* the pair of the fence in cell_opened: a cell that opens while this claim reads it is not lost */
                got = 1;
                /* (the lock is released below, and the caller's claim takes it again: a cell_opened that looks at this manager under the
                 * lock after this one sees `owned`, and one before it has stored its ready count, which the quiet test saw) */
            } else {
                const uint64_t k = __atomic_add_fetch(&s_late_declined[why], 1, __ATOMIC_RELAXED);
                if (!m->late_declined++ && (s_log || k <= 8))
                    fprintf(stderr, "[wws] manager %08X (wid %u, first job module %d) runs module %d (listed) but is not taken over at flush #%u: %s "
                            "(later flushes look again; counted in the stats line)\n", m->ea, m->wid, m->module, m->want_mod, m->late_flushes, s_late_why[why]);
            }
        }
        if (!got) {
            late_note(m);
            __atomic_add_fetch(&m->passing, 1, __ATOMIC_ACQ_REL);     /* under the lock, before the next late_flush can look */
        }
    }
    wws_mutex_unlock(&m->lock);
    return got;
}
/* the game's flush function that a declined flush was passed to has returned: its ready count is stored (the release pairs with the
 * acquire in late_quiet) */
static inline void late_pass_done(mgr_state* m) { __atomic_sub_fetch(&m->passing, 1, __ATOMIC_RELEASE); }

/* 0x38AC78 ring_buffer_flush(r3 mgr) = cellSpursReadyCountStore(spurs, wid, count) */
static void hook_flush(ppu_context* ctx, ppu_hook_body body)
{
    mgr_state* m = mgr_get((uint32_t)ctx->gpr[3]);
    if (!m) { pass(H_FLUSH, ctx, body); return; }
    if (!is_owned(m)) {
        /* a manager SPURS runs: watched for a listed module (PS3_WWS_NATIVE_LATE), taken over at a quiet flush */
        if (!m->late) { pass(H_FLUSH, ctx, body); return; }       /* not watched: a load and a branch, as before */
        if (!late_flush(m)) {
            pass(H_FLUSH, ctx, body);
            late_pass_done(m);                       /* (review fp3 MAJOR-1 B) only now may another flush take the manager over */
            if (ctx->thread_id == 1) stats_tick();   /* the lines of a run that owns nothing (yet) */
            return;
        }
    }
    pool_start();
    claim(m);
    ready_owned_check(m, "flush");
    __atomic_add_fetch(&s_flushes, 1, __ATOMIC_RELAXED);
    if (ctx->thread_id == 1) stats_tick();      /* the main thread's flushes keep the 10 s clock (one clock read each) */
    ctx->gpr[3] = 0;                   /* CELL_OK */
}

/* 0x38B43C token wait(r3 mgr, r4 -> token): until done, then token byte 0 = 0xFF */
static void hook_token_wait(ppu_context* ctx, ppu_hook_body body)
{
    const uint32_t ea = (uint32_t)ctx->gpr[3], tok = (uint32_t)ctx->gpr[4];
    mgr_state* m = owned(ea);
    if (!m) { pass(H_TOKEN_WAIT, ctx, body); return; }
    const int s = token_slot(ea, tok);
    ready_owned_check(m, "token wait");
    if (s >= 0) { wait_until(m, pred_token, (uint32_t)s, G16(tok + 2)); ctx->gpr[3] = 1; }
    vm_base[tok] = 0xFF;
}

/* 0x38AA14 array wait(r3 mgr, r4 array) */
static void hook_array_wait(ppu_context* ctx, ppu_hook_body body)
{
    mgr_state* m = owned((uint32_t)ctx->gpr[3]);
    if (!m) { pass(H_ARRAY_WAIT, ctx, body); return; }
    wait_until(m, pred_drained, (uint32_t)ctx->gpr[4] & 1, 0);
    ctx->gpr[3] = 1;
}

/* 0x38AAB8 arena wait(r3 mgr, r4 -> token): the token done, and if it is of the current generation the
 * other array drained too; then token byte 0 = 0xFF. r3 stays the manager when the token is of no live array
 * (the lifted function returns r3 as it was then). */
static void hook_arena_wait(ppu_context* ctx, ppu_hook_body body)
{
    const uint32_t ea = (uint32_t)ctx->gpr[3], tok = (uint32_t)ctx->gpr[4];
    mgr_state* m = owned(ea);
    if (!m) { pass(H_ARENA_WAIT, ctx, body); return; }
    const int s = token_slot(ea, tok);
    if (s >= 0) {
        wait_until(m, pred_token, (uint32_t)s, G16(tok + 2));
        if (G8(tok + 1) == G8(ea + MGR_SEQ)) wait_until(m, pred_drained, (uint32_t)(s ^ 1), 0);
        ctx->gpr[3] = 1;
    }
    vm_base[tok] = 0xFF;
}

/* 0x38ABF8 token test(r3 mgr, r4 -> token): 1 = done or older; never writes the token. Its callers poll it
 * (the completion drain 0x29A8EC, the anim wait 0x32F24, the Edge kicker 0x3522E8 every 500 us). A test that
 * says "not yet" first claims: 0xF4568 kicks 221 WITHOUT a flush and the kicker then only tests the token (on
 * the PS3 a policy module still polling the workload picks such an entry up; with publish-at-flush alone the
 * job waited for the next flush, about a frame). Then it runs the asked-for job on the calling thread if it is
 * queued. Callers that cannot sleep poll this test, so it never waits long. */
typedef struct { uint32_t tok, key, logged, pad; uint64_t since, last; } tt_slot;
#define TT_WATCH_MS 3000u
static __thread tt_slot t_ttw[64];
static volatile long s_tt_stuck, s_tt_late;
static inline void tt_done(uint32_t tok)
{
    tt_slot* w = &t_ttw[(tok >> 2) & 63];
    if (w->tok != tok) return;
    if (w->logged) {
        const long n = __atomic_add_fetch(&s_tt_late, 1, __ATOMIC_RELAXED);
        if (n <= 16 || n % 100 == 0)
            fprintf(stderr, "[wws] token %08X finished after %llu ms of polls (#%ld)\n", tok,
                    (unsigned long long)(wws_ms() - w->since), n);
    }
    w->tok = 0;
}
/* One token that stays "not done": the game polls this test from an entity's anim update (0x32F24: "not done" = the
 * entity is skipped this tick), the frame-end drain (0x29A8EC) and the Edge kicker (0x3522E8). The stall clock below
 * is per manager and restarts whenever that manager has anything queued or running, or any of its tokens is done, so
 * on a busy manager one stuck token never shows. Here: per host thread, 64 slots by the token's address; a token
 * polled "not done" with the same sequence byte and index for 3 s (polls at most 1 s apart) gets one line, and a
 * line again if it finishes later (a long wait, not a lost job). Nothing is changed. */
static void tt_notyet(mgr_state* m, uint32_t ea, uint32_t tok, uint32_t s, uint32_t t, uint32_t lr)
{
    tt_slot* w = &t_ttw[(tok >> 2) & 63];
    const uint32_t key = (uint32_t)G8(tok + 1) << 16 | (t & 0xFFFF);
    const uint64_t now = wws_ms();
    /* (a gap of over 1 s between two polls, e.g. the pause menu, starts the clock again) */
    if (w->tok != tok || w->key != key || (!w->logged && now - w->last > 1000)) {
        w->tok = tok; w->key = key; w->since = w->last = now; w->logged = 0; return;
    }
    w->last = now;
    if (w->logged || now - w->since < TT_WATCH_MS) return;
    w->logged = 1;
    const long n = __atomic_add_fetch(&s_tt_stuck, 1, __ATOMIC_RELAXED);
    if (n > 16 && n % 100) return;
    const uint32_t h = arr_hdr(ea, s);
    wws_mutex_lock(&m->lock);
    fprintf(stderr, "[wws] WARN #%ld polled token not done for %llu ms: manager %08X (module %d), token %08X seq %02X"
            " index %u, array %u (seq %02X/%02X) words min %u claimed %u prefix %u, queued %u running %ld, poller lr %08X"
            " (0x32F24 an entity's anim, 0x29A8EC the drain, 0x3522E8 the Edge kicker). Please report this line.\n",
            n, (unsigned long long)(now - w->since), ea, m->module, tok, G8(tok + 1), t, s, m->s[s].seq & 0xFF,
            G8(h + ARR_SEQ), words_min(ea, s), m->s[s].claimed, m->s[s].k, m->qt - m->qh,
            (long)__atomic_load_n(&m->running, __ATOMIC_RELAXED), lr);
    wws_mutex_unlock(&m->lock);
    fflush(stderr);
}
/* The polled sites (wws_poll.h) reach the same test through wws_runner_poll_notyet, with the claim gated (s_poll_gate_ns): they
 * poll in a tight loop, and every claim takes the manager's lock, which the pool threads need to publish a finished job. */
static volatile uint64_t s_poll_n[4], s_poll_claims, s_poll_gated, s_poll_help;
static volatile int s_poll_first[4];

/* PS3_WWS_NATIVE_POLL_WAIT_US. The lifted drain walks its running nodes once per pass and starts over until the list is empty, so a
 * token that stays not done is polled once per pass, with every other node's poll in between: sleeping at every not-done poll would
 * stretch a pass by the sleep times of all of them. Only the anchor sleeps (at most once per pass): the first not-done token seen
 * since a poll said done, when it comes round again, i.e. after one whole pass in which nothing before it finished. `run` counts the
 * polls since the anchor was last seen; at the cap the anchor left the list without a poll saying so, and the next not-done token
 * becomes the anchor. Per thread (the drain runs on the main thread): nothing is shared. */
#define DRAIN_POLL_LR 0x0029A9A4u
#define POLL_PASS_RUN_CAP 4096u
typedef struct { uint32_t anchor, run; } poll_pass;
static __thread poll_pass t_poll_pass;
static volatile uint64_t s_pw_waits, s_pw_ns, s_pw_woken, s_pw_timeout;
static void poll_pass_note(uint32_t tok, int done)
{
    poll_pass* w = &t_poll_pass;
    if (done) w->anchor = 0;
    else if (!w->anchor || w->run >= POLL_PASS_RUN_CAP) { w->anchor = tok; w->run = 0; }
    else if (tok == w->anchor) w->run = 0;
    else w->run++;
}
/* Sleep on the manager's publish event, noted before the token was read (`seen`: a publish since then ends the sleep at once), for at most
 * s_poll_wait_ns. A change of the event afterwards counts as woken by a publish, no change as the timeout. */
static void poll_wait(mgr_state* m, uint32_t seen)
{
    const uint64_t t0 = s_stats ? wws_ns() : 0;
    wws_event_wait(&m->pub, seen, (int64_t)s_poll_wait_ns);
    __atomic_add_fetch(&s_pw_waits, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(wws_event_seen(&m->pub) != seen ? &s_pw_woken : &s_pw_timeout, 1, __ATOMIC_RELAXED);
    if (s_stats) __atomic_add_fetch(&s_pw_ns, wws_ns() - t0, __ATOMIC_RELAXED);
}
/* The sleep of the token test for token `token_index` of array `slot`. PS3_WWS_NATIVE_FAST: registered first, and the words read again
 * after that (a publish before the registration woke nobody, and is in them); only a publish that completes the token, or a claim that
 * queues a job the test could run, ends the sleep before its bound. */
static __attribute__((noinline)) void poll_wait_for(mgr_state* m, uint32_t seen, uint32_t slot, uint32_t token_index)
{
    if (!s_fast) { poll_wait(m, seen); return; }
    want_register(m, 1, slot, token_index);
    if (words_min(m->ea, slot) < token_index) poll_wait(m, seen);
    want_release(m);
}

/* may_wait: this poll is the drain's anchor coming round (hook_token_test): when nothing is left to claim or run for the token, it
 * sleeps on the publish event instead of the 16 relax iterations, and the words are read again after the sleep. */
static int token_test_core(mgr_state* m, uint32_t ea, uint32_t tok, uint32_t lr, int gated, int may_wait)
{
    const uint32_t seen = may_wait ? wws_event_seen(&m->pub) : 0;
    const int s = token_slot(ea, tok);
    if (s < 0) { tt_done(tok); return 1; }
    const uint32_t t = G16(tok + 2);
    if (words_min(ea, (uint32_t)s) >= t) { tt_done(tok); return 1; }
    if (!gated) claim(m);
    else {
        const uint64_t now = wws_ns();
        if (now - __atomic_load_n(&m->poll_claim_ns, __ATOMIC_RELAXED) >= s_poll_gate_ns) {
            __atomic_store_n(&m->poll_claim_ns, now, __ATOMIC_RELAXED);
            claim(m);
            __atomic_add_fetch(&s_poll_claims, 1, __ATOMIC_RELAXED);
        } else __atomic_add_fetch(&s_poll_gated, 1, __ATOMIC_RELAXED);
    }
    if (help_one(m, (uint32_t)s, t)) {
        __atomic_add_fetch(&s_test_help, 1, __ATOMIC_RELAXED);
        if (gated) __atomic_add_fetch(&s_poll_help, 1, __ATOMIC_RELAXED);
    } else if (may_wait) poll_wait_for(m, seen, (uint32_t)s, t);
    else for (int i = 0; i < 16; i++) wws_relax();
    const int done = words_min(ea, (uint32_t)s) >= t;
    if (done) tt_done(tok); else tt_notyet(m, ea, tok, (uint32_t)s, t, lr);
    /* the callers that poll this test never reach wait_until: their stall clock. It runs while tests of this
     * manager say "not yet" with nothing of it queued or running; a job or a finished test restarts it. */
    if (done || __atomic_load_n(&m->qh, __ATOMIC_ACQUIRE) != __atomic_load_n(&m->qt, __ATOMIC_ACQUIRE)
        || __atomic_load_n(&m->running, __ATOMIC_RELAXED)) {
        if (LD(m->idle_since)) __atomic_store_n(&m->idle_since, 0, __ATOMIC_RELAXED);
    } else {
        const uint64_t now = wws_ms(), since = LD(m->idle_since);
        if (!since) __atomic_store_n(&m->idle_since, now, __ATOMIC_RELAXED);
        else if (now - since >= 1000) {
            __atomic_store_n(&m->idle_since, now, __ATOMIC_RELAXED);
            heal(m, "a polled token test", (uint32_t)s, t, now - since);
        }
    }
    return done;
}
static void hook_token_test(ppu_context* ctx, ppu_hook_body body)
{
    const uint32_t ea = (uint32_t)ctx->gpr[3], tok = (uint32_t)ctx->gpr[4];
    mgr_state* m = owned(ea);
    if (!m) { pass(H_TOKEN_TEST, ctx, body); return; }
    /* The lifted drain 0x29A8EC (lr 0x0029A9A4) re-walks its running nodes flat out once idle_scan has handed the call over (a million
     * polls a second in run105): its claims are gated like the polled sites' (PS3_WWS_NATIVE_POLL_GATE_US; 0 = every poll claims, as
     * before). Every other caller (the Edge kicker every 500 us, the lifted 0x32F24) claims at every "not yet" as it always did.
     * With PS3_WWS_NATIVE_POLL_WAIT_US the drain's anchor poll (one per pass) sleeps on the manager's publish event instead of spinning. */
    const int from_drain = (uint32_t)ctx->lr == DRAIN_POLL_LR;
    const int waits = from_drain && s_poll_wait_ns;
    const int done = token_test_core(m, ea, tok, (uint32_t)ctx->lr, from_drain && s_poll_gate_ns, waits && tok && t_poll_pass.anchor == tok);
    if (waits) poll_pass_note(tok, done);
    ctx->gpr[3] = done ? 1 : 0;
}

/* A polled site found the token of manager `ea` not done (wws_poll.h). 1 = the runner owns the manager and has done what its
 * token-test hook does for "not yet" (claim, help, stall clock, warnings): the site reads the words again. 0 = not ours, nothing
 * done. Site by the caller's lr: 0 the drain, 1 the anim update, 2 the entity status, 3 any other. */
int wws_runner_poll_notyet(uint32_t ea, uint32_t tok, uint32_t lr)
{
    mgr_state* m = owned(ea);
    if (!m) return 0;
    const int site = lr == 0x0029A9A4u ? 0 : lr == 0x00032FFCu ? 1 : lr == 0x00323E28u ? 2 : 3;
    __atomic_add_fetch(&s_poll_n[site], 1, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&s_poll_first[site], 1, __ATOMIC_RELAXED))
        fprintf(stderr, "[wws] polled site %s: first token of owned manager %08X (module %d) polled not done; the runner claims, helps and "
                "watches from here (PS3_WWS_NATIVE_POLLS=0 turns this off)\n",
                site == 0 ? "0x29A8EC drain" : site == 1 ? "0x32F24 anim update" : site == 2 ? "0x323D8C entity status" : "other", ea, m->module);
    token_test_core(m, ea, tok, lr, 1, 0);
    return 1;
}
void wws_runner_poll_stats(uint64_t out[8])
{
    out[0] = LD(s_poll_n[0]); out[1] = LD(s_poll_n[1]); out[2] = LD(s_poll_n[2]); out[3] = LD(s_poll_n[3]);
    out[4] = LD(s_poll_claims); out[5] = LD(s_poll_gated); out[6] = LD(s_poll_help); out[7] = LD(s_sweep_found);
}
volatile int wws_runner_polls;
/* (round 6) the counters of PS3_WWS_NATIVE_FAST: waiter wakes sent, wakes skipped (condition not met), waits ended by the 200 us bound,
 * registrations that found another waiter (every wake then wakes all), claims that woke several pool threads, completions of jobs
 * with dependency cells (they keep the three lock holds). For the tests; the stats line prints the same. */
void wws_runner_fast_stats(uint64_t out[6]);
void wws_runner_fast_stats(uint64_t out[6])
{
    out[0] = LD(s_wake_sent); out[1] = LD(s_wake_skipped); out[2] = LD(s_wait_timeouts); out[3] = LD(s_want_multi);
    out[4] = LD(s_ring_parallel); out[5] = LD(s_fast_deps);
}

/* ---- the stats line ----------------------------------------------------------------------------------- */
static uint64_t s_stats_next;            /* wws_ns() of the next line (0 = not started) */
static long s_stats_busy;
static void stats_tick(void)
{
    if (!s_stats) return;
    const uint64_t now = wws_ns();
    if (!s_stats_next) { s_stats_next = now + (uint64_t)s_stats_sec * 1000000000ull; return; }
    if (now < s_stats_next) return;
    if (__atomic_exchange_n(&s_stats_busy, 1, __ATOMIC_ACQUIRE)) return;
    if (s_service_trace) report_job_service(now);
    static uint64_t last_t, last_n, last_busy, last_help, last_wait, last_wn, last_hns, last_th, last_fl, last_wc, last_wch, last_code_bytes;
    static uint64_t lj[256], lns[256], last_mod_bytes[256];
    const uint64_t P = last_t ? (now - last_t) / 1000000000ull : (uint64_t)s_stats_sec;
    const double dt = P ? (double)P : 1.0;
    const uint64_t n = LD(s_jobs_total), b = LD(s_busy_ns), h = LD(s_help_jobs), wt = LD(s_wait_ns), wn = LD(s_waits), hns = LD(s_help_ns), th = LD(s_test_help);
    const uint64_t fl = LD(s_flushes), wc = LD(s_wake_claim), wch = LD(s_wake_chain);
    uint64_t reuse, loads, fallbacks; wws_native_stats(NULL, &reuse, &loads); wws_native_fallbacks(&fallbacks);
    uint64_t mod_bytes[256] = { 0 };
    const uint64_t code_bytes = wws_native_code_load_stats ? wws_native_code_load_stats(mod_bytes, NULL) : 0;
    fprintf(stderr, "[wws] %.0f jobs/s (%.0f by waiters, %.2f ms/s, %.0f/s from token tests), pool busy %.0f%% of %d threads,"
            " waits %.0f/s %.2f ms/s, flushes %.0f/s, wakes %.0f/s claim + %.0f/s chained, code reuse %llu / loads %llu (%.2f MB/s of code images loaded), staging fallbacks %llu, managers %ld (%llu left to SPURS);",
            (double)(n - last_n) / dt, (double)(h - last_help) / dt, (double)(hns - last_hns) / 1e6 / dt, (double)(th - last_th) / dt,
            (double)(b - last_busy) / 1e9 / dt / s_threads * 100.0, s_threads, (double)(wn - last_wn) / dt,
            (double)(wt - last_wait) / 1e6 / dt, (double)(fl - last_fl) / dt, (double)(wc - last_wc) / dt, (double)(wch - last_wch) / dt,
            (unsigned long long)reuse, (unsigned long long)loads, (double)(code_bytes - last_code_bytes) / 1e6 / dt, (unsigned long long)fallbacks,
            __atomic_load_n(&s_nmgr, __ATOMIC_ACQUIRE), (unsigned long long)LD(s_decl_mgrs));
    for (int i = 200; i < 256; i++) {          /* per module over the last period: jobs/s and the average run time */
        const uint64_t jn = LD(s_mod_jobs[i]), jt = LD(s_mod_ns[i]);
        if (jn != lj[i]) fprintf(stderr, " %d:%.0f/s,%.0fus", i, (double)(jn - lj[i]) / dt, (double)(jt - lns[i]) / (double)(jn - lj[i]) / 1e3);
        lj[i] = jn; lns[i] = jt;
    }
    fprintf(stderr, "\n");
#if defined(__SWITCH__)
    wws_job204_stats();
#endif
    if (s_resident) {                             /* PS3_WWS_NATIVE_RESIDENT (round 6): the workers' table misses, and the code images loaded by module */
        fprintf(stderr, "[wws] resident (PS3_WWS_NATIVE_RESIDENT=%d, up to %d workers per thread): %llu table misses (%llu rebound a worker), staging waits skipped %llu; code images loaded:",
                s_resident, s_resident, (unsigned long long)LD(s_resident_misses), (unsigned long long)LD(s_resident_evictions),
                (unsigned long long)(wws_native_staging_waits_skipped ? wws_native_staging_waits_skipped() : 0));
        for (int i = 200; i < 256; i++)
            if (mod_bytes[i] != last_mod_bytes[i]) fprintf(stderr, " %d:%.2fMB/s", i, (double)(mod_bytes[i] - last_mod_bytes[i]) / 1e6 / dt);
        fprintf(stderr, "\n");
    }
    if (s_fast) {                                 /* PS3_WWS_NATIVE_FAST (round 6) */
        static uint64_t last_deps, last_sent, last_skipped, last_ring, last_timeouts;
        const uint64_t deps = LD(s_fast_deps), sent = LD(s_wake_sent), skipped = LD(s_wake_skipped), ring = LD(s_ring_parallel), timeouts = LD(s_wait_timeouts);
        fprintf(stderr, "[wws] fast (PS3_WWS_NATIVE_FAST=1): %.0f/s completions merged into one lock hold (%.0f/s with dependency cells kept as before), "
                "waiter wakes %.0f/s sent + %.0f/s skipped (not satisfied), %llu wakes of all (several waiters), claims waking several pool threads %.0f/s, "
                "waits that ended by the 200 us bound %.0f/s\n", (double)(n - last_n - (deps - last_deps)) / dt, (double)(deps - last_deps) / dt,
                (double)(sent - last_sent) / dt, (double)(skipped - last_skipped) / dt, (unsigned long long)LD(s_want_multi),
                (double)(ring - last_ring) / dt, (double)(timeouts - last_timeouts) / dt);
        last_deps = deps; last_sent = sent; last_skipped = skipped; last_ring = ring; last_timeouts = timeouts;
    }
    if (s_ready_reuse) {
        wws_mutex_lock(&s_rlock);
        const uint64_t requested = s_ticket_requests, reused = s_ticket_reused;
        wws_mutex_unlock(&s_rlock);
        fprintf(stderr, "[wws] ready tickets: requested %llu, reused %llu\n",
                (unsigned long long)requested, (unsigned long long)reused);
    }
    {   /* claim -> start latency over the last period */
        static uint64_t ll = 0, ln = 0, lb[4];
        const uint64_t a = LD(s_lat_ns), n2 = LD(s_lat_n), b0 = LD(s_lat_b[0]), b1 = LD(s_lat_b[1]), b2 = LD(s_lat_b[2]), b3 = LD(s_lat_b[3]);
        const double dn = (double)(n2 - ln);
        if (dn > 0)
            fprintf(stderr, "[wws] claim->start: avg %.1f us; <20 us %.1f%%, <100 us %.1f%%, <1 ms %.1f%%, >=1 ms %.2f%%\n",
                    (double)(a - ll) / dn / 1e3, (b0 - lb[0]) * 100.0 / dn, (b1 - lb[1]) * 100.0 / dn,
                    (b2 - lb[2]) * 100.0 / dn, (b3 - lb[3]) * 100.0 / dn);
        ll = a; ln = n2; lb[0] = b0; lb[1] = b1; lb[2] = b2; lb[3] = b3;
    }
    {   /* health: deepest queue, managers stopped at a barrier for more than 2 s, warnings so far */
        uint32_t qmax = 0, blocked = 0;
        const long nm = __atomic_load_n(&s_nmgr, __ATOMIC_ACQUIRE);
        for (long i = 0; i < nm; i++) {
            mgr_state* m = s_mgr[i];
            if (!is_owned(m)) continue;
            ready_owned_check(m, "stats");
            const uint32_t q = __atomic_load_n(&m->qt, __ATOMIC_ACQUIRE) - __atomic_load_n(&m->qh, __ATOMIC_ACQUIRE);
            if (q > qmax) qmax = q;
            wws_mutex_lock(&m->lock);
            const uint64_t since = m->blocked_since;
            const uint32_t cell = m->blocked_cell, act = m->active;
            wws_mutex_unlock(&m->lock);
            /* the clock is read AFTER the lock: a claim on another thread can set blocked_since between an earlier read and the lock, and
             * nowms - since then wrapped to 18446744073709551615 ms (console run 151: a false "stalled barrier" line, no barrier was stalled) */
            const uint64_t nowms = wws_ms();
            if (cell && since && nowms > since && nowms - since > 2000) {
                blocked++;
                if (warn_take(W_BARRIER)) mgr_dump("stalled barrier", m, act, 0xFFFFFFFFu, nowms - since);
            }
        }
        fprintf(stderr, "[wws] health: deepest queue %u, managers at a barrier > 2 s %u, SPURS ready count on owned %llu, warnings", qmax,
                blocked, (unsigned long long)LD(s_ready_owned));
        for (int k = 0; k < W_N; k++) fprintf(stderr, " %s %ld%s", s_warn_name[k], LD(s_warn_n[k]), k + 1 < W_N ? "," : "\n");
        if (s_watch)
            fprintf(stderr, "[wws] watch (PS3_WWS_NATIVE_WATCH): %llu job starts, most running at once %llu, 204 started beside another 204: %llu, beside another module: %llu; "
                    "hits %llu (same job twice %llu, same descriptor twice %llu, barrier cell not 0 %llu, reported by a job module %llu)\n", (unsigned long long)LD(s_w_starts),
                    (unsigned long long)LD(s_w_max), (unsigned long long)LD(s_w_204x204), (unsigned long long)LD(s_w_204xoth), (unsigned long long)LD(s_w_hits),
                    (unsigned long long)LD(s_w_dup), (unsigned long long)LD(s_w_same), (unsigned long long)LD(s_w_bar), (unsigned long long)LD(s_w_ext));
    }
    if (s_late && !s_all) {                       /* late takeover: managers watched, taken, and what held the others back */
        uint64_t ls[13]; wws_runner_late_stats(ls);
        fprintf(stderr, "[wws] late takeover (PS3_WWS_NATIVE_LATE=%d): %llu managers watched, %llu taken over; %llu flushes of watched managers looked at, "
                "declined: %llu ready count not 0, %llu SPURS contention, %llu SPU words show a job, %llu earlier entries not finished, "
                "%llu another flush still in SPURS, %llu signal bit or flag set; cells that wake another manager's workload than their own: %llu "
                "(%llu of them not stored: an owned manager runs it, %llu held a takeover back until stored)\n", s_late,
                (unsigned long long)ls[1], (unsigned long long)ls[0], (unsigned long long)ls[2], (unsigned long long)ls[3],
                (unsigned long long)ls[4], (unsigned long long)ls[5], (unsigned long long)ls[6], (unsigned long long)ls[7], (unsigned long long)ls[8],
                (unsigned long long)ls[9], (unsigned long long)ls[10], (unsigned long long)ls[11]);
    }
    if (LD(wws_runner_polls) || s_sweep_ms || s_poll_wait_ns) {   /* the polled sites (MAJOR-1), the claim sweep and the drain's poll waits */
        static uint64_t lpn[4], lpc, lpg, lph, lpw, lpwns, lpwp, lpwt;
        const uint64_t pn[4] = { LD(s_poll_n[0]), LD(s_poll_n[1]), LD(s_poll_n[2]), LD(s_poll_n[3]) };
        const uint64_t pc = LD(s_poll_claims), pg = LD(s_poll_gated), ph = LD(s_poll_help);
        const uint64_t pw = LD(s_pw_waits), pwns = LD(s_pw_ns), pwp = LD(s_pw_woken), pwt = LD(s_pw_timeout);
        char pwtext[192] = "";
        if (s_poll_wait_ns)
            snprintf(pwtext, sizeof pwtext, "; drain poll waits (%llu us bound) %.0f/s, %.2f ms/s slept, %.0f/s woken by a publish, %.0f/s timed out",
                     (unsigned long long)(s_poll_wait_ns / 1000u), (double)(pw - lpw) / dt, (double)(pwns - lpwns) / 1e6 / dt,
                     (double)(pwp - lpwp) / dt, (double)(pwt - lpwt) / dt);
        fprintf(stderr, "[wws] polled sites (owned manager, token not done): drain %.0f/s, anim update %.0f/s, entity status %.0f/s, other %.0f/s;"
                " claims %.0f/s (%.0f/s skipped by the %llu us gate), jobs run by them %.0f/s; claim sweep %s: %llu ticks, %llu found entries only a claim could start%s\n",
                (double)(pn[0] - lpn[0]) / dt, (double)(pn[1] - lpn[1]) / dt, (double)(pn[2] - lpn[2]) / dt, (double)(pn[3] - lpn[3]) / dt,
                (double)(pc - lpc) / dt, (double)(pg - lpg) / dt, (unsigned long long)(s_poll_gate_ns / 1000u), (double)(ph - lph) / dt,
                s_sweep_ms ? "on" : "off", (unsigned long long)LD(s_sweep_ticks), (unsigned long long)LD(s_sweep_found), pwtext);
        for (int k = 0; k < 4; k++) lpn[k] = pn[k];
        lpc = pc; lpg = pg; lph = ph; lpw = pw; lpwns = pwns; lpwp = pwp; lpwt = pwt;
    }
    if (s_check) {
        uint64_t v, bad, ad; wws_native_verify_stats(&v, &bad); wws_native_verify_adopted(&ad);
        fprintf(stderr, "[wws] verify: %llu jobs staged by both, %llu differ, %llu ran on the policy module's staging\n",
                (unsigned long long)v, (unsigned long long)bad, (unsigned long long)ad);
    }
    last_t = now; last_n = n; last_busy = b; last_help = h; last_wait = wt; last_wn = wn; last_hns = hns; last_th = th;
    last_fl = fl; last_wc = wc; last_wch = wch; last_code_bytes = code_bytes;
    memcpy(last_mod_bytes, mod_bytes, sizeof last_mod_bytes);
    s_stats_next = now + (uint64_t)s_stats_sec * 1000000000ull;
    __atomic_store_n(&s_stats_busy, 0, __ATOMIC_RELEASE);
}

/* ---- installation -------------------------------------------------------------------------------- */
/* Called once from ppu_run, after the lift's hook slots are registered and the other hook owners (ppu_scan_native.h,
 * ppu_sweep_wait.h) installed theirs, before any guest code: the SPU function registry is still single-threaded.
 * It is also the link anchor: nothing else references this file. */
void wws_runner_install(void)
{
    static int done;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    cfg_init();
    cfg_init_round6();
    if (!s_on) return;
    animation_turn_configure(s_ready_reuse,s_help);
    if (!ppu_hook_exists(HOOK_FLUSH)) {
        fprintf(stderr, "[wws] PS3_WWS_NATIVE: no hook slot at 0x%08X (lift with switch/hooks-switch.txt): native runner off\n", HOOK_FLUSH);
        s_on = 0;
        return;
    }
    int token_test_hooked = 0;
    wws_native_api_register();
#if defined(__SWITCH__)
    job204_capture_start();
    wws_job204_configure(env_int("PS3_WWS_JOB204_EMPTY", 0), env_int("PS3_WWS_JOB204_DIRECT", 0), s_check);
#endif
    wws_native_set_verify(s_check ? s_check_every : 0);
    s_prev[H_FLUSH] = ppu_hook_get(HOOK_FLUSH);
    ppu_hook_set(HOOK_FLUSH, hook_flush);
    if (s_wait) {
        static const struct { uint32_t addr; int which; ppu_hook_fn fn; const char* name; } W[] = {
            { HOOK_TOKEN_WAIT, H_TOKEN_WAIT, hook_token_wait, "token wait 0x38B43C" },
            { HOOK_ARRAY_WAIT, H_ARRAY_WAIT, hook_array_wait, "array wait 0x38AA14" },
            { HOOK_ARENA_WAIT, H_ARENA_WAIT, hook_arena_wait, "arena wait 0x38AAB8" },
            { HOOK_TOKEN_TEST, H_TOKEN_TEST, hook_token_test, "token test 0x38ABF8" },
        };
        for (unsigned i = 0; i < sizeof W / sizeof W[0]; i++) {
            if (!ppu_hook_exists(W[i].addr)) {
                fprintf(stderr, "[wws] no hook slot for the %s: the game's own wait runs (words stay exact)\n", W[i].name);
                continue;
            }
            s_prev[W[i].which] = ppu_hook_get(W[i].addr);
            ppu_hook_set(W[i].addr, W[i].fn);
            if (W[i].which == H_TOKEN_TEST) token_test_hooked = 1;
        }
    }
    /* MAJOR-1: the polled sites call the runner only where its token-test hook is in the slot (then every poll of an owned manager
     * reaches the same test, whichever hook the site is). Plain store: no guest thread runs yet. */
    if (s_polls && token_test_hooked) wws_runner_polls = 1;
    { const char* e = getenv("PS3_WWS_NATIVE");
      fprintf(stderr, "[wws] PS3_WWS_NATIVE=%s: the job managers go to the native runner (%d pool threads, %s waits%s)\n",
              e && *e ? e : "?", s_threads, s_wait ? "native" : "the game's", s_check ? ", check mode" : "");
      if (s_check) {
          char which[32];
          if (s_check_every == 1) snprintf(which, sizeof which, "every job"); else snprintf(which, sizeof which, "every %dth job", s_check_every);
          fprintf(stderr, "[wws] check mode: %s of a worker is staged twice (native, policy module) and compared; a difference is printed "
                  "and the job runs on the policy module's staging\n", which);
      } }
    fprintf(stderr, "[wws] polled sites (the scan-native drain 0x29A8EC, 0x32F24, 0x323D8C): %s\n",
            wws_runner_polls ? "a token of an owned manager that is not done goes through the runner's token test (claim, help, warnings)"
                             : (s_polls ? "OFF: no hook slot for the token test" : "OFF (PS3_WWS_NATIVE_POLLS=0): run with PS3_MAIN_SCAN_NATIVE_FUNCS=1"));
    if (s_sweep_ms) fprintf(stderr, "[wws] claim sweep: pool thread 0 looks at the owned managers every %d ms\n", s_sweep_ms);
    if (s_resident)
        fprintf(stderr, "[wws] resident workers (PS3_WWS_NATIVE_RESIDENT): up to %d per thread, one per job module (%d threads incl. the main thread, %d contexts at most%s)\n",
                s_resident, s_threads + 1, (s_threads + 1) * s_resident * (s_check ? 2 : 1), s_check ? ", each with a check copy" : "");
    if (s_fast)
        fprintf(stderr, "[wws] fast completion and wakes (PS3_WWS_NATIVE_FAST): one lock hold for a job without dependency cells, targeted waiter wakes, parallel ring wakes\n");
    if (s_poll_wait_ns)
        fprintf(stderr, "[wws] poll wait (PS3_WWS_NATIVE_POLL_WAIT_US): the lifted drain's token test sleeps up to %llu us per pass on the manager's publish event%s\n",
                (unsigned long long)(s_poll_wait_ns / 1000u), token_test_hooked ? "" : " (inactive: no hook slot for the token test)");
}
