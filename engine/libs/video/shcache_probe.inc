/* shcache_probe.inc -- HZ_SHADOW_CACHE_PROBE: the Phase 0 measurements of the far-cascade shadow cache design
 * (codex-work/2026-12-09/fps3/round7/shadow/DESIGN.md sections 2, 3, 5.4, 5.9, 6, and job0/TASK.md items 1-14). Counters only: nothing here
 * changes what is culled, emitted or drawn. Included by rsx_draw_engine.c after eng_is_shadow_caster(); the culler side (jobs 210 and 208,
 * switch/natives) reaches the exported functions through ps3emu/shcache_probe.h. With the setting unset every entry point is one load and one
 * predictable branch. All lines are printed from the RSX frame end, every 10 s, so culler and RSX figures cover the same window. */
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ps3emu/shcache_probe.h"

#define SHPROBE_ENV_NAME                   "HZ_SHADOW_CACHE_PROBE"
#define SHPROBE_MAX_VIEWS                  8u
#define SHPROBE_RECENT_FRAMES              4u
#define SHPROBE_FRAME_IMAGES               8u
#define SHPROBE_SHIFT_SAMPLES              1024u
#define SHPROBE_FLAG_VALUES                64u
#define SHPROBE_FLAG_MASK                  (SHPROBE_FLAG_VALUES - 1u)
#define SHPROBE_MAP_TEXELS                 1024.0
#define SHPROBE_TEXELS_PER_CLIP_UNIT       (SHPROBE_MAP_TEXELS / 2.0)
#define SHPROBE_SCALE_TOLERANCE            1e-4
#define SHPROBE_BASIS_TOLERANCE_DEGREES    1e-4
#define SHPROBE_DEPTH_AXIS_TOLERANCE       1e-4
#define SHPROBE_ORTHOGRAPHIC_TOLERANCE     1e-6
#define SHPROBE_WHOLE_TEXEL_TOLERANCE      0.02
#define SHPROBE_RADIANS_TO_DEGREES         57.29577951308232
#define SHPROBE_METERS_TO_CENTIMETERS      100.0
#define SHPROBE_FAR_MIN_ORTHOGRAPHIC_VIEWS 3u
#define SHPROBE_MAX_HEADER_LOGS            4u
#define SHPROBE_MAX_HEADER_DIFF_LOGS       2u
#define SHPROBE_MAX_SCALE_EVENT_LOGS       8u
#define SHPROBE_MAX_DIFF_OFFSETS           16u
#define SHPROBE_INSTANCE_SLOTS             1024u
#define SHPROBE_INSTANCE_PROBES            8u
#define SHPROBE_PRINT_INTERVAL_NS          10000000000ull
#define SHPROBE_NS_PER_SECOND              1000000000.0
#define SHPROBE_OUTPUT_BYTES               32768u
#define SHPROBE_LOG_LINE_BYTES             2048u
#define SHPROBE_FNV_OFFSET_BASIS           0xCBF29CE484222325ull
#define SHPROBE_FNV_PRIME                  0x100000001B3ull
#define SHPROBE_HASH_MIX                   0x9E3779B1u
#define SHPROBE_MIX_INCREMENT              0x9E3779B97F4A7C15ull
#define SHPROBE_MIX_FIRST_MULTIPLIER       0xBF58476D1CE4E5B9ull
#define SHPROBE_MIX_SECOND_MULTIPLIER      0x94D049BB133111EBull
#define SHPROBE_MIX_FIRST_SHIFT            30u
#define SHPROBE_MIX_SECOND_SHIFT           27u
#define SHPROBE_MIX_FINAL_SHIFT            31u
#define SHPROBE_VIEW_OBJECT_COUNTER_INDEX  (SHPROBE_VIEW_OBJECT_COUNTER_OFFSET - SHPROBE_VIEW_OBJECT_FIRST_OFFSET)
#define SHPROBE_VIEW_OBJECT_MATRIX_INDEX   (SHPROBE_VIEW_OBJECT_MATRIX_OFFSET - SHPROBE_VIEW_OBJECT_FIRST_OFFSET)

#define SHPROBE_SHADOW_ZETA_OFFSET         0x0F2F0000u
#define SHPROBE_REG_ZMIN_MAX_CONTROL       0x1D78u
#define SHPROBE_ZMIN_MAX_CLIP_BITS         0x0Fu
#define SHPROBE_ZMIN_MAX_CLAMP_BITS        0xF0u
#define SHPROBE_MASK_FAR_MIN_LOWER_BOUND   0.99f
#define SHPROBE_MASK_UPPER_BOUND_FULL      0.9999f
#define SHPROBE_MASK_NEAR_LOWER_BOUND_MAX  0.0001f
#define SHPROBE_MASK_MID_LOWER_BOUND_MIN   0.9f
#define SHPROBE_MASK_NEAR_UPPER_BOUND_MIN  0.9f
#define SHPROBE_MAX_RUNS                   8u
#define SHPROBE_HISTOGRAM_BINS             6u
#define SHPROBE_GATE_9_PERCENT             10u
#define SHPROBE_PERCENT                    100.0

enum {
    SHPROBE_CLASS_NEAR = 0,
    SHPROBE_CLASS_MID = 1,
    SHPROBE_CLASS_FAR = 2,
    SHPROBE_CLASS_OTHER = 3,
    SHPROBE_CLASSES = 4,
    SHPROBE_CASCADES = 3
};

enum {
    SHPROBE_BY_CLEAR = 0,
    SHPROBE_BY_RUN = 1,
    SHPROBE_BY_MASK = 2,
    SHPROBE_METHODS = 3
};

enum {
    SHPROBE_SOURCE_CACHED = 0,
    SHPROBE_SOURCE_UNCACHED = 1,
    SHPROBE_SOURCE_INLINE = 2,
    SHPROBE_SOURCE_EDGE = 3,
    SHPROBE_SOURCES = 4
};

int g_shprobe_state = SHPROBE_STATE_UNREAD;

int shprobe_resolve_state(void)
{
    static pthread_mutex_t resolve_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&resolve_lock);
    int state = __atomic_load_n(&g_shprobe_state, __ATOMIC_RELAXED);
    if (state == SHPROBE_STATE_UNREAD) {
        const char* value = getenv(SHPROBE_ENV_NAME);
        state = value && atoi(value) > 0 ? SHPROBE_STATE_ON : SHPROBE_STATE_OFF;
        if (state == SHPROBE_STATE_ON) fprintf(stderr, "[shprobe] HZ_SHADOW_CACHE_PROBE=1: counters on\n");
        __atomic_store_n(&g_shprobe_state, state, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&resolve_lock);
    return state;
}

/* ------------------------------------------------------------------------------------------------------------------ */
/* culler side: shadow views seen by jobs 210 and 208                                                                  */
/* ------------------------------------------------------------------------------------------------------------------ */

typedef struct {
    uint64_t hash;
    uint32_t length;
    uint8_t bytes[SHPROBE_HEADER_IMAGE_BYTES];
} shprobe_header_image;

typedef struct {
    uint32_t counter;
    uint32_t serial;
    uint32_t is_analysed;
    uint32_t items[SHPROBE_JOB_KINDS];
    uint32_t setups[SHPROBE_JOB_KINDS];
    uint32_t counted[SHPROBE_JOB_KINDS];
    uint32_t stream_jobs[SHPROBE_JOB_KINDS];
    uint32_t header_jobs[SHPROBE_JOB_KINDS];
    uint32_t image_count[SHPROBE_JOB_KINDS];
    uint32_t range_count[SHPROBE_JOB_KINDS];
    uint64_t stream_signature[SHPROBE_JOB_KINDS];
    uint64_t header_signature[SHPROBE_JOB_KINDS];
    shprobe_header_range ranges[SHPROBE_JOB_KINDS][SHPROBE_HEADER_RANGES];
    shprobe_header_image images[SHPROBE_JOB_KINDS][SHPROBE_FRAME_IMAGES];
} shprobe_recent_frame;

typedef struct {
    uint64_t jobs[SHPROBE_JOB_KINDS];
    uint64_t items[SHPROBE_JOB_KINDS];
    uint64_t frames;
    uint64_t counter_gaps;
    uint32_t max_counter_step;
    uint32_t max_frame_items;
    uint64_t counter_match, counter_mismatch, object_unreadable, self_match, self_mismatch;
    uint64_t object_judged_at_setup, object_judged_at_count, walk_compared, walk_object_changed, walk_counter_changed;
    uint64_t nonorthographic, bad_matrix, analysed_frames, compared_frames;
    uint64_t scale_changed, basis_changed, depth_axis_changed, z_scale_changed, scale_and_z_changed;
    uint64_t invalidated_pairs, off_whole_texel_frames, fill_pairs;
    double max_scale_deviation, max_basis_degrees, max_depth_axis_deviation, max_z_scale_deviation;
    double max_whole_texel_distance, max_shift_texels, fill_sum, fill_max;
    uint64_t finalized_frames;
    uint64_t setups[SHPROBE_JOB_KINDS], counted[SHPROBE_JOB_KINDS], setup_count_differ_frames[SHPROBE_JOB_KINDS];
    uint64_t stream_compared[SHPROBE_JOB_KINDS], stream_changed[SHPROBE_JOB_KINDS];
    uint64_t header_compared[SHPROBE_JOB_KINDS], header_changed[SHPROBE_JOB_KINDS];
    uint32_t shift_count;
    uint64_t shift_dropped;
    float shift_samples[SHPROBE_SHIFT_SAMPLES];
} shprobe_view_window;

