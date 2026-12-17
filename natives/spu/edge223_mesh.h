#ifndef EDGE223_MESH_H
#define EDGE223_MESH_H

#include <stdint.h>
#include <string.h>

/* Like the upstream mesh store, split immutable mesh input from per-draw pose.
 * Keep the job's claims, DMA and downstream work. This cache only owns bytes
 * from the guarded, fixed-table decoder and verifies every input on each use. */
/* Allow at least three simultaneous full 1,024-vertex entries per set. */
enum { EDGE_MESH_SETS = 32, EDGE_MESH_WAYS = 16, EDGE_MESH_BYTES = 192*1024,
       EDGE_MESH_MIN = 64, EDGE_MESH_MAX = 1024 };

typedef struct {
    uint32_t count, tangents, shift, csr, offset[4];
} EdgeMeshKey;

typedef struct {
    EdgeMeshKey key;
    const uint8_t *records, *tangent;
    uint8_t *out[3];
} EdgeMeshView;

typedef struct {
    EdgeMeshKey key;
    uint32_t start, end;
} EdgeMeshSlot;

typedef struct {
    unsigned busy, next, cursor;
    EdgeMeshSlot slots[EDGE_MESH_WAYS];
    uint8_t bytes[EDGE_MESH_BYTES];
} EdgeMeshSet;

typedef struct {
    EdgeMeshSet sets[EDGE_MESH_SETS];
    unsigned check;
} EdgeMeshCache;

typedef struct {
    EdgeMeshSet *set;
    EdgeMeshSlot *check;
} EdgeMeshClaim;

static inline uint32_t edge_mesh_word(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

/* A sample chooses a set, never a hit. The caller has proved input and
 * output spans are disjoint and the three actual output planes cannot alias. */
static inline int edge_mesh_try(EdgeMeshCache *cache, const EdgeMeshView *v, EdgeMeshClaim *claim)
{
    *claim = (EdgeMeshClaim){0};
    const uint32_t n = v->key.count;
    if (n < EDGE_MESH_MIN || n > EDGE_MESH_MAX || (n & 1u) || v->key.tangents > 1)
        return 0;
    const uint32_t sample = edge_mesh_word(v->records) ^ (n << 8) ^
                            edge_mesh_word(v->records + 9*n - 4) ^
                            edge_mesh_word(v->records + 9*(n/2)) * 0x9E3779B1u;
    const unsigned tan = v->key.tangents;
    const uint32_t format = v->key.offset[0] * 0x85EBCA6Bu ^
        (tan ? v->key.offset[1] ^ (v->key.offset[2] << 4) ^ edge_mesh_word(v->tangent) : 0u);
    const uint32_t hash = (sample * 0x85EBCA6Bu ^ format) * 0x9E3779B1u;
    EdgeMeshSet *set = &cache->sets[((uint64_t)hash * EDGE_MESH_SETS) >> 32];
    if (__atomic_exchange_n(&set->busy, 1, __ATOMIC_ACQUIRE)) return 0;
    for (unsigned i = 0; i < EDGE_MESH_WAYS; i++) {
        EdgeMeshSlot *slot = &set->slots[i];
        if (slot->key.count != n || memcmp(&slot->key, &v->key, sizeof v->key)) continue;
        const uint8_t *data = set->bytes + slot->start;
        if (memcmp(data, v->records, 9*n) || (tan && memcmp(data + 9*n, v->tangent, 3*n)))
            continue;
        if (cache->check) {
            *claim = (EdgeMeshClaim){set, slot};
            return 0;
        }
        data += (9 + 3*tan)*n;
        for (unsigned j = 0; j < 2+tan; j++)
            memcpy(v->out[j], data + 16*n*j, 16*n);
        __atomic_store_n(&set->busy, 0, __ATOMIC_RELEASE);
        return 1;
    }
    claim->set = set;
    return 0;
}

/* A check holds the set until the original decoder has produced all planes.
 * Misses append to a bounded ring. Retire every overlapped record before reuse. */
static inline int edge_mesh_finish(EdgeMeshClaim *claim, const EdgeMeshView *v)
{
    EdgeMeshSet *set = claim->set;
    const uint32_t n = v->key.count, tan = v->key.tangents;
    const uint32_t input = (9 + 3*tan)*n;
    int equal = 1;
    if (claim->check) {
        const uint8_t *data = set->bytes + claim->check->start + input;
        for (unsigned j = 0; j < 2+tan; j++)
            if (memcmp(v->out[j], data + 16*n*j, 16*n)) equal = 0;
        if (!equal) claim->check->key.count = 0;
    } else {
        const uint32_t size = input + (2+tan)*16*n;
        const uint32_t start = set->cursor + size <= EDGE_MESH_BYTES ? set->cursor : 0;
        const uint32_t end = start + size;
        for (unsigned i = 0; i < EDGE_MESH_WAYS; i++) {
            EdgeMeshSlot *slot = &set->slots[i];
            if (slot->start < end && start < slot->end) slot->key.count = 0;
        }
        uint8_t *data = set->bytes + start;
        memcpy(data, v->records, 9*n);
        if (tan) memcpy(data + 9*n, v->tangent, 3*n);
        for (unsigned j = 0; j < 2+tan; j++)
            memcpy(data + input + 16*n*j, v->out[j], 16*n);
        set->slots[set->next] = (EdgeMeshSlot){v->key, start, end};
        set->next = (set->next + 1) % EDGE_MESH_WAYS;
        set->cursor = end;
    }
    claim->set = NULL;
    __atomic_store_n(&set->busy, 0, __ATOMIC_RELEASE);
    return equal;
}
#endif
