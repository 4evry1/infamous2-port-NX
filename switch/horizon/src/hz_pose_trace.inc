#include <hz_pose_trace.h>

/* One graphics producer and one status-thread writer. No file I/O or waiting
 * on the graphics thread. A stopped writer cannot pin a Vulkan resource. */
enum { HZ_POSE_SLOTS=24, HZ_POSE_CAP=96, HZ_POSE_AFTER=6 };
typedef struct {
    uint32_t magic, event, frame, tag, width, height;
    unsigned char gray[HZ_POSE_PIXELS];
} pose_record;
_Static_assert(sizeof(pose_record)==24+HZ_POSE_PIXELS,"pose trace format");
static pose_record pose_slots[HZ_POSE_SLOTS], pose_baseline;
static atomic_uint pose_ready, pose_written;
static atomic_int pose_on;
static atomic_uint_fast64_t pose_press;
static unsigned pose_total, pose_last_saved;

void hz_pose_configure(const char *setting)
{
    atomic_store(&pose_on,hz_jump_enabled && setting && !strcmp(setting,"1"));
}
int hz_pose_enabled(void) { return atomic_load_explicit(&pose_on,memory_order_relaxed); }
uint64_t hz_pose_edge(void) { return atomic_load(&pose_press); }

static void pose_publish(unsigned event)
{
    if (!hz_pose_enabled()) return;
    if (pose_total-atomic_load_explicit(&pose_written,memory_order_acquire)>=HZ_POSE_SLOTS) {
        atomic_store(&pose_on,0);
        fprintf(stderr,"[pose] backlog, stopped at %u\n",pose_total);
        return;
    }
    pose_baseline.event=event;
    pose_slots[pose_total%HZ_POSE_SLOTS]=pose_baseline;
    pose_last_saved=pose_baseline.frame;
    atomic_store_explicit(&pose_ready,++pose_total,memory_order_release);
    if (pose_total==HZ_POSE_CAP) atomic_store(&pose_on,0);
}

void hz_pose_retired(unsigned frame, unsigned tag, uint64_t edge, const unsigned char *rgba)
{
    if (!frame || !hz_pose_enabled() || frame<=pose_baseline.frame) return;
    const unsigned start=(unsigned)(edge>>32), event=(unsigned)edge;
    const int active=event && frame-start<=HZ_POSE_AFTER;
    if (active && pose_baseline.frame && pose_baseline.frame+1==frame && pose_baseline.frame>pose_last_saved)
        pose_publish(event);
    pose_baseline.magic=0x31505a48u; /* HZP1, little endian */
    pose_baseline.frame=frame;
    pose_baseline.tag=tag;
    pose_baseline.width=HZ_POSE_W;
    pose_baseline.height=HZ_POSE_H;
    for (unsigned i=0;i<HZ_POSE_PIXELS;i++,rgba+=4)
        pose_baseline.gray[i]=(unsigned char)((77u*rgba[0]+150u*rgba[1]+29u*rgba[2]+128u)>>8);
    if (active) pose_publish(event);
}

void hz_pose_poll(const char *directory)
{
    static int failed;
    unsigned first=atomic_load_explicit(&pose_written,memory_order_relaxed);
    unsigned end=atomic_load_explicit(&pose_ready,memory_order_acquire);
    if (failed || end==first) return;
    char path[256];
    int n=snprintf(path,sizeof path,"%s/pose-224.bin",directory);
    FILE *file=n>0 && (size_t)n<sizeof path ? fopen(path,first ? "ab":"wb") : NULL;
    int ok=file!=NULL;
    for (unsigned i=first;ok && i<end;i++)
        ok=fwrite(&pose_slots[i%HZ_POSE_SLOTS],sizeof(pose_record),1,file)==1;
    if (file && fclose(file)) ok=0;
    if (!ok) {
        failed=1;
        atomic_store(&pose_on,0);
        fprintf(stderr,"[pose] write failed after %u frames\n",first);
        return;
    }
    fprintf(stderr,"[pose] saved=%u first=%u last=%u\n",end,pose_slots[first%HZ_POSE_SLOTS].frame,
            pose_slots[(end-1)%HZ_POSE_SLOTS].frame);
    atomic_store_explicit(&pose_written,end,memory_order_release);
}
