/* inFAMOUS 2: the render-list builder (job 204, jobmod_3af9ed8fe0d4_e14ff0), natively.
 *
 * The same job as Thiago's ec5f (overlay 225 of the US disc: ThiagoFraga761/infamous2-pc
 * work/port/ec5f_native.c, MIT, Copyright (c) 2026 the infamous2-recomp contributors; his
 * rpi/ec5f-native/RESEARCH.md is the spec), a different build of the same source: the algorithm,
 * the inputs and the command words are the same, the code layout and some field uses differ, so
 * everything here is checked against OUR job's recordings (job replay, agent/native204).
 *
 * It replaces main (LS 0x12C60: queue selection, the per-object loop, the type handlers, the
 * final block). It reads the job's inputs from guest memory where the job would have DMA'd them,
 * builds the command blocks, takes their ring slots with the job's own atomic add and PUTs them
 * through the MFC engine; the 32-byte record is left at the output buffer for the wrapper's PUT.
 * Any branch the model lacks, any unexpected input: nothing has been written, the native declines
 * and the lifted main runs. The local store is not left as the lifted code leaves it (callee
 * frames, scratch): the ranges it dirties are declared dead to the job replay (spu_jobrec.h).
 *
 * PS3RECOMP_NATIVE_J204=0: off (the lifted job), 2 = check run (the native builds its blocks, the lifted main runs, the PUT blocks are compared
 * on the live system; in a job replay only the record words are, see j204_compare). PS3_SPU_NATIVE=0: every rewrite off.
 * PS3_NATIVE_J204_FAST=<mask>, default 3 (bit 0 speculative float routines, bit 1 prefetch; 0 = the plain forms): time only, same bytes.
 *
 * hz-0.136 (job 204 audit, codex-work/2026-11-27/job204): the replay oracle compares a 4096-byte command block only through the first word that
 * LOOKS like a RETURN/JUMP/CALL (spu_jobrec.c jr_is_cmd_end reads every word as a header), 85 bytes of a 1,988-byte block on average, so the
 * 1500/1500 replay did not check most command words. natives/spu/test/job204 compares the whole used part (walking the stream header by header) and
 * a differential fuzz against the lifted job. It found one divergence, fixed here: the y, z, w lanes of slot 12's upload are the stale quad of
 * D6D8's frame = main's r112 saved by 7C58's prologue (not r10, and at main's sp - 0x210, not - 0x970); r112 is the loop's one-deep software
 * pipeline latch (see run()); a job whose slot 12 has no such call (the quad is then whatever an earlier job left behind) is declined.
 *
 * Thiago's LICENSE (MIT): Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"), to deal in the
 * Software without restriction, including without limitation the rights to use, copy, modify,
 * merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
 * persons to whom the Software is furnished to do so, subject to the following conditions: The
 * above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF
 * ANY KIND. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <time.h>

#include "spu_context.h"
#include "spu_helpers.h"
#include "native_float.h"   /* spu_fm, spu_fma ... = the *_lean forms (PS3_NATIVE_FLOAT_LEAN=0: the reference forms) */
#include "spu_dma.h"
#include "spu_jobrec.h"
#include "job204_capture.h"
#include "job204_direct.h"
#include "spu_float_mode.h"
#include "spu_host_put.h"
#include "ps3emu/hz_occl.h"
#if defined(__SWITCH__)
#include "ps3emu/rsx_job204_handoff.h"
#endif
#ifdef IN
#undef IN
#endif
#ifdef OUT
#undef OUT
#endif

extern uint8_t* vm_base;
int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));


#define EC5F_IMAGE 204
#define EC5F_MAIN  0x12C60u
#define F1 0x3F800000u

static inline uint32_t R32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static inline uint16_t R16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline int16_t S16(const uint8_t* p) { return (int16_t)R16(p); }
static inline void P32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static inline u128 V4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { u128 v; v._u32[0] = a; v._u32[1] = b; v._u32[2] = c; v._u32[3] = d; return v; }
static inline u128 LQ(const uint8_t* p) { return V4(R32(p), R32(p + 4), R32(p + 8), R32(p + 12)); }
static inline u128 SPL(u128 v, int i) { return V4(v._u32[i], v._u32[i], v._u32[i], v._u32[i]); }
static inline u128 SPLW(uint32_t x) { return V4(x, x, x, x); }

/* PS3_NATIVE_J204_FAST=<mask> (default 3; the result does not depend on it, only the time): bit 0 = the float routines of the per-object
 * matrices and uploads run speculatively, the way the lifted code's speculative float runs do (engine spu_helpers.h *_spec forms: every
 * operation folds its range verdict into one accumulator, one test per routine; a routine whose verdict is "no" is redone with the exact
 * per-op forms, so a lane that leaves the ordinary range still gets the exact bits); bit 1 = prefetch of the next items' guest records.
 * 0 = the per-op forms and no prefetch (what hz-0.135 ran). */
static int s_fast = -1;
static inline int fast_mask(void)
{
    int f = __atomic_load_n(&s_fast, __ATOMIC_RELAXED);
    if (__builtin_expect(f < 0, 0)) {
        const char* e = getenv("PS3_NATIVE_J204_FAST");
        f = e && *e ? (int)strtol(e, 0, 0) & 3 : 3;
        __atomic_store_n(&s_fast, f, __ATOMIC_RELAXED);
    }
    return f;
}
#define PF(p) do { if (__builtin_expect(fast & 2, 1)) __builtin_prefetch((const void*)(p)); } while (0)
/* The float routines below are written once, as always-inline bodies taking SP (a constant at each of the two call sites) and the accumulator:
 * FA FS FM FMA FNMS are the speculative forms when SP is 1 and the exact per-op forms when it is 0. SPEC_CALL runs the speculative copy and,
 * only when its verdict is "no" (or PS3_NATIVE_J204_FAST has bit 0 clear), the exact copy. The bodies only compute into their outputs. */
#define FA(a, b)       (SP ? spu_fa_spec((a), (b), sa) : spu_fa((a), (b)))
#define FS(a, b)       (SP ? spu_fs_spec((a), (b), sa) : spu_fs((a), (b)))
#define FM(a, b)       (SP ? spu_fm_spec((a), (b), sa) : spu_fm((a), (b)))
#define FMA(a, b, c)   (SP ? spu_fma_spec((a), (b), (c), sa) : spu_fma((a), (b), (c)))
#define FNMS(a, b, c)  (SP ? spu_fnms_spec((a), (b), (c), sa) : spu_fnms((a), (b), (c)))
#define FLOATBODY static inline __attribute__((always_inline))
#ifdef J204_TEST_HOOKS
static unsigned g_spec_try, g_spec_fail;       /* test builds: speculative routines run / that needed the exact redo */
#define SPEC_COUNT_TRY()  (__atomic_add_fetch(&g_spec_try, 1, __ATOMIC_RELAXED))
#define SPEC_COUNT_FAIL() (__atomic_add_fetch(&g_spec_fail, 1, __ATOMIC_RELAXED))
#else
#define SPEC_COUNT_TRY()  ((void)0)
#define SPEC_COUNT_FAIL() ((void)0)
#endif
#define SPEC_CALL(fast, FN, ...) do {                                                      \
        if ((fast) & 1) { spu_spec_acc _sa = SPU_SPEC_INIT(); FN(1, &_sa, __VA_ARGS__);       \
                          SPEC_COUNT_TRY();                                                   \
                          if (__builtin_expect(SPU_SPEC_OK(_sa), 1)) break;                   \
                          SPEC_COUNT_FAIL(); }                                                \
        FN(0, 0, __VA_ARGS__);                                                              \
    } while (0)

#if defined(J204_TEST_HOOKS) && !defined(J204_NO_COV)
static unsigned g_cov[64];     /* path counters, printed at exit (names in j204_test_exit); -DJ204_NO_COV leaves them out (timing builds) */
#define COV(n) (__atomic_add_fetch(&g_cov[(n)], 1, __ATOMIC_RELAXED))
#else
#define COV(n) ((void)0)
#endif
/* Fallback reasons (bits of J.fallback). KIND2, KIND10, KIND11 and IN1_9 are
 * modelled now (section 11) and no longer raised; the bits keep their values. */
enum { FB_SRGB = 1, FB_CONST = 2, FB_OP11B = 4, FB_OP4 = 8, FB_OP = 16, FB_KIND2 = 32, FB_KIND10 = 64,
       FB_KIND11 = 128, FB_SIDE = 256, FB_IN1_9 = 512, FB_FPUPLOAD = 1024, FB_OP5 = 2048,
       FB_TYPE = 4096, FB_EA = 8192, FB_MEM = 16384, FB_STALE = 32768 };

typedef struct {
    uint32_t ea, used;
    _Alignas(16) uint8_t data[4096];
} Block;

/* what the items of one job did; added to the global counters only when the job's own output is published (occl_note_publish) */
typedef struct {
    uint32_t items_tested, hidden, bad_address, bad_box, markers;
} occl_job_tally;

typedef struct job204_render_product {
    /* reset for every job */
    uint32_t out, nitems, nrange, lastcnt, lt, wo, novf, nq;
    const uint8_t *IN, *IN1, *IN2;
    int fallback;
    uint32_t bad_ea, bad_size;
    uint32_t matsz;
    uint32_t rec[8];
    /* command buffer (0x14160 and the emitters' room checks) */
    uint32_t cursor, has_block, ring_ea, delta, limit, done, nblocks;
    uint8_t* cb;
    /* job scratch (LS 0x27000) */
    u128 prevM[4], op5cache, tex[16], box[2];
    /* D6D8's stack quad (main's sp - 0x210 = the slot every callee saves main's r112 in): slot 12 rewrites only its x, so y..w are what
     * the last callee-saved save of main's r112 put there: 7C58's prologue, once per object (run() loads stk from r112 before each call of
     * f_7C18). stk_set: it was; the job then leaves stk at stk_ls, where the lifted job's last D6D8 store leaves it. */
    u128 stk, r112;
    uint32_t stk_ls;
    int stk_set;
    int fast;                       /* fast_mask() */
    uint8_t texon[16], need_mat;
    uint32_t vfmt, streams[3], stencil, tex194;
    const hz_occl_grid* occl_grid;          /* the occlusion ticket (occl_job_begin); NULL: no item is tested */
    uint32_t occl_ticket;                   /* HZ_OCCL_T_* flags, the class word << 8, OCCL_TICKET_WRITES_MARKERS */
    uint32_t occl_began;                    /* occl_job_begin ran with the feature on: the job was counted, whether it got a ticket or not */
    uint32_t occl_marker_seq;               /* tested items that wrote a marker so far */
    uint32_t occl_marker_base;              /* seq of the job's first marker: the first tested item's record address, so that jobs differ */
    occl_job_tally occl_tally;
#ifdef J204_TEST_HOOKS
    uint32_t occl_test_items_tested;
#endif
    /* kept */
    Block* blocks; uint32_t cap;
    uint8_t spill[4096];
} J;

#ifdef J204_TEST_HOOKS
/* test builds only (-DJ204_TEST_HOOKS, natives/spu/test/job204): J204_DUMP=<file> receives every block the native PUTs (u32 call, ea, size, k,
 * then 4096 bytes), J204_ALLCALLS=1 prints one line per call (type, fallback mask, draws), and the exit line counts the jobs by (type, fallback) */
static void j204_test_block(J* j, uint32_t k, uint32_t ea, uint32_t size, const uint8_t* data);
static void j204_test_job(J* j);
static void j204_test_r112_model(u128 v);         /* the model's r112 at a call of 7C58 (the lifted code's own: j204_test_r112_truth, called from an instrumented lift) */
#endif
static __attribute__((noinline)) void occl_note_publish(J* j);
static __attribute__((noinline)) void occl_close_marker_stream(J* j);

/* ---------------- guest memory ---------------- */
static inline int ea_ok(uint32_t ea, uint32_t size) { return spu_native_ea_ok(ea, size); }
static const uint8_t* G(J* j, uint32_t ea, uint32_t size)
{
    static const uint8_t zero[0x10000];     /* covers every read but a range's items, checked at the call */
    if (__builtin_expect(!ea_ok(ea, size), 0)) {
        if (!(j->fallback & FB_EA)) { j->bad_ea = ea; j->bad_size = size; }
        j->fallback |= FB_EA; return zero;
    }
    return vm_base + ea;
}

/* A PUT as the job's wrapper does it: the block is staged in the local store (the job's own output
 * buffer) and goes through the MFC engine's transfer (coherency, the gcm hook), cmd 0x20. */
static bool guest_put(spu_context* ctx, uint32_t out, uint32_t ea, const uint8_t* src, uint32_t size)
{
    const uint32_t lsa = (out + 0x80u) & SPU_LS_MASK;
    memcpy(ctx->ls + lsa, src, size);
    return mfc_do_transfer_raw(ctx, lsa, ea, size, 0x20) == 0;
}

/* ---------------- command buffer ---------------- */
static void W(J* j, uint32_t v) { P32(j->cb + j->cursor, v); j->cursor += 4; }
/* 0x14160, without the ring: publish() places the blocks once the job is done */
static void next_block(J* j)
{
    if (j->has_block && j->nblocks) j->blocks[j->nblocks - 1].used = j->cursor;
    if (j->has_block) j->novf++;     /* the job waits its output tag before PUTting the block it leaves */
    COV(29); j->done += 4096; j->cursor = 0; j->has_block = 1;
    if (j->nblocks == j->cap) {
        uint32_t nc = j->cap ? 2 * j->cap : 16;
        Block* nb = (Block*)realloc(j->blocks, nc * sizeof *nb);
        if (!nb) { j->fallback |= FB_MEM; j->cb = j->spill; return; }
        j->blocks = nb; j->cap = nc;
    }
    j->cb = j->blocks[j->nblocks++].data;
}
/* The ring addresses, as the job's allocations would return them one by one
 * (clamped to the limit), the links, and the writes. Block k ends in a JUMP
 * to block k+1, or in NOPs when k+1 follows it in memory. */
/* fp3d race watch (PS3_WWS_NATIVE_WATCH=1 in the runner, default off; the symbol is absent in a build without the runner): the two places where the
 * ring can hand out the same block twice. A clamp (the ring is full: every block past the limit is the last block) makes two blocks, of this job or
 * of two jobs on two executors, one block; a block that ends in a JUMP to its own address is a loop the RSX would follow forever. */
