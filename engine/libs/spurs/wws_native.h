/* wws_native.h -- the WWS SPU job manager's per-job work done in host C (the native job runner).
 *
 * Derived from SamiEnazi/infamous2-port (engine/libs/spurs/wws_native.h, v0.6.0), MIT License:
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
 * Changes for the Switch port (wws worker, 2026-12-06): see wws_native.c.
 *
 * A WWS job is an entry in a job manager's array: (len << 16 | type) : descriptor EA. The PS3 runs it with the
 * "Wws_Job" SPURS policy module (an SPU program, the lifted image 3 at guest 0x8E5B00): the module claims the entry,
 * DMAs the descriptor's command list into its local store, executes the commands (reserve buffer sets, use buffers =
 * load their input from main memory, request dependency decrements, run job), calls the job module's entry and, when
 * the job returns, frees its buffers, publishes the completion and decrements the dependency cells. wws_native_run()
 * does all of that for one job on a host thread, in C, with the same local-store layout the job sees under the
 * policy module (the module's own tables at LS 0xDF0.., the job context and API table at LS 0x1330.., the job code at
 * the page RunJob names). The job module itself is still the lifted SPU code; the job's calls back into the job
 * manager (its API: get buffer, allocate / free a DMA tag, load next job) land on the C versions registered here
 * under image id WWS_NATIVE_IMAGE. No SPURS kernel and no lifted job manager code runs.
 *
 * Completion is NOT published here: the caller (wws_runner.c) owns the manager's completion words.
 */
#ifndef WWS_NATIVE_H
#define WWS_NATIVE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct spu_context;

#define WWS_NATIVE_IMAGE 199          /* the image id the C job-manager API registers under */
#define WWS_PM_EA        0x008E5B00u  /* the policy module image in guest memory (LS 0xA00..0x3880) */
#define WWS_PM_SIZE      0x2E80u
#define WWS_JOB_RET_LS   0x3218u      /* the job's return address (the policy module's bisl) */

/* One job, as the claim would have returned it. */
typedef struct wws_job {
    uint32_t ctrl_ea;      /* the manager (its first 128-byte line is the "control" line) */
    uint32_t slot;         /* the manager's array 0/1 */
    uint32_t index;        /* entry index c in that array */
    uint32_t entry_hi;     /* (len << 16) | type */
    uint32_t desc_ea;      /* the descriptor (128-aligned) */
    uint32_t pair_hi, pair_lo;   /* the other 8 bytes of the entry's 16-byte quad (the claim's r3 words 2-3) */
    uint32_t wid;          /* the manager's SPURS workload id (u32[mgr+136]) */
    uint32_t spurs_ea;     /* the SPURS instance (u32[mgr+132]) */
} wws_job;

/* What a run left behind for the caller. */
typedef struct wws_result {
    int      ok;           /* 1 = the job ran and returned; 0 = refused (see why) */
    int      module;       /* the job module's image id (200..226), 0 if unknown */
    uint32_t n_deps;       /* dependency cells named by ReqDepDec (decremented by the caller) */
    uint32_t dep_ea[4];
    const char* why;       /* a refusal's reason */
} wws_result;

/* A host-side SPU: one per pool thread (and one per helping PPU thread). */
typedef struct wws_worker wws_worker;

wws_worker* wws_worker_create(uint32_t spu_num);   /* spu_num: the SPU number the job reads at API+0 (0..5) */
void        wws_worker_set_spu_num(wws_worker* w, uint32_t spu_num);
struct spu_context* wws_worker_ctx(wws_worker* w);
struct spu_context* wws_worker_vctx(wws_worker* w);   /* check mode: the context the lifted policy module staged the last job in (NULL before) */

/* Stage the job (command list, buffers, code), run its module, retire its buffers. Synchronous. */
void wws_native_run(wws_worker* w, const wws_job* job, wws_result* out);

#if defined(__SWITCH__)
void wws_job204_configure(int empty_mode, int direct_mode, int staging_check);
void wws_job204_stats(void);
void wws_native_run_204(wws_worker* w, const wws_job* job, wws_result* out);
#endif

/* Atomically decrement the big-endian u16 at `cell` (a barrier cell) the way the policy module's
 * retire did (a lock-line update). Returns the value BEFORE the decrement. */
uint32_t wws_cell_dec(uint32_t cell);

/* A lock-line update of guest memory with the semantics of a successful PUTLLC: the 128-byte line
 * that holds [ea, ea+n) is locked, `fn` changes guest bytes in it, SPU reservations on the line are
 * broken and the line-commit hook runs. */
void wws_line_update(uint32_t ea, void (*fn)(uint8_t* line, void* arg), void* arg);

/* Register the C API (image WWS_NATIVE_IMAGE) in the SPU function registry. Call once at start-up while the registry
 * is still single-threaded, AFTER the game module registered its images (a wildcard (image 0) lookup of one of these
 * low addresses must still find the module's function first). */
void wws_native_api_register(void);

/* PS3_WWS_NATIVE=2 (check mode): every `every`-th job of a worker is also staged by the lifted policy module's command
 * executor on a copy of the local store and the two are compared (job pages, buffer tables, page masks, record, code
 * address, parameter pointer). Where they differ the job runs on the module's staging, the reference: check mode never
 * changes what a job sees. 0 = off (default), 1 = every job, n = every n-th. */
void wws_native_set_verify(int every);
void wws_native_verify_stats(uint64_t* verified, uint64_t* bad);
void wws_native_verify_adopted(uint64_t* n);          /* jobs that ran on the policy module's staging because of a difference */

/* Command lists the C staging declined and the lifted policy module's own executor staged instead. */
void wws_native_fallbacks(uint64_t* n);

/* Statistics: jobs run, shareable code buffers reused, code buffers loaded. */
void wws_native_stats(uint64_t* jobs, uint64_t* code_reuse, uint64_t* code_loads);

#ifdef __cplusplus
}
#endif

#endif /* WWS_NATIVE_H */
