/* Image 223, 0xC7B8. Only after the layout and alias checks. Each
 * admitted stage replaces one contiguous span starting at the input.
 * The end pointer is relative to the current job and is never cached. */
#ifndef EDGE_INDEX_REUSE_H
#define EDGE_INDEX_REUSE_H

/* The largest recorded segment needs 19,350 bytes including its scratch
 * results. Keep the whole table under 2 MiB even with four ways per set. */
enum { INDEX_SETS=24, INDEX_WAYS=4, INDEX_BYTES=20*1024 };
typedef struct {
    uint32_t triangles, key_bytes, result_bytes;
    uint8_t bytes[INDEX_BYTES];
} IndexSlot;
typedef struct {
    unsigned busy, victim;
    IndexSlot ways[INDEX_WAYS];
} IndexSet;
typedef struct {
    IndexSet sets[INDEX_SETS];
    int check;
    unsigned long long lookups, hits, checked, bypassed, triangles;
} IndexReuse;
typedef struct {
    IndexSet* set;
    IndexSlot* slot;
    IndexReuse* verify;
    uint32_t triangles;
} IndexClaim;

static inline void index_release(IndexClaim* claim)
{
    __atomic_store_n(&claim->set->busy,0,__ATOMIC_RELEASE);
    claim->set=NULL;
}

/* One try per call. A miss owns its set only through the local decoder.
 * No channel, DMA, host call or waiter is needed to release that set. */
static int index_lookup(IndexReuse* cache, IndexClaim* claim, uint8_t* input,
                        uint32_t triangles, uint32_t key_bytes, uint32_t result_bytes)
{
    *claim=(IndexClaim){0};
    if (!triangles || key_bytes<8 || key_bytes>INDEX_BYTES ||
        !result_bytes || result_bytes>INDEX_BYTES-key_bytes) return 0;
    uint32_t a,b;
    memcpy(&a,input,sizeof a);
    memcpy(&b,input+key_bytes-4,sizeof b);
    uint32_t hash=(triangles*0x9e3779b9u) ^ a ^ (b*0x85ebca6bu);
    hash ^= hash>>16;
    hash *= 0x7feb352du;
    IndexSet* set=&cache->sets[(hash^(hash>>15))%INDEX_SETS];
    if (__atomic_exchange_n(&set->busy,1,__ATOMIC_ACQUIRE)) return 0;
    claim->set=set;
    claim->triangles=triangles;
    for (unsigned i=0;i<INDEX_WAYS;i++) {
        IndexSlot* slot=&set->ways[i];
        if (slot->triangles!=triangles || slot->key_bytes!=key_bytes ||
            slot->result_bytes!=result_bytes || memcmp(input,slot->bytes,key_bytes)) continue;
        if (set->victim==i) set->victim=(i+1u)%INDEX_WAYS;
        __atomic_fetch_add(&cache->hits,1,__ATOMIC_RELAXED);
        __atomic_fetch_add(&cache->triangles,triangles,__ATOMIC_RELAXED);
        if (cache->check) {
            claim->slot=slot;
            claim->verify=cache;
            return 0;
        }
        memcpy(input,slot->bytes+key_bytes,result_bytes);
        index_release(claim);
        return 1;
    }
    IndexSlot* slot=&set->ways[set->victim];
    claim->slot=slot;
    slot->triangles=0;
    slot->key_bytes=key_bytes;
    slot->result_bytes=result_bytes;
    memcpy(slot->bytes,input,key_bytes);
    return 0;
}

static void index_complete(IndexClaim* claim, const uint8_t* result, int complete)
{
    if (!claim->set) return;
    IndexSlot* slot=claim->slot;
    uint8_t* saved=slot->bytes+slot->key_bytes;
    if (claim->verify) {
        if (!complete || memcmp(result,saved,slot->result_bytes)) {
            fprintf(stderr,"[edge-index-reuse] reference mismatch\n");
            abort();
        }
        __atomic_fetch_add(&claim->verify->checked,1,__ATOMIC_RELAXED);
    } else if (complete) {
        memcpy(saved,result,slot->result_bytes);
        slot->triangles=claim->triangles;
        claim->set->victim=(claim->set->victim+1u)%INDEX_WAYS;
    }
    index_release(claim);
}

static inline void index_report(IndexReuse* cache)
{
    const unsigned long long n=__atomic_fetch_add(&cache->lookups,1,__ATOMIC_RELAXED);
    if (!n || (n!=512 && (n & 8191u))) return;
    fprintf(stderr,"[edge-index-reuse] calls=%llu hits=%llu triangles=%llu checked=%llu bypassed=%llu\n",
            n,__atomic_load_n(&cache->hits,__ATOMIC_RELAXED),
            __atomic_load_n(&cache->triangles,__ATOMIC_RELAXED),
            __atomic_load_n(&cache->checked,__ATOMIC_RELAXED),
            __atomic_load_n(&cache->bypassed,__ATOMIC_RELAXED));
}

#endif