typedef struct {
    uint32_t view_constant;
    shprobe_recent_frame recent[SHPROBE_RECENT_FRAMES];
    uint32_t recent_count, recent_next, frame_serial;
    uint32_t has_last_counter, last_counter, consecutive_run, longest_run;
    uint32_t has_previous, previous_serial, previous_counter;
    double previous_matrix[SHPROBE_MATRIX_FLOATS];
    double texel_meters;
    uint32_t has_previous_final;
    shprobe_recent_frame previous_final;
    shprobe_view_window window;
} shprobe_view;

typedef struct {
    uint32_t instance_address;
    uint32_t transform_address;
    uint64_t transform_hash;
    uint32_t is_used;
} shprobe_instance_slot;

typedef struct {
    uint64_t samples, unchanged, changed, appeared, evictions, unreadable;
} shprobe_instance_window;

static pthread_mutex_t s_shprobe_lock = PTHREAD_MUTEX_INITIALIZER;
static shprobe_view s_shprobe_views[SHPROBE_MAX_VIEWS];
static uint32_t s_shprobe_view_count;
static uint64_t s_shprobe_other_jobs[SHPROBE_JOB_KINDS], s_shprobe_other_items[SHPROBE_JOB_KINDS];
static uint64_t s_shprobe_flag_jobs[SHPROBE_JOB_KINDS][SHPROBE_FLAG_VALUES];
static uint64_t s_shprobe_flag_items[SHPROBE_JOB_KINDS][SHPROBE_FLAG_VALUES];
static uint32_t s_shprobe_header_logged_view, s_shprobe_header_logs;
static uint32_t s_shprobe_header_diff_logs, s_shprobe_scale_event_logs;
static shprobe_instance_slot s_shprobe_instances[SHPROBE_INSTANCE_SLOTS];
static uint32_t s_shprobe_instance_view, s_shprobe_instance_view_set;
static shprobe_instance_window s_shprobe_instance_window;

/* the view object as the job's setup read it, kept until the same thread counts that job: a native job runs setup, walk and count on one thread */
typedef struct {
    uint32_t is_valid;
    uint32_t view_constant;
    uint32_t header_counter;
    uint8_t bytes[SHPROBE_VIEW_OBJECT_BYTES];
} shprobe_setup_object;

static _Thread_local shprobe_setup_object t_shprobe_setup_object;

static uint32_t shprobe_be32(const uint8_t* bytes)
{
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | (uint32_t)bytes[3];
}

static int shprobe_parse_matrix(const uint8_t* view_object, double matrix[SHPROBE_MATRIX_FLOATS])
{
    const uint8_t* bytes = view_object + SHPROBE_VIEW_OBJECT_MATRIX_INDEX;
    for (uint32_t index = 0; index < SHPROBE_MATRIX_FLOATS; index++) {
        const uint32_t bits = shprobe_be32(bytes + index * 4u);
        float value;
        memcpy(&value, &bits, sizeof value);
        if (!isfinite(value)) return 0;
        matrix[index] = (double)value;
    }
    return 1;
}

static double shprobe_vector_length(const double* vector)
{
    return sqrt(vector[0] * vector[0] + vector[1] * vector[1] + vector[2] * vector[2]);
}

static double shprobe_angle_degrees(const double* first, const double* second)
{
    const double cross_x = first[1] * second[2] - first[2] * second[1];
    const double cross_y = first[2] * second[0] - first[0] * second[2];
    const double cross_z = first[0] * second[1] - first[1] * second[0];
    const double cross = sqrt(cross_x * cross_x + cross_y * cross_y + cross_z * cross_z);
    const double dot = first[0] * second[0] + first[1] * second[1] + first[2] * second[2];
    return atan2(cross, dot) * SHPROBE_RADIANS_TO_DEGREES;
}

static double shprobe_distance_from_whole(double value)
{
    return fabs(value - floor(value + 0.5));
}

static double shprobe_larger(double first, double second)
{
    return first > second ? first : second;
}

static double shprobe_smaller(double first, double second)
{
    return first < second ? first : second;
}

/* a set of hashes becomes one number: the sum of well mixed terms does not depend on the order the jobs arrive in */
static uint64_t shprobe_signature_term(uint64_t hash)
{
    uint64_t value = hash + SHPROBE_MIX_INCREMENT;
    value = (value ^ (value >> SHPROBE_MIX_FIRST_SHIFT)) * SHPROBE_MIX_FIRST_MULTIPLIER;
    value = (value ^ (value >> SHPROBE_MIX_SECOND_SHIFT)) * SHPROBE_MIX_SECOND_MULTIPLIER;
    return value ^ (value >> SHPROBE_MIX_FINAL_SHIFT);
}

static uint64_t shprobe_hash_bytes(const uint8_t* bytes, uint32_t length)
{
    uint64_t hash = SHPROBE_FNV_OFFSET_BASIS;
    for (uint32_t index = 0; index < length; index++) hash = (hash ^ bytes[index]) * SHPROBE_FNV_PRIME;
    return hash;
}

/* row-vector convention, as job204_native.c mvp_body: clip = world * M, so the clip x gradient is column 0 (m0, m4, m8) and the
 * translation is row 3 (m12 .. m15) */
static void shprobe_gradients(const double* matrix, double* gradient_x, double* gradient_y, double* gradient_z)
{
    gradient_x[0] = matrix[0]; gradient_x[1] = matrix[4]; gradient_x[2] = matrix[8];
    gradient_y[0] = matrix[1]; gradient_y[1] = matrix[5]; gradient_y[2] = matrix[9];
    gradient_z[0] = matrix[2]; gradient_z[1] = matrix[6]; gradient_z[2] = matrix[10];
}

/* the share of the 1024 x 1024 map a shift of (shift_x, shift_y) texels exposes: a strip of whole columns plus a strip of whole rows */
static double shprobe_strip_fill_fraction(double shift_x_texels, double shift_y_texels)
{
    const double columns = shprobe_smaller(fabs(shift_x_texels), SHPROBE_MAP_TEXELS);
    const double rows = shprobe_smaller(fabs(shift_y_texels), SHPROBE_MAP_TEXELS);
    return (columns * SHPROBE_MAP_TEXELS + rows * SHPROBE_MAP_TEXELS - columns * rows) / (SHPROBE_MAP_TEXELS * SHPROBE_MAP_TEXELS);
}

static void shprobe_record_shift(shprobe_view_window* window, double shift_x, double shift_y)
{
    const double shift = shprobe_larger(fabs(shift_x), fabs(shift_y));
    const double off_whole = shprobe_larger(shprobe_distance_from_whole(shift_x), shprobe_distance_from_whole(shift_y));
    const double fill = shprobe_strip_fill_fraction(shift_x, shift_y);
    window->max_shift_texels = shprobe_larger(window->max_shift_texels, shift);
    window->max_whole_texel_distance = shprobe_larger(window->max_whole_texel_distance, off_whole);
    if (off_whole > SHPROBE_WHOLE_TEXEL_TOLERANCE) window->off_whole_texel_frames++;
    window->fill_pairs++;
    window->fill_sum += fill;
    window->fill_max = shprobe_larger(window->fill_max, fill);
    if (window->shift_count < SHPROBE_SHIFT_SAMPLES) window->shift_samples[window->shift_count++] = (float)shift;
    else window->shift_dropped++;
}

static void shprobe_log_scale_event(const shprobe_view* view, uint32_t counter, double ratio_x, double ratio_y, double ratio_z)
{
    if (s_shprobe_scale_event_logs >= SHPROBE_MAX_SCALE_EVENT_LOGS) return;
    s_shprobe_scale_event_logs++;
    fprintf(stderr, "[shprobe] view 0x%08X scale event, counter %u -> %u: x scale ratio %.9f, y %.9f, z %.9f\n", view->view_constant,
            view->previous_counter, counter, ratio_x, ratio_y, ratio_z);
}

