#pragma once
#include "rsx_vertex_compact.h"
#include "rsx_vertex_formats.h"
#include <stdint.h>
#include <string.h>

/* One fully mapped index packet, one base, no restart. Return its ascending
 * range length, or zero with all original refs ready for the normal remap.
 * The occurrence map is private scratch until this draw is submitted. */
static inline u32 rsx_decode_direct_remap_impl(const u8* source, rsx_vertex_ref* refs,
    u32 count, int wide, u32 base, rsx_vertex_remap* remap, rsx_vertex_ref_bounds* bounds, u32* lazy)
{
    if (lazy) *lazy = 0;
    if (count < 2 || count > remap->occurrence_capacity || !remap->occurrence_to_unique) {
        rsx_vertex_decode_index_run(source, refs, count, wide, base, bounds);
        return 0;
    }

    u32* map = remap->occurrence_to_unique;
    u32 lo = UINT32_MAX, hi = 0;
    if (wide) {
        for (u32 i = 0; i < count; ++i) {
            u32 raw;
            memcpy(&raw, source + (size_t)i * sizeof raw, sizeof raw);
            const u32 id = __builtin_bswap32(raw);
            map[i] = id;
            if (id < lo) lo = id;
            if (id > hi) hi = id;
        }
    } else if (lazy) {
        /* Keep min/max in native index width. Only the occurrence map
         * needs to widen to 32 bits for the backend. */
        u16 minimum = UINT16_MAX, maximum = 0;
        for (u32 i = 0; i < count; ++i) {
            u16 raw;
            memcpy(&raw, source + (size_t)i * sizeof raw, sizeof raw);
            const u16 id = __builtin_bswap16(raw);
            map[i] = id;
            if (id < minimum) minimum = id;
            if (id > maximum) maximum = id;
        }
        lo = minimum;
        hi = maximum;
    } else {
        for (u32 i = 0; i < count; ++i) {
            u16 raw;
            memcpy(&raw, source + (size_t)i * sizeof raw, sizeof raw);
            const u32 id = __builtin_bswap16(raw);
            map[i] = id;
            if (id < lo) lo = id;
            if (id > hi) hi = id;
        }
    }
    *bounds = (rsx_vertex_ref_bounds){lo, hi, base};
    if (hi - lo >= count) {
        /* Sparse. Reconstruct from the snapshot, never re-read guest memory. */
        for (u32 i = 0; i < count; ++i)
            refs[i] = (rsx_vertex_ref){map[i], base};
        return 0;
    }
    if (lo) {
        for (u32 i = 0; i < count; ++i) map[i] -= lo;
    }
    const u32 span = hi - lo + 1u;
    if (lazy && span > 1u &&
        (u64)rsx_vertex_element_index(lo, base, 0, 0) + span - 1u <= 0x000FFFFFu) {
        refs[0] = (rsx_vertex_ref){lo, base};
        *lazy = 1;
        return span;
    }
    for (u32 i = 0; i < span; ++i) refs[i] = (rsx_vertex_ref){lo + i, base};
    return span;
}

static inline u32 rsx_decode_direct_remap(const u8* source, rsx_vertex_ref* refs,
    u32 count, int wide, u32 base, rsx_vertex_remap* remap, rsx_vertex_ref_bounds* bounds)
{
    return rsx_decode_direct_remap_impl(source, refs, count, wide, base, remap, bounds, NULL);
}
