#pragma once
#include "rsx_vertex_compact.h"
#include "rsx_edge_stream.h"
#include <string.h>

/* Four bits per slot, in order, packed above an eight-bit stride. The
 * original untagged stride can be up to 256. Keep in sync with
 * edge_slots_vector.comp::unpackAttribute. */
enum { EDGE_DECODE_SLOTS = 6, EDGE_SLOT_BYTES = 16 };
static inline u32 rsx_edge_format(u32 type, u32 n, u32 bytes)
{
    if (n < 1u || n > 4u) return 0;
    switch (type) {
    case RSX_VTX_TYPE_HALF:    return bytes==2*n && !(n&1) ? n/2 : 0;
    case RSX_VTX_TYPE_UNORM8:  return bytes==4 && n==4 ? 3 : 0;
    case RSX_VTX_TYPE_CMP32:   return bytes==4 && n==1 ? 4 : 0;
    case RSX_VTX_TYPE_SNORM16: return bytes==2*n && n>=2 ? n+3 : 0;
    case RSX_VTX_TYPE_UINT8:   return bytes==4 && n==4 ? 8 : 0;
    case RSX_VTX_TYPE_SINT16:  return bytes==2*n && !(n&1) ? 8+n/2 : 0;
    case RSX_VTX_TYPE_FLOAT:   return bytes==4*n && n>=2 ? 9+n : 0;
    default: return 0;
    }
}

static inline void rsx_edge_raw_run(const u8* src, u32 step, u8* dst, u32 stride,
                                    u32 count, u32 bytes)
{
    /* Exactly the declared source width, including an unaligned final row. */
#define COPY_RUN(N) do { \
    for (u32 i=0; i<count; ++i) { \
        u8* out = dst+(u64)i*stride; \
        memcpy(out,src+(u64)i*step,N); \
        if (N < EDGE_SLOT_BYTES) memset(out+N,0,EDGE_SLOT_BYTES-N); \
    } \
} while (0)
    switch (bytes) {
    case 4: COPY_RUN(4); break;
    case 6: COPY_RUN(6); break;
    case 8: COPY_RUN(8); break;
    case 12: COPY_RUN(12); break;
    case 16: COPY_RUN(16); break;
    }
#undef COPY_RUN
}

/* The caller owns a separate draw buffer. Snapshot at normal fetch time,
 * never pass a guest pointer to the deferred backend. Keep the primary
 * position visible to CPU bounds checks unless skinning already owns it. */
static inline u32 rsx_edge_pack_slots(const rsx_vertex_fetch_plan* plan,
        u32 first, u32 count, u32 owned, u8* out, u32* tags,
        rsx_edge_reserve_fn reserve, void* user, rsx_edge_source* source, int pack_defaults)
{
    *tags=0;
    source->word=source->epoch=0;
    const u32 n=plan->layout.count, stride=plan->layout.stride;
    if (!owned || !n || n>EDGE_DECODE_SLOTS || stride!=n*EDGE_SLOT_BYTES ||
        !count || !out || plan->inline_data || (u64)first+count>0x100000u)
        return 0;
    u32 skip=0, planes=0, defaults=0, default_tags=0;
    int compact=reserve!=NULL;
    for (u32 slot=0; slot<n; ++slot) {
        const u32 a=plan->layout.attrs[slot];
        if (!a || a>=RSX_DSP_NUM_VERTEX_ATTR || ((owned>>slot)&1u)) continue;
        const rsx_vertex_fetch_attr* f=&plan->attr[a];
        if (pack_defaults && (!f->desc.type || !f->desc.size)) {
            defaults |= 1u << slot;
            default_tags |= RSX_EDGE_DEFAULT_TAG << (4*slot);
            continue;
        }
        if (((plan->divider_mask>>a)&1u) || !f->stable_base || f->desc.frequency>1 || f->stride<f->elem_size ||
            first!=f->stable_first || f->stable_last!=first+count-1u) continue;
        const u32 tag=rsx_edge_format(f->desc.type,f->desc.size,f->elem_size);
        if (!tag) continue;
        compact &= f->elem_size==4u;
        planes++;
        skip |= 1u << slot;
        *tags |= tag << (4*slot);
    }
    const u32 words=planes*count+RSX_EDGE_DEFAULT_WORDS*__builtin_popcount(defaults);
    u8* packed=compact && words ? reserve(user,words,source) : NULL;
    /* A literal has no in-place representation. Leave it to the CPU unless
     * the entire snapshot was admitted into this frame's stream. */
    if (packed) {
        skip |= defaults;
        *tags |= default_tags;
    }
    for (u32 mask=skip; mask; mask&=mask-1u) {
        const u32 slot=__builtin_ctz(mask);
        const rsx_vertex_fetch_attr* f=&plan->attr[plan->layout.attrs[slot]];
        if (packed && ((defaults>>slot)&1u)) {
            memcpy(packed,f->default_value,EDGE_SLOT_BYTES);
            packed+=EDGE_SLOT_BYTES;
        } else if (packed) {
            if (f->stride==4u) memcpy(packed,f->stable_base,4u*count);
            else for (u32 i=0;i<count;i++)
                memcpy(packed+4u*i,f->stable_base+(u64)i*f->stride,4u);
            packed+=4u*count;
        } else {
            rsx_edge_raw_run(f->stable_base,f->stride,out+slot*EDGE_SLOT_BYTES,stride,count,f->elem_size);
        }
    }
    return skip;
}
