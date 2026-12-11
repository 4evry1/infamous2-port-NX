/*
 * ps3recomp - (occl, 2026-12-10) HZ_OCCL: the backend half of the main-pass occlusion cull (fps3 round 7, design v2
 * sections 3.1, 5.3 steps 7-8, 5.10; contract engine/include/ps3emu/hz_occl.h rules 4, 6, 7).
 *
 * The engine's depth snapshot (vk_eng_depth_snapshot: one R32F copy of the main depth target per frame, made by either
 * return path) is reduced to at most 160 x 90 cells, the farthest depth of every image pixel an 8 x 8 block of guest
 * pixels overlaps, by one compute dispatch recorded in the same batch right after the copy. The cells go to a host-visible
 * buffer owned by the frame slot and are handed to the core in vk_batch_completed, after the fence of that slot's batch.
 *
 *  - Same batch: the engine releases the copy later, and vk_destroy_image keeps a released image in the dead list while a
 *    batch records (or the other slot is busy) until vk_batch_completed has run, so the dispatch always finds it alive.
 *  - Rows: the image row of a depth pixel is its guest window row (viewport epilogue rsx_draw_engine.c 8274-8278, the
 *    vertex stage's Y flip rsx_shader_spirv.cpp 15, a positive-height viewport at vp.y * k, 9113-9127; the snapshot reads
 *    the depth at gl_FragCoord or copies row for row), so no row is flipped. The window to image mapping is a pure scale
 *    (x by s_res.sx = xn / xd, y by s_res.s = q / 4) of the guest pixel's extent; vk_hiz_cell_span covers every image pixel
 *    that scale makes a cell's block overlap (floor of the start, ceil of the end).
 *  - Slot ownership: one buffer and one descriptor set per frame slot. The slot's previous batch has completed before the
 *    slot records again (vk_fif_advance waits its fence), so the host may rewrite both. A reduction still undelivered when
 *    the slot records the next one was lost (its batch never completed): it is aborted. The cells are filled with NaN
 *    (the contract's empty cell) before the dispatch is recorded, so a reduction that never ran can only read as empty.
 *  - Source (review M1): only the depth copy of the engine's light blit is reduced. The engine marks that call
 *    (rsx_draw_engine_occl_main_snapshot_begin / _end around its depth_snapshot call); vk_hiz_snap refuses every other
 *    snapshot (sun cascades, cropped cascades), counts it as "dropped: not main" and never hands it to the core.
 *  - Refused, each through hz_occl_force_off: batching off (the reduction is recorded in the frame's batch), recording by the
 *    PS3RECOMP_VK_THREADED worker, a failed pipeline, buffer or descriptor creation.
 *  - HZ_OCCL unset: vk_hiz_snap returns at its first statement, nothing is created, no entry point is loaded (the compute
 *    entry points are in the loader list already) and the other hooks return at once.
 */
#include "../../include/ps3emu/hz_occl.h"
#include "vk_hiz_spv.h"

enum {
    VK_HIZ_CELL_PX = HZ_OCCL_CELL_PX,
    VK_HIZ_SPAN_WORDS_MAX = 2 * (HZ_OCCL_GRID_W_MAX + HZ_OCCL_GRID_H_MAX),
    VK_HIZ_CELLS_OFFSET = 2048,                                   /* a multiple of the largest minStorageBufferOffsetAlignment (256) */
    VK_HIZ_BUFFER_BYTES = VK_HIZ_CELLS_OFFSET + HZ_OCCL_CELLS_MAX * 4,
    VK_HIZ_GROUP_EDGE = 8,                                        /* local_size of hiz_reduce.comp */
    VK_HIZ_QUARTER_STEPS = 4,                                     /* s_res.q counts the render scale in quarters */
    VK_HIZ_UNWRITTEN_BYTE = 0xFF                                  /* four of them are a NaN */
};
_Static_assert(VK_HIZ_SPAN_WORDS_MAX * 4 <= VK_HIZ_CELLS_OFFSET, "the span table must fit before the cells");
_Static_assert(VK_HIZ_CELLS_OFFSET % 256 == 0, "storage buffer ranges must be aligned");
#define VK_HIZ_REPORT_NS 10000000000ull

