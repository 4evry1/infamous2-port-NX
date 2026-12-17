/* wws_native.c -- the WWS job manager's per-job work in host C. See wws_native.h.
 *
 * Derived from SamiEnazi/infamous2-port (engine/libs/spurs/wws_native.c, v0.6.0), MIT License:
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
 * Changes for the Switch port (wws worker, 2026-12-06):
 *   - spu_find_function(img, addr) is spu_lookup(addr, img) in this tree; the context is allocated with posix_memalign;
 *   - the job-recorder API notes are gone (no spu_jobrec_api_note here); the check mode is a call, not an environment read;
 *   - the guest words a lock-line update writes (the finished prefix, the active array, the version, a barrier cell)
 *     are written with single aligned 16 / 32-bit stores: a PPU thread reads them with one load, and byte stores could
 *     show it a torn value (0x00FF -> 0x0100 passing 0x01FF) that completes a wait early.
 *
 * Read from the lifted policy module (the image at guest 0x8E5B00, disassembly of wwsjob_pm) and kept to its
 * local-store formats, so the job module sees the local store it sees under the policy module, and the C API below
 * answers exactly what the module's API answers:
 *
 *   LS 0x0000        interrupt vector word (never taken here: the context's event mask is 0)
 *   LS 0x01C0/0x1D0  the kernel words the module copies into the job context
 *   LS 0x0A00..3880  the policy module image itself (its API table at 0x1360, data tables)
 *   LS 0x0C00        the job's command list (desc, `len` bytes); the job's parameters follow RunJob
 *   LS 0x0DF0        buffer sets: [3 job slots][16] u32 {firstPage, pagesPerBuf, reserved<<7|numBufs, firstBuf}
 *   LS 0x0EB0        buffers: [3][32] u64 {E0: free<<31|share<<30|wifd<<29|handed<<28|used<<27|tag<<22|size16<<8|stamp,
 *                                        E1: EA&~15 | set}
 *   LS 0x11B0        logical -> physical buffer map: [3][32] u8 (0xFF = none)
 *   LS 0x1230/0x1250/0x1270  page masks (256 LS pages of 1 KB, MSB first): used / shareable / reserved
 *   LS 0x1290        DMA tag mask (bit t = tag t taken; tags 0..7 belong to the manager)
 *   LS 0x12A0..0x1300 load / run / store slot state, LS 0x1330.. the job context the job's r3 points at:
 *                    +0 {spuNum, 0x1F, 0, spurs}, +0x10 {wid<<16|index, ...}, +0x20 the parameter pointer,
 *                    +0x30.. the API: +0x34 get buffer, +0x3C alloc tag, +0x40 free tag, +0x44 load next job
 *   LS 0x1440        in-flight records: [3] {ctrl|slot, end buffer<<16|shareable, index, deps} + 4 dep EAs
 *   LS 0x3E000       the module's stack canary 0x71077345; the job's stack pointer is 0x3F990
 *
 * Differences that are not visible to a job: one job at a time per worker (the module pipelines load /
 * run / store of three), so a double-buffered set always gets physical buffer 0, DMA tags start at 31 for
 * every job, and the next job is never claimed from inside LoadNextJob. A shareable buffer (the job code,
 * 218's rig) is kept between two jobs of a worker exactly when the module would keep it: same EA, same
 * pages, the new size not larger. */
#include "wws_native.h"
#include "../../runtime/spu/job204_capture.h"
#include "../../runtime/spu/spu_context.h"
#include "../../runtime/spu/spu_coherency.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SWITCH__)
#include "wws_job204_empty.h"
#include "../../runtime/spu/job204_direct.h"
#include "../../runtime/spu/spu_dma.h"
#include "../../runtime/spu/spu_host_put.h"
#include "../../runtime/spu/spu_jobrec.h"
#endif

extern uint8_t* vm_base;
extern u128 spu_rdch(spu_context* ctx, uint32_t channel);
extern void spu_wrch(spu_context* ctx, uint32_t channel, u128 value);
extern void spu_mfc_cmd(spu_context* ctx, uint32_t cmd);
extern int  spu_chfront_direct_ok(void);
extern void spu_indirect_branch(spu_context* ctx);
extern void spu_drain_call(spu_context* ctx, uint32_t return_pc);
extern int  spu_run_with_halt(void (*entry)(spu_context*), spu_context* ctx);
extern void spu_begin_image(int image_id);
extern void spu_register_function(uint32_t addr, void (*fn)(spu_context*));
extern void (*spu_lookup(uint32_t addr, int image_id))(spu_context*);
extern void (*g_spu_line_commit_hook)(uint32_t line);
extern int  spu_overlay_match_sig(const uint8_t hdr[16]);
#define WWS_PM_IMAGE 3                /* the lifted policy module's image id */

