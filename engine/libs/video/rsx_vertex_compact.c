#include "rsx_vertex_compact.h"
#include "rsx_vertex_implicit.h"
#include "rsx_commands.h"
#include "rsx_vertex_formats.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static float rsx_compact_be_f32(const u8* p)
{
    const u32 w = ((u32)p[0] << 24) | ((u32)p[1] << 16) |
                  ((u32)p[2] << 8) | (u32)p[3];
    float f;
    memcpy(&f, &w, sizeof(f));
    return f;
}

static float rsx_compact_be_f16(const u8* p)
{
    const u16 h = (u16)((p[0] << 8) | p[1]);
    const u32 sign = (u32)(h >> 15) << 31;
    const u32 exp = (h >> 10) & 0x1F;
    const u32 man = h & 0x3FF;
    u32 out;
    if (exp == 0)
        out = sign;
    else if (exp == 31)
        out = sign | 0x7F800000u | (man << 13);
    else
        out = sign | ((exp + 112) << 23) | (man << 13);
    float f;
    memcpy(&f, &out, sizeof(f));
    return f;
}

int rsx_vertex_decode_element(
    u32 type, u32 size, const u8* source, float out[4])
{
    if (!source || !out)
        return 0;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    for (u32 component = 0; component < size && component < 4;
         component++) {
        switch (type) {
        case RSX_VTX_TYPE_FLOAT:
            out[component] = rsx_compact_be_f32(source + component * 4);
            break;
        case RSX_VTX_TYPE_HALF:
            out[component] = rsx_compact_be_f16(source + component * 2);
            break;
        case RSX_VTX_TYPE_UNORM8:
            out[component] = source[component] / 255.0f;
            break;
        case RSX_VTX_TYPE_UINT8:
            out[component] = (float)source[component];
            break;
        case RSX_VTX_TYPE_SNORM16: {
            const s16 value = (s16)(
                (source[component * 2] << 8) | source[component * 2 + 1]);
            out[component] = value / 32767.0f;
            break;
        }
        case RSX_VTX_TYPE_SINT16: {
            const s16 value = (s16)(
                (source[component * 2] << 8) | source[component * 2 + 1]);
            out[component] = (float)value;
            break;
        }
        case RSX_VTX_TYPE_CMP32: {
            const u32 word =
                ((u32)source[0] << 24) | ((u32)source[1] << 16) |
                ((u32)source[2] << 8) | (u32)source[3];
            s32 x = (s32)(word & 0x7FF);
            s32 y = (s32)((word >> 11) & 0x7FF);
            s32 z = (s32)((word >> 22) & 0x3FF);
            if (x & 0x400) x -= 0x800;
            if (y & 0x400) y -= 0x800;
            if (z & 0x200) z -= 0x400;
            out[0] = (float)x / 1023.0f;
            out[1] = (float)y / 1023.0f;
            out[2] = (float)z / 511.0f;
            out[3] = 1.0f;
            return 1;
        }
        default:
            return 0;
        }
    }
    return 1;
}

void rsx_vertex_layout_plan_init(
    rsx_vertex_layout_plan* plan, u32 input_mask)
{
    if (!plan)
        return;
    memset(plan, 0, sizeof(*plan));
    plan->mask = input_mask & 0xFFFFu;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++)
        plan->slot_by_attr[attr] = -1;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        if (!(plan->mask & (1u << attr)))
            continue;
        const u32 slot = plan->count++;
        plan->attrs[slot] = (u8)attr;
        plan->slot_by_attr[attr] = (s8)slot;
    }
    plan->stride = (u32)plan->count * 16u;
}

void rsx_vertex_fetch_plan_init(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const rsx_vertex_layout_plan* layout,
    rsx_vertex_guest_ptr_fn guest_ptr, void* guest_user)
{
    if (!plan || !rsx || !layout)
        return;
    memset(plan, 0, sizeof(*plan));
    plan->layout = *layout;
    plan->base_offset = rsx_dsp_vertex_data_base_offset(rsx);
    plan->divider_mask = rsx_dsp_reg(rsx, 0x1FC0);
    plan->guest_ptr = guest_ptr;
    plan->guest_user = guest_user;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        rsx_dsp_get_vertex_attr(rsx, attr, &fetch->desc);
        fetch->elem_size =
            rsx_vertex_attrib_size(fetch->desc.type, fetch->desc.size);
        fetch->stride =
            fetch->desc.stride ? fetch->desc.stride : fetch->elem_size;
        rsx_dsp_vertex_default(rsx, attr, fetch->default_value);
        if (attr == 3 &&
            fetch->default_value[0] == 0.0f &&
            fetch->default_value[1] == 0.0f &&
            fetch->default_value[2] == 0.0f &&
            fetch->default_value[3] == 1.0f) {
            fetch->default_value[0] = 1.0f;
            fetch->default_value[1] = 1.0f;
            fetch->default_value[2] = 1.0f;
        }
    }
}

u32 rsx_vertex_inline_layout(
    const rsx_dispatch* rsx, u32 offsets[RSX_DSP_NUM_VERTEX_ATTR])
{
    u32 packed = 0, declared = 0;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        rsx_dsp_vertex_attr desc;
        rsx_dsp_get_vertex_attr(rsx, attr, &desc);
        if (offsets)
            offsets[attr] = packed;
        if (!desc.type || !desc.size)
            continue;
        packed += rsx_vertex_attrib_size(desc.type, desc.size);
        if (desc.stride > declared)
            declared = desc.stride;
    }
    return declared ? declared : packed;
}

/* rsx_vertex_fetch_plan_init for the layout's attributes only: every reader
 * of a plan (prepare, fetch_one, fetch_all) walks layout.attrs, so the others
 * are neither decoded nor cleared (the draw engine's per-draw plan; decoding
 * all sixteen attributes and their defaults, and clearing the whole plan, was
 * ~0.5 ms of the RSX thread a frame in the pier view). */