typedef struct vk_hiz_span { u32 first, end; } vk_hiz_span;       /* pixels [first, end) of one image axis */
typedef struct vk_hiz_scale { u32 num, den; } vk_hiz_scale;       /* image pixels per guest pixel: num / den */

/* The image pixels along one axis that the guest block of cell `cell` overlaps: [floor(start), ceil(end)) of the block
 * scaled, the block cut at the guest extent. The first cell starts at 0, the last ends at the image's end, so every image
 * pixel belongs to at least one cell. */
static vk_hiz_span vk_hiz_cell_span(u32 cell, u32 guest_extent, u32 image_extent, vk_hiz_scale scale)
{
    const u64 guest_first = (u64)cell * VK_HIZ_CELL_PX;
    if (!scale.den || guest_first >= guest_extent) return (vk_hiz_span){ 0, 0 };
    u64 guest_end = guest_first + VK_HIZ_CELL_PX;
    const int is_last_cell = guest_end >= guest_extent;
    if (is_last_cell) guest_end = guest_extent;
    u64 first = guest_first * scale.num / scale.den;
    u64 end = (guest_end * scale.num + scale.den - 1u) / scale.den;
    if (is_last_cell || end > image_extent) end = image_extent;
    if (first > end) first = end;
    return (vk_hiz_span){ (u32)first, (u32)end };
}

static vk_hiz_scale vk_hiz_scale_x(const vk_eng_obj* copy)
{
    if (copy->scaled && s_res.on && s_res.xd) return (vk_hiz_scale){ s_res.xn, s_res.xd };
    return (vk_hiz_scale){ 1u, 1u };
}

static vk_hiz_scale vk_hiz_scale_y(const vk_eng_obj* copy)
{
    if (copy->scaled && s_res.on) return (vk_hiz_scale){ s_res.q, VK_HIZ_QUARTER_STEPS };
    return (vk_hiz_scale){ 1u, 1u };
}

/* The span table the shader reads: every column's [first, end), then every row's. */
static void vk_hiz_write_spans(u32* spans, const hz_occl_snap* snap, const vk_eng_obj* copy)
{
    const vk_hiz_scale scale_x = vk_hiz_scale_x(copy), scale_y = vk_hiz_scale_y(copy);
    for (u32 column = 0; column < snap->grid_w; column++) {
        const vk_hiz_span span = vk_hiz_cell_span(column, copy->gw, copy->w, scale_x);
        spans[2u * column] = span.first; spans[2u * column + 1u] = span.end;
    }
    u32* const row_spans = spans + 2u * snap->grid_w;
    for (u32 row = 0; row < snap->grid_h; row++) {
        const vk_hiz_span span = vk_hiz_cell_span(row, copy->gh, copy->h, scale_y);
        row_spans[2u * row] = span.first; row_spans[2u * row + 1u] = span.end;
    }
}

static int vk_hiz_grid_is_the_copys(const hz_occl_snap* snap, const vk_eng_obj* copy)
{
    return snap->serial && snap->grid_w && snap->grid_h &&
           snap->grid_w <= HZ_OCCL_GRID_W_MAX && snap->grid_h <= HZ_OCCL_GRID_H_MAX &&
           snap->grid_w == (copy->gw + VK_HIZ_CELL_PX - 1u) / VK_HIZ_CELL_PX &&
           snap->grid_h == (copy->gh + VK_HIZ_CELL_PX - 1u) / VK_HIZ_CELL_PX;
}

typedef struct vk_hiz_slot {
    vk_buffer buffer;             /* the span table, then the cells (host-coherent) */
    VkDescriptorSet set;
    u32 pending_serial;           /* recorded, not yet delivered or aborted; 0: none */
    u32 pending_cells;
} vk_hiz_slot;

static struct {
    int initialized, on;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipe_layout;
    VkPipeline pipe;
    VkDescriptorPool pool;
    vk_hiz_slot slot[VK_FIF_MAX];
    int announced, refusal_announced;
    uint64_t next_report_ns;
    unsigned long long dispatches, delivered, aborted, zdirect_path, copy_path, not_main;
} s_hiz;

