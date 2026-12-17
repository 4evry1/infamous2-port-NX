#pragma once
#include <stdint.h>

typedef struct { uint64_t held, sample_ns; } hz_pad_edges;
static inline uint64_t hz_pad_rise(hz_pad_edges *p,uint64_t held,uint64_t now,uint64_t *previous)
{
    *previous=p->sample_ns;
    uint64_t rise=p->sample_ns && p->sample_ns<now ? held & ~p->held : 0;
    *p=(hz_pad_edges){held,now};
    return rise;
}
