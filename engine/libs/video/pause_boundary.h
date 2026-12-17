#pragma once
#include <stdint.h>
enum { PAUSE_PROBE_MAX=24, PAUSE_PROBE_INTERVAL=30 };
typedef struct {
    unsigned first, last, full, display, handle, size;
    uint64_t shader;
} pause_hit;
typedef struct {
    unsigned epoch, start, used, dropped, enabled;
    pause_hit hits[PAUSE_PROBE_MAX];
} pause_boundary;

static inline int pause_probe_frame(pause_boundary *b, unsigned epoch, unsigned frame)
{
    if (!epoch) return 0;
    if (b->epoch!=epoch) { b->epoch=epoch; b->start=frame; }
    const unsigned age=frame-b->start;
    b->used=b->dropped=0;
    return age==0 || age==PAUSE_PROBE_INTERVAL;
}

static inline void pause_note_surface(pause_boundary *b, unsigned draw, unsigned full, unsigned display,
                                      unsigned handle, uint64_t shader, unsigned size)
{
    if (b->used) {
        pause_hit *last=&b->hits[b->used-1];
        if (last->last+1==draw && last->handle==handle && last->shader==shader &&
            last->full==full && last->display==display && last->size==size) {
            last->last=draw;
            return;
        }
    }
    if (b->used==PAUSE_PROBE_MAX) {
        /* Preserve the first half, roll the last half to include the UI. */
        for (unsigned i=PAUSE_PROBE_MAX/2;i<PAUSE_PROBE_MAX-1;++i) b->hits[i]=b->hits[i+1];
        --b->used;
        ++b->dropped;
    }
    b->hits[b->used++]=(pause_hit){draw,draw,full,display,handle,size,shader};
}
