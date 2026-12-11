/* (occl) PS3RECOMP_OCCL_PROBE=<seconds> (default 0 = off): the main-pass occlusion probe.
 *
 * Diagnostic only; nothing it records changes what is drawn. Every <seconds> seconds
 * the next batch (one command buffer, normally one frame) is probed: each guest draw
 * of it that is not a shadow-map draw is wrapped in an occlusion query (non-precise),
 * all in one pool reset at the start of the command buffer, outside any render pass.
 * The sample counts are read when the batch completes (vk_batch_completed: after the
 * fence of its frame slot, so the render thread never waits for them) and
 * summarized in vk_occl_probe.h: how many draws put no sample on screen, by pass
 * class and by index-count bucket, plus the zero-sample draws with the most indices.
 *
 * What a draw is: the backend sees a guest draw at two places, vk_eng_draw_ex_body
 * and the fast record vk_fd_record (draw_vbuf_ib_again). Each is one engine draw and
 * one query, whether it records one vkCmdDrawIndexed, or two for FUNC_ADD_SIGNED
 * blending. Draws are never merged except in a shadow-map pass (vk_shadow_join /
 * vk_shadow_instances.inc, which needs the shadow depth target): those are counted,
 * not queried.
 *
 * Shadow pass: the draw's depth target is the one the engine tagged with guest offset
 * 0x0F2F0000 (vk_tag_depth_offset, route_shadow), the rule the shadow-instance and
 * route-timing code already use. Every other draw is queried and classified by its
 * target size, colour target count, depth target, depth test/write and blend.
 *
 * A zero count means: no sample passed depth, stencil and scissor tests of the draws
 * recorded before it in the batch. It is an upper bound on what the draw's final
 * visibility would give (a draw hidden only by a later draw still counts samples).
 *
 * Ground truth of the occlusion cull (HZ_OCCL=2 with HZ_OCCL_MARK=1, hz_occl_mark() == 1): at each
 * queried draw the probe also reads the marker job 204 wrote before the tested item
 * (rsx_draw_engine_occl_marker), and the report adds the cull ground truth lines of
 * vk_occl_probe.h. With the marker off nothing is read and no line is added.
 *
 * Threads: everything runs on the RSX thread (vk_begin, the draws, vk_batch_completed).
 * With PS3RECOMP_VK_THREADED=1 the draws are recorded by the worker: the probe stays off.
 * Included once, after the engine objects and the persistent vertex buffers exist. */
#include "vk_occl_probe.h"
#include "../../include/ps3emu/hz_occl.h"

extern uint32_t rsx_draw_engine_occl_marker(void);

static struct {
    int initialized, on;
    uint64_t start_ns;
    occl_schedule schedule;
    PFN_vkCmdBeginQuery cmd_begin;
    PFN_vkCmdEndQuery cmd_end;
    VkQueryPool pools[VK_FIF_MAX];
    occl_frame frames[VK_FIF_MAX];
    int truth_announced;
    occl_truth_totals truth_totals;
} s_occl;

/* The batch being recorded (slot s_fif_cur) is probed. */
#define VK_OCCL_ARMED() (s_occl.frames[s_fif_cur].armed)

/* The one gate of the ground truth: nothing reads the marker or reports without it. */
static int vk_occl_truth_gate_open(void)
{
    if (!hz_occl_mark()) return 0;
    if (!s_occl.truth_announced) {
        s_occl.truth_announced = 1;
        occl_truth_print_first_use(stderr);
    }
    return 1;
}

/* A frame is armed: the marker in force is the previous draw's value for its first draw. */
static __attribute__((noinline)) void vk_occl_seed_marker(occl_frame* frame)
{
    if (!vk_occl_truth_gate_open()) return;
    occl_frame_seed_marker(frame, rsx_draw_engine_occl_marker());
}

/* A queried draw is about to be recorded: which tested item, if any, is it. */
static __attribute__((noinline)) void vk_occl_note_marker(occl_frame* frame, int query, u32 depth_object)
{
    if (!vk_occl_truth_gate_open()) return;
    occl_frame_note_marker(frame, query, rsx_draw_engine_occl_marker(), depth_object);
}

/* The batch completed: what the cull would have hidden, against the samples its draws counted. */
static __attribute__((noinline)) void vk_occl_report_truth(const occl_frame* frame, const uint64_t* samples)
{
    if (!frame->truth_active) return;
    occl_truth truth;
    occl_truth_summarize(frame, samples, &truth);
    occl_truth_print(stderr, &truth);
    occl_truth_totals_add(&s_occl.truth_totals, &truth);
    occl_truth_print_totals(stderr, &s_occl.truth_totals);
}

enum { VK_OCCL_CONTENT_HASH_BYTES = 256 };
#define VK_OCCL_FNV_OFFSET 14695981039346656037ull
#define VK_OCCL_FNV_PRIME  1099511628211ull

