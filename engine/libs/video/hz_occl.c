#include "ps3emu/hz_occl.h"

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    LIST_TABLE_ENTRIES = 1024,
    LIST_BLOCK_SHIFT = 12,
    PAIRING_MAX_AGE_FRAMES = 2,
    PERMISSION_ENTRIES = 256,
    PERMISSION_CLEAN_LISTS = 64,
    PROJECTION_SET_ENTRIES = 8,
    LAST_SNAPSHOT_ENTRIES = 8,
    SNAPSHOT_RING_ENTRIES = 3,
    GRID_POOL_SLOTS = 32,
    GRID_LEVELS = 4,
    GRID_QUARANTINE_FRAMES = 8,
    GRID_TOTAL_CELLS = 160 * 90 + 80 * 45 + 40 * 23 + 20 * 12,
    MINIMUM_COVERAGE_PERMILLE = 250,
    NEWEST_READ_ATTEMPTS = 4,
    MONITOR_RING_ENTRIES = 2048,
    MONITOR_CHECK_LIMIT_CULL = 512,
    MONITOR_SAMPLE_PERIOD_CULL = 4,
    MONITOR_STALE_FRAMES = 8,
    MONITOR_CHECK_LIMIT_MEASURE = MONITOR_RING_ENTRIES,
    BREAKER_WINDOW_MS = 10000,
    BREAKER_OPEN_MS = 60000,
    BREAKER_MINIMUM_CHECKED_BOXES = 200,
    BREAKER_LATE_PER_THOUSAND_LIMIT = 5,
    REPORT_PERIOD_MS = 10000,
    REPORT_BUFFER_BYTES = 4096,
    CLASS_COUNTER_SLOTS = 1 + HZ_OCCL_CLS_COUNT,
    CLASS_MASK = (1 << HZ_OCCL_CLS_COUNT) - 1,
    BOX_CORNERS = 8,
    MAX_RECT_CELLS_PER_AXIS = 4,
    DEPTH_FUNC_LESS = 0x0201,
    DEPTH_FUNC_LEQUAL = 0x0203,
    STENCIL_OP_KEEP = 0x1E00,
    SPU_ONLY_EXPONENT_FLOOR = 0x7F800000,
    SPU_ONLY_MAGNITUDE_MASK = 0x7FFFFFFF,
    DEFAULT_GUARD_CELLS = 2,
    MAX_GUARD_CELLS = 4,
    DEFAULT_MAX_AGE_FRAMES = 3,
    MAX_MAX_AGE_FRAMES = 8
};

enum {
    SETTINGS_UNREAD = 0,
    SETTINGS_READING = 1,
    SETTINGS_READY = 2,
    SETTINGS_WAIT_SPIN_LIMIT = 1 << 26
};

enum {
    SNAPSHOT_FREE = 0,
    SNAPSHOT_WRITING = 1,
    SNAPSHOT_ACCEPTED = 2,
    SNAPSHOT_READY = 3,
    SNAPSHOT_DROPPED = 4
};

enum {
    GRID_FREE = 0,
    GRID_BUILDING = 1,
    GRID_READY = 2
};

enum {
    MONITOR_EMPTY = 0,
    MONITOR_WRITING = 1,
    MONITOR_FULL = 2,
    MONITOR_READING = 3
};

enum {
    DRAWN_NOT = 0,
    DRAWN_NEAR_PLANE,
    DRAWN_TOO_BIG,
    DRAWN_MARGIN,
    DRAWN_BAD_BOX,
    DRAWN_SPU_FLOAT
};

enum {
    CALL_CLEAN = 0,
    CALL_BAD_NO_SNAPSHOT,
    CALL_BAD_ZETA_ZERO,
    CALL_BAD_DEPTH_TEST,
    CALL_BAD_DEPTH_FUNC,
    CALL_BAD_VIEWPORT_SCALE,
    CALL_BAD_STENCIL,
    CALL_BAD_ZETA,
    CALL_BAD_VIEWPORT,
    CALL_REASON_COUNT
};

static const double FIXED_PAD_UNITS = 0.25;
static const double NEAR_PLANE_MINIMUM_W = 0.1;
static const double OCCLUDER_W_RATIO_MARGIN = 1.02;
static const double OCCLUDER_W_ABSOLUTE_MARGIN = 0.05;
static const double DEFAULT_PAD_FRACTION = 0.10;
static const double UNPROJECT_MINIMUM_W = 1e-300;
static const double DEPTH_STEP_RATIO = 1.5;

typedef atomic_uint_fast64_t counter_t;

typedef struct {
    int mode;
    int guard_cells;
    int max_age_frames;
    double pad_fraction;
    uint32_t allowed_classes;
    int frustum_verdicts;
    int mark_enabled;
    int invalid_mode_text;
    char mode_text[16];
} settings_t;

typedef struct {
    counter_t snapshots_delivered, dropped_no_view, dropped_ambiguous, dropped_size, dropped_second, dropped_aborted;
    counter_t lag_frames_sum;
    counter_t grids_built, grids_pool_full, grids_lock_busy, grids_not_builder, grid_coverage_permille_sum;
    counter_t lists_noted, lists_busy, lists_relative, lists_paired, unpaired_calls, stale_stamps;
    counter_t permitted_pairs, permission_lost;
    counter_t call_reason[CALL_REASON_COUNT];
    counter_t permission_created, permission_evicted, permission_evicted_permitted;
    atomic_uint last_bad_depth_func, last_bad_s_fail, last_bad_s_zfail, last_bad_two_sided;
    counter_t jobs_ticket, jobs_not_permitted, jobs_other_view, jobs_relative, jobs_too_old, jobs_coverage,
        jobs_not_modelled, jobs_breaker;
    counter_t items_tested, items_occluded, items_outside;
    counter_t drawn_near_plane, drawn_too_big, drawn_margin, drawn_bad_box, drawn_spu_float;
    counter_t class_tested[CLASS_COUNTER_SLOTS], class_occluded[CLASS_COUNTER_SLOTS], class_outside[CLASS_COUNTER_SLOTS];
    counter_t monitor_boxes, monitor_late_visible, monitor_dropped, breaker_trips;
} counters_t;

typedef struct {
    atomic_int busy;
    int valid;
    uint32_t block0_ea;
    uint32_t noted_frame;
    uint8_t first16[16];
    hz_occl_view view;
} list_entry;

typedef struct {
    atomic_uint clean_count;
    atomic_uint view0, bucket;
    int in_use;
} permission_entry;

typedef struct {
    int in_use;
    int ambiguous;
    uint32_t zeta, zeta_w, zeta_h;
    uint32_t view0, view1;
    uint32_t relative;
    uint32_t vp_be[16];
    uint32_t origin_be[3];
    uint32_t scale_bits[3], offset_bits[3];
} projection_entry;

typedef struct {
    int in_use;
    uint32_t view0, zeta;
    uint32_t scale_bits[3], offset_bits[3];
} last_snapshot_entry;

typedef struct {
    atomic_uint state;
    atomic_uint serial;
    uint32_t zeta, width, height, grid_w, grid_h;
    uint32_t view0, view1;
    uint32_t relative;
    uint32_t vp_be[16];
    uint32_t origin_be[3];
    uint32_t scale_bits[3], offset_bits[3];
    uint32_t frame_accepted;
    float cells[HZ_OCCL_CELLS_MAX];
} snapshot_entry;

typedef struct {
    atomic_uint sequence;
    atomic_uint serial, view0, frame_accepted;
} newest_snapshot_cell;

typedef struct {
    uint32_t serial, view0, frame_accepted;
} newest_snapshot;

typedef struct {
    double scale[3];
    double offset[3];
} viewport_t;

struct hz_occl_grid {
    atomic_uint state;
    atomic_uint poisoned;
    atomic_uint key_view0, key_view1, key_serial, key_frame;
    atomic_uint key_relative;
    atomic_uint key_origin[3];
    atomic_uint key_matrix[16];
    uint64_t monitor_hash;
    uint32_t level_width[GRID_LEVELS], level_height[GRID_LEVELS], level_offset[GRID_LEVELS];
    uint32_t coverage_permille;
    double view_projection[16];
    viewport_t viewport;
    float cells[GRID_TOTAL_CELLS];
};

typedef struct {
    atomic_int state;
    uint64_t matrix_hash;
    uint32_t frame;
    float box[6];
} monitor_slot;

typedef struct {
    atomic_int settings_state;
    settings_t settings;
    atomic_int forced_off;
    atomic_uint frame;
    atomic_uint next_serial;
    counters_t counters;
    list_entry list_table[LIST_TABLE_ENTRIES];
    permission_entry permissions[PERMISSION_ENTRIES];
    uint32_t permission_evict_cursor;
    projection_entry projections[PROJECTION_SET_ENTRIES];
    last_snapshot_entry last_snapshots[LAST_SNAPSHOT_ENTRIES];
    uint32_t last_snapshot_cursor;
    uint32_t last_snapshot_zeta;
    int snapshot_accepted_this_frame;
    snapshot_entry ring[SNAPSHOT_RING_ENTRIES];
    atomic_int pinned_ring_slot;
    newest_snapshot_cell newest;
    _Atomic(hz_occl_grid*) pool;
    atomic_int build_lock;
    float erosion_scratch[HZ_OCCL_CELLS_MAX];
    monitor_slot monitor_ring[MONITOR_RING_ENTRIES];
    atomic_uint monitor_head;
    atomic_uint monitor_sample_clock;
    atomic_int breaker_open;
    int report_started;
    uint64_t report_next_ms;
    uint32_t report_last_frame;
    uint32_t report_frame_now;
    uint64_t breaker_window_start_ms;
    uint64_t breaker_open_until_ms;
    uint64_t window_boxes_checked, window_boxes_late;
} core_t;

static core_t core;
static _Thread_local int thread_may_build_grids;

typedef struct {
    double x, y, z, w;
} clip_point;

typedef struct {
    double x_min, x_max, y_min, y_max;
    double w_min, depth_min;
} screen_rect;

typedef struct {
    int verdict;
    int drawn_reason;
} box_outcome;

static void bump(counter_t* counter)
{
    atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
}

static void bump_by(counter_t* counter, uint64_t amount)
{
    atomic_fetch_add_explicit(counter, amount, memory_order_relaxed);
}

static uint64_t counter_value(counter_t* counter)
{
    return (uint64_t)atomic_load_explicit(counter, memory_order_relaxed);
}

static uint32_t current_frame(void)
{
    return atomic_load_explicit(&core.frame, memory_order_acquire);
}

static uint32_t frames_since(uint32_t earlier_frame)
{
    return current_frame() - earlier_frame;
}

static int try_acquire_flag(atomic_int* flag)
{
    int expected = 0;
    return atomic_compare_exchange_strong_explicit(flag, &expected, 1, memory_order_acquire, memory_order_relaxed);
}

static void release_flag(atomic_int* flag)
{
    atomic_store_explicit(flag, 0, memory_order_release);
}

static int is_spu_only_pattern(uint32_t bits)
{
    return (bits & SPU_ONLY_MAGNITUDE_MASK) >= SPU_ONLY_EXPONENT_FLOOR;
}

