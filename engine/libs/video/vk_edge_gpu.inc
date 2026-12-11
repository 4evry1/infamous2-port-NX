/*
 * ps3recomp - (edge-gpu, 2026-12-05) the Edge Geometry slots on the GPU (PS3RECOMP_EDGE_GPUSKIN=1).
 *
 * Included once by rsx_vulkan_backend.c, before vk_batch_reserve. The Edge Geometry SPU job defers a skinned segment's skinning
 * and vertex output into a ring (engine/runtime/spu/spu_edge_gpu.h); the engine finds the draws that read such vertexes and
 * hands their slots over (rsx_draw_backend.edge_jobs); a compute dispatch (edge_slots.comp, embedded as edge_slots_spv.h) fills
 * them in the vertex arena before the draws read them, bit-identical to the CPU fetch of the bytes the SPU would have written.
 *
 *  - Device creation asks for VK_KHR_shader_float_controls when the device has fp32 round-toward-zero and flush-to-zero (the
 *    shader's execution modes; without them the slots would differ from the CPU's): s_vkeg.fc. No such device: off.
 *  - vk_eg_init (after the command pool): the ring (host-coherent storage, PS3RECOMP_EDGE_GPUSKIN_RING_MB, default 64), the
 *    cmp32 table, the compute pipeline, and per frame slot a jobs buffer, a groups buffer, a command buffer and a descriptor
 *    set; then spu_egpu_set_ring opens the table to the SPU side. The vertex arenas get STORAGE usage (vk_eg_arena_usage).
 *  - edge_jobs (the engine, right before a draw() call): the jobs wait for that draw (pend); vk_eng_draw takes them, and the
 *    batched draw body, once the vertices are in the vertex arena, appends them to the slot's jobs buffer with their rows'
 *    arena offset and stride (vk_eg_append). Jobs only the batched path takes (with the recording worker too, since fp3 run 138,
 *    but not with PS3RECOMP_VK_BT: its backend table has no edge_jobs).
 *  - At a submit of the frame slot's command buffer vk_eg_pre records the slot's jobs into the slot's own command buffer --
 *    the dispatches, then a barrier to the vertex input -- which goes first in the same vkQueueSubmit. The slot's previous
 *    submission has completed by then (a flush waits for its own; a frame slot is waited for when it comes round), so its
 *    buffers, command buffer and descriptor set are free.
 *  - vk_eg_frame: a new frame for the table (spu_egpu_frame), after the wait for the frame slot's previous frame.
 */
#include "spu_edge_gpu.h"
#include "edge_slots_spv.h"
#include "rsx_vertex_compact.h"   /* rsx_vertex_cmp32_lut */

#define VK_EG_JOBS   16384u   /* a frame slot's jobs between two submits */
#define VK_EG_GROUPS 65536u   /* their 64-vertex workgroups */
#define VK_EG_PEND   8u       /* one draw's jobs (the engine's ENG_EG_JOBS) */

typedef struct {
    vk_buffer jobs, grp;      /* 8 words a job; (job, first vertex) a workgroup */
    VkCommandBuffer cb;
    VkDescriptorSet set;
    VkBuffer arena;           /* the vertex arena binding 3 names */
    u32 nj, ng;
} vk_eg_slot;
static struct {
    int fc;                   /* the device has fp32 RTZ + FTZ and VK_KHR_shader_float_controls is enabled */
    int on;
    int cpu_only;             /* PS3RECOMP_EDGE_GPUSKIN_CPU=1: no jobs taken, every item a draw reads is materialized (a bisect:
                               * the SPU deferral and the CPU model on the console without the dispatch) */
    vk_buffer ring, lut;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkDescriptorPool dpool;
    VkDeviceSize max_range;   /* maxStorageBufferRange: the vertex arena is bound whole */
    vk_eg_slot s[VK_FIF_MAX];
    rsx_be_edge_job pend[VK_EG_PEND];
    u32 npend, take;          /* the next draw's jobs; the draw being recorded's */
    unsigned long long draws, jobs, groups, dispatches, full, dropped, pre_failed;
} s_vkeg;

static int vk_eg_env(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_EDGE_GPUSKIN"); on = e && e[0] == '1' && !e[1]; }
    return on;
}

/* the vertex arenas' extra usage: the dispatch writes into them */
static VkBufferUsageFlags vk_eg_arena_usage(void) { return s_vkeg.on ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0; }

