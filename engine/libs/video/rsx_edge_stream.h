#pragma once
#include <stdint.h>
#include <stddef.h>

/* Binding 1 begins with eight words per job. A nonzero word offset
 * above spec[0]'s low 12 bits selects compact, slot-ordered planes. */
enum {
    RSX_EDGE_DEFAULT_TAG = 14u, RSX_EDGE_DEFAULT_WORDS = 4u,
    RSX_EDGE_HALF3_TAG = 15u,
    RSX_EDGE_PITCH_10 = 1u, RSX_EDGE_PITCH_14 = 7u,
    RSX_EDGE_JOBS = 16384u, RSX_EDGE_JOB_WORDS = RSX_EDGE_JOBS * 8u,
    RSX_EDGE_BASE_STREAM_WORDS = (2u << 20) / 4u, RSX_EDGE_SPEC_BITS = 12u,
    RSX_EDGE_OFFSET_BITS = 32 - RSX_EDGE_SPEC_BITS,
    RSX_EDGE_STREAM_WORDS = (1u << RSX_EDGE_OFFSET_BITS) - RSX_EDGE_JOB_WORDS,
    RSX_EDGE_BURST_WORDS = (5u << 20) / 4u
};
/* Pitch codes 2..6 and their offsets count 32-bit words. The two
 * remaining nonzero codes use halfwords, including their offsets. */
static inline uint32_t rsx_edge_half_pitch(uint32_t code)
{
    return code==RSX_EDGE_PITCH_10 ? 5u : code==RSX_EDGE_PITCH_14 ? 7u : 0u;
}

static inline uint32_t rsx_edge_pair_words(uint32_t layout, uint32_t count)
{
    const uint32_t code=layout>>15, halves=rsx_edge_half_pitch(code);
    return halves ? (count*halves+1u)/2u : count*code;
}

typedef struct { uint32_t word, epoch; } rsx_edge_source;
typedef struct { rsx_edge_source source; uint32_t slot, words; } rsx_edge_aux;
typedef struct { uint32_t used, capacity, epoch; } rsx_edge_stream;
typedef uint8_t* (*rsx_edge_reserve_fn)(void*, uint32_t, rsx_edge_source*);

static inline void rsx_edge_stream_begin(rsx_edge_stream* s, uint32_t capacity, uint32_t epoch)
{
    s->used=0;
    s->capacity=capacity<=RSX_EDGE_BURST_WORDS ? capacity : 0;
    s->epoch=epoch;
}

static inline uint8_t* rsx_edge_stream_take(rsx_edge_stream* s, uint8_t* tail,
                                            uint32_t words, rsx_edge_source* result)
{
    if (!tail || !words || s->used>s->capacity || words>s->capacity-s->used) return NULL;
    result->word=RSX_EDGE_JOB_WORDS+s->used;
    result->epoch=s->epoch;
    s->used+=words;
    return tail+(result->word-RSX_EDGE_JOB_WORDS)*4u;
}

static inline int rsx_edge_stream_valid(const rsx_edge_stream* s, rsx_edge_source src, uint32_t words)
{
    return src.epoch==s->epoch && src.word>=RSX_EDGE_JOB_WORDS && words && words<=s->used &&
           src.word-RSX_EDGE_JOB_WORDS<=s->used-words;
}
