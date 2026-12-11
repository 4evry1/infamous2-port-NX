#ifndef JOB204_CAPTURE_H
#define JOB204_CAPTURE_H

#include <stdint.h>

#if defined(__SWITCH__)
struct spu_context;

extern unsigned job204_capture_inflight;

static inline int job204_capture_may_be_active(void)
{
    return __builtin_expect(__atomic_load_n(&job204_capture_inflight, __ATOMIC_RELAXED) != 0, 0);
}

void job204_capture_start(void);
int job204_capture_begin(struct spu_context* ctx, uint32_t manager, uint32_t slot, uint32_t index,
                         uint32_t descriptor, uint32_t descriptor_size, uint32_t output_ea);
void job204_capture_cursor(struct spu_context* ctx);
void job204_capture_queue(struct spu_context* ctx);
void job204_capture_partition(struct spu_context* ctx);
void job204_capture_ranges(struct spu_context* ctx);
void job204_capture_command(struct spu_context* ctx, uint32_t command);
void job204_capture_end(struct spu_context* ctx, int returned);

typedef struct {
    uint32_t output_ea;
    unsigned puts;
    int native_empty;
    int unexpected_write;
} job204_empty_shadow;

extern _Thread_local job204_empty_shadow* wws_job204_shadow;
void job204_empty_shadow_command(struct spu_context* ctx, uint32_t command);
#endif

#endif