static void vk_eg_shutdown(void)
{
    if (!s_vk.device) return;
    if (s_vkeg.on) spu_egpu_set_ring(NULL, 0);
    s_vkeg.on = 0;
    for (u32 k = 0; k < VK_FIF_MAX; k++) {
        vk_eg_slot* S = &s_vkeg.s[k];
        vk_destroy_idle_buffer(&S->jobs);
        vk_destroy_idle_buffer(&S->grp);
        S->cb = VK_NULL_HANDLE;   /* the command pool's: freed with it */
        S->set = VK_NULL_HANDLE;  /* the descriptor pool's */
        S->arena = VK_NULL_HANDLE;
        S->nj = S->ng = 0;
    }
    if (s_vkeg.dpool) pvkDestroyDescriptorPool(s_vk.device, s_vkeg.dpool, NULL);
    if (s_vkeg.pipe) pvkDestroyPipeline(s_vk.device, s_vkeg.pipe, NULL);
    if (s_vkeg.pl) pvkDestroyPipelineLayout(s_vk.device, s_vkeg.pl, NULL);
    if (s_vkeg.dsl) pvkDestroyDescriptorSetLayout(s_vk.device, s_vkeg.dsl, NULL);
    s_vkeg.dpool = VK_NULL_HANDLE; s_vkeg.pipe = VK_NULL_HANDLE; s_vkeg.pl = VK_NULL_HANDLE; s_vkeg.dsl = VK_NULL_HANDLE;
    vk_destroy_idle_buffer(&s_vkeg.lut);
    /* the ring stays mapped: an SPU thread may still be writing an item into it (it is the process's to the end) */
}

static void vk_eg_init(void)
{
    if (!vk_eg_env()) return;
    if (!s_vkeg.fc) {
        VK_LOG("edge-gpu: off -- the device has no fp32 round-toward-zero + flush-to-zero (VK_KHR_shader_float_controls)\n");
        return;
    }
    VkPhysicalDeviceProperties pp;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &pp);
    s_vkeg.max_range = pp.limits.maxStorageBufferRange;
    const char* e = getenv("PS3RECOMP_EDGE_GPUSKIN_RING_MB");
    int mb = (e && *e) ? atoi(e) : 64;
    if (mb < 16) mb = 16;
    if (mb > 512) mb = 512;
    if ((VkDeviceSize)mb << 20 > s_vkeg.max_range) mb = (int)(s_vkeg.max_range >> 20);
    if (mb < 16) { VK_LOG("edge-gpu: off -- storage buffers of %llu bytes at most\n", (unsigned long long)s_vkeg.max_range); return; }
    if (vk_create_host_buffer(&s_vkeg.ring, (VkDeviceSize)mb << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) || !s_vkeg.ring.coherent ||
        vk_create_host_buffer(&s_vkeg.lut, 3072u * 4u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) || !s_vkeg.lut.coherent)
        goto fail;
    rsx_vertex_cmp32_lut((u32*)s_vkeg.lut.ptr);

    VkDescriptorSetLayoutBinding b[5];
    for (u32 i = 0; i < 5u; i++)
        b[i] = (VkDescriptorSetLayoutBinding){ i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo dli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 5, .pBindings = b };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &dli, NULL, &s_vkeg.dsl) != VK_SUCCESS) goto fail;
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 8 };   /* first group, groups */
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                       .setLayoutCount = 1, .pSetLayouts = &s_vkeg.dsl,
                                       .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    if (pvkCreatePipelineLayout(s_vk.device, &pli, NULL, &s_vkeg.pl) != VK_SUCCESS) goto fail;
    VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                     .codeSize = sizeof k_edge_slots_spv, .pCode = k_edge_slots_spv };
    VkShaderModule sm;
    if (pvkCreateShaderModule(s_vk.device, &smi, NULL, &sm) != VK_SUCCESS) goto fail;
    VkComputePipelineCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = sm, .pName = "main" },
        .layout = s_vkeg.pl };
    const VkResult pr = pvkCreateComputePipelines(s_vk.device, VK_NULL_HANDLE, 1, &cpi, NULL, &s_vkeg.pipe);
    pvkDestroyShaderModule(s_vk.device, sm, NULL);
    if (pr != VK_SUCCESS) goto fail;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5u * VK_FIF_MAX };
    VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = VK_FIF_MAX, .poolSizeCount = 1, .pPoolSizes = &ps };
    if (pvkCreateDescriptorPool(s_vk.device, &dpi, NULL, &s_vkeg.dpool) != VK_SUCCESS) goto fail;
    for (u32 k = 0; k < VK_FIF_MAX; k++) {
        vk_eg_slot* S = &s_vkeg.s[k];
        if (vk_create_host_buffer(&S->jobs, VK_EG_JOBS * 32u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) || !S->jobs.coherent ||
            vk_create_host_buffer(&S->grp, VK_EG_GROUPS * 8u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) || !S->grp.coherent)
            goto fail;
        VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s_vk.pool,
                                            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
        if (pvkAllocateCommandBuffers(s_vk.device, &cai, &S->cb) != VK_SUCCESS) goto fail;
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                            .descriptorPool = s_vkeg.dpool, .descriptorSetCount = 1, .pSetLayouts = &s_vkeg.dsl };
        if (pvkAllocateDescriptorSets(s_vk.device, &dai, &S->set) != VK_SUCCESS) goto fail;
        /* binding 3, the vertex arena, at the first submit (vk_eg_pre): the arenas come later and may be remade */
        const VkDescriptorBufferInfo bi[4] = { { s_vkeg.ring.buf, 0, VK_WHOLE_SIZE }, { S->jobs.buf, 0, VK_WHOLE_SIZE },
                                               { S->grp.buf, 0, VK_WHOLE_SIZE }, { s_vkeg.lut.buf, 0, VK_WHOLE_SIZE } };
        static const u32 at[4] = { 0, 1, 2, 4 };
        VkWriteDescriptorSet w[4];
        for (u32 i = 0; i < 4u; i++)
            w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = S->set, .dstBinding = at[i],
                                           .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                           .pBufferInfo = &bi[i] };
        pvkUpdateDescriptorSets(s_vk.device, 4, w, 0, NULL);
    }
    s_vkeg.on = 1;
    { const char* c = getenv("PS3RECOMP_EDGE_GPUSKIN_CPU"); s_vkeg.cpu_only = c && c[0] == '1'; }
    spu_egpu_set_ring((uint8_t*)s_vkeg.ring.ptr, (uint32_t)s_vkeg.ring.size);
    VK_LOG("edge-gpu: on -- skinned Edge vertexes filled by %s (%d MB ring; PS3RECOMP_EDGE_GPUSKIN_LOG=1 for counts)\n",
           s_vkeg.cpu_only ? "the renderer's CPU model (PS3RECOMP_EDGE_GPUSKIN_CPU=1: no dispatch)" : "a compute dispatch", mb);
    return;
