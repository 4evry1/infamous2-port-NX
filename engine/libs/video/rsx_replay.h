#ifndef RSX_REPLAY_H
#define RSX_REPLAY_H
/*
 * (rsx-replay) PS3RECOMP_RSX_REPLAY: draw replay, check mode.
 *
 *   0 (default, or unset)  the engine as before: nothing here runs (one branch per
 *                          draw in sink_end, one in eng_guest_ptr / eng_hash_span).
 *   2                      check mode. Every draw is translated exactly as today, and
 *                          the engine's backend table is wrapped by a recording copy
 *                          that forwards every call unchanged. From what the draw
 *                          sent (the state the backend draws with, canonicalised:
 *                          resources by what they hold, not by handle) a record is
 *                          built and filed under a key (the registers a stage of a
 *                          draw reads, the transform program, the packets). A later
 *                          draw with the same key whose recorded guest-memory spans
 *                          (everything the engine mapped or hashed, eng_guest_ptr /
 *                          eng_hash_span) still hold the same bytes is one a replay
 *                          would take: its output is compared with the record, and
 *                          a difference is a MISMATCH -- the key or the span list
 *                          is incomplete. One [rsx-replay] line every 10 s.
 *   1                      replay instead of translate: not implemented; logged, runs as 0.
 *
 * What a record does not hold, on purpose: the transform constant rows (a replay sends
 * the current ones, as every draw does today: rsx_draw_fast.inc), the constant
 * generation, handles of any kind.
 * Single-threaded: the engine's RSX thread. Calls from other threads are ignored.
 */
#include "rsx_draw_engine.h"

int rsx_replay_mode(void);                           /* PS3RECOMP_RSX_REPLAY, read once: 0, 1 (->0), 2 */

/* The recording copy of `real`'s table (idempotent). */
const rsx_draw_backend* rsx_replay_wrap(const rsx_draw_backend* real);
int rsx_replay_is_wrapper(const rsx_draw_backend* be);

typedef struct rsx_replay_key_in {
    const u32* regs; const u8* mask; u32 nregs;      /* regs[i] enters the key when mask[i] */
    const u32* vp; u32 vp_words;                     /* the transform program */
    const void* a; u32 a_bytes;                      /* the draw's packets */
    const void* b; u32 b_bytes;                      /* inline vertex data */
    u32 xgen;                                        /* guest address-map generation: spans are pointers */
    u32 gen[8], ngen;                                /* engine state versions: a record is valid only while they are unchanged */
} rsx_replay_key_in;

void rsx_replay_begin(const rsx_replay_key_in* in);  /* before the draw is translated */
void rsx_replay_volatile(void);                      /* this draw's result depends on state outside registers and memory: neither filed nor compared */
void rsx_replay_end(void);                           /* after: build, look up, compare, file */

enum { RSX_REPLAY_SPAN_MAP = 0, RSX_REPLAY_SPAN_HASH = 1 };
void rsx_replay_span(int kind, const void* ptr, u64 len);   /* guest bytes the engine mapped / hashed */

#endif
