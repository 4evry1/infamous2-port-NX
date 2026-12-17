"""Compile the production packing, job encoding and partial-copy functions in a host fixture."""
import os
from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
engine = here.parents[2]
video = engine/'libs/video'
def section(name, first, last):
    text=(video/name).read_text()
    i=text.index(first)
    return text[i:text.index(last,i)]
gpu = 'vk_edge_gpu.inc'
backend = 'rsx_vulkan_backend.c'
src = r"""
#include <assert.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "rsx_draw_engine.h"
#include "rsx_edge_decode.h"
#define VK_FIF_MAX 2
typedef struct { void* ptr; VkBuffer buf; VkDeviceSize size; } vk_buffer;
static unsigned s_fif_cur;
#define vk_batch_on() 1
#define vk_batch_shadow() 1
"""
src+=section(backend,'typedef struct vk_edge_partial_stats','} vk_edge_partial_stats;')+'} vk_edge_partial_stats;\n'
src+='static struct { vk_buffer varena; vk_edge_partial_stats edge_partial; } s_batch;\n'
src+=section(gpu,'#define VK_EG_JOBS','static int vk_eg_env(')
src+=section(gpu,'static u8* vk_eg_reserve_source','/* The frame slot\'s vertex arena')
src+=section(gpu,'static int vk_eg_complete_rows','/* The frame slot\'s command buffer')
src+=section(backend,'static inline void vk_edge_host_slots','enum { VK_VERTEX_ARENA_BASE')
src+=r"""
static u32 jobs[RSX_EDGE_JOB_WORDS+10], groups[16];
int main(void)
{
    u8 src[24], dst[192], scratch[192];
    for (unsigned i=0;i<24;i++) src[i]=i;
    vk_eg_slot* slot=&s_vkeg.s[0];
    slot->jobs.ptr=jobs; slot->grp.ptr=groups;
    s_vkeg.on=s_vkeg.skip_owned_rows=s_batch.edge_partial.enabled=1;
    s_batch.varena.size=s_vkeg.max_range=sizeof dst;
    rsx_edge_stream_begin(&slot->stream,6,9);
    rsx_vertex_fetch_plan p={0};
    p.layout.stride=64; p.layout.count=4;
    for(unsigned a=1;a<3;a++) {
        p.layout.attrs[a]=a;
        rsx_vertex_fetch_attr* f=&p.attr[a];
        f->desc.type=RSX_VTX_TYPE_HALF; f->desc.size=2;
        f->elem_size=4; f->stride=8;
        f->stable_base=src+(a-1u)*4; f->stable_last=2;
    }
    rsx_be_edge_job j={.count=3,.spec={0x30,0,0}};
    memset(dst,0x55,sizeof dst);
    memset(scratch,0xcc,sizeof scratch);
    p.layout.attrs[3]=3;
    assert(rsx_edge_pack_slots(&p,0,3,1,scratch,&j.decode,vk_eg_reserve_source,0,&j.source,0)==6);
    assert(j.decode==0x110);
    memset(src,0xff,sizeof src);
    for(unsigned a=0;a<2;a++) for(unsigned i=0;i<3;i++)
        assert(jobs[j.source.word+3*a+i]==0x03020100u+(i*8u+a*4u)*0x01010101u);
    assert(vk_eng_edge_jobs(0,&j,1));
    s_vkeg.take=s_vkeg.npend;
    assert(vk_edge_stage_vertices(dst,scratch,0,3,64));
    assert(jobs[5]==0x30u+(j.source.word<<12) && jobs[4]==(0x110u<<8)+64u);
    for(unsigned i=0;i<sizeof dst;i++) assert(dst[i]==(i%64u<48u ? 0x55:0xcc));
    assert(s_vkeg.stream_skipped==96 && s_vkeg.stream_bytes==24);
    assert(vk_eng_edge_jobs(0,&j,1));
    s_vkeg.take=1;
    assert(vk_edge_stage_vertices(dst,NULL,0,3,48));
    assert(s_vkeg.stream_all==1);
    rsx_edge_source unused={0};
    assert(!vk_eg_reserve_source(NULL,1,&unused) && s_vkeg.stream_full==1);
    rsx_edge_stream_begin(&slot->stream,6,10);
    assert(!vk_eng_edge_jobs(0,&j,1));
    memset(&j.source,0,sizeof j.source);
    assert(vk_eng_edge_jobs(0,&j,1));
    s_vkeg.take=1;
    assert(vk_edge_stage_vertices(dst,scratch,0,3,48));
    assert(jobs[21]==0x30);
    for(unsigned i=0;i<144;i++) if(i%48>=16) assert(dst[i]==0xcc);
    const u32 defaults[]={0x80000000u,0xc0000000u,0x7fc00abcu,0x3f800000u};
    memcpy(p.attr[3].default_value,defaults,16);
    rsx_edge_stream_begin(&slot->stream,9,11);
    assert(rsx_edge_pack_slots(&p,0,3,1,scratch,&j.decode,vk_eg_reserve_source,0,&j.source,1)==6);
    assert(!j.source.word && j.decode==0x110 && !slot->stream.used);
    rsx_edge_stream_begin(&slot->stream,10,12);
    assert(rsx_edge_pack_slots(&p,0,3,1,scratch,&j.decode,vk_eg_reserve_source,0,&j.source,1)==14);
    memset(p.attr[3].default_value,0,16);
    assert(j.decode==0xe110 && !memcmp(jobs+j.source.word+6,defaults,16));
    slot->stream.used--;
    assert(!vk_eng_edge_jobs(0,&j,1));
    slot->stream.used++;
    assert(vk_eng_edge_jobs(0,&j,1));
    s_vkeg.take=1;
    assert(vk_edge_stage_vertices(dst,NULL,0,3,64));
    assert(s_vkeg.stream_all==2 && s_vkeg.default_vectors==3 && s_vkeg.default_slots==1);
    assert(s_vkeg.stream_bytes==88);
    p.layout.attrs[3]=0;
    rsx_edge_stream_begin(&slot->stream,10,13);
    assert(rsx_edge_pack_slots(&p,0,3,1,scratch,&j.decode,vk_eg_reserve_source,0,&j.source,1)==6);
    assert(j.decode==0x110);
}
"""
def run():
    with tempfile.TemporaryDirectory() as work:
        scratch = Path(work)
        stream = scratch / 'stream.c'
        stream.write_text(src)
        for file in (stream, here / 'edge_attributes.c'):
            exe = scratch / file.stem
            subprocess.run([os.environ.get('CC','cc'), '-Wall', '-Werror', '-std=gnu11', '-O1',
                            '-no-pie', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            *['-I'+str(p) for p in (video,engine/'include',engine/'runtime',engine/'libs')],
                            file, '-o', exe], check=True)
            subprocess.run([exe], check=True)
    print('PASS Edge attributes, snapshot lifetime, mixed rows, fully GPU-owned rows, fallback, epoch and encoded offsets')


if __name__ == '__main__':
    run()
