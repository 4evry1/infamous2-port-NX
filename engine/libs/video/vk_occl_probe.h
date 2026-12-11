/* (occl) PS3RECOMP_OCCL_PROBE: the bookkeeping of the main-pass occlusion probe.
 *
 * No Vulkan in here (the host test builds this file alone): the schedule (one
 * probed frame every n seconds), the record of the queried draws of that frame,
 * and the statistics and report made from the sample counts the GPU returned.
 * The backend half (query pools, vkCmdBeginQuery around each draw) is
 * vk_occl_probe.inc.
 *
 * A "draw" is one guest draw as the draw engine hands it to the backend. Draws
 * into the shadow map are only counted (the backend tells them by the depth
 * target at guest offset 0x0F2F0000). Every other draw gets a query; the
 * queried draws are sorted into pass classes (target size, colour targets,
 * depth, depth test and write, blend). The "main pass" of the report is the
 * target size that took the most queried draws.
 *
 * Ground truth of the occlusion cull (HZ_OCCL=2 with HZ_OCCL_MARK=1, the last
 * section of this file): job 204 writes a marker (hz_occl.h, "probe marker")
 * before every item the cull tested; the probe reads it at each queried draw,
 * and reports how many of the draws the cull would hide counted samples.
 */
#ifndef VK_OCCL_PROBE_H
#define VK_OCCL_PROBE_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../include/ps3emu/hz_occl.h"

enum {
    OCCL_QUERY_CAP = 8192,       /* queried draws of one frame (the backend's pool size) */
    OCCL_CLASS_CAP = 24,         /* distinct pass classes of one frame */
    OCCL_BUCKET_COUNT = 5,
    OCCL_TOP_ZERO_KEYS = 10,
    OCCL_CLASS_LINES = 12,       /* classes printed, most draws first */
    OCCL_MAX_INTERVAL_SECONDS = 86400
};

/* Index-count buckets: [0,64) [64,256) [256,1024) [1024,4096) [4096,...) */
static const uint32_t occl_bucket_limit[OCCL_BUCKET_COUNT - 1] = { 64u, 256u, 1024u, 4096u };
static const char* const occl_bucket_name[OCCL_BUCKET_COUNT] = { "<64", "64-255", "256-1023", "1024-4095", ">=4096" };

/* A buffer id as the backend names it: kind in the top byte. */
enum { OCCL_ID_NONE = 0, OCCL_ID_PERSISTENT = 1, OCCL_ID_CONTENT = 2, OCCL_ID_UNKNOWN = 3 };
#define OCCL_ID_KIND_SHIFT 56
#define OCCL_ID_CHUNK_SHIFT 32

static inline uint64_t occl_id_persistent(uint32_t chunk, uint32_t offset)
{
    return ((uint64_t)OCCL_ID_PERSISTENT << OCCL_ID_KIND_SHIFT) | ((uint64_t)chunk << OCCL_ID_CHUNK_SHIFT) | offset;
}
static inline uint64_t occl_id_content(uint64_t content_hash)
{
    return ((uint64_t)OCCL_ID_CONTENT << OCCL_ID_KIND_SHIFT) | (content_hash & ((1ull << OCCL_ID_KIND_SHIFT) - 1u));
}
static inline uint64_t occl_id_unknown(uint32_t offset)
{
    return ((uint64_t)OCCL_ID_UNKNOWN << OCCL_ID_KIND_SHIFT) | offset;
}

typedef struct occl_pass_class {
    uint32_t width, height, color_targets;
    uint8_t has_depth, depth_test, depth_write, blend;
} occl_pass_class;

typedef struct occl_draw_key {
    uint64_t vertex_id, index_id;
    uint32_t pipeline, vertex_count, index_count;   /* index_count: the draw's vertex count when it is not indexed */
} occl_draw_key;

typedef struct occl_draw {
    occl_draw_key key;
    uint32_t pass_class;
    uint32_t depth_object;            /* the depth target the draw went into; set only while the marker is read */
    uint8_t tested, verdict, cls;     /* the item was tested by the cull: its HZ_OCCL_V_* verdict and HZ_OCCL_CLS_* word */
} occl_draw;