static void shprobe_compare_with_previous(shprobe_view* view, uint32_t counter, const double* matrix)
{
    shprobe_view_window* window = &view->window;
    double gradient_x[3], gradient_y[3], gradient_z[3], previous_x[3], previous_y[3], previous_z[3];
    shprobe_gradients(matrix, gradient_x, gradient_y, gradient_z);
    shprobe_gradients(view->previous_matrix, previous_x, previous_y, previous_z);
    window->compared_frames++;
    const double previous_depth_length = shprobe_vector_length(previous_z);
    const double ratio_x = shprobe_vector_length(gradient_x) / shprobe_vector_length(previous_x);
    const double ratio_y = shprobe_vector_length(gradient_y) / shprobe_vector_length(previous_y);
    const double ratio_z = previous_depth_length > 0.0 ? shprobe_vector_length(gradient_z) / previous_depth_length : 1.0;
    const double scale_deviation = shprobe_larger(fabs(ratio_x - 1.0), fabs(ratio_y - 1.0));
    const double z_scale_deviation = fabs(ratio_z - 1.0);
    const double basis_degrees = shprobe_larger(shprobe_angle_degrees(previous_x, gradient_x), shprobe_angle_degrees(previous_y, gradient_y));
    const double difference[3] = { gradient_z[0] - previous_z[0], gradient_z[1] - previous_z[1], gradient_z[2] - previous_z[2] };
    const double depth_deviation = previous_depth_length > 0.0 ? shprobe_vector_length(difference) / previous_depth_length : 0.0;
    const int is_scale_changed = scale_deviation > SHPROBE_SCALE_TOLERANCE;
    const int is_z_scale_changed = z_scale_deviation > SHPROBE_SCALE_TOLERANCE;
    const int is_basis_changed = basis_degrees > SHPROBE_BASIS_TOLERANCE_DEGREES;
    window->max_scale_deviation = shprobe_larger(window->max_scale_deviation, scale_deviation);
    window->max_z_scale_deviation = shprobe_larger(window->max_z_scale_deviation, z_scale_deviation);
    window->max_basis_degrees = shprobe_larger(window->max_basis_degrees, basis_degrees);
    window->max_depth_axis_deviation = shprobe_larger(window->max_depth_axis_deviation, depth_deviation);
    window->scale_changed += is_scale_changed;
    window->z_scale_changed += is_z_scale_changed;
    window->scale_and_z_changed += is_scale_changed && is_z_scale_changed;
    window->basis_changed += is_basis_changed;
    window->depth_axis_changed += depth_deviation > SHPROBE_DEPTH_AXIS_TOLERANCE;
    window->invalidated_pairs += is_scale_changed || is_basis_changed;
    if (is_scale_changed || is_z_scale_changed) shprobe_log_scale_event(view, counter, ratio_x, ratio_y, ratio_z);
    if (!is_scale_changed && !is_basis_changed)
        shprobe_record_shift(window, (matrix[12] - view->previous_matrix[12]) * SHPROBE_TEXELS_PER_CLIP_UNIT,
                             (matrix[13] - view->previous_matrix[13]) * SHPROBE_TEXELS_PER_CLIP_UNIT);
}

static void shprobe_analyse_frame(shprobe_view* view, shprobe_recent_frame* frame, const uint8_t* view_object)
{
    shprobe_view_window* window = &view->window;
    double matrix[SHPROBE_MATRIX_FLOATS], gradient_x[3], gradient_y[3], gradient_z[3];
    frame->is_analysed = 1;
    if (!shprobe_parse_matrix(view_object, matrix)) { window->bad_matrix++; return; }
    shprobe_gradients(matrix, gradient_x, gradient_y, gradient_z);
    if (shprobe_vector_length(gradient_x) <= 0.0 || shprobe_vector_length(gradient_y) <= 0.0) { window->bad_matrix++; return; }
    const int is_orthographic = fabs(matrix[3]) <= SHPROBE_ORTHOGRAPHIC_TOLERANCE && fabs(matrix[7]) <= SHPROBE_ORTHOGRAPHIC_TOLERANCE &&
                                fabs(matrix[11]) <= SHPROBE_ORTHOGRAPHIC_TOLERANCE && fabs(matrix[15] - 1.0) <= SHPROBE_ORTHOGRAPHIC_TOLERANCE;
    if (!is_orthographic) { window->nonorthographic++; view->texel_meters = 0.0; return; }
    window->analysed_frames++;
    view->texel_meters = 2.0 / (shprobe_vector_length(gradient_x) * SHPROBE_MAP_TEXELS);
    if (view->has_previous && view->previous_serial + 1u == frame->serial) shprobe_compare_with_previous(view, frame->counter, matrix);
    if (!view->has_previous || frame->serial > view->previous_serial) {
        memcpy(view->previous_matrix, matrix, sizeof matrix);
        view->previous_serial = frame->serial;
        view->previous_counter = frame->counter;
        view->has_previous = 1;
    }
}

static shprobe_view* shprobe_find_or_add_view(uint32_t view_constant)
{
    for (uint32_t index = 0; index < s_shprobe_view_count; index++)
        if (s_shprobe_views[index].view_constant == view_constant) return &s_shprobe_views[index];
    if (s_shprobe_view_count == SHPROBE_MAX_VIEWS) return NULL;
    shprobe_view* view = &s_shprobe_views[s_shprobe_view_count++];
    view->view_constant = view_constant;
    return view;
}

static shprobe_recent_frame* shprobe_find_recent_frame(shprobe_view* view, uint32_t counter)
{
    for (uint32_t index = 0; index < view->recent_count; index++)
        if (view->recent[index].counter == counter) return &view->recent[index];
    return NULL;
}

static uint32_t shprobe_header_offset_of_image_byte(const shprobe_recent_frame* frame, uint32_t kind, uint32_t image_index)
{
    uint32_t consumed = 0;
    for (uint32_t range = 0; range < frame->range_count[kind]; range++) {
        const uint32_t bytes = frame->ranges[kind][range].byte_count;
        if (image_index < consumed + bytes) return frame->ranges[kind][range].header_offset + (image_index - consumed);
        consumed += bytes;
    }
    return 0;
}

static int shprobe_frame_has_image_hash(const shprobe_recent_frame* frame, uint32_t kind, uint64_t hash)
{
    for (uint32_t index = 0; index < frame->image_count[kind]; index++)
        if (frame->images[kind][index].hash == hash) return 1;
    return 0;
}

static uint32_t shprobe_count_differing_bytes(const shprobe_header_image* first, const shprobe_header_image* second)
{
    const uint32_t shared = first->length < second->length ? first->length : second->length;
    uint32_t differing = first->length > second->length ? first->length - second->length : second->length - first->length;
    for (uint32_t index = 0; index < shared; index++) differing += first->bytes[index] != second->bytes[index];
    return differing;
}

static const shprobe_header_image* shprobe_closest_image(const shprobe_recent_frame* frame, uint32_t kind, const shprobe_header_image* image)
{
    const shprobe_header_image* closest = NULL;
    uint32_t fewest = UINT32_MAX;
    for (uint32_t index = 0; index < frame->image_count[kind]; index++) {
        const uint32_t differing = shprobe_count_differing_bytes(&frame->images[kind][index], image);
        if (differing < fewest) { fewest = differing; closest = &frame->images[kind][index]; }
    }
    return closest;
}

typedef struct {
    char* buffer;
    size_t capacity;
    size_t length;
} shprobe_text;

static void shprobe_append(shprobe_text* text, const char* format, ...)
{
    if (text->length >= text->capacity) return;
    va_list arguments;
    va_start(arguments, format);
    const int written = vsnprintf(text->buffer + text->length, text->capacity - text->length, format, arguments);
    va_end(arguments);
    if (written > 0) text->length += (size_t)written < text->capacity - text->length ? (size_t)written : text->capacity - text->length - 1u;
}

static void shprobe_append_image(shprobe_text* text, const shprobe_recent_frame* frame, uint32_t kind, const shprobe_header_image* image)
{
    uint32_t consumed = 0;
    for (uint32_t range = 0; range < frame->range_count[kind]; range++) {
        shprobe_append(text, " hdr+0x%02X:", frame->ranges[kind][range].header_offset);
        for (uint32_t byte = 0; byte < frame->ranges[kind][range].byte_count && consumed < image->length; byte++)
            shprobe_append(text, "%02X", image->bytes[consumed++]);
    }
}

static const char* shprobe_job_name(uint32_t kind)
{
    return kind == SHPROBE_JOB_210 ? "210" : "208";
}

static shprobe_view* shprobe_far_view_locked(uint32_t* orthographic_count);

/* the first two header changes of the far view, in hex: the image that is new in this frame and the image of the previous frame closest to it */
static void shprobe_log_header_change(const shprobe_view* view, uint32_t kind, const shprobe_recent_frame* previous, const shprobe_recent_frame* current)
{
    if (s_shprobe_header_diff_logs >= SHPROBE_MAX_HEADER_DIFF_LOGS || view != shprobe_far_view_locked(NULL)) return;
    const shprobe_header_image* changed_image = NULL;
    for (uint32_t index = 0; index < current->image_count[kind] && !changed_image; index++)
        if (!shprobe_frame_has_image_hash(previous, kind, current->images[kind][index].hash)) changed_image = &current->images[kind][index];
    const shprobe_header_image* closest = changed_image ? shprobe_closest_image(previous, kind, changed_image) : NULL;
    char buffer[SHPROBE_LOG_LINE_BYTES];
    shprobe_text text = { buffer, sizeof buffer, 0 };
    buffer[0] = '\0';
    s_shprobe_header_diff_logs++;
    shprobe_append(&text, "[shprobe] far view 0x%08X job %s header changed, counter %u -> %u (jobs %u -> %u, images kept %u -> %u).", view->view_constant,
                   shprobe_job_name(kind), previous->counter, current->counter, previous->header_jobs[kind], current->header_jobs[kind],
                   previous->image_count[kind], current->image_count[kind]);
    if (changed_image) {
        shprobe_append(&text, " New:");
        shprobe_append_image(&text, current, kind, changed_image);
    } else {
        shprobe_append(&text, " No new image among the kept ones (the set or its size changed).");
    }
    if (closest) {
        shprobe_append(&text, " Closest before:");
        shprobe_append_image(&text, previous, kind, closest);
        shprobe_append(&text, " Differing bytes at hdr+");
        uint32_t listed = 0;
        const uint32_t shared = closest->length < changed_image->length ? closest->length : changed_image->length;
        for (uint32_t index = 0; index < shared && listed < SHPROBE_MAX_DIFF_OFFSETS; index++)
            if (closest->bytes[index] != changed_image->bytes[index]) {
                shprobe_append(&text, "%s0x%02X", listed ? " " : "", shprobe_header_offset_of_image_byte(current, kind, index));
                listed++;
            }
        if (!listed) shprobe_append(&text, "(none)");
    }
    shprobe_append(&text, "\n");
    fputs(buffer, stderr);
}