void rsx_vertex_fetch_plan_init_layout(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const rsx_vertex_layout_plan* layout,
    rsx_vertex_guest_ptr_fn guest_ptr, void* guest_user)
{
    if (!plan || !rsx || !layout)
        return;
    plan->layout = *layout;
    plan->base_offset = rsx_dsp_vertex_data_base_offset(rsx);
    plan->divider_mask = rsx_dsp_reg(rsx, 0x1FC0);
    plan->guest_ptr = guest_ptr;
    plan->guest_user = guest_user;
    plan->inline_data = NULL;
    plan->inline_bytes = 0;
    plan->inline_stride = 0;
    memset(plan->inline_off, 0, sizeof plan->inline_off);
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 attr = layout->attrs[slot];
        if (attr >= RSX_DSP_NUM_VERTEX_ATTR)
            continue;
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        fetch->stable_base = NULL;
        fetch->stable_first = 0;
        fetch->stable_last = 0;
        rsx_dsp_get_vertex_attr(rsx, attr, &fetch->desc);
        fetch->elem_size =
            rsx_vertex_attrib_size(fetch->desc.type, fetch->desc.size);
        fetch->stride =
            fetch->desc.stride ? fetch->desc.stride : fetch->elem_size;
        rsx_dsp_vertex_default(rsx, attr, fetch->default_value);
        if (attr == 3 &&
            fetch->default_value[0] == 0.0f &&
            fetch->default_value[1] == 0.0f &&
            fetch->default_value[2] == 0.0f &&
            fetch->default_value[3] == 1.0f) {
            fetch->default_value[0] = 1.0f;
            fetch->default_value[1] = 1.0f;
            fetch->default_value[2] = 1.0f;
        }
    }
}

void rsx_vertex_fetch_plan_set_inline(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const u8* data, u32 bytes)
{
    if (!plan)
        return;
    plan->inline_data = NULL;
    plan->inline_bytes = 0;
    if (!data || !bytes || !rsx)
        return;
    plan->inline_stride = rsx_vertex_inline_layout(rsx, plan->inline_off);
    plan->inline_data = data;
    plan->inline_bytes = bytes;
}

void rsx_vertex_fetch_plan_prepare(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count)
{
    rsx_vertex_fetch_plan_prepare_ex(plan, refs, count, 0);
}

void rsx_vertex_fetch_plan_prepare_ex(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    int consecutive)
{
    if (!plan)
        return;
    /* Ordinary per-vertex attributes (frequency 0/1) all span the same
     * elements: find them once for the draw instead of once per attribute,
     * and not at all for a consecutive run that does not wrap the 20-bit
     * element index. The per-attribute walk was 2.2 ms of the RSX thread a
     * frame in New Marais. */
    int plain_known = 0;
    u32 plain_first = UINT_MAX, plain_last = 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        fetch->stable_base = NULL;
        fetch->stable_first = 0;
        fetch->stable_last = 0;
        if (!refs || !count ||
            !fetch->desc.type || !fetch->desc.size || !fetch->elem_size)
            continue;

        /* INLINE_ARRAY: the stream is already one contiguous, correctly
         * strided array per attribute, which is exactly what stable_base
         * describes -- so it needs no resolver and no bounds fallback, only
         * the right base. */
        if (plan->inline_data) {
            const u32 stride =
                plan->inline_stride ? plan->inline_stride : fetch->stride;
            const u32 off = plan->inline_off[attr];
            if (!stride || off + fetch->elem_size > stride)
                continue;
            const u32 verts = plan->inline_bytes / stride;
            if (!verts)
                continue;
            fetch->stride = stride;
            fetch->stable_base = plan->inline_data + off;
            fetch->stable_first = 0;
            fetch->stable_last = verts - 1;
            continue;
        }

        if (!plan->guest_ptr)
            continue;

        u32 first = UINT_MAX;
        u32 last = 0;
        if (fetch->desc.frequency <= 1) {
            if (!plain_known) {
                plain_known = 1;
                const u32 e0 = rsx_vertex_element_index(
                    refs[0].vertex_id, refs[0].base_index, 0, 0);
                if (consecutive && (u64)e0 + count - 1u <= 0x000FFFFFu) {
                    plain_first = e0;
                    plain_last = e0 + count - 1u;
                } else {
                    for (u32 i = 0; i < count; i++) {
                        const u32 element = rsx_vertex_element_index(
                            refs[i].vertex_id, refs[i].base_index, 0, 0);
                        if (element < plain_first) plain_first = element;
                        if (element > plain_last) plain_last = element;
                    }
                }
            }
            first = plain_first;
            last = plain_last;
        } else {
            const u32 e0 = rsx_vertex_element_index(
                refs[0].vertex_id, refs[0].base_index, 0, 0);
            if (consecutive && (u64)e0 + count - 1u <= 0x000FFFFFu) {
                const u32 end = e0 + count - 1u;
                const u32 frequency = fetch->desc.frequency;
                first = e0 / frequency;
                last = end / frequency;
                if ((plan->divider_mask >> attr) & 1u) {
                    if (first == last) {
                        first = e0 % frequency;
                        last = end % frequency;
                    } else {
                        /* Crossing a modulo boundary includes both extrema. */
                        first = 0;
                        last = frequency - 1u;
                    }
                }
            } else for (u32 i = 0; i < count; i++) {
                const u32 element = rsx_vertex_element_index(
                    refs[i].vertex_id, refs[i].base_index,
                    fetch->desc.frequency,
                    (plan->divider_mask >> attr) & 1u);
                if (element < first) first = element;
                if (element > last) last = element;
            }
        }

        const u64 prefix =
            (u64)plan->base_offset + (u64)fetch->desc.offset;
        const u64 start = prefix + (u64)first * fetch->stride;
        const u64 end =
            prefix + (u64)last * fetch->stride + fetch->elem_size;
        if (start > UINT_MAX || end > 0x100000000ull || end <= start ||
            end - start > UINT_MAX)
            continue;

        const u8* base = plan->guest_ptr(
            plan->guest_user, fetch->desc.location, (u32)start,
            (u32)(end - start));
        if (!base)
            continue;
        fetch->stable_base = base;
        fetch->stable_first = first;
        fetch->stable_last = last;
    }
}

int rsx_vertex_fetch_one(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* ref, u8* out)
{
    if (!plan || !ref || (!out && plan->layout.stride))
        return 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        float* value = (float*)(out + slot * 16u);
        if (!fetch->desc.type || !fetch->desc.size) {
            memcpy(value, fetch->default_value, 16);
            continue;
        }

        const u32 element = rsx_vertex_element_index(
            ref->vertex_id, ref->base_index, fetch->desc.frequency,
            (plan->divider_mask >> attr) & 1u);
        const u8* source = NULL;
        if (fetch->stable_base &&
            element >= fetch->stable_first && element <= fetch->stable_last) {
            source = fetch->stable_base +
                (u64)(element - fetch->stable_first) * fetch->stride;
        } else if (plan->inline_data) {
            /* An inline draw has no vertex array to fall back to: the array
             * offsets still hold whatever the last ordinary draw bound, and
             * reading them would feed this draw another mesh's vertices.
             * An attribute the stream does not supply gets its default,
             * which is what the hardware feeds. */
            source = NULL;
        } else if (plan->guest_ptr) {
            const u32 offset =
                plan->base_offset + fetch->desc.offset +
                element * fetch->stride;
            source = plan->guest_ptr(
                plan->guest_user, fetch->desc.location, offset,
                fetch->elem_size);
        }

        if (source && rsx_vertex_decode_element(
                fetch->desc.type, fetch->desc.size, source, value))
            continue;
        if (attr == 0)
            return 0;
        memcpy(value, fetch->default_value, 16);
    }
    return 1;
}