extern void wws_watch_note(const char* tag, uint32_t a, uint32_t b) __attribute__((weak));
static void publish(J* j, spu_context* ctx, bool from_host)
{
    occl_close_marker_stream(j);
    const uint32_t n = j->nblocks;
#if defined(__SWITCH__)
    bool offer = n <= RSX_JOB204_MAX_BLOCKS && !g_spu_jobrec_mode && rsx_job204_enabled();
    rsx_job204_block blocks[RSX_JOB204_MAX_BLOCKS];
#endif
    for (uint32_t k = 0; k < n; k++) {
        uint32_t off = spu_native_atomic_add32(ctx, j->ring_ea, 4096);
        if (off + 4096 > j->limit) {
            if (wws_watch_note) wws_watch_note("j204-clamp", off, j->limit);
            off = j->limit - 4096;
#if defined(__SWITCH__)
            offer = false;
#endif
        }
        j->blocks[k].ea = off;
    }
    for (uint32_t k = 0; k < n; k++) {
        Block* b = &j->blocks[k];
        uint32_t size = b->used;
        if (k + 1 < n) {
            if (j->blocks[k + 1].ea == b->ea + 4096) { memset(b->data + b->used, 0, 4096 - b->used); size = 4096; }
            else {
                if (j->blocks[k + 1].ea == b->ea && wws_watch_note) wws_watch_note("j204-selfjump", b->ea, k);
                P32(b->data + b->used, 0x20000000u | (j->blocks[k + 1].ea + j->delta)); size = b->used + 4;
            }
        }
        if (!ea_ok(b->ea, size)) {
#if defined(__SWITCH__)
            offer = false;
#endif
            continue;
        }
        /* the job PUTs whole 4096-byte blocks */
        if (size < 4096) memset(b->data + size, 0, 4096 - size);
#if defined(__SWITCH__)
        bool wrote = false;
#endif
#if defined(__SWITCH__) && PS3_SPU_XFER_LEAN
        if (from_host) {
            if (mfc_ea_range_committed(b->ea, 4096)) {
                spu_host_put_notify(b->ea, 4096);
                mfc_lean_publish(ctx, b->ea, b->data, 4096);
                wrote = true;
            }
        } else
#else
        (void)from_host;
#endif
#if defined(__SWITCH__)
        wrote =
#endif
        guest_put(ctx, j->out, b->ea, b->data, 4096);
#if defined(__SWITCH__)
        if (offer && wrote) blocks[k] = (rsx_job204_block){b->ea, size, b->data};
        else offer = false;
#endif
#ifdef J204_TEST_HOOKS
        j204_test_block(j, k, b->ea, size, b->data);
#endif
    }
#if defined(__SWITCH__)
    if (offer) rsx_job204_register(blocks, n, j->delta);
#endif
    occl_note_publish(j);
    j->rec[0] = j->blocks[0].ea;
}
/* every emitter's room check: cursor + bytes > end (end = base + 4092; 0 before the first block) */
static inline void room(J* j, uint32_t bytes)
{
    if (j->has_block ? j->cursor + bytes > 4092 : bytes > 0) next_block(j);
}

#define IN  (j->IN)
#define IN1 (j->IN1)
#define IN2 (j->IN2)
#define SLOT(kind) S16(IN1 + 0x110 + 2 * (kind))

static void emit_vec(J* j, int slot, const uint32_t* w, int nvec)   /* 0x1EFC burst */
{
    room(j, 8 + 16 * nvec);
    W(j, ((1 + 4 * nvec) << 18) | 0x1EFC); W(j, (uint32_t)slot);
    for (int i = 0; i < 4 * nvec; i++) W(j, w[i]);
}
static void emit_v(J* j, int slot, u128 v)
{
    uint32_t w[4] = { v._u32[0], v._u32[1], v._u32[2], v._u32[3] };
    emit_vec(j, slot, w, 1);
}
/* Is [p, p+n) inside the material the job fetched? Past it the SPU reads
 * stale local store, which no native pass can reproduce: the job falls back. */
static inline int inmat(J* j, const uint8_t* mat, const uint8_t* p, uint32_t n)
{
    if (p >= mat && (uint64_t)(p - mat) + n <= j->matsz) return 1;
    j->fallback |= FB_STALE;
    return 0;
}

/* 0x143F0: textures */
static void f_143F0(J* j, const uint8_t* mat)
{
    const uint8_t* D = IN1 + 0x1C;
    uint32_t n = R32(D + 0x38);
    if (n > 14) n = 14;
    for (uint32_t i = 0; i < n; i++) {
        int unit = S16(D + 4 * i) & 15; uint16_t ti = R16(D + 4 * i + 2);
        const uint8_t* t = mat + 8 + 44 * (uint32_t)ti;
        if (!inmat(j, mat, t, 36)) return;
        uint32_t w0 = R32(t), w4 = R32(t + 4), w8 = R32(t + 8), w12 = R32(t + 12), w16 = R32(t + 16),
                 w20 = R32(t + 20), w24 = R32(t + 24), w28 = R32(t + 28), w32 = R32(t + 32);
        u128* c = &j->tex[unit];
        if (c->_u32[0] == w0 && c->_u32[1] == w8 && c->_u32[2] == w12 && c->_u32[3] == w20) continue;
        *c = V4(w0, w8, w12, w20); COV(0);
        if (!j->texon[unit]) { room(j, 8); W(j, 0x00040B00 + 4 * unit); W(j, 0x2DC4); j->texon[unit] = 1; }
        room(j, 40);
        W(j, 0x001C1A00 + 0x20 * unit); W(j, w0); W(j, w4); W(j, w8); W(j, w12); W(j, w16); W(j, w20); W(j, w24);
        W(j, 0x00041840 + 4 * unit); W(j, w32);
        if ((w8 & 15) == 4 || ((w8 >> 8) & 15) == 4 || ((w8 >> 16) & 15) == 4) {
            room(j, 8); W(j, 0x00041A1C + 0x20 * unit); W(j, w28);
        }
    }
}

/* 0x15E78: material constants */
static void f_15E78(J* j, const uint8_t* mat, const uint8_t* old)
{
    uint32_t n = R32(IN1 + 0x9C), ntex = R32(IN1 + 0xB4);
    if (n > 17) n = 17;
    if (ntex > 16) { j->fallback |= FB_STALE; return; }
    const uint8_t* nb = mat + 8 + 44 * ntex; const uint8_t* ob = old ? old + 8 + 44 * ntex : 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t e = R32(IN1 + 0x58 + 4 * i); int slot = (int16_t)(e >> 16);
        uint32_t type = (e >> 10) & 31, off = e & 1023;
        const uint8_t* np = nb + 4 * off; const uint8_t* op = ob ? ob + 4 * off : 0;
        if (type > 11) continue;
        if (!inmat(j, mat, np, 16)) return;
        if (type <= 3) {                                /* skipped when words 0..type are unchanged */
            if (op) { u128 m = spu_fceq(LQ(np), LQ(op)); uint32_t same = ~0u;
                for (uint32_t q = 0; q <= type; q++) same &= m._u32[q];
                if (same) continue; }
            if ((type == 0 || type == 2) && (e & 0x8000)) { j->fallback |= FB_SRGB; continue; }
            uint32_t w[4] = { R32(np), R32(np + 4), R32(np + 8), R32(np + 12) };
            COV(1); emit_vec(j, slot, w, 1);
        } else if (type == 4) {
            if (op) { u128 m = spu_fceq(LQ(np), LQ(op));
                if (m._u32[0] && m._u32[1] && m._u32[2] && m._u32[3]) continue; }
            uint32_t w[8] = { R32(np), R32(np + 4), 0, F1, R32(np + 8), R32(np + 12), 0, F1 };
            COV(2); emit_vec(j, slot, w, 2);
        } else j->fallback |= FB_CONST;
    }
}

/* Scalar float helpers for ops 0 and 12, lane 0 of splats. dv: n/d with
 * frest/fi and one Newton step; fl: floor via cflts (|q| < 2^23 only). */
static inline u128 dv(u128 n, u128 d)
{
    u128 e = spu_fi(d, spu_frest(d)), q = spu_fm(n, e);
    return spu_fma(spu_fnms(q, d, n), e, q);
}
static inline int GT(u128 a, u128 b) { return spu_fcgt(a, b)._u32[0] != 0; }
static inline u128 IFL(u128 v, int i) { return spu_csflt(SPLW(spu_cflts(v, 173)._u32[0] + (uint32_t)i), 155); }
/* 0x47E8: one animation axis, a hold/loop timeline of a frames, b rate, c, d length */
static u128 f_47E8(u128 a, u128 b, u128 c, u128 d)
{
    const int run = !(GT(SPLW(0x41F00000u), d) || GT(SPLW(0), b));     /* d >= 30 and b >= 0 */
    u128 s = spu_fa(run ? SPLW(0) : dv(c, d), b), q = dv(a, s);
    const int small = spu_fcmgt(SPLW(0x4B000000u), q)._u32[0] != 0;
    u128 t = small ? IFL(q, 0) : q, t1 = small ? IFL(q, -1) : q;
    u128 f = GT(t, q) ? t1 : t;
    u128 hi = spu_fm(f, c), lo = run ? SPLW(0) : spu_fm(d, spu_fma(b, spu_fs(SPLW(0xBF800000u), f), a));
    return GT(hi, lo) ? hi : lo;
}
/* 0x48C8: both axes of a two-phase timeline */
static void f_48C8(u128 a, u128 b, u128 c, u128 d, u128 e, u128 f, u128 g, u128* A, u128* B)
{
    u128 p = spu_fa(dv(c, d), b), r = spu_fa(dv(f, g), e), per = spu_fa(p, r);
    u128 n = IFL(dv(a, per), 0), n1 = IFL(dv(a, per), 1);
    u128 pn = spu_fm(per, n);
    const int late = GT(spu_fa(p, pn), a), early = GT(spu_fm(per, n1), a);
    *A = (late || !early) ? f_47E8(spu_fnms(r, n, a), b, c, d) : spu_fm(c, n1);
    *B = (!GT(pn, a) && late) ? spu_fm(f, n) : f_47E8(spu_fnms(p, n1, a), e, f, g);
}
/* 7C18 op 0 (0x8098, 0x4A60): scrolling UV offset from 6 material floats,
 * E[1], E[2] and the time at IN+0x160; the result is wrapped to (-1, 1) */
