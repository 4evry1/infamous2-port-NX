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

enum { JOB204_HEADER_BYTES = 16 };

static inline uint32_t job204_header_word(const uint8_t* p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* The direct builder's first rejection test needs only these two quads.
 * The scheduler passes the same snapshots on to the full builder. */
static inline bool job204_direct_shape(const uint8_t* material, const uint8_t* partition)
{
    const uint32_t type = job204_header_word(material + 4);
    const uint32_t bucket = job204_header_word(material) & 0xFFu;
    const uint32_t parts = job204_header_word(partition);
    const uint32_t part = job204_header_word(partition + 4);
    return (type == 0 || type == 2) && bucket <= (512 - 0x12) / 2 &&
           !job204_header_word(partition + 12) &&
           (material[0x0A] || (parts && parts <= 64 && part < parts));
}

/* Keep the input views live through comparison. The calling thread owns the
 * product until its next direct prepare. */
job204_render_product* job204_prepare_direct(const uint8_t* input, const uint8_t* material,
                                             const uint8_t* partition);
bool job204_direct_result_matches(const job204_render_product* product, const uint8_t* result);
void job204_publish_direct(job204_render_product* product, struct spu_context* worker,
                           uint32_t out_ea, uint32_t carry_lsa);

#endif