static float float_from_bits(uint32_t bits)
{
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static int words_equal(const uint32_t* a, const uint32_t* b, size_t count)
{
    return memcmp(a, b, count * sizeof(uint32_t)) == 0;
}

static uint64_t fnv_mix(uint64_t hash, uint32_t word)
{
    for (int byte = 0; byte < 4; ++byte) {
        hash ^= (word >> (8 * byte)) & 0xFFu;
        hash *= 1099511628211ull;
    }
    return hash;
}

static uint32_t relative_flag_of(const hz_occl_view* view)
{
    return view->relative != 0;
}

static uint32_t origin_word_of(const hz_occl_view* view, int axis)
{
    return view->relative ? view->origin_be[axis] : 0;
}

static void canonical_origin_words(const hz_occl_view* view, uint32_t origin_be[3])
{
    for (int axis = 0; axis < 3; ++axis) origin_be[axis] = origin_word_of(view, axis);
}

static uint64_t hash_view_matrix(uint32_t view0, uint32_t view1, uint32_t relative, const uint32_t origin_be[3],
                                 const uint32_t vp_be[16])
{
    uint64_t hash = 1469598103934665603ull;
    hash = fnv_mix(hash, view0);
    hash = fnv_mix(hash, view1);
    hash = fnv_mix(hash, relative);
    for (int axis = 0; axis < 3; ++axis) hash = fnv_mix(hash, origin_be[axis]);
    for (int index = 0; index < 16; ++index) hash = fnv_mix(hash, vp_be[index]);
    return hash;
}

static long read_environment_integer(const char* name, long default_value, long minimum, long maximum)
{
    const char* text = getenv(name);
    if (!text || !*text) return default_value;
    char* end = NULL;
    long value = strtol(text, &end, 0);
    if (end == text || *end) return default_value;
    if (value < minimum) return minimum;
    if (value > maximum) return maximum;
    return value;
}

static double read_environment_fraction(const char* name, double default_value, double minimum, double maximum)
{
    const char* text = getenv(name);
    if (!text || !*text) return default_value;
    char* end = NULL;
    double value = strtod(text, &end);
    if (end == text || *end || !isfinite(value)) return default_value;
    if (value < minimum) return minimum;
    if (value > maximum) return maximum;
    return value;
}

static settings_t parse_settings(void)
{
    settings_t settings;
    memset(&settings, 0, sizeof settings);
    const char* mode_text = getenv("HZ_OCCL");
    settings.mode = HZ_OCCL_OFF;
    if (mode_text && *mode_text) {
        snprintf(settings.mode_text, sizeof settings.mode_text, "%s", mode_text);
        if (!strcmp(mode_text, "1")) settings.mode = HZ_OCCL_CULL;
        else if (!strcmp(mode_text, "2")) settings.mode = HZ_OCCL_MEASURE;
        else if (strcmp(mode_text, "0")) settings.invalid_mode_text = 1;
    }
    settings.guard_cells = (int)read_environment_integer("HZ_OCCL_GUARD", DEFAULT_GUARD_CELLS, 0, MAX_GUARD_CELLS);
    settings.max_age_frames = (int)read_environment_integer("HZ_OCCL_MAXAGE", DEFAULT_MAX_AGE_FRAMES, 1, MAX_MAX_AGE_FRAMES);
    settings.pad_fraction = read_environment_fraction("HZ_OCCL_PAD", DEFAULT_PAD_FRACTION, 0.0, 1.0);
    settings.allowed_classes = (uint32_t)read_environment_integer("HZ_OCCL_CLASSES", 0, 0, CLASS_MASK) & CLASS_MASK;
    settings.frustum_verdicts = read_environment_integer("HZ_OCCL_FRUSTUM", 1, 0, 1) != 0;
    settings.mark_enabled = read_environment_integer("HZ_OCCL_MARK", 0, 0, 1) != 0 && settings.mode == HZ_OCCL_MEASURE;
    return settings;
}

static void announce_settings(const settings_t* settings)
{
    if (settings->invalid_mode_text) {
        fprintf(stderr, "[occl-cull] off: HZ_OCCL=%s is not 0, 1 or 2\n", settings->mode_text);
        return;
    }
    if (settings->mode == HZ_OCCL_OFF) return;
    fprintf(stderr,
            "[occl-cull] HZ_OCCL=%d: %s, grid %dx%d max, guard %d, max age %d frames, classes 0x%x, frustum %d, mark %d\n",
            settings->mode, settings->mode == HZ_OCCL_CULL ? "cull" : "measure", HZ_OCCL_GRID_W_MAX, HZ_OCCL_GRID_H_MAX,
            settings->guard_cells, settings->max_age_frames, (unsigned)settings->allowed_classes, settings->frustum_verdicts,
            settings->mark_enabled);
}

static int allocate_grid_pool(void)
{
    hz_occl_grid* pool = (hz_occl_grid*)calloc(GRID_POOL_SLOTS, sizeof(hz_occl_grid));
    if (!pool) return 0;
    atomic_store_explicit(&core.pool, pool, memory_order_release);
    return 1;
}

__attribute__((noinline)) static const settings_t* wait_for_published_settings(void)
{
    static _Thread_local settings_t private_copy;
    /* Bounded: a lower-priority reader that is descheduled must not livelock a spinning higher-priority thread. */
    for (int spin = 0; spin < SETTINGS_WAIT_SPIN_LIMIT; ++spin)
        if (atomic_load_explicit(&core.settings_state, memory_order_acquire) == SETTINGS_READY) return &core.settings;
    private_copy = parse_settings();
    return &private_copy;
}

__attribute__((noinline)) static const settings_t* read_settings_first_time(void)
{
    int expected = SETTINGS_UNREAD;
    if (!atomic_compare_exchange_strong_explicit(&core.settings_state, &expected, SETTINGS_READING, memory_order_acq_rel,
                                                 memory_order_acquire))
        return wait_for_published_settings();
    settings_t parsed = parse_settings();
    if (parsed.mode != HZ_OCCL_OFF && !allocate_grid_pool()) {
        parsed.mode = HZ_OCCL_OFF;
        parsed.invalid_mode_text = 0;
        fprintf(stderr, "[occl-cull] off: grid pool allocation failed\n");
    }
    core.settings = parsed;
    atomic_store_explicit(&core.settings_state, SETTINGS_READY, memory_order_release);
    announce_settings(&core.settings);
    return &core.settings;
}

static const settings_t* settings_get(void)
{
    if (atomic_load_explicit(&core.settings_state, memory_order_acquire) == SETTINGS_READY) return &core.settings;
    return read_settings_first_time();
}

static int active_mode(void)
{
    const settings_t* settings = settings_get();
    if (settings->mode == HZ_OCCL_OFF) return HZ_OCCL_OFF;
    if (atomic_load_explicit(&core.forced_off, memory_order_acquire)) return HZ_OCCL_OFF;
    return settings->mode;
}

int hz_occl_mode(void)
{
    return active_mode();
}

int hz_occl_mark(void)
{
    return active_mode() == HZ_OCCL_MEASURE && settings_get()->mark_enabled;
}

void hz_occl_force_off(const char* reason)
{
    if (settings_get()->mode == HZ_OCCL_OFF) return;
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&core.forced_off, &expected, 1, memory_order_acq_rel, memory_order_acquire))
        return;
    fprintf(stderr, "[occl-cull] off: %s\n", reason ? reason : "unspecified");
}

void hz_occl_thread_may_build(void)
{
    if (settings_get()->mode == HZ_OCCL_OFF) return;
    thread_may_build_grids = 1;
}

static int decode_matrix(const uint32_t words_be[16], double out[16])
{
    for (int index = 0; index < 16; ++index) {
        const uint32_t bits = __builtin_bswap32(words_be[index]);
        if (is_spu_only_pattern(bits)) return 0;
        out[index] = (double)float_from_bits(bits);
    }
    return 1;
}

static int decode_origin(const uint32_t origin_be[3], double origin[3])
{
    for (int axis = 0; axis < 3; ++axis) {
        const uint32_t bits = __builtin_bswap32(origin_be[axis]);
        if (is_spu_only_pattern(bits)) return 0;
        origin[axis] = (double)float_from_bits(bits);
    }
    return 1;
}

/* A relative view maps world p to (p - origin) * VP; folding the origin into row 3 in double keeps city-scale origins exact. */
static int decode_world_projection(const uint32_t vp_be[16], uint32_t relative, const uint32_t origin_be[3], double world_projection[16])
{
    if (!decode_matrix(vp_be, world_projection)) return 0;
    if (!relative) return 1;
    double origin[3];
    if (!decode_origin(origin_be, origin)) return 0;
    for (int column = 0; column < 4; ++column)
        world_projection[12 + column] -= origin[0] * world_projection[column] + origin[1] * world_projection[4 + column] +
                                         origin[2] * world_projection[8 + column];
    return 1;
}

static int view_origin_is_usable(const hz_occl_view* view)
{
    double origin[3];
    return !view->relative || decode_origin(view->origin_be, origin);
}

static int decode_viewport(const uint32_t scale_bits[3], const uint32_t offset_bits[3], viewport_t* viewport)
{
    for (int axis = 0; axis < 3; ++axis) {
        if (is_spu_only_pattern(scale_bits[axis]) || is_spu_only_pattern(offset_bits[axis])) return 0;
        viewport->scale[axis] = (double)float_from_bits(scale_bits[axis]);
        viewport->offset[axis] = (double)float_from_bits(offset_bits[axis]);
    }
    if (viewport->scale[0] == 0.0 || viewport->scale[1] == 0.0) return 0;
    return viewport->scale[2] > 0.0;
}

static void row_vector_times_matrix(const double matrix[16], const double vector[4], double out[4])
{
    for (int column = 0; column < 4; ++column)
        out[column] = vector[0] * matrix[column] + vector[1] * matrix[4 + column] + vector[2] * matrix[8 + column] +
                      vector[3] * matrix[12 + column];
}

static clip_point project_world_point(const double view_projection[16], const double point[3])
{
    const double homogeneous[4] = {point[0], point[1], point[2], 1.0};
    double clip[4];
    row_vector_times_matrix(view_projection, homogeneous, clip);
    clip_point result = {clip[0], clip[1], clip[2], clip[3]};
    return result;
}

static int invert_matrix(const double m[16], double inverse[16])
{
    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] -
             m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] +
             m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] -
             m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] +
              m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] +
             m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] -
             m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] +
             m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] -
              m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] -
             m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] +
             m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] -
              m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] +
              m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] +
             m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] -
             m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] +
              m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] -
              m[8] * m[2] * m[5];
    const double determinant = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (!isfinite(determinant) || determinant == 0.0) return 0;
    const double scale = 1.0 / determinant;
    for (int index = 0; index < 16; ++index) {
        inverse[index] = inv[index] * scale;
        if (!isfinite(inverse[index])) return 0;
    }
    return 1;
}

static list_entry* list_entry_for(uint32_t block0_ea)
{
    return &core.list_table[(block0_ea >> LIST_BLOCK_SHIFT) % LIST_TABLE_ENTRIES];
}

void hz_occl_note_list(uint32_t block0_ea, const uint8_t first16[16], const hz_occl_view* view)
{
    if (active_mode() == HZ_OCCL_OFF || !first16 || !view) return;
    bump(&core.counters.lists_noted);
    if (view->relative && view_origin_is_usable(view)) bump(&core.counters.lists_relative);
    list_entry* entry = list_entry_for(block0_ea);
    if (!try_acquire_flag(&entry->busy)) {
        bump(&core.counters.lists_busy);
        return;
    }
    entry->block0_ea = block0_ea;
    memcpy(entry->first16, first16, sizeof entry->first16);
    entry->view = *view;
    entry->noted_frame = current_frame();
    entry->valid = 1;
    release_flag(&entry->busy);
}

enum {
    PAIRING_NONE,
    PAIRING_PAIRED,
    PAIRING_STALE,
    PAIRING_BUSY
};

static int pair_call_with_noted_list(uint32_t target_ea, const uint8_t* host16, hz_occl_view* paired_view)
{
    list_entry* entry = list_entry_for(target_ea);
    if (!try_acquire_flag(&entry->busy)) return PAIRING_BUSY;
    int outcome = PAIRING_NONE;
    if (entry->valid && entry->block0_ea == target_ea && memcmp(entry->first16, host16, sizeof entry->first16) == 0) {
        if (frames_since(entry->noted_frame) <= PAIRING_MAX_AGE_FRAMES) {
            *paired_view = entry->view;
            outcome = PAIRING_PAIRED;
        } else {
            outcome = PAIRING_STALE;
        }
    }
    release_flag(&entry->busy);
    return outcome;
}

