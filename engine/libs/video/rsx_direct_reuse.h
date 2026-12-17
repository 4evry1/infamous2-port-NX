#pragma once
#include "rsx_draw_direct_remap.h"

/* One draw-engine owner. The backend consumes or copies the borrowed map
 * before the next BEGIN. Guest addresses and attribute contents never persist.
 * Ninety-six common triangle lists fit in less than two MiB. */
enum { RSX_DIRECT_MIN = 96, RSX_DIRECT_MAX = 3072, RSX_DIRECT_SLOTS = 96 };
typedef struct {
    u32 count, low, span;
    u8 source[RSX_DIRECT_MAX * sizeof(u16)];
    u32 map[RSX_DIRECT_MAX];
} rsx_direct_entry;
typedef struct {
    u64 probes, hits, indices, copied;
    rsx_direct_entry entries[RSX_DIRECT_SLOTS];
} rsx_direct_cache;

/* Only the implicit, direct 16-bit list path may borrow. The original remap
 * keeps its allocation and ownership, including on a sparse fallback. */
static inline u32 rsx_decode_direct_cached(rsx_direct_cache *cache, const u8 *run,
    rsx_vertex_ref *refs, u32 count, u32 base, rsx_vertex_remap *remap,
    rsx_vertex_ref_bounds *bounds, u32 *lazy, const u32 **borrowed)
{
    *borrowed = NULL;
    if (!cache || count < RSX_DIRECT_MIN || count > RSX_DIRECT_MAX ||
        count > remap->occurrence_capacity || !remap->occurrence_to_unique)
        return rsx_decode_direct_remap_impl(run, refs, count, 0, base, remap, bounds, lazy);

    const u32 bytes = count * sizeof(u16);
    u32 first, mid, last;
    memcpy(&first, run, sizeof first);
    memcpy(&mid, run + bytes/2, sizeof mid);
    memcpy(&last, run + bytes-sizeof last, sizeof last);
    const u32 tag = count * 2654435761u ^ first * 2246822519u ^
                    mid * 3266489917u ^ last * 668265263u;
    rsx_direct_entry *e = &cache->entries[(tag ^ (tag >> 16)) % RSX_DIRECT_SLOTS];
    ++cache->probes;
    /* The tag only selects a candidate. Validate every byte, and recompute
     * the base-dependent wrap check for this draw before reusing lazy refs. */
    if (e->count == count &&
        (u64)rsx_vertex_element_index(e->low, base, 0, 0) + e->span - 1u <= 0x000fffffu &&
        !memcmp(e->source, run, bytes)) {
        *bounds = (rsx_vertex_ref_bounds){e->low, e->low + e->span - 1u, base};
        refs[0] = (rsx_vertex_ref){e->low, base};
        *lazy = 1;
        *borrowed = e->map;
        ++cache->hits;
        cache->indices += count;
        return e->span;
    }

    /* Decode the exact snapshot being stored. A second guest read after
     * decoding could otherwise attach different bytes to the map. */
    e->count = 0;
    memcpy(e->source, run, bytes);
    cache->copied += bytes;
    rsx_vertex_remap dst = {.occurrence_to_unique=e->map, .occurrence_capacity=RSX_DIRECT_MAX};
    const u32 span = rsx_decode_direct_remap_impl(e->source, refs, count, 0, base, &dst, bounds, lazy);
    if (span) *borrowed = e->map;
    if (*lazy) {
        e->span = span;
        e->low = bounds->low;
        e->count = count;
    }
    return span;
}