/* One probed frame (one command-buffer batch). The backend keeps one per frame slot. */
typedef struct occl_frame {
    occl_draw* draws;                 /* made with the first queried draw */
    uint32_t draw_count;
    uint32_t queries_dropped;         /* draws past the query cap or the class cap: not queried */
    occl_pass_class classes[OCCL_CLASS_CAP];
    uint32_t class_count, last_class;
    uint32_t shadow_draws;
    uint32_t shadow_by_bucket[OCCL_BUCKET_COUNT];
    uint32_t frame_number, slot;
    uint64_t armed_ns;
    int armed;
    uint32_t last_marker;             /* the marker value the previous queried draw saw (0 when armed) */
    int truth_active;                 /* a queried draw of this frame read the marker */
} occl_frame;

typedef struct occl_zero_key {
    occl_draw_key key;
    uint32_t pass_class, seen, zero;
} occl_zero_key;

typedef struct occl_bucket_stat { uint32_t draws, zero; } occl_bucket_stat;

typedef struct occl_class_stat {
    occl_pass_class pass;
    uint32_t draws, zero;
} occl_class_stat;

typedef struct occl_summary {
    uint32_t main_width, main_height;
    uint32_t main_draws, main_zero;
    uint32_t main_tested_draws, main_tested_zero;   /* draws whose pass tests depth: the only ones that can be hidden */
    uint64_t main_indices, main_zero_indices;
    uint64_t main_samples_total, main_samples_max;  /* what the GPU counted: a sanity check of the queries themselves */
    occl_bucket_stat main_bucket[OCCL_BUCKET_COUNT];
    uint32_t other_draws, other_zero;               /* queried draws of any other target size */
    occl_class_stat classes[OCCL_CLASS_CAP];
    uint32_t class_count;
    occl_zero_key top[OCCL_TOP_ZERO_KEYS];
    uint32_t top_count;
} occl_summary;

/* ---- setting and schedule ---------------------------------------------------------- */

/* The setting's value: whole seconds, 0 (off) for anything else. */
static inline uint32_t occl_parse_interval_seconds(const char* text)
{
    if (!text || !text[0]) return 0;
    char* end = NULL;
    const long value = strtol(text, &end, 10);
    if (!end || *end || value <= 0) return 0;
    return value > OCCL_MAX_INTERVAL_SECONDS ? (uint32_t)OCCL_MAX_INTERVAL_SECONDS : (uint32_t)value;
}

typedef struct occl_schedule {
    uint64_t interval_ns, base_ns;
    int started, in_flight;
} occl_schedule;

static inline void occl_schedule_init(occl_schedule* s, uint32_t seconds)
{
    memset(s, 0, sizeof *s);
    s->interval_ns = (uint64_t)seconds * 1000000000ull;
}
/* The first call starts the clock: the first probe comes one interval after it. */
static inline int occl_schedule_due(occl_schedule* s, uint64_t now_ns)
{
    if (!s->interval_ns) return 0;
    if (!s->started) { s->started = 1; s->base_ns = now_ns; return 0; }
    return !s->in_flight && now_ns - s->base_ns >= s->interval_ns;
}
static inline void occl_schedule_arm(occl_schedule* s) { s->in_flight = 1; }
/* counted: the frame had draws, so the next probe is one interval away; else it stays due. */
static inline void occl_schedule_finish(occl_schedule* s, uint64_t now_ns, int counted)
{
    s->in_flight = 0;
    if (counted) s->base_ns = now_ns;
}

/* ---- one frame's record ------------------------------------------------------------ */

static inline uint32_t occl_bucket_of(uint32_t index_count)
{
    uint32_t bucket = 0;
    while (bucket < OCCL_BUCKET_COUNT - 1 && index_count >= occl_bucket_limit[bucket]) bucket++;
    return bucket;
}

static inline int occl_frame_arm(occl_frame* f, uint32_t frame_number, uint32_t slot, uint64_t now_ns)
{
    if (f->armed) return 0;
    memset(f, 0, sizeof *f);
    f->frame_number = frame_number; f->slot = slot; f->armed_ns = now_ns;
    f->armed = 1;
    return 1;
}
static inline void occl_frame_release(occl_frame* f)
{
    free(f->draws);
    memset(f, 0, sizeof *f);
}

static inline void occl_frame_note_shadow(occl_frame* f, uint32_t index_count)
{
    f->shadow_draws++;
    f->shadow_by_bucket[occl_bucket_of(index_count)]++;
}

