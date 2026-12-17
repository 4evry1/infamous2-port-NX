#ifndef EDGE223_DMA_STAMP_H
#define EDGE223_DMA_STAMP_H

#define EDM_GET_HISTORY 64
#ifndef EDM_LS_BYTES
#define EDM_LS_BYTES SPU_LS_SIZE
#endif

typedef int (*EdgeDmaSample)(uint32_t ea, uint32_t len, uint64_t *stamp, int arm);
typedef uint64_t (*EdgeDmaFingerprint)(const uint8_t *bytes, uint32_t len);

typedef struct {
    uint32_t lsa, ea, size;
    uint64_t stamp, fingerprint;
    int sampled, ready;
} EdgeDmaGet;

typedef struct {
    const void *owner;
    const uint8_t *ls;
    uint32_t next, count;
    EdgeDmaGet gets[EDM_GET_HISTORY];
} EdgeDmaHistory;

typedef struct {
    uint32_t ea, base_ea, size;
    uint64_t stamp;
} EdgeDmaKey;

static EdgeDmaGet *edm_before(EdgeDmaHistory *h, const void *owner, const uint8_t *ls,
                              uint32_t lsa, uint64_t ea, uint32_t size, EdgeDmaSample sample)
{
    if (h->owner != owner || h->ls != ls) {
        h->owner = owner;
        h->ls = ls;
        h->next = h->count = 0;
    }
    if (!size) return NULL;
    if (lsa >= EDM_LS_BYTES || size > EDM_LS_BYTES - lsa) {
        h->next = h->count = 0;
        return NULL;
    }
    EdgeDmaGet *get = &h->gets[h->next++ % EDM_GET_HISTORY];
    if (h->count < EDM_GET_HISTORY) ++h->count;
    *get = (EdgeDmaGet){ .lsa = lsa, .ea = (uint32_t)ea, .size = size };
    if (ea && ea <= UINT32_MAX && size <= UINT64_C(0x100000000) - ea)
        get->sampled = sample(get->ea, size, &get->stamp, 1);
    return get;
}

static void edm_after(EdgeDmaGet *get, const uint8_t *ls, int success,
                      EdgeDmaSample sample, EdgeDmaFingerprint fingerprint)
{
    uint64_t after = 0;
    if (!get || !success || !get->sampled ||
        !sample(get->ea, get->size, &after, 0) || after != get->stamp) return;
    get->fingerprint = fingerprint(ls + get->lsa, get->size);
    get->ready = 1;
}

static int edm_resolve(const EdgeDmaHistory *h, const void *owner, const uint8_t *ls,
                       uint32_t lsa, uint32_t size, EdgeDmaKey *key,
                       EdgeDmaSample sample, EdgeDmaFingerprint fingerprint)
{
    if (h->owner != owner || h->ls != ls || !size ||
        lsa >= EDM_LS_BYTES || size > EDM_LS_BYTES - lsa) return 0;
    const uint32_t end = lsa + size;
    for (uint32_t i = 0; i < h->count; ++i) {
        const EdgeDmaGet *get = &h->gets[(h->next - i - 1) % EDM_GET_HISTORY];
        const uint32_t get_end = get->lsa + get->size;
        if (lsa >= get_end || get->lsa >= end) continue;
        /* Even a failed or partial later GET makes an older mapping ambiguous. */
        uint64_t current = 0;
        if (!get->ready || lsa < get->lsa || end > get_end ||
            !sample(get->ea, get->size, &current, 0) || current != get->stamp ||
            fingerprint(ls + get->lsa, get->size) != get->fingerprint) return 0;
        *key = (EdgeDmaKey){
            .ea = get->ea + (lsa - get->lsa), .base_ea = get->ea,
            .size = get->size, .stamp = get->stamp,
        };
        return 1;
    }
    return 0;
}
#endif