static void op0_uv(J* j, const uint8_t* E, const uint8_t* d, uint32_t* ox, uint32_t* oy)
{
    const u128 z = SPLW(0), one = SPLW(F1), sm = SPLW(0x80000000u);
    u128 d0 = SPLW(R32(d)), d1 = SPLW(R32(d + 4)), d3 = SPLW(R32(d + 12)), d4 = SPLW(R32(d + 16)), d5 = SPLW(R32(d + 20));
    const int n0 = GT(z, d0), n1 = GT(z, d1), fl = R32(d + 8) & 1;
    u128 a0 = spu_andc(d0, sm), a1 = spu_andc(d1, sm);
    const uint32_t e1 = E[1];
    u128 s0 = fl ? spu_csflt(SPLW(e1), 147) : z, s1 = fl ? spu_csflt(SPLW((e1 << 4) + (e1 >> 4)), 147) : z;
    u128 tt = E[2] ? SPLW(R32(IN + 0x160)) : z;
    u128 u0 = spu_fceq(a0, z)._u32[0] ? z : dv(spu_fm(s0, spu_fa(d3, dv(one, a0))), d4);
    u128 v0 = spu_fceq(a1, z)._u32[0] ? z : dv(spu_fm(s1, spu_fa(d3, dv(one, a1))), d5);
    u128 u = spu_fa(u0, tt), v = spu_fa(v0, tt), x, y;
    if (spu_fceq(d3, z)._u32[0]) { x = spu_fm(a0, u); y = spu_fm(a1, v); }
    else if (spu_fceq(a0, z)._u32[0]) { x = z; y = f_47E8(v, d3, d5, a1); }
    else if (spu_fceq(a1, z)._u32[0]) { x = f_47E8(u, d3, d4, a0); y = z; }
    else f_48C8(spu_fa(v0, u), d3, d4, a0, d3, d5, a1, &x, &y);
    if (n0) x = spu_xor(x, sm);
    if (n1) y = spu_xor(y, sm);
    *ox = spu_fs(x, IFL(x, 0))._u32[0]; *oy = spu_fs(y, IFL(y, 0))._u32[0];
}
/* 7C18 op 12 (0x9F38): x = rate * time + E[1]/256, less its nearest integer */
static uint32_t op12_phase(J* j, const uint8_t* E, uint32_t rate)
{
    const u128 sm = SPLW(0x80000000u);
    u128 x = spu_fma(SPLW(rate), SPLW(R32(IN + 0x160)), spu_csflt(SPLW(E[1]), 147));
    u128 ax = spu_andc(x, sm), x2 = spu_fa(ax, ax);
    u128 y = spu_fm(x, SPLW(0x3F7FF800u)); y = spu_fma(y, SPLW(0x39002000u), y);
    const int ok = spu_fcmgt(SPLW(0x7F800000u), x)._u32[0] && spu_fcmgt(SPLW(0x49800000u), y)._u32[0];
    u128 ay = spu_andc(y, sm), n = IFL(ay, 0), np = IFL(ay, 1), nm = IFL(ay, -1);
    u128 r = GT(ax, spu_fs(x2, n)) ? nm : n;
    if (!GT(ax, spu_fs(x2, np))) r = np;
    r = spu_or(spu_andc(r, sm), spu_and(y, sm));
    return ok ? spu_fs(x, r)._u32[0] : 0;
}
/* 0x7C18: per-object constants */
static void f_7C18(J* j, const uint8_t* mat, const uint8_t* E, const uint8_t* extra, uint32_t nx)
{
    uint32_t nops = R32(IN1 + 0xC0);
    if (nops > 20) nops = 20;
    if (R32(IN1 + 0xB4) > 16 || R32(IN1 + 0xB8) > 0x100) { j->fallback |= FB_STALE; return; }
    const uint8_t* d = mat + 8 + 44 * R32(IN1 + 0xB4) + 4 * R32(IN1 + 0xB8);
    for (uint32_t i = 0; i < nops; i++) {
        uint32_t op = R32(IN1 + 0xC4 + 4 * i);
        if (op > 14) continue;
        if (op == 0) {
            if (!inmat(j, mat, d, 24)) return;
            const uint8_t* dd = d; d += 24;
            if (R16(IN1 + 0xA4) == 0xFFFF) continue;    /* only -1 skips */
            uint32_t w[4] = { 0, 0, 0, 0 };
            op0_uv(j, E, dd, &w[0], &w[1]); COV(3);
            emit_vec(j, S16(IN1 + 0xA4), w, 1);
        } else if (op == 12) {
            if (!inmat(j, mat, d, 4)) return;
            const uint32_t rate = R32(d); d += 4;
            if (S16(IN1 + 0xAC) < 0) continue;
            uint32_t w[4] = { op12_phase(j, E, rate), 0, 0, 0 }; COV(4);
            emit_vec(j, S16(IN1 + 0xAC), w, 1);
        } else if (op == 5) {
            if (!inmat(j, mat, d, 8)) return;
            int slot = S16(IN1 + 0xA8); int32_t a = (int32_t)R32(d), b = (int32_t)R32(d + 4); d += 8;
            if (slot < 0) continue;
            int32_t k = E[1], ab = (int32_t)((uint32_t)a * (uint32_t)b);
            if (!ab || !a) { j->fallback |= FB_OP5; continue; }
            int32_t frame = k % ab, row = frame / a, col = frame % a;
            u128 fa = spu_csflt(SPLW((uint32_t)a), 155), fb = spu_csflt(SPLW((uint32_t)b), 155);
            u128 ra = spu_fi(fa, spu_frest(fa)), rb = spu_fi(fb, spu_frest(fb));
            u128 fc = spu_csflt(SPLW((uint32_t)col), 155), fr = spu_csflt(SPLW((uint32_t)row), 155);
            u128 q1 = spu_fm(fc, ra); u128 x = spu_fma(spu_fnms(q1, fa, fc), ra, q1);
            u128 q2 = spu_fm(fr, rb); u128 y = spu_fma(spu_fnms(q2, fb, fr), rb, q2);
            uint32_t w[4] = { x._u32[0], y._u32[0], y._u32[0], y._u32[0] };
            u128 c = j->op5cache;
            if (spu_fceq(SPLW(w[0]), SPLW(c._u32[0]))._u32[0] && spu_fceq(SPLW(w[1]), SPLW(c._u32[1]))._u32[0]) continue;
            j->op5cache = V4(w[0], w[1], w[2], w[3]); COV(5);
            emit_vec(j, slot, w, 1);
        } else if (op == 11) {
            if (!inmat(j, mat, d, 40)) return;
            int s3 = S16(IN1 + 0xAE), sB0 = S16(IN1 + 0xB0); uint32_t flag = R32(d); const uint8_t* dd = d; d += 40;
            if (s3 < 0 && sB0 < 0) continue;
            uint32_t m[12];
            const uint8_t* src = dd;
            if (flag != 0) {
                uint32_t key = R32(mat); const uint8_t* hit = 0;
                for (uint32_t q = 0; q < nx && extra; q++) {
                    uint32_t k0 = R32(extra + 64 * q);
                    if (k0 == key) { hit = extra + 64 * q; break; }
                    if (k0 == 0xFFFFFFFFu) hit = extra + 64 * q;
                }
                src = hit;
            }
            if (!src) { const uint32_t I[12] = { F1, 0, 0, 0, 0, F1, 0, 0, 0, 0, F1, 0 }; memcpy(m, I, sizeof m); }
            else for (int r = 0; r < 3; r++) {
                for (int c = 0; c < 3; c++) m[4 * r + c] = R32(src + 4 + 12 * r + 4 * c);
                m[4 * r + 3] = 0;
            }
            if (s3 >= 0) { COV(flag ? 7 : 6); emit_vec(j, s3, m, 3); }
            if (sB0 >= 0) j->fallback |= FB_OP11B;
        } else if (op == 4 || op == 14) {                 /* 0x9BA0: bind texture idx of IN+0x24C to unit A6 */
            if (!inmat(j, mat, d, 4)) return;
            const uint32_t idx = R32(d); d += 4;
            const int unit = S16(IN1 + 0xA6);
            if (unit < 0 || j->tex194 == idx) continue;   /* scr+0x194, -1 at job start */
            j->tex194 = idx;
            if (idx > 6) { j->fallback |= FB_OP4; return; }   /* past the 7 descriptors in IN */
            const uint8_t* t = IN + 0x24C + 44 * idx;
            uint32_t a = R32(t + 8);
            if (op == 14) a = (a & 0xFF0FFFFFu) | 0x00700000u;
            room(j, 60); COV(8);
            W(j, 0x00201A00 + 32 * unit); W(j, R32(t)); W(j, R32(t + 4)); W(j, a);
            for (int q = 3; q < 8; q++) W(j, R32(t + 4 * q));
            W(j, 0x00041840 + 4 * unit); W(j, R32(t + 32)); W(j, 0x00040B00 + 4 * unit); W(j, R32(t + 36));
            W(j, 0x00041D00 + 4 * unit); W(j, R32(t + 40));
            if (S16(IN1 + 0xAC) >= 0) { uint32_t w[4] = { R32(IN + 0x2FC + 4 * idx) == 1 ? F1 : 0, 0, 0, 0 }; emit_vec(j, S16(IN1 + 0xAC), w, 1); }
        } else j->fallback |= FB_OP;
    }
}

/* object matrix (main 0x136E0..0x13924, 0x13CA8) */
FLOATBODY void om_body(const int SP, spu_spec_acc* sa, J* j, u128 M[4], const uint8_t* rec, const uint8_t* T, const uint8_t* S)
{
    u128 T0 = LQ(T), T1 = LQ(T + 16), T2 = LQ(T + 32);
    u128 S0 = LQ(S), S1 = LQ(S + 16), S2 = LQ(S + 32), S3 = LQ(S + 48);
    u128 A[4];
    for (int c = 0; c < 4; c++)
        A[c] = FMA(S2, SPLW(T2._u32[c]), FMA(S1, SPLW(T1._u32[c]), FM(S0, SPLW(T0._u32[c]))));
    A[3] = FA(A[3], S3);
    u128 p = V4(R32(rec + 0x28), R32(rec + 0x2C), R32(rec + 0x30), 0);
    u128 sk = FM(SPLW(R32(rec + 0x34)), LQ(IN + 0x340));
    u128 D[3] = { FM(sk, V4(F1, 0, 0, 0)), FM(sk, V4(0, F1, 0, 0)), FM(sk, V4(0, 0, F1, 0)) };
    for (int r = 0; r < 3; r++)
        M[r] = FMA(A[2], SPLW(D[r]._u32[2]), FMA(A[1], SPLW(D[r]._u32[1]), FM(A[0], SPLW(D[r]._u32[0]))));
    u128 t = FMA(A[2], SPL(p, 2), FMA(A[1], SPL(p, 1), FM(A[0], SPL(p, 0))));
    u128 m3 = FA(A[3], t); m3._u32[3] = F1;
    if (IN1[0x178]) { m3 = FS(m3, LQ(IN + 0xC0)); m3._u32[3] = F1; }
    M[3] = m3;
}
static void object_matrix(J* j, u128 M[4], const uint8_t* rec, const uint8_t* T, const uint8_t* S)
{
    SPEC_CALL(j->fast, om_body, j, M, rec, T, S);
}
static int m_changed(J* j, const u128 M[4])     /* xyz of the 4 rows against scr+0 */
{
#ifdef J204_TEST_HOOKS
    uint32_t wdiff = 0;
#endif
    for (int r = 0; r < 4; r++) {
        u128 a = M[r], b = j->prevM[r];
#ifdef J204_TEST_HOOKS
        wdiff |= a._u32[3] ^ b._u32[3];
#endif
        a._u32[3] = a._u32[2]; b._u32[3] = b._u32[2];
        u128 m = spu_fceq(a, b);
        if (!(m._u32[0] && m._u32[1] && m._u32[2] && m._u32[3])) { COV(30); return 1; }
    }
#ifdef J204_TEST_HOOKS
    if (wdiff) COV(36);                                 /* only the w lanes differ: the lifted compare does not see them */
#endif
    return 0;
}
FLOATBODY void mvp_body(const int SP, spu_spec_acc* sa, J* j, uint32_t out[16], const u128 M[4])
{
    u128 VP0 = LQ(IN + 0x80), VP1 = LQ(IN + 0x90), VP2 = LQ(IN + 0xA0), VP3 = LQ(IN + 0xB0);
    for (int r = 0; r < 4; r++) {
        u128 m = M[r]; uint32_t w = r == 3 ? F1 : 0;
        u128 acc = FM(VP0, SPLW(m._u32[0]));
        acc = FMA(VP1, SPLW(m._u32[1]), acc);
        acc = FMA(VP2, SPLW(m._u32[2]), acc);
        acc = FMA(VP3, SPLW(w), acc);
        for (int i = 0; i < 4; i++) out[4 * r + i] = acc._u32[i];
    }
}
static void mvp(J* j, uint32_t out[16], const u128 M[4])
{
    SPEC_CALL(j->fast, mvp_body, j, out, M);
}
static inline u128 YZX(u128 v) { return V4(v._u32[1], v._u32[2], v._u32[0], v._u32[0]); }
#define CROSS(a, b) YZX(FNMS((b), YZX(a), FM((a), YZX(b))))
/* The inverse of M's 3x3 (BDD8 prologue 0xBDD8..0xBFD4, B010 0xB510..): c[k] =
 * lane k of the cross products (M1 x M2, M2 x M0, M0 x M1); iv3 = 1/det in xyz.
 * The rows of the inverse are fm(c[k], iv3). */
FLOATBODY void minv_body(const int SP, spu_spec_acc* sa, const u128 M[4], u128 c[3], u128* iv3)
{
    const u128 A = CROSS(M[1], M[2]), B = CROSS(M[2], M[0]), C = CROSS(M[0], M[1]), P = FM(C, M[2]);
    for (int k = 0; k < 3; k++) c[k] = V4(A._u32[k], B._u32[k], C._u32[k], 0);
    const u128 det = FA(FA(SPLW(P._u32[0]), SPLW(P._u32[1])), SPLW(P._u32[2]));
    const u128 es = spu_fi(det, spu_frest(det)), iv = FMA(FNMS(es, det, SPLW(F1)), es, es);
    *iv3 = V4(iv._u32[0], iv._u32[0], iv._u32[0], 0);
}
static void minv(J* j, const u128 M[4], u128 c[3], u128* iv3)
{
    SPEC_CALL(j->fast, minv_body, M, c, iv3);
}
/* Matrix kind 11 (B010 0xB510, BDD8 0xCB20): the rows of IN+0xD0 (3 directions)
 * in object space, normalized (0 below 0x0DA2425F), rows 0 and 1 times -1 if
 * IN1[0x179]. Type 0 negates rows 0 and 1 first. */
FLOATBODY void k11_body(const int SP, spu_spec_acc* sa, J* j, const u128 c[3], u128 iv3, int neg01, uint32_t w[12])
{
    const u128 i0 = FM(c[0], iv3), i1 = FM(c[1], iv3), i2 = FM(c[2], iv3);
    const u128 sgn = SPLW(IN1[0x179] ? 0xBF800000u : F1), sm = SPLW(0x80000000u);
    for (int r = 0; r < 3; r++) {
        u128 Wr = LQ(IN + 0xD0 + 16 * r);
        u128 q = FMA(i2, SPL(Wr, 2), FMA(i1, SPL(Wr, 1), FM(i0, SPL(Wr, 0))));
        if (neg01 && r < 2) q = spu_xor(q, sm);
        u128 sq = FM(q, q), l = SPLW(FA(FA(SPLW(sq._u32[0]), SPLW(sq._u32[1])), SPLW(sq._u32[2]))._u32[0]);
        u128 rs = spu_fi(l, spu_frsqest(l));
        rs = FMA(FNMS(l, FM(rs, rs), SPLW(F1)), FM(rs, SPLW(0x3F000000u)), rs);
        u128 n = spu_fcgt(l, SPLW(0x0DA2425Fu))._u32[0] ? FM(q, rs) : SPLW(0);
        if (r < 2) n = FM(sgn, n);
        w[4 * r] = n._u32[0]; w[4 * r + 1] = n._u32[1]; w[4 * r + 2] = n._u32[2]; w[4 * r + 3] = 0;
    }
}
static void f_kind11(J* j, const u128 c[3], u128 iv3, int neg01)
{
    uint32_t w[12];
    SPEC_CALL(j->fast, k11_body, j, c, iv3, neg01, w);
    emit_vec(j, SLOT(11), w, 3);
}
/* the float parts of BDD8's slots 2, 3 and 10 (each only when its slot is on) */
FLOATBODY void bd_body(const int SP, spu_spec_acc* sa, J* j, const u128 M[4], const u128 c[3], u128 iv3, uint32_t w2[12], uint32_t w3[12], u128* v10)
{
    const u128 c0 = c[0], c1 = c[1], c2 = c[2];
    if (SLOT(2) >= 0) {                                 /* 0xC4E8: rows (A, B, C) / det, w a signed zero */
        const u128 nz = SPLW(0x80000000u);
        u128 t = FMA(FMA(c2, nz, FMA(c1, nz, FM(c0, nz))), iv3, V4(0, 0, 0, F1));
        u128 r0 = FM(c0, iv3), r1 = FM(c1, iv3), r2 = FM(c2, iv3);
        for (int r = 0; r < 3; r++) {
            w2[4 * r] = r0._u32[r]; w2[4 * r + 1] = r1._u32[r]; w2[4 * r + 2] = r2._u32[r]; w2[4 * r + 3] = t._u32[r];
        }
    }
    if (SLOT(3) >= 0) {
        for (int r = 0; r < 3; r++) {
            u128 v = M[r]; v._u32[3] = 0;
            u128 sq = FM(v, v);
            u128 l = FA(FA(sq, V4(sq._u32[1], sq._u32[2], sq._u32[3], 0)), V4(sq._u32[2], sq._u32[3], 0, 0));
            l = SPL(l, 0);
            u128 rs = spu_fi(l, spu_frsqest(l));
            u128 nr = FMA(FNMS(l, FM(rs, rs), SPLW(F1)), FM(rs, SPLW(0x3F000000u)), rs);
            u128 o = FM(v, nr); o._u32[3] = 0;
            for (int i = 0; i < 4; i++) w3[4 * r + i] = o._u32[i];
        }
    }
    if (SLOT(10) >= 0) {                                /* 0xCA08: the point IN+0x110 in object space */
        const u128 nT = spu_xor(M[3], SPLW(0x80000000u));
        u128 r3 = FMA(FMA(c2, SPL(nT, 2), FMA(c1, SPL(nT, 1), FM(c0, SPL(nT, 0)))), iv3, V4(0, 0, 0, F1));
        u128 p = LQ(IN + 0x110);
        *v10 = FA(FMA(FM(c2, iv3), SPL(p, 2), FMA(FM(c1, iv3), SPL(p, 1), FM(FM(c0, iv3), SPL(p, 0)))), r3);
    }
}
/* 0xBDD8: type-0 matrices */
static void f_BDD8(J* j, const u128 M[4])
{
    if (!m_changed(j, M)) return;
    for (int r = 0; r < 4; r++) j->prevM[r] = M[r];
    if (SLOT(0) >= 0) {
        uint32_t w[16];
        for (int r = 0; r < 4; r++) for (int i = 0; i < 4; i++) w[4 * r + i] = M[r]._u32[i];
        COV(9); emit_vec(j, SLOT(0), w, 4);
    }
    if (SLOT(1) >= 0) { uint32_t w[16]; mvp(j, w, M); COV(10); emit_vec(j, SLOT(1), w, 4); }
    if (SLOT(2) < 0 && SLOT(3) < 0 && SLOT(10) < 0 && SLOT(11) < 0) return;
    u128 c[3] = { V4(0, 0, 0, 0), V4(0, 0, 0, 0), V4(0, 0, 0, 0) }, iv3 = V4(0, 0, 0, 0), v10 = V4(0, 0, 0, 0);
    uint32_t w2[12], w3[12];
    if (SLOT(2) >= 0 || SLOT(10) >= 0 || SLOT(11) >= 0) minv(j, M, c, &iv3);      /* slot 3 alone does not read the inverse */
    SPEC_CALL(j->fast, bd_body, j, M, c, iv3, w2, w3, &v10);
    if (SLOT(2) >= 0) { COV(11); emit_vec(j, SLOT(2), w2, 3); }
    if (SLOT(3) >= 0) { COV(12); emit_vec(j, SLOT(3), w3, 3); }
    if (SLOT(10) >= 0) { COV(13); emit_v(j, SLOT(10), v10); }
    if (SLOT(11) >= 0) { COV(14); f_kind11(j, c, iv3, 1); }
}
/* 0xB010: type-2 matrix and polygon offset; returns whether the offset is on */
static int f_B010(J* j, const u128 M[4], const uint8_t* E)
{
    if (SLOT(11) >= 0 || SLOT(1) >= 0) {
        if (m_changed(j, M)) {
            for (int r = 0; r < 4; r++) j->prevM[r] = M[r];
            if (SLOT(1) >= 0) { uint32_t w[16]; mvp(j, w, M); COV(15); emit_vec(j, SLOT(1), w, 4); }
            if (SLOT(11) >= 0) { u128 c[3], iv3; minv(j, M, c, &iv3); COV(16); f_kind11(j, c, iv3, 0); }
        }
    }
    if ((E[0] & IN1[0x10F] & 4) && IN[0x153] == 0) {
        room(j, 8); W(j, 0x00040A68); W(j, 1);
        room(j, 12); W(j, 0x00080A78); W(j, F1); W(j, 0x44FA0000);
        COV(17); return 1;
    }
    return 0;
}
/* 0x5488: wait for idle, then method 0x1FD8 = 1 */
static void f_5488(J* j)
{
    room(j, 8); W(j, 0x00040110); W(j, 0);
    room(j, 8); W(j, 0x00041FD8); W(j, 1);
}
/* D6D8 0xEAF8 with 0x186C0, when IN1[9]: the record's box (+0x10 min, +0x1C
 * max) through M, against the previous object's (scr+0x40, zero at job
 * start). A strict overlap on x, y and z gets the barrier, counted in rec[6]. */
