/* A short, manually triggered probe. Only inspect the stored attachments at
 * the end of the actual batched render pass, before a clear or later pass
 * can overwrite them. Never use a comparison to bypass rendering. */
#include "vk_pause_rank.h"
enum { PAUSE_BYTES_MAX = 20u << 20, PAUSE_PLANES = RSX_BE_MAX_COLOR_TARGETS + 2 };
typedef struct {
    u32 handle, w, h, offset, bytes;
    VkFormat format;
    VkImage image;
    VkImageAspectFlagBits aspect;
} pause_plane;
typedef struct {
    pause_plane plane[PAUSE_PLANES];
    unsigned count, bytes, draws, depth_key;
} pause_sample;
static struct {
    pause_pick picks[PAUSE_PICK_COUNT];
    unsigned step, ordinal, open_ordinal, start_draws, rt[RSX_BE_MAX_COLOR_TARGETS], nrt, depth;
    int opened, pending, disabled;
    pause_sample sample, baseline;
    vk_buffer staging;
    unsigned char *previous;
} pp;

static void vk_pause_open(const u32 *rts, u32 count, u32 depth)
{
    pp.opened = 1;
    pp.open_ordinal = pp.ordinal++;
    pp.start_draws = s_batch.draws;
    pp.nrt = count;
    memcpy(pp.rt, rts, count * sizeof(*rts));
    pp.depth = depth;
}

static int vk_pause_plane(u32 handle, int kind, VkImageAspectFlagBits aspect, unsigned bpp)
{
    vk_eng_obj *o = vk_eng_get(handle, kind);
    if (!o || !o->im.img || !bpp || pp.sample.count == PAUSE_PLANES) return 0;
    const u64 bytes = (u64)o->w * o->h * bpp;
    const unsigned off = (pp.sample.bytes + 255u) & ~255u;
    if (!bytes || bytes > PAUSE_BYTES_MAX - off) return 0;
    pp.sample.plane[pp.sample.count++] = (pause_plane){handle,o->w,o->h,off,(unsigned)bytes,o->fmt,o->im.img,aspect};
    pp.sample.bytes = off + (unsigned)bytes;
    return 1;
}

