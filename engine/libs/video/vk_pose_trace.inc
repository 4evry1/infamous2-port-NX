#include <hz_pose_trace.h>
#include <hz_mission.h>

/* Small center crop of the game color surface before scaling and generated
 * presents. The two slots retire behind the normal frame fence. */
typedef struct {
    vk_image image;
    vk_buffer transfer;
    uint64_t stamp, edge;
    int pending, mission, pose;
} pose_slot;
static pose_slot pose_buffers[VK_FIF_MAX];
static int pose_disabled;

static void vk_pose_sample(const vk_eng_obj *o)
{
    const uint64_t stamp=hz_input_stamp();
    const int mission=hz_mission_render((unsigned)(stamp>>32),s_batch.draws);
    const int pose=hz_pose_enabled() && !hz_input_paused();
    if ((!mission && !pose) || pose_disabled || s_fif!=2 ||
        s_batch.on<=0 || s_input_pass_active || !o->im.img || o->fmt!=VK_FORMAT_R8G8B8A8_UNORM ||
        o->w<HZ_POSE_W*2 || o->h<HZ_POSE_H || o->w>1920 || o->h>1080) return;
    pose_slot *p=&pose_buffers[s_fif_cur];
    if (p->pending) return;
    if (!(stamp>>32)) return;
    const VkImageAspectFlags color=VK_IMAGE_ASPECT_COLOR_BIT;
    const int fresh=!p->image.img;
    if (fresh && (vk_create_image(&p->image,o->fmt,HZ_POSE_W,HZ_POSE_H,
          VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,color) ||
          vk_create_host_buffer(&p->transfer,HZ_POSE_PIXELS*4,VK_BUFFER_USAGE_TRANSFER_DST_BIT) ||
          !p->transfer.coherent || !p->transfer.ptr)) {
        vk_destroy_idle_buffer(&p->transfer);
        vk_destroy_image_real(&p->image);
        pose_disabled=1;
        VK_LOG("[pose] no coherent transfer slot\n");
        return;
    }
    const int left=(int)(o->w*3/16);
    VkImageBlit blit={.srcSubresource={color,0,0,1},.dstSubresource={color,0,0,1},
        .srcOffsets={{left,0,0},{(int)o->w-left,(int)o->h,1}},
        .dstOffsets={{0,0,0},{HZ_POSE_W,HZ_POSE_H,1}}};
    vk_barrier_image(o->im.img,color,VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(p->image.img,color,fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdBlitImage(s_vk.cmd,o->im.img,VK_IMAGE_LAYOUT_GENERAL,p->image.img,VK_IMAGE_LAYOUT_GENERAL,
                    1,&blit,VK_FILTER_NEAREST);
    vk_barrier_image(p->image.img,color,VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy copy={.imageSubresource={color,0,0,1},.imageExtent={HZ_POSE_W,HZ_POSE_H,1}};
    pvkCmdCopyImageToBuffer(s_vk.cmd,p->image.img,VK_IMAGE_LAYOUT_GENERAL,p->transfer.buf,1,&copy);
    VkMemoryBarrier host={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
    pvkCmdPipelineBarrier(s_vk.cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,
                          0,1,&host,0,NULL,0,NULL);
    p->stamp=stamp;
    p->pose=pose;
    p->mission=mission;
    p->edge=pose ? hz_pose_edge() : 0;
    p->pending=1;
}

static void vk_pose_retire(u32 slot)
{
    pose_slot *p=&pose_buffers[slot];
    if (!p->pending) return;
    p->pending=0;
    if (p->mission) hz_mission_image((unsigned)(p->stamp>>32),p->transfer.ptr);
    if (p->pose) hz_pose_retired((unsigned)(p->stamp>>32),(unsigned)p->stamp,p->edge,p->transfer.ptr);
}

static void vk_pose_release(void)
{
    for (unsigned i=0;i<VK_FIF_MAX;i++) {
        vk_destroy_idle_buffer(&pose_buffers[i].transfer);
        vk_destroy_image_real(&pose_buffers[i].image);
    }
    memset(pose_buffers,0,sizeof pose_buffers);
    pose_disabled=0;
}