static void vk_occl_init(void)
{
    s_occl.initialized = 1;
    const char* setting = getenv("PS3RECOMP_OCCL_PROBE");
    const uint32_t seconds = occl_parse_interval_seconds(setting);
    if (!seconds) return;
    if (s_tq.running) {
        fprintf(stderr, "[occl] PS3RECOMP_OCCL_PROBE=%s: probe off, the draws are recorded by the PS3RECOMP_VK_THREADED worker\n", setting);
        return;
    }
    s_occl.cmd_begin = (PFN_vkCmdBeginQuery)pvkGetDeviceProcAddr(s_vk.device, "vkCmdBeginQuery");
    s_occl.cmd_end = (PFN_vkCmdEndQuery)pvkGetDeviceProcAddr(s_vk.device, "vkCmdEndQuery");
    if (!s_occl.cmd_begin || !s_occl.cmd_end) {
        fprintf(stderr, "[occl] PS3RECOMP_OCCL_PROBE=%s: probe off, the device has no vkCmdBeginQuery / vkCmdEndQuery\n", setting);
        return;
    }
    VkPhysicalDeviceFeatures features;
    pvkGetPhysicalDeviceFeatures(s_vk.phys, &features);
    occl_schedule_init(&s_occl.schedule, seconds);
    s_occl.start_ns = ps3_ft_now();
    s_occl.on = 1;
    fprintf(stderr, "[occl] probe on: one batch every %u s, up to %u queried draws (occlusionQueryPrecise=%d, not used)\n",
            (unsigned)seconds, (unsigned)OCCL_QUERY_CAP, (int)features.occlusionQueryPrecise);
}

static VkQueryPool vk_occl_pool(u32 slot)
{
    if (s_occl.pools[slot]) return s_occl.pools[slot];
    VkQueryPoolCreateInfo info = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                   .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = OCCL_QUERY_CAP };
    const VkResult result = pvkCreateQueryPool(s_vk.device, &info, NULL, &s_occl.pools[slot]);
    if (result != VK_SUCCESS) {
        s_occl.pools[slot] = VK_NULL_HANDLE;
        s_occl.on = 0;
        fprintf(stderr, "[occl] probe off: vkCreateQueryPool failed (VkResult %d)\n", (int)result);
    }
    return s_occl.pools[slot];
}

static void vk_occl_drop_frame(occl_frame* frame)
{
    occl_frame_release(frame);
    occl_schedule_finish(&s_occl.schedule, ps3_ft_now(), 0);
}

/* A command buffer is begun (vk_begin): arm it when the next probe is due. The pool is
 * reset here, outside any render pass. */
static void vk_occl_frame_begin(void)
{
    if (__builtin_expect(!s_occl.initialized, 0)) vk_occl_init();
    if (!s_occl.on) return;
    occl_frame* frame = &s_occl.frames[s_fif_cur];
    if (frame->armed) vk_occl_drop_frame(frame);   /* its batch never completed: begun again */
    if (!s_batch.recording) return;                /* unbatched: no frame to speak of */
    const uint64_t now = ps3_ft_now();
    if (!occl_schedule_due(&s_occl.schedule, now)) return;
    const VkQueryPool pool = vk_occl_pool(s_fif_cur);
    if (!pool || !occl_frame_arm(frame, s_vk.presented, s_fif_cur, now)) return;
    vk_occl_seed_marker(frame);
    pvkCmdResetQueryPool(s_vk.cmd, pool, 0, OCCL_QUERY_CAP);
    occl_schedule_arm(&s_occl.schedule);
}

/* The batch of slot s_fif_cur has completed (its fence has been waited for): read its counts. */
static void vk_occl_frame_collect(void)
{
    if (!s_occl.on) return;
    occl_frame* frame = &s_occl.frames[s_fif_cur];
    if (!frame->armed) return;
    const uint64_t now = ps3_ft_now();
    const double seconds = (double)(frame->armed_ns - s_occl.start_ns) / 1e9;
    int counted = 0;
    if (frame->draw_count || frame->shadow_draws) {
        uint64_t* samples = frame->draw_count ? (uint64_t*)malloc((size_t)frame->draw_count * sizeof *samples) : NULL;
        VkResult result = VK_SUCCESS;
        if (frame->draw_count && samples)
            result = pvkGetQueryPoolResults(s_vk.device, s_occl.pools[s_fif_cur], 0, frame->draw_count,
                                            (size_t)frame->draw_count * sizeof *samples, samples, sizeof *samples,
                                            VK_QUERY_RESULT_64_BIT);
        occl_summary summary;
        if (frame->draw_count && !samples)
            fprintf(stderr, "[occl] frame %u: out of memory for %u counts\n", (unsigned)frame->frame_number, (unsigned)frame->draw_count);
        else if (result != VK_SUCCESS)
            fprintf(stderr, "[occl] frame %u: vkGetQueryPoolResults failed (VkResult %d), %u draws not read\n",
                    (unsigned)frame->frame_number, (int)result, (unsigned)frame->draw_count);
        else if (occl_summarize(frame, samples, &summary))
            fprintf(stderr, "[occl] frame %u: out of memory for the summary\n", (unsigned)frame->frame_number);
        else {
            occl_print(stderr, frame, &summary, seconds);
            vk_occl_report_truth(frame, samples);
            counted = frame->draw_count != 0;
        }
        free(samples);
    }
    occl_frame_release(frame);
    occl_schedule_finish(&s_occl.schedule, now, counted);
}