static void shprobe_compare_frame_hashes(shprobe_view* view, uint32_t kind, const shprobe_recent_frame* previous, const shprobe_recent_frame* current)
{
    shprobe_view_window* window = &view->window;
    if (previous->stream_jobs[kind] && current->stream_jobs[kind]) {
        window->stream_compared[kind]++;
        window->stream_changed[kind] += previous->stream_jobs[kind] != current->stream_jobs[kind] ||
                                        previous->stream_signature[kind] != current->stream_signature[kind];
    }
    if (previous->header_jobs[kind] && current->header_jobs[kind]) {
        const int is_changed = previous->header_jobs[kind] != current->header_jobs[kind] ||
                               previous->header_signature[kind] != current->header_signature[kind];
        window->header_compared[kind]++;
        window->header_changed[kind] += is_changed;
        if (is_changed) shprobe_log_header_change(view, kind, previous, current);
    }
}

/* a frame record is complete once it leaves the ring of recent frames: its jobs have all arrived */
static void shprobe_finish_frame(shprobe_view* view, const shprobe_recent_frame* frame)
{
    shprobe_view_window* window = &view->window;
    window->finalized_frames++;
    for (uint32_t kind = 0; kind < SHPROBE_JOB_KINDS; kind++) {
        window->setups[kind] += frame->setups[kind];
        window->counted[kind] += frame->counted[kind];
        window->setup_count_differ_frames[kind] += frame->setups[kind] != frame->counted[kind];
    }
    if (view->has_previous_final && view->previous_final.serial + 1u == frame->serial)
        for (uint32_t kind = 0; kind < SHPROBE_JOB_KINDS; kind++) shprobe_compare_frame_hashes(view, kind, &view->previous_final, frame);
    view->previous_final = *frame;
    view->has_previous_final = 1;
}

static void shprobe_note_counter_step(shprobe_view* view, uint32_t counter)
{
    shprobe_view_window* window = &view->window;
    if (view->has_last_counter) {
        const uint32_t step = counter - view->last_counter;
        if (step == 1u) {
            view->consecutive_run++;
        } else {
            const uint32_t magnitude = (int32_t)step < 0 ? 0u - step : step;
            window->counter_gaps++;
            if (magnitude > window->max_counter_step) window->max_counter_step = magnitude;
            view->consecutive_run = 1;
        }
    } else {
        view->consecutive_run = 1;
    }
    if (view->consecutive_run > view->longest_run) view->longest_run = view->consecutive_run;
    view->last_counter = counter;
    view->has_last_counter = 1;
}

static shprobe_recent_frame* shprobe_start_frame(shprobe_view* view, uint32_t counter)
{
    shprobe_recent_frame* frame = &view->recent[view->recent_next];
    if (view->recent_count == SHPROBE_RECENT_FRAMES) shprobe_finish_frame(view, frame);
    view->recent_next = (view->recent_next + 1u) % SHPROBE_RECENT_FRAMES;
    if (view->recent_count < SHPROBE_RECENT_FRAMES) view->recent_count++;
    memset(frame, 0, sizeof *frame);
    frame->counter = counter;
    frame->serial = ++view->frame_serial;
    view->window.frames++;
    shprobe_note_counter_step(view, counter);
    return frame;
}

static shprobe_recent_frame* shprobe_frame_for_counter(shprobe_view* view, uint32_t counter)
{
    shprobe_recent_frame* frame = shprobe_find_recent_frame(view, counter);
    return frame ? frame : shprobe_start_frame(view, counter);
}

static void shprobe_keep_setup_object(const shprobe_setup_note* note)
{
    shprobe_setup_object* kept = &t_shprobe_setup_object;
    kept->is_valid = note->view_object != NULL;
    if (!kept->is_valid) return;
    kept->view_constant = note->view_constant;
    kept->header_counter = note->header_counter;
    memcpy(kept->bytes, note->view_object, sizeof kept->bytes);
}

/* the copy a setup of this very job (same view, same counter) left on this thread, or NULL; either way it is used up */
static const uint8_t* shprobe_take_setup_object(const shprobe_job_note* note)
{
    shprobe_setup_object* kept = &t_shprobe_setup_object;
    const int is_this_job = kept->is_valid && kept->view_constant == note->view_constant && kept->header_counter == note->header_counter;
    kept->is_valid = 0;
    return is_this_job ? kept->bytes : NULL;
}

static void shprobe_compare_object_across_walk(shprobe_view_window* window, const uint8_t* at_setup, const uint8_t* at_count)
{
    window->walk_compared++;
    if (memcmp(at_setup, at_count, SHPROBE_VIEW_OBJECT_BYTES) == 0) return;
    window->walk_object_changed++;
    window->walk_counter_changed += shprobe_be32(at_setup + SHPROBE_VIEW_OBJECT_COUNTER_INDEX) != shprobe_be32(at_count + SHPROBE_VIEW_OBJECT_COUNTER_INDEX);
}

/* the gate 2 checks run on what setup read (what the cache would see); a job whose setup left no copy is judged on the read after the walk, and counted as such */
static void shprobe_check_view_object(shprobe_view* view, shprobe_recent_frame* frame, const shprobe_job_note* note, const uint8_t* at_setup)
{
    shprobe_view_window* window = &view->window;
    const uint8_t* object = at_setup ? at_setup : note->view_object;
    if (at_setup && note->view_object) shprobe_compare_object_across_walk(window, at_setup, note->view_object);
    if (!object) { window->object_unreadable++; return; }
    if (at_setup) window->object_judged_at_setup++;
    else window->object_judged_at_count++;
    if (shprobe_be32(object) == note->view_constant) window->self_match++;
    else window->self_mismatch++;
    if (shprobe_be32(object + SHPROBE_VIEW_OBJECT_COUNTER_INDEX) != note->header_counter) { window->counter_mismatch++; return; }
    window->counter_match++;
    if (!frame->is_analysed) shprobe_analyse_frame(view, frame, object);
}

void shprobe_note_job(const shprobe_job_note* note)
{
    if (!shprobe_enabled() || note->job_kind >= SHPROBE_JOB_KINDS) return;
    const uint8_t* at_setup = note->is_shadow_view ? shprobe_take_setup_object(note) : NULL;
    pthread_mutex_lock(&s_shprobe_lock);
    s_shprobe_flag_jobs[note->job_kind][note->view_flags & SHPROBE_FLAG_MASK]++;
    s_shprobe_flag_items[note->job_kind][note->view_flags & SHPROBE_FLAG_MASK] += note->items_emitted;
    if (note->is_shadow_view) {
        shprobe_view* view = shprobe_find_or_add_view(note->view_constant);
        if (!view) {
            s_shprobe_other_jobs[note->job_kind]++;
            s_shprobe_other_items[note->job_kind] += note->items_emitted;
        } else {
            view->window.jobs[note->job_kind]++;
            view->window.items[note->job_kind] += note->items_emitted;
            shprobe_recent_frame* frame = shprobe_frame_for_counter(view, note->header_counter);
            frame->items[note->job_kind] += note->items_emitted;
            frame->counted[note->job_kind]++;
            const uint32_t frame_items = frame->items[SHPROBE_JOB_210] + frame->items[SHPROBE_JOB_208];
            if (frame_items > view->window.max_frame_items) view->window.max_frame_items = frame_items;
            shprobe_check_view_object(view, frame, note, at_setup);
        }
    }
    pthread_mutex_unlock(&s_shprobe_lock);
}

static void shprobe_record_stream(shprobe_recent_frame* frame, const shprobe_setup_note* note)
{
    const uint32_t kind = note->job_kind;
    if (!note->stream_bytes) return;
    frame->stream_jobs[kind]++;
    frame->stream_signature[kind] += shprobe_signature_term(note->stream_hash);
}

static void shprobe_record_header_image(shprobe_recent_frame* frame, const shprobe_setup_note* note)
{
    const uint32_t kind = note->job_kind;
    const uint32_t length = note->header_image_bytes < SHPROBE_HEADER_IMAGE_BYTES ? note->header_image_bytes : SHPROBE_HEADER_IMAGE_BYTES;
    if (!length) return;
    const uint64_t hash = shprobe_hash_bytes(note->header_image, length);
    frame->header_jobs[kind]++;
    frame->header_signature[kind] += shprobe_signature_term(hash);
    frame->range_count[kind] = note->range_count < SHPROBE_HEADER_RANGES ? note->range_count : SHPROBE_HEADER_RANGES;
    memcpy(frame->ranges[kind], note->ranges, frame->range_count[kind] * sizeof note->ranges[0]);
    if (frame->image_count[kind] >= SHPROBE_FRAME_IMAGES || shprobe_frame_has_image_hash(frame, kind, hash)) return;
    shprobe_header_image* image = &frame->images[kind][frame->image_count[kind]++];
    image->hash = hash;
    image->length = length;
    memcpy(image->bytes, note->header_image, length);
}