FLOATBODY void ov_body(const int SP, spu_spec_acc* sa, const u128 M[4], const uint8_t* rec, u128* pmn, u128* pmx)
{
    u128 lo = V4(R32(rec + 0x10), R32(rec + 0x14), R32(rec + 0x18), R32(rec + 0x18));
    u128 hi = V4(R32(rec + 0x1C), R32(rec + 0x20), R32(rec + 0x24), R32(rec + 0x24));
    u128 c = FM(FA(lo, hi), SPLW(0x3F000000u)), h = FS(hi, c);
    const u128 sm = SPLW(0x80000000u);
    u128 wc = FA(FMA(M[2], SPL(c, 2), FMA(M[1], SPL(c, 1), FM(M[0], SPL(c, 0)))), M[3]);
    u128 e = FMA(SPL(h, 2), spu_andc(M[2], sm), FMA(SPL(h, 0), spu_andc(M[0], sm), FM(SPL(h, 1), spu_andc(M[1], sm))));
    *pmn = FS(wc, e); *pmx = FA(wc, e);
}
static void f_overlap(J* j, const u128 M[4], const uint8_t* rec)
{
    u128 mn, mx;
    SPEC_CALL(j->fast, ov_body, M, rec, &mn, &mx);
    u128 a = mx, b = j->box[0], q = j->box[1], d = mn;
    a._u32[3] = a._u32[2]; b._u32[3] = b._u32[2]; q._u32[3] = q._u32[2]; d._u32[3] = d._u32[2];
    u128 t1 = spu_fcgt(a, b), t2 = spu_fcgt(q, d); COV(18);
    if (t1._u32[0] & t1._u32[1] & t1._u32[2] & t1._u32[3] & t2._u32[0] & t2._u32[1] & t2._u32[2] & t2._u32[3]) {
        f_5488(j); j->rec[6]++; COV(19);
    }
    j->box[0] = mn; j->box[1] = mx;
}
/* D6D8 0xDAB0..0xE0B0: per-object vectors from E, H and IN by slots 12, 4, 17, 13, 14 */
static void f_side(J* j, const uint8_t* E, const uint8_t* H)
{
    if (SLOT(12) >= 0) {                               /* E[2]/64 in x; y..w left in the stack quad */
        j->stk._u32[0] = spu_csflt(SPLW(E[2]), 149)._u32[0];
        COV(20); emit_v(j, SLOT(12), j->stk);
    }
    if (SLOT(4) >= 0) {
        const uint32_t f = spu_csflt(SPLW(E[2]), 149)._u32[0], nf = f ^ 0x80000000u;
        u128 v = (E[0] & 1) ? V4(F1, nf, nf, nf)
               : spu_fceq(SPLW(f), SPLW(F1))._u32[0] ? V4(0, F1, 0, 0) : V4(0xBF800000u, f, f, f);
        COV(21); emit_v(j, SLOT(4), v);
    }
    if (SLOT(17) >= 0) { COV(22); emit_v(j, SLOT(17), SPLW(spu_csflt(SPLW(E[1]), 147)._u32[0])); }   /* E[1]/256 */
    if (SLOT(13) >= 0) {                               /* sprite-sheet cell of frame H[8] in an a x b grid */
        const uint32_t a = R32(IN + 0x240), b = R32(IN + 0x244), ab = a * b;
        if (!ab) { j->fallback |= FB_SIDE; return; }   /* the SPU halts (heqi) on a zero divisor */
        const uint32_t fr = R32(H + 8) % ab, row = fr / a, col = fr % a;
        const u128 one = SPLW(F1), fa = spu_csflt(SPLW(a), 155), fb = spu_csflt(SPLW(b), 155);
        u128 ea = spu_fi(fa, spu_frest(fa)), eb = spu_fi(fb, spu_frest(fb));
        u128 qa = spu_fm(one, ea), qb = spu_fm(one, eb);
        u128 ia = spu_fma(spu_fnms(qa, fa, one), ea, qa), ib = spu_fma(spu_fnms(qb, fb, one), eb, qb);
        u128 x = spu_fm(ia, spu_cuflt(SPLW(col), 155)), y = spu_fm(ib, spu_cuflt(SPLW(row), 155));
        COV(23); emit_v(j, SLOT(13), V4(x._u32[0], y._u32[0], ia._u32[0], ib._u32[0]));
        if (SLOT(14) >= 0) { COV(24); emit_v(j, SLOT(14), V4(R32(IN + 0x248), R32(H + 4), 0, 0)); }
    }
}
/* 0x5B60: vertex attribute 0 format */
static void f_5B60(J* j, uint32_t id)
{
    uint32_t v;
    switch (id) {
    case 0: case 2: v = 0x0C32; break;
    case 1: case 3: case 5: v = 0x0630 | id; break;
    default: return;
    }
    room(j, 8); W(j, 0x00041740); W(j, v);
}
/* 0x5C98: streams and the draw */
static void f_5C98(J* j, const uint8_t* rec)
{
    const uint8_t* L = IN1 + 0xD8;
    if (j->vfmt != R32(rec + 0x4C)) { COV(26); f_5B60(j, R32(rec + 0x4C)); j->vfmt = R32(rec + 0x4C); }
    if (j->streams[0] != R32(rec + 0x38) || j->streams[1] != R32(rec + 0x3C) || j->streams[2] != R32(rec + 0x40)) {
        COV(27); uint32_t n = L[0];
        if (n > 16) n = 16;
        room(j, 8 * n);
        for (uint32_t q = 0; q < n; q++) {
            uint32_t base = R32(rec + 0x38 + 4 * (L[17 + q] & 3));
            W(j, 0x00040000 | (0x1680 + 4 * L[1 + q])); W(j, base + L[33 + q]);
        }
        for (int i = 0; i < 3; i++) j->streams[i] = R32(rec + 0x38 + 4 * i);
    }
    uint32_t nidx = 3 * R16(rec + 4);
    if (nidx) {
        COV(28); uint32_t nw = (nidx + 255) >> 8, ix = R32(rec + 0x44);
        room(j, 4 * (nw + 8));
        W(j, 0x0008181C); W(j, ix & 0x7FFFFFFF); W(j, 0x10 | (ix >> 31));
        W(j, 0x00041808); W(j, 5); W(j, 0x40001824 | (nw << 18));
        uint32_t full = nidx >> 8, i;
        for (i = 0; i < full; i++) W(j, 0xFF000000u + 256 * i);
        if (nidx & 255) W(j, (((nidx & 255) - 1) << 24) | ((256 * full) & 0x00FFFF00));
        W(j, 0x00041808); W(j, 0);
    }
}
/* 0x6FE0: stencil reference */
static void f_6FE0(J* j, const uint8_t* E)
{
    if ((IN1[0x10F] & 0xE0) == 0) return;
    uint32_t ref = E[0] & 0xE0;
    if (j->stencil == ref) return;
    COV(25); room(j, 32);
    W(j, 0x000C0330); W(j, 0x207); W(j, ref); W(j, 0xFF);
    W(j, 0x000C0350); W(j, 0x207); W(j, ref); W(j, 0xFF);
    j->stencil = ref;
}

/* The branches the model lacks that IN1 alone decides (section 10.2),
 * checked at the first object that passes the filter: before it nothing is
 * emitted, and a job none passes writes only its record, whatever the type
 * (11.1). Conservative: a job that might never reach one of them still goes
 * to the SPU. */
static void precheck(J* j, uint32_t type, int mat_on)
{
    if (mat_on) {
        uint32_t n = R32(IN1 + 0x9C);
        if (n > 17) n = 17;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t e = R32(IN1 + 0x58 + 4 * i), t = (e >> 10) & 31;
            if (t > 11) continue;
            if ((t == 0 || t == 2) && (e & 0x8000)) j->fallback |= FB_SRGB;
            else if (t > 4) j->fallback |= FB_CONST;
        }
        if ((int32_t)R32(IN1 + 0xC0) > 0) {
            uint32_t nops = R32(IN1 + 0xC0);
            if (nops > 20) nops = 20;
            for (uint32_t i = 0; i < nops; i++) {
                uint32_t op = R32(IN1 + 0xC4 + 4 * i);
                if (op > 14 || op == 5 || op == 0 || op == 12) continue;
                if (op == 11) { if (S16(IN1 + 0xB0) >= 0) j->fallback |= FB_OP11B; }
                else if (op == 4 || op == 14) continue;
                else j->fallback |= FB_OP;
            }
        }
    }
    if (type == 0) {
        static const int ks[] = { 43, 45, 7, 6, 5, 9, 8 };
        for (unsigned i = 0; i < sizeof ks / sizeof *ks; i++) if (SLOT(ks[i]) >= 0) j->fallback |= FB_SIDE;
        if (IN1[0xD4] ? 1 : IN1[0x17A]) j->fallback |= FB_FPUPLOAD;
        /* slot 12 uploads x = E[2]/64 and leaves y..w of D6D8's stack quad: the r112 saved by 7C58's prologue, which only runs when the
         * material has per-object ops. Without that call the quad is whatever an earlier job left in the local store: not reproducible. */
        if (SLOT(12) >= 0 && !(mat_on && (int32_t)R32(IN1 + 0xC0) > 0)) j->fallback |= FB_SIDE;
    }
}

/* does the lifted loop reject this item? (the instance record E, the pass record H) */
static inline int rejects(J* j, const uint8_t* E, const uint8_t* H)
{
    const uint32_t ew0 = R32(E), hw0 = R32(H);
    return ((hw0 & 0x40000000) && IN[0x151]) || (hw0 & 0x80000000) || (ew0 & 0x08000000) || (IN1[0x0A] && ((ew0 >> 5) & 7) != R32(IN2 + 4));
}
/* the inspection of one item by a pass of the lifted loop, as far as r112 goes (see run()) */
static inline void inspect_r112(J* j, const uint8_t* E, const uint8_t* H, uint32_t* fetch_mat)
{
    if (rejects(j, E, H) || R32(E + 12) == *fetch_mat) return;
    *fetch_mat = R32(E + 12);
    j->r112 = V4(*fetch_mat, R32(E), R32(E + 4), R32(E + 8));
}

/* ---------------- main-pass occlusion cull (HZ_OCCL, FR/round7/occl/DESIGN.md v2) ----------------
 * Four calls reach the helpers below, all of them gated by their first statement: occl_job_begin (job_init_inputs), occl_item (the reject line
 * of run()), occl_close_marker_stream (first line of publish, before anything is PUT) and occl_note_publish (last call of publish, as in the base).
 * An item the helpers hide takes the existing reject path; they write nothing else but the optional marker words (HZ_OCCL_MARK, measure mode only:
 * one pair before every tested item and one reset pair before the list's RETURN, appended by occl_close_marker_stream) and never touch
 * j->fallback, j->bad_ea or j->bad_size.
 * The counters of a job's items are kept in the job and added to the global ones in occl_note_publish: a job that is run twice (direct mode, a
 * product declined after testing) or that publishes nothing counts nothing twice; a job whose items were all hidden publishes no block and so is
 * not counted at all.
 * The profile record of run() (run179 pgo2.profdata) must stay valid, which fixes two details: the reject line of run() adds the 0 / 1 verdict of
 * occl_item (rejects() gives 0 or 1 and so does hz_occl_box_hidden by contract, so the sum is a truth value; a bitwise | leaves "Profile in run
 * partially ignored", so does normalising the verdict in the helper (return hidden != 0), || adds a branch), and the calls of precheck() and
 * object_matrix() below are
 * [[clang::always_inline]] (a second ordinary use takes the single-use inlining of both out of run(), whose record then goes stale). */
