/* spu_edge_gpu.h (edge-gpu P3, 2026-12-05): the table between the Edge Geometry native (natives/spu/edge223_native.c, an SPU
 * thread) and the renderer (rsx_draw_engine.c, rsx_vulkan_backend.c) for PS3RECOMP_EDGE_GPUSKIN=1: a skinned segment whose
 * skinning and vertex output the SPU deferred, published at its vertex PUT, found by the draw that reads its vertexes, whose
 * slots a compute dispatch then fills (edge_slots.comp) instead of the CPU fetch.
 *
 * The ring: one host-coherent storage buffer the backend makes (PS3RECOMP_EDGE_GPUSKIN_RING_MB, default 64), in regions by
 * renderer frame (spu_egpu_frame; PS3RECOMP_EDGE_GPUSKIN_REGIONS, default 4, 3..8): the SPU writes an item into the region of the
 * frame it runs in; a region is emptied when its frame comes round again. With R regions, the frame that empties a region waited
 * for the GPU work of the frame R - 2 back, so the GPU may take an item for R - 2 frames after its own and the CPU fallback (the
 * renderer thread) may read it for R - 1.
 *
 * The stamp: the 16 bytes the item's first PUT carries to guest memory in place of its first vertex. A draw takes the item only
 * while they are still there (whatever wrote the range since kills it); they also make every vertex-cache hash of the range new.
 * The rest of the item's guest bytes are whatever the SPU's LS held: a draw that reads any of them must either take the item or
 * have it materialized (the CPU model's bytes into guest memory) first. */
#ifndef SPU_EDGE_GPU_H
#define SPU_EDGE_GPU_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct spu_egpu_item {
    uint32_t ea0;    /* guest address of the segment's first output vertex */
    uint32_t need;   /* the bytes its vertex PUTs carried: [ea0, ea0 + need) */
    uint32_t fmt;    /* 1: 20-byte vertexes (float3 + two X11Y11Z10 words), 2: 12-byte (float3) */
    uint32_t numv;   /* the vertexes a draw may use: index < numv */
    uint32_t hdr;    /* the item header's word offset in the ring (edge_slots.comp's layout) */
    uint32_t gen;    /* the renderer frame whose region holds it */
    uint64_t seq;    /* its stamp */
} spu_egpu_item;

#define SPU_EGPU_HDR_WORDS 32u
#define SPU_EGPU_MAX_REGIONS 8u

/* PS3RECOMP_EDGE_GPUSKIN=1 and the backend made the ring and the compute pipeline */
int spu_egpu_ready(void);
/* SPU side. Room for `bytes` in the current frame's region (a hint: the publish allocates); 1 = yes */
int spu_egpu_room(uint32_t bytes);
/* space for an item (header + inputs, `bytes`, a multiple of 16): its address and word offset; NULL = no room */
uint8_t* spu_egpu_alloc(uint32_t bytes, uint32_t* word_off, uint32_t* gen);
/* An accepted split upload has the same writer pin as spu_egpu_alloc.
 * The ordinary contiguous path owns declines, including cache contention. */
int spu_egpu_resident_enabled(void);
/* An exact, read-only borrow of live streams in the resident CPU mirror.
 * The owner retains per-item palette and suffix bytes until release. */
typedef struct {
    const uint8_t *data;
    uint64_t binding;
    unsigned set, slot;
    uint32_t key;
    /* A miss can only exclude already rejected candidates for this job.
     * Zero revisions denote sets we could not examine. */
    uint32_t mask, live, rows, directions, attributes, bucket;
    uint64_t rejected[4]; /* two primary sets, two large-mesh overflow sets */
} spu_egpu_snapshot;
int spu_egpu_snapshot_take(spu_egpu_snapshot *, const uint32_t *, uint32_t, const uint8_t *const [20]);
int spu_egpu_snapshot_store(const spu_egpu_snapshot *, const uint32_t *, uint32_t, const uint8_t *const [20],
                            uint32_t *, uint32_t *);