/* The batch was not submitted (vk_present_window_body): nothing will complete. */
static void vk_occl_frame_abort(void)
{
    if (s_occl.on && s_occl.frames[s_fif_cur].armed) vk_occl_drop_frame(&s_occl.frames[s_fif_cur]);
}

static void vk_occl_shutdown(void)
{
    for (u32 slot = 0; slot < VK_FIF_MAX; ++slot) {
        occl_frame_release(&s_occl.frames[slot]);
        if (s_occl.pools[slot]) pvkDestroyQueryPool(s_vk.device, s_occl.pools[slot], NULL);
    }
    memset(&s_occl, 0, sizeof s_occl);
}

typedef struct vk_occl_draw_desc {
    const vk_eng_pipe* program;
    u32 pipeline_id, width, height, color_targets, depth_object;
    int has_depth;
    const void* host_vertices;                       /* NULL: the vertices are in a persistent buffer */
    const u32* host_indices;                         /* NULL: persistent indices or none */
    VkBuffer persistent_vertices, persistent_indices;
    VkDeviceSize persistent_vertex_offset, persistent_index_offset;
    u32 vertex_count, stride, element_count;         /* element_count: indices, or vertices when not indexed */
} vk_occl_draw_desc;

static uint64_t vk_occl_content_id(const void* data, size_t bytes)
{
    const unsigned char* p = (const unsigned char*)data;
    uint64_t hash = VK_OCCL_FNV_OFFSET;
    if (bytes > VK_OCCL_CONTENT_HASH_BYTES) bytes = VK_OCCL_CONTENT_HASH_BYTES;
    for (size_t i = 0; i < bytes; i++) hash = (hash ^ p[i]) * VK_OCCL_FNV_PRIME;
    return occl_id_content(hash);
}

/* Persistent buffers: chunk number and offset (the engine reuses a handle's block while the
 * geometry is unchanged, so the id holds across frames). Host data: a hash of its first bytes. */
static uint64_t vk_occl_buffer_id(const void* host_data, size_t host_bytes, VkBuffer buffer, VkDeviceSize offset)
{
    if (host_data) return vk_occl_content_id(host_data, host_bytes);
    if (!buffer) return 0;
    for (u32 chunk = 0; chunk < s_vb.nchunks; chunk++)
        if (s_vb.chunk[chunk].buf == buffer) return occl_id_persistent(chunk, (u32)offset);
    return occl_id_unknown((u32)offset);
}

/* One engine draw is about to be recorded into the open pass. Shadow-map draws are
 * counted; any other gets a query, begun here. Returns the query to end after the
 * draw's last command (vk_occl_draw_end), or -1. */
static int vk_occl_draw_begin(const vk_occl_draw_desc* draw)
{
    occl_frame* frame = &s_occl.frames[s_fif_cur];
    if (draw->depth_object && draw->depth_object < VK_ENG_MAX_OBJ && s_eobj[draw->depth_object].route_shadow) {
        occl_frame_note_shadow(frame, draw->element_count);
        return -1;
    }
    const rsx_be_render_state* state = &draw->program->rs;
    const occl_pass_class pass = { .width = draw->width, .height = draw->height, .color_targets = draw->color_targets,
                                   .has_depth = draw->has_depth != 0, .depth_test = state->depth_test != 0,
                                   .depth_write = state->depth_write != 0, .blend = state->blend_enable != 0 };
    const occl_draw_key key = {
        .vertex_id = vk_occl_buffer_id(draw->host_vertices, (size_t)draw->vertex_count * draw->stride,
                                       draw->persistent_vertices, draw->persistent_vertex_offset),
        .index_id = vk_occl_buffer_id(draw->host_indices, (size_t)draw->element_count * sizeof(u32),
                                      draw->persistent_indices, draw->persistent_index_offset),
        .pipeline = draw->pipeline_id, .vertex_count = draw->vertex_count, .index_count = draw->element_count };
    const int query = occl_frame_add_draw(frame, &pass, &key);
    if (query < 0) return -1;
    vk_occl_note_marker(frame, query, draw->depth_object);
    VK_ORDER_SHADOW();
    s_occl.cmd_begin(s_vk.cmd, s_occl.pools[s_fif_cur], (u32)query, 0);
    return query;
}

static void vk_occl_draw_end(int query)
{
    s_occl.cmd_end(s_vk.cmd, s_occl.pools[s_fif_cur], (u32)query);
}