extern unsigned long long ps3_ms_now(void);

enum {
    OCCL_TICKET_FLAGS_MASK = 0xFFu,
    OCCL_TICKET_CLASS_SHIFT = 8,
    OCCL_TICKET_CLASS_MASK = 0xFFu,
    OCCL_TICKET_WRITES_MARKERS = 1u << 16,
    OCCL_MODELLED_MATERIAL_SIZE_MAX = 0x300,
    OCCL_PER_OBJECT_OPS_MAX = 20,
    OCCL_OP_TIME_PHASE = 12,
    OCCL_SLOT_OBJECT_SPACE_POINT = 10,
    OCCL_SLOT_OBJECT_SPACE_DIRECTIONS = 11,
    OCCL_SLOT_SPRITE_CELL = 13,
    OCCL_LOCAL_BOX_AXES = 3,
    OCCL_LOCAL_BOX_MIN_AXES_WITH_EXTENT = 2,
    OCCL_SPU_ONLY_FLOAT_BITS = 0x7F800000u,
    OCCL_FLOAT_EXPONENT_BITS = 0x7F800000u,
    OCCL_REPORT_INTERVAL_MS = 10000,
    OCCL_DIRECT_COMPARE_IN_BYTES = 0x380,
    OCCL_DIRECT_COMPARE_IN1_BYTES = 0x180,
    OCCL_DIRECT_COMPARE_IN2_BYTES = 0x10,
    OCCL_ITEM_RECORD_SHIFT = 4,                    /* the instance records (E) are 16 bytes apart */
    OCCL_MARK_VERDICT_UNTESTED = 3,                /* the verdict field's fourth value: the word is not a marker (vk_occl_probe.h) */
    OCCL_FIFO_RETURN = 0x00020000u,
    OCCL_BLOCK_BYTES = 4096
};

enum { OCCL_COMPARE_UNREAD = 0, OCCL_COMPARE_NONE, OCCL_COMPARE_JOBREC, OCCL_COMPARE_NATIVE_CHECK, OCCL_COMPARE_CAPTURE };
static const char* const k_occl_compare_reasons[] = {
    NULL, NULL, "g_spu_jobrec_mode (job recording or replay)", "PS3RECOMP_NATIVE_J204=2 (native checked against the lifted job)", "PS3_JOB204_CAPTURE=1"
};

typedef struct {
    uint64_t jobs, pinned, not_modelled, items_tested, hidden, bad_address, bad_box, markers, resets_not_written;
} occl_counters;
static occl_counters s_occl_counters;
#define OCCL_COUNT(field) ((void)__atomic_add_fetch(&s_occl_counters.field, 1, __ATOMIC_RELAXED))

#ifdef J204_TEST_HOOKS
/* test builds: the harness is a job replay (g_spu_jobrec_mode == SPU_JOBREC_REPLAY), which must not switch the feature off */
static inline int occl_job_recording_is_active(void) { return g_spu_jobrec_mode & ~SPU_JOBREC_REPLAY; }
#else
static inline int occl_job_recording_is_active(void) { return g_spu_jobrec_mode; }
#endif

static int occl_read_compare_state(void)
{
    const char* const native_mode = getenv("PS3RECOMP_NATIVE_J204");
    const char* const capture_mode = getenv("PS3_JOB204_CAPTURE");
    if (occl_job_recording_is_active()) return OCCL_COMPARE_JOBREC;
    if (native_mode && atoi(native_mode) == 2) return OCCL_COMPARE_NATIVE_CHECK;
    if (capture_mode && atoi(capture_mode)) return OCCL_COMPARE_CAPTURE;
    return OCCL_COMPARE_NONE;
}
/* the compare / capture settings are read once; a racing first read gives every thread the same answer */
static const char* occl_compare_mode_reason(void)
{
    static int s_state = OCCL_COMPARE_UNREAD;
    int state = __atomic_load_n(&s_state, __ATOMIC_RELAXED);
    if (state == OCCL_COMPARE_UNREAD) {
        state = occl_read_compare_state();
        __atomic_store_n(&s_state, state, __ATOMIC_RELAXED);
    }
    return k_occl_compare_reasons[state];
}

static inline int occl_markers_are_enabled(void) { return hz_occl_mode() == HZ_OCCL_MEASURE && hz_occl_mark(); }

static void occl_announce_first_use(void)
{
    static int s_announced;
    if (__atomic_exchange_n(&s_announced, 1, __ATOMIC_ACQ_REL)) return;
    fprintf(stderr, "[occl-cull] job204: on (mode %d), marker %d\n", hz_occl_mode(), occl_markers_are_enabled() ? 1 : 0);
}

static void occl_print_counters(FILE* out)
{
    const occl_counters c = s_occl_counters;
    fprintf(out, "[occl-cull] job204: jobs %llu, pinned %llu, not modelled %llu, items tested %llu, hidden %llu, bad address %llu, bad box %llu, markers %llu\n",
            (unsigned long long)c.jobs, (unsigned long long)c.pinned, (unsigned long long)c.not_modelled, (unsigned long long)c.items_tested,
            (unsigned long long)c.hidden, (unsigned long long)c.bad_address, (unsigned long long)c.bad_box, (unsigned long long)c.markers);
    if (c.resets_not_written)
        fprintf(out, "[occl-cull] job204: marker reset not written (no room in the last block or no RETURN there): %llu\n", (unsigned long long)c.resets_not_written);
}

