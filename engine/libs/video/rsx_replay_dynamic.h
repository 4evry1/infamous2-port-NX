#ifndef RSX_REPLAY_DYNAMIC_H
#define RSX_REPLAY_DYNAMIC_H
#include "rsx_draw_engine.h"
#include <string.h>

enum { RSX_REPLAY_VIEWPORT = 1, RSX_REPLAY_SCISSOR = 2,
       RSX_REPLAY_STENCIL = 4, RSX_REPLAY_DYNAMIC_COMPLETE = 7 };
typedef struct rsx_replay_dynamic {
    float viewport[4];
    u32 scissor[4];
    u32 stencil;
    unsigned present;
} rsx_replay_dynamic;

static inline int rsx_replay_dynamic_equal(const rsx_replay_dynamic* left,
    const rsx_replay_dynamic* right)
{
    return left && right && left->present == RSX_REPLAY_DYNAMIC_COMPLETE &&
        right->present == RSX_REPLAY_DYNAMIC_COMPLETE &&
        !memcmp(left->viewport, right->viewport, sizeof left->viewport) &&
        !memcmp(left->scissor, right->scissor, sizeof left->scissor) &&
        left->stencil == right->stencil;
}

static inline void rsx_replay_dynamic_viewport(rsx_replay_dynamic* output,
    const rsx_draw_backend* backend, float x, float y, float width, float height)
{
    if (output) {
        const float values[4] = {x, y, width, height};
        memcpy(output->viewport, values, sizeof values);
        output->present |= RSX_REPLAY_VIEWPORT;
    }
    backend->set_viewport(backend->user, x, y, width, height);
}

static inline void rsx_replay_dynamic_scissor(rsx_replay_dynamic* output,
    const rsx_draw_backend* backend, u32 x, u32 y, u32 width, u32 height)
{
    if (output) {
        const u32 values[4] = {x, y, width, height};
        memcpy(output->scissor, values, sizeof values);
        output->present |= RSX_REPLAY_SCISSOR;
    }
    backend->set_scissor(backend->user, x, y, width, height);
}

static inline void rsx_replay_dynamic_stencil(rsx_replay_dynamic* output,
    const rsx_draw_backend* backend, u32 reference)
{
    if (output) {
        output->stencil = reference;
        output->present |= RSX_REPLAY_STENCIL;
    }
    backend->set_stencil_ref(backend->user, reference);
}
#endif