void shprobe_note_setup(const shprobe_setup_note* note)
{
    if (!shprobe_enabled() || note->job_kind >= SHPROBE_JOB_KINDS || !note->is_shadow_view) return;
    shprobe_keep_setup_object(note);
    pthread_mutex_lock(&s_shprobe_lock);
    shprobe_view* view = shprobe_find_or_add_view(note->view_constant);
    if (view) {
        shprobe_recent_frame* frame = shprobe_frame_for_counter(view, note->header_counter);
        frame->setups[note->job_kind]++;
        shprobe_record_stream(frame, note);
        shprobe_record_header_image(frame, note);
    }
    pthread_mutex_unlock(&s_shprobe_lock);
}

/* the far cascade is the orthographic view with the largest texel, once the three cascades are known */
static shprobe_view* shprobe_far_view_locked(uint32_t* orthographic_count)
{
    shprobe_view* far_view = NULL;
    uint32_t known = 0;
    for (uint32_t index = 0; index < s_shprobe_view_count; index++) {
        shprobe_view* view = &s_shprobe_views[index];
        if (view->texel_meters <= 0.0) continue;
        known++;
        if (!far_view || view->texel_meters > far_view->texel_meters) far_view = view;
    }
    if (orthographic_count) *orthographic_count = known;
    return known >= SHPROBE_FAR_MIN_ORTHOGRAPHIC_VIEWS ? far_view : NULL;
}

int shprobe_view_is_far(uint32_t view_constant)
{
    if (!shprobe_enabled()) return 0;
    pthread_mutex_lock(&s_shprobe_lock);
    const shprobe_view* far_view = shprobe_far_view_locked(NULL);
    const int is_far = far_view && far_view->view_constant == view_constant;
    pthread_mutex_unlock(&s_shprobe_lock);
    return is_far;
}

int shprobe_claim_far_header_log(uint32_t view_constant)
{
    if (!shprobe_enabled()) return 0;
    pthread_mutex_lock(&s_shprobe_lock);
    const shprobe_view* far_view = shprobe_far_view_locked(NULL);
    const int is_claimed = far_view && far_view->view_constant == view_constant && s_shprobe_header_logs < SHPROBE_MAX_HEADER_LOGS &&
                           (s_shprobe_header_logs == 0 || s_shprobe_header_logged_view != view_constant);
    if (is_claimed) {
        s_shprobe_header_logged_view = view_constant;
        s_shprobe_header_logs++;
    }
    pthread_mutex_unlock(&s_shprobe_lock);
    return is_claimed;
}

static void shprobe_note_one_instance(const shprobe_instance_sample* sample)
{
    shprobe_instance_window* window = &s_shprobe_instance_window;
    const uint64_t hash = shprobe_hash_bytes(sample->transform_big_endian, SHPROBE_TRANSFORM_BYTES);
    const uint32_t first = (sample->instance_address * SHPROBE_HASH_MIX ^ sample->transform_address) * SHPROBE_HASH_MIX % SHPROBE_INSTANCE_SLOTS;
    window->samples++;
    shprobe_instance_slot* empty = NULL;
    for (uint32_t probe = 0; probe < SHPROBE_INSTANCE_PROBES; probe++) {
        shprobe_instance_slot* slot = &s_shprobe_instances[(first + probe) % SHPROBE_INSTANCE_SLOTS];
        if (!slot->is_used) { if (!empty) empty = slot; continue; }
        if (slot->instance_address != sample->instance_address || slot->transform_address != sample->transform_address) continue;
        if (slot->transform_hash == hash) window->unchanged++;
        else { window->changed++; slot->transform_hash = hash; }
        return;
    }
    window->appeared++;
    shprobe_instance_slot* target = empty;
    if (!target) { target = &s_shprobe_instances[first]; window->evictions++; }
    target->instance_address = sample->instance_address;
    target->transform_address = sample->transform_address;
    target->transform_hash = hash;
    target->is_used = 1;
}

void shprobe_note_instances(uint32_t view_constant, const shprobe_instance_sample* samples, uint32_t sample_count, uint32_t unreadable_count)
{
    if (!shprobe_enabled()) return;
    pthread_mutex_lock(&s_shprobe_lock);
    if (!s_shprobe_instance_view_set || s_shprobe_instance_view != view_constant) {
        memset(s_shprobe_instances, 0, sizeof s_shprobe_instances);
        s_shprobe_instance_view = view_constant;
        s_shprobe_instance_view_set = 1;
    }
    for (uint32_t index = 0; index < sample_count; index++) shprobe_note_one_instance(&samples[index]);
    s_shprobe_instance_window.unreadable += unreadable_count;
    pthread_mutex_unlock(&s_shprobe_lock);
}

/* ------------------------------------------------------------------------------------------------------------------ */
/* RSX side: shadow passes and draws on zeta 0x0F2F0000                                                                */
/* ------------------------------------------------------------------------------------------------------------------ */

typedef struct {
    uint32_t draws;
    uint32_t clamped;
    uint32_t by_source[SHPROBE_SOURCES];
    uint32_t static_after_dynamic;   /* vertex cache hits drawn after the first draw of the pass that was not one */
} shprobe_tally;

typedef struct {
    uint64_t draws;
    uint64_t clamped;
    uint64_t by_source[SHPROBE_SOURCES];
    uint64_t static_after_dynamic;
    uint32_t max_draws;
} shprobe_window_tally;

typedef struct {
    uint32_t clear_passes, runs, is_in_run, has_pending, shadow_draws;
    shprobe_tally by_clear[SHPROBE_CLASSES];
    shprobe_tally by_run[SHPROBE_MAX_RUNS];
    shprobe_tally pending;
    shprobe_tally by_mask[SHPROBE_CLASSES];
    uint32_t mask_draws[SHPROBE_CLASSES];
} shprobe_rsx_frame;

typedef struct {
    uint32_t frames, shadow_frames;
    uint64_t passes_histogram[SHPROBE_METHODS][SHPROBE_HISTOGRAM_BINS];
    shprobe_window_tally tally[SHPROBE_METHODS][SHPROBE_CLASSES];
    uint64_t far_passes[SHPROBE_METHODS];
    uint64_t far_dynamic_passes[SHPROBE_METHODS];
    uint64_t mask_draws[SHPROBE_CLASSES];
    uint64_t agreeing_frames, disagreeing_frames;
} shprobe_rsx_window;

static shprobe_rsx_frame s_shprobe_rsx_frame;
static shprobe_rsx_window s_shprobe_rsx_window;
static uint64_t s_shprobe_window_start_ns;
static char s_shprobe_output[SHPROBE_OUTPUT_BYTES];

static uint32_t shprobe_class_of_index(uint32_t index)
{
    return index < SHPROBE_CASCADES ? index : SHPROBE_CLASS_OTHER;
}

/* the register state alone: the game sets (0, 1, 0) on every caster draw, so this reads near 100% and does not mean a caster was clamped at the near plane */
static int shprobe_is_clamp_state_set(uint32_t zmin_max_control)
{
    return (zmin_max_control & SHPROBE_ZMIN_MAX_CLAMP_BITS) != 0 || (zmin_max_control & SHPROBE_ZMIN_MAX_CLIP_BITS) == 0;
}

static float shprobe_float_of_register(uint32_t value)
{
    float result;
    memcpy(&result, &value, sizeof result);
    return result;
}

static uint32_t shprobe_mask_class(float lower_bound, float upper_bound)
{
    if (upper_bound >= SHPROBE_MASK_UPPER_BOUND_FULL && lower_bound >= SHPROBE_MASK_FAR_MIN_LOWER_BOUND && lower_bound < SHPROBE_MASK_UPPER_BOUND_FULL)
        return SHPROBE_CLASS_FAR;
    if (upper_bound < SHPROBE_MASK_UPPER_BOUND_FULL && lower_bound <= SHPROBE_MASK_NEAR_LOWER_BOUND_MAX && upper_bound >= SHPROBE_MASK_NEAR_UPPER_BOUND_MIN)
        return SHPROBE_CLASS_NEAR;
    if (upper_bound < SHPROBE_MASK_UPPER_BOUND_FULL && lower_bound >= SHPROBE_MASK_MID_LOWER_BOUND_MIN) return SHPROBE_CLASS_MID;
    return SHPROBE_CLASS_OTHER;
}

/* where the draw's vertices came from, as the draw engine knows it at the submit point: an Edge item the GPU fills (needs
 * PS3RECOMP_EDGE_GPUSKIN=1), vertices that came down the FIFO, a vertex cache hit (the same bytes in two frames: guest static), or the rest
 * (a first sighting, bytes that change, or a draw the cache does not take) */
static uint32_t shprobe_vertex_source(void)
{
    if (s_eg.touch) return SHPROBE_SOURCE_EDGE;
    if (dc.inl) return SHPROBE_SOURCE_INLINE;
    if (dc.vbuf || dc.vce) return SHPROBE_SOURCE_CACHED;
    return SHPROBE_SOURCE_UNCACHED;
}

static int shprobe_tally_has_dynamic_draw(const shprobe_tally* tally)
{
    return tally->draws > tally->by_source[SHPROBE_SOURCE_CACHED];
}

static void shprobe_tally_add(shprobe_tally* tally, int is_clamped, uint32_t source)
{
    tally->static_after_dynamic += source == SHPROBE_SOURCE_CACHED && shprobe_tally_has_dynamic_draw(tally);
    tally->draws++;
    tally->clamped += is_clamped != 0;
    tally->by_source[source]++;
}