/* ---- batched fetch ------------------------------------------------------
 *
 * rsx_vertex_fetch_one, for every reference, attribute by attribute. The
 * per-vertex form re-decides everything for each component of each attribute
 * of each vertex -- the type switch, the stable-range test, the default --
 * and in inFamous that was ~13 ns per vertex over two million unique
 * vertices a frame (T-0016), 94% of them one float3 position. Here the
 * decision is made once per attribute and the loop body is specialised by
 * (type, size). The conversions are rsx_vertex_decode_element's, operation
 * for operation, so the output is bit-identical; tests/test_vertex_fetch.c
 * holds the two forms against each other. */

static inline u32 rsx_be32(const u8* p)
{
    u32 w;
    memcpy(&w, p, 4);
    return __builtin_bswap32(w);
}
static inline u16 rsx_be16(const u8* p)
{
    return (u16)((p[0] << 8) | p[1]);
}

static inline void rsx_decode_cmp32(const u8* source, void* output)
{
    const u32 word = rsx_be32(source);
    const s32 x = (s32)(word << 21) >> 21;
    const s32 y = (s32)(word << 10) >> 21;
    const s32 z = (s32)word >> 22;
    const float decoded[4] = {
        (float)x / 1023.0f, (float)y / 1023.0f,
        (float)z / 511.0f, 1.0f
    };
    memcpy(output, decoded, sizeof decoded);
}

#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#define RSX_FETCH_SSE2 1
#endif

#if defined(__SWITCH__) && !defined(RSX_FETCH_SSE2)
/* Keep the A57 loop in its own register frame. In the format dispatcher
 * clang outlines the scalar decoder and spills live state for each vertex. */
static __attribute__((noinline)) void rsx_vertex_fetch_cmp32_run(
    const u8* source, u8* output, u32 count, u32 source_stride, u32 output_stride)
{
    for (u32 i = 0; i < count; ++i)
        rsx_decode_cmp32(source + (u64)i * source_stride,
                         output + (u64)i * output_stride);
}
#endif

static inline void rsx_decode_snorm16x3(const u8* source, void* output)
{
    const float decoded[4] = {
        (s16)rsx_be16(source) / 32767.0f,
        (s16)rsx_be16(source + 2) / 32767.0f,
        (s16)rsx_be16(source + 4) / 32767.0f, 1.0f
    };
    memcpy(output, decoded, sizeof decoded);
}

static inline void rsx_decode_snorm16x4(const u8* source, void* output)
{
    const float decoded[4] = {
        (s16)rsx_be16(source) / 32767.0f,
        (s16)rsx_be16(source + 2) / 32767.0f,
        (s16)rsx_be16(source + 4) / 32767.0f,
        (s16)rsx_be16(source + 6) / 32767.0f
    };
    memcpy(output, decoded, sizeof decoded);
}

/* The source element for one reference, exactly as rsx_vertex_fetch_one
 * resolves it; NULL when there is none. */
static inline const u8* rsx_fetch_source(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_fetch_attr* fetch,
    u32 attr, const rsx_vertex_ref* ref)
{
    const u32 element = rsx_vertex_element_index(
        ref->vertex_id, ref->base_index, fetch->desc.frequency,
        (plan->divider_mask >> attr) & 1u);
    if (fetch->stable_base &&
        element >= fetch->stable_first && element <= fetch->stable_last)
        return fetch->stable_base +
            (u64)(element - fetch->stable_first) * fetch->stride;
    if (plan->inline_data)
        return NULL;
    if (plan->guest_ptr)
        return plan->guest_ptr(
            plan->guest_user, fetch->desc.location,
            plan->base_offset + fetch->desc.offset + element * fetch->stride,
            fetch->elem_size);
    return NULL;
}

#define RSX_FETCH_LOOP(...)                                                  \
    for (u32 i = 0; i < count; i++) {                                        \
        float* v = (float*)(out + (u64)i * ostride + slot * 16u);            \
        const u8* src = rsx_fetch_source(plan, fetch, attr, &refs[i]);       \
        if (src) { __VA_ARGS__; continue; }                                  \
        if (attr == 0) return 0;                                             \
        memcpy(v, fetch->default_value, 16);                                 \
    }

static inline void rsx_vertex_fill_default_slot(const rsx_vertex_fetch_plan* plan,
    u32 slot, u32 count, u8* out)
{
    const float* value = plan->attr[plan->layout.attrs[slot]].default_value;
    for (u32 i = 0; i < count; ++i)
        memcpy(out + (u64)i * plan->layout.stride + slot * 16u, value, 16);
}

/* One slot of rsx_vertex_fetch_all: 0 exactly when some reference's
 * fetch_one would fail on this attribute (an invalid ATTR0). */
