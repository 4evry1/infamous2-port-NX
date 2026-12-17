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

/* When attributes tile a stable source record exactly, preserve that layout
 * in the snapshot. Word 7 above the skin spec stores five 3-bit offsets
 * (slots 1..5) and the pitch code. The shader does the gather. */
static inline u32 rsx_edge_pack_interleaved(const rsx_vertex_fetch_plan* plan,
        u32 first, u32 count, u32 owned, u32* tags, rsx_edge_reserve_fn reserve,
        void* user, rsx_edge_source* source, u32* layout)
{
    const u32 n=plan->layout.count;
    if (!reserve || !(owned&1u) || n<3 || n>EDGE_DECODE_SLOTS ||
        plan->layout.stride!=n*EDGE_SLOT_BYTES || plan->inline_data ||
        !count || (u64)first+count>0x100000u) return 0;
    const u32 mask=((1u<<n)-1u)&~owned;
    if (!(mask&(mask-1u))) return 0;
    const rsx_vertex_fetch_attr* fields[EDGE_DECODE_SLOTS];
    uintptr_t base=UINTPTR_MAX;
    u32 pitch=0, formats=0, bytes=0;
    for (u32 bits=mask; bits; bits&=bits-1u) {
        const u32 slot=__builtin_ctz(bits);
        const u32 a=plan->layout.attrs[slot];
        if (!a || a>=RSX_DSP_NUM_VERTEX_ATTR) return 0;
        const rsx_vertex_fetch_attr* f=&plan->attr[a];
        if (!f->stable_base || f->desc.frequency>1 || f->stable_first!=first ||
            f->stable_last!=first+count-1u ||
            f->stride<8 || f->stride>24 || (pitch && f->stride!=pitch)) return 0;
        const int half_pitch=f->stride==10 || f->stride==14;
        const int half3=half_pitch && f->desc.type==RSX_VTX_TYPE_HALF &&
            f->desc.size==3 && f->elem_size==6;
        if (half_pitch) {
            if (((plan->divider_mask>>a)&1u) || (!half3 && f->elem_size!=4)) return 0;
        } else if (f->elem_size!=4 && f->elem_size!=8) return 0;
        const u32 tag=half3 ? RSX_EDGE_HALF3_TAG :
            rsx_edge_format(f->desc.type,f->desc.size,f->elem_size);
        if (!tag) return 0;
        fields[slot]=f;
        formats|=tag<<(4u*slot);
        bytes+=f->elem_size;
        pitch=f->stride;
        if ((uintptr_t)f->stable_base<base) base=(uintptr_t)f->stable_base;
    }
    if (bytes!=pitch || (uintptr_t)(count*pitch)>UINTPTR_MAX-base) return 0;
    const u32 code=pitch==10 ? RSX_EDGE_PITCH_10 : pitch==14 ? RSX_EDGE_PITCH_14 : pitch/4u;
    const u32 shift=rsx_edge_half_pitch(code) ? 1u : 2u;
    u32 spans=0, offsets=0;
    for (u32 bits=mask; bits; bits&=bits-1u) {
        const u32 slot=__builtin_ctz(bits);
        const rsx_vertex_fetch_attr* f=fields[slot];
        const uintptr_t delta=(uintptr_t)f->stable_base-base;
        if ((delta&((1u<<shift)-1u)) || delta>pitch-f->elem_size) return 0;
        const u32 span=((1u<<(f->elem_size>>shift))-1u)<<(delta>>shift);
        if (spans&span) return 0;
        spans|=span;
        offsets|=(u32)(delta>>shift)<<(3u*(slot-1u));
    }
    const u32 encoded=offsets|(code<<15u);
    u8* record=reserve(user,rsx_edge_pair_words(encoded,count),source);
    if (!record) return 0;
    const u32 length=count*pitch;
    memcpy(record,(const void*)base,length);
    /* Only the last word can be partial. Do not fetch guest padding. */
    if (length&2u) memset(record+length,0,2);
    *tags=formats;
    *layout=encoded;
    return mask;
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

/* One remaining non-position slot can share the skin dispatch. Snapshot only
 * its mapped source elements. The shader expands them into the final rows.
 * The two control words precede the tightly packed, word-aligned elements.
 * See expandAux in edge_slots_vector.comp for the matching bit layout. */
static inline u32 rsx_edge_pack_aux(const rsx_vertex_fetch_plan* plan,
        u32 first, u32 count, u32 owned, rsx_edge_reserve_fn reserve,
        void* user, rsx_edge_aux* aux)
{
    *aux = (rsx_edge_aux){0};
    const u32 n = plan->layout.count;
    if (!reserve || !owned || n < 2 || n > EDGE_DECODE_SLOTS ||
        plan->layout.stride != n * EDGE_SLOT_BYTES || plan->inline_data ||
        !count || (u64)first + count > 0x100000u) return 0;
    const u32 mask = ((1u << n) - 1u) & ~owned;
    if (!mask || (mask & (mask - 1))) return 0;
    const u32 slot = __builtin_ctz(mask);
    const u32 a = plan->layout.attrs[slot];
    if (!a || a >= RSX_DSP_NUM_VERTEX_ATTR) return 0;
    const rsx_vertex_fetch_attr* f = &plan->attr[a];
    const u32 type = f->desc.type, size = f->desc.size;
    if (!size || size > 4 || !f->stable_base || f->desc.frequency > 4095u) return 0;
    u32 tag, bytes;
    switch (type) {
    case RSX_VTX_TYPE_FLOAT:   tag = size <= 2 ? 11 : 9 + size; bytes = 4*size; break;
    case RSX_VTX_TYPE_HALF:    tag = size <= 2 ? 1 : 2; bytes = 2*size; break;
    case RSX_VTX_TYPE_SNORM16: tag = size <= 2 ? 5 : size+3; bytes = 2*size; break;
    case RSX_VTX_TYPE_SINT16:  tag = size <= 2 ? 9 : 10; bytes = 2*size; break;
    case RSX_VTX_TYPE_UNORM8:  tag = 3; bytes = size; break;
    case RSX_VTX_TYPE_UINT8:   tag = 8; bytes = size; break;
    case RSX_VTX_TYPE_CMP32:   tag = 4; bytes = 4; break;
    default: return 0;
    }
    if (f->elem_size != bytes || f->stride < bytes) return 0;
    const u32 freq = f->desc.frequency > 1 ? f->desc.frequency : 1;
    const u32 modulo = freq > 1 && ((plan->divider_mask >> a) & 1u);
    const u32 last = first + count - 1;
    const int wraps = modulo && first / freq != last / freq;
    const u32 lo = !modulo ? first / freq : wraps ? 0 : first % freq;
    const u32 hi = !modulo ? last / freq : wraps ? freq-1 : last % freq;
    if (lo != f->stable_first || hi != f->stable_last) return 0;
    const u32 elements = hi - lo + 1, step = (bytes + 3u) / 4u;
    const u32 words = 2u + elements * step;
    if (words > RSX_EDGE_STREAM_WORDS) return 0;
    rsx_edge_source source = {0};
    u8* data = reserve(user,words,&source);
    if (!data) return 0;
    /* Non-wrapping modulo maps onto one consecutive slice. */
    const u32 divisor = modulo && !wraps ? 1u : freq;
    const u32 header[2] = {tag | (slot<<4) | ((size-1)<<8) | ((step-1)<<10) |
        ((u32)wraps<<12) | (divisor<<13), first % divisor};
    memcpy(data,header,sizeof header);
    data += sizeof header;
    if (bytes == 4u*step && f->stride == bytes) {
        memcpy(data,f->stable_base,(size_t)elements*bytes);
    } else if (bytes == 8u) {
        /* Strided float2 and half4 may start unaligned. A fixed width
         * keeps the copy inline without touching the following element. */
        for (u32 i=0; i<elements; ++i)
            memcpy(data+(size_t)i*8u, f->stable_base+(size_t)i*f->stride, 8u);
    } else {
        for (u32 i=0; i<elements; ++i) {
            u8* dst = data + (size_t)i*step*4u;
            if (bytes & 3u) memset(dst+(step-1)*4u,0,4);
            memcpy(dst,f->stable_base+(size_t)i*f->stride,bytes);
        }
    }
    aux->source = source;
    aux->slot = slot;
    aux->words = words;
    return mask;
}