static inline int occl_same_class(const occl_pass_class* a, const occl_pass_class* b)
{
    return a->width == b->width && a->height == b->height && a->color_targets == b->color_targets &&
           a->has_depth == b->has_depth && a->depth_test == b->depth_test &&
           a->depth_write == b->depth_write && a->blend == b->blend;
}

/* The query index of the draw (0, 1, 2 ...: the draw's slot in the pool), or -1 when it
 * is not queried (no room); those draws are counted in queries_dropped. */
static inline int occl_frame_add_draw(occl_frame* f, const occl_pass_class* pass, const occl_draw_key* key)
{
    if (f->draw_count >= OCCL_QUERY_CAP) { f->queries_dropped++; return -1; }
    uint32_t cls = f->last_class;
    if (!f->class_count || !occl_same_class(&f->classes[cls], pass)) {
        for (cls = 0; cls < f->class_count && !occl_same_class(&f->classes[cls], pass); cls++) {}
        if (cls == f->class_count) {
            if (f->class_count >= OCCL_CLASS_CAP) { f->queries_dropped++; return -1; }
            f->classes[f->class_count++] = *pass;
        }
        f->last_class = cls;
    }
    if (!f->draws) {
        f->draws = (occl_draw*)calloc(OCCL_QUERY_CAP, sizeof *f->draws);
        if (!f->draws) { f->queries_dropped++; return -1; }
    }
    f->draws[f->draw_count].key = *key;
    f->draws[f->draw_count].pass_class = cls;
    return (int)f->draw_count++;
}

/* ---- statistics -------------------------------------------------------------------- */

typedef struct occl_group {
    occl_draw_key key;
    uint32_t pass_class, zero;
} occl_group;

static inline int occl_compare_u64(uint64_t a, uint64_t b) { return a < b ? -1 : a > b; }
static inline int occl_group_by_key(const void* pa, const void* pb)
{
    const occl_group* a = (const occl_group*)pa; const occl_group* b = (const occl_group*)pb;
    int c;
    if ((c = occl_compare_u64(a->key.vertex_id, b->key.vertex_id))) return c;
    if ((c = occl_compare_u64(a->key.index_id, b->key.index_id))) return c;
    if ((c = occl_compare_u64(a->key.pipeline, b->key.pipeline))) return c;
    if ((c = occl_compare_u64(a->key.vertex_count, b->key.vertex_count))) return c;
    if ((c = occl_compare_u64(a->key.index_count, b->key.index_count))) return c;
    return occl_compare_u64(a->pass_class, b->pass_class);
}
/* The report's order: most indices first, then most zero-sample draws, then the key. */
static inline int occl_top_order(const void* pa, const void* pb)
{
    const occl_zero_key* a = (const occl_zero_key*)pa; const occl_zero_key* b = (const occl_zero_key*)pb;
    int c;
    if ((c = occl_compare_u64(b->key.index_count, a->key.index_count))) return c;
    if ((c = occl_compare_u64(b->zero, a->zero))) return c;
    if ((c = occl_compare_u64(a->key.vertex_id, b->key.vertex_id))) return c;
    if ((c = occl_compare_u64(a->key.index_id, b->key.index_id))) return c;
    if ((c = occl_compare_u64(a->key.pipeline, b->key.pipeline))) return c;
    return occl_compare_u64(a->pass_class, b->pass_class);
}

