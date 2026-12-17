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
typedef struct { void* ptr; VkBuffer buf; VkDeviceSize size; int coherent; } vk_buffer;
static unsigned s_fif_cur;
#define vk_batch_on() 1
#define vk_batch_shadow() 1
"""
src+=section(backend,'typedef struct vk_edge_partial_stats','} vk_edge_partial_stats;')+'} vk_edge_partial_stats;\n'
src+='static struct { vk_buffer varena; vk_edge_partial_stats edge_partial; } s_batch;\n'
src+=section(gpu,'#define VK_EG_JOBS','static int vk_eg_env(')
src+=r"""
static VkDeviceSize attempts[4];
static unsigned attempted, failures, not_coherent, destroyed;
static int vk_create_host_buffer(vk_buffer *b, VkDeviceSize bytes, VkBufferUsageFlags usage)
{
    assert(usage==VK_BUFFER_USAGE_STORAGE_BUFFER_BIT && attempted < 4);
    attempts[attempted++]=bytes;
    b->coherent = attempted > not_coherent;
    return attempted <= failures;
}
static void vk_destroy_idle_buffer(vk_buffer *b) { ++destroyed; memset(b,0,sizeof *b); }
"""
src+=section(gpu,'static int vk_eg_allocate_jobs','static void vk_eg_init')
src+=section(gpu,'static u8* vk_eg_reserve_source','/* The frame slot\'s vertex arena')
src+=section(gpu,'static int vk_eg_complete_rows','/* The frame slot\'s command buffer')
src+=section(backend,'static inline void vk_edge_host_slots','enum { VK_VERTEX_ARENA_BASE')
src+=r"""
static u32 jobs[RSX_EDGE_JOB_WORDS + (5u<<18)], groups[32];
static void check_stream_capacity(void)
{
    vk_eg_slot slot={0};
    s_vkeg.max_range=4u<<20;
    assert(vk_eg_allocate_jobs(&slot,RSX_EDGE_STREAM_WORDS));
    assert(attempted==1 && attempts[0]==4u<<20);
    assert(slot.stream.capacity==917504 && slot.stream.used==0);
    uint8_t* base=(uint8_t*)(jobs+RSX_EDGE_JOB_WORDS);
    rsx_edge_source ref={0};
    assert(rsx_edge_stream_take(&slot.stream,base,slot.stream.capacity-1,&ref)==base);
    assert(rsx_edge_stream_take(&slot.stream,base,1,&ref)==(uint8_t*)&jobs[(1u<<20)-1]);
    assert((ref.word<<12)==0xfffff000u && rsx_edge_stream_valid(&slot.stream,ref,1));
    assert(!rsx_edge_stream_take(&slot.stream,base,1,&ref));
    attempted=0; not_coherent=1;
    assert(vk_eg_allocate_jobs(&slot,RSX_EDGE_STREAM_WORDS));
    assert(attempted==2 && destroyed==1 && attempts[1]==(2560u<<10));
    assert(slot.stream.capacity==524288 && !slot.stream.used && !rsx_edge_stream_valid(&slot.stream,ref,1));
    attempted=destroyed=not_coherent=0; failures=2;
    assert(vk_eg_allocate_jobs(&slot,RSX_EDGE_STREAM_WORDS));
    assert(attempted==3 && destroyed==2 && attempts[2]==(512u<<10) && !slot.stream.capacity);
    attempted=destroyed=0;
    assert(!vk_eg_allocate_jobs(&slot,RSX_EDGE_BASE_STREAM_WORDS));
    assert(attempted==2 && destroyed==2 && attempts[0]==(2560u<<10));
    attempted=destroyed=failures=0;
    assert(vk_eg_allocate_jobs(&slot,0) && !slot.stream.capacity && attempted==1);
    attempted=0;
    s_vkeg.max_range=6u<<20;
    const u32 expanded=5u<<18;
    assert(vk_eg_allocate_jobs(&slot,expanded) && slot.stream.capacity==expanded);
    attempted=0; failures=1;
    assert(vk_eg_allocate_jobs(&slot,expanded) && slot.stream.capacity==917504);
    assert(attempted==2 && destroyed==1);
    attempted=destroyed=failures=0;
    s_vkeg.max_range=4u<<20;
    assert(vk_eg_allocate_jobs(&slot,expanded) && slot.stream.capacity==917504 && attempted==1);
    attempted=0;
}
static void check_paired(void)
{
    /* Three unaligned rows in memory order UV, color. Layout reverses them. */
    u8 mem[37];
    for (unsigned i=0;i<sizeof mem;i++) mem[i]=i;
    rsx_vertex_fetch_plan plan = {0};
    plan.layout.stride=48; plan.layout.count=3;
    for (unsigned a=1; a<=2; a++) {
        plan.layout.attrs[a]=a;
        rsx_vertex_fetch_attr* attr=&plan.attr[a];
        attr->desc.type = a==1 ? RSX_VTX_TYPE_UNORM8 : RSX_VTX_TYPE_FLOAT;
        attr->desc.size = a==1 ? 4 : 2;
        attr->elem_size = a==1 ? 4 : 8;
        attr->stride=12;
        attr->stable_first=3; attr->stable_last=5;
        attr->stable_base=mem+1+(a==1 ? 8 : 0);
    }
    vk_eg_slot* slot=&s_vkeg.s[0];
    slot->jobs.ptr=jobs; slot->grp.ptr=groups;
    s_vkeg.on=s_vkeg.pair=1;
    s_batch.varena.size=s_vkeg.max_range=4096;
    rsx_edge_source ref={0};
    u32 tags=0, layout=0;
#define PAIR() rsx_edge_pack_interleaved(&plan,3,3,1,&tags,vk_eg_reserve_source,0,&ref,&layout)
    rsx_edge_stream_begin(&slot->stream,8,1);
    assert(!PAIR() && !ref.word && !slot->stream.used);
    rsx_edge_stream_begin(&slot->stream,9,2);
    plan.attr[1].stable_base--;
    assert(!PAIR());
    plan.attr[1].stable_base++;
    plan.attr[2].desc.frequency=2;
    assert(!PAIR());
    plan.attr[2].desc.frequency=0;
    plan.attr[1].stable_last=4;
    assert(!PAIR());
    plan.attr[1].stable_last=5;
    plan.attr[2].stride=16;
    assert(!PAIR() && !slot->stream.used);
    plan.attr[2].stride=12;
    assert(PAIR()==6 && tags==0xb30 && layout==((3u<<15)|2u));
    assert(!memcmp(jobs+ref.word,mem+1,36));
    memset(mem,0,sizeof mem);
    assert(((u8*)(jobs+ref.word))[35]==36);
    rsx_be_edge_job j={.count=3,.spec={0x30,0,0},.decode=tags,.source=ref,.interleave=layout};
    slot->stream.used--;
    assert(!vk_eng_edge_jobs(NULL,&j,1));
    slot->stream.used++;
    j.interleave^=2;
    assert(!vk_eng_edge_jobs(NULL,&j,1));
    j.interleave=layout;
    assert(vk_eng_edge_jobs(NULL,&j,1));
    s_vkeg.take=1;
    vk_eg_append(0,48,3);
    assert(jobs[7]==(layout<<12) && groups[0]==0);
    assert(s_vkeg.pair_rows==3);
    rsx_edge_stream_begin(&slot->stream,9,3);
    assert(!vk_eng_edge_jobs(NULL,&j,1));
    j=(rsx_be_edge_job){.count=129,.spec={0x30,0,0}};
    assert(vk_eng_edge_jobs(NULL,&j,1));
    s_vkeg.take=1;
    vk_eg_append(0,16,129);
    for (u32 g=1;g<=3;g++) assert(groups[g]==0x10001u);
    u32 last[2]={0};
    vk_eg_group_range(last,65534,2,16383);
    assert(last[0]==0xfffe3fffu && last[1]==last[0]);
    memset(&s_vkeg,0,sizeof s_vkeg);
    memset(&s_batch,0,sizeof s_batch);
#undef PAIR
}
/* The crowd's color, three half floats, and optional UV occupy slots
 * 2, 3 and 5. Exercise a reordered EXACT-sized source ending on a halfword. */
