#ifndef PS3EMU_SHCACHE_PROBE_H
#define PS3EMU_SHCACHE_PROBE_H

/* HZ_SHADOW_CACHE_PROBE: the interface between the shadow-view culler natives (jobs 210 and 208, switch/natives) and the counters that live in
 * engine/libs/video/shcache_probe.inc (compiled into rsx_draw_engine.c). The natives read the guest and local-store bytes and pass copies;
 * the engine side only counts. With the setting unset every entry point costs the load and branch of shprobe_enabled(). */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SHPROBE_STATE_OFF = 0,
    SHPROBE_STATE_ON = 1,
    SHPROBE_STATE_UNREAD = 2
};

enum {
    SHPROBE_JOB_210 = 0,
    SHPROBE_JOB_208 = 1,
    SHPROBE_JOB_KINDS = 2
};

#define SHPROBE_VIEW_OBJECT_FIRST_OFFSET   0x42Cu
#define SHPROBE_VIEW_OBJECT_COUNTER_OFFSET 0x430u
#define SHPROBE_VIEW_OBJECT_MATRIX_OFFSET  0x480u
#define SHPROBE_MATRIX_FLOATS              16u
#define SHPROBE_VIEW_OBJECT_BYTES \
    (SHPROBE_VIEW_OBJECT_MATRIX_OFFSET + SHPROBE_MATRIX_FLOATS * 4u - SHPROBE_VIEW_OBJECT_FIRST_OFFSET)
#define SHPROBE_TRANSFORM_BYTES            64u
#define SHPROBE_INSTANCE_BATCH             32u
#define SHPROBE_HEADER_RANGES              4u
#define SHPROBE_HEADER_IMAGE_BYTES         80u

#define SHPROBE_HASH_SEED                  0xCBF29CE484222325ull
#define SHPROBE_HASH_PRIME                 0x100000001B3ull
#define SHPROBE_HASH_FOLD_SHIFT            29u

extern int g_shprobe_state;
int shprobe_resolve_state(void);

static inline int shprobe_enabled(void)
{
    int state = __atomic_load_n(&g_shprobe_state, __ATOMIC_RELAXED);
    if (__builtin_expect(state == SHPROBE_STATE_OFF, 1)) return 0;
    if (__builtin_expect(state == SHPROBE_STATE_UNREAD, 0)) state = shprobe_resolve_state();
    return state == SHPROBE_STATE_ON;
}

static inline uint64_t shprobe_hash_word(uint64_t hash, uint32_t word)
{
    hash = (hash ^ word) * SHPROBE_HASH_PRIME;
    return hash ^ (hash >> SHPROBE_HASH_FOLD_SHIFT);
}

typedef struct shprobe_job_note {
    uint32_t job_kind;
    uint32_t view_flags;
    uint32_t is_shadow_view;
    uint32_t view_constant;
    uint32_t header_counter;
    uint32_t items_emitted;
    const uint8_t* view_object;   /* SHPROBE_VIEW_OBJECT_BYTES bytes from view + 0x42C read after the walk, or NULL when the guest address is not readable */
} shprobe_job_note;

typedef struct shprobe_header_range {
    uint32_t header_offset;
    uint32_t byte_count;
} shprobe_header_range;

typedef struct shprobe_setup_note {
    uint32_t job_kind;
    uint32_t view_flags;
    uint32_t is_shadow_view;
    uint32_t view_constant;
    uint32_t header_counter;
    uint64_t stream_hash;         /* hash of the root stream (job 210) or the entry list (job 208) as the walk will read it */
    uint32_t stream_bytes;        /* bytes the hash covers; 0 = nothing was hashed */
    uint32_t range_count;
    shprobe_header_range ranges[SHPROBE_HEADER_RANGES];
    uint32_t header_image_bytes;  /* the ranges' bytes, in order */
    uint8_t header_image[SHPROBE_HEADER_IMAGE_BYTES];
    const uint8_t* view_object;   /* SHPROBE_VIEW_OBJECT_BYTES bytes from view + 0x42C read in setup, before the walk, or NULL when the guest address is not readable */
} shprobe_setup_note;

typedef struct shprobe_instance_sample {
    uint32_t instance_address;
    uint32_t transform_address;
    uint8_t transform_big_endian[SHPROBE_TRANSFORM_BYTES];
} shprobe_instance_sample;

void shprobe_note_setup(const shprobe_setup_note* note);
void shprobe_note_job(const shprobe_job_note* note);
int shprobe_view_is_far(uint32_t view_constant);
int shprobe_claim_far_header_log(uint32_t view_constant);
void shprobe_note_instances(uint32_t view_constant, const shprobe_instance_sample* samples, uint32_t sample_count,
                            uint32_t unreadable_count);

#ifdef __cplusplus
}
#endif

#endif
