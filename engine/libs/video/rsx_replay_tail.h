#ifndef RSX_REPLAY_TAIL_H
#define RSX_REPLAY_TAIL_H
#include "rsx_draw_engine.h"
#include "rsx_replay_file.h"

static inline void rsx_replay_tail_capture(rsx_replay_capture* capture,
    rsx_topology topology, const void* vertices, u32 uploaded, u32 stride,
    const u32* indices, u32 count, int indexed, u32 vbuf, u32 ibuf)
{
    if (ibuf || (vbuf && indexed))
        rsx_replay_capture_decline(capture);
    else
        rsx_replay_capture_draw(capture, (uint32_t)topology, vertices,
            uploaded, stride, indices, indexed ? count : 0);
    rsx_replay_file_capture(capture);
}

static inline void rsx_replay_tail_submit(const rsx_draw_backend* backend,
    rsx_topology topology, const void* vertices, u32 uploaded, u32 stride,
    const u32* indices, u32 count, int indexed, u32 vbuf, u32 ibuf)
{
    if (ibuf && !vbuf)
        backend->draw_vertices_ib(backend->user, topology, vertices, uploaded, stride, ibuf, count);
    else if (ibuf)
        backend->draw_vbuf_ib(backend->user, topology, vbuf, uploaded, stride,
            ibuf, count);
    else if (vbuf && indexed)
        backend->draw_vbuf(backend->user, topology, vbuf, uploaded, stride,
            indices, count);
    else
        backend->draw(backend->user, topology, vertices, uploaded, stride,
            indices, indexed ? count : 0);
}
#endif