/* samples[i]: the sample count of query i (draw_count of them). 0 = summary made, -1 = out of memory. */
static inline int occl_summarize(const occl_frame* f, const uint64_t* samples, occl_summary* out)
{
    memset(out, 0, sizeof *out);
    out->class_count = f->class_count;
    for (uint32_t c = 0; c < f->class_count; c++) out->classes[c].pass = f->classes[c];
    for (uint32_t i = 0; i < f->draw_count; i++) {
        occl_class_stat* cs = &out->classes[f->draws[i].pass_class];
        cs->draws++;
        if (!samples[i]) cs->zero++;
    }
    /* the main size: the target size that took the most queried draws (the larger one on a tie) */
    uint32_t best_draws = 0;
    for (uint32_t c = 0; c < f->class_count; c++) {
        uint32_t draws = 0;
        for (uint32_t d = 0; d < f->class_count; d++)
            if (f->classes[d].width == f->classes[c].width && f->classes[d].height == f->classes[c].height)
                draws += out->classes[d].draws;
        const uint64_t area = (uint64_t)f->classes[c].width * f->classes[c].height;
        const uint64_t best_area = (uint64_t)out->main_width * out->main_height;
        if (draws > best_draws || (draws == best_draws && draws && area > best_area)) {
            best_draws = draws; out->main_width = f->classes[c].width; out->main_height = f->classes[c].height;
        }
    }
    occl_group* groups = f->draw_count ? (occl_group*)malloc((size_t)f->draw_count * sizeof *groups) : NULL;
    if (f->draw_count && !groups) return -1;
    uint32_t group_count = 0;
    for (uint32_t i = 0; i < f->draw_count; i++) {
        const occl_draw* d = &f->draws[i];
        const occl_pass_class* pass = &f->classes[d->pass_class];
        const int zero = samples[i] == 0;
        if (pass->width != out->main_width || pass->height != out->main_height) {
            out->other_draws++; out->other_zero += zero;
            continue;
        }
        out->main_draws++; out->main_zero += zero;
        out->main_indices += d->key.index_count;
        out->main_samples_total += samples[i];
        if (samples[i] > out->main_samples_max) out->main_samples_max = samples[i];
        if (zero) out->main_zero_indices += d->key.index_count;
        if (pass->depth_test) { out->main_tested_draws++; out->main_tested_zero += zero; }
        occl_bucket_stat* b = &out->main_bucket[occl_bucket_of(d->key.index_count)];
        b->draws++; b->zero += zero;
        groups[group_count].key = d->key; groups[group_count].pass_class = d->pass_class;
        groups[group_count].zero = (uint32_t)zero;
        group_count++;
    }
    if (group_count) qsort(groups, group_count, sizeof *groups, occl_group_by_key);
    occl_zero_key* keys = group_count ? (occl_zero_key*)malloc((size_t)group_count * sizeof *keys) : NULL;
    if (group_count && !keys) { free(groups); return -1; }
    uint32_t key_count = 0;
    for (uint32_t i = 0; i < group_count;) {
        uint32_t end = i;
        occl_zero_key entry = { groups[i].key, groups[i].pass_class, 0, 0 };
        for (; end < group_count && !occl_group_by_key(&groups[i], &groups[end]); end++) {
            entry.seen++; entry.zero += groups[end].zero;
        }
        if (entry.zero) keys[key_count++] = entry;
        i = end;
    }
    if (key_count) qsort(keys, key_count, sizeof *keys, occl_top_order);
    out->top_count = key_count < OCCL_TOP_ZERO_KEYS ? key_count : OCCL_TOP_ZERO_KEYS;
    if (out->top_count) memcpy(out->top, keys, (size_t)out->top_count * sizeof *keys);
    free(keys);
    free(groups);
    return 0;
}

/* ---- the report -------------------------------------------------------------------- */

static inline double occl_percent(uint64_t part, uint64_t whole) { return whole ? 100.0 * (double)part / (double)whole : 0.0; }

static inline void occl_format_id(uint64_t id, char* text, size_t size)
{
    const uint32_t kind = (uint32_t)(id >> OCCL_ID_KIND_SHIFT);
    if (kind == OCCL_ID_PERSISTENT)
        snprintf(text, size, "p%u+0x%x", (unsigned)((id >> OCCL_ID_CHUNK_SHIFT) & 0xFFFFu), (unsigned)(id & 0xFFFFFFFFu));
    else if (kind == OCCL_ID_CONTENT)
        snprintf(text, size, "c%012llx", (unsigned long long)(id & ((1ull << OCCL_ID_KIND_SHIFT) - 1u)));
    else if (kind == OCCL_ID_UNKNOWN)
        snprintf(text, size, "u+0x%x", (unsigned)(id & 0xFFFFFFFFu));
    else
        snprintf(text, size, "-");
}