/* ---- local store, big-endian ------------------------------------------------------------- */
static inline uint32_t L32(const spu_context* c, uint32_t a)
{
    const uint8_t* p = c->ls + (a & SPU_LS_MASK);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline void W32(spu_context* c, uint32_t a, uint32_t v)
{
    uint8_t* p = c->ls + (a & SPU_LS_MASK);
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline void W16(spu_context* c, uint32_t a, uint32_t v)
{
    uint8_t* p = c->ls + (a & SPU_LS_MASK);
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
static inline void WQ(spu_context* c, uint32_t a, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
    W32(c, a, w0); W32(c, a + 4, w1); W32(c, a + 8, w2); W32(c, a + 12, w3);
}
static inline void WSPLAT(spu_context* c, uint32_t a, uint32_t v) { WQ(c, a, v, v, v, v); }
static inline u128 U(uint32_t w0) { u128 v; memset(&v, 0, sizeof v); v._u32[0] = w0; return v; }
static inline void WR(spu_context* c, uint32_t ch, uint32_t v) { spu_wrch(c, ch, U(v)); }
static inline uint32_t SHL(uint32_t v, uint32_t n) { n &= 0x3F; return n < 32 ? v << n : 0; }   /* SPU shl */

enum {
    LS_CMDS = 0xC00, LS_SETS = 0xDF0, LS_BUFS = 0xEB0, LS_MAP = 0x11B0,
    LS_PG_USED = 0x1230, LS_PG_SHARE = 0x1250, LS_PG_RES = 0x1270, LS_TAGS = 0x1290,
    LS_LOADSTATE = 0x12A0, LS_JOBSTATE = 0x12B0, LS_CLAIMSLOT = 0x12C0, LS_LOADSLOT = 0x12D0,
    LS_RUNSLOT = 0x12E0, LS_STORESLOT = 0x12F0, LS_PREVSLOT = 0x1300, LS_SETPTR = 0x1310,
    LS_CODE = 0x1320, LS_JOBCTX = 0x1330, LS_JOBCTX1 = 0x1340, LS_PARAMS = 0x1350,
    LS_AUDIT = 0x1390, LS_RECCOPY = 0x13A0, LS_NEXTBUF = 0x13B0, LS_FREEBUFS = 0x13C0,
    LS_R4 = 0x13D0, LS_JOBCNT = 0x13E0, LS_CTRL = 0x13F0, LS_WID = 0x1400,
    LS_CLAIM_C = 0x1410, LS_CLAIM_E = 0x1420, LS_CLAIM_S = 0x1430, LS_REC = 0x1440,
    LS_STACK_TOP = 0x3F990, LS_CANARY = 0x3E000,
};

/* ---- page masks: 256 pages, page p = bit (7 - p%8) of byte p/8 ----------------------------- */
typedef struct { uint8_t b[32]; } pgmask;
static void pg_range(pgmask* m, uint32_t first, uint32_t n)
{
    const uint32_t pages = sizeof m->b * 8u;
    uint32_t end = first + n;
    if (end > pages) end = pages;
    memset(m, 0, sizeof *m);
    if (first >= end) return;

    const uint32_t last = end - 1;
    const uint32_t head = first >> 3, tail = last >> 3;
    const uint8_t head_bits = (uint8_t)(0xFFu >> (first & 7));
    const uint8_t tail_bits = (uint8_t)(0xFFu << (7 - (last & 7)));
    if (head == tail) {
        m->b[head] = head_bits & tail_bits;
        return;
    }
    m->b[head] = head_bits;
    memset(m->b + head + 1, 0xFF, tail - head - 1);
    m->b[tail] = tail_bits;
}
static int pg_overlap(const spu_context* c, uint32_t at, const pgmask* m)
{
    uint64_t existing[4], requested[4];
    memcpy(existing, c->ls + at, sizeof existing);
    memcpy(requested, m->b, sizeof requested);
    return ((existing[0] & requested[0]) | (existing[1] & requested[1]) |
            (existing[2] & requested[2]) | (existing[3] & requested[3])) != 0;
}
static void pg_or(spu_context* c, uint32_t at, const pgmask* m) { for (int i = 0; i < 32; i++) c->ls[at + i] |= m->b[i]; }
static void pg_clr(spu_context* c, uint32_t at, const pgmask* m) { for (int i = 0; i < 32; i++) c->ls[at + i] &= (uint8_t)~m->b[i]; }

/* ---- the worker ---------------------------------------------------------------------------- */
typedef struct cached_buf {   /* a shareable buffer the previous job of this worker left in its local store */
    uint32_t ea, size16, first_page, ppb;
    uint32_t job;              /* (fp3d) w->job_count of the job that loaded or kept it: only the very next job may keep it again */
} cached_buf;

struct wws_worker {
    spu_context* ctx;
    spu_context* vctx;         /* check mode: the lifted policy module stages the same job here */
    uint32_t spu_num;
    uint32_t pm_loaded;
    uint32_t scrub;            /* the policy module staged the last job on this store: put the store back before the next one */
    uint32_t job_count;        /* LS_JOBCNT */
    uint32_t cached_sets;      /* bit i is set when cache[i] contains resident pages */
    cached_buf cache[16];      /* by buffer set */
    uint8_t sig[16];           /* (round 6, PS3_WWS_NATIVE_RESIDENT) the last code header that matched a job module, and the module it matched */
    int sig_ovl;
};

static volatile uint64_t s_jobs, s_reuse, s_loads, s_verified, s_verify_bad, s_verify_adopted;
static volatile uint64_t s_mod_loads[256], s_mod_load_bytes[256], s_wait_skipped;   /* (round 6) code images loaded, by module; staging waits skipped */
static int s_verify;           /* check mode: 0 = off, n = every n-th job of a worker */
void wws_native_set_verify(int every) { s_verify = every < 0 ? 0 : every; }
void wws_native_verify_stats(uint64_t* verified, uint64_t* bad) { *verified = s_verified; *bad = s_verify_bad; }
void wws_native_verify_adopted(uint64_t* n) { *n = __atomic_load_n(&s_verify_adopted, __ATOMIC_RELAXED); }
void wws_native_stats(uint64_t* jobs, uint64_t* code_reuse, uint64_t* code_loads)
{
    if (jobs) *jobs = s_jobs;
    if (code_reuse) *code_reuse = s_reuse;
    if (code_loads) *code_loads = s_loads;
}
/* (round 6) the code images loaded so far: bytes by job module (256 entries, or NULL), loads by job module (256 entries, or NULL); returns the
 * total bytes. A job's image is counted under the module it turned out to be, when the job has staged. wws_runner.c declares both functions
 * itself (weak: wws_native.h is not part of this change). */
uint64_t wws_native_code_load_stats(uint64_t* bytes_by_module, uint64_t* loads_by_module);
uint64_t wws_native_staging_waits_skipped(void);
uint64_t wws_native_code_load_stats(uint64_t* bytes_by_module, uint64_t* loads_by_module)
{
    uint64_t total = 0;
    for (int m = 0; m < 256; m++) {
        const uint64_t b = __atomic_load_n(&s_mod_load_bytes[m], __ATOMIC_RELAXED);
        total += b;
        if (bytes_by_module) bytes_by_module[m] = b;
        if (loads_by_module) loads_by_module[m] = __atomic_load_n(&s_mod_loads[m], __ATOMIC_RELAXED);
    }
    return total;
}
uint64_t wws_native_staging_waits_skipped(void) { return __atomic_load_n(&s_wait_skipped, __ATOMIC_RELAXED); }

static spu_context* ctx_alloc(uint32_t spu_id)
{
    void* p = NULL;
    if (posix_memalign(&p, 64, sizeof(spu_context)) != 0 || !p) { fprintf(stderr, "[wws] out of memory\n"); abort(); }
    spu_context* c = (spu_context*)p;
    spu_context_init(c, spu_id);
    return c;
}

wws_worker* wws_worker_create(uint32_t spu_num)
{
    wws_worker* w = (wws_worker*)calloc(1, sizeof *w);
    if (!w) { fprintf(stderr, "[wws] out of memory\n"); abort(); }
    spu_context* c = ctx_alloc(0x7000u + spu_num);
    c->image_id = WWS_NATIVE_IMAGE;
    c->policy_mode = 0;
    c->event_mask = 0;                    /* no interrupts: every DMA here completes at once */
    w->ctx = c;
    w->spu_num = spu_num;
    return w;
}
void wws_worker_set_spu_num(wws_worker* w, uint32_t spu_num) { w->spu_num = spu_num; }
struct spu_context* wws_worker_ctx(wws_worker* w) { return w->ctx; }
struct spu_context* wws_worker_vctx(wws_worker* w) { return w->vctx; }

/* What the policy module's start (0x2B60) leaves in the local store that a job can see. */
static void pm_template(wws_worker* w)
{
    spu_context* c = w->ctx;
    memcpy(c->ls + 0xA00, vm_base + WWS_PM_EA, WWS_PM_SIZE);
    WSPLAT(c, 0x0, 0x30014580u);                       /* the interrupt vector the module plants */
    WSPLAT(c, LS_CANARY, 0x71077345u);
    WSPLAT(c, LS_CLAIMSLOT, 0);
    WSPLAT(c, LS_PREVSLOT, 2);
    WSPLAT(c, 0x14A0, 0);
    WSPLAT(c, 0xD80, 0xB00); WSPLAT(c, 0xDD0, 0); WSPLAT(c, 0xDC0, 0); WSPLAT(c, 0xD90, 0); WSPLAT(c, 0xDB0, 0);
    WSPLAT(c, LS_STORESLOT, 0xFFFFFFFFu);
    WSPLAT(c, LS_RUNSLOT, 0xFFFFFFFFu);
    w->pm_loaded = 1;
}

/* ---- DMA through the context's MFC (the engine's own semantics: lists, overlay notes) ---- */

/* PS3_WWS_DMA_DIRECT (fps3 round 5; default 0 = off, dma() makes its six channel writes through spu_wrch as before; read once, at the
 * first DMA). =1: when spu_chfront_direct_ok() says spu_wrch's front would take every one of the six writes itself, dma() stores the
 * five parameters into the context and calls spu_mfc_cmd once, which is what those six calls end in; otherwise (the job recorder is
 * on, the front is off, the command is not on the direct path) it makes the six calls as before. Runs on the pool threads and on the
 * main thread while it runs jobs; each thread's context is its own. */
static int s_dma_direct = -1;
static __attribute__((noinline, cold)) int dma_direct_init(void)
{
    const char* e = getenv("PS3_WWS_DMA_DIRECT");
    const int on = e && e[0] == '1';
    __atomic_store_n(&s_dma_direct, on, __ATOMIC_RELAXED);
    return on;
}
static inline int dma_direct_enabled(void)
{
    const int on = __atomic_load_n(&s_dma_direct, __ATOMIC_RELAXED);
    return __builtin_expect(on >= 0, 1) ? on : dma_direct_init();
}
static void dma(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size, uint32_t tag, uint32_t cmd)
{
    if (dma_direct_enabled() && spu_chfront_direct_ok()) {
        c->mfc_lsa = lsa;
        c->mfc_eah = 0;
        c->mfc_eal = ea;
        c->mfc_size = size;
        c->mfc_tag = tag & 0x1F;
        spu_mfc_cmd(c, cmd);
        return;
    }
    WR(c, MFC_LSA, lsa);
    WR(c, MFC_EAH, 0);
    WR(c, MFC_EAL, ea);
    WR(c, MFC_Size, size);
    WR(c, MFC_TagID, tag);
    WR(c, MFC_Cmd, cmd);
}
static void dma_wait_all(spu_context* c)
{
    WR(c, MFC_WrTagMask, 0xFFFFFFFFu);
    WR(c, MFC_WrTagUpdate, 2);
    (void)spu_rdch(c, MFC_RdTagStat);
}

/* PS3_WWS_NATIVE_RESIDENT (fps3 round 6; default 0 = off, today's staging; read once, at the first job). k > 0 (wws_runner.c keeps up to k
 * workers per executor thread, one per job module) also turns on the two shortcuts below. Both leave every byte of the local store and
 * every channel field a job can see as the full code leaves it; check mode (PS3_WWS_NATIVE_CHECK) compares the local store. */
static int s_lean = -1;
static __attribute__((noinline, cold)) int lean_init(void)
{
    const char* e = getenv("PS3_WWS_NATIVE_RESIDENT");
    const int on = e && atoi(e) > 0;
    __atomic_store_n(&s_lean, on, __ATOMIC_RELAXED);
    return on;
}
static inline int lean_enabled(void)
{
    const int on = __atomic_load_n(&s_lean, __ATOMIC_RELAXED);
    return __builtin_expect(on >= 0, 1) ? on : lean_init();
}

/* The wait for the staging's DMA (before RunJob). Every DMA here completes at once, so the three channel writes only (re)state what the
 * context already says when: no DMA list was issued for this job and none is parked (list_stall_mask), the tag mask and the last tag
 * status are already all ones (the wait of the job before left them so), no event is enabled (the wait would raise the tag event), and
 * spu_wrch's front takes the writes itself (no recorder or trace between them). Then the wait changes nothing and is not made. */
static __attribute__((noinline)) void staging_wait(spu_context* c, uint32_t list_dma_issued)
{
    if (lean_enabled() && !list_dma_issued && c->mfc_tag_mask == 0xFFFFFFFFu && c->mfc_tag_status == 0xFFFFFFFFu && c->event_mask == 0 &&
        c->list_stall_mask == 0 && spu_chfront_direct_ok()) {
        __atomic_add_fetch(&s_wait_skipped, 1, __ATOMIC_RELAXED);
        return;
    }
    dma_wait_all(c);
}

/* The job module a code buffer's header names. spu_overlay_match_sig depends on the 16 header bytes alone, so a worker that sees the
 * header it matched last returns that module (a hit is a module of 200 or more: the table of signatures only grows, and a miss is
 * never remembered). */
static __attribute__((noinline)) int overlay_for(wws_worker* w, const uint8_t* hdr)
{
    if (!lean_enabled()) return spu_overlay_match_sig(hdr);
    if (w->sig_ovl && memcmp(hdr, w->sig, sizeof w->sig) == 0) return w->sig_ovl;
    const int ovl = spu_overlay_match_sig(hdr);
    if (ovl >= 200) { memcpy(w->sig, hdr, sizeof w->sig); w->sig_ovl = ovl; }
    return ovl;
}

/* ---- the command list (0x1AE8 and its handlers), for ONE job in load slot `L` -------------- */
typedef struct stage_state {
    uint32_t L, prev, code_lsa, params, set_ptr, done;
    uint32_t reused;           /* a shareable buffer was kept (no load): its size field is the earlier job's */
    uint32_t list_dma;         /* (round 6) a DMA list was issued for this job */
    uint32_t code_load_bytes;  /* (round 6) bytes of code image this job loaded (a plain load into set 0); 0 = none */
    const char* why;
} stage_state;

/* 0x1B50 kReserveBufSet */
static int cmd_reserve(wws_worker* w, stage_state* st, uint32_t F, uint32_t D)
{
    spu_context* c = w->ctx;
    const uint32_t set = (F >> 5) & 15;
    const uint32_t first = D >> 24, ppb = (D >> 16) & 0xFF, nb = (D >> 8) & 0xFF;
    const uint32_t next = L32(c, LS_NEXTBUF), freeb = L32(c, LS_FREEBUFS);
    pgmask m; pg_range(&m, first, ppb * nb);
    if (pg_overlap(c, LS_PG_RES, &m)) { st->why = "ReserveBufSet: pages already reserved"; return 0; }
    if (nb > freeb) { st->why = "ReserveBufSet: out of buffers"; return 0; }
    pg_or(c, LS_PG_RES, &m);
    W32(c, LS_SETS + st->L * 64 + set * 4, (D & 0xFFFFFF00u) | 0x8000u | (next & 0xFF));
    for (uint32_t i = 0; i < nb; i++) {                /* each buffer: free, owned by this set */
        W32(c, LS_BUFS + (next + i) * 8, 0x80000000u);
        W32(c, LS_BUFS + (next + i) * 8 + 4, set);
    }
    WSPLAT(c, LS_NEXTBUF, next + nb);
    WSPLAT(c, LS_FREEBUFS, freeb - nb);
    return 1;
}

/* 0x1C28 kUseBuffer (the paths this game's descriptors use: load / list load / no load, shareable) */
static int cmd_use(wws_worker* w, stage_state* st, uint32_t F, uint32_t D)
{
    spu_context* c = w->ctx;
    const uint32_t set = (F >> 5) & 15, lb = F & 31;
    if (F & 0x10000u) { st->why = "UseBuffer: the 'already placed' form"; return 0; }
    const uint32_t S = L32(c, LS_SETS + st->L * 64 + set * 4);
    if (!S) { st->why = "UseBuffer: set not reserved"; return 0; }
    const uint32_t first = S >> 24, ppb = (S >> 16) & 0xFF, nb = (S >> 8) & 0x7F, fbi = S & 0xFF;
    /* the least recently used free physical buffer: in a fresh row, the first free one */
    uint32_t p = 0xFF;
    for (uint32_t j = 0; j < nb; j++) if (L32(c, LS_BUFS + (fbi + j) * 8) & 0x80000000u) { p = j; break; }
    if (p == 0xFF) { st->why = "UseBuffer: no free buffer"; return 0; }
    const uint32_t page = first + ppb * p, ent = LS_BUFS + (fbi + p) * 8;
    const uint32_t size16 = (F >> 18) & 0x3FFF;
    const uint32_t e1 = (D & ~15u) | (L32(c, ent + 4) & 15);
    uint32_t e_size16 = size16;   /* a reused buffer keeps the size it was loaded with */
    /* A load has to fit the pages of its buffer. The module does not look: a longer one runs over the next buffer, the
     * manager's own pages, and past the end of the local store into its start. No game descriptor does this. */
    if ((F & 0x8000u) && (F & 0x4000u) && ((size16 << 4) + ((D & 7) << 4)) > (ppb << 10)) { st->why = "UseBuffer: DMA list larger than its buffer"; return 0; }
    if ((F & 0x8000u) && !(F & 0x4000u) && (size16 << 4) > (ppb << 10)) { st->why = "UseBuffer: load larger than its buffer"; return 0; }
    const uint32_t set_bit = 1u << set;
    if (F & 0x8000u) {
        const uint32_t tag = 1;                        /* kLoadJob_readBuffers */
        const uint32_t lsa = page << 10;
        cached_buf* cb = &w->cache[set];
        const int share = (F & 0x2000u) != 0;
        /* (fp3d) The module keeps a shareable buffer only from the job right before it: it looks for it in the previous slot's
         * rows, and those are the rows of the job just run. A buffer from two or more jobs back is loaded again. The cache has
         * to say the same: the jobs in between own other pages (reserved ones too, which they write at run time without a
         * UseBuffer that this code would see), and the memory the buffer came from may have changed. Check mode then shows
         * "job pages differ" for a kept buffer (console run 148: one job in 365,627; the cause there is inferred, not seen). */
        if (share && !(F & 0x4000u) && (w->cached_sets & set_bit) && cb->job + 1 == w->job_count && cb->ea == (D & ~15u) && cb->first_page == first &&
            cb->ppb == ppb && size16 <= cb->size16 && p == 0) {
            __atomic_add_fetch(&s_reuse, 1, __ATOMIC_RELAXED);   /* the module's shareable reuse: no load */
            e_size16 = cb->size16;
            cb->job = w->job_count;                            /* kept by this job: the next one may keep it in turn */
            st->reused = 1;
        } else {
            w->cached_sets &= ~set_bit;
            if (F & 0x4000u) {                         /* a DMA list: fetch the list, then gather */
                const uint32_t list_bytes = size16 << 4;
                const uint32_t lls = ((page + ppb) << 10) - list_bytes - ((D & 7) << 4);
                st->list_dma = 1;
                dma(c, lls, D & ~15u, list_bytes, tag, 0x40);
                WR(c, MFC_LSA, lsa);
                WR(c, MFC_EAL, lls);
                WR(c, MFC_Cmd, 0x45);                  /* GETLB (size and tag as above) */
            } else {
                uint32_t left = size16 << 4, at = lsa, ea = D & ~15u;
                for (;;) {                             /* 16 KB pieces, as the module issues them */
                    const uint32_t n = left < 16384u ? left : 16384u;
                    dma(c, at, ea, n, tag, 0x40);
                    at += n; ea += n; left -= n;
                    if (n < 16384u) break;
                }
                if (set == 0) {
                    __atomic_add_fetch(&s_loads, 1, __ATOMIC_RELAXED);
                    st->code_load_bytes += size16 << 4;
                }
            }
            if (share && !(F & 0x4000u) && p == 0) {
                cb->ea = D & ~15u; cb->size16 = size16; cb->first_page = first; cb->ppb = ppb; cb->job = w->job_count;
                w->cached_sets |= set_bit;
            }
        }
    } else {
        w->cached_sets &= ~set_bit;                       /* the pages hold something else now */
    }
    /* any cached buffer of ANOTHER set whose pages this buffer covers is gone */
    for (uint32_t candidates = w->cached_sets & ~set_bit; candidates; candidates &= candidates - 1) {
        const unsigned k = __builtin_ctz(candidates);
        const cached_buf* o = &w->cache[k];
        if (o->first_page < page + ppb && page < o->first_page + o->ppb) w->cached_sets &= ~(1u << k);
    }
    const uint32_t e0 = 0x08000000u | ((F & 0x3000u) << 17) | (e_size16 << 8) | (w->job_count & 0xFF);
    W32(c, ent, e0);
    W32(c, ent + 4, e1);
    c->ls[LS_MAP + fbi + lb] = (uint8_t)p;
    pgmask m; pg_range(&m, page, ppb);
    pg_or(c, LS_PG_USED, &m);
    if (F & 0x3000u) {
        pg_or(c, LS_PG_SHARE, &m);
        const uint32_t r = LS_REC + st->L * 32;
        W32(c, r + 4, L32(c, r + 4) | 0xFFFFu);
    }
    return 1;
}

/* 0x2158 kUnreserveBufSets */
static int cmd_unreserve(wws_worker* w, stage_state* st, uint32_t F, uint32_t D)
{
    spu_context* c = w->ctx;
    (void)F;
    /* The module's loop is a do-while over the set mask: an empty mask runs it once on a set index of -1 and clears pages
     * from a bogus row (the manager's own stack pages in the reserved mask). No descriptor has one; the module does it. */
    if (!(D & 0xFFFFu)) { st->why = "UnreserveBufSets: empty set mask"; return 0; }
    for (uint32_t k = 0; k < 16; k++) {
        if (!(D & (1u << k))) continue;
        const uint32_t a = LS_SETS + st->L * 64 + k * 4, S = L32(c, a);
        /* a set that is not reserved has no page range: the module's mask arithmetic on an empty range clears the wrong pages */
        if (!(S & 0x8000u)) { st->why = "UnreserveBufSets: set not reserved"; return 0; }
        const uint32_t first = S >> 24, ppb = (S >> 16) & 0xFF, nb = (S >> 8) & 0x7F;
        W32(c, a, S & ~0x8000u);
        pgmask m; pg_range(&m, first, nb * ppb);
        pg_clr(c, LS_PG_RES, &m);
    }
    return 1;
}

/* 0x21F8 kReqDepDec */
static int cmd_depdec(wws_worker* w, stage_state* st, uint32_t F, uint32_t D)
{
    spu_context* c = w->ctx;
    (void)F;
    const uint32_t r = LS_REC + st->L * 32, n = L32(c, r + 12);
    if (n >= 4) { st->why = "ReqDepDec: more than 4"; return 0; }
    W32(c, r + 16 + n * 4, D);
    W32(c, r + 12, n + 1);
    return 1;
}

/* 0x2244 kRunJob (its own set/buffer fields name the code buffer) */
static int cmd_run(wws_worker* w, stage_state* st, uint32_t F, uint32_t next_ptr)
{
    spu_context* c = w->ctx;
    const uint32_t set = (F >> 5) & 15, lb = F & 31;
    const uint32_t sa = LS_SETS + st->L * 64 + set * 4, S = L32(c, sa);
    const uint32_t first = S >> 24, ppb = (S >> 16) & 0xFF, fbi = S & 0xFF;
    /* (the unreserve that precedes RunJob has cleared the set's reserved flag: a set that was never reserved is all zeros) */
    if (!S) { st->why = "RunJob: set never reserved"; return 0; }
    const uint32_t p = c->ls[LS_MAP + fbi + lb];
    if (p == 0xFF) { st->why = "RunJob: code buffer not in use"; return 0; }
    st->code_lsa = (first + ppb * p) << 10;
    st->params = next_ptr + (next_ptr & 8);
    st->set_ptr = sa;
    return 1;
}

static int stage_commands(wws_worker* w, stage_state* st, uint32_t len)
{
    spu_context* c = w->ctx;
    for (uint32_t ptr = LS_CMDS; ptr + 8 <= LS_CMDS + len; ptr += 8) {
        const uint32_t F = L32(c, ptr), D = L32(c, ptr + 4);
        if (!F) continue;
        const uint32_t cmd = (F >> 9) & 7;
        int ok = 1;
        switch (cmd) {
        case 1: ok = cmd_reserve(w, st, F, D); break;
        case 2: ok = cmd_use(w, st, F, D); break;
        case 3: ok = cmd_unreserve(w, st, F, D); break;
        case 4: ok = cmd_depdec(w, st, F, D); break;
        case 5:
            ok = cmd_run(w, st, F, ptr + 8);
            if (ok) { st->done = 1; return 1; }        /* RunJob stays in place, the parameters follow it */
            break;
        default: st->why = "command list ends without RunJob"; return 0;
        }
        if (!ok) return 0;
        W32(c, ptr, 0); W32(c, ptr + 4, 0);           /* an executed command is zeroed */
    }
    st->why = "no RunJob in the command list";
    return 0;
}

/* ---- check mode: the policy module's own command executor as the reference ------------------ */
static void pm_exec_driver(spu_context* c)
{
    void (*fn)(spu_context*) = spu_lookup(0x1AE8, WWS_PM_IMAGE);
    c->gpr[0] = U(0x3FF00u);
    c->pc = 0x1AE8;
    c->host_depth++;
    fn(c);
    spu_drain_call(c, 0x3FF00u);
    c->host_depth--;
    c->tramp_fn = 0;
}
/* The lifted policy module executes the command list in `x` (image 3, as the SPURS kernel would call it). 0 = it finished
 * all of them (it returns 1 in r3), else the reason. The context's image id, policy mode and interrupt state are left as
 * the module needs them: a caller that goes on with the context sets them back. */
static const char* pm_exec_on(spu_context* x, const stage_state* st)
{
    if (!spu_lookup(0x1AE8, WWS_PM_IMAGE)) return "the lifted policy module has no command executor at 0x1AE8";
    x->gpr[3] = U(st->prev); x->gpr[4] = U(st->L); x->gpr[5] = U(LS_CMDS);
    x->gpr[1] = U(LS_STACK_TOP);
    x->image_id = WWS_PM_IMAGE; x->policy_mode = 1; x->event_mask = 0; x->int_enable = 0;
    const int ovl = x->resident_ovl;
    x->resident_ovl = 0;                               /* no job module is resident while the policy module runs */
    const int halted = spu_run_with_halt(pm_exec_driver, x);
    x->resident_ovl = ovl;
    return halted || x->gpr[3]._u32[0] != 1 ? "the policy module did not finish the commands" : NULL;
}
/* 0 = the two stagings agree on everything a job can see (or check mode went off), 1 = they differ and the module did not
 * finish its list, 2 = they differ and the module's store is complete (the caller runs the job on it). */
static int verify_stage(wws_worker* w, const stage_state* st, const wws_job* j)
{
    spu_context* v = w->vctx;
    spu_context* c = w->ctx;
    const char* pm_bad = pm_exec_on(v, st);
    if (pm_bad && !strstr(pm_bad, "did not finish")) { s_verify = 0; fprintf(stderr, "[wws] VERIFY: %s: check mode off\n", pm_bad); return 0; }
    dma_wait_all(v);                                   /* both sides' loads are in before anything is compared */
    dma_wait_all(c);
    /* compare what the job can see: its pages, the buffer tables, the job context words */
    static const struct { uint32_t lo, hi; const char* what; } R[] = {
        { 0x4000, LS_CANARY, "job pages" }, { LS_SETS, LS_SETS + 64, "buffer sets" },
        { LS_BUFS, LS_BUFS + 256, "buffers" }, { LS_MAP, LS_MAP + 32, "buffer map" },
        { LS_PG_USED, LS_PG_USED + 32, "used pages" }, { LS_PG_SHARE, LS_PG_SHARE + 32, "shareable pages" },
        { LS_PG_RES, LS_PG_RES + 32, "reserved pages" }, { LS_REC, LS_REC + 32, "record" },
        { LS_CODE, LS_CODE + 4, "code address" }, { LS_PARAMS, LS_PARAMS + 4, "parameter pointer" },
    };
    const char* bad = pm_bad;
    uint32_t at = 0;
    for (size_t i = 0; i < sizeof R / sizeof R[0] && !bad; i++)
        for (uint32_t a = R[i].lo; a < R[i].hi; a++) {
            if (a >= 0x4000 && (w->cached_sets & 1u) && (a >> 10) >= w->cache[0].first_page &&
                (a >> 10) < w->cache[0].first_page + w->cache[0].ppb) continue;   /* a reused code buffer */
            uint8_t m = 0xFF;
            /* A kept buffer's entry has the earlier job's size (the module stages here with no earlier job: it loads and
             * records this one's): the size bits of the entry's first word are not compared. */
            if (st->reused && a >= LS_BUFS && a < LS_BUFS + 256) { const uint32_t o = (a - LS_BUFS) & 7; m = o == 1 ? 0xC0 : o == 2 ? 0 : 0xFF; }
            if ((c->ls[a] ^ v->ls[a]) & m) { bad = R[i].what; at = a; break; }
        }
    __atomic_add_fetch(&s_verified, 1, __ATOMIC_RELAXED);
    if (bad) {
        const uint64_t n = __atomic_add_fetch(&s_verify_bad, 1, __ATOMIC_RELAXED);
        if (n <= 20)
            fprintf(stderr, "[wws] VERIFY: job %08X:%u #%u desc %08X: %s differ at LS 0x%05X (native %02X, policy module %02X)\n",
                    j->ctrl_ea, j->slot, j->index, j->desc_ea, bad, at, c->ls[at], v->ls[at]);
        return pm_bad ? 1 : 2;
    }
    return 0;
}

/* ---- run one job --------------------------------------------------------------------------- */
static void job_driver(spu_context* c)
{
    const uint32_t entry = c->gpr[5]._u32[0];
    c->gpr[0] = U(WWS_JOB_RET_LS);
    c->int_enable = 1;
    c->pc = entry;
    c->host_depth++;
    spu_indirect_branch(c);
    spu_drain_call(c, WWS_JOB_RET_LS);
    c->host_depth--;
    c->tramp_fn = 0;
}

/* What the policy module's claim (0x2FB8) and command fetch leave in the local store for one job in load slot L: the
 * kernel words, the record, fresh buffer rows and page masks, and the command list at LS_CMDS. Called again, unchanged,
 * before a fallback to the module's own executor (everything below is rewritten, the command list is fetched again). */
static void stage_prepare(wws_worker* w, const wws_job* j, uint32_t len, uint32_t L, uint32_t prev)
{
    spu_context* c = w->ctx;
    /* the kernel words and the claim (0x2FB8): record, fresh rows for the load slot */
    WQ(c, 0x1C0, 0, j->spurs_ea, w->spu_num, 0x1F);
    WQ(c, 0x1D0, 0, WWS_PM_EA, 0, j->wid);
    WQ(c, LS_JOBCTX, w->spu_num, 0x1F, 0, j->spurs_ea);
    WQ(c, LS_WID, j->wid, 0, WWS_PM_EA, 0);
    WQ(c, LS_CTRL, j->ctrl_ea, 0, WWS_PM_EA, 0);
    WQ(c, LS_CLAIM_E, j->entry_hi, j->desc_ea, j->pair_hi, j->pair_lo);
    WQ(c, LS_CLAIM_C, j->index, 0, 0, 0);
    WQ(c, LS_CLAIM_S, j->slot, 0, 0, 0);
    WSPLAT(c, LS_LOADSLOT, L);
    WSPLAT(c, LS_CLAIMSLOT, (L + 1) % 3);
    WSPLAT(c, LS_NEXTBUF, L * 32);
    WSPLAT(c, LS_FREEBUFS, 32);
    WSPLAT(c, LS_JOBCNT, w->job_count);
    WQ(c, LS_REC + L * 32, j->ctrl_ea | j->slot, 0, j->index, 0);
    WQ(c, LS_REC + L * 32 + 16, 0, 0, 0, 0);
    memset(c->ls + LS_SETS + L * 64, 0, 64);
    memset(c->ls + LS_BUFS + L * 256, 0, 256);
    memset(c->ls + LS_MAP + L * 32, 0xFF, 32);
    memset(c->ls + LS_SETS + prev * 64, 0, 64);        /* no previous job to share buffers with */
    memset(c->ls + LS_BUFS + prev * 256, 0, 256);
    memset(c->ls + LS_MAP + prev * 32, 0xFF, 32);
    /* page masks: the manager's own pages (0..15 and the stack 248..255) */
    {
        pgmask base; memset(&base, 0, sizeof base);
        base.b[0] = base.b[1] = 0xFF; base.b[31] = 0xFF;
        memcpy(c->ls + LS_PG_USED, base.b, 32);
        memset(c->ls + LS_PG_SHARE, 0, 32);
        memcpy(c->ls + LS_PG_RES, base.b, 32);
    }
    WQ(c, LS_LOADSTATE, j->entry_hi, j->desc_ea, j->pair_hi, j->pair_lo);   /* kReadCommands */
    dma(c, LS_CMDS, j->desc_ea, len, 0, 0x40);        /* the command list */
    WQ(c, LS_LOADSTATE, 2, 0, 0, 0);                   /* kExecuteCommands */
}

/* What RunJob leaves for the job: the buffer-set array it names, the code address, the parameter pointer. */
static void stage_publish(spu_context* c, const stage_state* st)
{
    WSPLAT(c, LS_SETPTR, st->set_ptr);
    WQ(c, LS_CODE, st->code_lsa, 0, 0, 0);
    WSPLAT(c, LS_PARAMS, st->params);
}

/* (round 6) count the code image this job loaded under the module it turned out to be */
static __attribute__((noinline)) void note_code_load(const stage_state* st, int module)
{
    if (!st->code_load_bytes) return;
    __atomic_add_fetch(&s_mod_loads[module & 255], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_mod_load_bytes[module & 255], st->code_load_bytes, __ATOMIC_RELAXED);
}

static volatile uint64_t s_fallbacks;
static volatile long s_fallback_logged;
void wws_native_fallbacks(uint64_t* n) { *n = __atomic_load_n(&s_fallbacks, __ATOMIC_RELAXED); }

void wws_native_run(wws_worker* w, const wws_job* j, wws_result* out)
{
    spu_context* c = w->ctx;
    memset(out, 0, sizeof *out);
    if (w->scrub) {
        /* The last job was staged by the policy module itself, which runs whatever the list says (a load longer than its
         * buffer overwrites the module image and the manager's pages): start from the store a new worker has. */
        memset(c->ls, 0, SPU_LS_SIZE);
        w->pm_loaded = 0;
        w->scrub = 0;
    }
    if (!w->pm_loaded) pm_template(w);
    const uint32_t L = 0, prev = 2;
    stage_state st; memset(&st, 0, sizeof st); st.L = L; st.prev = prev;
    const uint32_t len = (j->entry_hi >> 16) & 511;
    if (!len || len > 0x400 || (j->desc_ea & 15)) { out->why = "bad entry"; return; }
    w->job_count++;
    stage_prepare(w, j, len, L, prev);
    const int chk = s_verify > 0 && (w->job_count % (uint32_t)s_verify) == 0;
    if (chk) {
        if (!w->vctx) w->vctx = ctx_alloc(c->spu_id + 0x100);
        memcpy(w->vctx->ls, c->ls, SPU_LS_SIZE);
    }
    if (stage_commands(w, &st, len)) {
        stage_publish(c, &st);
        if (chk && s_verify && verify_stage(w, &st, j) == 2) {
            /* check mode: the policy module's staging is the reference. The job runs on its store, not the C one. */
            memcpy(c->ls, w->vctx->ls, SPU_LS_SIZE);
            st.code_lsa = L32(c, LS_CODE); st.params = L32(c, LS_PARAMS); st.set_ptr = L32(c, LS_SETPTR);
            w->cached_sets = 0;
            w->scrub = 1;
            const uint64_t n = __atomic_add_fetch(&s_verify_adopted, 1, __ATOMIC_RELAXED);
            if (n <= 8)
                fprintf(stderr, "[wws] VERIFY: job %08X:%u #%u desc %08X runs on the policy module's staging (the native staging differed)\n",
                        j->ctrl_ea, j->slot, j->index, j->desc_ea);
        }
    } else {
        /* A command list the C staging does not take (a form no descriptor of this game has used so far): the lifted
         * policy module stages it, on this very context, as the SPURS path would. Counted, logged (first 8). The job
         * then runs exactly as after the C staging; nothing is dropped. */
        const char* why = st.why;
        st.list_dma = 1;                               /* the policy module's own lists are not tracked: the wait below is made */
        w->scrub = 1;
        w->cached_sets = 0;
        dma_wait_all(c);                               /* the loads the C staging started before it declined */
        stage_prepare(w, j, len, L, prev);
        dma_wait_all(c);
        const char* bad = pm_exec_on(c, &st);
        c->image_id = WWS_NATIVE_IMAGE; c->policy_mode = 0; c->event_mask = 0; c->int_enable = 0;
        if (bad) { out->why = bad; return; }
        st.code_lsa = L32(c, LS_CODE); st.params = L32(c, LS_PARAMS); st.set_ptr = L32(c, LS_SETPTR);
        __atomic_add_fetch(&s_fallbacks, 1, __ATOMIC_RELAXED);
        if (__atomic_add_fetch(&s_fallback_logged, 1, __ATOMIC_RELAXED) <= 8)
            fprintf(stderr, "[wws] staging fallback: job %08X:%u #%u desc %08X was staged by the policy module's own command "
                    "executor (C staging: %s)\n", j->ctrl_ea, j->slot, j->index, j->desc_ea, why ? why : "?");
    }
    for (int k = 0; k < 4; k++) W32(c, LS_R4 + 4 * k, L32(c, LS_CLAIM_E + 4 * k) >> 28);
    staging_wait(c, st.list_dma);
    /* ChangeLoadToRunJob (0x3148) */
    WSPLAT(c, LS_JOBSTATE, 1);
    WSPLAT(c, LS_LOADSLOT, 0xFFFFFFFFu);
    WSPLAT(c, LS_RUNSLOT, L);
    WQ(c, LS_LOADSTATE, 0, 0xFFFFFFFFu, 0, 0);
    memcpy(c->ls + LS_AUDIT, c->ls + 0xDC0, 16);
    memcpy(c->ls + LS_RECCOPY, c->ls + LS_REC + L * 32, 16);
    {
        const uint32_t r = LS_REC + L * 32;
        WQ(c, LS_JOBCTX1, (j->wid << 16) | L32(c, r + 8), L32(c, r + 12),
           0x5B00008Eu | L32(c, r), L32(c, r + 4));
    }
    if (st.code_lsa < 0x4000 || st.code_lsa > LS_CANARY - 0x100 || (st.code_lsa & 15)) { out->why = "RunJob names no usable code address"; return; }
    const uint32_t entry = st.code_lsa + L32(c, st.code_lsa + 0x10);
    if (entry < 0x4000 || entry >= LS_CANARY || (entry & 3)) { out->why = "the job code's entry offset is outside the local store"; return; }
    {
        const int ovl = overlay_for(w, c->ls + st.code_lsa);
        if (ovl >= 200 && ovl != c->resident_ovl) { c->resident_ovl = ovl; c->ib_gen++; }
        else if (ovl < 200) c->resident_ovl = 0;
    }
    out->module = c->resident_ovl;
    note_code_load(&st, out->module);
    if (c->resident_ovl < 200) { out->why = "the job code is no known job module"; return; }
    /* the registers the job reads (and the ones the module leaves there for it) */
    c->gpr[1]._u32[0] = LS_STACK_TOP; c->gpr[1]._u32[1] = 0x1980; c->gpr[1]._u32[2] = 0; c->gpr[1]._u32[3] = 0;
    c->gpr[2]._u32[0] = 0x00010405u; c->gpr[2]._u32[1] = 0x08090C0Du; c->gpr[2]._u32[2] = 0x00010405u; c->gpr[2]._u32[3] = 0x08090C0Du;
    for (int k = 0; k < 4; k++) c->gpr[3]._u32[k] = LS_JOBCTX;
    for (int k = 0; k < 4; k++) c->gpr[4]._u32[k] = L32(c, LS_R4 + 4 * k);
    c->gpr[5] = U(entry);
    c->stop_code = 0;
    c->status = SPU_STATUS_RUNNING;
#if defined(__SWITCH__)
    const int capture = out->module == 204 &&
        job204_capture_begin(c, j->ctrl_ea, j->slot, j->index, j->desc_ea, len,
                             st.params <= SPU_LS_SIZE - 4 ? L32(c, st.params) : 0);
#endif
    const int halted = spu_run_with_halt(job_driver, c);
    if (halted || (c->pc & SPU_LS_MASK) != WWS_JOB_RET_LS) {
#if defined(__SWITCH__)
        if (capture) job204_capture_end(c, 0);
#endif
        out->why = "the job did not return";
        return;
    }
    dma_wait_all(c);                                   /* the job's own PUTs */
#if defined(__SWITCH__)
    if (capture) job204_capture_end(c, 1);
    if (__builtin_expect(wws_job204_direct_shadow != NULL, 0) && st.params <= SPU_LS_SIZE - 4)
        wws_job204_direct_shadow->destination_matches = L32(c, st.params) == wws_job204_direct_shadow->out_ea;
#endif
    /* the job is done (0x3230): unreserve what is still reserved, retire its buffers (0x32E8) */
    WSPLAT(c, LS_RUNSLOT, 0xFFFFFFFFu);
    WSPLAT(c, LS_PREVSLOT, L);
    WSPLAT(c, LS_JOBSTATE, 0);
    for (uint32_t k = 0; k < 16; k++) {
        const uint32_t a = LS_SETS + L * 64 + k * 4, S = L32(c, a);
        if (!(S & 0x8000u)) continue;
        W32(c, a, S & ~0x8000u);
        pgmask m; pg_range(&m, S >> 24, ((S >> 8) & 0x7F) * ((S >> 16) & 0xFF));
        pg_clr(c, LS_PG_RES, &m);
    }
    uint32_t retired_tags = 0;
    for (uint32_t i = L * 32; i < L * 32 + 32; i++) {
        const uint32_t e0 = L32(c, LS_BUFS + i * 8);
        const uint32_t tag = (e0 >> 22) & 31;
        if ((e0 & 0x80000000u) || !(e0 & 0x08000000u) || !tag) continue;
        retired_tags |= SHL(1, tag);
    }
    if (retired_tags)
        for (int k = 0; k < 4; k++) W32(c, LS_TAGS + 4 * k, L32(c, LS_TAGS + 4 * k) & ~retired_tags);
    WSPLAT(c, LS_STORESLOT, 0xFFFFFFFFu);
    {
        const uint32_t r = LS_REC + L * 32, n = L32(c, r + 12);
        out->n_deps = n > 4 ? 4 : n;
        for (uint32_t k = 0; k < out->n_deps; k++) out->dep_ea[k] = L32(c, r + 16 + 4 * k);
    }
    __atomic_add_fetch(&s_jobs, 1, __ATOMIC_RELAXED);
    out->ok = 1;
}

#if defined(__SWITCH__)
enum {
    EMPTY_204_ACTIVE = 1,
    EMPTY_204_SHADOW = 2,
    EMPTY_204_WARMUP = 256,
    EMPTY_204_SHADOW_INTERVAL = 64,
    DIRECT_204_WARMUP = 256,
    DIRECT_204_SHADOW_INTERVAL = 64,
    /* Entry 18FF0 and wrapper 13E48 reserve 0x60 and 0xB0 bytes before main. */
    DIRECT_204_CARRY_LSA = LS_STACK_TOP - 0x60 - 0xB0 - 0x9B0,
};

static int s_empty_204_mode;
static int s_direct_204_mode;
#if PS3_SPU_XFER_LEAN
static int s_direct_204_preflight;
#endif
static uint64_t s_empty_204_examined, s_empty_204_candidates, s_empty_204_verified;
static uint64_t s_empty_204_mismatch, s_empty_204_skipped;
static uint64_t s_direct_204_candidates, s_direct_204_verified, s_direct_204_mismatch, s_direct_204_run;
_Thread_local job204_empty_shadow* wws_job204_shadow;
_Thread_local job204_direct_shadow* wws_job204_direct_shadow;
static const uint8_t s_empty_204_zero[WWS_JOB204_RESULT_SIZE];

void job204_empty_shadow_command(spu_context* c, uint32_t command)
{
    job204_empty_shadow* shadow = wws_job204_shadow;
    command &= 0xFF;
    if (command == 0xB0 || command == 0xB4 || command == 0xB8) shadow->unexpected_write = 1;
    if ((command & 0xE0) != 0x20) return;
    ++shadow->puts;
    const uint32_t lsa = c->mfc_lsa & SPU_LS_MASK;
    if (command != 0x20 || c->mfc_eah || c->mfc_eal != shadow->output_ea ||
        c->mfc_size != WWS_JOB204_RESULT_SIZE || lsa > SPU_LS_SIZE - WWS_JOB204_RESULT_SIZE ||
        memcmp(c->ls + lsa, s_empty_204_zero, WWS_JOB204_RESULT_SIZE) != 0) shadow->unexpected_write = 1;
}

void wws_job204_configure(int empty_mode, int direct_mode, int staging_check)
{
    const char* native = getenv("PS3RECOMP_NATIVE_J204");
    const char* capture = getenv("PS3_JOB204_CAPTURE");
    if (!staging_check &&
        (!native || atoi(native) == 1) && (!capture || !atoi(capture)) &&
        !getenv("PS3RECOMP_J204_BREAK") && !getenv("J204_DEBUG")) {
        if (empty_mode == EMPTY_204_ACTIVE || empty_mode == EMPTY_204_SHADOW) s_empty_204_mode = empty_mode;
#if PS3_SPU_XFER_LEAN
        if (direct_mode == 1 || direct_mode == 2) s_direct_204_mode = direct_mode;
        const char* preflight = getenv("PS3_WWS_204_PREFLIGHT");
        s_direct_204_preflight = preflight && !strcmp(preflight, "1");
#endif
    }
    fprintf(stderr, "[j204-empty] mode %d (0 normal, 1 shortcut with shadow, 2 shadow only); requested %d\n",
            s_empty_204_mode, empty_mode);
    fprintf(stderr, "[j204-direct] mode %d (0 staged, 1 direct with shadow, 2 shadow only); requested %d\n",
            s_direct_204_mode, direct_mode);
}

void wws_job204_stats(void)
{
    if (s_empty_204_mode) fprintf(stderr, "[j204-empty] examined %llu candidates %llu verified %llu mismatch %llu skipped %llu\n",
            (unsigned long long)__atomic_load_n(&s_empty_204_examined, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&s_empty_204_candidates, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&s_empty_204_verified, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&s_empty_204_mismatch, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&s_empty_204_skipped, __ATOMIC_RELAXED));
    if (s_direct_204_mode) fprintf(stderr, "[j204-direct] candidates %llu verified %llu mismatch %llu published %llu\n",
            (unsigned long long)__atomic_load_n(&s_direct_204_candidates, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&s_direct_204_verified, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&s_direct_204_mismatch, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&s_direct_204_run, __ATOMIC_RELAXED));
}

static const uint8_t* read_job204_guest(void* memory, uint32_t ea, uint32_t size)
{
    return spu_native_ea_ok(ea, size) ? (const uint8_t*)memory + ea : NULL;
}

static void wws_retire_direct_204(wws_worker* w, uint32_t code_ea, wws_result* out)
{
    /* Only set 0 is shareable in this descriptor. A skipped job cannot establish a
     * new code-cache entry, but it can carry a preceding matching entry forward. */
    cached_buf* code = &w->cache[0];
    if ((w->cached_sets & 1u) && code->job == w->job_count && code->ea == code_ea &&
        code->first_page == 0x10 && code->ppb == 0x58 && code->size16 >= (0x56DCA400u >> 18)) {
        w->cached_sets = 1;
        code->job = w->job_count + 1;
    } else {
        w->cached_sets = 0;
    }
    ++w->job_count;
    *out = (wws_result){.ok = 1, .module = 204};
    __atomic_add_fetch(&s_jobs, 1, __ATOMIC_RELAXED);
}

static bool wws_complete_empty_204(wws_worker* w, const wws_job204_empty* job, wws_result* out)
{
    /* Use and restore reserved scratch for the compatibility PUT. */
    uint8_t* scratch = w->ctx->ls + LS_CMDS;
    uint8_t saved[WWS_JOB204_RESULT_SIZE];
    memcpy(saved, scratch, sizeof saved);
    memset(scratch, 0, sizeof saved);
    const int put = mfc_do_transfer_raw(w->ctx, LS_CMDS, job->output_ea, sizeof saved, 0x20);
    memcpy(scratch, saved, sizeof saved);
    if (put != 0) return false;
    wws_retire_direct_204(w, job->code_ea, out);
    __atomic_add_fetch(&s_empty_204_skipped, 1, __ATOMIC_RELAXED);
    return true;
}

#if PS3_SPU_XFER_LEAN
/* Return true after either direct publication or a normal run used as a shadow reference. */
static bool wws_try_direct_204(wws_worker* w, const wws_job* j, wws_result* out)
{
    if (!s_direct_204_mode || !spu_host_put_allowed(w->ctx) || !spu_dma_fast() ||
        __atomic_load_n(&s_direct_204_mismatch, __ATOMIC_ACQUIRE)) return false;
    wws_job204_inputs inputs;
    if (!wws_job204_decode(j->desc_ea, read_job204_guest, vm_base, &inputs)) return false;
    const uint8_t* image = read_job204_guest(vm_base, inputs.code_ea, 32);
    if (!image || spu_overlay_match_sig(image) != 204 || wws_job204_word(image + 16) != 0x14FF0)
        return false;

    _Alignas(16) uint8_t input[WWS_JOB204_INPUT_SIZE];
    _Alignas(16) uint8_t material[WWS_JOB204_MATERIAL_SIZE];
    _Alignas(16) uint8_t partition[WWS_JOB204_PARTITION_SIZE];
    if (s_direct_204_preflight) {
        spu_get_copy(material, inputs.material, JOB204_HEADER_BYTES);
        spu_get_copy(partition, inputs.partition, sizeof partition);
        if (!job204_direct_shape(material, partition)) {
            static _Thread_local unsigned rejected;
            if (!(++rejected & 0x3fffu))
                fprintf(stderr, "[j204-preflight] worker rejected=%u\n", rejected);
            return false;
        }
        spu_get_copy(input, inputs.input, sizeof input);
        spu_get_copy(material + JOB204_HEADER_BYTES, inputs.material + JOB204_HEADER_BYTES,
                     sizeof material - JOB204_HEADER_BYTES);
    } else {
        spu_get_copy(input, inputs.input, sizeof input);
        spu_get_copy(material, inputs.material, sizeof material);
        spu_get_copy(partition, inputs.partition, sizeof partition);
    }
    job204_render_product* product = job204_prepare_direct(input, material, partition);
    if (!product) return false;

    const uint64_t candidate = __atomic_add_fetch(&s_direct_204_candidates, 1, __ATOMIC_RELAXED);
    if (s_direct_204_mode == 1 && candidate % DIRECT_204_SHADOW_INTERVAL != 0 &&
        __atomic_load_n(&s_direct_204_verified, __ATOMIC_ACQUIRE) >= DIRECT_204_WARMUP &&
        !__atomic_load_n(&s_direct_204_mismatch, __ATOMIC_ACQUIRE)) {
        job204_publish_direct(product, w->ctx, inputs.output_ea, DIRECT_204_CARRY_LSA);
        wws_retire_direct_204(w, inputs.code_ea, out);
        __atomic_add_fetch(&s_direct_204_run, 1, __ATOMIC_RELAXED);
        return true;
    }

    job204_direct_shadow shadow = {
        .product = product, .out_ea = inputs.output_ea, .carry_lsa = DIRECT_204_CARRY_LSA,
    };
    wws_job204_direct_shadow = &shadow;
    wws_native_run(w, j, out);
    wws_job204_direct_shadow = NULL;
    const bool record_matches = job204_direct_result_matches(product, vm_base + inputs.output_ea);
    if (shadow.main_matches && shadow.destination_matches && record_matches &&
        out->ok && out->module == 204 && out->n_deps == 0) {
        __atomic_add_fetch(&s_direct_204_verified, 1, __ATOMIC_RELEASE);
    } else if (__atomic_fetch_add(&s_direct_204_mismatch, 1, __ATOMIC_ACQ_REL) == 0) {
        fprintf(stderr, "[j204-direct] shadow mismatch; disabling at manager %08X:%u #%u desc %08X "
                        "(builder %d, destination %d, record %d, module %d, dependencies %u)\n",
                j->ctrl_ea, j->slot, j->index, j->desc_ea, shadow.main_matches,
                shadow.destination_matches, record_matches, out->module, out->n_deps);
    }
    return true;
}
#endif

void wws_native_run_204(wws_worker* w, const wws_job* j, wws_result* out)
{
    wws_job204_empty empty;
    if (g_spu_jobrec_mode || !w->pm_loaded || w->scrub ||
        ((j->entry_hi >> 16) & 511) != WWS_JOB204_DESCRIPTOR_SIZE) {
        wws_native_run(w, j, out);
        return;
    }
#if PS3_SPU_XFER_LEAN
    if (wws_try_direct_204(w, j, out)) return;
#endif
    if (!s_empty_204_mode ||
        __atomic_load_n(&s_empty_204_mismatch, __ATOMIC_ACQUIRE)) {
        wws_native_run(w, j, out);
        return;
    }
    __atomic_add_fetch(&s_empty_204_examined, 1, __ATOMIC_RELAXED);
    if (!wws_job204_find_empty(j->desc_ea, read_job204_guest, vm_base, &empty)) {
        wws_native_run(w, j, out);
        return;
    }
    const uint8_t* image = read_job204_guest(vm_base, empty.code_ea, 16);
    if (!image || spu_overlay_match_sig(image) != 204) {
        wws_native_run(w, j, out);
        return;
    }
    const uint64_t candidate = __atomic_add_fetch(&s_empty_204_candidates, 1, __ATOMIC_RELAXED);
    if (s_empty_204_mode == EMPTY_204_ACTIVE &&
        __atomic_load_n(&s_empty_204_verified, __ATOMIC_ACQUIRE) >= EMPTY_204_WARMUP &&
        candidate % EMPTY_204_SHADOW_INTERVAL != 0 && wws_complete_empty_204(w, &empty, out)) return;

    job204_empty_shadow shadow = {.output_ea = empty.output_ea};
    wws_job204_shadow = &shadow;
    wws_native_run(w, j, out);
    wws_job204_shadow = NULL;
    if (shadow.native_empty && shadow.puts == 1 && !shadow.unexpected_write &&
        out->ok && out->module == 204 && out->n_deps == 0 &&
        memcmp(vm_base + empty.output_ea, s_empty_204_zero, WWS_JOB204_RESULT_SIZE) == 0) {
        __atomic_add_fetch(&s_empty_204_verified, 1, __ATOMIC_RELEASE);
    } else if (__atomic_fetch_add(&s_empty_204_mismatch, 1, __ATOMIC_ACQ_REL) == 0) {
        fprintf(stderr, "[j204-empty] shadow mismatch; disabling shortcut at manager %08X:%u #%u, desc %08X, "
                        "native empty %d, PUTs %u, unexpected write %d, module %d, dependencies %u\n",
                j->ctrl_ea, j->slot, j->index, j->desc_ea, shadow.native_empty, shadow.puts,
                shadow.unexpected_write, out->module, out->n_deps);
    }
}
#endif

/* ---- guest lock-line updates (as a successful PUTLLC) ---------------------------------------- */
void wws_line_update(uint32_t ea, void (*fn)(uint8_t* line, void* arg), void* arg)
{
    const uint32_t line = ea & ~127u;
    const uint64_t m = spu_lockline_mask_ea(line);
    spu_lockline_lock_mask(m);
    fn(vm_base + line, arg);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    spu_coh_notify_write(line);
    spu_lockline_unlock_mask(m);
    if (g_spu_line_commit_hook) g_spu_line_commit_hook(line);
}
typedef struct { uint32_t off, old; } cell_arg;
static void cell_dec_fn(uint8_t* line, void* a)
{
    cell_arg* ca = (cell_arg*)a;
    uint8_t* p = line + ca->off;
    const uint32_t v = ((uint32_t)p[0] << 8) | p[1];
    ca->old = v;
    const uint32_t n = (v - 1) & 0xFFFF;
    const uint16_t be = (uint16_t)(((n & 0xFF) << 8) | (n >> 8));   /* the guest's big-endian u16 as one host store */
    __atomic_store_n((uint16_t*)p, be, __ATOMIC_RELAXED);
}
uint32_t wws_cell_dec(uint32_t cell)
{
    cell_arg a = { cell & 127u, 0 };
    wws_line_update(cell, cell_dec_fn, &a);
    return a.old;
}

/* ---- the job-manager API the job calls (LS 0x1360.. table), in C on the same tables ---------- */
static inline void api_ret(spu_context* c)
{
    c->pc = c->gpr[0]._u32[0];
    if (c->host_depth == 0) c->tramp_fn = spu_indirect_branch;
}

/* 0x2860: the highest free tag of each lane of the tag mask (lane 0 is the one used) */
static uint32_t tag_alloc(spu_context* c, uint32_t lanes[4])
{
    for (int k = 0; k < 4; k++) {            /* t = 31 - clz(~m); m |= 1 << t (SPU shl: a full lane stays) */
        const uint32_t m = L32(c, LS_TAGS + 4 * k);
        const uint32_t t = 31u - (uint32_t)(~m ? __builtin_clz(~m) : 32);
        lanes[k] = t;
        W32(c, LS_TAGS + 4 * k, m | SHL(1, t));
    }
    return lanes[0];
}

/* +0x34 (0x2EB0) GetBufferInfo(r4 set, r5 buffer, r6 allocate a tag): r3 = {set<<24|buf<<16|tag,
 * page<<24|pagesPerBuf<<8, EA, size} */
static void get_buffer_info(spu_context* c, uint32_t set, uint32_t buf, uint32_t f, uint32_t r[4])
{
    const uint32_t slot = L32(c, LS_RUNSLOT);
    const uint32_t S = L32(c, (LS_SETS + slot * 64 + set * 4) & SPU_LS_MASK);
    const uint32_t first = S >> 24, ppb = (S >> 16) & 0xFF, fbi = S & 0xFF;
    const uint32_t p = c->ls[(LS_MAP + fbi + buf) & SPU_LS_MASK];
    const uint32_t page = ((ppb & 0xFFFF) * (p & 0xFFFF) + first) & 0xFF;   /* mpya */
    uint32_t ent = (LS_BUFS + (fbi + p) * 8) & SPU_LS_MASK;
    uint32_t e0 = L32(c, ent), e1 = L32(c, ent + 4);
    if (e0 & 0x10000000u) {                            /* handed to the job being loaded: its row */
        const uint32_t ls2 = L32(c, LS_LOADSLOT);
        const uint32_t S2 = L32(c, LS_SETS + ls2 * 64 + set * 4);
        ent = LS_BUFS + ((S2 & 0xFF) + p) * 8;
        e0 = L32(c, ent); e1 = L32(c, ent + 4);
    }
    uint32_t tag = (e0 >> 22) & 31;
    if (f && !tag) {
        uint32_t lanes[4];
        tag = tag_alloc(c, lanes);
        e0 |= (tag & 31) << 22;
        W32(c, ent, e0);
    }
    r[0] = ((set & 0xFF) << 24) | ((buf & 0xFF) << 16) | (tag & 0xFFFF);
    r[1] = (page << 24) | ((ppb & 0xFF) << 8);
    r[2] = e1 & ~15u;
    r[3] = ((e0 >> 8) & 0x3FFF) << 4;
}
static void api_get_buffer(spu_context* c)
{
    uint32_t r[4];
    get_buffer_info(c, c->gpr[4]._u32[0], c->gpr[5]._u32[0], c->gpr[6]._u32[0], r);
    for (int k = 0; k < 4; k++) c->gpr[3]._u32[k] = r[k];
    api_ret(c);
}

/* +0x38 (0x16E0) GetBufferInfos(r3 -> n quads {set, buf, allocate}, r4 n): each quad replaced by the answer */
static void api_get_buffers(spu_context* c)
{
    uint32_t at = c->gpr[3]._u32[0], n = c->gpr[4]._u32[0];
    do {
        uint32_t r[4];
        get_buffer_info(c, L32(c, at), L32(c, at + 4), L32(c, at + 8), r);
        WQ(c, at, r[0], r[1], r[2], r[3]);
        for (int k = 0; k < 4; k++) c->gpr[3]._u32[k] = r[k];
        at += 16;
    } while (--n);
    api_ret(c);
}

/* +0x3C (0x1738) AllocTag: r3 = tag */
static void api_alloc_tag(spu_context* c)
{
    uint32_t lanes[4];
    tag_alloc(c, lanes);
    for (int k = 0; k < 4; k++) c->gpr[3]._u32[k] = lanes[k];
    api_ret(c);
}

/* +0x40 (0x1740) FreeTag(r3) */
static void api_free_tag(spu_context* c)
{
    for (int k = 0; k < 4; k++)
        W32(c, LS_TAGS + 4 * k, L32(c, LS_TAGS + 4 * k) & ~SHL(1, c->gpr[3]._u32[k]));
    api_ret(c);
}

/* +0x44 (0x1760) LoadNextJob: the job is done with its inputs. One job per worker: nothing to load;
 * the record's end-of-buffers index is set as the module sets it; r3 = the load state (none). */
static void api_load_next_job(spu_context* c)
{
    WSPLAT(c, LS_JOBSTATE, 2);
    const uint32_t r = LS_REC + L32(c, LS_RUNSLOT) * 32;
    W16(c, r + 4, L32(c, LS_NEXTBUF) & 0xFFFF);
    for (int k = 0; k < 4; k++) c->gpr[3]._u32[k] = L32(c, LS_LOADSTATE + 4 * k);
    api_ret(c);
}

/* +0x30 (0x1670) ExecuteCommands, +0x48/+0x4C (0x1A58 / 0x1A78) FreeLogicalBuffer(s), +0x50 audit:
 * no job of this game calls them (the upstream author's trace of every job module). */
static void api_unused(spu_context* c)
{
    fprintf(stderr, "[wws] FATAL: job module %d called the job-manager API at LS 0x%05X, which the native runner "
            "does not implement (set PS3_WWS_NATIVE=0)\n", c->resident_ovl, c->pc & SPU_LS_MASK);
    fflush(stderr);
    abort();
}

void wws_native_api_register(void)
{
    static volatile long once = 0;
    if (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL)) return;
    spu_begin_image(WWS_NATIVE_IMAGE);
    spu_register_function(0x1670, api_unused);
    spu_register_function(0x2EB0, api_get_buffer);
    spu_register_function(0x16E0, api_get_buffers);
    spu_register_function(0x1738, api_alloc_tag);
    spu_register_function(0x1740, api_free_tag);
    spu_register_function(0x1760, api_load_next_job);
    spu_register_function(0x1A58, api_unused);
    spu_register_function(0x1A78, api_unused);
    spu_register_function(0x19F8, api_unused);
    spu_begin_image(0);
}
