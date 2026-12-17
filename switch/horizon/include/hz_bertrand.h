#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum hz_bertrand_site { HZ_ANIMATION, HZ_COLLISION, HZ_COLLISION_DRAIN, HZ_SITE_COUNT };
typedef struct { uint64_t count, run_ns, queue_ns, timed; } hz_job_time;
typedef struct {
    uint64_t wall_ns, cpu_ticks;
    hz_job_time jobs[2];
    unsigned frame, pending;
} hz_bertrand_sample;
extern int hz_bertrand_enabled; /* Set before the guest thread starts. */
void hz_bertrand_configure(const char *setting);
void hz_bertrand_frame(void);
void hz_bertrand_begin(hz_bertrand_sample *sample);
void hz_bertrand_end(enum hz_bertrand_site site, const hz_bertrand_sample *sample,
                     uint32_t target, uint32_t entries);
void hz_bertrand_claim(int module);
void hz_bertrand_job_done(int module, uint64_t run_ns, uint64_t queue_ns, int timed);
#ifdef __cplusplus
}
#endif