static inline void occl_print(FILE* out, const occl_frame* f, const occl_summary* s, double seconds)
{
    fprintf(out, "[occl] t=%.1fs frame %u slot %u: main-pass draws %u (target %ux%u), zero-sample %u (%.1f%%); "
                 "depth-tested %u, zero-sample %u (%.1f%%); shadow-pass draws %u (not queried); "
                 "other-size draws %u, zero-sample %u; not queried (no room) %u\n",
            seconds, (unsigned)f->frame_number, (unsigned)f->slot, (unsigned)s->main_draws,
            (unsigned)s->main_width, (unsigned)s->main_height, (unsigned)s->main_zero,
            occl_percent(s->main_zero, s->main_draws), (unsigned)s->main_tested_draws, (unsigned)s->main_tested_zero,
            occl_percent(s->main_tested_zero, s->main_tested_draws), (unsigned)f->shadow_draws,
            (unsigned)s->other_draws, (unsigned)s->other_zero, (unsigned)f->queries_dropped);
    const double target_pixels = (double)s->main_width * (double)s->main_height;
    fprintf(out, "[occl]   indices of main-pass draws %llu, in zero-sample draws %llu (%.1f%%); "
                 "samples counted %llu (%.2f per target pixel), largest draw %llu\n",
            (unsigned long long)s->main_indices, (unsigned long long)s->main_zero_indices,
            occl_percent(s->main_zero_indices, s->main_indices), (unsigned long long)s->main_samples_total,
            target_pixels > 0.0 ? (double)s->main_samples_total / target_pixels : 0.0,
            (unsigned long long)s->main_samples_max);
    fprintf(out, "[occl]   main-pass draws by index count (zero-sample/draws):");
    for (uint32_t b = 0; b < OCCL_BUCKET_COUNT; b++)
        fprintf(out, " %s: %u/%u (%.1f%%);", occl_bucket_name[b], (unsigned)s->main_bucket[b].zero,
                (unsigned)s->main_bucket[b].draws, occl_percent(s->main_bucket[b].zero, s->main_bucket[b].draws));
    fprintf(out, "\n[occl]   shadow-pass draws by index count:");
    for (uint32_t b = 0; b < OCCL_BUCKET_COUNT; b++)
        fprintf(out, " %s: %u;", occl_bucket_name[b], (unsigned)f->shadow_by_bucket[b]);
    fprintf(out, "\n");
    int printed[OCCL_CLASS_CAP] = { 0 };
    for (uint32_t line = 0; line < OCCL_CLASS_LINES; line++) {
        int pick = -1;
        for (uint32_t c = 0; c < s->class_count; c++)
            if (!printed[c] && s->classes[c].draws && (pick < 0 || s->classes[c].draws > s->classes[pick].draws)) pick = (int)c;
        if (pick < 0) break;
        printed[pick] = 1;
        const occl_class_stat* cs = &s->classes[pick];
        fprintf(out, "[occl]   pass %ux%u colour=%u depth=%u ztest=%u zwrite=%u blend=%u: draws %u, zero-sample %u (%.1f%%)\n",
                (unsigned)cs->pass.width, (unsigned)cs->pass.height, (unsigned)cs->pass.color_targets,
                (unsigned)cs->pass.has_depth, (unsigned)cs->pass.depth_test, (unsigned)cs->pass.depth_write,
                (unsigned)cs->pass.blend, (unsigned)cs->draws, (unsigned)cs->zero, occl_percent(cs->zero, cs->draws));
    }
    for (uint32_t i = 0; i < s->top_count; i++) {
        const occl_zero_key* k = &s->top[i];
        char vertex_text[32], index_text[32];
        occl_format_id(k->key.vertex_id, vertex_text, sizeof vertex_text);
        occl_format_id(k->key.index_id, index_text, sizeof index_text);
        const occl_pass_class* pass = &f->classes[k->pass_class];
        fprintf(out, "[occl]   zero-sample #%u: indices=%u vertices=%u vb=%s ib=%s pipeline=%u pass=%ux%u/c%u/z%u%u seen=%u zero=%u\n",
                (unsigned)(i + 1), (unsigned)k->key.index_count, (unsigned)k->key.vertex_count, vertex_text, index_text,
                (unsigned)k->key.pipeline, (unsigned)pass->width, (unsigned)pass->height, (unsigned)pass->color_targets,
                (unsigned)pass->depth_test, (unsigned)pass->depth_write, (unsigned)k->seen, (unsigned)k->zero);
    }
}

/* ---- ground truth of the occlusion cull (HZ_OCCL=2, HZ_OCCL_MARK=1) --------------------------- */

/* The cull's verdict for an item is known only to job 204. With HZ_OCCL_MARK it writes one word to
 * method 0x0100 before every tested item (hz_occl.h, HZ_OCCL_MARK_ARG), which stays readable in the
 * engine's register file. A queried draw belongs to a tested item iff the value read at that draw has
 * the magic and differs from the value the previous queried draw of the frame read. The report then
 * says how many of the draws the cull would hide put samples on screen: outside draws must never,
 * occluded draws only when the occluder was drawn after them (the count is draw-order dependent). */
