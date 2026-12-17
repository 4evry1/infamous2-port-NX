/* Owned by the unthreaded Vulkan renderer. Record three stamps in the final
 * game command buffer. Read only after the normal slot wait, without WAIT_BIT.
 * Mid-frame flushes, the preceding Edge dispatch and later LSFG work are outside
 * this interval. A missing query must never interfere with presentation. */
typedef struct {
    VkQueryPool pool;
    uint64_t stamp, submitted, serial;
    unsigned image,draws,edge,marks,pending;
} frame_span;
static frame_span spans[VK_FIF_MAX];
static int span_on=-1;
static unsigned span_bits;
static double span_period;
static uint64_t span_serial;

static uint64_t span_delta(uint64_t a,uint64_t b,unsigned bits)
{
    return (b-a) & (bits==64 ? UINT64_MAX : (UINT64_C(1)<<bits)-1);
}
static void vk_span_release(void)
{
    for (unsigned i=0;i<VK_FIF_MAX;++i)
        if (spans[i].pool) pvkDestroyQueryPool(s_vk.device,spans[i].pool,NULL);
    memset(spans,0,sizeof spans);
    span_on=-1;
}
static void vk_span_init(VkPhysicalDevice gpu,unsigned bits)
{
    const char *opt=getenv("HZ_GPU_SPAN");
    span_on=opt && !strcmp(opt,"1");
    if (!span_on) return;
    VkPhysicalDeviceProperties props;
    pvkGetPhysicalDeviceProperties(gpu,&props);
    span_period=props.limits.timestampPeriod;
    span_bits=bits;
    if (bits && bits<=64 && span_period>0) {
        VkQueryPoolCreateInfo info={.sType=VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType=VK_QUERY_TYPE_TIMESTAMP,.queryCount=3};
        for (unsigned i=0;i<VK_FIF_MAX;i++) {
            VkQueryPool pool=VK_NULL_HANDLE;
            if (pvkCreateQueryPool(s_vk.device,&info,NULL,&pool)!=VK_SUCCESS) {
                vk_span_release(); span_on=1;
                break;
            }
            spans[i].pool=pool;
        }
    }
    fprintf(stderr,"[gpu-span] timestamps=%u bits=%u ns_per_tick=%.4f\n",!!spans[0].pool,bits,span_period);
}
static void vk_span_mark(unsigned index)
{
    frame_span *s=&spans[s_fif_cur];
    if (span_on!=1 || !s->pool || s->pending || s->marks!=index || index>=3) return;
    pvkCmdWriteTimestamp(s_vk.cmd,index ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         s->pool,index);
    ++s->marks;
}
static void vk_span_begin(void)
{
    frame_span *s=&spans[s_fif_cur];
    if (span_on!=1 || !s->pool || s->pending) return;
    s->marks=0;
    pvkCmdResetQueryPool(s_vk.cmd,s->pool,0,3);
    vk_span_mark(0);
}
static void vk_span_submit(unsigned image,unsigned draws,unsigned edge,uint64_t submitted)
{
    if (span_on!=1) return;
    frame_span *s=&spans[s_fif_cur];
    s->stamp=hz_input_stamp(); s->image=image; s->draws=draws; s->edge=edge;
    s->serial=++span_serial; s->submitted=submitted; s->pending=1;
}
static void vk_span_retire(unsigned slot,uint64_t begin,uint64_t end)
{
    frame_span *s=&spans[slot];
    if (!s->pending) return;
    s->pending=0;
    uint64_t t[3];
    int valid=s->pool && s->marks==3 &&
        pvkGetQueryPoolResults(s_vk.device,s->pool,0,3,sizeof t,t,sizeof t[0],VK_QUERY_RESULT_64_BIT)==VK_SUCCESS;
    double render=valid ? span_delta(t[0],t[1],span_bits)*span_period/1000.0 : -1;
    double blit=valid ? span_delta(t[1],t[2],span_bits)*span_period/1000.0 : -1;
    s->marks=0;
    if (end<begin || begin<s->submitted) return;
    fprintf(stderr,"[gpu-span] f=%u serial=%llu slot=%u image=%u draws=%u edge=%u age_ns=%llu wait_ns=%llu valid=%d game_us=%.2f blit_us=%.2f\n",
        (unsigned)(s->stamp>>32),(unsigned long long)s->serial,slot,s->image,s->draws,s->edge,
        (unsigned long long)(begin-s->submitted),(unsigned long long)(end-begin),valid,render,blit);
}
