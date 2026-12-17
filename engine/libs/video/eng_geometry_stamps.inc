/* The RSX thread owns the memo. Guest writers only update the separate
 * geometry page versions. The chain seed is part of the key. */
enum eng_stamp_kind { ENG_STAMP_VERTEX, ENG_STAMP_INDEX, ENG_STAMP_PAIR, ENG_STAMP_DELTA, ENG_STAMP_KINDS };
enum {
    ENG_GEOMETRY_SETS = 16384, ENG_GEOMETRY_MIN_BYTES = 128,
    ENG_GEOMETRY_AUDIT_FRAMES = 8, ENG_GEOMETRY_DIRTY_LIMIT = 4,
    ENG_GEOMETRY_REST_FRAMES = 64, ENG_GEOMETRY_SAMPLE_PERIOD = 64
};

typedef struct {
    const u8* bytes;
    u64 seed, hash, stamp;
    u32 length, audit_frame, rest_frame;
    u8 sentinel[3], armed, dirty_run;
} eng_geometry_span;

typedef struct {
    u64 lookups, clean, would_skip, audits, misses, stale_if_skipped;
    u64 timing_samples, lookup_ns, hash_ns;
} eng_geometry_stats;

static eng_geometry_span* s_geometry_spans;
static eng_geometry_stats s_geometry_stats[ENG_STAMP_KINDS];
static const char* const s_geometry_kind[ENG_STAMP_KINDS] = {"vertex", "index", "pair", "delta-index"};

static inline void eng_geometry_sentinel(const u8* bytes, u32 length, u8 sample[3])
{
    sample[0] = bytes[0];
    sample[1] = bytes[length / 2];
    sample[2] = bytes[length - 1];
}

static eng_geometry_span* eng_geometry_span_slot(const u8* bytes, u32 length, u64 seed)
{
    const u64 key = ((uintptr_t)bytes >> 4) ^ seed ^ ((u64)length << 37);
    const u64 slot = (key * 0x9E3779B97F4A7C15ull) >> (64 - 14);
    return &s_geometry_spans[slot];
}

static __attribute__((noinline)) u64 eng_geometry_hash_stamped(const u8* bytes, u32 length,
                                            u64 seed, enum eng_stamp_kind kind, int mode, u32 frame)
{
    eng_geometry_stats* stats = &s_geometry_stats[kind];
    const int timed = (stats->lookups++ % ENG_GEOMETRY_SAMPLE_PERIOD) == 0;
    const u64 start = timed ? eng_ds_now() : 0;
    eng_geometry_span* slot = eng_geometry_span_slot(bytes, length, seed);
    const int known = slot->bytes == bytes && slot->length == length && slot->seed == seed;
    if (!known) *slot = (eng_geometry_span){.bytes = bytes, .seed = seed, .length = length};

    const int resting = slot->dirty_run >= ENG_GEOMETRY_DIRTY_LIMIT &&
                        frame - slot->rest_frame < ENG_GEOMETRY_REST_FRAMES;
    u64 stamp = 0;
    const int clean = slot->armed && rsx_wt_geometry_query(bytes, length, &stamp) && stamp == slot->stamp;
    int armed = clean;
    int would_skip = 0;
    u8 sentinel[3] = {0};
    stats->clean += clean;
    if (clean) {
        eng_geometry_sentinel(bytes, length, sentinel);
        would_skip = !memcmp(sentinel, slot->sentinel, sizeof sentinel) &&
                     frame - slot->audit_frame < ENG_GEOMETRY_AUDIT_FRAMES;
        stats->would_skip += would_skip;
        stats->audits += !would_skip;
        slot->dirty_run = 0;
    } else if (known && !resting) {
        if (slot->dirty_run >= ENG_GEOMETRY_DIRTY_LIMIT) slot->dirty_run = 0;
        stamp = 0;
        armed = rsx_wt_geometry_arm(bytes, length, &stamp);
        if (armed) eng_geometry_sentinel(bytes, length, sentinel);
        if (!armed || (slot->armed && ++slot->dirty_run == ENG_GEOMETRY_DIRTY_LIMIT)) {
            slot->dirty_run = ENG_GEOMETRY_DIRTY_LIMIT;
            slot->rest_frame = frame;
            armed = 0;
        }
    }

    const u64 lookup_end = timed ? eng_ds_now() : 0;
    if (timed) {
        stats->timing_samples++;
        stats->lookup_ns += lookup_end - start;
    }
    if (would_skip && mode == 1) return slot->hash;

    const u64 hash = eng_hash_span_raw(bytes, length, seed);
    if (timed) stats->hash_ns += eng_ds_now() - lookup_end;
    if (clean && hash != slot->hash) {
        u64 after = 0;
        const int still_clean = rsx_wt_geometry_query(bytes, length, &after) && after == stamp;
        stats->misses += would_skip || still_clean;
        stats->stale_if_skipped += would_skip;
        if (still_clean) rsx_wt_geometry_distrust(bytes, length);
        armed = 0;
    }
    if (!would_skip || !armed) {
        slot->hash = hash;
        slot->stamp = stamp;
        slot->armed = (u8)armed;
        slot->audit_frame = frame;
        memcpy(slot->sentinel, sentinel, sizeof sentinel);
    }
    return hash;
}