static const last_snapshot_entry* find_last_snapshot(uint32_t view0)
{
    for (int index = 0; index < LAST_SNAPSHOT_ENTRIES; ++index) {
        const last_snapshot_entry* entry = &core.last_snapshots[index];
        if (entry->in_use && entry->view0 == view0) return entry;
    }
    return NULL;
}

static void remember_accepted_snapshot(const snapshot_entry* snapshot)
{
    last_snapshot_entry* target = NULL;
    for (int index = 0; index < LAST_SNAPSHOT_ENTRIES && !target; ++index) {
        last_snapshot_entry* entry = &core.last_snapshots[index];
        if (entry->in_use && entry->view0 == snapshot->view0) target = entry;
    }
    for (int index = 0; index < LAST_SNAPSHOT_ENTRIES && !target; ++index)
        if (!core.last_snapshots[index].in_use) target = &core.last_snapshots[index];
    if (!target) {
        target = &core.last_snapshots[core.last_snapshot_cursor++ % LAST_SNAPSHOT_ENTRIES];
    }
    target->in_use = 1;
    target->view0 = snapshot->view0;
    target->zeta = snapshot->zeta;
    memcpy(target->scale_bits, snapshot->scale_bits, sizeof target->scale_bits);
    memcpy(target->offset_bits, snapshot->offset_bits, sizeof target->offset_bits);
}

static int viewport_depth_scale_is_positive(const hz_occl_call_state* state)
{
    const uint32_t bits = state->vp_scale_bits[2];
    if (is_spu_only_pattern(bits)) return 0;
    return float_from_bits(bits) > 0.0f;
}

static int stencil_cannot_be_written_by_failing_fragment(const hz_occl_call_state* state)
{
    if ((state->stencil_test & 1u) == 0) return 1;
    if (state->s_fail != STENCIL_OP_KEEP || state->s_zfail != STENCIL_OP_KEEP) return 0;
    if ((state->two_sided & 1u) == 0) return 1;
    return state->bs_fail == STENCIL_OP_KEEP && state->bs_zfail == STENCIL_OP_KEEP;
}

static int call_viewport_equals_snapshot_viewport(const hz_occl_call_state* state, const last_snapshot_entry* snapshot)
{
    return words_equal(state->vp_scale_bits, snapshot->scale_bits, 3) && words_equal(state->vp_offset_bits, snapshot->offset_bits, 3);
}

/* The snapshot lookup comes first so that every list of a view without a snapshot (shadow, reflection) counts as CALL_BAD_NO_SNAPSHOT. */
static int classify_call_state(const hz_occl_call_state* state, const hz_occl_view* view)
{
    const last_snapshot_entry* previous = find_last_snapshot(view->view0);
    if (!previous) return CALL_BAD_NO_SNAPSHOT;
    if (state->zeta == 0) return CALL_BAD_ZETA_ZERO;
    if ((state->depth_test & 1u) == 0) return CALL_BAD_DEPTH_TEST;
    if (state->depth_func != DEPTH_FUNC_LESS && state->depth_func != DEPTH_FUNC_LEQUAL) return CALL_BAD_DEPTH_FUNC;
    if (!viewport_depth_scale_is_positive(state)) return CALL_BAD_VIEWPORT_SCALE;
    if (!stencil_cannot_be_written_by_failing_fragment(state)) return CALL_BAD_STENCIL;
    if (previous->zeta != state->zeta) return CALL_BAD_ZETA;
    if (!call_viewport_equals_snapshot_viewport(state, previous)) return CALL_BAD_VIEWPORT;
    return CALL_CLEAN;
}

static void count_call_state_reason(int reason, const hz_occl_call_state* state)
{
    counters_t* c = &core.counters;
    bump(&c->call_reason[reason]);
    if (reason == CALL_BAD_DEPTH_FUNC) atomic_store_explicit(&c->last_bad_depth_func, state->depth_func, memory_order_relaxed);
    if (reason != CALL_BAD_STENCIL) return;
    atomic_store_explicit(&c->last_bad_s_fail, state->s_fail, memory_order_relaxed);
    atomic_store_explicit(&c->last_bad_s_zfail, state->s_zfail, memory_order_relaxed);
    atomic_store_explicit(&c->last_bad_two_sided, state->two_sided, memory_order_relaxed);
}

static permission_entry* find_permission_entry(uint32_t view0, uint32_t bucket)
{
    for (int index = 0; index < PERMISSION_ENTRIES; ++index) {
        permission_entry* entry = &core.permissions[index];
        if (entry->in_use && atomic_load_explicit(&entry->view0, memory_order_relaxed) == view0 &&
            atomic_load_explicit(&entry->bucket, memory_order_relaxed) == bucket)
            return entry;
    }
    return NULL;
}

static permission_entry* choose_permission_victim(void)
{
    for (int index = 0; index < PERMISSION_ENTRIES; ++index)
        if (!core.permissions[index].in_use) return &core.permissions[index];
    for (int index = 0; index < PERMISSION_ENTRIES; ++index)
        if (atomic_load_explicit(&core.permissions[index].clean_count, memory_order_relaxed) < PERMISSION_CLEAN_LISTS)
            return &core.permissions[index];
    return &core.permissions[core.permission_evict_cursor++ % PERMISSION_ENTRIES];
}

static void count_permission_eviction(const permission_entry* victim)
{
    if (!victim->in_use) return;
    bump(&core.counters.permission_evicted);
    if (atomic_load_explicit(&victim->clean_count, memory_order_relaxed) >= PERMISSION_CLEAN_LISTS)
        bump(&core.counters.permission_evicted_permitted);
}

static permission_entry* create_permission_entry(uint32_t view0, uint32_t bucket)
{
    permission_entry* entry = choose_permission_victim();
    count_permission_eviction(entry);
    bump(&core.counters.permission_created);
    atomic_store_explicit(&entry->clean_count, 0, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&entry->view0, view0, memory_order_relaxed);
    atomic_store_explicit(&entry->bucket, bucket, memory_order_relaxed);
    entry->in_use = 1;
    return entry;
}

static void teach_permission_clean_list(const hz_occl_view* view)
{
    permission_entry* entry = find_permission_entry(view->view0, view->bucket);
    if (!entry) entry = create_permission_entry(view->view0, view->bucket);
    const uint32_t count = atomic_load_explicit(&entry->clean_count, memory_order_relaxed);
    if (count >= PERMISSION_CLEAN_LISTS) return;
    atomic_store_explicit(&entry->clean_count, count + 1, memory_order_release);
    if (count + 1 == PERMISSION_CLEAN_LISTS) bump(&core.counters.permitted_pairs);
}

static void teach_permission_bad_list(const hz_occl_view* view)
{
    permission_entry* entry = find_permission_entry(view->view0, view->bucket);
    if (!entry) return;
    if (atomic_load_explicit(&entry->clean_count, memory_order_relaxed) >= PERMISSION_CLEAN_LISTS)
        bump(&core.counters.permission_lost);
    atomic_store_explicit(&entry->clean_count, 0, memory_order_release);
}

static int pair_is_permitted(uint32_t view0, uint32_t bucket)
{
    for (int index = 0; index < PERMISSION_ENTRIES; ++index) {
        permission_entry* entry = &core.permissions[index];
        if (atomic_load_explicit(&entry->clean_count, memory_order_acquire) < PERMISSION_CLEAN_LISTS) continue;
        const uint32_t seen_view0 = atomic_load_explicit(&entry->view0, memory_order_relaxed);
        const uint32_t seen_bucket = atomic_load_explicit(&entry->bucket, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&entry->clean_count, memory_order_relaxed) < PERMISSION_CLEAN_LISTS) continue;
        if (seen_view0 == view0 && seen_bucket == bucket) return 1;
    }
    return 0;
}

static projection_entry* find_projection(uint32_t zeta)
{
    for (int index = 0; index < PROJECTION_SET_ENTRIES; ++index)
        if (core.projections[index].in_use && core.projections[index].zeta == zeta) return &core.projections[index];
    return NULL;
}

static void define_projection(const hz_occl_call_state* state, const hz_occl_view* view)
{
    for (int index = 0; index < PROJECTION_SET_ENTRIES; ++index) {
        projection_entry* entry = &core.projections[index];
        if (entry->in_use) continue;
        entry->in_use = 1;
        entry->ambiguous = 0;
        entry->zeta = state->zeta;
        entry->zeta_w = state->zeta_w;
        entry->zeta_h = state->zeta_h;
        entry->view0 = view->view0;
        entry->view1 = view->view1;
        entry->relative = relative_flag_of(view);
        canonical_origin_words(view, entry->origin_be);
        memcpy(entry->vp_be, view->vp_be, sizeof entry->vp_be);
        memcpy(entry->scale_bits, state->vp_scale_bits, sizeof entry->scale_bits);
        memcpy(entry->offset_bits, state->vp_offset_bits, sizeof entry->offset_bits);
        return;
    }
}

static int projection_origin_matches_list(const projection_entry* entry, const hz_occl_view* view)
{
    for (int axis = 0; axis < 3; ++axis)
        if (entry->origin_be[axis] != origin_word_of(view, axis)) return 0;
    return 1;
}

static int projection_matches_list(const projection_entry* entry, const hz_occl_call_state* state, const hz_occl_view* view)
{
    return entry->zeta_w == state->zeta_w && entry->zeta_h == state->zeta_h && entry->view0 == view->view0 &&
           entry->view1 == view->view1 && entry->relative == relative_flag_of(view) && projection_origin_matches_list(entry, view) &&
           words_equal(entry->vp_be, view->vp_be, 16) && words_equal(entry->scale_bits, state->vp_scale_bits, 3) &&
           words_equal(entry->offset_bits, state->vp_offset_bits, 3);
}

static void poison_grids_of_snapshot(uint32_t serial)
{
    hz_occl_grid* pool = atomic_load_explicit(&core.pool, memory_order_acquire);
    if (!pool) return;
    atomic_thread_fence(memory_order_seq_cst);
    for (int index = 0; index < GRID_POOL_SLOTS; ++index)
        if (atomic_load_explicit(&pool[index].key_serial, memory_order_acquire) == serial)
            atomic_store_explicit(&pool[index].poisoned, 1, memory_order_release);
}

static void clear_newest_if_serial(uint32_t serial)
{
    if (atomic_load_explicit(&core.newest.serial, memory_order_relaxed) != serial) return;
    const uint32_t sequence = atomic_load_explicit(&core.newest.sequence, memory_order_relaxed);
    atomic_store_explicit(&core.newest.sequence, sequence + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&core.newest.serial, 0, memory_order_relaxed);
    atomic_store_explicit(&core.newest.sequence, sequence + 2, memory_order_release);
}

static void drop_snapshots_of_zeta_accepted_this_frame(uint32_t zeta)
{
    for (int index = 0; index < SNAPSHOT_RING_ENTRIES; ++index) {
        snapshot_entry* entry = &core.ring[index];
        const uint32_t state = atomic_load_explicit(&entry->state, memory_order_acquire);
        if (state != SNAPSHOT_ACCEPTED && state != SNAPSHOT_READY) continue;
        if (entry->zeta != zeta || entry->frame_accepted != current_frame()) continue;
        const uint32_t serial = atomic_load_explicit(&entry->serial, memory_order_relaxed);
        atomic_store_explicit(&entry->state, SNAPSHOT_DROPPED, memory_order_seq_cst);
        clear_newest_if_serial(serial);
        poison_grids_of_snapshot(serial);
        bump(&core.counters.dropped_ambiguous);
    }
}

