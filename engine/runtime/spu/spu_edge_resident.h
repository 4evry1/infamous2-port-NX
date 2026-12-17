/* Private to spu_edge_gpu.c. Stream bytes are shared inside the existing
 * storage buffer. The CPU mirror keeps comparisons off uncached GPU memory. */
#pragma once
enum {
    MESH_SETS = 8, MESH_SMALL = 6, MESH_LARGE = 5, MESH_WAYS = MESH_SMALL + MESH_LARGE,
    MESH_SLOT_BYTES = 64u << 10, MESH_HALF = MESH_SLOT_BYTES / 2,
    MESH_SET_BYTES = MESH_SMALL * MESH_HALF + MESH_LARGE * MESH_SLOT_BYTES,
    MESH_BLOCK_BYTES = 8192, MESH_PACKED_WAYS = 24,
    MESH_CAPACITY = MESH_SETS * MESH_SET_BYTES,
    MESH_DENSE_BLOCK = 4096, MESH_DENSE_WAYS = 64, MESH_BUCKETS = 64,
    MESH_DENSE_BYTES = 64 * MESH_DENSE_BLOCK, MESH_DENSE_SETS = MESH_CAPACITY / MESH_DENSE_BYTES,
    MESH_MIN_RING = 128u << 20, MESH_STREAMS = 9, MESH_HEADER_BYTES = SPU_EGPU_HDR_WORDS*4
};

typedef struct {
    uint32_t key, last_gen, stream_mask, count;
    unsigned readers; /* protects the immutable CPU mirror between defer and PUT */
    uint32_t offsets[MESH_STREAMS];
    uint8_t first_block, blocks, bucket;
} eg_mesh;
typedef struct {
    unsigned busy;
    unsigned full_gen, blocked_from;
    uint64_t revision, buckets[MESH_BUCKETS];
    eg_mesh slots[MESH_DENSE_WAYS];
    uint8_t *data;
} eg_mesh_set;

static uint32_t eg_mesh_offset(unsigned i)
{
    return i < MESH_SMALL ? i * MESH_HALF :
           MESH_SMALL * MESH_HALF + (i - MESH_SMALL) * MESH_SLOT_BYTES;
}
typedef struct {
    uint32_t start, packed, dense, set_count, block_bytes, ways;
    unsigned long long borrowed, reused, saved;
    unsigned long long hits, inserts, declines, contention, original_bytes, upload_bytes;
    unsigned long long rechecks_saved, full_skips, comparisons;
    eg_mesh_set sets[MESH_DENSE_SETS];
    _Alignas(16) uint8_t mirror[MESH_CAPACITY];
} eg_mesh_cache;

typedef struct {
    uint8_t *ring;
    eg_mesh_cache *cache;
} eg_upload_storage;
static uint64_t s_mesh_binding;

static void eg_mesh_reset(eg_upload_storage *storage, uint8_t *ring, uint32_t bytes)
{
    /* Called only on a fresh binding with quiescent workers. Closing the
     * process-lifetime buffer only stops new reservations. */
    ++s_mesh_binding;
    free(storage->cache);
    storage->cache = NULL;
    storage->ring = ring;
    const char *enabled = getenv("PS3_EDGE_RESIDENT");
    if (!ring || bytes < MESH_MIN_RING || !enabled || strcmp(enabled,"1")) return;
    storage->cache = calloc(1,sizeof *storage->cache);
    if (!storage->cache) {
        fprintf(stderr,"[edge-resident] unavailable, retaining contiguous uploads\n");
        return;
    }
    storage->cache->start = (bytes - MESH_CAPACITY) & ~15u;
    const char *packed = getenv("PS3_EDGE_PACKED");
    storage->cache->packed = packed && !strcmp(packed,"1");
    eg_mesh_cache *cache = storage->cache;
    const char *dense = getenv("PS3_EDGE_DENSE");
    cache->dense = cache->packed && dense && !strcmp(dense,"1");
    cache->set_count = cache->dense ? MESH_DENSE_SETS : MESH_SETS;
    cache->block_bytes = cache->dense ? MESH_DENSE_BLOCK : MESH_BLOCK_BYTES;
    cache->ways = cache->dense ? MESH_DENSE_WAYS : cache->packed ? MESH_PACKED_WAYS : MESH_WAYS;
    for (unsigned i=0;i<cache->set_count;i++) {
        cache->sets[i].data=cache->mirror+i*(MESH_CAPACITY/cache->set_count);
        cache->sets[i].revision=1;
    }
    if (cache->packed)
        fprintf(stderr,"[edge-packed] enabled block_bytes=%u ways=%u\n",cache->block_bytes,cache->ways);
    if (cache->dense)
        fprintf(stderr,"[edge-dense] enabled sets=%u buckets=%u\n",cache->set_count,MESH_BUCKETS);
    fprintf(stderr,"[edge-resident] enabled gpu_reserved=%u host_bytes=%zu slots=%u\n",
            MESH_CAPACITY,sizeof *storage->cache,cache->ways*cache->set_count);
}