static void vk_hiz_release_objects(void)
{
    for (u32 k = 0; k < VK_FIF_MAX; k++) {
        vk_destroy_idle_buffer(&s_hiz.slot[k].buffer);
        s_hiz.slot[k].set = VK_NULL_HANDLE;
    }
    if (s_hiz.pool) pvkDestroyDescriptorPool(s_vk.device, s_hiz.pool, NULL);
    if (s_hiz.pipe) pvkDestroyPipeline(s_vk.device, s_hiz.pipe, NULL);
    if (s_hiz.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_hiz.pipe_layout, NULL);
    if (s_hiz.set_layout) pvkDestroyDescriptorSetLayout(s_vk.device, s_hiz.set_layout, NULL);
    s_hiz.pool = VK_NULL_HANDLE; s_hiz.pipe = VK_NULL_HANDLE;
    s_hiz.pipe_layout = VK_NULL_HANDLE; s_hiz.set_layout = VK_NULL_HANDLE;
}

/* Everything the dispatch needs. NULL: created; else the reason hz_occl_force_off reports. */
static const char* vk_hiz_create_objects(void)
{
    const VkDescriptorSetLayoutBinding bindings[3] = {
        { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL } };
    const VkDescriptorSetLayoutCreateInfo layout_info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                          .bindingCount = 3, .pBindings = bindings };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &layout_info, NULL, &s_hiz.set_layout) != VK_SUCCESS)
        return "the reduction's descriptor set layout could not be created";
    const VkPushConstantRange grid_size = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 2u * sizeof(u32) };
    const VkPipelineLayoutCreateInfo pipe_layout_info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                          .setLayoutCount = 1, .pSetLayouts = &s_hiz.set_layout,
                                                          .pushConstantRangeCount = 1, .pPushConstantRanges = &grid_size };
    if (pvkCreatePipelineLayout(s_vk.device, &pipe_layout_info, NULL, &s_hiz.pipe_layout) != VK_SUCCESS)
        return "the reduction's pipeline layout could not be created";
    const VkShaderModuleCreateInfo module_info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                                   .codeSize = sizeof k_hiz_reduce_spv, .pCode = k_hiz_reduce_spv };
    VkShaderModule module;
    if (pvkCreateShaderModule(s_vk.device, &module_info, NULL, &module) != VK_SUCCESS)
        return "the reduction's shader module could not be created";
    const VkComputePipelineCreateInfo pipe_info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = module, .pName = "main" },
        .layout = s_hiz.pipe_layout };
    const VkResult pipe_result = pvkCreateComputePipelines(s_vk.device, VK_NULL_HANDLE, 1, &pipe_info, NULL, &s_hiz.pipe);
    pvkDestroyShaderModule(s_vk.device, module, NULL);
    if (pipe_result != VK_SUCCESS) return "the reduction's compute pipeline could not be created";
    const VkDescriptorPoolSize pool_sizes[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_FIF_MAX },
                                                 { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2u * VK_FIF_MAX } };
    const VkDescriptorPoolCreateInfo pool_info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                                   .maxSets = VK_FIF_MAX, .poolSizeCount = 2, .pPoolSizes = pool_sizes };
    if (pvkCreateDescriptorPool(s_vk.device, &pool_info, NULL, &s_hiz.pool) != VK_SUCCESS)
        return "the reduction's descriptor pool could not be created";
    for (u32 k = 0; k < VK_FIF_MAX; k++) {
        vk_hiz_slot* const slot = &s_hiz.slot[k];
        if (vk_create_host_buffer(&slot->buffer, VK_HIZ_BUFFER_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) || !slot->buffer.coherent)
            return "the reduction's slot buffer could not be created in host-coherent memory";
        const VkDescriptorSetAllocateInfo set_info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                       .descriptorPool = s_hiz.pool, .descriptorSetCount = 1,
                                                       .pSetLayouts = &s_hiz.set_layout };
        if (pvkAllocateDescriptorSets(s_vk.device, &set_info, &slot->set) != VK_SUCCESS)
            return "the reduction's descriptor set could not be allocated";
        const VkDescriptorBufferInfo spans_info = { slot->buffer.buf, 0, VK_HIZ_CELLS_OFFSET };
        const VkDescriptorBufferInfo cells_info = { slot->buffer.buf, VK_HIZ_CELLS_OFFSET, HZ_OCCL_CELLS_MAX * 4 };
        const VkWriteDescriptorSet writes[2] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = slot->set, .dstBinding = 1, .descriptorCount = 1,
              .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &spans_info },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = slot->set, .dstBinding = 2, .descriptorCount = 1,
              .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &cells_info } };
        pvkUpdateDescriptorSets(s_vk.device, 2, writes, 0, NULL);
    }
    return NULL;
}