static void record_list_projection(const hz_occl_call_state* state, const hz_occl_view* view)
{
    projection_entry* entry = find_projection(state->zeta);
    if (!entry) {
        define_projection(state, view);
        return;
    }
    if (entry->ambiguous || projection_matches_list(entry, state, view)) return;
    entry->ambiguous = 1;
    drop_snapshots_of_zeta_accepted_this_frame(state->zeta);
}

static void learn_from_paired_list(const hz_occl_call_state* state, const hz_occl_view* view)
{
    if (!view_origin_is_usable(view)) return;
    if (state->zeta != 0) record_list_projection(state, view);
    const int reason = classify_call_state(state, view);
    count_call_state_reason(reason, state);
    if (reason == CALL_CLEAN) teach_permission_clean_list(view);
    else teach_permission_bad_list(view);
}

static void count_unpaired_call(const hz_occl_call_state* state)
{
    if (state->zeta != 0 && state->zeta == core.last_snapshot_zeta) bump(&core.counters.unpaired_calls);
}

void hz_occl_fifo_call(uint32_t target_ea, const uint8_t* host16, const hz_occl_call_state* state)
{
    if (active_mode() == HZ_OCCL_OFF || !host16 || !state) return;
    hz_occl_view paired_view;
    const int pairing = pair_call_with_noted_list(target_ea, host16, &paired_view);
    if (pairing == PAIRING_PAIRED) {
        bump(&core.counters.lists_paired);
        learn_from_paired_list(state, &paired_view);
        return;
    }
    if (pairing == PAIRING_STALE) bump(&core.counters.stale_stamps);
    if (pairing == PAIRING_BUSY) bump(&core.counters.lists_busy);
    count_unpaired_call(state);
}

void hz_occl_flip(void)
{
    if (active_mode() == HZ_OCCL_OFF) return;
    atomic_fetch_add_explicit(&core.frame, 1, memory_order_acq_rel);
    memset(core.projections, 0, sizeof core.projections);
    core.snapshot_accepted_this_frame = 0;
}

static uint32_t take_next_serial(void)
{
    uint32_t serial = atomic_fetch_add_explicit(&core.next_serial, 1, memory_order_relaxed) + 1;
    if (serial == 0) serial = atomic_fetch_add_explicit(&core.next_serial, 1, memory_order_relaxed) + 1;
    return serial;
}

static int snapshot_slot_is_better_victim(int candidate, int incumbent)
{
    const uint32_t candidate_state = atomic_load_explicit(&core.ring[candidate].state, memory_order_acquire);
    const uint32_t incumbent_state = atomic_load_explicit(&core.ring[incumbent].state, memory_order_acquire);
    const int candidate_is_free = candidate_state != SNAPSHOT_READY;
    const int incumbent_is_free = incumbent_state != SNAPSHOT_READY;
    if (candidate_is_free != incumbent_is_free) return candidate_is_free;
    const uint32_t candidate_serial = atomic_load_explicit(&core.ring[candidate].serial, memory_order_relaxed);
    const uint32_t incumbent_serial = atomic_load_explicit(&core.ring[incumbent].serial, memory_order_relaxed);
    return (int32_t)(candidate_serial - incumbent_serial) < 0;
}

static snapshot_entry* claim_snapshot_slot(void)
{
    int already_tried[SNAPSHOT_RING_ENTRIES] = {0};
    for (int attempt = 0; attempt < SNAPSHOT_RING_ENTRIES; ++attempt) {
        int best = -1;
        for (int index = 0; index < SNAPSHOT_RING_ENTRIES; ++index) {
            const uint32_t state = atomic_load_explicit(&core.ring[index].state, memory_order_acquire);
            if (already_tried[index] || state == SNAPSHOT_ACCEPTED || state == SNAPSHOT_WRITING) continue;
            if (best < 0 || snapshot_slot_is_better_victim(index, best)) best = index;
        }
        if (best < 0) return NULL;
        already_tried[best] = 1;
        snapshot_entry* entry = &core.ring[best];
        const uint32_t previous_state = atomic_load_explicit(&entry->state, memory_order_acquire);
        atomic_store_explicit(&entry->state, SNAPSHOT_WRITING, memory_order_seq_cst);
        if (atomic_load_explicit(&core.pinned_ring_slot, memory_order_seq_cst) != best + 1) return entry;
        atomic_store_explicit(&entry->state, previous_state, memory_order_seq_cst);
    }
    return NULL;
}

static int snapshot_size_is_acceptable(const projection_entry* projection, uint32_t width, uint32_t height)
{
    if (width == 0 || height == 0) return 0;
    if (width != projection->zeta_w || height != projection->zeta_h) return 0;
    return width <= HZ_OCCL_GRID_W_MAX * HZ_OCCL_CELL_PX && height <= HZ_OCCL_GRID_H_MAX * HZ_OCCL_CELL_PX;
}

static void fill_snapshot_entry(snapshot_entry* entry, const projection_entry* projection, uint32_t width, uint32_t height,
                                uint32_t serial)
{
    entry->zeta = projection->zeta;
    entry->width = width;
    entry->height = height;
    entry->grid_w = (width + HZ_OCCL_CELL_PX - 1) / HZ_OCCL_CELL_PX;
    entry->grid_h = (height + HZ_OCCL_CELL_PX - 1) / HZ_OCCL_CELL_PX;
    entry->view0 = projection->view0;
    entry->view1 = projection->view1;
    entry->relative = projection->relative;
    memcpy(entry->origin_be, projection->origin_be, sizeof entry->origin_be);
    memcpy(entry->vp_be, projection->vp_be, sizeof entry->vp_be);
    memcpy(entry->scale_bits, projection->scale_bits, sizeof entry->scale_bits);
    memcpy(entry->offset_bits, projection->offset_bits, sizeof entry->offset_bits);
    entry->frame_accepted = current_frame();
    atomic_store_explicit(&entry->serial, serial, memory_order_relaxed);
    atomic_store_explicit(&entry->state, SNAPSHOT_ACCEPTED, memory_order_seq_cst);
}

int hz_occl_snapshot_begin(uint32_t zeta, uint32_t w, uint32_t h, hz_occl_snap* out)
{
    if (active_mode() == HZ_OCCL_OFF || !out) return 0;
    const projection_entry* projection = zeta ? find_projection(zeta) : NULL;
    if (!projection) {
        bump(&core.counters.dropped_no_view);
        return 0;
    }
    if (projection->ambiguous) {
        bump(&core.counters.dropped_ambiguous);
        return 0;
    }
    if (!snapshot_size_is_acceptable(projection, w, h)) {
        bump(&core.counters.dropped_size);
        return 0;
    }
    if (core.snapshot_accepted_this_frame) {
        bump(&core.counters.dropped_second);
        return 0;
    }
    snapshot_entry* entry = claim_snapshot_slot();
    if (!entry) {
        bump(&core.counters.dropped_aborted);
        return 0;
    }
    const uint32_t serial = take_next_serial();
    fill_snapshot_entry(entry, projection, w, h, serial);
    core.snapshot_accepted_this_frame = 1;
    core.last_snapshot_zeta = zeta;
    remember_accepted_snapshot(entry);
    out->serial = serial;
    out->grid_w = entry->grid_w;
    out->grid_h = entry->grid_h;
    return 1;
}

static snapshot_entry* find_ring_entry(uint32_t serial, uint32_t wanted_state)
{
    if (serial == 0) return NULL;
    for (int index = 0; index < SNAPSHOT_RING_ENTRIES; ++index) {
        snapshot_entry* entry = &core.ring[index];
        if (atomic_load_explicit(&entry->state, memory_order_acquire) == wanted_state &&
            atomic_load_explicit(&entry->serial, memory_order_relaxed) == serial)
            return entry;
    }
    return NULL;
}

static void publish_newest_snapshot(const snapshot_entry* entry)
{
    const uint32_t sequence = atomic_load_explicit(&core.newest.sequence, memory_order_relaxed);
    atomic_store_explicit(&core.newest.sequence, sequence + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&core.newest.serial, atomic_load_explicit(&entry->serial, memory_order_relaxed), memory_order_relaxed);
    atomic_store_explicit(&core.newest.view0, entry->view0, memory_order_relaxed);
    atomic_store_explicit(&core.newest.frame_accepted, entry->frame_accepted, memory_order_relaxed);
    atomic_store_explicit(&core.newest.sequence, sequence + 2, memory_order_release);
}

static int read_newest_snapshot(newest_snapshot* out)
{
    for (int attempt = 0; attempt < NEWEST_READ_ATTEMPTS; ++attempt) {
        const uint32_t before = atomic_load_explicit(&core.newest.sequence, memory_order_acquire);
        if (before & 1u) continue;
        out->serial = atomic_load_explicit(&core.newest.serial, memory_order_relaxed);
        out->view0 = atomic_load_explicit(&core.newest.view0, memory_order_relaxed);
        out->frame_accepted = atomic_load_explicit(&core.newest.frame_accepted, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&core.newest.sequence, memory_order_relaxed) == before) return out->serial != 0;
    }
    return 0;
}

typedef struct {
    double view_projection[16];
    viewport_t viewport;
    const float* cells;
    uint32_t grid_w, grid_h;
    uint64_t matrix_hash;
} monitor_context;

static int depth_cell_is_empty(float depth, const viewport_t* viewport)
{
    if (isnan(depth)) return 1;
    const float far_depth = (float)(viewport->offset[2] + viewport->scale[2]);
    const float near_depth = (float)(viewport->offset[2] - viewport->scale[2]);
    return depth >= far_depth || depth < near_depth;
}

static int prepare_screen_rect(const clip_point clips[BOX_CORNERS], const viewport_t* viewport, screen_rect* rect)
{
    rect->x_min = rect->y_min = rect->w_min = rect->depth_min = INFINITY;
    rect->x_max = rect->y_max = -INFINITY;
    for (int corner = 0; corner < BOX_CORNERS; ++corner) {
        const clip_point* clip = &clips[corner];
        const double window_x = clip->x / clip->w * viewport->scale[0] + viewport->offset[0];
        const double window_y = clip->y / clip->w * viewport->scale[1] + viewport->offset[1];
        const double window_depth = clip->z / clip->w * viewport->scale[2] + viewport->offset[2];
        if (window_x < rect->x_min) rect->x_min = window_x;
        if (window_x > rect->x_max) rect->x_max = window_x;
        if (window_y < rect->y_min) rect->y_min = window_y;
        if (window_y > rect->y_max) rect->y_max = window_y;
        if (clip->w < rect->w_min) rect->w_min = clip->w;
        if (window_depth < rect->depth_min) rect->depth_min = window_depth;
    }
    return isfinite(rect->x_min) && isfinite(rect->x_max) && isfinite(rect->y_min) && isfinite(rect->y_max);
}

static void box_corners_world(const double low[3], const double high[3], double corners[BOX_CORNERS][3])
{
    for (int corner = 0; corner < BOX_CORNERS; ++corner) {
        corners[corner][0] = (corner & 1) ? high[0] : low[0];
        corners[corner][1] = (corner & 2) ? high[1] : low[1];
        corners[corner][2] = (corner & 4) ? high[2] : low[2];
    }
}

static void project_box_corners(const double view_projection[16], const double low[3], const double high[3],
                                clip_point clips[BOX_CORNERS])
{
    double corners[BOX_CORNERS][3];
    box_corners_world(low, high, corners);
    for (int corner = 0; corner < BOX_CORNERS; ++corner) clips[corner] = project_world_point(view_projection, corners[corner]);
}