static int rsx_vertex_fetch_slot(
    const rsx_vertex_fetch_plan* plan, u32 slot, const rsx_vertex_ref* refs,
    u32 count, u8* out)
{
    const u32 ostride = plan->layout.stride;
    const u32 attr = plan->layout.attrs[slot];
    const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
    const u32 type = fetch->desc.type, size = fetch->desc.size;
    if (!type || !size) {
        rsx_vertex_fill_default_slot(plan, slot, count, out);
        return 1;
    }
    if (type == RSX_VTX_TYPE_FLOAT && size == 3) {
        RSX_FETCH_LOOP({
            const u32 a = rsx_be32(src), b = rsx_be32(src + 4),
                      c = rsx_be32(src + 8);
            memcpy(&v[0], &a, 4); memcpy(&v[1], &b, 4);
            memcpy(&v[2], &c, 4); v[3] = 1.0f;
        })
    } else if (type == RSX_VTX_TYPE_FLOAT && size <= 4) {
        RSX_FETCH_LOOP({
            v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;
            for (u32 k = 0; k < size; k++) {
                const u32 w = rsx_be32(src + k * 4u);
                memcpy(&v[k], &w, 4);
            }
        })
    } else if (type == RSX_VTX_TYPE_CMP32) {
        RSX_FETCH_LOOP({ rsx_decode_cmp32(src, v); })
    } else if (type == RSX_VTX_TYPE_HALF && size <= 4) {
        RSX_FETCH_LOOP({
            v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;
            for (u32 k = 0; k < size; k++) {
                const u16 h = rsx_be16(src + k * 2u);
                const u32 sign = (u32)(h >> 15) << 31;
                const u32 e = (h >> 10) & 0x1F, m = h & 0x3FF;
                const u32 bits = e == 0 ? sign
                    : e == 31 ? (sign | 0x7F800000u | (m << 13))
                    : (sign | ((e + 112) << 23) | (m << 13));
                memcpy(&v[k], &bits, 4);
            }
        })
    } else if (type == RSX_VTX_TYPE_UNORM8 && size <= 4) {
        RSX_FETCH_LOOP({
            v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;
            for (u32 k = 0; k < size; k++) v[k] = src[k] / 255.0f;
        })
    } else if (type == RSX_VTX_TYPE_SNORM16 && size <= 4) {
        if (size == 3) {
            RSX_FETCH_LOOP({ rsx_decode_snorm16x3(src, v); })
            return 1;
        }
        if (size == 4) {
            RSX_FETCH_LOOP({ rsx_decode_snorm16x4(src, v); })
            return 1;
        }
        RSX_FETCH_LOOP({
            v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;
            for (u32 k = 0; k < size; k++)
                v[k] = (s16)rsx_be16(src + k * 2u) / 32767.0f;
        })
    } else if (type == RSX_VTX_TYPE_SINT16 && size <= 4) {
        RSX_FETCH_LOOP({
            v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;
            for (u32 k = 0; k < size; k++)
                v[k] = (float)(s16)rsx_be16(src + k * 2u);
        })
    } else if (type == RSX_VTX_TYPE_UINT8 && size <= 4) {
        RSX_FETCH_LOOP({
            v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;
            for (u32 k = 0; k < size; k++) v[k] = (float)src[k];
        })
    } else {
        /* Everything else, and any size the decoder clamps: the
         * reference decoder itself, per element. */
        RSX_FETCH_LOOP({
            if (rsx_vertex_decode_element(type, size, src, v)) continue;
            if (attr == 0) return 0;
            memcpy(v, fetch->default_value, 16);
        })
    }
    return 1;
}
#undef RSX_FETCH_LOOP

int rsx_vertex_fetch_all(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out)
{
    if (!plan || (!refs && count))
        return 0;
    const u32 ostride = plan->layout.stride;
    if (!count)
        return 1;
    if (!out && ostride)
        return 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++)
        if (!rsx_vertex_fetch_slot(plan, slot, refs, count, out))
            return 0;
    return 1;
}

/* ---- consecutive fast path (rsx-vtx, PS3RECOMP_ENG_FETCH_FAST) -----------
 *
 * rsx_vertex_fetch_all for references that are one run of vertex ids with
 * one base_index (refs[i].vertex_id == refs[0].vertex_id + i: the ranged
 * remap's output, a draw-arrays batch). An ordinary attribute (frequency
 * 0/1) whose stable span covers the run reads element e0 + i at
 * stable_base + (e0 + i - stable_first) * stride -- what rsx_fetch_source
 * finds for it -- so the loop has no per-vertex element index, range test or
 * resolver call. The conversions are the same operations: the divisions of
 * the normalised formats run four lanes at a time (SSE2 divps: every lane is
 * the IEEE division the scalar divss does), UNORM8 reads a table built with
 * the very division, HALF and FLOAT are the same integer bit moves. Anything
 * else (a wrap of the 20-bit element index, a modulo divider, no span or
 * an inline stream) takes the attribute's ordinary loop. Divide mode decodes
 * once per repeated source group within a covered, non-overlapping span.
 * Bit-identical to rsx_vertex_fetch_all (tests/test_vertex_fetch.c). */
static float s_u8n_tab[256];
static volatile int s_u8n_ready;
static void rsx_u8n_init(void)
{
    for (u32 i = 0; i < 256u; i++) {
        const u8 b = (u8)i;
        s_u8n_tab[i] = b / 255.0f;      /* the expression the loops use */
    }
    s_u8n_ready = 1;
}

#define RSX_FAST_LOOP(...)                                                   \
    for (u32 i = 0; i < count; i++) {                                        \
        const u8* src = base + (u64)i * sstride;                             \
        u8* const vo = out + (u64)i * ostride + slot * 16u;                  \
        __VA_ARGS__                                                          \
    }

/* Integer masks preserve the RSX decoder's signed-zero subnormal flush and
 * NaN payloads while allowing four components to expand together on A57. */
static inline u32 rsx_half_component_bits(u16 half)
{
    const u32 sign = (u32)(half >> 15) << 31;
    const u32 exponent = (half >> 10) & 0x1fu;
    const u32 mantissa = (half & 0x3ffu) << 13;
    u32 value = ((exponent + 112u) << 23) | mantissa;
    value ^= (value ^ (0x7f800000u | mantissa)) & (0u - (exponent == 31u));
    return sign | (value & (0u - (exponent != 0u)));
}

/* Keep this whole-run kernel separate on A57: inlining spills constants in
 * the shared format dispatcher and reloads them for every vertex. */
#if defined(__clang__) && defined(__aarch64__)
__attribute__((noinline))
#endif
static void rsx_vertex_fetch_half4(const u8* base, u8* out, u32 count,
    u32 source_stride, u32 output_stride)
{
    for (u32 i = 0; i < count; ++i) {
        const u8* source = base + (u64)i * source_stride;
        const u32 bits[4] = {
            rsx_half_component_bits(rsx_be16(source)),
            rsx_half_component_bits(rsx_be16(source + 2)),
            rsx_half_component_bits(rsx_be16(source + 4)),
            rsx_half_component_bits(rsx_be16(source + 6))
        };
        memcpy(out + (u64)i * output_stride, bits, sizeof bits);
    }
}

#ifdef __SWITCH__
/* High bits supply the binary32 exponent. The low ten bits enable the
 * guest mantissa except for half exponent zero, which flushes to signed zero. */