static void vk_hiz_init(void)
{
    s_hiz.initialized = 1;
    if (!vk_batch_on()) { hz_occl_force_off("PS3RECOMP_VK_BATCH=0: the depth reduction is recorded in the frame's batch"); return; }
    if (s_tq.running) { hz_occl_force_off("PS3RECOMP_VK_THREADED=1: a worker thread records the draws, the depth reduction would not follow the depth copy"); return; }
    const char* const failure = vk_hiz_create_objects();
    if (failure) { vk_hiz_release_objects(); hz_occl_force_off(failure); return; }
    s_hiz.on = 1;
}

static void vk_hiz_drop_pending(vk_hiz_slot* slot)
{
    if (!slot->pending_serial) return;
    hz_occl_snapshot_abort(slot->pending_serial);
    slot->pending_serial = 0;
    s_hiz.aborted++;
}

/* The dispatch, after the copy in the same command buffer. 0: recorded. */
static int vk_hiz_record(vk_hiz_slot* slot, const hz_occl_snap* snap, const vk_eng_obj* copy)
{
    const VkDescriptorImageInfo image_info = { VK_NULL_HANDLE, copy->im.view, VK_IMAGE_LAYOUT_GENERAL };
    const VkWriteDescriptorSet image_write = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = slot->set,
                                               .dstBinding = 0, .descriptorCount = 1,
                                               .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &image_info };
    pvkUpdateDescriptorSets(s_vk.device, 1, &image_write, 0, NULL);
    if (vk_begin()) return -1;
    vk_barrier_all();
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_hiz.pipe);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_hiz.pipe_layout, 0, 1, &slot->set, 0, NULL);
    const u32 grid[2] = { snap->grid_w, snap->grid_h };
    pvkCmdPushConstants(s_vk.cmd, s_hiz.pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof grid, grid);
    pvkCmdDispatch(s_vk.cmd, (snap->grid_w + VK_HIZ_GROUP_EDGE - 1u) / VK_HIZ_GROUP_EDGE,
                   (snap->grid_h + VK_HIZ_GROUP_EDGE - 1u) / VK_HIZ_GROUP_EDGE, 1);
    const VkBufferMemoryBarrier cells_to_host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = slot->buffer.buf, .offset = VK_HIZ_CELLS_OFFSET, .size = (VkDeviceSize)snap->grid_w * snap->grid_h * 4u };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                          0, NULL, 1, &cells_to_host, 0, NULL);
    return 0;
}

static void vk_hiz_announce_first_use(u32 depth, const hz_occl_snap* snap, const vk_eng_obj* copy)
{
    if (s_hiz.announced) return;
    s_hiz.announced = 1;
    s_hiz.next_report_ns = ps3_ft_now() + VK_HIZ_REPORT_NS;
    fprintf(stderr, "[occl-cull] reduction: on, %ux%u cells from a %ux%u image, %u slot buffers\n",
            (unsigned)snap->grid_w, (unsigned)snap->grid_h, (unsigned)copy->w, (unsigned)copy->h, (unsigned)VK_FIF_MAX);
    fprintf(stderr, "[occl-cull] reduction: first snapshot accepted: the light blit's, zeta %u, %ux%u guest pixels\n",
            (unsigned)depth, (unsigned)copy->gw, (unsigned)copy->gh);
}