static void shprobe_tally_merge(shprobe_tally* target, const shprobe_tally* addition)
{
    target->draws += addition->draws;
    target->clamped += addition->clamped;
    target->static_after_dynamic += addition->static_after_dynamic;
    for (uint32_t source = 0; source < SHPROBE_SOURCES; source++) target->by_source[source] += addition->by_source[source];
}

static void shprobe_attribute_pending_run(shprobe_rsx_frame* frame, uint32_t mask_class)
{
    if (!frame->has_pending) return;
    shprobe_tally_merge(&frame->by_mask[mask_class], &frame->pending);
    memset(&frame->pending, 0, sizeof frame->pending);
    frame->has_pending = 0;
}

static __attribute__((noinline)) void shprobe_rsx_depth_clear(uint32_t zeta_offset)
{
    if (!shprobe_enabled() || zeta_offset != SHPROBE_SHADOW_ZETA_OFFSET) return;
    s_shprobe_rsx_frame.clear_passes++;
}

static void shprobe_count_shadow_draw(shprobe_rsx_frame* frame)
{
    const int is_clamped = shprobe_is_clamp_state_set(rsx_dsp_reg(&g.rsx, SHPROBE_REG_ZMIN_MAX_CONTROL));
    const uint32_t source = shprobe_vertex_source();
    frame->shadow_draws++;
    const uint32_t clear_class = frame->clear_passes ? shprobe_class_of_index(frame->clear_passes - 1u) : SHPROBE_CLASS_OTHER;
    shprobe_tally_add(&frame->by_clear[clear_class], is_clamped, source);
    if (!frame->is_in_run) {
        shprobe_attribute_pending_run(frame, SHPROBE_CLASS_OTHER);
        frame->runs++;
        frame->is_in_run = 1;
    }
    const uint32_t run_index = frame->runs - 1u;
    if (run_index < SHPROBE_MAX_RUNS) shprobe_tally_add(&frame->by_run[run_index], is_clamped, source);
    shprobe_tally_add(&frame->pending, is_clamped, source);
    frame->has_pending = 1;
}

static void shprobe_count_other_draw(shprobe_rsx_frame* frame)
{
    frame->is_in_run = 0;
    if (!(rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_ENABLE) & 1u)) return;
    const uint32_t mask_class = shprobe_mask_class(shprobe_float_of_register(rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MIN)),
                                                   shprobe_float_of_register(rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MAX)));
    if (mask_class == SHPROBE_CLASS_OTHER) return;
    frame->mask_draws[mask_class]++;
    shprobe_attribute_pending_run(frame, mask_class);
}

static __attribute__((noinline)) void shprobe_rsx_draw(void)
{
    if (!shprobe_enabled()) return;
    if (eng_is_shadow_caster(&g.rsx)) shprobe_count_shadow_draw(&s_shprobe_rsx_frame);
    else shprobe_count_other_draw(&s_shprobe_rsx_frame);
}

static uint32_t shprobe_histogram_bin(uint32_t passes)
{
    return passes < SHPROBE_HISTOGRAM_BINS ? passes : SHPROBE_HISTOGRAM_BINS - 1u;
}

static void shprobe_add_method_frame(shprobe_rsx_window* window, uint32_t method, uint32_t passes, const shprobe_tally* by_class)
{
    window->passes_histogram[method][shprobe_histogram_bin(passes)]++;
    for (uint32_t class_index = 0; class_index < SHPROBE_CLASSES; class_index++) {
        shprobe_window_tally* total = &window->tally[method][class_index];
        total->draws += by_class[class_index].draws;
        total->clamped += by_class[class_index].clamped;
        total->static_after_dynamic += by_class[class_index].static_after_dynamic;
        for (uint32_t source = 0; source < SHPROBE_SOURCES; source++) total->by_source[source] += by_class[class_index].by_source[source];
        if (by_class[class_index].draws > total->max_draws) total->max_draws = by_class[class_index].draws;
    }
}

static void shprobe_finish_rsx_frame(shprobe_rsx_frame* frame, shprobe_rsx_window* window)
{
    shprobe_attribute_pending_run(frame, SHPROBE_CLASS_OTHER);
    shprobe_tally by_run_class[SHPROBE_CLASSES];
    memset(by_run_class, 0, sizeof by_run_class);
    for (uint32_t run = 0; run < SHPROBE_MAX_RUNS && run < frame->runs; run++)
        shprobe_tally_merge(&by_run_class[shprobe_class_of_index(run)], &frame->by_run[run]);
    window->frames++;
    if (frame->shadow_draws) window->shadow_frames++;
    shprobe_add_method_frame(window, SHPROBE_BY_CLEAR, frame->clear_passes, frame->by_clear);
    shprobe_add_method_frame(window, SHPROBE_BY_RUN, frame->runs, by_run_class);
    shprobe_add_method_frame(window, SHPROBE_BY_MASK, frame->mask_draws[SHPROBE_CLASS_NEAR] + frame->mask_draws[SHPROBE_CLASS_MID] + frame->mask_draws[SHPROBE_CLASS_FAR],
                             frame->by_mask);
    window->far_passes[SHPROBE_BY_CLEAR] += frame->clear_passes >= SHPROBE_CASCADES;
    window->far_passes[SHPROBE_BY_RUN] += frame->runs >= SHPROBE_CASCADES;
    window->far_passes[SHPROBE_BY_MASK] += frame->mask_draws[SHPROBE_CLASS_FAR] != 0;
    window->far_dynamic_passes[SHPROBE_BY_CLEAR] += shprobe_tally_has_dynamic_draw(&frame->by_clear[SHPROBE_CLASS_FAR]);
    window->far_dynamic_passes[SHPROBE_BY_RUN] += shprobe_tally_has_dynamic_draw(&by_run_class[SHPROBE_CLASS_FAR]);
    window->far_dynamic_passes[SHPROBE_BY_MASK] += shprobe_tally_has_dynamic_draw(&frame->by_mask[SHPROBE_CLASS_FAR]);
    for (uint32_t class_index = 0; class_index < SHPROBE_CLASSES; class_index++) window->mask_draws[class_index] += frame->mask_draws[class_index];
    const uint32_t far_by_clear = frame->by_clear[SHPROBE_CLASS_FAR].draws, far_by_run = by_run_class[SHPROBE_CLASS_FAR].draws;
    const uint32_t far_by_mask = frame->by_mask[SHPROBE_CLASS_FAR].draws;
    if (far_by_clear == far_by_run && far_by_run == far_by_mask) window->agreeing_frames++;
    else window->disagreeing_frames++;
    memset(frame, 0, sizeof *frame);
}

/* ------------------------------------------------------------------------------------------------------------------ */
/* the 10 s line group                                                                                                 */
/* ------------------------------------------------------------------------------------------------------------------ */

static int shprobe_compare_floats(const void* first, const void* second)
{
    const float a = *(const float*)first, b = *(const float*)second;
    return (a > b) - (a < b);
}

static double shprobe_per_frame(uint64_t total, uint64_t frames)
{
    return frames ? (double)total / (double)frames : 0.0;
}

static const char* shprobe_view_label(const shprobe_view* view, const shprobe_view* far_view, uint32_t orthographic_count, uint32_t rank)
{
    if (view->texel_meters <= 0.0) return "unmeasured";
    if (far_view && orthographic_count == SHPROBE_CASCADES) {
        static const char* const names[SHPROBE_CASCADES] = { "near", "mid", "far" };
        return names[rank];
    }
    return "ortho";
}

static uint32_t shprobe_texel_rank(const shprobe_view* view)
{
    uint32_t rank = 0;
    for (uint32_t index = 0; index < s_shprobe_view_count; index++)
        if (s_shprobe_views[index].texel_meters > 0.0 && s_shprobe_views[index].texel_meters < view->texel_meters) rank++;
    return rank;
}

static void shprobe_format_flag_histogram(shprobe_text* text, uint32_t job_kind, const char* name, const char* field)
{
    shprobe_append(text, "[shprobe] %s jobs(items) by %s flags:", name, field);
    int any = 0;
    for (uint32_t flags = 0; flags < SHPROBE_FLAG_VALUES; flags++) {
        if (!s_shprobe_flag_jobs[job_kind][flags]) continue;
        shprobe_append(text, " %02X:%llu(%llu)", flags, (unsigned long long)s_shprobe_flag_jobs[job_kind][flags],
                       (unsigned long long)s_shprobe_flag_items[job_kind][flags]);
        any = 1;
    }
    shprobe_append(text, "%s\n", any ? "" : " none");
}

