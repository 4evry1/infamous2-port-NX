/* Exercise the production recorder against a real offscreen Vulkan command buffer. */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include "../vk_shadow_spirv.h"
typedef uint8_t u8;
typedef uint32_t u32;
enum { VK_ENG_TOPOLOGIES=5, VK_ENG_MAX_OBJ=2 };
typedef struct { VkBuffer buf; VkDeviceSize size; void *ptr; int coherent; } vk_buffer;
typedef struct { VkShaderModule vs; } vk_ev_in;
typedef struct { struct vk_shadow_variants *shadow; VkPipeline variant[5][4]; u32 key_ok,key[1]; } vk_eng_pipe;
typedef struct { const u32 *w; size_t n; } vk_sc_mem_ent;

static struct { VkDevice device; VkCommandBuffer cmd; } s_vk;
static struct { VkPipelineLayout pipe_layout; } s_g;
static struct { int rp_open; vk_buffer uarena; VkDeviceSize ualign,ucur; } s_batch;
static struct { int verify; } s_fdb;
static struct { int on; } s_fdc;
static struct { int phase; } s_rtd;
static struct { unsigned depth; } s_eng_bound;
static struct { int route_shadow; } s_eobj[2];
static struct { u32 vs_bytes; } s_e2;
static u32 s_dset_gen,s_gp_ops[8];
#define pvkDestroyPipeline vkDestroyPipeline
#define pvkDestroyShaderModule vkDestroyShaderModule
#define pvkCreateShaderModule vkCreateShaderModule
static u32 pipeline_binds, descriptor_binds;
static void fixture_descriptor_bind(VkCommandBuffer cmd, VkPipelineBindPoint point, VkPipelineLayout layout,
                                    u32 first, u32 count, const VkDescriptorSet *sets, u32 ndyn, const u32 *dyn)
{
    ++descriptor_binds;
    vkCmdBindDescriptorSets(cmd, point, layout, first, count, sets, ndyn, dyn);
}
static void fixture_pipeline_bind(VkCommandBuffer cmd, VkPipelineBindPoint point, VkPipeline pipeline)
{
    ++pipeline_binds;
    vkCmdBindPipeline(cmd, point, pipeline);
}
#define pvkCmdBindDescriptorSets fixture_descriptor_bind
#define pvkCmdBindPipeline fixture_pipeline_bind
#define pvkCmdDrawIndexed vkCmdDrawIndexed
static vk_sc_mem_ent cached;
static vk_eng_pipe program;
static const vk_sc_mem_ent *vk_sc_mem_get(u32 key){ (void)key; return &cached; }
static void vk_ev_from(vk_eng_pipe *p,u32 t,u32 k,int neg,vk_ev_in *in)
{ (void)p;(void)t;(void)k;(void)neg;in->vs=VK_NULL_HANDLE; }
extern VkResult fixture_make_pipeline(VkShaderModule,VkPipeline*);
static VkResult vk_eng_variant_build(vk_ev_in *in,VkPipeline *p,int bg)
{ (void)bg;return fixture_make_pipeline(in->vs,p); }
static _Thread_local u32 vk_shadow_pending_count;
#include "../vk_shadow_instances.inc"
_Thread_local rsx_fifo_draw_scope *rsx_current_draw_scope;
static rsx_fifo_draw_scope scope;
void fixture_init(VkDevice dev,VkPipelineLayout layout,VkPipeline original,const u32 *spv,size_t n)
{
    s_vk.device=dev;s_g.pipe_layout=layout;
    program.variant[0][0]=original;program.key_ok=1;cached=(vk_sc_mem_ent){spv,n};
}
void fixture_begin(VkCommandBuffer cmd,VkBuffer buf,void *mapped,size_t bytes,u32 align,size_t cursor)
{
    s_vk.cmd=cmd;s_batch.uarena=(vk_buffer){buf,bytes,mapped,1};
    s_batch.ualign=align;s_batch.ucur=cursor;s_batch.rp_open=1;
    s_eng_bound.depth=1;s_eobj[1].route_shadow=1;s_e2.vs_bytes=8224;
    s_gp_ops[7]=0;pipeline_binds=descriptor_binds=0;++s_dset_gen;scope.finish=NULL;rsx_current_draw_scope=&scope;
}
void fixture_draw(VkDescriptorSet set,u32 vs,u32 ps,int shadow)
{
    s_eobj[1].route_shadow=shadow;
    VkPipeline pipe=program.variant[0][0];
    VkBuffer b=s_batch.uarena.buf;
    if(vk_shadow_join(&program,pipe,set,b,0,b,0,3,vs,ps)) return;
    vk_shadow_before_descriptor_bind(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                      s_g.pipe_layout, 0, 1, 2);
    u32 dyn[]={vs,ps};
    fixture_descriptor_bind(s_vk.cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,s_g.pipe_layout,0,1,&set,2,dyn);
    vk_shadow_draw(1,&program,0,pipe,set,b,0,b,0,3,vs,ps);
}
void fixture_boundary(void)
{
    vk_shadow_before_pipeline_bind(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS);
    fixture_pipeline_bind(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, program.variant[0][0]);
}
void fixture_bind_counts(u32 *pipelines, u32 *descriptors)
{
    *pipelines = pipeline_binds;
    *descriptors = descriptor_binds;
}
u32 fixture_end(void){if(scope.finish)scope.finish();rsx_current_draw_scope=NULL;return s_gp_ops[7];}
void fixture_release(void){vk_shadow_release(program.shadow);program.shadow=NULL;}