static void vk_hiz_reduce(u32 depth, u32 tex)
{
    if (__builtin_expect(!s_hiz.initialized, 0)) vk_hiz_init();
    if (!s_hiz.on) return;
    const vk_eng_obj* const copy = vk_eng_get(tex, VK_ENG_TEXTURE);
    if (!copy || !copy->im.view || !copy->w || !copy->h || !copy->gw || !copy->gh) return;
    vk_hiz_slot* const slot = &s_hiz.slot[s_fif_cur];
    vk_hiz_drop_pending(slot);
    hz_occl_snap snap;
    if (!hz_occl_snapshot_begin(depth, copy->gw, copy->gh, &snap)) return;
    if (!vk_hiz_grid_is_the_copys(&snap, copy)) {
        hz_occl_snapshot_abort(snap.serial);
        s_hiz.aborted++;
        return;
    }
    u32* const spans = (u32*)slot->buffer.ptr;
    float* const cells = (float*)((u8*)slot->buffer.ptr + VK_HIZ_CELLS_OFFSET);
    vk_hiz_write_spans(spans, &snap, copy);
    memset(cells, VK_HIZ_UNWRITTEN_BYTE, (size_t)snap.grid_w * snap.grid_h * sizeof *cells);
    if (vk_hiz_record(slot, &snap, copy)) {
        hz_occl_snapshot_abort(snap.serial);
        s_hiz.aborted++;
        return;
    }
    slot->pending_serial = snap.serial;
    slot->pending_cells = snap.grid_w * snap.grid_h;
    s_hiz.dispatches++;
    if (copy->im.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) s_hiz.zdirect_path++; else s_hiz.copy_path++;
    vk_hiz_announce_first_use(depth, &snap, copy);
}

static void vk_hiz_refuse_not_main(u32 depth, u32 tex)
{
    s_hiz.not_main++;
    if (s_hiz.refusal_announced) return;
    s_hiz.refusal_announced = 1;
    const vk_eng_obj* const copy = vk_eng_get(tex, VK_ENG_TEXTURE);
    fprintf(stderr, "[occl-cull] reduction: dropped: not main: first refused snapshot is zeta %u, %ux%u guest pixels (only the light blit's is reduced)\n",
            (unsigned)depth, copy ? (unsigned)copy->gw : 0u, copy ? (unsigned)copy->gh : 0u);
}

/* vk_eng_depth_snapshot's two returns: the snapshot handle goes back unchanged. */
static __attribute__((noinline)) u32 vk_hiz_snap(u32 depth, u32 tex)
{
    if (hz_occl_mode() == HZ_OCCL_OFF) return tex;
    if (!rsx_draw_engine_occl_snapshot_is_main()) { vk_hiz_refuse_not_main(depth, tex); return tex; }
    vk_hiz_reduce(depth, tex);
    return tex;
}

/* vk_batch_completed: the fence of slot s_fif_cur has been waited for. */
static __attribute__((noinline)) void vk_hiz_collect(void)
{
    if (!s_hiz.on) return;
    vk_hiz_slot* const slot = &s_hiz.slot[s_fif_cur];
    if (slot->pending_serial) {
        const float* const cells = (const float*)((const u8*)slot->buffer.ptr + VK_HIZ_CELLS_OFFSET);
        hz_occl_snapshot_deliver(slot->pending_serial, cells, slot->pending_cells);
        slot->pending_serial = 0;
        s_hiz.delivered++;
    }
    const uint64_t now = ps3_ft_now();
    if (now < s_hiz.next_report_ns) return;
    s_hiz.next_report_ns = now + VK_HIZ_REPORT_NS;
    fprintf(stderr, "[occl-cull] reduction: dispatches %llu, delivered %llu, aborted %llu, zdirect path %llu, copy path %llu\n",
            s_hiz.dispatches, s_hiz.delivered, s_hiz.aborted, s_hiz.zdirect_path, s_hiz.copy_path);
    if (s_hiz.not_main) fprintf(stderr, "[occl-cull] reduction: dropped: not main %llu\n", s_hiz.not_main);
}

/* The present's submit failed: the batch of slot s_fif_cur never runs. */
static __attribute__((noinline)) void vk_hiz_abort(void)
{
    if (!s_hiz.on) return;
    vk_hiz_drop_pending(&s_hiz.slot[s_fif_cur]);
}

/* The device is idle (rsx_vulkan_backend_shutdown). */
static __attribute__((noinline)) void vk_hiz_shutdown(void)
{
    if (!s_hiz.initialized) return;
    for (u32 k = 0; k < VK_FIF_MAX; k++) if (s_hiz.on) vk_hiz_drop_pending(&s_hiz.slot[k]);
    vk_hiz_release_objects();
    memset(&s_hiz, 0, sizeof s_hiz);
}