static void shprobe_format_view(shprobe_text* text, shprobe_view* view, const shprobe_view* far_view, uint32_t orthographic_count)
{
    const shprobe_view_window* window = &view->window;
    const uint32_t rank = view->texel_meters > 0.0 ? shprobe_texel_rank(view) : 0u;
    shprobe_append(text, "[shprobe] view 0x%08X %s%s texel %.2f cm: j210 jobs %llu items %llu, j208 jobs %llu items %llu, frames %llu (items/frame %.1f, max %u)\n",
                   view->view_constant, shprobe_view_label(view, far_view, orthographic_count, rank), view == far_view ? " [far]" : "",
                   view->texel_meters * SHPROBE_METERS_TO_CENTIMETERS,
                   (unsigned long long)window->jobs[SHPROBE_JOB_210], (unsigned long long)window->items[SHPROBE_JOB_210],
                   (unsigned long long)window->jobs[SHPROBE_JOB_208], (unsigned long long)window->items[SHPROBE_JOB_208],
                   (unsigned long long)window->frames,
                   shprobe_per_frame(window->items[SHPROBE_JOB_210] + window->items[SHPROBE_JOB_208], window->frames), window->max_frame_items);
    shprobe_append(text, "[shprobe]   view object: counter match %llu mismatch %llu, unreadable %llu, self pointer ok %llu bad %llu, not orthographic %llu, bad matrix %llu; "
                         "judged on the read in setup %llu, on the read after the walk only %llu; changed during the walk %llu of %llu jobs with both reads (counter word %llu)\n",
                   (unsigned long long)window->counter_match, (unsigned long long)window->counter_mismatch,
                   (unsigned long long)window->object_unreadable, (unsigned long long)window->self_match,
                   (unsigned long long)window->self_mismatch, (unsigned long long)window->nonorthographic,
                   (unsigned long long)window->bad_matrix, (unsigned long long)window->object_judged_at_setup,
                   (unsigned long long)window->object_judged_at_count, (unsigned long long)window->walk_object_changed,
                   (unsigned long long)window->walk_compared, (unsigned long long)window->walk_counter_changed);
    float median = 0.0f;
    if (window->shift_count) {
        qsort(view->window.shift_samples, window->shift_count, sizeof(float), shprobe_compare_floats);
        median = view->window.shift_samples[window->shift_count / 2u];
    }
    shprobe_append(text, "[shprobe]   frame to frame (%llu pairs): scale changed %llu (max deviation %.3g), basis turned %llu (max %.3g deg), depth axis changed %llu (max %.3g); shift texels median %.2f max %.2f (%u samples), off a whole texel: max %.4f, frames over %.2f: %llu\n",
                   (unsigned long long)window->compared_frames, (unsigned long long)window->scale_changed, window->max_scale_deviation,
                   (unsigned long long)window->basis_changed, window->max_basis_degrees, (unsigned long long)window->depth_axis_changed,
                   window->max_depth_axis_deviation, (double)median, window->max_shift_texels, window->shift_count,
                   window->max_whole_texel_distance, SHPROBE_WHOLE_TEXEL_TOLERANCE, (unsigned long long)window->off_whole_texel_frames);
    const double fill_average = window->fill_pairs ? window->fill_sum / (double)window->fill_pairs : 0.0;
    const uint64_t counted_pairs = window->fill_pairs + window->invalidated_pairs;
    const double fill_with_invalidations = counted_pairs ? (window->fill_sum + (double)window->invalidated_pairs) / (double)counted_pairs : 0.0;
    shprobe_append(text, "[shprobe]   would-be strip fill over %llu shifted pairs: avg %.5f max %.5f; with the %llu pairs a scale change or basis turn would invalidate counted as 1.0: avg %.5f; z scale changed %llu (max deviation %.3g), together with an x or y scale change %llu\n",
                   (unsigned long long)window->fill_pairs, fill_average, window->fill_max, (unsigned long long)window->invalidated_pairs,
                   fill_with_invalidations, (unsigned long long)window->z_scale_changed, window->max_z_scale_deviation,
                   (unsigned long long)window->scale_and_z_changed);
    shprobe_append(text, "[shprobe]   counter gaps (not previous+1) %llu of %llu frames, largest step %u, longest consecutive run so far %u frames\n",
                   (unsigned long long)window->counter_gaps, (unsigned long long)window->frames, window->max_counter_step, view->longest_run);
    shprobe_append(text, "[shprobe]   finished frames %llu: setup calls vs counted jobs j210 %llu/%llu (frames differing %llu), j208 %llu/%llu (frames differing %llu); root stream / entry list hash set changed j210 %llu of %llu, j208 %llu of %llu; header hash set changed j210 %llu of %llu, j208 %llu of %llu\n",
                   (unsigned long long)window->finalized_frames,
                   (unsigned long long)window->setups[SHPROBE_JOB_210], (unsigned long long)window->counted[SHPROBE_JOB_210],
                   (unsigned long long)window->setup_count_differ_frames[SHPROBE_JOB_210],
                   (unsigned long long)window->setups[SHPROBE_JOB_208], (unsigned long long)window->counted[SHPROBE_JOB_208],
                   (unsigned long long)window->setup_count_differ_frames[SHPROBE_JOB_208],
                   (unsigned long long)window->stream_changed[SHPROBE_JOB_210], (unsigned long long)window->stream_compared[SHPROBE_JOB_210],
                   (unsigned long long)window->stream_changed[SHPROBE_JOB_208], (unsigned long long)window->stream_compared[SHPROBE_JOB_208],
                   (unsigned long long)window->header_changed[SHPROBE_JOB_210], (unsigned long long)window->header_compared[SHPROBE_JOB_210],
                   (unsigned long long)window->header_changed[SHPROBE_JOB_208], (unsigned long long)window->header_compared[SHPROBE_JOB_208]);
}

static void shprobe_format_culler_locked(shprobe_text* text)
{
    uint32_t orthographic_count = 0;
    const shprobe_view* far_view = shprobe_far_view_locked(&orthographic_count);
    shprobe_format_flag_histogram(text, SHPROBE_JOB_210, "j210", "hdr+0x38");
    shprobe_format_flag_histogram(text, SHPROBE_JOB_208, "j208", "hdr+0x18");
    for (uint32_t index = 0; index < s_shprobe_view_count; index++) {
        shprobe_view* view = &s_shprobe_views[index];
        if (view->window.jobs[SHPROBE_JOB_210] || view->window.jobs[SHPROBE_JOB_208] || view->window.frames)
            shprobe_format_view(text, view, far_view, orthographic_count);
    }
    if (s_shprobe_other_jobs[SHPROBE_JOB_210] || s_shprobe_other_jobs[SHPROBE_JOB_208])
        shprobe_append(text, "[shprobe] views beyond %u (other): j210 jobs %llu items %llu, j208 jobs %llu items %llu\n", SHPROBE_MAX_VIEWS,
                       (unsigned long long)s_shprobe_other_jobs[SHPROBE_JOB_210], (unsigned long long)s_shprobe_other_items[SHPROBE_JOB_210],
                       (unsigned long long)s_shprobe_other_jobs[SHPROBE_JOB_208], (unsigned long long)s_shprobe_other_items[SHPROBE_JOB_208]);
    const shprobe_instance_window* instances = &s_shprobe_instance_window;
    if (!far_view) {
        shprobe_append(text, "[shprobe] far view not identified (%u of %u orthographic views measured); j208 instance entries seen %llu\n",
                       orthographic_count, SHPROBE_FAR_MIN_ORTHOGRAPHIC_VIEWS, (unsigned long long)instances->samples);
        return;
    }
    const uint64_t far_frames = far_view->window.frames;
    shprobe_append(text, "[shprobe] far view 0x%08X j208 instances: entries %llu over %llu far frames; per far frame unchanged %.1f, transform changed %.1f, new (table misses) %.1f; evictions %llu, unreadable %llu\n",
                   far_view->view_constant, (unsigned long long)instances->samples, (unsigned long long)far_frames,
                   shprobe_per_frame(instances->unchanged, far_frames), shprobe_per_frame(instances->changed, far_frames),
                   shprobe_per_frame(instances->appeared, far_frames), (unsigned long long)instances->evictions,
                   (unsigned long long)instances->unreadable);
}

static void shprobe_format_pass_histogram(shprobe_text* text, const shprobe_rsx_window* window, uint32_t method, const char* name)
{
    shprobe_append(text, " %s", name);
    for (uint32_t bin = 0; bin < SHPROBE_HISTOGRAM_BINS; bin++)
        shprobe_append(text, " %u%s:%llu", bin, bin + 1u == SHPROBE_HISTOGRAM_BINS ? "+" : "", (unsigned long long)window->passes_histogram[method][bin]);
    shprobe_append(text, ";");
}

static void shprobe_format_method_draws(shprobe_text* text, const shprobe_rsx_window* window, uint32_t method, const char* name)
{
    static const char* const class_names[SHPROBE_CLASSES] = { "near", "mid", "far", "other" };
    shprobe_append(text, "[shprobe] rsx draws/frame by %s:", name);
    const uint64_t frames = window->shadow_frames;
    for (uint32_t class_index = 0; class_index < SHPROBE_CLASSES; class_index++)
        shprobe_append(text, " %s %.1f (max %u, clamp state set %.1f)", class_names[class_index],
                       shprobe_per_frame(window->tally[method][class_index].draws, frames), window->tally[method][class_index].max_draws,
                       shprobe_per_frame(window->tally[method][class_index].clamped, frames));
    shprobe_append(text, "\n");
}