typedef struct {
    unsigned n;
    uint32_t mask, padded, at[MESH_STREAMS], width[MESH_STREAMS], span[MESH_STREAMS];
    unsigned field[MESH_STREAMS];
} eg_mesh_layout;

static const unsigned eg_mesh_fields[MESH_STREAMS] = {7,8,9,10,11,12,17,18,19};

/* Offsets after the palette are relative to the influence array. h[7]
 * alone is byte-addressed. Only multi-influence layouts are admitted.
 * The CPU can read past live vertices, so preserve every per-stream suffix. */
static int eg_mesh_plan(eg_mesh_layout *map, const uint32_t *h, uint32_t palette_end, uint32_t live)
{
    if (!live || live > MESH_SLOT_BYTES/16 || !(h[1]&1) || !h[8] ||
        live > h[2] || live > h[5] || palette_end < MESH_HEADER_BYTES ||
        (palette_end&15u) || palette_end >= h[28] || h[28]-palette_end > MESH_SLOT_BYTES)
        return 0;
    const uint32_t bytes = h[28]-palette_end;
    map->mask = map->n = map->padded = 0;
    uint32_t end = 0;
    for (unsigned i=0;i<MESH_STREAMS;++i) {
        unsigned k = eg_mesh_fields[i];
        if (!h[k]) continue;
        uint32_t offset = k==7 ? 0 : h[k]*4u-h[7];
        uint32_t width = live*(k==7 ? 8u : 16u);
        if ((offset&15u) || offset<end || offset>bytes || width>bytes-offset) return 0;
        uint32_t j=map->n++;
        map->field[j]=k;
        map->at[j]=offset;
        map->width[j]=width;
        map->mask|=1u<<k;
        end=offset+width;
    }
    for (unsigned j=0;j<map->n;++j) {
        uint32_t limit=j+1<map->n ? map->at[j+1] : bytes;
        map->span[j]=limit-map->at[j];
        const unsigned k=map->field[j];
        const uint32_t rows=k<=8 ? h[2] : k<=12 ? h[3] : h[5];
        if (rows>MESH_SLOT_BYTES/8 || map->span[j]!=rows*(k==7 ? 8u : 16u)) return 0;
        map->padded+=map->span[j]-map->width[j];
    }
    return map->n>=2 && map->field[0]==7;
}

/* This sample selects a set only. No stream is reused without comparing
 * every live byte, even when the guest rewrites a mesh in place. */
static uint32_t eg_mesh_key(const uint8_t *positions, uint32_t n, uint32_t mask)
{
    uint32_t a,b,c;
    memcpy(&a,positions,4);
    memcpy(&b,positions+16u*(n/2)+4,4);
    memcpy(&c,positions+16u*(n-1)+8,4);
    uint32_t v = (n*0x9e3779b9u)^a^(b*0x85ebca6bu)^(c*0xc2b2ae35u)^mask;
    v ^= v>>16;
    v *= 0x7feb352du;
    return v^(v>>15);
}

static int eg_mesh_match(const eg_mesh *slot, const uint8_t *data, const eg_mesh_layout *map,
                          const uint8_t *const inputs[20], uint32_t key, uint32_t live)
{
    if (slot->key!=key || slot->count!=live || slot->stream_mask!=map->mask) return 0;
    for (unsigned j=0;j<map->n;++j)
        if (slot->offsets[j]!=map->at[j] ||
            memcmp(data+map->at[j],inputs[map->field[j]],map->width[j])) return 0;
    return 1;
}

static void eg_mesh_report(const eg_mesh_cache *cache, uint32_t gen)
{
    if (!cache) return;
#define MESH_READ(field) __atomic_load_n(&cache->field,__ATOMIC_RELAXED)
    if (cache->dense)
        fprintf(stderr,"[edge-dense] frame=%u rechecks_saved=%llu full_skips=%llu comparisons=%llu\n",
                gen,MESH_READ(rechecks_saved),MESH_READ(full_skips),MESH_READ(comparisons));
    if (MESH_READ(borrowed))
        fprintf(stderr,"[edge-snapshot] frame=%u borrowed=%llu reused=%llu live_bytes=%llu\n",
                gen,MESH_READ(borrowed),MESH_READ(reused),MESH_READ(saved));
    fprintf(stderr,"[edge-resident] frame=%u hits=%llu inserts=%llu declines=%llu busy=%llu original=%llu uploaded=%llu\n",
            gen,MESH_READ(hits),MESH_READ(inserts),MESH_READ(declines),MESH_READ(contention),
            MESH_READ(original_bytes),MESH_READ(upload_bytes));
#undef MESH_READ
}
