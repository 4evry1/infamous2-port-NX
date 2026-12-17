#ifndef EDGE223_TRACE_H
#define EDGE223_TRACE_H

/* Per-worker, elapsed monotonic time. The 0x5740 driver covers one segment,
 * including its native calls, publication, lifted code and any preemption.
 * Snapshot time is part of skin time. Wire bytes describe the logical item,
 * not traffic after resident reuse. */
enum { EDGE241_GROUP = 32, EDGE241_WINDOW = 2048 };
enum { EDGE241_SKIN, EDGE241_XF, EDGE241_CULL, EDGE241_DEC, EDGE241_ENC, EDGE241_IDX, EDGE241_KERNELS };
typedef unsigned long long Edge241U64;
typedef struct {
    Edge241U64 start, selected_at, elapsed, maximum, kernel[EDGE241_KERNELS], snapshot, publication;
    Edge241U64 mesh, fill, stage, restore, wire;
    unsigned segments, samples, published, lazy, retry;
} Edge241Window;
typedef struct {
    Edge241Window window;
    unsigned id, random, choice;
    int sampling;
} Edge241Worker;

static int g_edge241_enabled;
static _Thread_local Edge241Worker t_edge241;

static inline unsigned edge241_id(void)
{
    static unsigned threads;
    if (!t_edge241.id) t_edge241.id = __atomic_add_fetch(&threads, 1, __ATOMIC_RELAXED);
    return t_edge241.id;
}

static inline Edge241U64 edge241_timer(void)
{
    return unlikely(t_edge241.sampling) ? em_clock_ns() : 0;
}

/* Jitter within each group so a repeating mesh order cannot always select the
 * same phase. Start each native call afresh, including after a displaced job. */
static inline void edge241_begin(void)
{
    Edge241Worker *w = &t_edge241;
    Edge241Window *s = &w->window;
    if (w->sampling) *s = (Edge241Window){0};  /* prior sample never returned */
    if (!s->segments) {
        s->start = em_clock_ns();
        if (!w->random) w->random = edge241_id();
    }
    const unsigned phase = s->segments % EDGE241_GROUP;
    if (!phase) {
        w->random = w->random * 1664525u + 1013904223u;
        w->choice = (unsigned)(((uint64_t)w->random * EDGE241_GROUP) >> 32);
    }
    w->sampling = phase == w->choice;
    if (w->sampling) s->selected_at = em_clock_ns();
}

static NOINL void edge241_report(Edge241Window *s)
{
    fprintf(stderr, "[edge241] id=%u start_ns=%llu tick_ns=%llu segments=%u samples=%u"
            " segment_ns=%llu max_ns=%llu dec_ns=%llu skin_ns=%llu idx_ns=%llu enc_ns=%llu xf_ns=%llu cull_ns=%llu"
            " snap_ns=%llu pub_ns=%llu mesh_B=%llu fill_B=%llu stage_B=%llu restore_B=%llu wire_B=%llu"
            " pub=%u lazy=%u retry=%u\n",
            edge241_id(), s->start, (Edge241U64)em_clock_ns(), s->segments, s->samples,
            s->elapsed, s->maximum, s->kernel[EDGE241_DEC], s->kernel[EDGE241_SKIN], s->kernel[EDGE241_IDX],
            s->kernel[EDGE241_ENC], s->kernel[EDGE241_XF], s->kernel[EDGE241_CULL], s->snapshot, s->publication,
            s->mesh, s->fill, s->stage, s->restore, s->wire, s->published, s->lazy, s->retry);
    *s = (Edge241Window){0};
}

static inline void edge241_end(void)
{
    Edge241Window *s = &t_edge241.window;
    if (t_edge241.sampling) {
        const Edge241U64 elapsed = em_clock_ns() - s->selected_at;
        t_edge241.sampling = 0;
        s->samples++;
        s->elapsed += elapsed;
        if (elapsed > s->maximum) s->maximum = elapsed;
    }
    if (++s->segments == EDGE241_WINDOW) edge241_report(s);
}
#endif
