#pragma once
#include "rsx_vertex_compact.h"

/* A direct dense, nonwrapping run already carries both values in refs[0].
 * Only a slow attribute or a later CPU refetch needs the remaining rows. */
static inline void rsx_fill_implicit_refs(rsx_vertex_ref* refs, u32 count)
{
    const rsx_vertex_ref first = refs[0];
    for (u32 i = 1; i < count; ++i)
        refs[i] = (rsx_vertex_ref){first.vertex_id + i, first.base_index};
}

int rsx_vertex_fetch_implicit(const rsx_vertex_fetch_plan* plan,
    rsx_vertex_ref* refs, u32 count, u8* out, u32 skip_slots, u32* lazy);