static int all_corners_have_positive_w(const clip_point clips[BOX_CORNERS], double minimum_w)
{
    for (int corner = 0; corner < BOX_CORNERS; ++corner)
        if (!(clips[corner].w > minimum_w)) return 0;
    return 1;
}

static int clamp_rect_to_cells(const screen_rect* rect, uint32_t grid_w, uint32_t grid_h, double clamped[4])
{
    clamped[0] = rect->x_min > 0.0 ? rect->x_min : 0.0;
    clamped[1] = rect->x_max < (double)grid_w * HZ_OCCL_CELL_PX ? rect->x_max : (double)grid_w * HZ_OCCL_CELL_PX;
    clamped[2] = rect->y_min > 0.0 ? rect->y_min : 0.0;
    clamped[3] = rect->y_max < (double)grid_h * HZ_OCCL_CELL_PX ? rect->y_max : (double)grid_h * HZ_OCCL_CELL_PX;
    return clamped[0] <= clamped[1] && clamped[2] <= clamped[3];
}

static uint32_t cell_index_at_level(double window_coordinate, int level, uint32_t level_cells)
{
    const double cell = floor(window_coordinate / (double)(HZ_OCCL_CELL_PX << level));
    if (cell < 0.0) return 0;
    if (cell >= (double)level_cells) return level_cells - 1;
    return (uint32_t)cell;
}

static int level_for_rect(const hz_occl_grid* grid, const double clamped[4], uint32_t range[4])
{
    for (int level = 0; level < GRID_LEVELS; ++level) {
        range[0] = cell_index_at_level(clamped[0], level, grid->level_width[level]);
        range[1] = cell_index_at_level(clamped[1], level, grid->level_width[level]);
        range[2] = cell_index_at_level(clamped[2], level, grid->level_height[level]);
        range[3] = cell_index_at_level(clamped[3], level, grid->level_height[level]);
        if (range[1] - range[0] < MAX_RECT_CELLS_PER_AXIS && range[3] - range[2] < MAX_RECT_CELLS_PER_AXIS) return level;
    }
    return -1;
}

static int cell_occludes_box(float cell_w, double box_w_min)
{
    return cell_w * OCCLUDER_W_RATIO_MARGIN + OCCLUDER_W_ABSOLUTE_MARGIN < box_w_min;
}

static int evaluate_rect_against_grid(const hz_occl_grid* grid, const screen_rect* rect)
{
    double clamped[4];
    if (!clamp_rect_to_cells(rect, grid->level_width[0], grid->level_height[0], clamped)) return DRAWN_MARGIN;
    uint32_t range[4];
    const int level = level_for_rect(grid, clamped, range);
    if (level < 0) return DRAWN_TOO_BIG;
    const float* cells = grid->cells + grid->level_offset[level];
    for (uint32_t row = range[2]; row <= range[3]; ++row)
        for (uint32_t column = range[0]; column <= range[1]; ++column)
            if (!cell_occludes_box(cells[row * grid->level_width[level] + column], rect->w_min)) return DRAWN_MARGIN;
    return DRAWN_NOT;
}

static int corners_outside_one_side_plane(const clip_point clips[BOX_CORNERS])
{
    int outside_left = 1, outside_right = 1, outside_bottom = 1, outside_top = 1, behind_camera = 1;
    for (int corner = 0; corner < BOX_CORNERS; ++corner) {
        const clip_point* clip = &clips[corner];
        if (!(clip->w + clip->x < 0.0)) outside_left = 0;
        if (!(clip->w - clip->x < 0.0)) outside_right = 0;
        if (!(clip->w + clip->y < 0.0)) outside_bottom = 0;
        if (!(clip->w - clip->y < 0.0)) outside_top = 0;
        if (!(clip->w <= 0.0)) behind_camera = 0;
    }
    return outside_left || outside_right || outside_bottom || outside_top || behind_camera;
}

static int decode_world_box(const uint32_t mn_bits[3], const uint32_t mx_bits[3], double low[3], double high[3])
{
    for (int axis = 0; axis < 3; ++axis)
        if (is_spu_only_pattern(mn_bits[axis]) || is_spu_only_pattern(mx_bits[axis])) return DRAWN_SPU_FLOAT;
    int axes_with_extent = 0;
    for (int axis = 0; axis < 3; ++axis) {
        low[axis] = (double)float_from_bits(mn_bits[axis]);
        high[axis] = (double)float_from_bits(mx_bits[axis]);
        if (!(high[axis] >= low[axis])) return DRAWN_BAD_BOX;
        if (high[axis] > low[axis]) ++axes_with_extent;
    }
    return axes_with_extent >= 2 ? DRAWN_NOT : DRAWN_BAD_BOX;
}

static void pad_world_box(double low[3], double high[3], double pad_fraction)
{
    for (int axis = 0; axis < 3; ++axis) {
        const double pad = pad_fraction * (high[axis] - low[axis]) + FIXED_PAD_UNITS;
        low[axis] -= pad;
        high[axis] += pad;
    }
}

static box_outcome evaluate_box(const hz_occl_grid* grid, const settings_t* settings, const uint32_t mn_bits[3],
                                const uint32_t mx_bits[3], double padded_low[3], double padded_high[3])
{
    box_outcome outcome = {HZ_OCCL_V_DRAW, DRAWN_NOT};
    outcome.drawn_reason = decode_world_box(mn_bits, mx_bits, padded_low, padded_high);
    if (outcome.drawn_reason != DRAWN_NOT) return outcome;
    pad_world_box(padded_low, padded_high, settings->pad_fraction);
    clip_point clips[BOX_CORNERS];
    project_box_corners(grid->view_projection, padded_low, padded_high, clips);
    if (settings->frustum_verdicts && corners_outside_one_side_plane(clips)) {
        outcome.verdict = HZ_OCCL_V_OUTSIDE;
        return outcome;
    }
    if (!all_corners_have_positive_w(clips, NEAR_PLANE_MINIMUM_W)) {
        outcome.drawn_reason = DRAWN_NEAR_PLANE;
        return outcome;
    }
    screen_rect rect;
    if (!prepare_screen_rect(clips, &grid->viewport, &rect)) {
        outcome.drawn_reason = DRAWN_BAD_BOX;
        return outcome;
    }
    outcome.drawn_reason = evaluate_rect_against_grid(grid, &rect);
    if (outcome.drawn_reason == DRAWN_NOT) outcome.verdict = HZ_OCCL_V_OCCLUDED;
    return outcome;
}

static void count_drawn_reason(int drawn_reason)
{
    switch (drawn_reason) {
    case DRAWN_NEAR_PLANE: bump(&core.counters.drawn_near_plane); break;
    case DRAWN_TOO_BIG: bump(&core.counters.drawn_too_big); break;
    case DRAWN_MARGIN: bump(&core.counters.drawn_margin); break;
    case DRAWN_BAD_BOX: bump(&core.counters.drawn_bad_box); break;
    case DRAWN_SPU_FLOAT: bump(&core.counters.drawn_spu_float); break;
    default: break;
    }
}

static void count_class_event(counter_t counters[CLASS_COUNTER_SLOTS], uint32_t cls)
{
    if ((cls & CLASS_MASK) == 0) {
        bump(&counters[0]);
        return;
    }
    for (int bit = 0; bit < HZ_OCCL_CLS_COUNT; ++bit)
        if (cls & (1u << bit)) bump(&counters[1 + bit]);
}

static void monitor_record_box(uint64_t matrix_hash, const double low[3], const double high[3])
{
    const uint32_t index = atomic_fetch_add_explicit(&core.monitor_head, 1, memory_order_relaxed) % MONITOR_RING_ENTRIES;
    monitor_slot* slot = &core.monitor_ring[index];
    int expected = MONITOR_EMPTY;
    if (!atomic_compare_exchange_strong_explicit(&slot->state, &expected, MONITOR_WRITING, memory_order_acquire,
                                                 memory_order_relaxed)) {
        bump(&core.counters.monitor_dropped);
        return;
    }
    slot->matrix_hash = matrix_hash;
    slot->frame = current_frame();
    for (int axis = 0; axis < 3; ++axis) {
        slot->box[axis] = (float)low[axis];
        slot->box[3 + axis] = (float)high[axis];
    }
    atomic_store_explicit(&slot->state, MONITOR_FULL, memory_order_release);
}

static int monitor_should_sample(uint32_t flags)
{
    if (!(flags & HZ_OCCL_T_CULL)) return 1;
    return atomic_fetch_add_explicit(&core.monitor_sample_clock, 1, memory_order_relaxed) % MONITOR_SAMPLE_PERIOD_CULL == 0;
}

static void record_tested_item(const hz_occl_grid* grid, uint32_t flags, uint32_t cls, const box_outcome* outcome,
                               int counted_hidden, const double padded_low[3], const double padded_high[3])
{
    bump(&core.counters.items_tested);
    count_class_event(core.counters.class_tested, cls);
    count_drawn_reason(outcome->drawn_reason);
    if (!counted_hidden) return;
    if (outcome->verdict == HZ_OCCL_V_OUTSIDE) {
        bump(&core.counters.items_outside);
        count_class_event(core.counters.class_outside, cls);
        return;
    }
    bump(&core.counters.items_occluded);
    count_class_event(core.counters.class_occluded, cls);
    if (monitor_should_sample(flags)) monitor_record_box(grid->monitor_hash, padded_low, padded_high);
}

int hz_occl_box_hidden(const hz_occl_grid* grid, uint32_t flags, uint32_t cls, const uint32_t mn_bits[3],
                       const uint32_t mx_bits[3], int* verdict)
{
    if (verdict) *verdict = HZ_OCCL_V_DRAW;
    if (!grid || !mn_bits || !mx_bits) return 0;
    const settings_t* settings = settings_get();
    double padded_low[3], padded_high[3];
    const box_outcome outcome = evaluate_box(grid, settings, mn_bits, mx_bits, padded_low, padded_high);
    if (verdict) *verdict = outcome.verdict;
    const int would_hide = outcome.verdict != HZ_OCCL_V_DRAW;
    const int class_allowed = (cls & CLASS_MASK & ~settings->allowed_classes) == 0;
    const int culled = would_hide && (flags & HZ_OCCL_T_CULL) && class_allowed;
    const int counted_hidden = (flags & HZ_OCCL_T_CULL) ? culled : would_hide;
    if (flags & HZ_OCCL_T_RECORD) record_tested_item(grid, flags, cls, &outcome, counted_hidden, padded_low, padded_high);
    return culled;
}

static int snapshot_matrix_decodes(const snapshot_entry* snapshot, double view_projection[16], double world_inverse[16],
                                   viewport_t* viewport)
{
    double world_projection[16];
    return decode_matrix(snapshot->vp_be, view_projection) &&
           decode_world_projection(snapshot->vp_be, snapshot->relative, snapshot->origin_be, world_projection) &&
           invert_matrix(world_projection, world_inverse) && decode_viewport(snapshot->scale_bits, snapshot->offset_bits, viewport);
}

static int unproject_cell(const double inverse[16], const viewport_t* viewport, uint32_t column, uint32_t row, float depth,
                          double world[3])
{
    const double window_x = (double)column * HZ_OCCL_CELL_PX + HZ_OCCL_CELL_PX / 2.0;
    const double window_y = (double)row * HZ_OCCL_CELL_PX + HZ_OCCL_CELL_PX / 2.0;
    const double ndc[4] = {(window_x - viewport->offset[0]) / viewport->scale[0], (window_y - viewport->offset[1]) / viewport->scale[1],
                           ((double)depth - viewport->offset[2]) / viewport->scale[2], 1.0};
    double homogeneous[4];
    row_vector_times_matrix(inverse, ndc, homogeneous);
    if (!isfinite(homogeneous[3]) || fabs(homogeneous[3]) < UNPROJECT_MINIMUM_W) return 0;
    for (int axis = 0; axis < 3; ++axis) {
        world[axis] = homogeneous[axis] / homogeneous[3];
        if (!isfinite(world[axis])) return 0;
    }
    return 1;
}

