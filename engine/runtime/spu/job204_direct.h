#ifndef JOB204_DIRECT_H
#define JOB204_DIRECT_H

#include <stdbool.h>
#include <stdint.h>

struct spu_context;
typedef struct job204_render_product job204_render_product;

typedef struct {
    const job204_render_product* product;
    uint32_t out_ea;
    uint32_t carry_lsa;
    bool main_matches;
    bool destination_matches;
} job204_direct_shadow;

extern _Thread_local job204_direct_shadow* wws_job204_direct_shadow;

/* Keep the input views live through comparison. The calling thread owns the
 * product until its next direct prepare. */
job204_render_product* job204_prepare_direct(const uint8_t* input, const uint8_t* material,
                                             const uint8_t* partition);
bool job204_direct_result_matches(const job204_render_product* product, const uint8_t* result);
void job204_publish_direct(job204_render_product* product, struct spu_context* worker,
                           uint32_t out_ea, uint32_t carry_lsa);

#endif
