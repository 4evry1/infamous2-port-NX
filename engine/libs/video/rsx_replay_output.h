#ifndef RSX_REPLAY_OUTPUT_H
#define RSX_REPLAY_OUTPUT_H
#include "rsx_replay_dynamic.h"
#include "rsx_replay_capture.h"

enum {
    RSX_REPLAY_OUTPUT_NO_TAIL = 1,
    RSX_REPLAY_OUTPUT_NO_HUD = 2,
    RSX_REPLAY_OUTPUT_NO_DYNAMIC = 4,
    RSX_REPLAY_OUTPUT_NO_PAYLOAD = 8,
    RSX_REPLAY_OUTPUT_UNVALIDATED = 16,
    RSX_REPLAY_OUTPUT_NO_PS_CONSTANTS = 32,
    RSX_REPLAY_OUTPUT_NO_DEPTH_BIAS = 64,
    RSX_REPLAY_OUTPUT_NO_DEPTH_CLAMP = 128,
    RSX_REPLAY_OUTPUT_NO_VS_CONSTANTS = 256,
    RSX_REPLAY_OUTPUT_CONSTANT_CAPACITY = 65536
};
typedef struct rsx_replay_output {
    rsx_replay_dynamic dynamic;
    rsx_replay_capture payload;
    unsigned char ps_constants[RSX_REPLAY_OUTPUT_CONSTANT_CAPACITY];
    u32 ps_bytes;
    unsigned char vs_constants[RSX_REPLAY_OUTPUT_CONSTANT_CAPACITY];
    u32 vs_bytes;
    u32 vs_first, vs_count, vs_tail_bytes;
    int vs_ranged;
#ifdef __SWITCH__
    rsx_constant_plan vs_plan;
    int vs_sparse;
#endif
    int vs_bind_seen;
    float depth_constant;
    float depth_slope;
    int depth_clamp;
    int hud_mode;
    u32 hud_width;
    unsigned declines;
    int slice_valid;
} rsx_replay_output;

static inline void rsx_replay_output_begin(rsx_replay_output* output)
{
    output->ps_bytes = 0;
    output->vs_bytes = 0;
    output->vs_bind_seen = 0;
    output->vs_ranged = 0;
#ifdef __SWITCH__
    memset(&output->vs_plan, 0, sizeof output->vs_plan);
    output->vs_sparse = 0;
#endif
    output->vs_first = output->vs_count = output->vs_tail_bytes = 0;
    output->dynamic.present = 0;
    output->payload.valid = 0;
    output->slice_valid = 0;
    output->declines = RSX_REPLAY_OUTPUT_NO_TAIL | RSX_REPLAY_OUTPUT_NO_HUD |
        RSX_REPLAY_OUTPUT_NO_DYNAMIC | RSX_REPLAY_OUTPUT_NO_PAYLOAD |
        RSX_REPLAY_OUTPUT_UNVALIDATED | RSX_REPLAY_OUTPUT_NO_PS_CONSTANTS |
        RSX_REPLAY_OUTPUT_NO_DEPTH_BIAS | RSX_REPLAY_OUTPUT_NO_DEPTH_CLAMP |
        RSX_REPLAY_OUTPUT_NO_VS_CONSTANTS;
}

static inline void rsx_replay_output_hud(rsx_replay_output* output,
    const rsx_draw_backend* backend, int mode, u32 width)
{
    if (output) {
        output->hud_mode = mode;
        output->hud_width = width;
        output->declines &= ~RSX_REPLAY_OUTPUT_NO_HUD;
    }
    backend->set_hud(backend->user, mode, width);
}

static inline void rsx_replay_output_ps_constants(rsx_replay_output* output,
    const rsx_draw_backend* backend, const void* data, u32 bytes)
{
    if (output) {
        output->declines |= RSX_REPLAY_OUTPUT_NO_PS_CONSTANTS;
        output->ps_bytes = 0;
        output->slice_valid = 0;
        if (data && bytes <= RSX_REPLAY_OUTPUT_CONSTANT_CAPACITY) {
            if (bytes) memcpy(output->ps_constants, data, bytes);
            output->ps_bytes = bytes;
            output->declines &= ~RSX_REPLAY_OUTPUT_NO_PS_CONSTANTS;
        }
    }
    backend->bind_ps_constants(backend->user, data, bytes);
}

static inline void rsx_replay_output_decline_vs(rsx_replay_output* output)
{
    if (output) {
        output->vs_bind_seen = 1;
        output->vs_bytes = 0;
        output->slice_valid = 0;
        output->declines |= RSX_REPLAY_OUTPUT_NO_VS_CONSTANTS;
    }
}

static inline void rsx_replay_output_vs_constants(rsx_replay_output* output,
    const rsx_draw_backend* backend, const void* data, u32 bytes)
{
    if (output) {
        output->declines |= RSX_REPLAY_OUTPUT_NO_VS_CONSTANTS;
        output->vs_bytes = 0;
        output->slice_valid = 0;
        if (!output->vs_bind_seen && data && bytes <= RSX_REPLAY_OUTPUT_CONSTANT_CAPACITY) {
            if (bytes) memcpy(output->vs_constants, data, bytes);
            output->vs_bytes = bytes;
            output->vs_ranged = 0;
            output->declines &= ~RSX_REPLAY_OUTPUT_NO_VS_CONSTANTS;
        }
        output->vs_bind_seen = 1;
    }
    backend->bind_vs_constants(backend->user, data, bytes);
}