static void vk_pause_close(void)
{
    if (!pp.opened) return;
    pp.opened = 0;
    unsigned ordinal = pp.open_ordinal, draws = s_batch.draws - pp.start_draws;
    if (pp.step == 0) { pause_rank(pp.picks, ordinal, draws); return; }
    pause_pick pick = pp.picks[(pp.step - 1) / 2];
    if (!pick.draws || ordinal != pick.ordinal) return;
    pp.sample.draws = draws;
    int complete = 1;
    for (unsigned i = 0; i < pp.nrt; i++) {
        vk_eng_obj *o = vk_eng_get(pp.rt[i], VK_ENG_COLOR);
        if (!o || !vk_pause_plane(pp.rt[i], VK_ENG_COLOR, VK_IMAGE_ASPECT_COLOR_BIT, o->bpp)) complete = 0;
    }
    pp.sample.depth_key = pp.depth;
    if (pp.depth && pp.depth != UINT32_MAX) {
        vk_eng_obj *o = vk_eng_get(pp.depth, VK_ENG_DEPTH);
        if (!o || (o->fmt != VK_FORMAT_D32_SFLOAT && o->fmt != VK_FORMAT_D32_SFLOAT_S8_UINT) ||
            !vk_pause_plane(pp.depth, VK_ENG_DEPTH, VK_IMAGE_ASPECT_DEPTH_BIT, 4)) complete = 0;
        if ((VK_DS_ASPECT & VK_IMAGE_ASPECT_STENCIL_BIT) &&
            !vk_pause_plane(pp.depth, VK_ENG_DEPTH, VK_IMAGE_ASPECT_STENCIL_BIT, 1)) complete = 0;
    }
    if (!complete || !pp.sample.count) return;
    /* The preceding sample retired on its own fence. A general destroy here
     * could flush the new pass's command buffer while we are still appending. */
    if (pp.staging.size < pp.sample.bytes) {
        vk_destroy_idle_buffer(&pp.staging);
        if (vk_create_host_buffer(&pp.staging, pp.sample.bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_idle_buffer(&pp.staging);
            return;
        }
    }
    VkMemoryBarrier before = {.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT,.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT};
    pvkCmdPipelineBarrier(s_vk.cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0,1,&before,0,NULL,0,NULL);
    for (unsigned i = 0; i < pp.sample.count; i++) {
        const pause_plane *p = &pp.sample.plane[i];
        VkBufferImageCopy copy = {.bufferOffset=p->offset,.imageSubresource={p->aspect,0,0,1},
                                  .imageExtent={p->w,p->h,1}};
        pvkCmdCopyImageToBuffer(s_vk.cmd,p->image,VK_IMAGE_LAYOUT_GENERAL,pp.staging.buf,1,&copy);
    }
    VkMemoryBarrier after = {.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask=VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
    pvkCmdPipelineBarrier(s_vk.cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,0,1,&after,0,NULL,0,NULL);
    pp.pending = 1;
}

static int vk_pause_same_plane(const pause_plane *a, const pause_plane *b)
{
    return a->handle == b->handle && a->image == b->image && a->format == b->format &&
           a->aspect == b->aspect && a->w == b->w && a->h == b->h && a->bytes == b->bytes;
}

static void vk_pause_result(int valid)
{
    const unsigned rank = (pp.step - 1) / 2;
    const pause_pick pick = pp.picks[rank];
    if (pp.step % 2 == 1) {
        free(pp.previous);
        pp.previous = valid ? malloc(pp.sample.bytes) : NULL;
        if (pp.previous) {
            pp.baseline = pp.sample;
            memcpy(pp.previous, pp.staging.ptr, pp.sample.bytes);
        }
        return;
    }
    int matched = valid && pp.previous && pp.baseline.count == pp.sample.count &&
                  pp.baseline.depth_key == pp.sample.depth_key && pp.baseline.draws == pp.sample.draws && pp.sample.draws == pick.draws;
    for (unsigned i = 0; matched && i < pp.sample.count; i++)
        matched = vk_pause_same_plane(&pp.sample.plane[i], &pp.baseline.plane[i]);
    if (!matched) {
        VK_LOG("[pause-pass] ordinal=%u ranked_draws=%u inconclusive\n",pick.ordinal,pick.draws);
        return;
    }
    for (unsigned i = 0; i < pp.sample.count; i++) {
        const pause_plane *p = &pp.sample.plane[i];
        int same = memcmp(pp.previous + pp.baseline.plane[i].offset,
                          (const u8*)pp.staging.ptr + p->offset, p->bytes) == 0;
        VK_LOG("[pause-pass] ordinal=%u draws=%u target=%u depth_key=%u aspect=%u format=%u size=%ux%u bytes=%u equal=%d\n",
               pick.ordinal,pick.draws,p->handle,pp.sample.depth_key,(unsigned)p->aspect,(unsigned)p->format,p->w,p->h,p->bytes,same);
    }
}

static void vk_pause_boundary(void)
{
    const int request = hz_input_take_capture();
    if (pp.disabled) return;
    if (!s_input_pass_active) {
        if (!request || !hz_input_paused() || s_batch.on <= 0) return;
        vk_batch_end_pass();
        memset(&pp,0,sizeof pp);
        s_input_pass_active = 1;
        VK_LOG("[pause-pass] begin census; timing samples during capture are instrumented\n");
        return;
    }
    vk_batch_end_pass();
    int valid = pp.pending;
    if (pp.pending) {
        /* Submit an ordered fence even when a mid-frame flush already sent
         * the copy. Never recycle unretired storage on a device error. */
        if (vk_begin() || vk_submit_and_wait()) {
            pp.disabled = 1;
            s_input_pass_active = 0;
            free(pp.previous); pp.previous = NULL;
            VK_LOG("[pause-pass] GPU synchronization failed; capture disabled\n");
            return;
        }
        if (!pp.staging.coherent) {
            VkMappedMemoryRange r = {.sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory=pp.staging.mem,.offset=0,.size=VK_WHOLE_SIZE};
            valid = pvkInvalidateMappedMemoryRanges(s_vk.device,1,&r) == VK_SUCCESS;
        }
    }
    if (pp.step == 0) {
        VK_LOG("[pause-pass] passes=%u top_draws=%u,%u,%u\n",pp.ordinal,
               pp.picks[0].draws,pp.picks[1].draws,pp.picks[2].draws);
    } else if (hz_input_paused()) vk_pause_result(valid);
    if (++pp.step > 2 * PAUSE_PICK_COUNT || !hz_input_paused()) {
        vk_destroy_buffer(&pp.staging);
        free(pp.previous); pp.previous = NULL;
        s_input_pass_active = 0;
        VK_LOG("[pause-pass] end paused=%d\n",hz_input_paused());
    }
    pp.pending = 0; pp.ordinal = 0;
    memset(&pp.sample,0,sizeof pp.sample);
}

static void vk_pause_release(void)
{
    vk_destroy_buffer(&pp.staging);
    free(pp.previous);
    memset(&pp, 0, sizeof pp);
    s_input_pass_active = 0;
}