static int land_world_point_in_cell(const hz_occl_grid* grid, const double job_world_projection[16], const double world[3],
                                    uint32_t* cell_index, float* w)
{
    const clip_point clip = project_world_point(job_world_projection, world);
    if (!(clip.w > 0.0) || !isfinite(clip.w) || !isfinite(clip.x) || !isfinite(clip.y)) return 0;
    const double window_x = clip.x / clip.w * grid->viewport.scale[0] + grid->viewport.offset[0];
    const double window_y = clip.y / clip.w * grid->viewport.scale[1] + grid->viewport.offset[1];
    const double column = floor(window_x / HZ_OCCL_CELL_PX);
    const double row = floor(window_y / HZ_OCCL_CELL_PX);
    if (!(column >= 0.0 && column < (double)grid->level_width[0] && row >= 0.0 && row < (double)grid->level_height[0])) return 0;
    *w = (float)clip.w;
    if (!isfinite(*w)) return 0;
    *cell_index = (uint32_t)row * grid->level_width[0] + (uint32_t)column;
    return 1;
}

static int landed_neighbourhood_has_a_depth_step(const float* landed, uint32_t width, uint32_t height, uint32_t column, uint32_t row)
{
    const uint32_t first_column = column > 0 ? column - 1 : 0, last_column = column + 1 < width ? column + 1 : width - 1;
    const uint32_t first_row = row > 0 ? row - 1 : 0, last_row = row + 1 < height ? row + 1 : height - 1;
    float nearest_landed = INFINITY, farthest_landed = -INFINITY;
    for (uint32_t neighbour_row = first_row; neighbour_row <= last_row; ++neighbour_row)
        for (uint32_t neighbour_column = first_column; neighbour_column <= last_column; ++neighbour_column) {
            const float neighbour_depth = landed[neighbour_row * width + neighbour_column];
            if (neighbour_depth == -INFINITY) continue;
            if (neighbour_depth < nearest_landed) nearest_landed = neighbour_depth;
            if (neighbour_depth > farthest_landed) farthest_landed = neighbour_depth;
        }
    return (double)farthest_landed > (double)nearest_landed * DEPTH_STEP_RATIO;
}

/* Landing is point-sampled: a gap that opens between a near and a far surface can lie inside a cell that also received landings. */
static uint32_t empty_cells_next_to_a_depth_step(float* landed, uint32_t width, uint32_t height, float* step_marks)
{
    for (uint32_t row = 0; row < height; ++row)
        for (uint32_t column = 0; column < width; ++column) {
            const uint32_t index = row * width + column;
            step_marks[index] = landed[index] != -INFINITY && landed_neighbourhood_has_a_depth_step(landed, width, height, column, row);
        }
    uint32_t emptied_cells = 0;
    for (uint32_t index = 0; index < width * height; ++index)
        if (step_marks[index] != 0.0f) {
            landed[index] = -INFINITY;
            ++emptied_cells;
        }
    return emptied_cells;
}

static uint32_t reproject_snapshot_cells(hz_occl_grid* grid, const snapshot_entry* snapshot, const double job_world_projection[16],
                                         const double snapshot_inverse[16])
{
    float* target = grid->cells;
    const uint32_t cell_count = grid->level_width[0] * grid->level_height[0];
    for (uint32_t index = 0; index < cell_count; ++index) target[index] = -INFINITY;
    uint32_t covered_cells = 0;
    for (uint32_t row = 0; row < snapshot->grid_h; ++row) {
        for (uint32_t column = 0; column < snapshot->grid_w; ++column) {
            const float depth = snapshot->cells[row * snapshot->grid_w + column];
            if (depth_cell_is_empty(depth, &grid->viewport)) continue;
            double world[3];
            if (!unproject_cell(snapshot_inverse, &grid->viewport, column, row, depth, world)) continue;
            uint32_t cell_index;
            float w;
            if (!land_world_point_in_cell(grid, job_world_projection, world, &cell_index, &w)) continue;
            if (target[cell_index] == -INFINITY) ++covered_cells;
            if (w > target[cell_index]) target[cell_index] = w;
        }
    }
    covered_cells -= empty_cells_next_to_a_depth_step(target, grid->level_width[0], grid->level_height[0], core.erosion_scratch);
    for (uint32_t index = 0; index < cell_count; ++index)
        if (target[index] == -INFINITY) target[index] = INFINITY;
    return covered_cells;
}

static void erode_rows(float* cells, uint32_t width, uint32_t height, int guard, float* scratch)
{
    for (uint32_t row = 0; row < height; ++row) {
        for (uint32_t column = 0; column < width; ++column) {
            const uint32_t first = column >= (uint32_t)guard ? column - (uint32_t)guard : 0;
            const uint32_t last = column + (uint32_t)guard < width ? column + (uint32_t)guard : width - 1;
            float farthest = cells[row * width + first];
            for (uint32_t neighbour = first + 1; neighbour <= last; ++neighbour)
                if (cells[row * width + neighbour] > farthest) farthest = cells[row * width + neighbour];
            scratch[row * width + column] = farthest;
        }
    }
}

static void erode_columns(const float* source, uint32_t width, uint32_t height, int guard, float* destination)
{
    for (uint32_t row = 0; row < height; ++row) {
        const uint32_t first = row >= (uint32_t)guard ? row - (uint32_t)guard : 0;
        const uint32_t last = row + (uint32_t)guard < height ? row + (uint32_t)guard : height - 1;
        for (uint32_t column = 0; column < width; ++column) {
            float farthest = source[first * width + column];
            for (uint32_t neighbour = first + 1; neighbour <= last; ++neighbour)
                if (source[neighbour * width + column] > farthest) farthest = source[neighbour * width + column];
            destination[row * width + column] = farthest;
        }
    }
}

static void erode_base_level(hz_occl_grid* grid, int guard)
{
    if (guard <= 0) return;
    erode_rows(grid->cells, grid->level_width[0], grid->level_height[0], guard, core.erosion_scratch);
    erode_columns(core.erosion_scratch, grid->level_width[0], grid->level_height[0], guard, grid->cells);
}

static void build_coarser_levels(hz_occl_grid* grid)
{
    for (int level = 1; level < GRID_LEVELS; ++level) {
        const float* finer = grid->cells + grid->level_offset[level - 1];
        float* coarser = grid->cells + grid->level_offset[level];
        const uint32_t finer_w = grid->level_width[level - 1], finer_h = grid->level_height[level - 1];
        for (uint32_t row = 0; row < grid->level_height[level]; ++row) {
            for (uint32_t column = 0; column < grid->level_width[level]; ++column) {
                float farthest = -INFINITY;
                for (uint32_t dy = 0; dy < 2; ++dy)
                    for (uint32_t dx = 0; dx < 2; ++dx) {
                        const uint32_t finer_column = column * 2 + dx, finer_row = row * 2 + dy;
                        if (finer_column >= finer_w || finer_row >= finer_h) continue;
                        const float value = finer[finer_row * finer_w + finer_column];
                        if (value > farthest) farthest = value;
                    }
                coarser[row * grid->level_width[level] + column] = farthest;
            }
        }
    }
}

static void lay_out_grid_levels(hz_occl_grid* grid, uint32_t grid_w, uint32_t grid_h)
{
    uint32_t offset = 0;
    for (int level = 0; level < GRID_LEVELS; ++level) {
        grid->level_width[level] = level == 0 ? grid_w : (grid->level_width[level - 1] + 1) / 2;
        grid->level_height[level] = level == 0 ? grid_h : (grid->level_height[level - 1] + 1) / 2;
        grid->level_offset[level] = offset;
        offset += grid->level_width[level] * grid->level_height[level];
    }
}

static int fill_grid_from_snapshot(hz_occl_grid* grid, const snapshot_entry* snapshot, const hz_occl_view* view, int guard_cells)
{
    double snapshot_projection[16], snapshot_inverse[16], job_projection[16], job_world_projection[16];
    if (!snapshot_matrix_decodes(snapshot, snapshot_projection, snapshot_inverse, &grid->viewport)) return 0;
    if (!decode_matrix(view->vp_be, job_projection)) return 0;
    if (!decode_world_projection(view->vp_be, relative_flag_of(view), view->origin_be, job_world_projection)) return 0;
    memcpy(grid->view_projection, job_projection, sizeof grid->view_projection);
    lay_out_grid_levels(grid, snapshot->grid_w, snapshot->grid_h);
    const uint32_t covered = reproject_snapshot_cells(grid, snapshot, job_world_projection, snapshot_inverse);
    const uint32_t total = snapshot->grid_w * snapshot->grid_h;
    grid->coverage_permille = total ? (uint32_t)((uint64_t)covered * 1000u / total) : 0;
    erode_base_level(grid, guard_cells);
    build_coarser_levels(grid);
    return 1;
}

static void publish_grid_key(hz_occl_grid* grid, const hz_occl_view* view, uint32_t serial, uint32_t frame_accepted)
{
    uint32_t origin_be[3];
    canonical_origin_words(view, origin_be);
    atomic_store_explicit(&grid->poisoned, 0, memory_order_relaxed);
    atomic_store_explicit(&grid->key_view0, view->view0, memory_order_relaxed);
    atomic_store_explicit(&grid->key_view1, view->view1, memory_order_relaxed);
    atomic_store_explicit(&grid->key_frame, frame_accepted, memory_order_relaxed);
    atomic_store_explicit(&grid->key_relative, relative_flag_of(view), memory_order_relaxed);
    for (int axis = 0; axis < 3; ++axis) atomic_store_explicit(&grid->key_origin[axis], origin_be[axis], memory_order_relaxed);
    for (int index = 0; index < 16; ++index) atomic_store_explicit(&grid->key_matrix[index], view->vp_be[index], memory_order_relaxed);
    grid->monitor_hash = hash_view_matrix(view->view0, view->view1, relative_flag_of(view), origin_be, view->vp_be);
    atomic_store_explicit(&grid->key_serial, serial, memory_order_release);
}

static int ring_holds_ready_snapshot(uint32_t serial)
{
    for (int index = 0; index < SNAPSHOT_RING_ENTRIES; ++index) {
        const snapshot_entry* entry = &core.ring[index];
        if (atomic_load_explicit(&entry->state, memory_order_seq_cst) == SNAPSHOT_READY &&
            atomic_load_explicit(&entry->serial, memory_order_relaxed) == serial)
            return 1;
    }
    return 0;
}

static int publish_built_grid(hz_occl_grid* grid, const hz_occl_view* view, uint32_t serial, uint32_t frame_accepted)
{
    publish_grid_key(grid, view, serial, frame_accepted);
    atomic_thread_fence(memory_order_seq_cst);
    const int snapshot_survived_the_build = ring_holds_ready_snapshot(serial);
    if (!snapshot_survived_the_build) atomic_store_explicit(&grid->poisoned, 1, memory_order_release);
    atomic_store_explicit(&grid->state, GRID_READY, memory_order_release);
    return snapshot_survived_the_build;
}

static int grid_key_matches_matrix(const hz_occl_grid* grid, const hz_occl_view* view)
{
    if (atomic_load_explicit(&grid->key_view0, memory_order_relaxed) != view->view0) return 0;
    if (atomic_load_explicit(&grid->key_view1, memory_order_relaxed) != view->view1) return 0;
    if (atomic_load_explicit(&grid->key_relative, memory_order_relaxed) != relative_flag_of(view)) return 0;
    for (int axis = 0; axis < 3; ++axis)
        if (atomic_load_explicit(&grid->key_origin[axis], memory_order_relaxed) != origin_word_of(view, axis)) return 0;
    for (int index = 0; index < 16; ++index)
        if (atomic_load_explicit(&grid->key_matrix[index], memory_order_relaxed) != view->vp_be[index]) return 0;
    return 1;
}