enum {
    OCCL_TRUTH_TOP_OFFENDERS = 10,
    OCCL_TRUTH_VERDICTS = 3,                           /* HZ_OCCL_V_DRAW (kept), HZ_OCCL_V_OCCLUDED, HZ_OCCL_V_OUTSIDE */
    OCCL_TRUTH_CLASS_SLOTS = HZ_OCCL_CLS_COUNT + 1     /* slot 0: class word 0; slot 1 + b: class bit b */
};
#define OCCL_TRUTH_MARKER_METHOD (HZ_OCCL_MARK_HEADER & 0x1FFCu)

static const char* const occl_truth_class_name[OCCL_TRUTH_CLASS_SLOTS] = { "plain", "nobox", "slot10", "slot11", "slot13", "op12" };
static const char* const occl_truth_verdict_name[OCCL_TRUTH_VERDICTS] = { "kept", "occluded", "outside" };

/* The verdict field has a fourth value no writer uses: a word that carries it is not a marker. */
static inline int occl_marker_is_tested(uint32_t marker)
{
    return HZ_OCCL_MARK_IS(marker) && HZ_OCCL_MARK_VERDICT(marker) <= HZ_OCCL_V_OUTSIDE;
}

/* The value in force when the frame was armed counts as the previous draw's: without it, the last
 * marker of the frame before would pass for the first draw's own. */
static inline void occl_frame_seed_marker(occl_frame* f, uint32_t marker)
{
    f->last_marker = marker;
}

/* Query `query` (as occl_frame_add_draw returned it) saw `marker` at its draw, in depth object `depth_object`. */
static inline void occl_frame_note_marker(occl_frame* f, int query, uint32_t marker, uint32_t depth_object)
{
    if (query < 0 || (uint32_t)query >= f->draw_count) return;
    f->truth_active = 1;
    occl_draw* draw = &f->draws[query];
    draw->depth_object = depth_object;
    const int is_new_value = marker != f->last_marker;
    f->last_marker = marker;
    if (!is_new_value || !occl_marker_is_tested(marker)) return;
    draw->tested = 1;
    draw->verdict = (uint8_t)HZ_OCCL_MARK_VERDICT(marker);
    draw->cls = (uint8_t)HZ_OCCL_MARK_CLS(marker);
}

typedef struct occl_truth_counts {
    uint64_t draws[OCCL_TRUTH_VERDICTS];               /* tested draws, by verdict */
    uint64_t with_samples[OCCL_TRUTH_VERDICTS];        /* ... of them, the draws that counted samples */
} occl_truth_counts;

typedef struct occl_truth_sums {
    occl_truth_counts all;
    occl_truth_counts by_class[OCCL_TRUTH_CLASS_SLOTS];   /* a draw whose class word has several bits is under each bit */
    uint64_t untested_same_target;                        /* queried draws that are no tested item's, into the first tested draw's depth target */
} occl_truth_sums;

typedef struct occl_truth_offender {
    occl_draw_key key;
    uint64_t samples;
    uint32_t draw;                                     /* the query index: the last tie-break */
    uint8_t verdict, cls;
} occl_truth_offender;

typedef struct occl_truth {
    occl_truth_sums sums;
    occl_truth_offender top[OCCL_TRUTH_TOP_OFFENDERS]; /* would-hide draws that counted samples, most samples first */
    uint32_t top_count;
} occl_truth;

typedef struct occl_truth_totals {
    occl_truth_sums sums;
    uint32_t probes;
} occl_truth_totals;

/* qsort's convention: negative when `first` is listed before `second`. Most samples first, then outside
 * before occluded, then the larger draw, then the key, then the draw's place in the frame. */
static inline int occl_offender_order(const occl_truth_offender* first, const occl_truth_offender* second)
{
    int c;
    if ((c = occl_compare_u64(second->samples, first->samples))) return c;
    if ((c = occl_compare_u64(second->verdict, first->verdict))) return c;
    if ((c = occl_compare_u64(second->key.index_count, first->key.index_count))) return c;
    if ((c = occl_compare_u64(first->key.vertex_id, second->key.vertex_id))) return c;
    if ((c = occl_compare_u64(first->key.index_id, second->key.index_id))) return c;
    if ((c = occl_compare_u64(first->key.pipeline, second->key.pipeline))) return c;
    if ((c = occl_compare_u64(first->cls, second->cls))) return c;
    return occl_compare_u64(first->draw, second->draw);
}

