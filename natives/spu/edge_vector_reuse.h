#ifndef EDGE_VECTOR_REUSE_H
#define EDGE_VECTOR_REUSE_H

#include <stdint.h>
#include <string.h>

/* Two ways tolerate meshes with the same sampled words. These bytes belong to
 * a single fixed-table CSR_FAST decoder, never to a particular DMA address. */
enum { EDGE_VECTOR_SETS = 128, EDGE_VECTOR_MIN = 64, EDGE_VECTOR_MAX = 1024 };
typedef struct {
    uint32_t count, stride;
    uint8_t input[9 * EDGE_VECTOR_MAX];
    uint8_t output[16 * EDGE_VECTOR_MAX];
} EdgeVectorEntry;

typedef struct {
    unsigned busy, victim;
    EdgeVectorEntry ways[2];
} EdgeVectorSet;

typedef struct {
    EdgeVectorSet sets[EDGE_VECTOR_SETS];
} EdgeVectorCache;

typedef struct {
    EdgeVectorSet* set;
    uint32_t count, stride, bytes;
} EdgeVectorMiss;

static inline uint32_t edge_vector_word(const uint8_t* p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

/* Caller checked disjoint LS spans and initialized the decoder tables. The
 * sample only selects a set. Compare the full span, including the last load's
 * fourth byte. A busy set costs a regular decode and never delays another job. */
static inline int edge_vector_try(EdgeVectorCache* cache, const uint8_t* input,
                                  uint32_t stride, uint32_t count, uint8_t* out,
                                  EdgeVectorMiss* miss)
{
    miss->set = NULL;
    if (!cache || count < EDGE_VECTOR_MIN || count > EDGE_VECTOR_MAX ||
        (count & 1u) || (stride != 3 && stride != 9)) return 0;
    const uint32_t last = (count - 1) * stride;
    uint32_t sample = edge_vector_word(input) ^ (count << 8) ^ edge_vector_word(input + last);
    sample ^= edge_vector_word(input + (count / 2) * stride) * 0x9E3779B1u;
    const uint32_t index = (uint32_t)(sample * 0x85EBCA6Bu) >> 25;
    EdgeVectorSet* set = &cache->sets[index];
    if (__atomic_exchange_n(&set->busy, 1, __ATOMIC_ACQUIRE)) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        const EdgeVectorEntry* entry = &set->ways[i];
        if (entry->count == count && entry->stride == stride &&
            !memcmp(input, entry->input, last + 4)) {
            memcpy(out, entry->output, 16 * count);
            set->victim = i ^ 1u;
            __atomic_store_n(&set->busy, 0, __ATOMIC_RELEASE);
            return 1;
        }
    }
    *miss = (EdgeVectorMiss){set, count, stride, last + 4};
    return 0;
}

static inline void edge_vector_finish(EdgeVectorMiss* miss, const uint8_t* input,
                                      const uint8_t* out, int clean)
{
    EdgeVectorSet* set = miss->set;
    if (!set) return;
    if (clean) {
        EdgeVectorEntry* entry = &set->ways[set->victim];
        entry->count = miss->count;
        entry->stride = miss->stride;
        memcpy(entry->input, input, miss->bytes);
        memcpy(entry->output, out, 16 * miss->count);
        set->victim ^= 1u;
    }
    miss->set = NULL;
    __atomic_store_n(&set->busy, 0, __ATOMIC_RELEASE);
}
#endif