void spu_egpu_snapshot_release(spu_egpu_snapshot *);
int spu_egpu_store_after_probe(const uint32_t *layout, uint32_t live,
                              const uint8_t *const inputs[20], uint32_t *word_off,
                              uint32_t *gen, const spu_egpu_snapshot *probe);
int spu_egpu_store_resident(const uint32_t *layout, uint32_t live,
                            const uint8_t *const inputs[20], uint32_t *word_off, uint32_t *gen);
void spu_egpu_unpack_resident(uint32_t *h, const uint8_t *ring, uint32_t base,
                             uint8_t *copy, uint32_t live);
/* the item goes into the table (seq is assigned and returned in it); 0 = not published (its region is full or gone) */
int spu_egpu_publish(spu_egpu_item* it);
int spu_egpu_put_batch(void);
/* Revoke exactly this PUT even if publication fails. Consumes the writer pin. */
int spu_egpu_publish_put(spu_egpu_item* it, uint32_t lo, uint32_t hi);
void spu_egpu_upload_stats(unsigned pieces, unsigned copies);
void spu_egpu_stamp(uint64_t seq, uint8_t out[16]);
/* the item is found no more (its PUTs did not go where the first one said; or the renderer materialized it) */
void spu_egpu_revoke(uint32_t ea0, uint64_t seq);
/* a PUT of [lo, hi) to guest memory: every item whose output it overwrites is found no more (but the one of seq `keep`, the
 * item that PUT belongs to; 0 = none). The stamp alone would miss a later output that leaves the item's first quad alone. */
void spu_egpu_revoke_range(uint32_t lo, uint32_t hi, uint64_t keep);

/* renderer side. The newest item whose output [ea0, ea0 + need) holds `ea`, its region intact; 1 = found (stamp not checked) */
int spu_egpu_find(uint32_t ea, spu_egpu_item* out);
/* the same lookup for a measurement: no counter moves, so the [edge-gpu] finds stay the renderer's own */
int spu_egpu_peek(uint32_t ea, spu_egpu_item* out);
/* the GPU may take its slots this frame (its region outlives this frame's GPU work) */
int spu_egpu_gpu_ok(const spu_egpu_item* it);
/* the guest bytes at the item's ea0 still hold its stamp */
int spu_egpu_stamp_ok(const spu_egpu_item* it, const uint8_t* host_ea0);
/* a quick reject: [lo, hi) of every published item's output, over the frames an item is kept (0, 0 = none) */
void spu_egpu_bounds(uint32_t* lo, uint32_t* hi);
/* an item a draw cannot take its slots from: its output bytes go into guest memory (the CPU model, exact; the native registers
 * it) so the ordinary fetch reads them, and the item is revoked. 0 = no materializer. */
int spu_egpu_materialize(const spu_egpu_item* it, uint8_t* host_ea0);
void spu_egpu_set_materializer(void (*fn)(const spu_egpu_item* it, const uint8_t* ring, uint8_t* host_ea0));

/* backend side */
void spu_egpu_set_ring(uint8_t* ring, uint32_t bytes);   /* NULL = off */
uint8_t* spu_egpu_ring(void);
void spu_egpu_frame(void);                               /* a new renderer frame: after the wait for the frame R - 2 back */
uint32_t spu_egpu_gen(void);

/* counters (the native's report and the backend's) */
typedef struct {
    unsigned long long published, no_room, table_full, revoked, finds, found, stale_stamp, too_old, taken_slots, jobs,
        materialized, unfit, frames, lost, lag[4];
    unsigned long long blend_deferred, blend_published, blend_vertices, blend_bytes;
    unsigned long long blend_no_room, blend_materialized, blend_put_cpu;
    unsigned long long overwritten;   /* items a later PUT overwrote (spu_egpu_revoke_range) */
} spu_egpu_stats;
extern spu_egpu_stats g_spu_egpu_stats;
#define SPU_EGPU_ADD(field, n) __atomic_fetch_add(&g_spu_egpu_stats.field, (n), __ATOMIC_RELAXED)
void spu_egpu_report(void);

#ifdef __cplusplus
}
#endif
#endif
