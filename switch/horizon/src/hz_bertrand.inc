#include <hz_bertrand.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

int hz_bertrand_enabled;
static atomic_uint site_frame, pending_collision;
static _Thread_local hz_job_time thread_jobs[2];

typedef struct {
    unsigned first_frame, last_frame, calls, cpu_samples, pending_max, worst_target;
    uint64_t wall_ns, cpu_ticks, worst_ns, entries, pending_sum;
    hz_job_time jobs[2];
} site_window;
static _Thread_local site_window windows[HZ_SITE_COUNT];

void hz_bertrand_configure(const char *setting)
{
    hz_bertrand_enabled = setting && !strcmp(setting, "1");
}

void hz_bertrand_frame(void)
{
    if (hz_bertrand_enabled)
        atomic_fetch_add_explicit(&site_frame, 1, memory_order_relaxed);
}

void hz_bertrand_claim(int module)
{
    if (module == 220)
        atomic_fetch_add_explicit(&pending_collision, 1, memory_order_relaxed);
}

void hz_bertrand_job_done(int module, uint64_t run_ns, uint64_t queue_ns, int timed)
{
    if (module != 218 && module != 220) return;
    if (module == 220)
        atomic_fetch_sub_explicit(&pending_collision, 1, memory_order_relaxed);
    hz_job_time *total = &thread_jobs[module == 220];
    ++total->count;
    if (timed) {
        ++total->timed;
        total->run_ns += run_ns;
        total->queue_ns += queue_ns;
    }
}

void hz_bertrand_begin(hz_bertrand_sample *sample)
{
    memcpy(sample->jobs, thread_jobs, sizeof sample->jobs);
    sample->frame = atomic_load_explicit(&site_frame, memory_order_relaxed);
    sample->pending = atomic_load_explicit(&pending_collision, memory_order_relaxed);
    sample->cpu_ticks = site_cpu_ticks();
    sample->wall_ns = site_wall_ns();
}

static void site_report(enum hz_bertrand_site site, const site_window *w)
{
    static const char *names[] = {"32e760", "32e860", "29c2e4-drain"};
    fprintf(stderr, "[bertrand] site=%s frames=%u-%u calls=%u wall_us=%" PRIu64
            " cpu_ticks=%" PRIu64 " cpu_samples=%u max_us=%" PRIu64 " max_target=%08x"
            " j218=%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64
            " j220=%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64
            " pending220_sum=%" PRIu64 " pending220_max=%u entries=%" PRIu64 "\n",
            names[site], w->first_frame, w->last_frame, w->calls, w->wall_ns / 1000,
            w->cpu_ticks, w->cpu_samples, w->worst_ns / 1000, w->worst_target,
            w->jobs[0].count, w->jobs[0].timed, w->jobs[0].run_ns / 1000, w->jobs[0].queue_ns / 1000,
            w->jobs[1].count, w->jobs[1].timed, w->jobs[1].run_ns / 1000, w->jobs[1].queue_ns / 1000,
            w->pending_sum, w->pending_max, w->entries);
}

void hz_bertrand_end(enum hz_bertrand_site site, const hz_bertrand_sample *start,
                     uint32_t target, uint32_t entries)
{
    const uint64_t now = site_wall_ns(), cpu = site_cpu_ticks();
    const uint64_t elapsed = now >= start->wall_ns ? now - start->wall_ns : 0;
    site_window *w = &windows[site];
    enum { FRAMES_PER_WINDOW = 8 };
    if (w->calls && start->frame / FRAMES_PER_WINDOW != w->first_frame / FRAMES_PER_WINDOW) {
        site_report(site,w);
        memset(w,0,sizeof *w);
    }
    if (!w->calls) w->first_frame = start->frame;
    w->last_frame = start->frame;
    ++w->calls;
    w->wall_ns += elapsed;
    if (start->cpu_ticks != UINT64_MAX && cpu != UINT64_MAX && cpu >= start->cpu_ticks) {
        ++w->cpu_samples;
        w->cpu_ticks += cpu - start->cpu_ticks;
    }
    if (elapsed > w->worst_ns) {
        w->worst_ns = elapsed;
        w->worst_target = target;
    }
    w->entries += entries;
    w->pending_sum += start->pending;
    if (start->pending > w->pending_max) w->pending_max = start->pending;
    for (unsigned i=0; i<2; ++i) {
        w->jobs[i].count += thread_jobs[i].count - start->jobs[i].count;
        w->jobs[i].timed += thread_jobs[i].timed - start->jobs[i].timed;
        w->jobs[i].run_ns += thread_jobs[i].run_ns - start->jobs[i].run_ns;
        w->jobs[i].queue_ns += thread_jobs[i].queue_ns - start->jobs[i].queue_ns;
    }
}