static inline void occl_truth_offer(occl_truth* t, const occl_truth_offender* candidate)
{
    uint32_t place = t->top_count;
    while (place > 0 && occl_offender_order(candidate, &t->top[place - 1]) < 0) place--;
    if (place >= OCCL_TRUTH_TOP_OFFENDERS) return;
    const uint32_t last = t->top_count < OCCL_TRUTH_TOP_OFFENDERS ? t->top_count : OCCL_TRUTH_TOP_OFFENDERS - 1u;
    for (uint32_t k = last; k > place; k--) t->top[k] = t->top[k - 1u];
    t->top[place] = *candidate;
    if (t->top_count < OCCL_TRUTH_TOP_OFFENDERS) t->top_count++;
}

static inline void occl_truth_count(occl_truth_counts* counts, uint32_t verdict, int counted_samples)
{
    counts->draws[verdict]++;
    if (counted_samples) counts->with_samples[verdict]++;
}

static inline void occl_truth_count_by_class(occl_truth_sums* sums, uint32_t cls, uint32_t verdict, int counted_samples)
{
    if (!cls) { occl_truth_count(&sums->by_class[0], verdict, counted_samples); return; }
    for (uint32_t bit = 0; bit < HZ_OCCL_CLS_COUNT; bit++)
        if ((cls >> bit) & 1u) occl_truth_count(&sums->by_class[1u + bit], verdict, counted_samples);
}

/* samples[i]: the sample count of query i, as for occl_summarize. */
static inline void occl_truth_summarize(const occl_frame* f, const uint64_t* samples, occl_truth* out)
{
    memset(out, 0, sizeof *out);
    uint32_t first_tested = 0;
    while (first_tested < f->draw_count && !f->draws[first_tested].tested) first_tested++;
    for (uint32_t i = 0; i < f->draw_count; i++) {
        const occl_draw* draw = &f->draws[i];
        if (!draw->tested) {
            if (first_tested < f->draw_count && draw->depth_object == f->draws[first_tested].depth_object)
                out->sums.untested_same_target++;
            continue;
        }
        const int counted_samples = samples[i] != 0;
        occl_truth_count(&out->sums.all, draw->verdict, counted_samples);
        occl_truth_count_by_class(&out->sums, draw->cls, draw->verdict, counted_samples);
        if (draw->verdict == HZ_OCCL_V_DRAW || !counted_samples) continue;
        const occl_truth_offender offender = { draw->key, samples[i], i, draw->verdict, draw->cls };
        occl_truth_offer(out, &offender);
    }
}

static inline void occl_truth_counts_add(occl_truth_counts* sum, const occl_truth_counts* part)
{
    for (uint32_t v = 0; v < OCCL_TRUTH_VERDICTS; v++) { sum->draws[v] += part->draws[v]; sum->with_samples[v] += part->with_samples[v]; }
}

static inline void occl_truth_totals_add(occl_truth_totals* totals, const occl_truth* probe)
{
    occl_truth_counts_add(&totals->sums.all, &probe->sums.all);
    for (uint32_t slot = 0; slot < OCCL_TRUTH_CLASS_SLOTS; slot++)
        occl_truth_counts_add(&totals->sums.by_class[slot], &probe->sums.by_class[slot]);
    totals->sums.untested_same_target += probe->sums.untested_same_target;
    totals->probes++;
}

static inline uint64_t occl_truth_tested(const occl_truth_counts* counts)
{
    uint64_t tested = 0;
    for (uint32_t v = 0; v < OCCL_TRUTH_VERDICTS; v++) tested += counts->draws[v];
    return tested;
}

static inline void occl_truth_print_first_use(FILE* out)
{
    fprintf(out, "[occl] cull ground truth: reading HZ_OCCL markers (method 0x%04x)\n", (unsigned)OCCL_TRUTH_MARKER_METHOD);
}