#define HALF_EXP(e) (((e) << 23) | 0x3ffu)
static const u32 rsx_half_exponent[32] = {
    0, HALF_EXP(113u), HALF_EXP(114u), HALF_EXP(115u), HALF_EXP(116u), HALF_EXP(117u),
    HALF_EXP(118u), HALF_EXP(119u), HALF_EXP(120u), HALF_EXP(121u), HALF_EXP(122u),
    HALF_EXP(123u), HALF_EXP(124u), HALF_EXP(125u), HALF_EXP(126u), HALF_EXP(127u),
    HALF_EXP(128u), HALF_EXP(129u), HALF_EXP(130u), HALF_EXP(131u), HALF_EXP(132u),
    HALF_EXP(133u), HALF_EXP(134u), HALF_EXP(135u), HALF_EXP(136u), HALF_EXP(137u),
    HALF_EXP(138u), HALF_EXP(139u), HALF_EXP(140u), HALF_EXP(141u), HALF_EXP(142u),
    HALF_EXP(255u)
};
#undef HALF_EXP
static inline __attribute__((always_inline)) u32 rsx_lookup_half(const u8 *source)
{
    const u16 word = (u16)((source[0] << 8) | source[1]);
    const u32 exponent = rsx_half_exponent[(word >> 10) & 31u];
    return ((u32)(word & 0x8000u) << 16) |
           (exponent & 0x7f800000u) | ((word & exponent) << 13);
}

static inline __attribute__((always_inline)) void rsx_vertex_fetch_partial_half_run(
    const u8* base, u8* out, u32 count, u32 source_stride, u32 output_stride, u32 components)
{
    for (u32 i = 0; i < count; ++i) {
        const u8* source = base + (u64)i * source_stride;
        u32 bits[4] = {0u, 0u, 0u, 0x3f800000u};
        for (u32 lane = 0; lane < components; ++lane)
            bits[lane] = rsx_lookup_half(source + lane * 2);
        memcpy(out + (u64)i * output_stride, bits, sizeof bits);
    }
}

/* Select once per span. Keeping this outside the profiled parent preserves
 * the live dock-to-tower counters on the rest of the format dispatcher. */
static __attribute__((noinline,no_profile_instrument_function)) void rsx_vertex_fetch_fixed_half(
    const u8* base, u8* out, u32 count, u32 source_stride, u32 output_stride, u32 components)
{
    switch (components) {
    case 2:
        rsx_vertex_fetch_partial_half_run(base, out, count, source_stride, output_stride, 2);
        break;
    case 3:
        rsx_vertex_fetch_partial_half_run(base, out, count, source_stride, output_stride, 3);
        break;
    case 4:
        rsx_vertex_fetch_half4(base, out, count, source_stride, output_stride);
        break;
    }
}
#endif

/* A divided attribute repeats each source element across a run of vertices.
 * Keep its group decoder out of the ordinary A57 fetch dispatcher's frame. */
#if defined(__clang__) && defined(__aarch64__)
__attribute__((noinline))
#endif
static int rsx_vertex_fetch_consecutive_fallback(
    const rsx_vertex_fetch_plan* plan, u32 slot, const rsx_vertex_ref* refs,
    u32 count, u8* out)
{
    const u32 attr = plan->layout.attrs[slot];
    const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
    const u32 frequency = fetch->desc.frequency;
    const u32 type = fetch->desc.type, size = fetch->desc.size;
    if (count < 2 || frequency <= 1 || (plan->divider_mask & (1u << attr)) ||
        !type || !size || !fetch->elem_size || !fetch->stable_base)
        goto general;
    const u32 e0 = rsx_vertex_element_index(refs[0].vertex_id, refs[0].base_index, 0, 0);
    if ((u64)e0 + count - 1u > 0x000fffffu) goto general;
    u32 element = e0 / frequency;
    const u32 last = (e0 + count - 1u) / frequency;
    if (element < fetch->stable_first || last > fetch->stable_last ||
        last - element + 1u >= count)
        goto general;
    const u32 output_stride = plan->layout.stride;
    const uintptr_t source_begin = (uintptr_t)fetch->stable_base +
        (u64)(element - fetch->stable_first) * fetch->stride;
    const u64 source_bytes = (u64)(last - element) * fetch->stride + fetch->elem_size;
    const uintptr_t output_begin = (uintptr_t)out + slot * 16u;
    const u64 output_bytes = (u64)(count - 1u) * output_stride + 16u;
    /* Sequential decoding must remain observable if output aliases input. */
    if (source_begin <= output_begin ? output_begin - source_begin < source_bytes
                                    : source_begin - output_begin < output_bytes)
        goto general;
    u32 remaining = count;
    u32 group_count = frequency - e0 % frequency;
    while (remaining) {
        if (group_count > remaining) group_count = remaining;
        const u8* source = fetch->stable_base +
            (u64)(element - fetch->stable_first) * fetch->stride;
        float decoded[4];
        if (type == RSX_VTX_TYPE_CMP32)
            rsx_decode_cmp32(source, decoded);
        else if (type == RSX_VTX_TYPE_SNORM16 && size == 3)
            rsx_decode_snorm16x3(source, decoded);
        else if (type == RSX_VTX_TYPE_SNORM16 && size == 4)
            rsx_decode_snorm16x4(source, decoded);
        else if (!rsx_vertex_decode_element(type, size, source, decoded))
            goto general;
        u8* destination = out + (u64)(count - remaining) * output_stride + slot * 16u;
        for (u32 i = 0; i < group_count; ++i)
            memcpy(destination + (u64)i * output_stride, decoded, sizeof decoded);
        remaining -= group_count;
        ++element;
        group_count = frequency;
    }
    return 1;
general:
    return rsx_vertex_fetch_slot(plan, slot, refs, count, out);
}

/* 1 = the slot was filled, 0 = it has no fast form here (the caller runs the
 * ordinary loop). Never fails a draw: a fast form only reads a stable span. */