fail:
    VK_LOG("edge-gpu: off -- its setup failed\n");
    vk_eg_shutdown();
    vk_destroy_idle_buffer(&s_vkeg.ring);   /* never handed to the SPU side */
}

/* rsx_draw_backend.edge_jobs */
static int vk_eng_edge_jobs(void* user, const rsx_be_edge_job* jobs, u32 n)
{
    (void)user;
    /* (fp3 run 138) no `s_tq.running` gate: with the recording worker vk_eg_pre's dispatch is a ring record (tq_vkCmdDispatch),
     * the async present submits its command buffer (tq_present_rec.eg), and PS3RECOMP_VK_BT leaves edge_jobs unset */
    if (!s_vkeg.on || s_vkeg.cpu_only || !vk_batch_on() || !vk_batch_shadow()) return 0;
    if (s_batch.varena.buf && s_batch.varena.size > s_vkeg.max_range) return 0;
    if (!jobs) return 1;
    if (!n || n > VK_EG_PEND) return 0;
    const vk_eg_slot* S = &s_vkeg.s[s_fif_cur];
    u32 g = 0;
    for (u32 j = 0; j < n; j++) g += (jobs[j].count + 63u) >> 6;
    if (S->nj + n > VK_EG_JOBS || S->ng + g > VK_EG_GROUPS) { s_vkeg.full++; return 0; }
    memcpy(s_vkeg.pend, jobs, n * sizeof *jobs);
    s_vkeg.npend = n;
    return 1;
}

/* The frame slot's vertex arena was destroyed (vk_batch_arena, after its flush and the waits: the slot's descriptor set is idle).
 * Binding 3 is written again at the next dispatch: a new arena may get the old one's handle back, so vk_eg_pre's handle compare
 * alone would keep the freed buffer in the set. */
static void vk_eg_arena_gone(void)
{
    s_vkeg.s[s_fif_cur].arena = VK_NULL_HANDLE;
}

/* a draw that is not the one the jobs were for (never, as the engine sends them): they are dropped */
static inline void vk_eg_drop_pending(void)
{
    if (__builtin_expect(s_vkeg.npend != 0, 0)) { s_vkeg.dropped += s_vkeg.npend; s_vkeg.npend = 0; }
}

