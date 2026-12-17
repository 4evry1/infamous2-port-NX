#include <hz_anim_detail.h>
/* Included beside the existing per-thread job counters and source-frame clock. */
typedef struct {
    unsigned site, target, calls;
    uint64_t ns, jobs, run_ns;
} hz_anim_row;
enum { HZ_ANIM_ROWS = 48, HZ_ANIM_FRAMES = 32 };
static _Thread_local hz_anim_row hz_anim_rows[HZ_ANIM_ROWS], hz_anim_other;
static _Thread_local unsigned hz_anim_used, hz_anim_bucket, hz_anim_first, hz_anim_last;
static _Thread_local hz_anim_root *hz_anim_current;
int hz_anim_detail_enabled;

void hz_anim_configure(const char *setting) {
    hz_anim_detail_enabled = hz_bertrand_enabled && setting && !strcmp(setting, "1");
}
static void hz_anim_print(const hz_anim_row *r) {
    fprintf(stderr, "[anim-call] frames=%u-%u site=%08x target=%08x calls=%u wall_ns=%" PRIu64
            " jobs218=%" PRIu64 " run218_ns=%" PRIu64 "\n",
            hz_anim_first,hz_anim_last,r->site,r->target,r->calls,r->ns,r->jobs,r->run_ns);
}
static hz_anim_span hz_anim_sample(void) {
    return (hz_anim_span){site_wall_ns(),thread_jobs[0].count,thread_jobs[0].run_ns};
}
void hz_anim_enter(hz_anim_root *scope, unsigned caller) {
    scope->previous = hz_anim_current;
    hz_anim_current = NULL;
    if (scope->previous || caller != 0x0032e764u) return;
    unsigned frame = atomic_load_explicit(&site_frame,memory_order_relaxed);
    unsigned bucket = frame / HZ_ANIM_FRAMES;
    if (hz_anim_used && hz_anim_bucket != bucket) {
        for (unsigned i=0; i<hz_anim_used; ++i) hz_anim_print(&hz_anim_rows[i]);
        if (hz_anim_other.calls) hz_anim_print(&hz_anim_other);
        hz_anim_used = 0;
        hz_anim_other = (hz_anim_row){0};
    }
    if (!hz_anim_used) hz_anim_first = frame;
    hz_anim_last = frame;
    hz_anim_bucket = bucket;
    hz_anim_current = scope;
    scope->lifted = 0;
    scope->start = hz_anim_sample();
}
hz_anim_span hz_anim_begin(void) {
    return hz_anim_current ? hz_anim_sample() : (hz_anim_span){0};
}
void hz_anim_end(hz_anim_span start, unsigned site, unsigned target) {
    if (!start.wall || !hz_anim_current) return;
    uint64_t end = site_wall_ns();
    unsigned i=0;
    while (i<hz_anim_used && (hz_anim_rows[i].site!=site || hz_anim_rows[i].target!=target)) ++i;
    hz_anim_row *r;
    if (i == HZ_ANIM_ROWS) {
        r=&hz_anim_other;
    } else {
        r=&hz_anim_rows[i];
        if (i == hz_anim_used) {
            *r=(hz_anim_row){.site=site,.target=target};
            ++hz_anim_used;
        }
    }
    ++r->calls;
    if (end>=start.wall) r->ns += end-start.wall;
    r->jobs += thread_jobs[0].count-start.jobs;
    r->run_ns += thread_jobs[0].run_ns-start.run_ns;
}
void hz_anim_note_lifted(void) { if (hz_anim_current) hz_anim_current->lifted=1; }
void hz_anim_leave(hz_anim_root *scope) {
    if (hz_anim_current == scope)
        hz_anim_end(scope->start,0x00323d8c,scope->lifted);
    hz_anim_current = scope->previous;
}