static void check_half_pair(u32 pitch, u32 count)
{
    const u32 bytes=pitch*count, words=(bytes+3u)/4u;
    u8 mem[bytes+1u];
    for (unsigned i=0;i<sizeof mem;i++) mem[i]=i+1;
    rsx_vertex_fetch_plan plan={0};
    plan.layout.count=pitch==10 ? 5 : 6;
    plan.layout.stride=plan.layout.count*16u;
    const u32 owned=0x13u;
    for (unsigned slot=2;slot<plan.layout.count;slot++) {
        if (slot==4) continue;
        const unsigned a=slot==2 ? 3 : slot==3 ? 8 : 10;
        plan.layout.attrs[slot]=a;
        rsx_vertex_fetch_attr* attr=&plan.attr[a];
        attr->desc.type=slot==2 ? RSX_VTX_TYPE_UNORM8 : RSX_VTX_TYPE_HALF;
        attr->desc.size=slot==2 ? 4 : slot==3 ? 3 : 2;
        attr->elem_size=slot==3 ? 6 : 4;
        attr->stride=pitch;
        attr->stable_first=3; attr->stable_last=2+count;
        attr->stable_base=mem+1+(slot==2 ? 6 : slot==3 ? 0 : 10);
    }
    vk_eg_slot* slot=&s_vkeg.s[0];
    slot->jobs.ptr=jobs; slot->grp.ptr=groups;
    s_vkeg.on=s_vkeg.pair=1;
    s_batch.varena.size=s_vkeg.max_range=4096;
    rsx_be_edge_job j={.count=count,.spec={0x30,0x153,0x454}};
#define PACK_HALF() rsx_edge_pack_interleaved(&plan,3,count,owned,&j.decode,vk_eg_reserve_source,0,&j.source,&j.interleave)
    rsx_edge_stream_begin(&slot->stream,RSX_EDGE_BURST_WORDS,47);
    slot->stream.used=RSX_EDGE_BURST_WORDS-words+1;
    assert(!PACK_HALF() && !j.source.word);
    slot->stream.used--;
    plan.attr[3].stable_base-=2;
    assert(!PACK_HALF()); /* overlap */
    plan.attr[3].stable_base+=2;
    plan.attr[8].desc.frequency=2;
    assert(!PACK_HALF());
    plan.attr[8].desc.frequency=0;
    plan.divider_mask=1u<<8;
    assert(!PACK_HALF());
    plan.divider_mask=0;
    plan.attr[8].stable_last--;
    assert(!PACK_HALF());
    plan.attr[8].stable_last++;
    const u32 end=RSX_EDGE_JOB_WORDS+RSX_EDGE_BURST_WORDS;
    jobs[end-1u]=0xffffffffu;
    assert(PACK_HALF()==(pitch==10 ? 0xcu : 0x2cu));
    assert(j.decode==(pitch==10 ? 0xf300u : 0x10f300u));
    assert(j.interleave==((pitch==10 ? 1u<<15 : (7u<<15)|(5u<<12))|(3u<<3)));
    assert(j.source.word==end-words && slot->stream.used==RSX_EDGE_BURST_WORDS);
    assert(!memcmp(jobs+j.source.word,mem+1,bytes));
    if (count&1u) assert(!(jobs[end-1u]>>16));
    memset(mem,0,sizeof mem);
    assert(((u8*)(jobs+j.source.word))[bytes-1]==bytes+1u);
    slot->stream.used--;
    assert(!vk_eng_edge_jobs(NULL,&j,1));
    slot->stream.used++;
    rsx_be_edge_job bad=j;
    bad.interleave^=1u<<3;
    assert(!vk_eng_edge_jobs(NULL,&bad,1));
    bad=j; bad.decode^=13u<<12;
    assert(!vk_eng_edge_jobs(NULL,&bad,1));
    bad=j; bad.interleave=0;
    assert(!vk_eng_edge_jobs(NULL,&bad,1));
    assert(vk_eng_edge_jobs(NULL,&j,1));
    s_vkeg.take=1;
    vk_eg_append(0,plan.layout.stride,count);
    assert(jobs[7]==(0x40000454u|(j.interleave<<12)));
    assert(s_vkeg.pair_bytes==words*4u && s_vkeg.stream_bytes==words*4u);
    assert(s_vkeg.decode_bytes==bytes);
    memset(&s_vkeg,0,sizeof s_vkeg);
    memset(&s_batch,0,sizeof s_batch);
#undef PACK_HALF
}
int main(void)
{
    check_paired();
    check_half_pair(10,3); check_half_pair(10,2);
    check_half_pair(14,3); check_half_pair(14,2);
    check_stream_capacity();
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
    /* Slot 3 is a repeated half pair, from a draw beginning midway
     * through a group of four. One compact element per group. */
    rsx_edge_stream_begin(&slot->stream,10,14);
    p.layout.attrs[3]=3;
    rsx_vertex_fetch_attr* extra=&p.attr[3];
    extra->desc.type=RSX_VTX_TYPE_HALF; extra->desc.size=2;
    extra->desc.frequency=4;
    extra->stride=extra->elem_size=4;
    extra->stable_base=src; extra->stable_first=1; extra->stable_last=2;
    const u32 inputs[2]={0x00c0003cu,0x00000040u};
    memcpy(src,inputs,sizeof inputs);
    rsx_be_edge_job x={.count=3,.spec={0x30,0x130,0x230}};
    assert(rsx_edge_pack_aux(&p,6,3,7,vk_eg_reserve_source,0,&x.aux)==8);
    assert(slot->stream.used==4 && x.aux.slot==3 && x.aux.words==4);
    memset(src,0xff,sizeof src);
    const u32* data=jobs+x.aux.source.word;
    assert(data[1]==2 && !memcmp(data+2,inputs,8));
    assert(vk_eng_edge_jobs(0,&x,1));
    s_vkeg.take=1;
    assert(vk_edge_stage_vertices(dst,NULL,0,3,64));
    assert(jobs[(slot->nj-1)*8+6]==(x.aux.source.word<<12)+0x130);
    assert(s_vkeg.aux_vectors==3 && s_vkeg.aux_bytes==16);
    slot->stream.used--;
    assert(!vk_eng_edge_jobs(0,&x,1));
    slot->stream.used++;
    x.spec[2]=0x330;
    assert(!vk_eng_edge_jobs(0,&x,1));
    x.spec[2]=0x230;
    rsx_edge_stream_begin(&slot->stream,3,15);
    assert(!vk_eng_edge_jobs(0,&x,1));
    assert(!rsx_edge_pack_aux(&p,6,3,7,vk_eg_reserve_source,0,&x.aux));
    assert(!slot->stream.used && !x.aux.source.word);
    rsx_edge_stream_begin(&slot->stream,10,16);
    p.divider_mask=1u<<3;
    extra->stable_first=0; extra->stable_last=3;
    assert(rsx_edge_pack_aux(&p,6,3,7,vk_eg_reserve_source,0,&x.aux)==8);
    assert(x.aux.words==6 && jobs[x.aux.source.word+1]==2);
    extra->stable_last=2;
    assert(!rsx_edge_pack_aux(&p,6,3,7,vk_eg_reserve_source,0,&x.aux));
    assert(!rsx_edge_pack_aux(&p,0xfffff,3,7,vk_eg_reserve_source,0,&x.aux));
    p.layout.attrs[3]=0;
    assert(!rsx_edge_pack_aux(&p,6,3,7,vk_eg_reserve_source,0,&x.aux));
    p.layout.attrs[3]=3;
    extra->desc.frequency=1;
    extra->desc.type=RSX_VTX_TYPE_UINT8;
    extra->desc.size=extra->stride=extra->elem_size=1;
    u8 small[]={17,42,255};
    extra->stable_base=small;
    rsx_edge_stream_begin(&slot->stream,5,17);
    assert(rsx_edge_pack_aux(&p,0,3,7,vk_eg_reserve_source,0,&x.aux)==8);
    data=jobs+x.aux.source.word;
    assert(data[2]==17 && data[3]==42 && data[4]==255);
    u8 odd[35];
    for (u32 i=0;i<sizeof odd;++i) odd[i]=(u8)(i+19);
    extra->stable_base=odd+1;
    extra->desc.type=RSX_VTX_TYPE_FLOAT; extra->desc.size=2;
    extra->stride=13; extra->elem_size=8;
    rsx_edge_stream_begin(&slot->stream,8,18);
    assert(rsx_edge_pack_aux(&p,0,3,7,vk_eg_reserve_source,0,&x.aux)==8);
    assert(x.aux.words==8);
    for (u32 i=0;i<3;++i)
        assert(!memcmp(jobs+x.aux.source.word+2+2*i,odd+1+13*i,8));

    /* A high auxiliary snapshot can accompany a low plane or a high one.
     * Exercise both high bits independently and check the last valid word. */
    u8 expanded_rows[3*80];
    s_batch.varena.size=s_vkeg.max_range=sizeof expanded_rows;
    for (unsigned hi=0; hi<4; ++hi) {
        rsx_edge_stream_begin(&slot->stream,5u<<18,19+hi);
        slot->stream.used=slot->stream.capacity;
        u32 limit=RSX_EDGE_JOB_WORDS+slot->stream.capacity;
        x.source=(rsx_edge_source){(hi&1)?limit-12:RSX_EDGE_JOB_WORDS,19+hi};
        x.decode=1u<<16;
        x.aux.source=(rsx_edge_source){(hi&2)?limit-8:RSX_EDGE_JOB_WORDS+3,19+hi};
        assert(vk_eng_edge_jobs(0,&x,1));
        s_vkeg.take=1;
        assert(vk_edge_stage_vertices(expanded_rows,NULL,0,3,80));
        u32* record=jobs+(slot->nj-1)*8;
        assert((record[7]>>30)==hi && (record[7]&0x3fffffffu)==0x230u);
        assert(((record[5]>>12)|((record[7]>>30&1u)<<20))==x.source.word);
        assert(((record[6]>>12)|((record[7]>>31)<<20))==x.aux.source.word);
        x.aux.source.word=limit-7;
        assert(!vk_eng_edge_jobs(0,&x,1));
    }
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