/* The batched draw body, its vertices just copied to the vertex arena at `voff`: the jobs into the frame slot's buffers. */
static void vk_eg_append(VkDeviceSize voff, u32 stride)
{
    const u32 n = s_vkeg.take;
    s_vkeg.take = 0;
    vk_eg_slot* S = &s_vkeg.s[s_fif_cur];
    u32* J = (u32*)S->jobs.ptr;
    u32* G = (u32*)S->grp.ptr;
    for (u32 j = 0; j < n; j++) {
        const rsx_be_edge_job* e = &s_vkeg.pend[j];
        const u64 row0 = (u64)voff + e->row0;
        const u32 g = (e->count + 63u) >> 6;
        if (S->nj >= VK_EG_JOBS || S->ng + g > VK_EG_GROUPS || (stride & 3u) || (row0 & 3u) ||
            row0 + (u64)e->count * stride > s_batch.varena.size) {
            s_vkeg.dropped++;
            continue;
        }
        u32* w = J + 8u * S->nj;
        w[0] = e->hdr; w[1] = e->v0; w[2] = e->count; w[3] = (u32)row0; w[4] = stride;
        w[5] = e->spec[0]; w[6] = e->spec[1]; w[7] = e->spec[2];
        for (u32 f = 0; f < e->count; f += 64u) { G[2u * S->ng] = S->nj; G[2u * S->ng + 1u] = f; S->ng++; }
        S->nj++;
        s_vkeg.jobs++;
        s_vkeg.groups += g;
    }
    s_vkeg.draws++;
}

/* The frame slot's command buffer is about to be submitted: its jobs recorded into the slot's own command buffer, which goes
 * first (VK_NULL_HANDLE: none). Recorded through the raw entry points (the parenthesised names skip the counting/ordering
 * macros): nothing here belongs to the frame's command buffer. */
static VkCommandBuffer vk_eg_pre(void)
{
    vk_eg_slot* S = &s_vkeg.s[s_fif_cur];
    if (!S->nj) return VK_NULL_HANDLE;
    const u32 ng = S->ng;
    S->nj = S->ng = 0;
    if (S->arena != s_batch.varena.buf) {
        const VkDescriptorBufferInfo bi = { s_batch.varena.buf, 0, VK_WHOLE_SIZE };
        const VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = S->set, .dstBinding = 3,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                         .pBufferInfo = &bi };
        pvkUpdateDescriptorSets(s_vk.device, 1, &w, 0, NULL);
        S->arena = s_batch.varena.buf;
    }
    const VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                           .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if ((pvkResetCommandBuffer)(S->cb, 0) != VK_SUCCESS || (pvkBeginCommandBuffer)(S->cb, &cbi) != VK_SUCCESS) goto failed;
    (pvkCmdBindPipeline)(S->cb, VK_PIPELINE_BIND_POINT_COMPUTE, s_vkeg.pipe);
    (pvkCmdBindDescriptorSets)(S->cb, VK_PIPELINE_BIND_POINT_COMPUTE, s_vkeg.pl, 0, 1, &S->set, 0, NULL);
    for (u32 first = 0; first < ng; first += 65535u) {
        const u32 pc[2] = { first, ng };
        (pvkCmdPushConstants)(S->cb, s_vkeg.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        (pvkCmdDispatch)(S->cb, ng - first < 65535u ? ng - first : 65535u, 1, 1);
        s_vkeg.dispatches++;
    }
    const VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                 .dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT };
    (pvkCmdPipelineBarrier)(S->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0,
                            1, &mb, 0, NULL, 0, NULL);
    if ((pvkEndCommandBuffer)(S->cb) != VK_SUCCESS) goto failed;
    return S->cb;
failed:
    if (!s_vkeg.pre_failed++) VK_LOG("edge-gpu: the dispatch could not be recorded (its draws' skinned vertexes are wrong)\n");
    return VK_NULL_HANDLE;
}

/* A new renderer frame for the table: after the wait for the frame slot's previous frame (spu_edge_gpu.h's rule). */
static void vk_eg_frame(void)
{
    if (!s_vkeg.on) return;
    spu_egpu_frame();
    static int log = -1;
    static unsigned long long frames;
    if (log < 0) { const char* e = getenv("PS3RECOMP_EDGE_GPUSKIN_LOG"); log = e && e[0] == '1'; }
    if (log && ++frames % 300u == 0) {
        VK_LOG("edge-gpu backend: draws %llu, jobs %llu, workgroups %llu, dispatches %llu; refused (slot full) %llu, "
               "dropped %llu\n", s_vkeg.draws, s_vkeg.jobs, s_vkeg.groups, s_vkeg.dispatches, s_vkeg.full, s_vkeg.dropped);
        rsx_draw_engine_egpu_report();
    }
}
