/* A single pre-UI color on the graphics queue. All transfers stay inside
 * normal batch submissions. Never replace an image while it is in flight. */
static vk_image pause_color;
static int pause_copy_disabled;

static int vk_pause_scene_copy(void *user, u32 surface, int restore)
{
    (void)user;
    vk_eng_obj *o=vk_eng_get(surface,VK_ENG_COLOR);
    if (!o || !o->im.img || s_batch.on<=0 || pause_copy_disabled ||
        o->fmt!=VK_FORMAT_R8G8B8A8_UNORM || !o->w || !o->h ||
        o->w>1920 || o->h>1080 || (!restore && s_input_pass_active)) return 0;
    if (pause_color.img && (pause_color.w!=o->w || pause_color.h!=o->h ||
                            pause_color.fmt!=o->fmt)) return 0;
    if (restore && !pause_color.img) return 0;
    if (vk_begin()) return 0;
    const VkImageAspectFlags color=VK_IMAGE_ASPECT_COLOR_BIT;
    const int fresh=!pause_color.img;
    if (fresh && vk_create_image(&pause_color,o->fmt,o->w,o->h,VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,color)) {
        vk_destroy_image_real(&pause_color);
        pause_copy_disabled=1;
        VK_LOG("[pause-scene] allocation failed, keeping full draws\n");
        return 0;
    }
    vk_barrier_image(o->im.img,color,VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(pause_color.img,color,fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy copy={.srcSubresource={color,0,0,1},.dstSubresource={color,0,0,1},.extent={o->w,o->h,1}};
    pvkCmdCopyImage(s_vk.cmd,restore ? pause_color.img : o->im.img,VK_IMAGE_LAYOUT_GENERAL,
                    restore ? o->im.img : pause_color.img,VK_IMAGE_LAYOUT_GENERAL,1,&copy);
    vk_barrier_image(o->im.img,color,VK_IMAGE_LAYOUT_GENERAL);
    return 1;
}

/* Sample eight thin vertical strips covering the menu. Preserve the means of
 * 90 horizontal bands, so the old row fading and the new row brightening are
 * distinguishable from a uniform fade. No screenshots or extra fence waits. */
enum { MENU_BANDS=90, MENU_STRIPS=8, MENU_WIDTH=4, MENU_MAX_H=1080, MENU_LOG_LIMIT=512 };
typedef struct {
    vk_buffer staging;
    unsigned frame,event,height,active,pending;
} menu_sample;
static menu_sample menu_samples[VK_FIF_MAX];
static unsigned char menu_previous[MENU_BANDS];
static unsigned menu_last_frame,menu_logged;
static int menu_disabled;

static void vk_menu_sample(const vk_eng_obj *o)
{
    if (!hz_menu_enabled || !hz_input_paused() || s_fif!=2 || s_batch.on<=0 ||
        menu_disabled || menu_logged>=MENU_LOG_LIMIT || s_input_pass_active) return;
    const int active=hz_menu_active();
    if (!active && !hz_pause_epoch()) return;
    if (o->w<128 || o->h<MENU_BANDS || o->h>MENU_MAX_H || o->fmt!=VK_FORMAT_R8G8B8A8_UNORM) return;
    menu_sample *m=&menu_samples[s_fif_cur];
    if (m->pending) return;
    if (!m->staging.buf && (vk_create_host_buffer(&m->staging,MENU_STRIPS*MENU_WIDTH*MENU_MAX_H*4,
                            VK_BUFFER_USAGE_TRANSFER_DST_BIT) || !m->staging.coherent)) {
        vk_destroy_idle_buffer(&m->staging);
        menu_disabled=1;
        VK_LOG("[menu-pixels] no coherent readback memory\n");
        return;
    }
    const uint64_t stamp=hz_input_stamp();
    m->frame=(unsigned)(stamp>>32); m->event=(unsigned)stamp;
    m->active=active; m->height=o->h;
    VkBufferImageCopy strips[MENU_STRIPS];
    for (unsigned i=0;i<MENU_STRIPS;i++)
        strips[i]=(VkBufferImageCopy){.bufferOffset=i*MENU_WIDTH*o->h*4,
            .imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
            .imageOffset={(int)((i+1)*o->w/14),0,0},.imageExtent={MENU_WIDTH,o->h,1}};
    vk_barrier_image(o->im.img,VK_IMAGE_ASPECT_COLOR_BIT,VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdCopyImageToBuffer(s_vk.cmd,o->im.img,VK_IMAGE_LAYOUT_GENERAL,m->staging.buf,MENU_STRIPS,strips);
    VkMemoryBarrier host={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
    pvkCmdPipelineBarrier(s_vk.cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,
                          0,1,&host,0,NULL,0,NULL);
    m->pending=1;
}

/* Called only after the presentation slot's normal fence succeeds. */
static void vk_menu_retire(u32 slot)
{
    menu_sample *m=&menu_samples[slot];
    if (!m->pending) return;
    m->pending=0;
    const unsigned char *p=m->staging.ptr;
    const int consecutive=menu_last_frame && m->frame==menu_last_frame+1;
    unsigned rise=0,fall=0,up=0,down=0;
    char bands[2*MENU_BANDS+1];
    static const char hex[]="0123456789abcdef";
    for (unsigned b=0;b<MENU_BANDS;b++) {
        const unsigned y0=b*m->height/MENU_BANDS,y1=(b+1)*m->height/MENU_BANDS;
        unsigned total=0;
        for (unsigned i=0;i<MENU_STRIPS;i++) {
            const unsigned char *q=p+4*MENU_WIDTH*(i*m->height+y0);
            for (unsigned x=0;x<(y1-y0)*MENU_WIDTH;x++,q+=4)
                total+=q[0]+2u*q[1]+q[2];
        }
        const unsigned norm=(y1-y0)*MENU_WIDTH*MENU_STRIPS*4;
        const unsigned level=(total+norm/2)/norm;
        const unsigned old=menu_previous[b];
        if (consecutive && level>old+rise) { rise=level-old; up=b; }
        if (consecutive && old>level+fall) { fall=old-level; down=b; }
        menu_previous[b]=(unsigned char)level;
        bands[b*2]=hex[level>>4]; bands[b*2+1]=hex[level&15];
    }
    bands[2*MENU_BANDS]=0;
    if (m->active && menu_logged<MENU_LOG_LIMIT) {
        menu_logged++;
        VK_LOG("[menu-pixels] f=%u e=%u prev=%u rise=%u@%u fall=%u@%u bands=%s\n",
               m->frame,m->event,consecutive ? menu_last_frame : 0,rise,up,fall,down,bands);
    }
    menu_last_frame=m->frame;
}

static void vk_pause_scene_release(void)
{
    vk_destroy_image_real(&pause_color);
    for (unsigned i=0;i<VK_FIF_MAX;i++) vk_destroy_idle_buffer(&menu_samples[i].staging);
    memset(menu_samples,0,sizeof menu_samples);
    pause_copy_disabled=menu_disabled=0;
    menu_logged=menu_last_frame=0;
}