static __attribute__((noinline)) u64 eng_geometry_hash_span(const u8* bytes, u64 length,
                                                           u64 seed, enum eng_stamp_kind kind)
{
    const int mode = rsx_wt_vtx_mode();
    if (__builtin_expect(!mode, 1) || length < ENG_GEOMETRY_MIN_BYTES ||
        length > UINT32_MAX || s_guest_reader || s_rr_on > 0)
        return eng_hash_span_raw(bytes, length, seed);
    if (!s_geometry_spans) {
        static int failed;
        if (!failed) {
            s_geometry_spans = calloc(ENG_GEOMETRY_SETS, sizeof *s_geometry_spans);
            failed = !s_geometry_spans;
            if (failed) fprintf(stderr, "[vtx-stamps] span memo allocation failed, using full hashes\n");
        }
        if (failed) return eng_hash_span_raw(bytes, length, seed);
    }
    return eng_geometry_hash_stamped(bytes, (u32)length, seed, kind, mode, g.frames);
}

static __attribute__((noinline)) void eng_hash_track_frame(void)
{
    if (rsx_wt_mode() || rsx_wt_tex_mode()) rsx_wt_frame(g.frames);
    if (!s_geometry_spans) return;

    static u64 next_report;
    static eng_geometry_stats previous[ENG_STAMP_KINDS];
    const u64 now = eng_ds_now();
    if (!next_report) next_report = now + 10000000000ull;
    if (now < next_report) return;
    next_report = now + 10000000000ull;
    const u32 frame = g.frames;
    for (unsigned kind = 0; kind < ENG_STAMP_KINDS; ++kind) {
        const eng_geometry_stats* stats = &s_geometry_stats[kind];
        const eng_geometry_stats* baseline = &previous[kind];
        const u64 samples = stats->timing_samples - baseline->timing_samples;
        const double n = samples ? (double)samples : 1.0;
        fprintf(stderr, "[vtx-stamps] frame %u %s: lookups %llu, clean %llu, would skip %llu, audits %llu, "
                "misses %llu, stale if skipped %llu, timing %llu samples, lookup %.0f ns, hash %.0f ns\n",
                frame, s_geometry_kind[kind], (unsigned long long)(stats->lookups - baseline->lookups),
                (unsigned long long)(stats->clean - baseline->clean),
                (unsigned long long)(stats->would_skip - baseline->would_skip),
                (unsigned long long)(stats->audits - baseline->audits),
                (unsigned long long)(stats->misses - baseline->misses),
                (unsigned long long)(stats->stale_if_skipped - baseline->stale_if_skipped),
                (unsigned long long)samples, (double)(stats->lookup_ns - baseline->lookup_ns) / n,
                (double)(stats->hash_ns - baseline->hash_ns) / n);
        previous[kind] = *stats;
    }
}