/* scope: "" for one probe, " totals over <n> probes" for the sums. */
static inline void occl_truth_print_counts(FILE* out, const char* scope, const occl_truth_sums* s)
{
    const occl_truth_counts* all = &s->all;
    const uint64_t kept = all->draws[HZ_OCCL_V_DRAW], occluded = all->draws[HZ_OCCL_V_OCCLUDED], outside = all->draws[HZ_OCCL_V_OUTSIDE];
    const uint64_t kept_samples = all->with_samples[HZ_OCCL_V_DRAW], occluded_samples = all->with_samples[HZ_OCCL_V_OCCLUDED];
    fprintf(out, "[occl]   cull ground truth%s: tested draws %llu (kept %llu, would-hide occluded %llu, outside %llu); "
                 "counted samples: kept %llu (%.1f%%), occluded %llu (%.1f%%), outside %llu; "
                 "untested queried draws into the same depth target %llu\n",
            scope, (unsigned long long)occl_truth_tested(all), (unsigned long long)kept, (unsigned long long)occluded,
            (unsigned long long)outside, (unsigned long long)kept_samples, occl_percent(kept_samples, kept),
            (unsigned long long)occluded_samples, occl_percent(occluded_samples, occluded),
            (unsigned long long)all->with_samples[HZ_OCCL_V_OUTSIDE], (unsigned long long)s->untested_same_target);
}

static inline void occl_truth_print_by_class(FILE* out, const char* scope, const occl_truth_sums* s)
{
    fprintf(out, "[occl]   cull ground truth%s by class (occluded with samples / occluded; outside with samples / outside):", scope);
    for (uint32_t slot = 0; slot < OCCL_TRUTH_CLASS_SLOTS; slot++) {
        const occl_truth_counts* c = &s->by_class[slot];
        fprintf(out, "%s %s %llu/%llu %llu/%llu", slot ? ";" : "", occl_truth_class_name[slot],
                (unsigned long long)c->with_samples[HZ_OCCL_V_OCCLUDED], (unsigned long long)c->draws[HZ_OCCL_V_OCCLUDED],
                (unsigned long long)c->with_samples[HZ_OCCL_V_OUTSIDE], (unsigned long long)c->draws[HZ_OCCL_V_OUTSIDE]);
    }
    fprintf(out, "\n");
}

static inline void occl_truth_print(FILE* out, const occl_truth* t)
{
    occl_truth_print_counts(out, "", &t->sums);
    occl_truth_print_by_class(out, "", &t->sums);
    for (uint32_t i = 0; i < t->top_count; i++) {
        const occl_truth_offender* o = &t->top[i];
        char vertex_text[32], index_text[32];
        occl_format_id(o->key.vertex_id, vertex_text, sizeof vertex_text);
        occl_format_id(o->key.index_id, index_text, sizeof index_text);
        fprintf(out, "[occl]   cull ground truth offender #%u: verdict %s class 0x%x indices=%u samples=%llu vb=%s ib=%s pipeline=%u\n",
                (unsigned)(i + 1), occl_truth_verdict_name[o->verdict], (unsigned)o->cls, (unsigned)o->key.index_count,
                (unsigned long long)o->samples, vertex_text, index_text, (unsigned)o->key.pipeline);
    }
}

/* The sums over the run, with every probe after the first: the two numbers gate G3 reads (outside draws
 * with samples must be 0; the occluded rate against the kept rate) follow the counts. */
static inline void occl_truth_print_totals(FILE* out, const occl_truth_totals* t)
{
    if (t->probes < 2) return;
    char scope[48];
    snprintf(scope, sizeof scope, " totals over %u probes", (unsigned)t->probes);
    occl_truth_print_counts(out, scope, &t->sums);
    occl_truth_print_by_class(out, scope, &t->sums);
    const occl_truth_counts* all = &t->sums.all;
    const uint64_t kept = all->draws[HZ_OCCL_V_DRAW], occluded = all->draws[HZ_OCCL_V_OCCLUDED];
    const uint64_t kept_samples = all->with_samples[HZ_OCCL_V_DRAW], occluded_samples = all->with_samples[HZ_OCCL_V_OCCLUDED];
    fprintf(out, "[occl]   cull ground truth G3 over %u probes: outside with samples %llu (must be 0); "
                 "occluded with samples / occluded %llu/%llu (%.1f%%) against kept with samples / kept %llu/%llu (%.1f%%)\n",
            (unsigned)t->probes, (unsigned long long)all->with_samples[HZ_OCCL_V_OUTSIDE], (unsigned long long)occluded_samples,
            (unsigned long long)occluded, occl_percent(occluded_samples, occluded), (unsigned long long)kept_samples,
            (unsigned long long)kept, occl_percent(kept_samples, kept));
}

#endif /* VK_OCCL_PROBE_H */