static const hz_occl_grid* find_grid(const hz_occl_view* view, uint32_t serial, int require_serial)
{
    hz_occl_grid* pool = atomic_load_explicit(&core.pool, memory_order_acquire);
    if (!pool) return NULL;
    const uint32_t max_age = (uint32_t)settings_get()->max_age_frames;
    const hz_occl_grid* best = NULL;
    uint32_t best_serial = 0;
    for (int index = 0; index < GRID_POOL_SLOTS; ++index) {
        hz_occl_grid* grid = &pool[index];
        if (atomic_load_explicit(&grid->state, memory_order_acquire) != GRID_READY) continue;
        if (atomic_load_explicit(&grid->poisoned, memory_order_relaxed)) continue;
        if (frames_since(atomic_load_explicit(&grid->key_frame, memory_order_relaxed)) > max_age) continue;
        const uint32_t grid_serial = atomic_load_explicit(&grid->key_serial, memory_order_relaxed);
        if (require_serial && grid_serial != serial) continue;
        if (!grid_key_matches_matrix(grid, view)) continue;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&grid->state, memory_order_relaxed) != GRID_READY) continue;
        if (!best || (int32_t)(grid_serial - best_serial) > 0) {
            best = grid;
            best_serial = grid_serial;
        }
    }
    return best;
}

static hz_occl_grid* claim_grid_slot(void)
{
    hz_occl_grid* pool = atomic_load_explicit(&core.pool, memory_order_acquire);
    if (!pool) return NULL;
    const uint32_t reusable_age = (uint32_t)settings_get()->max_age_frames + GRID_QUARANTINE_FRAMES;
    hz_occl_grid* choice = NULL;
    uint32_t choice_age = 0;
    for (int index = 0; index < GRID_POOL_SLOTS; ++index) {
        hz_occl_grid* grid = &pool[index];
        const uint32_t state = atomic_load_explicit(&grid->state, memory_order_acquire);
        if (state == GRID_BUILDING) continue;
        if (state == GRID_FREE) {
            choice = grid;
            break;
        }
        const uint32_t age = frames_since(atomic_load_explicit(&grid->key_frame, memory_order_relaxed));
        if (age >= reusable_age && (!choice || age > choice_age)) {
            choice = grid;
            choice_age = age;
        }
    }
    if (choice) atomic_store_explicit(&choice->state, GRID_BUILDING, memory_order_release);
    return choice;
}

static snapshot_entry* pin_ready_snapshot(uint32_t serial)
{
    for (int index = 0; index < SNAPSHOT_RING_ENTRIES; ++index) {
        snapshot_entry* entry = &core.ring[index];
        if (atomic_load_explicit(&entry->state, memory_order_acquire) != SNAPSHOT_READY ||
            atomic_load_explicit(&entry->serial, memory_order_relaxed) != serial)
            continue;
        atomic_store_explicit(&core.pinned_ring_slot, index + 1, memory_order_seq_cst);
        if (atomic_load_explicit(&entry->state, memory_order_seq_cst) == SNAPSHOT_READY &&
            atomic_load_explicit(&entry->serial, memory_order_relaxed) == serial)
            return entry;
        atomic_store_explicit(&core.pinned_ring_slot, 0, memory_order_seq_cst);
    }
    return NULL;
}

static void unpin_snapshot(void)
{
    atomic_store_explicit(&core.pinned_ring_slot, 0, memory_order_seq_cst);
}

enum {
    BUILD_DONE,
    BUILD_REFUSED,
    BUILD_NOT_MODELLED
};

static int build_grid_under_lock(const hz_occl_view* view, const newest_snapshot* newest, const hz_occl_grid** built)
{
    const hz_occl_grid* existing = find_grid(view, newest->serial, 1);
    if (existing) {
        *built = existing;
        return BUILD_DONE;
    }
    hz_occl_grid* grid = claim_grid_slot();
    if (!grid) {
        bump(&core.counters.grids_pool_full);
        return BUILD_REFUSED;
    }
    snapshot_entry* snapshot = pin_ready_snapshot(newest->serial);
    if (!snapshot) {
        atomic_store_explicit(&grid->state, GRID_FREE, memory_order_release);
        return BUILD_REFUSED;
    }
    const int filled = fill_grid_from_snapshot(grid, snapshot, view, settings_get()->guard_cells);
    const uint32_t frame_accepted = snapshot->frame_accepted;
    unpin_snapshot();
    if (!filled) {
        atomic_store_explicit(&grid->state, GRID_FREE, memory_order_release);
        return BUILD_NOT_MODELLED;
    }
    if (!publish_built_grid(grid, view, newest->serial, frame_accepted)) return BUILD_REFUSED;
    bump(&core.counters.grids_built);
    bump_by(&core.counters.grid_coverage_permille_sum, grid->coverage_permille);
    *built = grid;
    return BUILD_DONE;
}

static int build_grid(const hz_occl_view* view, const newest_snapshot* newest, const hz_occl_grid** built)
{
    if (!thread_may_build_grids) {
        bump(&core.counters.grids_not_builder);
        return BUILD_REFUSED;
    }
    if (!try_acquire_flag(&core.build_lock)) {
        bump(&core.counters.grids_lock_busy);
        return BUILD_REFUSED;
    }
    const int status = build_grid_under_lock(view, newest, built);
    release_flag(&core.build_lock);
    return status;
}

static int breaker_is_open(void)
{
    return atomic_load_explicit(&core.breaker_open, memory_order_acquire);
}

static hz_occl_ticket no_ticket(counter_t* reason)
{
    if (reason) bump(reason);
    hz_occl_ticket none = {NULL, 0};
    return none;
}

static uint32_t ticket_flags_for_mode(int mode)
{
    return mode == HZ_OCCL_CULL ? (HZ_OCCL_T_CULL | HZ_OCCL_T_RECORD) : HZ_OCCL_T_RECORD;
}

static int view_matrix_is_modelled(const hz_occl_view* view)
{
    double decoded[16];
    return decode_world_projection(view->vp_be, relative_flag_of(view), view->origin_be, decoded);
}

static const hz_occl_grid* acquire_grid_for_view(const hz_occl_view* view, const newest_snapshot* newest, int* not_modelled)
{
    const hz_occl_grid* grid = find_grid(view, newest->serial, 1);
    if (grid) return grid;
    const int status = build_grid(view, newest, &grid);
    if (status == BUILD_DONE) return grid;
    if (status == BUILD_NOT_MODELLED) *not_modelled = 1;
    return find_grid(view, 0, 0);
}

hz_occl_ticket hz_occl_job_begin(const hz_occl_view* view)
{
    const int mode = active_mode();
    if (mode == HZ_OCCL_OFF || !view) return no_ticket(NULL);
    if (mode == HZ_OCCL_CULL && breaker_is_open()) return no_ticket(&core.counters.jobs_breaker);
    if (!pair_is_permitted(view->view0, view->bucket)) return no_ticket(&core.counters.jobs_not_permitted);
    if (!view_matrix_is_modelled(view)) return no_ticket(&core.counters.jobs_not_modelled);
    newest_snapshot newest;
    if (!read_newest_snapshot(&newest) || frames_since(newest.frame_accepted) > (uint32_t)settings_get()->max_age_frames)
        return no_ticket(&core.counters.jobs_too_old);
    if (newest.view0 != view->view0) return no_ticket(&core.counters.jobs_other_view);
    int not_modelled = 0;
    const hz_occl_grid* grid = acquire_grid_for_view(view, &newest, &not_modelled);
    if (!grid) return no_ticket(not_modelled ? &core.counters.jobs_not_modelled : NULL);
    if (grid->coverage_permille < MINIMUM_COVERAGE_PERMILLE) return no_ticket(&core.counters.jobs_coverage);
    bump(&core.counters.jobs_ticket);
    if (view->relative) bump(&core.counters.jobs_relative);
    hz_occl_ticket ticket = {grid, ticket_flags_for_mode(mode)};
    return ticket;
}

static int build_monitor_context(const snapshot_entry* snapshot, monitor_context* context)
{
    double inverse[16];
    if (!snapshot_matrix_decodes(snapshot, context->view_projection, inverse, &context->viewport)) return 0;
    context->cells = snapshot->cells;
    context->grid_w = snapshot->grid_w;
    context->grid_h = snapshot->grid_h;
    context->matrix_hash = hash_view_matrix(snapshot->view0, snapshot->view1, snapshot->relative, snapshot->origin_be, snapshot->vp_be);
    return 1;
}

static int box_is_late_visible(const monitor_context* context, const float box[6])
{
    const double low[3] = {box[0], box[1], box[2]};
    const double high[3] = {box[3], box[4], box[5]};
    clip_point clips[BOX_CORNERS];
    project_box_corners(context->view_projection, low, high, clips);
    screen_rect rect;
    if (!all_corners_have_positive_w(clips, 0.0) || !prepare_screen_rect(clips, &context->viewport, &rect)) return 0;
    double clamped[4];
    if (!clamp_rect_to_cells(&rect, context->grid_w, context->grid_h, clamped)) return 0;
    const uint32_t first_column = cell_index_at_level(clamped[0], 0, context->grid_w);
    const uint32_t last_column = cell_index_at_level(clamped[1], 0, context->grid_w);
    const uint32_t first_row = cell_index_at_level(clamped[2], 0, context->grid_h);
    const uint32_t last_row = cell_index_at_level(clamped[3], 0, context->grid_h);
    for (uint32_t row = first_row; row <= last_row; ++row)
        for (uint32_t column = first_column; column <= last_column; ++column) {
            const float depth = context->cells[row * context->grid_w + column];
            if (depth_cell_is_empty(depth, &context->viewport) || (double)depth >= rect.depth_min) return 1;
        }
    return 0;
}

static void check_one_monitor_slot(monitor_slot* slot, const monitor_context* context, uint32_t* checks_left)
{
    int expected = MONITOR_FULL;
    if (!atomic_compare_exchange_strong_explicit(&slot->state, &expected, MONITOR_READING, memory_order_acquire,
                                                 memory_order_relaxed))
        return;
    if (slot->matrix_hash == context->matrix_hash) {
        if (*checks_left > 0) {
            --*checks_left;
            bump(&core.counters.monitor_boxes);
            ++core.window_boxes_checked;
            if (box_is_late_visible(context, slot->box)) {
                bump(&core.counters.monitor_late_visible);
                ++core.window_boxes_late;
            }
        } else {
            bump(&core.counters.monitor_dropped);
        }
        atomic_store_explicit(&slot->state, MONITOR_EMPTY, memory_order_release);
        return;
    }
    if (frames_since(slot->frame) > MONITOR_STALE_FRAMES) {
        bump(&core.counters.monitor_dropped);
        atomic_store_explicit(&slot->state, MONITOR_EMPTY, memory_order_release);
        return;
    }
    atomic_store_explicit(&slot->state, MONITOR_FULL, memory_order_release);
}

static void run_monitor_for_snapshot(const snapshot_entry* snapshot, int mode)
{
    monitor_context context;
    if (!build_monitor_context(snapshot, &context)) return;
    uint32_t checks_left = mode == HZ_OCCL_CULL ? MONITOR_CHECK_LIMIT_CULL : MONITOR_CHECK_LIMIT_MEASURE;
    for (int index = 0; index < MONITOR_RING_ENTRIES; ++index) check_one_monitor_slot(&core.monitor_ring[index], &context, &checks_left);
}

