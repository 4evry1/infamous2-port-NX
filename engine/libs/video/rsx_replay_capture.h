#ifndef RSX_REPLAY_CAPTURE_H
#define RSX_REPLAY_CAPTURE_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define RSX_REPLAY_CAPTURE_BYTES 65536u

typedef struct rsx_replay_capture {
    uint64_t captured, declined, equal_payloads, changed_payloads;
    uint32_t topology, vertex_count, stride, index_count;
    size_t vertex_bytes, index_bytes;
    int valid;
    unsigned char vertices[RSX_REPLAY_CAPTURE_BYTES];
    unsigned char indices[RSX_REPLAY_CAPTURE_BYTES];
} rsx_replay_capture;

static inline void rsx_replay_capture_decline(rsx_replay_capture* capture)
{
    capture->declined++;
    capture->valid = 0;
}

/* Payload equality is diagnostic only: it does not validate draw state or resource lives. */
static inline void rsx_replay_capture_draw(rsx_replay_capture* capture,
    uint32_t topology, const void* vertices, uint32_t vertex_count,
    uint32_t stride, const uint32_t* indices, uint32_t index_count)
{
    if (!stride || vertex_count > RSX_REPLAY_CAPTURE_BYTES / stride ||
        index_count > RSX_REPLAY_CAPTURE_BYTES / sizeof(uint32_t) ||
        (vertex_count && !vertices) || (index_count && !indices)) {
        rsx_replay_capture_decline(capture);
        return;
    }
    const size_t vertex_bytes = (size_t)vertex_count * stride;
    const size_t index_bytes = (size_t)index_count * sizeof(uint32_t);
    if (capture->valid) {
        const int equal = capture->topology == topology &&
            capture->vertex_count == vertex_count && capture->stride == stride &&
            capture->index_count == index_count &&
            (!vertex_bytes || !memcmp(capture->vertices, vertices, vertex_bytes)) &&
            (!index_bytes || !memcmp(capture->indices, indices, index_bytes));
        if (equal) capture->equal_payloads++;
        else capture->changed_payloads++;
    }
    if (vertex_bytes) memcpy(capture->vertices, vertices, vertex_bytes);
    if (index_bytes) memcpy(capture->indices, indices, index_bytes);
    capture->topology = topology;
    capture->vertex_count = vertex_count;
    capture->stride = stride;
    capture->index_count = index_count;
    capture->vertex_bytes = vertex_bytes;
    capture->index_bytes = index_bytes;
    capture->valid = 1;
    capture->captured++;
}
#endif