static void shprobe_format_far_sources(shprobe_text* text, const shprobe_rsx_window* window)
{
    static const char* const source_names[SHPROBE_SOURCES] = { "guest static (vertex cache hit)", "uncached guest memory", "inline (FIFO)", "edge-gpu item" };
    static const char* const method_names[SHPROBE_METHODS] = { "depth clear", "draw run", "sun mask" };
    const uint64_t frames = window->shadow_frames;
    shprobe_append(text, "[shprobe] rsx far draws/frame by vertex source (%s | %s | %s); edge-gpu skinning %s:", method_names[SHPROBE_BY_CLEAR],
                   method_names[SHPROBE_BY_RUN], method_names[SHPROBE_BY_MASK], s_eg_on > 0 ? "on" : "off");
    for (uint32_t source = 0; source < SHPROBE_SOURCES; source++)
        shprobe_append(text, " %s %.1f | %.1f | %.1f;", source_names[source],
                       shprobe_per_frame(window->tally[SHPROBE_BY_CLEAR][SHPROBE_CLASS_FAR].by_source[source], frames),
                       shprobe_per_frame(window->tally[SHPROBE_BY_RUN][SHPROBE_CLASS_FAR].by_source[source], frames),
                       shprobe_per_frame(window->tally[SHPROBE_BY_MASK][SHPROBE_CLASS_FAR].by_source[source], frames));
    shprobe_append(text, "\n");
}

static double shprobe_percent(uint64_t part, uint64_t whole)
{
    return whole ? SHPROBE_PERCENT * (double)part / (double)whole : 0.0;
}

/* design gate 9: the share of far passes with a non-hit draw, and the hits drawn after a pass's first non-hit draw (a replay would have to put them after it) */
static void shprobe_format_far_dynamic_passes(shprobe_text* text, const shprobe_rsx_window* window)
{
    static const char* const method_names[SHPROBE_METHODS] = { "depth clear", "draw run", "sun mask" };
    shprobe_append(text, "[shprobe] rsx far passes with a draw that is not a vertex cache hit (gate 9: at most %u%% of far passes):", SHPROBE_GATE_9_PERCENT);
    for (uint32_t method = 0; method < SHPROBE_METHODS; method++)
        shprobe_append(text, " by %s %llu of %llu (%.1f%%);", method_names[method], (unsigned long long)window->far_dynamic_passes[method],
                       (unsigned long long)window->far_passes[method], shprobe_percent(window->far_dynamic_passes[method], window->far_passes[method]));
    shprobe_append(text, " far cache hits drawn after the first non-hit draw of the same pass, per far pass:");
    for (uint32_t method = 0; method < SHPROBE_METHODS; method++)
        shprobe_append(text, " by %s %llu (%.1f);", method_names[method], (unsigned long long)window->tally[method][SHPROBE_CLASS_FAR].static_after_dynamic,
                       shprobe_per_frame(window->tally[method][SHPROBE_CLASS_FAR].static_after_dynamic, window->far_passes[method]));
    shprobe_append(text, "\n");
}

static void shprobe_format_rsx(shprobe_text* text, const shprobe_rsx_window* window)
{
    shprobe_append(text, "[shprobe] rsx frames %u (with shadow draws %u); passes per frame, frames by count:", window->frames, window->shadow_frames);
    shprobe_format_pass_histogram(text, window, SHPROBE_BY_CLEAR, "by depth clear");
    shprobe_format_pass_histogram(text, window, SHPROBE_BY_RUN, "by draw run");
    shprobe_append(text, " mask draws (near/mid/far/other): %llu/%llu/%llu/%llu\n", (unsigned long long)window->mask_draws[SHPROBE_CLASS_NEAR],
                   (unsigned long long)window->mask_draws[SHPROBE_CLASS_MID], (unsigned long long)window->mask_draws[SHPROBE_CLASS_FAR],
                   (unsigned long long)window->mask_draws[SHPROBE_CLASS_OTHER]);
    shprobe_format_method_draws(text, window, SHPROBE_BY_CLEAR, "pass index (depth clears)");
    shprobe_format_method_draws(text, window, SHPROBE_BY_RUN, "draw run index");
    shprobe_format_method_draws(text, window, SHPROBE_BY_MASK, "sun mask that follows");
    shprobe_format_far_sources(text, window);
    shprobe_append(text, "[shprobe] rsx far passes in window: by depth clear %llu, by draw run %llu, by sun mask %llu; far draws agree across the three in %llu frames, differ in %llu\n",
                   (unsigned long long)window->far_passes[SHPROBE_BY_CLEAR], (unsigned long long)window->far_passes[SHPROBE_BY_RUN],
                   (unsigned long long)window->far_passes[SHPROBE_BY_MASK], (unsigned long long)window->agreeing_frames,
                   (unsigned long long)window->disagreeing_frames);
    shprobe_format_far_dynamic_passes(text, window);
}

static void shprobe_format_comparison_locked(shprobe_text* text, const shprobe_rsx_window* window)
{
    uint32_t orthographic_count = 0;
    const shprobe_view* far_view = shprobe_far_view_locked(&orthographic_count);
    if (!far_view) {
        shprobe_append(text, "[shprobe] compare: far view not identified (%u of %u orthographic views measured)\n", orthographic_count, SHPROBE_FAR_MIN_ORTHOGRAPHIC_VIEWS);
        return;
    }
    const shprobe_view_window* culler = &far_view->window;
    const double cull_210 = shprobe_per_frame(culler->items[SHPROBE_JOB_210], culler->frames);
    const double cull_208 = shprobe_per_frame(culler->items[SHPROBE_JOB_208], culler->frames);
    const double rsx_by_clear = shprobe_per_frame(window->tally[SHPROBE_BY_CLEAR][SHPROBE_CLASS_FAR].draws, window->shadow_frames);
    const double rsx_by_run = shprobe_per_frame(window->tally[SHPROBE_BY_RUN][SHPROBE_CLASS_FAR].draws, window->shadow_frames);
    const double rsx_by_mask = shprobe_per_frame(window->tally[SHPROBE_BY_MASK][SHPROBE_CLASS_FAR].draws, window->shadow_frames);
    shprobe_append(text, "[shprobe] compare far: cullers emit per far frame %.1f (j210 %.1f + j208 %.1f, %llu frames) against rsx far draws per frame %.1f by depth clear, %.1f by draw run, %.1f by sun mask; rsx/cullers %.2f; far passes: cullers %llu frames, rsx %llu by depth clear\n",
                   cull_210 + cull_208, cull_210, cull_208, (unsigned long long)culler->frames, rsx_by_clear, rsx_by_run, rsx_by_mask,
                   cull_210 + cull_208 > 0.0 ? rsx_by_clear / (cull_210 + cull_208) : 0.0, (unsigned long long)culler->frames,
                   (unsigned long long)window->far_passes[SHPROBE_BY_CLEAR]);
    if (orthographic_count != SHPROBE_CASCADES) return;
    for (uint32_t rank = 0; rank < SHPROBE_CLASS_FAR; rank++) {
        for (uint32_t index = 0; index < s_shprobe_view_count; index++) {
            const shprobe_view* view = &s_shprobe_views[index];
            if (view->texel_meters <= 0.0 || shprobe_texel_rank(view) != rank) continue;
            shprobe_append(text, "[shprobe] compare %s: cullers emit per frame %.1f against rsx draws per frame %.1f by depth clear\n", rank == SHPROBE_CLASS_NEAR ? "near" : "mid",
                           shprobe_per_frame(view->window.items[SHPROBE_JOB_210] + view->window.items[SHPROBE_JOB_208], view->window.frames),
                           shprobe_per_frame(window->tally[SHPROBE_BY_CLEAR][rank].draws, window->shadow_frames));
        }
    }
}

static void shprobe_reset_culler_window_locked(void)
{
    for (uint32_t index = 0; index < s_shprobe_view_count; index++) memset(&s_shprobe_views[index].window, 0, sizeof s_shprobe_views[index].window);
    memset(s_shprobe_other_jobs, 0, sizeof s_shprobe_other_jobs);
    memset(s_shprobe_other_items, 0, sizeof s_shprobe_other_items);
    memset(s_shprobe_flag_jobs, 0, sizeof s_shprobe_flag_jobs);
    memset(s_shprobe_flag_items, 0, sizeof s_shprobe_flag_items);
    memset(&s_shprobe_instance_window, 0, sizeof s_shprobe_instance_window);
}

static void shprobe_print_window(uint64_t now_ns)
{
    shprobe_text text = { s_shprobe_output, sizeof s_shprobe_output, 0 };
    s_shprobe_output[0] = '\0';
    shprobe_append(&text, "[shprobe] window %.1f s (frame-pair and hash counters trail the newest frame by up to %u frames)\n",
                   (double)(now_ns - s_shprobe_window_start_ns) / SHPROBE_NS_PER_SECOND, SHPROBE_RECENT_FRAMES - 1u);
    pthread_mutex_lock(&s_shprobe_lock);
    shprobe_format_culler_locked(&text);
    shprobe_format_rsx(&text, &s_shprobe_rsx_window);
    shprobe_format_comparison_locked(&text, &s_shprobe_rsx_window);
    shprobe_reset_culler_window_locked();
    pthread_mutex_unlock(&s_shprobe_lock);
    memset(&s_shprobe_rsx_window, 0, sizeof s_shprobe_rsx_window);
    fputs(s_shprobe_output, stderr);
}

static __attribute__((noinline)) void shprobe_rsx_frame_end(void)
{
    if (!shprobe_enabled()) return;
    shprobe_finish_rsx_frame(&s_shprobe_rsx_frame, &s_shprobe_rsx_window);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const uint64_t now_ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
    if (!s_shprobe_window_start_ns) { s_shprobe_window_start_ns = now_ns; return; }
    if (now_ns - s_shprobe_window_start_ns < SHPROBE_PRINT_INTERVAL_NS) return;
    shprobe_print_window(now_ns);
    s_shprobe_window_start_ns = now_ns;
}