void hz_occl_snapshot_deliver(uint32_t serial, const float* cells, uint32_t n_cells)
{
    const int mode = active_mode();
    if (mode == HZ_OCCL_OFF || !cells) return;
    snapshot_entry* entry = find_ring_entry(serial, SNAPSHOT_ACCEPTED);
    if (!entry) return;
    if (n_cells != entry->grid_w * entry->grid_h) {
        atomic_store_explicit(&entry->state, SNAPSHOT_FREE, memory_order_seq_cst);
        bump(&core.counters.dropped_aborted);
        return;
    }
    memcpy(entry->cells, cells, (size_t)n_cells * sizeof(float));
    atomic_store_explicit(&entry->state, SNAPSHOT_READY, memory_order_seq_cst);
    publish_newest_snapshot(entry);
    bump(&core.counters.snapshots_delivered);
    bump_by(&core.counters.lag_frames_sum, frames_since(entry->frame_accepted));
    run_monitor_for_snapshot(entry, mode);
}

void hz_occl_snapshot_abort(uint32_t serial)
{
    if (active_mode() == HZ_OCCL_OFF) return;
    snapshot_entry* entry = find_ring_entry(serial, SNAPSHOT_ACCEPTED);
    if (!entry) return;
    atomic_store_explicit(&entry->state, SNAPSHOT_FREE, memory_order_seq_cst);
    bump(&core.counters.dropped_aborted);
}

static unsigned long long counter_as_ull(counter_t* counter)
{
    return (unsigned long long)counter_value(counter);
}

static double average_of(counter_t* sum, counter_t* count, double scale)
{
    const uint64_t divisor = counter_value(count);
    return divisor ? (double)counter_value(sum) * scale / (double)divisor : 0.0;
}

static int append_frame_line(char* out, size_t size)
{
    return snprintf(out, size, "[occl-cull] frames since last line %u, total %u\n", core.report_frame_now - core.report_last_frame,
                    core.report_frame_now);
}

static int append_snapshot_and_grid_line(char* out, size_t size)
{
    counters_t* c = &core.counters;
    return snprintf(out, size,
                    "[occl-cull] snapshots %llu, dropped: no-view %llu ambiguous %llu size %llu second %llu aborted %llu; "
                    "lag %.2f; grids built %llu (pool full %llu, lock busy %llu, not builder %llu), coverage %.1f\n",
                    counter_as_ull(&c->snapshots_delivered), counter_as_ull(&c->dropped_no_view),
                    counter_as_ull(&c->dropped_ambiguous), counter_as_ull(&c->dropped_size), counter_as_ull(&c->dropped_second),
                    counter_as_ull(&c->dropped_aborted), average_of(&c->lag_frames_sum, &c->snapshots_delivered, 1.0),
                    counter_as_ull(&c->grids_built), counter_as_ull(&c->grids_pool_full), counter_as_ull(&c->grids_lock_busy),
                    counter_as_ull(&c->grids_not_builder), average_of(&c->grid_coverage_permille_sum, &c->grids_built, 0.1));
}

static int append_list_line(char* out, size_t size)
{
    counters_t* c = &core.counters;
    return snprintf(out, size,
                    "[occl-cull] lists noted %llu (busy %llu, relative ok %llu), paired %llu, unpaired calls %llu, stale stamp %llu; "
                    "permitted pairs %llu, permission lost %llu\n",
                    counter_as_ull(&c->lists_noted), counter_as_ull(&c->lists_busy), counter_as_ull(&c->lists_relative),
                    counter_as_ull(&c->lists_paired), counter_as_ull(&c->unpaired_calls), counter_as_ull(&c->stale_stamps),
                    counter_as_ull(&c->permitted_pairs), counter_as_ull(&c->permission_lost));
}

static void summarize_permission_table(unsigned* entries_in_use, unsigned* best_clean_count)
{
    *entries_in_use = 0;
    *best_clean_count = 0;
    for (int index = 0; index < PERMISSION_ENTRIES; ++index) {
        const permission_entry* entry = &core.permissions[index];
        if (!entry->in_use) continue;
        const unsigned clean_count = atomic_load_explicit(&entry->clean_count, memory_order_relaxed);
        ++*entries_in_use;
        if (clean_count > *best_clean_count) *best_clean_count = clean_count;
    }
}

static int append_call_state_line(char* out, size_t size)
{
    counters_t* c = &core.counters;
    unsigned entries_in_use, best_clean_count;
    summarize_permission_table(&entries_in_use, &best_clean_count);
    return snprintf(out, size,
                    "[occl-cull] clean: ok %llu; bad: no-snapshot %llu zeta0 %llu test %llu func %llu (last 0x%04x) scale %llu "
                    "stencil %llu (last s_fail 0x%04x s_zfail 0x%04x two_sided 0x%04x) zeta %llu viewport %llu; "
                    "permission: entries %u/%u, created %llu, evicted %llu (permitted %llu), best count %u\n",
                    counter_as_ull(&c->call_reason[CALL_CLEAN]), counter_as_ull(&c->call_reason[CALL_BAD_NO_SNAPSHOT]),
                    counter_as_ull(&c->call_reason[CALL_BAD_ZETA_ZERO]), counter_as_ull(&c->call_reason[CALL_BAD_DEPTH_TEST]),
                    counter_as_ull(&c->call_reason[CALL_BAD_DEPTH_FUNC]),
                    atomic_load_explicit(&c->last_bad_depth_func, memory_order_relaxed),
                    counter_as_ull(&c->call_reason[CALL_BAD_VIEWPORT_SCALE]), counter_as_ull(&c->call_reason[CALL_BAD_STENCIL]),
                    atomic_load_explicit(&c->last_bad_s_fail, memory_order_relaxed),
                    atomic_load_explicit(&c->last_bad_s_zfail, memory_order_relaxed),
                    atomic_load_explicit(&c->last_bad_two_sided, memory_order_relaxed),
                    counter_as_ull(&c->call_reason[CALL_BAD_ZETA]), counter_as_ull(&c->call_reason[CALL_BAD_VIEWPORT]),
                    entries_in_use, (unsigned)PERMISSION_ENTRIES, counter_as_ull(&c->permission_created),
                    counter_as_ull(&c->permission_evicted), counter_as_ull(&c->permission_evicted_permitted), best_clean_count);
}

static int append_job_line(char* out, size_t size)
{
    counters_t* c = &core.counters;
    return snprintf(out, size,
                    "[occl-cull] jobs: ticket %llu (relative ok %llu), no ticket: not permitted %llu other view %llu too old %llu "
                    "coverage %llu not modelled %llu breaker %llu\n",
                    counter_as_ull(&c->jobs_ticket), counter_as_ull(&c->jobs_relative), counter_as_ull(&c->jobs_not_permitted),
                    counter_as_ull(&c->jobs_other_view), counter_as_ull(&c->jobs_too_old), counter_as_ull(&c->jobs_coverage),
                    counter_as_ull(&c->jobs_not_modelled), counter_as_ull(&c->jobs_breaker));
}

static int append_item_line(char* out, size_t size)
{
    counters_t* c = &core.counters;
    return snprintf(out, size,
                    "[occl-cull] items tested %llu: occluded %llu outside %llu; drawn: near plane %llu too big %llu margin %llu "
                    "bad box %llu spu float %llu\n",
                    counter_as_ull(&c->items_tested), counter_as_ull(&c->items_occluded), counter_as_ull(&c->items_outside),
                    counter_as_ull(&c->drawn_near_plane), counter_as_ull(&c->drawn_too_big), counter_as_ull(&c->drawn_margin),
                    counter_as_ull(&c->drawn_bad_box), counter_as_ull(&c->drawn_spu_float));
}

static int append_class_line(char* out, size_t size)
{
    counters_t* c = &core.counters;
    static const char* const names[CLASS_COUNTER_SLOTS] = {"plain", "nobox", "slot10", "slot11", "slot13", "op12"};
    int used = snprintf(out, size, "[occl-cull] by class (tested/occluded/outside):");
    for (int slot = 0; slot < CLASS_COUNTER_SLOTS && used > 0 && (size_t)used < size; ++slot)
        used += snprintf(out + used, size - (size_t)used, " %s %llu/%llu/%llu", names[slot], counter_as_ull(&c->class_tested[slot]),
                         counter_as_ull(&c->class_occluded[slot]), counter_as_ull(&c->class_outside[slot]));
    if (used > 0 && (size_t)used < size) used += snprintf(out + used, size - (size_t)used, "\n");
    return used;
}

static int append_monitor_line(char* out, size_t size)
{
    counters_t* c = &core.counters;
    const uint64_t boxes = counter_value(&c->monitor_boxes);
    const double late_percent = boxes ? 100.0 * (double)counter_value(&c->monitor_late_visible) / (double)boxes : 0.0;
    return snprintf(out, size, "[occl-cull] monitor: boxes %llu, late-visible %llu (%.3f%%), dropped %llu; breaker trips %llu\n",
                    counter_as_ull(&c->monitor_boxes), counter_as_ull(&c->monitor_late_visible), late_percent,
                    counter_as_ull(&c->monitor_dropped), counter_as_ull(&c->breaker_trips));
}

static void print_report(void)
{
    char text[REPORT_BUFFER_BYTES];
    size_t used = 0;
    int (*const appenders[])(char*, size_t) = {append_frame_line, append_snapshot_and_grid_line, append_list_line, append_call_state_line,
                                               append_job_line,   append_item_line,              append_class_line, append_monitor_line};
    core.report_frame_now = current_frame();
    for (size_t index = 0; index < sizeof appenders / sizeof appenders[0]; ++index) {
        const int written = appenders[index](text + used, sizeof text - used);
        if (written < 0 || (size_t)written >= sizeof text - used) break;
        used += (size_t)written;
    }
    fputs(text, stderr);
    core.report_last_frame = core.report_frame_now;
}

static void open_breaker(uint64_t now_ms)
{
    core.breaker_open_until_ms = now_ms + BREAKER_OPEN_MS;
    atomic_store_explicit(&core.breaker_open, 1, memory_order_release);
    bump(&core.counters.breaker_trips);
    fprintf(stderr, "[occl-cull] breaker open: %llu of %llu monitored boxes late-visible in 10 s; culling stops for 60 s\n",
            (unsigned long long)core.window_boxes_late, (unsigned long long)core.window_boxes_checked);
}

static void evaluate_breaker_window(uint64_t now_ms)
{
    const int window_complete = now_ms - core.breaker_window_start_ms >= BREAKER_WINDOW_MS;
    if (!window_complete) return;
    const int enough_boxes = core.window_boxes_checked >= BREAKER_MINIMUM_CHECKED_BOXES;
    const int too_many_late = core.window_boxes_late * 1000u > core.window_boxes_checked * BREAKER_LATE_PER_THOUSAND_LIMIT;
    if (enough_boxes && too_many_late) open_breaker(now_ms);
    core.window_boxes_checked = 0;
    core.window_boxes_late = 0;
    core.breaker_window_start_ms = now_ms;
}

static void close_breaker_when_due(uint64_t now_ms)
{
    if (!breaker_is_open() || now_ms < core.breaker_open_until_ms) return;
    atomic_store_explicit(&core.breaker_open, 0, memory_order_release);
    fprintf(stderr, "[occl-cull] breaker closed\n");
}

void hz_occl_report(uint64_t now_ms)
{
    if (active_mode() == HZ_OCCL_OFF) return;
    if (!core.report_started) {
        core.report_started = 1;
        core.report_last_frame = current_frame();
        core.report_next_ms = now_ms + REPORT_PERIOD_MS;
        core.breaker_window_start_ms = now_ms;
    }
    evaluate_breaker_window(now_ms);
    close_breaker_when_due(now_ms);
    if (now_ms < core.report_next_ms) return;
    print_report();
    core.report_next_ms = now_ms + REPORT_PERIOD_MS;
}
