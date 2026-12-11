/* rsx_hash_epoch -- (rhash) hash each guest span once per RSX sync epoch.
 *
 * The draw engine hashes the guest bytes behind a cached vertex or index range
 * on every draw that uses it (eng_hash_span: the vertex-cache probe, the index
 * probe, the pair memo, the delta engine's index check), to learn that they are
 * unchanged. The same span is typically hashed again by the next draw of the
 * same mesh, with nothing in between that could have told the guest it may
 * rewrite those bytes.
 *
 * The guest only rewrites memory the RSX has read after it has seen something
 * the RSX did: a label or semaphore release, a reference (fence) value, the
 * GET pointer, a report, a flip, a user command, or a transfer's result. Every
 * such effect is made on the RSX side (the walker, the 2D engine, the split
 * exec thread), so the walker bumps a counter, the "epoch", before it makes
 * one. While the epoch has not moved the guest cannot legally have changed
 * bytes the RSX read earlier in the same epoch, so a (pointer, length, seed)
 * hashed once in an epoch has the same hash for the rest of it.
 *
 * This needs no list of the writers (SPU DMA, PPU stores, natives, file
 * reads): it relies on the guest's own synchronisation with the RSX. A guest
 * that rewrites bytes the RSX may still read, without any sync, is racing the
 * real hardware too.
 *
 * PS3RECOMP_ENG_HASH_EPOCH: 0 = off (default), 1 = on, 2 = check: every hit is
 * re-verified by hashing, the fresh hash is what the engine uses, and each
 * disagreement is counted and printed (the gate for 1).
 *
 * Threading: bumps may come from any thread; the memo is the engine thread's
 * (the one that runs eng_hash_span). */
#ifndef RSX_HASH_EPOCH_H
#define RSX_HASH_EPOCH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Why the epoch moved (the stats line breaks the bumps down by these). */
enum {
    RSX_HE_WORD = 0,    /* a FIFO word the walker acts on (semaphore/label, reference, report, 2D, user command) */
    RSX_HE_SEMA,        /* an NV406E semaphore method (release or acquire) */
    RSX_HE_FLIP,        /* a flip word */
    RSX_HE_PUBLISH,     /* GET or reference published to the guest */
    RSX_HE_SPLIT,       /* a split exec-thread action */
    RSX_HE_FRAME,       /* the engine's frame boundary */
    RSX_HE_REASONS
};

#ifndef RSX_HE_BITS
#define RSX_HE_BITS 12u     /* 4096 entries, 128 KB (tests build smaller tables to force slot collisions) */
#endif
#define RSX_HE_SIZE (1u << RSX_HE_BITS)
#define RSX_HE_MIN  256u    /* default: spans shorter than this are hashed (cheaper than the lookup); PS3RECOMP_ENG_HASH_EPOCH_MIN */

typedef struct {
    uintptr_t p;
    uint64_t  seed;
    uint64_t  h;
    uint32_t  n;
    uint32_t  epoch;        /* 0 = empty */
} rsx_he_ent;

extern rsx_he_ent g_rsx_he_tab[RSX_HE_SIZE];
extern uint32_t   g_rsx_he_epoch;      /* starts at 1 */
extern int        g_rsx_he_mode;       /* -1 = not read yet, 0 off, 1 on, 2 check */
extern uint32_t   g_rsx_he_min;        /* shortest span the memo takes */

/* Reads the toggle (once) and says so on stderr. Returns the mode. */
int  rsx_he_init(void);
void rsx_hash_epoch_bump_slow(int why);
/* Engine side. */
void rsx_he_note_mismatch(const void* p, uint64_t n, uint64_t seed, uint64_t memo, uint64_t fresh, uint32_t hits);
void rsx_he_frame(uint32_t frame);    /* frame boundary: bump + the 10 s stats line */
extern uint64_t g_rsx_he_calls, g_rsx_he_call_bytes;                      /* every eng_hash_span call while on */
extern uint64_t g_rsx_he_lookups, g_rsx_he_hits, g_rsx_he_hit_bytes, g_rsx_he_stores;
void rsx_he_report(const char* tag);                                      /* cumulative totals line (tests, shutdown) */

/* Before every guest-visible RSX-thread effect. Costs one load when off. */
static inline void rsx_hash_epoch_bump(int why)
{
    if (__builtin_expect(g_rsx_he_mode != 0, 0)) rsx_hash_epoch_bump_slow(why);
}

/* 0 off, 1 on, 2 check (first call reads the environment). */
static inline int rsx_he_mode(void)
{
    const int m = g_rsx_he_mode;
    return __builtin_expect(m >= 0, 1) ? m : rsx_he_init();
}

static inline uint32_t rsx_he_slot(uintptr_t p, uint64_t n, uint64_t seed)
{
    uint64_t x = (uint64_t)p * 0x9E3779B97F4A7C15ull;
    x ^= (seed + n) * 0xC2B2AE3D27D4EB4Full;
    x ^= x >> 29;
    return (uint32_t)((x * 0xBF58476D1CE4E5B9ull) >> (64u - RSX_HE_BITS));
}

#ifdef __cplusplus
}
#endif

#endif