static void occl_print_counters_when_due(void)
{
    static uint64_t s_last_print_ms;
    const uint64_t now_ms = ps3_ms_now();
    uint64_t last_ms = __atomic_load_n(&s_last_print_ms, __ATOMIC_RELAXED);
    if (!last_ms) {
        __atomic_compare_exchange_n(&s_last_print_ms, &last_ms, now_ms ? now_ms : 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return;
    }
    if (now_ms < last_ms + OCCL_REPORT_INTERVAL_MS) return;
    if (__atomic_compare_exchange_n(&s_last_print_ms, &last_ms, now_ms, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) occl_print_counters(stderr);
}

/* run() 852-854: the job has a material (constants, textures or per-object ops) */
static inline int occl_material_is_on(J* j)
{
    const uint8_t* D = IN1 + 0x1C;
    return R32(D + 0x38) || R32(D + 0x80) || S16(IN1 + 0xA4) >= 0 || S16(IN1 + 0xA6) >= 0 ||
           S16(IN1 + 0xA8) >= 0 || S16(IN1 + 0xAC) >= 0 || S16(IN1 + 0xAA) >= 0 ||
           S16(IN1 + 0xAE) >= 0 || S16(IN1 + 0xB0) >= 0;
}

/* DESIGN 4 rule 2: only a job the native models in full is ever culled in; precheck() is the native's own test of the branches it lacks */
static int occl_job_is_modelled(J* j)
{
    const uint32_t type = R32(IN1 + 4);
    if (type != 0 && type != 2) return 0;
    if (((R32(IN1 + 0xBC) + 15) & ~15u) > OCCL_MODELLED_MATERIAL_SIZE_MAX) return 0;
    const int fallback_before = j->fallback;
    [[clang::always_inline]] precheck(j, type, occl_material_is_on(j));
    const int has_declined = j->fallback != fallback_before;
    j->fallback = fallback_before;
    return !has_declined;
}

/* DESIGN 3.6: the reasons a mesh may leave its record box */
static uint32_t occl_job_class(J* j)
{
    uint32_t cls = 0;
    if (IN1[9] == 0) cls |= HZ_OCCL_CLS_NOBOX;
    if (SLOT(OCCL_SLOT_OBJECT_SPACE_POINT) >= 0) cls |= HZ_OCCL_CLS_SLOT10;
    if (SLOT(OCCL_SLOT_OBJECT_SPACE_DIRECTIONS) >= 0) cls |= HZ_OCCL_CLS_SLOT11;
    if (SLOT(OCCL_SLOT_SPRITE_CELL) >= 0) cls |= HZ_OCCL_CLS_SLOT13;
    uint32_t ops = R32(IN1 + 0xC0);
    if (ops > OCCL_PER_OBJECT_OPS_MAX) ops = OCCL_PER_OBJECT_OPS_MAX;
    for (uint32_t i = 0; i < ops; i++)
        if (R32(IN1 + 0xC4 + 4 * i) == OCCL_OP_TIME_PHASE) cls |= HZ_OCCL_CLS_OP12;
    return cls;
}

static void occl_fill_view(J* j, hz_occl_view* view)
{
    memset(view, 0, sizeof *view);
    view->view0 = R32(IN + 0x2C);
    view->view1 = R32(IN + 0x30);
    view->bucket = R32(IN1) & 0xFF;
    view->cls = occl_job_class(j);
    view->relative = IN1[0x178] != 0;
    memcpy(view->vp_be, IN + 0x80, sizeof view->vp_be);
    if (view->relative) memcpy(view->origin_be, IN + 0xC0, sizeof view->origin_be);
}

static int occl_take_ticket_from_direct_product(J* j);

/* The verification run of a direct-mode job takes the product's ticket, or its lack of one, whatever the mode is now: a force-off between the two runs
 * must not make the runs differ. The take never calls the core, and is a plain no (no product, or a product built with the feature off) when HZ_OCCL
 * is off. */
static __attribute__((noinline)) void occl_job_begin(J* j)
{
    if (occl_take_ticket_from_direct_product(j)) { OCCL_COUNT(jobs); OCCL_COUNT(pinned); return; }
    if (hz_occl_mode() == HZ_OCCL_OFF) return;
    const char* const compare_reason = occl_compare_mode_reason();
    if (compare_reason) { hz_occl_force_off(compare_reason); return; }
    occl_announce_first_use();
    OCCL_COUNT(jobs);
    j->occl_began = 1;
    occl_print_counters_when_due();
    if (!occl_job_is_modelled(j)) { OCCL_COUNT(not_modelled); return; }
    hz_occl_view view;
    occl_fill_view(j, &view);
    const hz_occl_ticket ticket = hz_occl_job_begin(&view);
    if (!ticket.grid) return;
    j->occl_grid = ticket.grid;
    j->occl_ticket = (ticket.flags & OCCL_TICKET_FLAGS_MASK) | (view.cls << OCCL_TICKET_CLASS_SHIFT) |
                     (occl_markers_are_enabled() ? OCCL_TICKET_WRITES_MARKERS : 0u);
}

/* the box words as the SPU reads them: no infinity or NaN (such a word is a large finite number there), a zero exponent is zero */
static inline int occl_float_bits_are_spu_only(uint32_t bits) { return (bits & 0x7FFFFFFFu) >= OCCL_SPU_ONLY_FLOAT_BITS; }
static inline float occl_float_from_spu_bits(uint32_t bits)
{
    if ((bits & OCCL_FLOAT_EXPONENT_BITS) == 0) bits = 0;
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}
/* contract rule 3: max >= min on all three axes and max > min on at least two */
static int occl_local_box_is_valid(const uint8_t* rec)
{
    int axes_with_extent = 0;
    for (int axis = 0; axis < OCCL_LOCAL_BOX_AXES; axis++) {
        const uint32_t min_bits = R32(rec + 0x10 + 4 * axis), max_bits = R32(rec + 0x1C + 4 * axis);
        if (occl_float_bits_are_spu_only(min_bits) || occl_float_bits_are_spu_only(max_bits)) return 0;
        const float min_value = occl_float_from_spu_bits(min_bits), max_value = occl_float_from_spu_bits(max_bits);
        if (!(max_value >= min_value)) return 0;
        if (max_value > min_value) axes_with_extent++;
    }
    return axes_with_extent >= OCCL_LOCAL_BOX_MIN_AXES_WITH_EXTENT;
}

#ifdef J204_TEST_HOOKS
/* test builds: J204_OCCL_HIDE=all hides every item the helper reaches; J204_OCCL_HIDE=<file> hides the items the file lists, one per line,
 * "<call serial> e|h <hex guest address>": the item's E record, or every item whose H record sits there (j204_test_serial(): the n-th call
 * of j204_main). The core is not asked for such a job's items. */
unsigned j204_test_serial(void);
enum { OCCL_HIDE_UNREAD = 0, OCCL_HIDE_LOADING, OCCL_HIDE_OFF, OCCL_HIDE_ALL, OCCL_HIDE_LISTED };
static int s_occl_hide_state = OCCL_HIDE_UNREAD;
static uint64_t* s_occl_hide_keys;
static size_t s_occl_hide_count;
static uint64_t occl_hide_key(uint32_t serial, int is_h_record, uint32_t address)
{
    return ((uint64_t)serial << 33) | ((uint64_t)(is_h_record != 0) << 32) | address;
}
static int occl_hide_key_compare(const void* a, const void* b)
{
    const uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return x < y ? -1 : x > y;
}
static void occl_load_hide_setting(void)
{
    const char* const setting = getenv("J204_OCCL_HIDE");
    int state = OCCL_HIDE_OFF;
    if (setting && !strcmp(setting, "all")) state = OCCL_HIDE_ALL;
    else if (setting && *setting) {
        FILE* const list = fopen(setting, "r");
        size_t capacity = 0;
        unsigned serial;
        char kind;
        unsigned address;
        if (!list) { fprintf(stderr, "[occl-test] cannot open J204_OCCL_HIDE=%s\n", setting); abort(); }
        while (fscanf(list, "%u %c %x", &serial, &kind, &address) == 3) {
            if (s_occl_hide_count == capacity) {
                capacity = capacity ? 2 * capacity : 1024;
                s_occl_hide_keys = (uint64_t*)realloc(s_occl_hide_keys, capacity * sizeof *s_occl_hide_keys);
                if (!s_occl_hide_keys) abort();
            }
            s_occl_hide_keys[s_occl_hide_count++] = occl_hide_key(serial, kind == 'h', address);
        }
        fclose(list);
        qsort(s_occl_hide_keys, s_occl_hide_count, sizeof *s_occl_hide_keys, occl_hide_key_compare);
        state = OCCL_HIDE_LISTED;
    }
    __atomic_store_n(&s_occl_hide_state, state, __ATOMIC_RELEASE);
}
static int occl_hide_state(void)
{
    int state = __atomic_load_n(&s_occl_hide_state, __ATOMIC_ACQUIRE);
    if (state == OCCL_HIDE_UNREAD) {
        int expected = OCCL_HIDE_UNREAD;
        if (__atomic_compare_exchange_n(&s_occl_hide_state, &expected, OCCL_HIDE_LOADING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) occl_load_hide_setting();
    }
    while ((state = __atomic_load_n(&s_occl_hide_state, __ATOMIC_ACQUIRE)) == OCCL_HIDE_LOADING) {}
    return state;
}
static int occl_hide_lists_item(const uint8_t* E, const uint8_t* H)
{
    const uint32_t serial = j204_test_serial();
    const uint64_t e_key = occl_hide_key(serial, 0, (uint32_t)(E - vm_base)), h_key = occl_hide_key(serial, 1, (uint32_t)(H - vm_base));
    return bsearch(&e_key, s_occl_hide_keys, s_occl_hide_count, sizeof *s_occl_hide_keys, occl_hide_key_compare) != NULL ||
           bsearch(&h_key, s_occl_hide_keys, s_occl_hide_count, sizeof *s_occl_hide_keys, occl_hide_key_compare) != NULL;
}
static int occl_test_hides_item(const uint8_t* E, const uint8_t* H)
{
    const int state = occl_hide_state();
    if (state == OCCL_HIDE_ALL) return 1;
    return state == OCCL_HIDE_LISTED && occl_hide_lists_item(E, H);
}
/* J204_OCCL_JOBINFO=<file>: one line per job when it is over, "serial type slot12 tracked_ops ticketed fallback items_tested", for the masks, the choice of
 * truth in the rejected-item comparison and the count of jobs that decline after a tested item */
static void occl_test_dump_job_info(J* j)
{
    static FILE* info;
    static int opened;
    if (!opened) {
        const char* const path = getenv("J204_OCCL_JOBINFO");
        info = path && *path ? fopen(path, "w") : NULL;
        opened = 1;
    }
    if (!info) return;
    const int tracked_ops = occl_material_is_on(j) && (int32_t)R32(IN1 + 0xC0) > 0;
    fprintf(info, "%u %u %d %d %d %x %u\n", j204_test_serial(), R32(IN1 + 4), SLOT(12), tracked_ops, j->occl_grid != NULL, (unsigned)j->fallback,
            j->occl_test_items_tested);
    fflush(info);
}
/* test builds: the box this helper computes for item N must be the box the job's own f_overlap stores in j->box when it processes item N
 * (type 0 with IN1[9]); compared at the next call of the helper, which is where the same J still holds it */
typedef struct { const J* job; unsigned serial; int armed; u128 mn, mx; } occl_previous_box;
static _Thread_local occl_previous_box t_occl_previous_box;
static unsigned long long s_occl_box_checks, s_occl_box_mismatches;
static unsigned long long s_occl_reject_sum_checks, s_occl_reject_sum_above_one;
static void occl_test_check_previous_box(const J* j)
{
    occl_previous_box* const previous = &t_occl_previous_box;
    const int comparable = previous->armed && previous->job == j && previous->serial == j204_test_serial();
    previous->armed = 0;
    if (!comparable) return;
    __atomic_add_fetch(&s_occl_box_checks, 1, __ATOMIC_RELAXED);
    for (int lane = 0; lane < 3; lane++)
        if (j->box[0]._u32[lane] != previous->mn._u32[lane] || j->box[1]._u32[lane] != previous->mx._u32[lane]) {
            __atomic_add_fetch(&s_occl_box_mismatches, 1, __ATOMIC_RELAXED);
            return;
        }
}
static void occl_test_remember_box(const J* j, u128 mn, u128 mx, int hidden)
{
    t_occl_previous_box = (occl_previous_box){ j, j204_test_serial(), !hidden && R32(IN1 + 4) == 0 && IN1[9] != 0, mn, mx };
}
__attribute__((destructor)) static void occl_test_print_counters_at_exit(void)
{
    if (s_occl_counters.jobs) occl_print_counters(stderr);
    if (s_occl_box_checks || s_occl_box_mismatches)
        fprintf(stderr, "[occl-test] box against f_overlap: checks %llu, mismatches %llu\n", s_occl_box_checks, s_occl_box_mismatches);
    if (s_occl_reject_sum_checks)
        fprintf(stderr, "[occl-test] rejects() + occl_item(): items checked %llu, sum above 1 %llu\n", s_occl_reject_sum_checks, s_occl_reject_sum_above_one);
}
#endif

#ifdef J204_TEST_HOOKS
#define OCCL_ITEM_BODY occl_item_decision
#else
#define OCCL_ITEM_BODY occl_item
#endif
static __attribute__((noinline)) int OCCL_ITEM_BODY(J* j, const uint8_t* E, const uint8_t* H)
{
    if (!j->occl_grid || j->fallback) return 0;
#ifdef J204_TEST_HOOKS
    occl_test_check_previous_box(j);
#endif
    if (rejects(j, E, H)) return 0;
#ifdef J204_TEST_HOOKS
    j->occl_test_items_tested++;
#endif
    const uint32_t ticket = j->occl_ticket, flags = ticket & OCCL_TICKET_FLAGS_MASK;
    const int counts_verdicts = (flags & HZ_OCCL_T_RECORD) != 0;
#ifdef J204_TEST_HOOKS
    if (occl_hide_state() != OCCL_HIDE_OFF) {
        const int hides = occl_test_hides_item(E, H);
        if (counts_verdicts) { j->occl_tally.items_tested++; if (hides) j->occl_tally.hidden++; }
        return hides;
    }
#endif
    const uint32_t record_ea = R32(E + 4) & ~15u;
    const uint32_t transform_ea = R32(H + 0x14) + 48 * R16(E + 8);
    const uint32_t scale_ea = R32(H + 0x1C) + 64 * R16(E + 10);
    if (!ea_ok(record_ea, 0xB0) || !ea_ok(transform_ea, 48) || !ea_ok(scale_ea, 64)) {
        if (counts_verdicts) j->occl_tally.bad_address++;
        return 0;
    }
    const uint8_t* const rec = vm_base + record_ea;
    if (!occl_local_box_is_valid(rec)) {
        if (counts_verdicts) j->occl_tally.bad_box++;
        return 0;
    }
    u128 M[4], mn, mx;
    [[clang::always_inline]] object_matrix(j, M, rec, vm_base + transform_ea, vm_base + scale_ea);
    SPEC_CALL(j->fast, ov_body, M, rec, &mn, &mx);
    const uint32_t mn_bits[3] = { mn._u32[0], mn._u32[1], mn._u32[2] }, mx_bits[3] = { mx._u32[0], mx._u32[1], mx._u32[2] };
    const uint32_t cls = (ticket >> OCCL_TICKET_CLASS_SHIFT) & OCCL_TICKET_CLASS_MASK;
    int verdict = HZ_OCCL_V_DRAW;
    const int hidden = hz_occl_box_hidden(j->occl_grid, flags, cls, mn_bits, mx_bits, &verdict);
#ifdef J204_TEST_HOOKS
    occl_test_remember_box(j, mn, mx, hidden);
#endif
    if (counts_verdicts) { j->occl_tally.items_tested++; if (hidden) j->occl_tally.hidden++; }
    if (ticket & OCCL_TICKET_WRITES_MARKERS) {
        if (!j->occl_marker_seq) j->occl_marker_base = (uint32_t)(E - vm_base) >> OCCL_ITEM_RECORD_SHIFT;
        room(j, 8);
        W(j, HZ_OCCL_MARK_HEADER);
        W(j, HZ_OCCL_MARK_ARG(verdict, cls, j->occl_marker_base + j->occl_marker_seq++));
        if (counts_verdicts) j->occl_tally.markers++;
    }
    return hidden;
}
#ifdef J204_TEST_HOOKS
/* the reject line of run() adds rejects() and the verdict of the helper: for every item, in every state, the sum must be 0 or 1 (a core that
 * returned another non-zero value would break it); the exit line says how many items were checked and how many broke the rule */
static __attribute__((noinline)) int occl_item(J* j, const uint8_t* E, const uint8_t* H)
{
    const int verdict = occl_item_decision(j, E, H);
    __atomic_add_fetch(&s_occl_reject_sum_checks, 1, __ATOMIC_RELAXED);
    if (rejects(j, E, H) + verdict > 1) __atomic_add_fetch(&s_occl_reject_sum_above_one, 1, __ATOMIC_RELAXED);
    return verdict;
}
#endif

/* DESIGN 5.8 and review M3: a marker word stays in the engine's register file until another one is written, so a tested item that issues no
 * queried draw would hand its verdict to the next queried draw of anything else. One reset pair (verdict field 3, which the probe treats as untested)
 * goes in front of the list's final RETURN. It is written here, called first in publish(): after the last item and before the blocks are PUT,
 * because run() ends the list itself and may not call the helpers (and the call stays out of the loops, which the profile record of publish() depends
 * on). Whatever the mode is now, a job that wrote markers closes its stream (a force-off after its items were tested must not leave it open). The
 * words are a function of the job's state alone, so the two runs of a direct-mode job write the same ones. */
static __attribute__((noinline)) void occl_close_marker_stream(J* j)
{
    if (!j->nblocks || !(j->occl_ticket & OCCL_TICKET_WRITES_MARKERS) || !j->occl_marker_seq) return;
    Block* const last = &j->blocks[j->nblocks - 1];
    const uint32_t reset_bytes = 2 * sizeof(uint32_t);
    if (last->used < sizeof(uint32_t) || last->used + reset_bytes > OCCL_BLOCK_BYTES) { OCCL_COUNT(resets_not_written); return; }
    uint8_t* const return_word = last->data + last->used - sizeof(uint32_t);
    if (R32(return_word) != OCCL_FIFO_RETURN) { OCCL_COUNT(resets_not_written); return; }
    P32(return_word, HZ_OCCL_MARK_HEADER);
    P32(return_word + 4, HZ_OCCL_MARK_ARG(OCCL_MARK_VERDICT_UNTESTED, 0, 0));
    P32(return_word + 8, OCCL_FIFO_RETURN);
    last->used += reset_bytes;
}

static void occl_commit_tally(const occl_job_tally* tally)
{
    __atomic_add_fetch(&s_occl_counters.items_tested, tally->items_tested, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_occl_counters.hidden, tally->hidden, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_occl_counters.bad_address, tally->bad_address, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_occl_counters.bad_box, tally->bad_box, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_occl_counters.markers, tally->markers, __ATOMIC_RELAXED);
}

/* hz_occl_note_list wants the first 16 bytes of the list as they will be in guest memory: the block as it is PUT, that is the used part, then
 * zeros (publish zero-fills the rest, or puts the JUMP of a block that is not the last). A first block shorter than 16 bytes is not noted when
 * a JUMP could be in those bytes: the list is then drawn in full. */
static int occl_first_bytes_as_put(const J* j, uint8_t first16[16])
{
    const Block* const first = &j->blocks[0];
    const uint32_t bytes = first->used < 16 ? first->used : 16;
    if (bytes < 16 && j->nblocks > 1) return 0;
    memset(first16, 0, 16);
    memcpy(first16, first->data, bytes);
    return 1;
}

/* publish(), last: the blocks are PUT. A job that holds a ticket commits its tally whatever the mode is now; the core is told of the list only
 * while the feature is on. */
static __attribute__((noinline)) void occl_note_publish(J* j)
{
    if (!j->nblocks) return;
    if (j->occl_grid) occl_commit_tally(&j->occl_tally);
    if (hz_occl_mode() == HZ_OCCL_OFF) return;
    uint8_t first16[16];
    if (!occl_first_bytes_as_put(j, first16)) return;
    hz_occl_view view;
    occl_fill_view(j, &view);
    hz_occl_note_list(j->blocks[0].ea, first16, &view);
}

/* The job's main, 0x12C50. */
static void run(J* j)
{
    const int fast = j->fast;
    uint32_t type = R32(IN1 + 4);
    const uint8_t* D = IN1 + 0x1C;
    const int mat_on = R32(D + 0x38) || R32(D + 0x80) || S16(IN1 + 0xA4) >= 0 || S16(IN1 + 0xA6) >= 0 ||
                       S16(IN1 + 0xA8) >= 0 || S16(IN1 + 0xAC) >= 0 || S16(IN1 + 0xAA) >= 0 ||
                       S16(IN1 + 0xAE) >= 0 || S16(IN1 + 0xB0) >= 0;

    /* 0x4328: range selection */
    uint32_t cur = R32(G(j, R32(IN + 4), 4));
    uint32_t n = (uint32_t)((int32_t)(cur - R32(IN + 0)) >> 9);
    if (n > 100) n = 100;
    j->nq = n;
    const uint8_t* Q = n ? G(j, R32(IN + 0), n * 512) : 0;
    if (j->fallback) return;
    uint32_t rb[100], re[100]; int front = 0, back = (int)n;
    uint32_t b = R32(IN1 + 0) & 0xFF;
    for (uint32_t k = 0; k < n; k++) {
        const uint8_t* r = Q + 512 * k;
        if (R32(r) != R32(IN + 0x2C) || R32(r + 4) != R32(IN + 0x30)) continue;
        int32_t s = R16(r + 0x0E + 2 * b), e = R16(r + 0x10 + 2 * b);
        if (IN1[0x0A] == 0) {
            int32_t N = (int32_t)R32(IN2), i = (int32_t)R32(IN2 + 4);
            if (N <= 0) { j->fallback |= FB_TYPE; return; }
            int32_t c = (e - s + N - 1) / N; int32_t s2 = (int32_t)((uint32_t)s + (uint32_t)c * (uint32_t)i); if (!(e > s2)) s2 = e;
            int32_t e2 = (int32_t)((uint32_t)s2 + (uint32_t)c); if (!(e > e2)) e2 = e; s = s2; e = e2;
        }
        if (s == e) continue;
        int idx = r[12] ? --back : front++;
        rb[idx] = R32(r + 8) + 8 * s; re[idx] = R32(r + 8) + 8 * e;
    }
    int nr = front;
    for (int i = back; i < (int)n; i++) { rb[nr] = rb[i]; re[nr] = re[i]; nr++; }
    if (!nr) return;

    j->ring_ea = R32(IN + 8); j->delta = R32(IN + 0xC); j->limit = R32(IN + 0x10);
    j->op5cache = SPLW(F1); j->streams[0] = j->streams[1] = j->streams[2] = 0x7FFFFFFF; j->stencil = 0xFFFFFFFF; j->tex194 = 0xFFFFFFFF;
    j->need_mat = SLOT(0) >= 0 || SLOT(1) >= 0 || SLOT(2) >= 0 || SLOT(3) >= 0 || SLOT(10) >= 0 || SLOT(11) >= 0;
    const uint32_t matsz = (R32(IN1 + 0xBC) + 15) & ~15u;
    j->matsz = matsz;
    int started = 0;

    for (int r = 0; r < nr; r++) {
        if (re[r] < rb[r] || re[r] - rb[r] > 0x100000) { j->bad_ea = rb[r]; j->bad_size = 0xF3; j->fallback |= FB_EA; return; }
        const uint8_t* items = G(j, rb[r], re[r] - rb[r]);
        if (j->fallback) return;                /* the zero stand-in is smaller than a range can be */
        uint32_t cnt = (re[r] - rb[r]) >> 3; j->nitems += cnt; j->nrange++; j->lastcnt = cnt;
        uint32_t last_mat = 0; const uint8_t* old_mat = 0; const uint8_t* mat = 0;
        /* main's r112, which 7C58's prologue saves at main's sp - 0x210 (the stale quad of slot 12, see precheck). The lifted item loop is a software
         * pipeline over RAW item numbers: pass i inspects item i (a passing item whose material word, lane 0, differs from the last one loaded loads
         * r112 := its E record rotated by 12 bytes = (w3, w0, w1, w2); a rejected item loads nothing) and then processes item i - 1, whose 7C58 saves
         * r112. So item k's call sees the inspections of items 0..k+1, rejected ones as no-ops, and not those of k+2 on. 0 at the start of a range.
         * The next item's records are fetched one iteration early anyway (En, Hn), so the inspection of item k+1 is made on them before item k. */
        const int track_r112 = mat_on && (int32_t)R32(IN1 + 0xC0) > 0;
        uint32_t fetch_mat = 0;
        j->r112 = V4(0, 0, 0, 0);
        int pend = -1, pend_o = 0; j->lt = 0; j->wo = 0;       /* the tag of the last wait of the lifted pipeline (see j204_main) */
        const uint8_t* En = G(j, R32(items), 16);               /* item k's records; item k+1's are fetched during item k */
        const uint8_t* Hn = G(j, R32(items + 4), 48);
        for (uint32_t k = 0; k < cnt; k++) {
            const uint8_t* E = En; const uint8_t* H = Hn;
            if (k + 1 < cnt) { En = G(j, R32(items + 8 * k + 8), 16); Hn = G(j, R32(items + 8 * k + 12), 48); } else En = Hn = 0;
            if (fast & 2) {
                if (En && !j->fallback) {        /* the next item's records are in the cache soon: ask for the data they point to */
                    PF(vm_base + (R32(En + 4) & ~15u)); PF(vm_base + (R32(En + 4) & ~15u) + 64); PF(vm_base + (R32(En + 4) & ~15u) + 128);
                    PF(vm_base + R32(Hn + 0x14) + 48 * R16(En + 8)); PF(vm_base + R32(Hn + 0x1C) + 64 * R16(En + 10));
                    PF(vm_base + R32(Hn + 0x1C) + 64 * R16(En + 10) + 63);
                    if (mat_on) for (uint32_t o = 0; o < matsz && o < 0x300; o += 64) PF(vm_base + R32(En + 12) + o);
                }
                if (k + 2 < cnt) { PF(vm_base + R32(items + 8 * k + 16)); PF(vm_base + R32(items + 8 * k + 20)); }
            }
            int reject = rejects(j, E, H) + occl_item(j, E, H);
            if (track_r112) {                    /* passes 0 .. k + 1 of the lifted loop have inspected their items before item k is processed */
                if (k == 0) inspect_r112(j, E, H, &fetch_mat);
                if (En) inspect_r112(j, En, Hn, &fetch_mat);
            }
            /* the lifted loop waits item k's instance tag, then the data tag of the previous passing item */
            j->lt = k % 3; j->wo = 0;
            if (pend >= 0) { j->lt = pend % 3; j->wo = pend_o; }
            pend = reject ? -1 : (int)k;
            const uint32_t ov0 = j->novf;
            if (reject) {
#ifdef J204_TEST_HOOKS
                COV(32); if (track_r112 && SLOT(12) >= 0) COV(33);
#endif
                continue;
            }
            if (!started) {
                started = 1;
                if (type != 0 && type != 2) { j->fallback |= FB_TYPE; return; }
                precheck(j, type, mat_on);
                if (matsz > 0x300) { j->bad_ea = matsz; j->bad_size = 0xF2; j->fallback |= FB_EA; }
                if (j->fallback) return;
            }
            int changed = 0;
            if (mat_on && R32(E + 12) != last_mat) { mat = G(j, R32(E + 12), matsz); last_mat = R32(E + 12); changed = 1; }
            if (mat_on && !mat) { j->fallback |= FB_STALE; return; }   /* material word 0 on the range's first passing item: the lifted loop loads nothing and works on what the local store holds */
            const uint8_t* rec = G(j, R32(E + 4) & ~15u, 0xB0);
            const uint8_t* T = G(j, R32(H + 0x14) + 48 * R16(E + 8), 48);
            const uint8_t* S = G(j, R32(H + 0x1C) + 64 * R16(E + 10), 64);
            uint32_t nx = R32(H + 0x20);
            if (nx > 16) { j->bad_ea = nx; j->bad_size = 0xF4; j->fallback |= FB_EA; return; }
            const uint8_t* extra = nx ? G(j, R32(H + 0x24), 64 * nx) : 0;
            if (j->fallback) return;
            if (mat_on) {
                if (changed) { f_143F0(j, mat); f_15E78(j, mat, old_mat); old_mat = mat; }
                if ((int32_t)R32(IN1 + 0xC0) > 0) {
                    j->stk = j->r112; j->stk_set = 1;       /* track_r112 holds here */
#ifdef J204_TEST_HOOKS
                    COV(31); j204_test_r112_model(j->r112);
                    if (En && rejects(j, En, Hn)) { COV(34); if (SLOT(12) >= 0) COV(35); }
#endif
                    f_7C18(j, mat, E, extra, nx);
                }
            }
            u128 M[4]; object_matrix(j, M, rec, T, S);
            if (type == 0) {
                if (j->need_mat) f_BDD8(j, M);
                if (IN1[9]) f_overlap(j, M, rec);
                f_side(j, E, H);
                f_6FE0(j, E);
                f_5C98(j, rec);
            } else {
                int po = f_B010(j, M, E);
                f_5C98(j, rec);
                if (po) { room(j, 8); W(j, 0x00040A68); W(j, 0); }
            }
            j->rec[2] += 1; j->rec[5] += R16(rec + 4);
            pend_o = j->novf != ov0;
            if (j->fallback) return;
        }
        if (pend >= 0) { j->lt = pend % 3; j->wo = pend_o; }
    }
    j->rec[1] = j->has_block ? j->done + j->cursor - 4096 : 0xFFFFFFFCu;
    if (j->nblocks) {
        const uint32_t ov1 = j->novf;
        if (j->vfmt) f_5B60(j, 0);
        if (j->novf != ov1) j->wo = 1;
        W(j, 0x00020000);
        j->blocks[j->nblocks - 1].used = j->cursor;
    }
}
#undef IN
#undef IN1
#undef IN2

#if defined(__SWITCH__) || defined(J204_DIRECT_TEST)
/* DESIGN 5.5: the verification run of a direct-mode job takes the ticket of the run that built the product, whatever the core would say now.
 * It counts nothing (no HZ_OCCL_T_RECORD) and never calls the core; it takes the product's tally, which this run publishes (the product itself is not
 * published when the run is a shadow check). A product built with the feature off has nothing to take: the first statements make that case cost one
 * thread-local load when HZ_OCCL is off. Only a product built from the same inputs qualifies: another job 204 can run on this thread inside the verification run.
 * Defined here because IN, IN1 and IN2 are macros above this point. */
static int occl_take_ticket_from_direct_product(J* j)
{
    const job204_direct_shadow* const shadow = wws_job204_direct_shadow;
    const J* const product = shadow ? shadow->product : NULL;
    if (!product || product == j || !product->occl_began) return 0;
    if (memcmp(product->IN, j->IN, OCCL_DIRECT_COMPARE_IN_BYTES) != 0 || memcmp(product->IN1, j->IN1, OCCL_DIRECT_COMPARE_IN1_BYTES) != 0 ||
        memcmp(product->IN2, j->IN2, OCCL_DIRECT_COMPARE_IN2_BYTES) != 0) return 0;
    j->occl_grid = product->occl_grid;
    j->occl_ticket = product->occl_ticket & ~(uint32_t)HZ_OCCL_T_RECORD;
    j->occl_tally = product->occl_tally;
    return 1;
}
#else
static int occl_take_ticket_from_direct_product(J* j) { (void)j; return 0; }
#endif

static void job_init_inputs(J* j, const uint8_t* input, const uint8_t* material, const uint8_t* partition)
{
    memset(j, 0, offsetof(J, blocks));
    j->IN = input;
    j->IN1 = material;
    j->IN2 = partition;
    j->fast = fast_mask();
    occl_job_begin(j);
}

static void job_init(J* j, spu_context* ctx)
{
    uint32_t in = ctx->gpr[3]._u32[0] & SPU_LS_MASK & ~15u;
    const bool bad_input = in > SPU_LS_SIZE - 0x520;
    if (bad_input) in = 0;
    const uint8_t* input = ctx->ls + in;
    job_init_inputs(j, input, input + 0x380, input + 0x500);
    if (bad_input) j->fallback |= FB_EA;
    j->out = ctx->gpr[9]._u32[0] & SPU_LS_MASK & ~15u;
    j->stk_ls = (ctx->gpr[1]._u32[0] - 0x9B0u) & SPU_LS_MASK & ~15u;
}

#if defined(__SWITCH__) || defined(J204_DIRECT_TEST)
static _Thread_local J* t_direct;

job204_render_product* job204_prepare_direct(const uint8_t* input, const uint8_t* material,
                                             const uint8_t* partition)
{
    const uint32_t type = R32(material + 4);
    const uint32_t bucket = R32(material) & 0xFFu;
    const uint32_t parts = R32(partition);
    const uint32_t part = R32(partition + 4);
    if ((type != 0 && type != 2) || bucket > (512 - 0x12) / 2 || R32(partition + 12) ||
        (!material[0x0A] && (!parts || parts > 64 || part >= parts))) return NULL;
    if (!t_direct) {
        t_direct = (J*)calloc(1, sizeof(J));
        if (!t_direct) return NULL;
    }
    J* prepared = t_direct;
    const unsigned float_mode = spu_float_mode_enter();
    job_init_inputs(prepared, input, material, partition);
    run(prepared);
    spu_float_mode_leave(float_mode);
    if (prepared->fallback || !prepared->nblocks || !ea_ok(prepared->ring_ea, 4) ||
        (prepared->ring_ea & 3u) || prepared->limit < 4096) return NULL;
    return prepared;
}

static bool direct_product_matches(const J* candidate, const J* staged)
{
    if (candidate->nblocks != staged->nblocks || candidate->nrange != staged->nrange ||
        candidate->ring_ea != staged->ring_ea || candidate->limit != staged->limit ||
        candidate->delta != staged->delta ||
        memcmp(candidate->rec, staged->rec, sizeof staged->rec) != 0 ||
        memcmp(candidate->IN, staged->IN, 0x380) != 0 ||
        memcmp(candidate->IN1, staged->IN1, 0x180) != 0 ||
        memcmp(candidate->IN2, staged->IN2, 0x10) != 0 ||
        candidate->stk_set != staged->stk_set ||
        (candidate->stk_set && memcmp(&candidate->stk, &staged->stk, sizeof staged->stk) != 0)) return false;
    for (uint32_t k = 0; k < candidate->nblocks; ++k) {
        const Block* a = &candidate->blocks[k];
        const Block* b = &staged->blocks[k];
        if (a->used != b->used || memcmp(a->data, b->data, a->used) != 0) return false;
    }
    return true;
}

bool job204_direct_result_matches(const job204_render_product* product, const uint8_t* result)
{
    if (!R32(result)) return false;
    for (unsigned i = 1; i < 8; ++i) if (R32(result + i * 4) != product->rec[i]) return false;
    return true;
}
#endif

#if defined(__SWITCH__) && PS3_SPU_XFER_LEAN
void job204_publish_direct(job204_render_product* product, spu_context* worker,
                           uint32_t out_ea, uint32_t carry_lsa)
{
    publish(product, worker, true);
    _Alignas(16) uint8_t record[32];
    for (unsigned i = 0; i < 8; ++i) P32(record + i * 4, product->rec[i]);
    spu_host_put_notify(out_ea, sizeof record);
    mfc_lean_publish(worker, out_ea, record, sizeof record);
    if (product->stk_set)
        for (unsigned i = 0; i < 4; ++i) P32(worker->ls + carry_lsa + i * 4, product->stk._u32[i]);
}
#endif

static _Thread_local J* t_j;
static _Thread_local int t_bypass;
typedef void (*j204_fn)(spu_context*);
extern j204_fn spu_lookup(uint32_t addr, int image_id);

/* PS3RECOMP_NATIVE_J204=2 (the live check): the native builds its blocks without taking a ring slot or
 * writing anything, the lifted main then runs, and the blocks it PUT are compared with the native
 * ones (through each block's first JUMP/RETURN: the RSX never reads past it) and its 32-byte record
 * with the native's (the first block's address aside). Differences are logged; every job runs lifted. */
static unsigned long long s_cmp, s_bad;
static int j204_compare(J* j, spu_context* ctx, const uint8_t* rec_ls, int replay)
{
    uint32_t rec[8];
    for (int i = 0; i < 8; i++) rec[i] = R32(rec_ls + 4 * i);
    if (memcmp(rec + 1, j->rec + 1, 7 * 4) != 0 || (!rec[0]) != (!j->nblocks)) return 1;
    /* a job replay does not write the lifted job's PUTs into guest memory (it checks them against the recording), so there is nothing to
     * read the blocks back from: only the record is compared there; natives/spu/test/job204/blk_cmp.py compares the blocks against the recording */
    if (replay) return 0;
    uint32_t ea = rec[0];
    for (uint32_t k = 0; k < j->nblocks; k++) {
        const Block* b = &j->blocks[k];
        if (!ea_ok(ea, 4096)) return 2;
        const uint8_t* g = vm_base + ea;
        if (memcmp(g, b->data, b->used) != 0) return 3;
        if (k + 1 == j->nblocks) break;
        const uint32_t tail = R32(g + b->used);
        ea = (tail & 0xE0000000u) == 0x20000000u ? (tail & 0x1FFFFFFFu) - j->delta : ea + 4096;
    }
    (void)ctx;
    return 0;
}
static int s_mode = -1, s_dbg, s_break;

#ifdef J204_TEST_HOOKS
static FILE* g_dump; static unsigned g_call, g_hist_n[8][1 << 16], g_hist_d[8][1 << 16];     /* g_call: the call counter, bumped at every entry of j204_main */
unsigned j204_test_serial(void) { return g_call; }
static _Thread_local spu_context* g_test_ctx;                    /* the context of the call in progress, for j204_test_r112_truth */
static FILE* g_r112_f;
static void j204_test_r112_line(char tag, u128 v)
{
    if (!g_r112_f) { const char* p = getenv("J204_R112_OUT"); if (!p) return; g_r112_f = fopen(p, "w"); if (!g_r112_f) return; }
    fprintf(g_r112_f, "%u %c %08x %08x %08x %08x\n", g_call, tag, v._u32[0], v._u32[1], v._u32[2], v._u32[3]);
}
static void j204_test_r112_model(u128 v) { j204_test_r112_line('M', v); }
/* called by an instrumented lift (host/r112_hook.c) at every entry of the lifted 0x7C58: main's r112 as the call finds it */
void j204_test_r112_truth(void) { if (g_test_ctx) j204_test_r112_line('T', g_test_ctx->gpr[112]); }
/* the quad at main's sp - 0x210 when a job is over: 'T' lines from an instrumented lift (entry of the lifted 0x18E78, called after main returns), 'M' lines
 * from the native after its write-back, with whether it called 7C58 (set) and whether slot 12 is on (s12) */
static _Thread_local uint32_t g_test_stk_ls;
static FILE* g_stk_f;
static void j204_test_stk_line(char tag, int set, int s12, const uint32_t* pre)
{
    if (!g_stk_f) { const char* p = getenv("J204_STK_OUT"); if (!p) return; g_stk_f = fopen(p, "w"); if (!g_stk_f) return; }
    const uint8_t* q = g_test_ctx->ls + g_test_stk_ls;
    fprintf(g_stk_f, "%u %c %08x %08x %08x %08x %d %d %08x %08x %08x %08x\n", g_call, tag, R32(q), R32(q + 4), R32(q + 8), R32(q + 12), set, s12,
            pre ? pre[0] : 0, pre ? pre[1] : 0, pre ? pre[2] : 0, pre ? pre[3] : 0);
}
void j204_test_stk_truth(void) { if (g_test_ctx) j204_test_stk_line('T', 0, 0, 0); }
static uint64_t g_t_run, g_t_pub, g_n_run, g_n_pub;
static uint64_t j204_test_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static void j204_test_block(J* j, uint32_t k, uint32_t ea, uint32_t size, const uint8_t* data)
{
    (void)j;
    if (!g_dump) { const char* p = getenv("J204_DUMP"); if (p) g_dump = fopen(p, "wb"); }
    if (g_dump) { uint32_t h[4] = { g_call, ea, size, k }; fwrite(h, 4, 4, g_dump); fwrite(data, 1, 4096, g_dump); }
}
#ifdef J204_DIRECT_TEST
static unsigned long long s_direct_runs, s_direct_matches;
__attribute__((destructor)) static void j204_test_print_direct(void)
{
    if (s_direct_runs) fprintf(stderr, "[occl-test] direct: verification runs %llu, direct_product_matches %llu\n", s_direct_runs, s_direct_matches);
}
#endif
static void j204_test_job(J* j)
{
#ifdef J204_DIRECT_TEST
    if (wws_job204_direct_shadow && wws_job204_direct_shadow->product) {
        __atomic_add_fetch(&s_direct_runs, 1, __ATOMIC_RELAXED);
        if (direct_product_matches(wws_job204_direct_shadow->product, j)) __atomic_add_fetch(&s_direct_matches, 1, __ATOMIC_RELAXED);
    }
#endif
    occl_test_dump_job_info(j);
    const uint32_t t = R32(j->IN1 + 4) & 7, fb = j->fallback & 0xFFFF;
    g_hist_n[t][fb]++; g_hist_d[t][fb] += j->rec[2];
    if (getenv("J204_ALLCALLS")) fprintf(stderr, "[j204-call] %u type %u fb 0x%X draws %u items %u nblocks %u\n", g_call, R32(j->IN1 + 4), j->fallback, j->rec[2], j->nitems, j->nblocks);
}
__attribute__((destructor)) static void j204_test_exit(void)
{
    if (g_dump) { fclose(g_dump); g_dump = 0; }
#ifndef J204_NO_COV
    for (int i = 0; i < 37; i++) { static const char* const nm[] = { "143F0 textures", "15E78 const type<=3", "15E78 const type 4", "7C18 op0 uv", "7C18 op12", "7C18 op5", "7C18 op11 own matrix", "7C18 op11 lookup", "7C18 op4/14", "BDD8 slot0", "BDD8 slot1", "BDD8 slot2", "BDD8 slot3", "BDD8 slot10", "BDD8 slot11", "B010 slot1", "B010 slot11", "B010 poly offset", "overlap run", "overlap barrier", "side slot12", "side slot4", "side slot17", "side slot13", "side slot14", "6FE0 stencil", "5C98 vfmt change", "5C98 streams", "5C98 indices", "next block", "m_changed true", "7C58 calls (per object ops)", "item rejected", "rejected, slot 12 + 7C58", "7C58, next item rejected", "same, slot 12", "m_changed: only w differs" }; fprintf(stderr, "[j204-cov] %-22s %u\n", nm[i], g_cov[i]); }
#endif
    fprintf(stderr, "[j204-spec] speculative float routines run %u, redone exactly %u\n", g_spec_try, g_spec_fail);
    if (g_n_run) fprintf(stderr, "[j204-time] run(): %.0f ns per job over %llu jobs; publish: %.0f ns per job with blocks over %llu jobs (FAST=%d)\n",
                         (double)g_t_run / g_n_run, (unsigned long long)g_n_run, g_n_pub ? (double)g_t_pub / g_n_pub : 0.0, (unsigned long long)g_n_pub, __atomic_load_n(&s_fast, __ATOMIC_RELAXED));
    for (int t = 0; t < 8; t++) for (int f = 0; f < (1 << 16); f++)
        if (g_hist_n[t][f]) fprintf(stderr, "[j204-hist] type %d fallback 0x%04X jobs %u draws %u\n", t, f, g_hist_n[t][f], g_hist_d[t][f]);
}
#endif

static int j204_main(spu_context* ctx)
{
#ifdef J204_TEST_HOOKS
    g_call++; g_test_ctx = ctx; g_test_stk_ls = (ctx->gpr[1]._u32[0] - 0x9B0u) & SPU_LS_MASK & ~15u;
#endif
    if (__builtin_expect(s_mode < 0, 0)) {
        const char* e = getenv("PS3RECOMP_NATIVE_J204");
        s_mode = e ? atoi(e) : 1;
        s_dbg = getenv("J204_DEBUG") != 0;
        s_break = getenv("PS3RECOMP_J204_BREAK") ? atoi(getenv("PS3RECOMP_J204_BREAK")) : 0;   /* checker self-test: a wrong block / record, every replay must fail */
        fprintf(stderr, "[j204] native render-list builder: %s\n", s_mode ? "on" : "off (PS3RECOMP_NATIVE_J204=0)");
    }
    if (!s_mode || t_bypass) return 0;
    if (!t_j) { t_j = (J*)calloc(1, sizeof(J)); if (!t_j) return 0; }
    J* j = t_j;
    const int replay = spu_native_replay_begin(ctx);
    if (s_dbg) { fprintf(stderr, "[j204] regs r3..r10 ="); for (int q = 3; q <= 10; q++) fprintf(stderr, " %08X", ctx->gpr[q]._u32[0]); fprintf(stderr, " sp %05X\n", ctx->gpr[1]._u32[0]); }
#ifdef J204_TEST_HOOKS
    const uint64_t t_start = j204_test_now();
#endif
    job_init(j, ctx);
    run(j);
#ifdef J204_TEST_HOOKS
    g_t_run += j204_test_now() - t_start; g_n_run++;
    j204_test_job(j);
#endif
    if (s_dbg) fprintf(stderr, "[j204] D draws %u items %u ranges %u lastcnt %u type %u fb %X\n", j->rec[2], j->nitems, j->nrange, j->lastcnt, R32(j->IN1 + 4), j->fallback);
    if (j->fallback) {
        static unsigned s_why[16]; static int nl;
        for (int i = 0; i < 16; i++) if (j->fallback >> i & 1) s_why[i]++;
        if ((j->fallback & FB_EA) && nl++ < 6)
            fprintf(stderr, "[j204] EA fallback: 0x%08X size 0x%X (type %u)\n", j->bad_ea, j->bad_size, R32(j->IN1 + 4));
        if (s_dbg && nl++ < 40) fprintf(stderr, "[j204] declined: reasons 0x%X type %u\n", j->fallback, R32(j->IN1 + 4));
        {   /* hz-0.131 (audit): the reasons were counted and thrown away; print them at log-spaced counts */
            static unsigned s_declines;
            const unsigned n = __atomic_add_fetch(&s_declines, 1, __ATOMIC_RELAXED);
            if ((n & (n - 1)) == 0) {
                fprintf(stderr, "[j204] %u decline(s) so far, by reason bit:", n);
                for (int i = 0; i < 16; i++) if (s_why[i]) fprintf(stderr, " b%d=%u", i, s_why[i]);
                fprintf(stderr, " (last type %u)\n", R32(j->IN1 + 4));
            }
        }
        return 0;
    }
    const uint32_t out = j->out;
    if (out > SPU_LS_SIZE - 32) return 0;
    if (j->nblocks && (!ea_ok(j->ring_ea, 4) || j->limit < 4096)) return 0;   /* nothing written yet: the lifted job runs */
#if defined(__SWITCH__)
    if (__builtin_expect(wws_job204_shadow != NULL, 0))
        wws_job204_shadow->native_empty = !j->nrange && !j->nblocks;
    if (__builtin_expect(wws_job204_direct_shadow != NULL, 0))
        wws_job204_direct_shadow->main_matches =
            (!j->stk_set || j->stk_ls == wws_job204_direct_shadow->carry_lsa) &&
            direct_product_matches(wws_job204_direct_shadow->product, j);
#endif
    if (s_mode == 2) {
        j204_fn fn = spu_lookup(EC5F_MAIN, ctx->resident_ovl);
        if (!fn) return 0;
        const int32_t si = (int32_t)ctx->image_id;
        const uint32_t r0 = ctx->gpr[0]._u32[0];
        t_bypass = 1;
        ctx->host_depth++; fn(ctx); spu_drain_call(ctx, r0); ctx->host_depth--;
        spu_img_restore(ctx, si);
        t_bypass = 0;
        const int bad = j204_compare(j, ctx, ctx->ls + out, replay);
        s_cmp++;
        if (bad) {
            s_bad++;
            if (s_bad <= 8) fprintf(stderr, "[j204] job differs (%d, type %u): lifted record %08X %08X %08X, native %08X %08X %08X, %u blocks\n",
                                    bad, R32(j->IN1 + 4), R32(ctx->ls + out), R32(ctx->ls + out + 4), R32(ctx->ls + out + 8), j->rec[0], j->rec[1], j->rec[2], j->nblocks);
        }
        if ((s_cmp & 1023) == 0) fprintf(stderr, "[j204] compared %llu jobs, %llu differ\n", s_cmp, s_bad);
        ctx->pc = ctx->gpr[0]._u32[0];
        return 1;
    }
    if (s_break && j->nblocks) j->blocks[0].data[8] ^= 1;
#ifdef J204_TEST_HOOKS
    { const uint64_t t0 = j204_test_now(); if (j->nblocks) { publish(j, ctx, false); g_n_pub++; } g_t_pub += j204_test_now() - t0; }
#else
    if (j->nblocks) publish(j, ctx, false);
#endif
    if (s_break == 2) j->rec[2] ^= 1;
    for (int i = 0; i < 8; i++) P32(ctx->ls + out + 4 * i, j->rec[i]);
    /* the tag wait the lifted main ends in: the tag of its last object's slot (the job's two tags r5/r6 alternate), r4 when it fetched none.
     * The wrapper's later tag-status read depends on the mask it leaves. */
    {
        if (s_dbg) fprintf(stderr, "[j204] draws %u items %u ranges %u lastcnt %u type %u\n", j->rec[2], j->nitems, j->nrange, j->lastcnt, R32(j->IN1 + 4));
        const uint32_t tg = j->wo ? ctx->gpr[10]._u32[0] : ctx->gpr[4 + (j->nrange ? j->lt : 0)]._u32[0];   /* the job's three tags r4, r5, r6 rotate over the items */
        const uint32_t mask = 1u << (tg & 31);
        if (replay) { spu_wrch_raw(ctx, MFC_WrTagMask, mask); spu_wrch_raw(ctx, MFC_WrTagUpdate, 1); (void)spu_rdch_raw(ctx, MFC_RdTagStat); }
        else { u128 m = {0}, one = {0}; m._u32[0] = mask; one._u32[0] = 1; spu_wrch(ctx, MFC_WrTagMask, m); spu_wrch(ctx, MFC_WrTagUpdate, one); (void)spu_rdch(ctx, MFC_RdTagStat); }
    }
    /* The one thing past the job that a later job can read: D6D8's stack quad, which a slot-12 upload of a job that makes no 7C58 call
     * leaves as it finds it (precheck declines those). The lifted job's last store there is the quad as the last object left it. */
#ifdef J204_TEST_HOOKS
    uint32_t pre[4]; for (int i = 0; i < 4; i++) pre[i] = R32(ctx->ls + j->stk_ls + 4 * i);       /* what the quad held before the write-back */
#endif
    if (j->stk_set) for (int i = 0; i < 4; i++) P32(ctx->ls + j->stk_ls + 4 * i, j->stk._u32[i]);
#ifdef J204_TEST_HOOKS
    j204_test_stk_line('M', j->stk_set, S16(j->IN1 + 0x110 + 2 * 12) >= 0, pre);
#endif
    /* what the lifted main leaves in the local store and no later code reads: its callees' frames,
     * the scratch buffers, the output buffers past the record, the atomic line */
    if (replay) {
        const uint32_t sp = ctx->gpr[1]._u32[0] & SPU_LS_MASK;
        spu_native_dead_ls(sp - 0x1800, sp);
        spu_native_dead_ls(0x80, 0x100);
        spu_native_dead_ls(0x19AC0, 0x19AE0);   /* the staging quads of the two-vector constant burst (0x16A54) */
        spu_native_dead_ls(out + 0x20, out + 0x2080);
        spu_native_dead_ls(0x27000, 0x28800 + 512 * j->nq + 0x400);
        spu_native_dead_ls(0x2C000, 0x2C800);
        spu_native_replay_end(ctx, 1);
    }
    return 1;
}

__attribute__((constructor)) static void j204_register(void)
{
    spu_native_register(EC5F_IMAGE, EC5F_MAIN, j204_main);
}
