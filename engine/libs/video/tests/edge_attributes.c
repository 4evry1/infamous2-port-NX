#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "rsx_vertex_compact.h"
#include "rsx_edge_decode.h"
#include "rsx_edge_stream.h"

typedef struct { rsx_edge_stream stream; u8 data[32]; } Fixture;
static u8* allocate(void *user, u32 words, rsx_edge_source *source)
{
    Fixture* f=user;
    return rsx_edge_stream_take(&f->stream,f->data,words,source);
}
static u32 regular(const rsx_vertex_fetch_plan* plan, u32 first, u32 count,
                   u32 owned, u8* out, u32* tags)
{
    rsx_edge_source source={0};
    u32 skip=rsx_edge_pack_slots(plan,first,count,owned,out,tags,NULL,NULL,&source,0);
    assert(!source.word);
    return skip;
}
#define rsx_edge_pack_slots regular

int main(void) {
    u8 src[64],out[3*48];
    for (unsigned i=0;i<sizeof src;i++) src[i]=i+1;
    rsx_vertex_fetch_plan p={0};
    p.layout.stride=48; p.layout.count=3; p.layout.attrs[1]=7;
    p.layout.attrs[2]=9;
    rsx_vertex_fetch_attr *h=&p.attr[7], *u=&p.attr[9];
    h->desc.type=RSX_VTX_TYPE_HALF; h->desc.size=2;
    h->stable_base=src+1; h->stable_first=3; h->stable_last=5;
    h->stride=11; h->elem_size=4;
    *u=*h; u->desc.type=RSX_VTX_TYPE_UNORM8; u->desc.size=4; u->stable_base+=4;
    memset(out,0xfa,sizeof out);
    u32 tags=0;
    assert(rsx_edge_pack_slots(&p,3,3,1,out,&tags)==6 && tags==0x310);
    for(unsigned i=0;i<3;i++) {
        assert(!memcmp(out+48*i+16,src+1+i*11,4));
        assert(!memcmp(out+48*i+32,src+5+i*11,4));
        assert(out[48*i]==0xfa && out[48*i+15]==0xfa);
    }
    assert(rsx_edge_pack_slots(&p,3,3,3,out,&tags)==4 && tags==0x300);
    h->desc.frequency=2; u->stable_last=4;
    assert(!rsx_edge_pack_slots(&p,3,3,1,out,&tags) && !tags);
    u->stable_last=5; p.divider_mask=1u<<9;
    assert(!rsx_edge_pack_slots(&p,3,3,1,out,&tags));
    p.divider_mask=0; u->elem_size=3;
    assert(!rsx_edge_pack_slots(&p,3,3,1,out,&tags));
    u->elem_size=4;
    assert(!rsx_edge_pack_slots(&p,4,3,1,out,&tags));
    assert(!rsx_edge_pack_slots(&p,3,0,1,out,&tags));
    assert(!rsx_edge_pack_slots(&p,3,3,7,out,&tags));
    assert(!rsx_edge_pack_slots(&p,0xfffff,3,1,out,&tags));
#undef rsx_edge_pack_slots
    Fixture f={0};
    rsx_edge_source ref={0};
    rsx_edge_stream_begin(&f.stream,6,42);
    h->desc.frequency=0; u->stable_last=5;
    memset(out,0xfa,sizeof out);
    assert(rsx_edge_pack_slots(&p,3,3,1,out,&tags,allocate,&f,&ref,1)==6 && tags==0x310);
    assert(ref.word==RSX_EDGE_JOB_WORDS && ref.epoch==42 && f.stream.used==6);
    assert(rsx_edge_stream_valid(&f.stream,ref,6));
    assert(!rsx_edge_stream_valid(&f.stream,ref,7));
    for(unsigned i=0;i<sizeof out;i++) assert(out[i]==0xfa);
    for(unsigned i=0;i<3;i++) {
        assert(!memcmp(f.data+4*i,src+1+i*11,4));
        assert(!memcmp(f.data+12+4*i,src+5+i*11,4));
    }
    rsx_edge_source saved=ref;
    assert(rsx_edge_pack_slots(&p,3,3,1,out,&tags,allocate,&f,&ref,1)==6);
    assert(!ref.word && f.stream.used==6 && !memcmp(out+16,src+1,4));
    assert(!allocate(&f,UINT32_MAX,&ref));
    rsx_edge_stream_begin(&f.stream,6,43);
    u->stride=4;
    assert(rsx_edge_pack_slots(&p,3,3,3,out,&tags,allocate,&f,&ref,1)==4);
    assert(!memcmp(f.data,src+5,12) && !rsx_edge_stream_valid(&f.stream,saved,3));
    h->desc.size=4; h->elem_size=8;
    assert(rsx_edge_pack_slots(&p,3,3,1,out,&tags,allocate,&f,&ref,1)==6);
    assert(!ref.word && !memcmp(out+16,src+1,8) && f.stream.used==3);
    assert(!allocate(&f,0,&ref));
}