static inline void rsx_replay_output_vs_range(rsx_replay_output* output,
    const rsx_draw_backend* backend, const void* rows, u32 first, u32 count,
    const void* tail, u32 tail_bytes, u32 total_bytes)
{
    enum { ROW_BYTES = 16, ROW_COUNT = 512, TAIL_CAPACITY = 64 };
    if (output) {
        const int seen = output->vs_bind_seen;
        rsx_replay_output_decline_vs(output);
        if (!seen && rows && (tail || !tail_bytes) &&
            first <= ROW_COUNT && count <= ROW_COUNT - first &&
            tail_bytes <= TAIL_CAPACITY && total_bytes <= RSX_REPLAY_OUTPUT_CONSTANT_CAPACITY &&
            tail_bytes <= total_bytes &&
            (first + count) * ROW_BYTES <= total_bytes &&
            (!tail_bytes || total_bytes >= ROW_COUNT * ROW_BYTES + tail_bytes)) {
            if (count) memcpy(output->vs_constants,
                (const unsigned char*)rows + first * ROW_BYTES, count * ROW_BYTES);
            if (tail_bytes) memcpy(output->vs_constants + count * ROW_BYTES, tail, tail_bytes);
            output->vs_first = first;
            output->vs_count = count;
            output->vs_tail_bytes = tail_bytes;
            output->vs_bytes = total_bytes;
            output->vs_ranged = 1;
            output->declines &= ~RSX_REPLAY_OUTPUT_NO_VS_CONSTANTS;
        }
    }
    backend->bind_vs_constants_range(backend->user, rows, first, count, tail, tail_bytes, total_bytes);
}

#ifdef __SWITCH__
static inline void rsx_replay_output_vs_sparse(rsx_replay_output* output,
    const rsx_draw_backend* backend, const void* rows, u32 first, u32 count,
    const void* tail, u32 tail_bytes, u32 total_bytes, const rsx_constant_plan* plan)
{
    enum { TAIL_CAPACITY = 64 };
    if (output) {
        const int seen = output->vs_bind_seen;
        rsx_replay_output_decline_vs(output);
        if (!seen && rows && (tail || !tail_bytes) &&
            rsx_constant_plan_valid(plan, first, count) &&
            tail_bytes <= TAIL_CAPACITY && total_bytes <= RSX_REPLAY_OUTPUT_CONSTANT_CAPACITY &&
            tail_bytes <= total_bytes &&
            (first + count) * RSX_CONSTANT_ROW_BYTES <= total_bytes - tail_bytes) {
            const u32 row_bytes = count * RSX_CONSTANT_ROW_BYTES;
            memcpy(output->vs_constants,
                (const unsigned char*)rows + first * RSX_CONSTANT_ROW_BYTES, row_bytes);
            if (tail_bytes) memcpy(output->vs_constants + row_bytes, tail, tail_bytes);
            output->vs_plan = *plan;
            output->vs_sparse = 1;
            output->vs_ranged = 1;
            output->vs_first = first;
            output->vs_count = count;
            output->vs_tail_bytes = tail_bytes;
            output->vs_bytes = total_bytes;
            output->declines &= ~RSX_REPLAY_OUTPUT_NO_VS_CONSTANTS;
        }
    }
    backend->bind_vs_constants_sparse(backend->user, rows, first, count,
        tail, tail_bytes, total_bytes, plan);
}
#endif

static inline void rsx_replay_output_depth_bias(rsx_replay_output* output,
    const rsx_draw_backend* backend, float constant, float slope)
{
    if (output) {
        memcpy(&output->depth_constant, &constant, sizeof constant);
        memcpy(&output->depth_slope, &slope, sizeof slope);
        output->declines &= ~RSX_REPLAY_OUTPUT_NO_DEPTH_BIAS;
    }
    backend->set_depth_bias(backend->user, constant, slope);
}

static inline void rsx_replay_output_depth_clamp(rsx_replay_output* output,
    const rsx_draw_backend* backend, int clamp)
{
    if (output) {
        output->depth_clamp = clamp;
        output->declines &= ~RSX_REPLAY_OUTPUT_NO_DEPTH_CLAMP;
    }
    backend->set_depth_clamp(backend->user, clamp);
}

static inline void rsx_replay_output_finish(rsx_replay_output* output,
    const rsx_replay_dynamic* dynamic, const rsx_replay_capture* payload)
{
    output->declines &= ~RSX_REPLAY_OUTPUT_NO_TAIL;
    if (dynamic && dynamic->present == RSX_REPLAY_DYNAMIC_COMPLETE) {
        output->dynamic = *dynamic;
        output->declines &= ~RSX_REPLAY_OUTPUT_NO_DYNAMIC;
    }
    if (payload && payload->valid) {
        output->payload = *payload;
        output->declines &= ~RSX_REPLAY_OUTPUT_NO_PAYLOAD;
    }
    output->slice_valid = output->declines == RSX_REPLAY_OUTPUT_UNVALIDATED;
}
#endif
