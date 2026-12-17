#include <hz_pose_link.h>
#include <stdlib.h>

/* Diagnostic only. One event can span several updates. A full pair of
 * adjacent 3x4 matrices must match, even if copied to another guest address.
 * Try once on collisions. Dropping a sample is preferable to delaying a job. */
enum { LINK_PAIR=96, LINK_BUCKETS=2048, LINK_SCAN=256, LINK_DRAWS=1024, LINK_JOBS=16 };
typedef struct {
    unsigned event, generation, frame, job, ea;
    uint64_t time;
} pose_origin;
typedef struct {
    atomic_uint busy, key;
    pose_origin origin;
    uint8_t pair[LINK_PAIR];
} pose_pair;
typedef struct {
    atomic_uint busy;
    pose_origin origin;
    uint64_t seq, time;
} pose_publication;
static pose_pair link_pairs[LINK_BUCKETS];
static pose_publication link_draws[LINK_DRAWS];
static _Thread_local pose_origin link_job;
static _Thread_local unsigned link_samples;
static atomic_uint link_generation;
static unsigned link_drawn[LINK_JOBS]; /* graphics thread only */
int hz_link_enabled;

static void link_configure(void)
{
    const char *opt=getenv("HZ_POSE_LINK");
    hz_link_enabled=hz_flow_enabled && opt && !strcmp(opt,"1");
}
unsigned hz_link_owner(void)
{
    const unsigned event=atomic_load(&flow_watch);
    if (!event) return 0;
    const unsigned owner=atomic_load(&flow_owner);
    for (hz_flow_scope *s=flow_current;s && s->event==event;s=s->parent)
        if (owner && owner==s->object) return event;
    return 0;
}
void hz_link_begin(unsigned event,unsigned index)
{
    link_job=(pose_origin){0};
    if (!event || event!=atomic_load(&flow_watch)) return;
    link_samples=0;
    link_job=(pose_origin){event,atomic_fetch_add(&link_generation,1)+1,
        (unsigned)(hz_input_stamp()>>32),index,0,hz_input_now_ns()};
}
static unsigned link_key(const uint8_t *p)
{
    uint32_t first,last;
    memcpy(&first,p+12,4); memcpy(&last,p+LINK_PAIR-4,4);
    return (first*2654435761u) ^ (last*2246822519u);
}
static int link_take(atomic_uint *flag)
{
    unsigned free=0;
    return atomic_compare_exchange_strong_explicit(flag,&free,1,memory_order_acquire,memory_order_relaxed);
}
void hz_link_put(uint32_t ea,const uint8_t *bytes,unsigned size)
{
    if (!link_job.event || size<LINK_PAIR || size>16384 || !bytes ||
        link_job.event!=atomic_load(&flow_watch)) return;
    for (unsigned off=0;off<=size-LINK_PAIR && link_samples<LINK_SCAN;off+=16) {
        unsigned key=link_key(bytes+off);
        if (!key || !memcmp(bytes+off,bytes+off+48,48)) continue;
        pose_pair *p=&link_pairs[(key>>16)%LINK_BUCKETS];
        if (!link_take(&p->busy)) continue;
        p->origin=link_job; p->origin.ea=ea+off;
        memcpy(p->pair,bytes+off,LINK_PAIR);
        atomic_store_explicit(&p->key,key,memory_order_relaxed);
        atomic_store_explicit(&p->busy,0,memory_order_release);
        ++link_samples;
    }
}
void hz_link_end(void)
{
    if (!link_job.event) return;
    const pose_origin j=link_job;
    link_job.event=0;
    if (j.event==atomic_load(&flow_watch))
        fprintf(stderr,"[pose-job] e=%u gen=%u f=%u index=%u begin=%llu end=%llu pairs=%u\n",
            j.event,j.generation,j.frame,j.job,(unsigned long long)j.time,
            (unsigned long long)hz_input_now_ns(),link_samples);
}
int hz_link_palette(uint64_t seq,const uint8_t *bytes,unsigned joints)
{
    const unsigned event=atomic_load_explicit(&flow_watch,memory_order_acquire);
    if (!event || !seq || !bytes || joints<2 || joints>256) return 0;
    for (unsigned i=0;i<joints-1;i++) {
        const uint8_t *pair=bytes+i*48;
        unsigned key=link_key(pair);
        pose_pair *p=&link_pairs[(key>>16)%LINK_BUCKETS];
        if (!key || atomic_load_explicit(&p->key,memory_order_relaxed)!=key || !link_take(&p->busy)) continue;
        const pose_origin origin=p->origin;
        const int match=origin.event==event && !memcmp(pair,p->pair,LINK_PAIR);
        atomic_store_explicit(&p->busy,0,memory_order_release);
        if (!match) continue;
        pose_publication *q=&link_draws[seq%LINK_DRAWS];
        if (!link_take(&q->busy)) return 0;
        q->origin=origin; q->seq=seq; q->time=hz_input_now_ns();
        atomic_store_explicit(&q->busy,0,memory_order_release);
        return 1;
    }
    return 0;
}
int hz_link_draw(uint64_t seq,unsigned draw)
{
    const unsigned event=atomic_load(&flow_watch);
    if (!event || !seq) return 0;
    pose_publication *q=&link_draws[seq%LINK_DRAWS];
    if (!link_take(&q->busy)) return 0;
    const pose_origin j=q->origin;
    const uint64_t published=q->time;
    const int match=q->seq==seq && j.event==event;
    atomic_store_explicit(&q->busy,0,memory_order_release);
    unsigned *seen=&link_drawn[j.generation%LINK_JOBS];
    if (!match || *seen==j.generation || event!=atomic_load(&flow_watch)) return 0;
    *seen=j.generation;
    fprintf(stderr,"[pose-draw] e=%u gen=%u job_frame=%u ea=%08x seq=%llu published=%llu last_flip=%u draw=%u mono=%llu\n",
        event,j.generation,j.frame,j.ea,(unsigned long long)seq,(unsigned long long)published,
        (unsigned)(hz_input_stamp()>>32),draw,(unsigned long long)hz_input_now_ns());
    return 1;
}