static int rsx_vertex_fetch_slot_fast(
    const rsx_vertex_fetch_plan* plan, u32 slot, u32 e0, u32 count, u8* out)
{
    const u32 ostride = plan->layout.stride;
    const u32 attr = plan->layout.attrs[slot];
    const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
    const u32 type = fetch->desc.type, size = fetch->desc.size;
    if (!type || !size || fetch->desc.frequency > 1 || !fetch->stable_base ||
        e0 < fetch->stable_first || (u64)e0 + count - 1u > fetch->stable_last)
        return 0;
    const u32 sstride = fetch->stride;
    const u8* const base = fetch->stable_base + (u64)(e0 - fetch->stable_first) * sstride;
    if (type == RSX_VTX_TYPE_FLOAT && size <= 4) {
        if (size == 4) {
            RSX_FAST_LOOP({
                const u32 w[4] = { rsx_be32(src), rsx_be32(src + 4),
                                   rsx_be32(src + 8), rsx_be32(src + 12) };
                memcpy(vo, w, sizeof w);
            })
        } else if (size == 3) {
            RSX_FAST_LOOP({
                const u32 w[4] = { rsx_be32(src), rsx_be32(src + 4), rsx_be32(src + 8), 0x3F800000u };
                memcpy(vo, w, 16);
            })
        } else {
            RSX_FAST_LOOP({
                u32 w[4] = { 0u, 0u, 0u, 0x3F800000u };
                for (u32 k = 0; k < size; k++) w[k] = rsx_be32(src + k * 4u);
                memcpy(vo, w, 16);
            })
        }
        return 1;
    }
    if (type == RSX_VTX_TYPE_HALF && size <= 4) {
#ifdef __SWITCH__
        if (size >= 2) {
            rsx_vertex_fetch_fixed_half(base, out + slot * 16u, count, sstride, ostride, size);
#else
        if (size == 4) {
            rsx_vertex_fetch_half4(base, out + slot * 16u, count, sstride, ostride);
#endif
            return 1;
        }
        RSX_FAST_LOOP({
            u32 w[4] = { 0u, 0u, 0u, 0x3F800000u };
            for (u32 k = 0; k < size; k++) {
                const u16 h = rsx_be16(src + k * 2u);
                const u32 sign = (u32)(h >> 15) << 31;
                const u32 e = (h >> 10) & 0x1F, m = h & 0x3FF;
                w[k] = e == 0 ? sign
                     : e == 31 ? (sign | 0x7F800000u | (m << 13))
                     : (sign | ((e + 112) << 23) | (m << 13));
            }
            memcpy(vo, w, 16);
        })
        return 1;
    }
    if (type == RSX_VTX_TYPE_UNORM8 && size <= 4) {
        if (!s_u8n_ready) rsx_u8n_init();
        RSX_FAST_LOOP({
            float f[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            for (u32 k = 0; k < size; k++) f[k] = s_u8n_tab[src[k]];
            memcpy(vo, f, 16);
        })
        return 1;
    }
    if (type == RSX_VTX_TYPE_UINT8 && size <= 4) {
        RSX_FAST_LOOP({
            float f[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            for (u32 k = 0; k < size; k++) f[k] = (float)src[k];
            memcpy(vo, f, 16);
        })
        return 1;
    }
    if (type == RSX_VTX_TYPE_SINT16 && size <= 4) {
        RSX_FAST_LOOP({
            float f[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            for (u32 k = 0; k < size; k++) f[k] = (float)(s16)rsx_be16(src + k * 2u);
            memcpy(vo, f, 16);
        })
        return 1;
    }
#ifdef RSX_FETCH_SSE2
    if (type == RSX_VTX_TYPE_SNORM16 && size <= 4) {
        /* lanes past `size` divide 0 (+0.0f, the loop's clear); lane 3 is
         * 1.0f unless the attribute has four components */
        const __m128 d = _mm_set1_ps(32767.0f);
        const __m128 keep = _mm_castsi128_ps(_mm_set_epi32(size >= 4 ? -1 : 0, -1, -1, -1));
        const __m128 one_w = _mm_set_ps(size >= 4 ? 0.0f : 1.0f, 0.0f, 0.0f, 0.0f);
        RSX_FAST_LOOP({
            s32 q[4] = { 0, 0, 0, 0 };
            for (u32 k = 0; k < size; k++) q[k] = (s16)rsx_be16(src + k * 2u);
            const __m128 r = _mm_div_ps(_mm_cvtepi32_ps(_mm_loadu_si128((const __m128i*)q)), d);
            _mm_storeu_ps((float*)vo, _mm_or_ps(_mm_and_ps(r, keep), one_w));
        })
        return 1;
    }
    if (type == RSX_VTX_TYPE_CMP32) {
        /* (x / 1023, y / 1023, z / 511, 1 / 1) */
        const __m128 d = _mm_set_ps(1.0f, 511.0f, 1023.0f, 1023.0f);
        RSX_FAST_LOOP({
            const u32 word = rsx_be32(src);
            s32 x = (s32)(word & 0x7FF);
            s32 y = (s32)((word >> 11) & 0x7FF);
            s32 z = (s32)((word >> 22) & 0x3FF);
            if (x & 0x400) x -= 0x800;
            if (y & 0x400) y -= 0x800;
            if (z & 0x200) z -= 0x400;
            const __m128 r = _mm_div_ps(_mm_cvtepi32_ps(_mm_set_epi32(1, z, y, x)), d);
            _mm_storeu_ps((float*)vo, r);
        })
        return 1;
    }
#else
    if (type == RSX_VTX_TYPE_SNORM16 && size <= 4) {
        if (size == 4) {
            RSX_FAST_LOOP({ rsx_decode_snorm16x4(src, vo); })
            return 1;
        }
        if (size == 3) {
            RSX_FAST_LOOP({ rsx_decode_snorm16x3(src, vo); })
            return 1;
        }
        RSX_FAST_LOOP({
            float decoded[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            for (u32 k = 0; k < size; k++)
                decoded[k] = (s16)rsx_be16(src + k * 2u) / 32767.0f;
            memcpy(vo, decoded, sizeof decoded);
        })
        return 1;
    }
    if (type == RSX_VTX_TYPE_CMP32) {
#ifdef __SWITCH__
        rsx_vertex_fetch_cmp32_run(base, out + slot * 16u, count, sstride, ostride);
#else
        RSX_FAST_LOOP({ rsx_decode_cmp32(src, vo); })
#endif
        return 1;
    }
#endif
    return 0;
}
#undef RSX_FAST_LOOP

int rsx_vertex_fetch_all_ex(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out, int consecutive)
{
    if (!consecutive || !plan || !refs || !count || !plan->layout.stride || !out ||
        plan->inline_data)
        return rsx_vertex_fetch_all(plan, refs, count, out);
    const u32 e0 = rsx_vertex_element_index(refs[0].vertex_id, refs[0].base_index, 0, 0);
    /* past the 20-bit wrap the elements are not e0 + i any more */
    const int run = (u64)e0 + count - 1u <= 0x000FFFFFu;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        if (run && rsx_vertex_fetch_slot_fast(plan, slot, e0, count, out)) continue;
        const u32 attr = plan->layout.attrs[slot];
        if (run && plan->attr[attr].desc.frequency > 1 &&
            !(plan->divider_mask & (1u << attr))) {
            if (!rsx_vertex_fetch_consecutive_fallback(plan, slot, refs, count, out)) return 0;
        } else if (!rsx_vertex_fetch_slot(plan, slot, refs, count, out)) return 0;
    }
    return 1;
}

/* (edge-gpu) rsx_vertex_fetch_all_ex with the slots in skip_slots (bit = slot) left unwritten: a compute dispatch fills them
 * (PS3RECOMP_EDGE_GPUSKIN). skip_slots == 0 is rsx_vertex_fetch_all_ex itself. */
int rsx_vertex_fetch_all_ex2(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out, int consecutive, u32 skip_slots)
{
    if (!skip_slots)
        return rsx_vertex_fetch_all_ex(plan, refs, count, out, consecutive);
    if (!plan || (!refs && count))
        return 0;
    if (!count)
        return 1;
    if (!out && plan->layout.stride)
        return 0;
    const int fast = consecutive && refs && plan->layout.stride && out && !plan->inline_data;
    const u32 e0 = fast ? rsx_vertex_element_index(refs[0].vertex_id, refs[0].base_index, 0, 0) : 0;
    const int run = fast && (u64)e0 + count - 1u <= 0x000FFFFFu;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        if ((skip_slots >> slot) & 1u) continue;
        if (run && rsx_vertex_fetch_slot_fast(plan, slot, e0, count, out)) continue;
        const u32 attr = plan->layout.attrs[slot];
        if (run && plan->attr[attr].desc.frequency > 1 &&
            !(plan->divider_mask & (1u << attr))) {
            if (!rsx_vertex_fetch_consecutive_fallback(plan, slot, refs, count, out)) return 0;
        } else if (!rsx_vertex_fetch_slot(plan, slot, refs, count, out)) return 0;
    }
    return 1;
}

int rsx_vertex_fetch_implicit(const rsx_vertex_fetch_plan* plan,
    rsx_vertex_ref* refs, u32 count, u8* out, u32 skip_slots, u32* lazy)
{
    if (!plan || !refs || !count || !lazy || !*lazy) return 0;
    const u32 first = rsx_vertex_element_index(refs[0].vertex_id, refs[0].base_index, 0, 0);
    if (out && plan->layout.stride && !plan->inline_data &&
        (u64)first + count - 1u <= 0x000FFFFFu) {
        for (u32 slot = 0; slot < plan->layout.count; ++slot) {
            if ((skip_slots >> slot) & 1u) continue;
            const rsx_dsp_vertex_attr* desc = &plan->attr[plan->layout.attrs[slot]].desc;
            if (!desc->type || !desc->size)
                rsx_vertex_fill_default_slot(plan, slot, count, out);
            else if (!rsx_vertex_fetch_slot_fast(plan, slot, first, count, out))
                goto fallback;
            /* A later slow slot must not cause completed slots to be
             * reread, even if a source changed during this draw. */
            skip_slots |= 1u << slot;
        }
        return 1;
    }
fallback:
    rsx_fill_implicit_refs(refs, count);
    *lazy = 0;
    return rsx_vertex_fetch_all_ex2(plan, refs, count, out, 1, skip_slots);
}

/* (edge-gpu) the cmp32 decode as a table, made with the decoder itself: [0, 2048) the 11-bit x / y component's float bits,
 * [2048, 3072) the 10-bit z's (edge_slots.comp decodes with it, so the GPU's slots equal the CPU fetch's bit for bit) */
void rsx_vertex_cmp32_lut(u32 out[3072])
{
    for (u32 i = 0; i < 3072u; i++) {
        const u32 w = i < 2048u ? i : (i - 2048u) << 22;
        const u8 b[4] = { (u8)(w >> 24), (u8)(w >> 16), (u8)(w >> 8), (u8)w };
        u32 d[4];
        rsx_decode_cmp32(b, d);
        out[i] = i < 2048u ? d[0] : d[2];
    }
}

static u64 rsx_vertex_remap_hash(u64 value)
{
    value ^= value >> 33;
    value *= 0xff51afd7ed558ccdull;
    value ^= value >> 33;
    value *= 0xc4ceb9fe1a85ec53ull;
    value ^= value >> 33;
    return value;
}

/* Largest vertex-id span the direct table takes: 1M entries, 8 MB. A 16-bit
 * index buffer always fits; a span past this goes to the hash table. */
#define RSX_REMAP_DIRECT_MAX (1u << 20)

void rsx_vertex_decode_index_run(const u8* source, rsx_vertex_ref* refs,
    u32 count, int is_u32, u32 base_index, rsx_vertex_ref_bounds* bounds)
{
    u32 low = UINT32_MAX, high = 0;
    /* Wider interleaving makes A57 save eight SIMD registers for this loop. */
    if (is_u32) {
#if defined(__clang__) && defined(__aarch64__)
#pragma clang loop interleave_count(1) unroll(disable)
#endif
        for (u32 i = 0; i < count; ++i) {
            u32 raw; memcpy(&raw, source + (size_t)i * sizeof raw, sizeof raw);
            const u32 index = __builtin_bswap32(raw);
            refs[i] = (rsx_vertex_ref){index, base_index};
            if (index < low) low = index;
            if (index > high) high = index;
        }
    } else {
#if defined(__clang__) && defined(__aarch64__)
#pragma clang loop interleave_count(1) unroll(disable)
#endif
        for (u32 i = 0; i < count; ++i) {
            u16 raw; memcpy(&raw, source + (size_t)i * sizeof raw, sizeof raw);
            const u32 index = __builtin_bswap16(raw);
            refs[i] = (rsx_vertex_ref){index, base_index};
            if (index < low) low = index;
            if (index > high) high = index;
        }
    }
    *bounds = (rsx_vertex_ref_bounds){low, high, base_index};
}

int rsx_vertex_remap_build_range(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* out_count)
{
    if (!remap || !refs || !count || !out_count)
        return 0;
    const u32 base = refs[0].base_index;
    u32 lo = refs[0].vertex_id, hi = lo;
    u32 base_difference = 0;
    for (u32 i = 1; i < count; i++) {
        const u32 v = refs[i].vertex_id;
        base_difference |= refs[i].base_index ^ base;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    if (base_difference) return 0;
    const rsx_vertex_ref_bounds bounds = {lo, hi, base};
    return rsx_vertex_remap_build_range_with_bounds(remap, refs, count, &bounds, out_count);
}

int rsx_vertex_remap_build_range_with_bounds(rsx_vertex_remap* remap,
    rsx_vertex_ref* refs, u32 count, const rsx_vertex_ref_bounds* bounds,
    u32* out_count)
{
    if (!remap || !refs || !count || !bounds || !out_count || bounds->low > bounds->high)
        return 0;
    const u32 lo = bounds->low, hi = bounds->high, base = bounds->base_index;
    const u64 span = (u64)hi - lo + 1u;
    if (span > count)
        return 0;
    if (count > remap->occurrence_capacity) {
        u32* occurrences = (u32*)realloc(
            remap->occurrence_to_unique, (size_t)count * sizeof(u32));
        if (!occurrences)
            return 0;
        remap->occurrence_to_unique = occurrences;
        remap->occurrence_capacity = count;
    }
    u32* map = remap->occurrence_to_unique;
    for (u32 i = 0; i < count; i++)
        map[i] = refs[i].vertex_id - lo;
    for (u32 i = 0; i < (u32)span; i++) {
        refs[i].vertex_id = lo + i;
        refs[i].base_index = base;
    }
    *out_count = (u32)span;
    return 1;
}

static int rsx_vertex_remap_build_impl(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count, int allow_direct);

int rsx_vertex_remap_build(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count)
{
    return rsx_vertex_remap_build_impl(remap, refs, count, unique_count, 1);
}

int rsx_vertex_remap_build_hashed(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count)
{
    return rsx_vertex_remap_build_impl(remap, refs, count, unique_count, 0);
}

/* First-use order, as the hash path assigns it: the k-th distinct reference
 * met becomes unique k and refs[k]. */
static int rsx_vertex_remap_direct(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count, u32 lo, u32 span)
{
    if (span > remap->direct_capacity) {
        u32 cap = remap->direct_capacity ? remap->direct_capacity : 4096u;
        while (cap < span) cap *= 2u;
        u32* tag = (u32*)realloc(remap->direct_tag, (size_t)cap * sizeof(u32));
        if (!tag) return 0;
        remap->direct_tag = tag;
        u32* val = (u32*)realloc(remap->direct_value, (size_t)cap * sizeof(u32));
        if (!val) return 0;
        remap->direct_value = val;
        memset(remap->direct_tag, 0, (size_t)cap * sizeof(u32));
        remap->direct_capacity = cap;
        remap->direct_generation = 0;
    }
    if (++remap->direct_generation == 0) {
        memset(remap->direct_tag, 0,
               (size_t)remap->direct_capacity * sizeof(u32));
        remap->direct_generation = 1u;
    }
    const u32 gen = remap->direct_generation;
    u32* tag = remap->direct_tag;
    u32* val = remap->direct_value;
    u32* map = remap->occurrence_to_unique;
    u32 unique = 0;
    for (u32 occurrence = 0; occurrence < count; occurrence++) {
        const rsx_vertex_ref ref = refs[occurrence];
        const u32 k = ref.vertex_id - lo;
        if (tag[k] != gen) {
            tag[k] = gen;
            val[k] = unique;
            refs[unique] = ref;
            map[occurrence] = unique++;
        } else {
            map[occurrence] = val[k];
        }
    }
    *unique_count = unique;
    return 1;
}

static int rsx_vertex_remap_build_impl(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count, int allow_direct)
{
    if (!remap || (!refs && count) || !unique_count)
        return 0;
    *unique_count = count;
    if (!count)
        return 1;

    if (count > remap->occurrence_capacity) {
        u32* occurrences = (u32*)realloc(
            remap->occurrence_to_unique, (size_t)count * sizeof(u32));
        if (!occurrences)
            return 0;
        remap->occurrence_to_unique = occurrences;
        remap->occurrence_capacity = count;
    }

    if (allow_direct) {
        const u32 base = refs[0].base_index;
        u32 lo = refs[0].vertex_id, hi = lo;
        int same_base = 1;
        for (u32 i = 1; i < count; i++) {
            const u32 v = refs[i].vertex_id;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            same_base &= refs[i].base_index == base;
        }
        if (same_base && hi - lo < RSX_REMAP_DIRECT_MAX)
            return rsx_vertex_remap_direct(remap, refs, count, unique_count,
                                           lo, hi - lo + 1u);
    }

    if (count > UINT_MAX / 2u)
        return 0;
    u32 slot_capacity = 16u;
    const u32 required_slots = count * 2u;
    while (slot_capacity < required_slots) {
        if (slot_capacity > UINT_MAX / 2u)
            return 0;
        slot_capacity *= 2u;
    }
    if (slot_capacity > remap->slot_capacity) {
        rsx_vertex_remap_slot* slots = (rsx_vertex_remap_slot*)realloc(
            remap->slots, (size_t)slot_capacity * sizeof(*slots));
        if (!slots)
            return 0;
        remap->slots = slots;
        remap->slot_capacity = slot_capacity;
        memset(remap->slots, 0,
               (size_t)remap->slot_capacity * sizeof(*remap->slots));
        remap->generation = 1u;
    } else {
        remap->generation++;
        if (!remap->generation) {
            memset(remap->slots, 0,
                   (size_t)remap->slot_capacity * sizeof(*remap->slots));
            remap->generation = 1u;
        }
    }

    u32 unique = 0;
    const u32 mask = remap->slot_capacity - 1u;
    for (u32 occurrence = 0; occurrence < count; occurrence++) {
        const rsx_vertex_ref ref = refs[occurrence];
        const u64 key = ((u64)ref.base_index << 32) | ref.vertex_id;
        u32 slot_index = (u32)rsx_vertex_remap_hash(key) & mask;
        for (;;) {
            rsx_vertex_remap_slot* slot = &remap->slots[slot_index];
            if (slot->generation != remap->generation) {
                slot->key = key;
                slot->value = unique;
                slot->generation = remap->generation;
                refs[unique] = ref;
                remap->occurrence_to_unique[occurrence] = unique;
                unique++;
                break;
            }
            if (slot->key == key) {
                remap->occurrence_to_unique[occurrence] = slot->value;
                break;
            }
            slot_index = (slot_index + 1u) & mask;
        }
    }
    *unique_count = unique;
    return 1;
}

u32 rsx_vertex_remap_index(
    const rsx_vertex_remap* remap, u32 occurrence)
{
    return remap && occurrence < remap->occurrence_capacity
        ? remap->occurrence_to_unique[occurrence] : occurrence;
}

void rsx_vertex_remap_destroy(rsx_vertex_remap* remap)
{
    if (!remap)
        return;
    free(remap->occurrence_to_unique);
    free(remap->slots);
    free(remap->direct_tag);
    free(remap->direct_value);
    memset(remap, 0, sizeof(*remap));
}

int rsx_vertex_topology_plan(
    u32 primitive, int refs_remapped, int* indexed)
{
    if (!indexed)
        return 0;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES:
        *indexed = refs_remapped != 0;
        return 1;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_QUADS:
        *indexed = 1;
        return 1;
    default:
        *indexed = 0;
        return 0;
    }
}
