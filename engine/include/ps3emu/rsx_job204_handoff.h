#ifndef PS3EMU_RSX_JOB204_HANDOFF_H
#define PS3EMU_RSX_JOB204_HANDOFF_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    RSX_JOB204_BLOCK_BYTES = 4096,
    RSX_JOB204_MAX_BLOCKS = 8,
    RSX_JOB204_TRACE_COUNT = 64,
};

typedef struct {
    uint32_t ea;
    uint32_t used;
    const void* bytes;
} rsx_job204_block;

typedef struct {
    uint32_t io, word;
} rsx_job204_trace;

typedef struct {
    uint32_t steps;
    uint32_t method_bytes;
    uint32_t last_ring_offset;
    rsx_job204_trace trace[RSX_JOB204_TRACE_COUNT];
} rsx_job204_replay;

typedef const void* (*rsx_job204_mirror)(void* memory, uint32_t io, uint32_t ea, uint32_t bytes);
typedef void (*rsx_job204_burst)(uint32_t method, int increment, const uint32_t* be_words, uint32_t count);

bool rsx_job204_enabled(void);
bool rsx_job204_register(const rsx_job204_block* blocks, uint32_t count, uint32_t io_delta);
/* Called before the game's job 204 drain publishes the FIFO CALL word. */
void rsx_job204_bind_call(uint32_t caller_ea, uint32_t first_block_ea, uint32_t target_io);
/* False leaves the FIFO and renderer unchanged, including in shadow mode. */
bool rsx_job204_call(uint32_t caller_ea, uint32_t io, uint32_t ea, uint32_t put, uint32_t budget,
                    rsx_job204_mirror mirror, void* memory, rsx_job204_burst burst,
                    rsx_job204_replay* replay);
void rsx_job204_report(uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif
