/* spu_edge_gpu.c (edge-gpu P3, 2026-12-05): see spu_edge_gpu.h. */
#include "spu_edge_gpu.h"
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

spu_egpu_stats g_spu_egpu_stats;

/* A region: the items of one renderer frame, ordered by ea0 directly or through order[].
 * Its gen is the frame it holds, an invalid tag while it is being emptied. Writers (an SPU thread between its alloc and
 * its publish) are counted so the frame that empties a region waits for them. */
#define EGPU_CAP 8192u
_Static_assert(EGPU_CAP <= UINT16_MAX, "registry slot width");
/* With the 128 MiB binding the four live frames share 124 MiB after
 * residency. Keep a floor for consecutive busy frames. */
enum {
    PRESSURE_FRAMES = 4,
    PRESSURE_SPAN = 124u << 20,
    PRESSURE_FLOOR = 28u << 20,
    PRESSURE_PEAK = PRESSURE_SPAN - (PRESSURE_FRAMES-1u)*PRESSURE_FLOOR
};
typedef struct {
    uint64_t window; /* capacity:base, immutable during the frame */
    uint64_t cursor; /* skipped tail:payload, UINT64_MAX after seal */
} egpu_span;
typedef struct {
    uint32_t gen, n, maxneed, lo, hi;
    uint32_t used;     /* ring bytes allocated */
    uint32_t writers;
    uint32_t live;     /* active ranges in the optional cell filter */
    egpu_span span;
    spu_egpu_item it[EGPU_CAP];
    uint16_t order[EGPU_CAP];
    uint32_t shifted;  /* nonzero iff order[] is active. At most CAP*(CAP-1)/2 */
} egpu_region;
#include "spu_edge_live_cells.h"
static egpu_region s_reg[SPU_EGPU_MAX_REGIONS];
static uint32_t s_nreg = 4;
#include "spu_edge_resident.h"
static eg_upload_storage s_upload;
static uint32_t s_region;   /* ring bytes a region */
static int s_pressure;
static struct {
    unsigned long long extra_jobs, extra_bytes, wrap_bytes, short_frames, short_hints, short_rejects;
} s_pressure_stats;
static uint32_t s_demand_peak;  /* renderer owner, retired regions since last report */
static uint32_t s_gen;      /* the renderer's frame */
static uint64_t s_seq;
static int s_ready;
static uint32_t s_any_lo = ~0u, s_any_hi;   /* every intact region's items lie in [lo, hi) (spu_egpu_revoke_range's quick test) */
static void (*s_mat)(const spu_egpu_item*, const uint8_t*, uint8_t*);
static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
static int s_put_batch;
static int s_registry_index;
static uint64_t s_indexed_regions, s_indexed_shifts;
/* Readers only reuse a private copy. Under s_mu, a mutation invalidates
 * every copy before unlock. Frame rotation marks the epoch odd before
 * retiring a region outside s_mu and keeps it odd until bounds are ready. */
static _Atomic int s_read_reuse;
static uint64_t s_read_epoch, s_packed_bounds, s_reused_reads;
static _Thread_local struct {
    uint64_t epoch;
    uint32_t first, end;
    spu_egpu_item item;
} t_read;

static void egpu_invalidate_reads(void)
{
    if (s_read_reuse) __atomic_fetch_add(&s_read_epoch, 2u, __ATOMIC_RELEASE);
}

static void egpu_share_bounds(uint32_t lo, uint32_t hi)
{
    const uint64_t pair = hi ? ((uint64_t)hi << 32) | lo : 0;
    __atomic_store_n(&s_packed_bounds, pair, __ATOMIC_RELEASE);
}
/* One-sided filter. Two guest addresses hashing to the same bucket can
 * only extend its lifetime. Never clear a page when retiring a region.
 * The table lock serializes publishers and frame rotation. Tag with the
 * current frame, since a writer pinned in an older region may finish late. */
enum { PAGE_SHIFT=11, PAGE_BUCKETS=65536, PAGE_MAX_SPAN=128 };
static uint32_t s_page_gen[PAGE_BUCKETS], s_page_wide;
static int s_page_filter;
static uint64_t s_page_find_skips, s_page_revoke_skips;
static void egpu_tag_pages(uint32_t ea, uint32_t bytes)
{
    const uint32_t first=ea>>PAGE_SHIFT;
    const uint32_t last=(ea+bytes-1u)>>PAGE_SHIFT;
    if (!bytes || last<first || last-first>=PAGE_MAX_SPAN) {
        __atomic_store_n(&s_page_wide,s_gen,__ATOMIC_RELEASE);
        return;
    }
    for (uint32_t page=first;page<=last;page++) {
        uint32_t *tag=&s_page_gen[page%PAGE_BUCKETS];
        if (__atomic_load_n(tag,__ATOMIC_RELAXED)!=s_gen)
            __atomic_store_n(tag,s_gen,__ATOMIC_RELEASE);
    }
}
static inline int egpu_tag_live(uint32_t gen,const uint32_t *tag)
{
    const uint32_t age=gen-__atomic_load_n(tag,__ATOMIC_ACQUIRE);
    return age<s_nreg || age>INT32_MAX;
}
/* Inclusive last byte. Unknown coverage always takes the locked path. */
static inline int egpu_gap(uint32_t ea,uint32_t end)
{
    const uint32_t gen=__atomic_load_n(&s_gen,__ATOMIC_ACQUIRE);
    const uint32_t first=ea>>PAGE_SHIFT,last=end>>PAGE_SHIFT;
    if (end<ea || last-first>=PAGE_MAX_SPAN || egpu_tag_live(gen,&s_page_wide)) return 0;
    for (uint32_t page=first;page<=last;page++)
        if (egpu_tag_live(gen,&s_page_gen[page%PAGE_BUCKETS])) return 0;
    return gen==__atomic_load_n(&s_gen,__ATOMIC_ACQUIRE);
}
static struct {
    uint64_t combined, separate, copies_saved, samples, wait_ns, hold_ns, hits;
} s_put_stats;

int spu_egpu_put_batch(void) { return __atomic_load_n(&s_put_batch, __ATOMIC_ACQUIRE); }
void spu_egpu_upload_stats(unsigned pieces, unsigned copies)
{
    __atomic_fetch_add(&s_put_stats.copies_saved, pieces - copies, __ATOMIC_RELAXED);
}
static uint64_t egpu_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
static _Thread_local unsigned s_put_calls;
enum { PUT_SAMPLE_PERIOD = 128 };
static uint64_t egpu_put_start(void)
{
    return ++s_put_calls % PUT_SAMPLE_PERIOD == 0 ? egpu_ns() : 0;
}
static void egpu_put_sample(uint64_t start, uint64_t locked, unsigned long long hits)
{
    const uint64_t end = egpu_ns();
    if (locked < start || end < locked) return;
    __atomic_fetch_add(&s_put_stats.samples, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_put_stats.wait_ns, locked - start, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_put_stats.hold_ns, end - locked, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_put_stats.hits, !!hits, __ATOMIC_RELAXED);
}

int spu_egpu_ready(void) { return __atomic_load_n(&s_ready, __ATOMIC_ACQUIRE); }
uint8_t* spu_egpu_ring(void) { return s_upload.ring; }
int spu_egpu_resident_enabled(void) { return spu_egpu_ready() && s_upload.cache!=NULL; }
uint32_t spu_egpu_gen(void) { return __atomic_load_n(&s_gen, __ATOMIC_ACQUIRE); }
int spu_egpu_gpu_ok(const spu_egpu_item* it) { return spu_egpu_gen() - it->gen <= s_nreg - 2u; }

void spu_egpu_set_ring(uint8_t* ring, uint32_t bytes)
{
    const char* cells = getenv("PS3_EDGE_LIVE_CELLS");
    const int enable_cells = cells && !strcmp(cells,"1");
    s_live_cells = 0;
    const char* reuse = getenv("PS3_EDGE_READ_REUSE");
    s_read_reuse = 0;
    __atomic_fetch_add(&s_read_epoch, 2u, __ATOMIC_RELEASE);
    const char* batch = getenv("PS3_EDGE_PUT_BATCH");
    const char* pages = getenv("PS3_EDGE_PAGE_FILTER");
    __atomic_store_n(&s_page_filter,ring && pages && !strcmp(pages,"1"),__ATOMIC_RELEASE);
    __atomic_store_n(&s_put_batch, ring && batch && !strcmp(batch, "1"), __ATOMIC_RELEASE);
    const char* e = getenv("PS3RECOMP_EDGE_GPUSKIN");
    __atomic_store_n(&s_ready, 0, __ATOMIC_RELEASE);
    /* vk_eg_shutdown keeps the mapping alive for outstanding workers. Its
     * comparison storage and ring pointer must live equally long. */
    if (!ring || !e || e[0] != '1') return;
    const char* index = getenv("PS3_EDGE_REGISTRY_INDEX");
    s_registry_index = index && !strcmp(index, "1");
    if (s_registry_index)
        fprintf(stderr, "[edge-registry] PS3_EDGE_REGISTRY_INDEX=1 slot_bytes=%zu table_bytes=%zu\n",
                sizeof s_reg[0].order[0], sizeof s_reg[0].order * SPU_EGPU_MAX_REGIONS);
    const char* r = getenv("PS3RECOMP_EDGE_GPUSKIN_REGIONS");
    s_nreg = r ? (uint32_t)atoi(r) : 4u;
    if (s_nreg < 3u) s_nreg = 3u;
    if (s_nreg > SPU_EGPU_MAX_REGIONS) s_nreg = SPU_EGPU_MAX_REGIONS;
    s_demand_peak = 0;
    eg_mesh_reset(&s_upload,ring,bytes);
    s_region = ((s_upload.cache ? s_upload.cache->start : bytes) / s_nreg) & ~15u;
    const char *pressure = getenv("PS3_EDGE_PRESSURE");
    s_pressure = pressure && !strcmp(pressure,"1") && s_nreg == PRESSURE_FRAMES &&
                 bytes == MESH_MIN_RING && s_upload.cache && s_upload.cache->start == PRESSURE_SPAN;
    memset(&s_pressure_stats,0,sizeof s_pressure_stats);
    if (s_pressure)
        fprintf(stderr,"[edge-pressure] enabled pool=%u floor=%u peak=%u\n",
                PRESSURE_SPAN,PRESSURE_FLOOR,PRESSURE_PEAK);
    if (enable_cells) {
        memset(s_cell_words, 0, sizeof s_cell_words);
        s_cell_wide = 0;
        fprintf(stderr, "[edge-cells] enabled cell_bytes=%u table_bytes=%zu\n",
                1u << CELL_SHIFT, sizeof s_cell_words);
    }
    if (reuse && !strcmp(reuse, "1")) {
        __atomic_store_n(&s_any_lo, ~0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_any_hi, 0u, __ATOMIC_RELEASE);
        egpu_share_bounds(0,0);
        s_read_reuse = 1;
    }
    for (uint32_t i = 0; i < SPU_EGPU_MAX_REGIONS; i++) {
        s_reg[i].gen = i == s_gen % s_nreg ? s_gen : ~0u;
        s_reg[i].span.window = (uint64_t)PRESSURE_PEAK << 32;
        s_reg[i].span.cursor = i == s_gen % s_nreg ? 0 : UINT64_MAX;
        s_reg[i].live = 0;
        s_reg[i].shifted = 0;
        s_reg[i].n = s_reg[i].maxneed = s_reg[i].lo = s_reg[i].hi = s_reg[i].used = 0;
    }
    s_live_cells = enable_cells;
    __atomic_store_n(&s_ready, 1, __ATOMIC_RELEASE);
    fprintf(stderr, "[edge-gpu] ring ready: %u MB in %u regions (the GPU takes an item for %u frames, the CPU for %u)\n",
            bytes >> 20, s_nreg, s_nreg - 2u, s_nreg - 1u);
}

/* Retiring the oldest region frees the head of the FIFO. Seal reservations
 * into the previous tail with one exchange. A worker that already reserved
 * its bytes can keep writing under its pin, even after this generation
 * changes. No later CAS can extend that sealed interval. */
static void egpu_advance_span(egpu_region *next, uint32_t g)
{
    egpu_region *prev=&s_reg[(g-1u)%PRESSURE_FRAMES];
    const uint64_t cursor=__atomic_exchange_n(&prev->span.cursor,UINT64_MAX,__ATOMIC_ACQ_REL);
    const uint32_t used=(uint32_t)cursor+(uint32_t)(cursor>>32);
    __atomic_store_n(&prev->used,used,__ATOMIC_RELAXED);
    uint32_t base=(uint32_t)__atomic_load_n(&prev->span.window,__ATOMIC_RELAXED)+used;
    if (base>=PRESSURE_SPAN) base-=PRESSURE_SPAN;

    /* Each prefix of the newest live spans must leave enough room for
     * the remaining turns, even if they all reach the floor. */
    uint32_t capacity=PRESSURE_PEAK, free_space=PRESSURE_SPAN;
    for (unsigned age=1;age<PRESSURE_FRAMES;age++) {
        free_space-=__atomic_load_n(&s_reg[(g-age)%PRESSURE_FRAMES].used,__ATOMIC_RELAXED);
        const uint32_t available=free_space-(PRESSURE_FRAMES-1u-age)*PRESSURE_FLOOR;
        if (capacity>available) capacity=available;
    }
    if (capacity<s_region) __atomic_fetch_add(&s_pressure_stats.short_frames,1,__ATOMIC_RELAXED);
    __atomic_store_n(&next->span.window,((uint64_t)capacity<<32)|base,__ATOMIC_RELAXED);
    __atomic_store_n(&next->span.cursor,0,__ATOMIC_RELEASE);
}

/* Charge the tail exactly once when an item crosses the physical end.
 * The header and all inputs must remain contiguous for CPU reconstruction. */
static uint64_t egpu_plan_span(uint64_t window, uint64_t cursor, uint32_t bytes, uint32_t *at)
{
    if (cursor==UINT64_MAX || !bytes || bytes>PRESSURE_PEAK) return UINT64_MAX;
    const uint32_t size=(bytes+15u)&~15u, payload=(uint32_t)cursor;
    uint32_t padding=(uint32_t)(cursor>>32);
    uint32_t offset=(uint32_t)window+payload+padding;
    if (offset>=PRESSURE_SPAN) offset-=PRESSURE_SPAN;
    if (size>PRESSURE_SPAN-offset) {
        padding+=PRESSURE_SPAN-offset;
        offset=0;
    }
    if (payload+padding+size>(window>>32)) return UINT64_MAX;
    *at=offset;
    return ((uint64_t)padding<<32)|(payload+size);
}

static int egpu_reserve_span(egpu_span *span,uint32_t bytes,uint32_t *at,int hint)
{
    uint64_t cursor=__atomic_load_n(&span->cursor,__ATOMIC_ACQUIRE);
    const uint64_t window=__atomic_load_n(&span->window,__ATOMIC_RELAXED);
    for (;;) {
        const uint64_t plan=egpu_plan_span(window,cursor,bytes,at);
        if (plan==UINT64_MAX) {
            if (bytes && bytes<=s_region && (uint32_t)cursor<=s_region-bytes)
                __atomic_fetch_add(hint ? &s_pressure_stats.short_hints : &s_pressure_stats.short_rejects,
                                   1,__ATOMIC_RELAXED);
            return 0;
        }
        if (hint) return 1;
        if (__atomic_compare_exchange_n(&span->cursor,&cursor,plan,1,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {
            if ((plan>>32)!=(cursor>>32))
                __atomic_fetch_add(&s_pressure_stats.wrap_bytes,plan>>32,__ATOMIC_RELAXED);
            if ((uint32_t)plan>s_region) {
                uint32_t lower=(uint32_t)cursor>s_region ? (uint32_t)cursor : s_region;
                __atomic_fetch_add(&s_pressure_stats.extra_jobs,1,__ATOMIC_RELAXED);
                __atomic_fetch_add(&s_pressure_stats.extra_bytes,(uint32_t)plan-lower,__ATOMIC_RELAXED);
            }
            return 1;
        }
    }
}

int spu_egpu_room(uint32_t bytes)
{
    if (!spu_egpu_ready()) return 0;
    egpu_region* R = &s_reg[spu_egpu_gen() % s_nreg];
    if (s_pressure) {
        uint32_t at;
        return egpu_reserve_span(&R->span,bytes,&at,1);
    }
    /* Both the region and its cursor are aligned. If the bytes fit so does
     * their rounded size. The reservation still has to win against writers. */
    return bytes && bytes <= s_region &&
           __atomic_load_n(&R->used, __ATOMIC_RELAXED) <= s_region - bytes;
}

uint8_t* spu_egpu_alloc(uint32_t bytes, uint32_t* word_off, uint32_t* gen)
{
    if (!spu_egpu_ready()) return NULL;
    const uint32_t g = spu_egpu_gen(), r = g % s_nreg;
    egpu_region* R = &s_reg[r];
    __atomic_fetch_add(&R->writers, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&R->gen, __ATOMIC_SEQ_CST) != g) {   /* being emptied (this thread was held up for frames) */
        __atomic_fetch_sub(&R->writers, 1u, __ATOMIC_RELEASE);
        SPU_EGPU_ADD(no_room, 1);
        return NULL;
    }
    if (s_pressure) {
        uint32_t at;
        if (!egpu_reserve_span(&R->span,bytes,&at,0)) {
            __atomic_fetch_sub(&R->writers,1u,__ATOMIC_RELEASE);
            SPU_EGPU_ADD(no_room,1);
            return NULL;
        }
        *word_off=at>>2;
        *gen=g;
        return s_upload.ring+at;
    }
    uint32_t off = __atomic_load_n(&R->used, __ATOMIC_RELAXED);
    do {
        if (!bytes || bytes > s_region || off > s_region - bytes) {
            __atomic_fetch_sub(&R->writers, 1u, __ATOMIC_RELEASE);
            SPU_EGPU_ADD(no_room, 1);
            return NULL;
        }
        /* Commit only successful reservations. Publication still owns the
         * visibility of the payload, and the writer pin prevents an ABA. */
    } while (!__atomic_compare_exchange_n(&R->used, &off, (off + bytes + 15u) & ~15u,
                                           1, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    const uint32_t at = r * s_region + off;
    *word_off = at >> 2;
    *gen = g;
    return s_upload.ring + at;
}

#include "spu_edge_upload.inc"

void spu_egpu_stamp(uint64_t seq, uint8_t out[16])
{
    const uint32_t m = 0x55504745u, nm = ~m;   /* 'EGPU' */
    memcpy(out, &m, 4);
    memcpy(out + 4, &seq, 8);
    memcpy(out + 12, &nm, 4);
}

static unsigned long long egpu_overwrite_locked(uint32_t lo, uint32_t hi, uint64_t keep, int publisher);

/* s_mu protects every ordered access. Retirement walks all physical slots
 * once, so it needs no indirection and never consults a retired index. */
static inline unsigned egpu_slot(const egpu_region* R, unsigned rank)
{
    return R->shifted ? R->order[rank] : rank;
}

/* Last start at or before ea. Inserting after it preserves duplicate order,
 * including tombstones, which also bound the read-reuse interval. */
static int egpu_search(const egpu_region* R, uint32_t ea)
{
    int lo = 0, hi = (int)R->n - 1, at = -1;
    while (lo <= hi) {
        const int m = (lo + hi) >> 1;
        if (R->it[egpu_slot(R,m)].ea0 <= ea) { at = m; lo = m + 1; } else hi = m - 1;
    }
    return at;
}

static void egpu_insert(egpu_region* R, const spu_egpu_item* it)
{
    /* A mostly ascending frame keeps the original layout. On the first
     * displacement of at least 1 KiB, switch once to moving 16-bit slots.
     * The sorted prefix makes the initial permutation the identity. */
    enum { MIN_SHIFT = 1024 / sizeof(spu_egpu_item) };
    const uint32_t n = R->n;
    uint32_t i = n;
    if (!R->shifted && !(s_registry_index && n >= MIN_SHIFT && R->it[n-MIN_SHIFT].ea0 > it->ea0)) {
        while (i > 0 && R->it[i - 1].ea0 > it->ea0) { R->it[i] = R->it[i - 1]; i--; }
        R->it[i] = *it;
    } else {
        if (!R->shifted)
            for (uint32_t j = 0; j < n; ++j) R->order[j] = (uint16_t)j;
        if (R->it[R->order[n-1]].ea0 > it->ea0) {
            i = (uint32_t)(egpu_search(R,it->ea0) + 1);
            memmove(&R->order[i+1], &R->order[i], (n-i) * sizeof R->order[0]);
            R->shifted += n-i;
        }
        R->order[i] = (uint16_t)n;
        R->it[n] = *it;
    }
    R->n = n + 1;
}

/* Finish the writer pin once, including a rejected publication. Payload copies
 * precede this section. No guest PUT can run until its invalidation returns. */
static int egpu_commit(spu_egpu_item* it, uint32_t lo, uint32_t hi)
{
    egpu_region* R = &s_reg[it->gen % s_nreg];
    int ok = 0;
    const int combined = hi > lo;
    const uint64_t start = combined ? egpu_put_start() : 0;
    pthread_mutex_lock(&s_mu);
    const uint64_t locked = start ? egpu_ns() : 0;
    const int cells = s_live_cells;
    if (cells) egpu_cell_write_step();
    unsigned long long hits = 0;
    if (combined) {
        if (cells && egpu_cells_clear(lo,hi))
            __atomic_fetch_add(&s_cell_combined_skips, 1, __ATOMIC_RELAXED);
        else hits = egpu_overwrite_locked(lo,hi,0,1);
    }
    if (__atomic_load_n(&R->gen, __ATOMIC_SEQ_CST) == it->gen && R->n < EGPU_CAP) {
        if (__atomic_load_n(&s_page_filter,__ATOMIC_ACQUIRE)) egpu_tag_pages(it->ea0,it->need);
        it->seq = ++s_seq;
        egpu_insert(R,it);
        if (cells && it->need) {
            egpu_cell_change(it, 1);
            ++R->live;
        }
        if (it->need > R->maxneed) R->maxneed = it->need;
        const uint32_t end = it->ea0 + it->need;
        if (!R->hi || it->ea0 < R->lo) R->lo = it->ea0;
        if (end > R->hi) R->hi = end;
        if (it->ea0 < s_any_lo || end > s_any_hi) {
            if (it->ea0 < s_any_lo) __atomic_store_n(&s_any_lo, it->ea0, __ATOMIC_RELEASE);
            if (end > s_any_hi) __atomic_store_n(&s_any_hi, end, __ATOMIC_RELEASE);
            if (s_read_reuse) egpu_share_bounds(s_any_lo,s_any_hi);
        }
        ok = 1;
    }
    if (ok || hits) egpu_invalidate_reads();
    if (cells) egpu_cell_write_step();
    pthread_mutex_unlock(&s_mu);
    if (start) egpu_put_sample(start,locked,hits);
    if (combined) __atomic_fetch_add(&s_put_stats.combined, 1, __ATOMIC_RELAXED);
    if (hits) SPU_EGPU_ADD(overwritten, hits);
    __atomic_fetch_sub(&R->writers, 1u, __ATOMIC_RELEASE);
    if (ok) SPU_EGPU_ADD(published, 1);
    else SPU_EGPU_ADD(table_full, 1);
    return ok;
}

int spu_egpu_publish(spu_egpu_item* it) { return egpu_commit(it,0,0); }
int spu_egpu_publish_put(spu_egpu_item* it, uint32_t lo, uint32_t hi)
{
    return egpu_commit(it,lo,hi);
}

/* the region of the frame d back, while intact (d < R; s_mu held) */
static egpu_region* egpu_region_back(uint32_t cur, uint32_t d)
{
    /* With four pressure frames the generation wraps exactly on a
     * region boundary. A matching nonempty record from before wrap
     * remains live. The empty initial slots are rejected below. */
    if (d > cur && !s_pressure) return NULL;
    const uint32_t g = cur - d;
    egpu_region* R = &s_reg[g % s_nreg];
    return __atomic_load_n(&R->gen, __ATOMIC_ACQUIRE) == g && R->n ? R : NULL;
}

void spu_egpu_revoke(uint32_t ea0, uint64_t seq)
{
    pthread_mutex_lock(&s_mu);
    const int cells = s_live_cells;
    const uint32_t cur = s_gen;
    int done = 0;
    for (uint32_t d = 0; d < s_nreg && !done; d++) {
        egpu_region* R = egpu_region_back(cur, d);
        if (!R) continue;
        for (int j = egpu_search(R, ea0); j >= 0; j--) {
            spu_egpu_item* c = &R->it[egpu_slot(R,j)];
            if (c->ea0 != ea0) break;
            if (c->seq == seq) {
                if (cells) egpu_cell_write_step();
                egpu_cell_kill(R,c,cells);
                done = 1;
                break;
            }
        }
    }
    if (done) egpu_invalidate_reads();
    if (done && cells) egpu_cell_write_step();
    pthread_mutex_unlock(&s_mu);
    SPU_EGPU_ADD(revoked, 1);
}

static unsigned long long egpu_overwrite_locked(uint32_t lo, uint32_t hi, uint64_t keep, int publisher)
{
    unsigned long long n = 0;
    const int cells = s_live_cells;
    const uint32_t cur = s_gen;
    for (uint32_t d = 0; d < s_nreg; d++) {
        egpu_region* R = egpu_region_back(cur, d);
        if (!R || hi <= R->lo || lo >= R->hi || (cells && !R->live)) continue;
        for (int j = egpu_search(R, hi - 1u); j >= 0; j--) {
            spu_egpu_item* c = &R->it[egpu_slot(R,j)];
            if (c->ea0 + R->maxneed <= lo) break;
            if (c->need && c->ea0 + c->need > lo && c->seq != keep) {
                if (cells && !publisher && !n) egpu_cell_write_step();
                egpu_cell_kill(R,c,cells);
                n++;
            }
        }
    }
    if (!publisher && n) {
        egpu_invalidate_reads();
        if (cells) egpu_cell_write_step();
    }
    return n;
}

void spu_egpu_revoke_range(uint32_t lo, uint32_t hi, uint64_t keep)
{
    if (hi <= lo || hi <= __atomic_load_n(&s_any_lo, __ATOMIC_ACQUIRE) || lo >= __atomic_load_n(&s_any_hi, __ATOMIC_ACQUIRE))
        return;
    if (__atomic_load_n(&s_page_filter,__ATOMIC_ACQUIRE) && egpu_gap(lo,hi-1u)) {
        __atomic_fetch_add(&s_page_revoke_skips,1,__ATOMIC_RELAXED);
        return;
    }
    if (s_live_cells && egpu_cell_gap(lo,hi)) {
        __atomic_fetch_add(&s_cell_skips, 1, __ATOMIC_RELAXED);
        return;
    }
    const int trace = spu_egpu_put_batch();
    const uint64_t start = trace ? egpu_put_start() : 0;
    pthread_mutex_lock(&s_mu);
    const uint64_t locked = start ? egpu_ns() : 0;
    const unsigned long long n = egpu_overwrite_locked(lo,hi,keep,0);
    pthread_mutex_unlock(&s_mu);
    if (start) egpu_put_sample(start,locked,n);
    if (trace) __atomic_fetch_add(&s_put_stats.separate, 1, __ATOMIC_RELAXED);
    if (n) SPU_EGPU_ADD(overwritten, n);
}

int spu_egpu_find(uint32_t ea, spu_egpu_item* out)
{
    SPU_EGPU_ADD(finds, 1);
    const int reuse = s_read_reuse;
    if (reuse && ea >= t_read.first && ea < t_read.end &&
        t_read.epoch == __atomic_load_n(&s_read_epoch, __ATOMIC_ACQUIRE)) {
        *out = t_read.item;
        __atomic_fetch_add(&s_reused_reads,1,__ATOMIC_RELAXED);
        SPU_EGPU_ADD(found, 1);
        return 1;
    }
    if (__atomic_load_n(&s_page_filter,__ATOMIC_ACQUIRE) && egpu_gap(ea,ea)) {
        __atomic_fetch_add(&s_page_find_skips,1,__ATOMIC_RELAXED);
        return 0;
    }
    int found = 0;
    pthread_mutex_lock(&s_mu);
    const uint64_t epoch = reuse ? __atomic_load_n(&s_read_epoch, __ATOMIC_ACQUIRE) : 1;
    uint32_t limit = UINT32_MAX;
    const uint32_t cur = s_gen;
    for (uint32_t d = 0; d < s_nreg && !found; d++) {
        const egpu_region* R = egpu_region_back(cur, d);
        if (!R || ea >= R->hi) continue;
        if (ea < R->lo) {
            if (reuse && R->lo < limit) limit = R->lo;
            continue;
        }
        /* Any interval starting at or before ea that lost here cannot
         * overtake the winner before it ends. A later start can, even
         * in a newer region which contained no match at ea. */
        const int last = egpu_search(R, ea);
        const uint32_t next = (uint32_t)(last + 1);
        if (reuse && next < R->n) {
            const uint32_t start = R->it[egpu_slot(R,next)].ea0;
            if (start < limit) limit = start;
        }
        uint64_t best = 0;
        for (int j = last; j >= 0; j--) {
            const spu_egpu_item* c = &R->it[egpu_slot(R,j)];
            if (c->ea0 + R->maxneed <= ea) break;
            if (ea - c->ea0 < c->need && c->seq > best) { best = c->seq; *out = *c; found = 1; }
        }
    }
    pthread_mutex_unlock(&s_mu);
    if (found && !(epoch & 1u)) {
        const uint32_t end = out->ea0 + out->need;
        t_read.item = *out;
        t_read.epoch = epoch;
        t_read.first = ea;
        t_read.end = end < limit ? end : limit;
    }
    if (found) SPU_EGPU_ADD(found, 1);
    return found;
}

/* Unfiltered lookup, also used as the reference for page-filter tests. */
int spu_egpu_peek(uint32_t ea, spu_egpu_item* out)
{
    int found = 0;
    pthread_mutex_lock(&s_mu);
    const uint32_t cur = s_gen;
    for (uint32_t d = 0; d < s_nreg && !found; d++) {
        const egpu_region* R = egpu_region_back(cur, d);
        if (!R || ea < R->lo || ea >= R->hi) continue;
        uint64_t best = 0;
        for (int j = egpu_search(R, ea); j >= 0; j--) {
            const spu_egpu_item* c = &R->it[egpu_slot(R,j)];
            if (c->ea0 + R->maxneed <= ea) break;
            if (ea - c->ea0 < c->need && c->seq > best) { best = c->seq; *out = *c; found = 1; }
        }
    }
    pthread_mutex_unlock(&s_mu);
    return found;
}

void spu_egpu_bounds(uint32_t* lo, uint32_t* hi)
{
    if (s_read_reuse && !(__atomic_load_n(&s_read_epoch,__ATOMIC_ACQUIRE) & 1u)) {
        const uint64_t pair = __atomic_load_n(&s_packed_bounds,__ATOMIC_ACQUIRE);
        *lo = (uint32_t)pair;
        *hi = (uint32_t)(pair >> 32);
        return;
    }
    uint32_t l = 0, z = 0;
    pthread_mutex_lock(&s_mu);
    const uint32_t cur = s_gen;
    for (uint32_t d = 0; d < s_nreg; d++) {
        const egpu_region* R = egpu_region_back(cur, d);
        if (!R || !R->hi) continue;
        if (!z || R->lo < l) l = R->lo;
        if (R->hi > z) z = R->hi;
    }
    pthread_mutex_unlock(&s_mu);
    *lo = l; *hi = z;
}

int spu_egpu_stamp_ok(const spu_egpu_item* it, const uint8_t* host_ea0)
{
    uint8_t s[16];
    spu_egpu_stamp(it->seq, s);
    const int ok = !memcmp(s, host_ea0, 16);
    if (!ok) SPU_EGPU_ADD(stale_stamp, 1);
    return ok;
}

void spu_egpu_set_materializer(void (*fn)(const spu_egpu_item*, const uint8_t*, uint8_t*)) { s_mat = fn; }

int spu_egpu_materialize(const spu_egpu_item* it, uint8_t* host_ea0)
{
    if (!s_mat || !s_upload.ring) return 0;
    s_mat(it, s_upload.ring, host_ea0);
    spu_egpu_revoke(it->ea0, it->seq);
    SPU_EGPU_ADD(materialized, 1);
    return 1;
}

void spu_egpu_frame(void)
{
    if (!s_upload.ring) return;
    const uint32_t g = s_gen + 1u;
    egpu_region* R = &s_reg[g % s_nreg];
    /* the region frame g takes over held frame g - R's items: none may be taken any more, and the GPU work of the frames that
     * could (g - 2 at the latest) has completed (the caller waited for it). An SPU thread still writing into it (held up since
     * frame g - R) is waited for: it finds the region closed at its publish. */
    if (s_read_reuse) __atomic_fetch_add(&s_read_epoch,1u,__ATOMIC_ACQ_REL);
    /* A sealed pressure region must never accept a late publisher, even
     * when its old stamp is UINT32_MAX. g-1 belongs to another slot. */
    __atomic_store_n(&R->gen, s_pressure ? g-1u : ~0u, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&R->writers, __ATOMIC_SEQ_CST)) sched_yield();
    pthread_mutex_lock(&s_mu);
    /* Writers have drained. The peak now counts only reserved bytes. */
    const uint32_t demand = __atomic_load_n(&R->used, __ATOMIC_RELAXED);
    if (demand > s_demand_peak) s_demand_peak = demand;
    const int retire_cells = s_live_cells && R->live;
    if (retire_cells) {
        egpu_cell_write_step();
        egpu_cell_retire(R);
    }
    if (R->shifted) {
        __atomic_fetch_add(&s_indexed_regions,1,__ATOMIC_RELAXED);
        __atomic_fetch_add(&s_indexed_shifts,R->shifted,__ATOMIC_RELAXED);
        R->shifted = 0;
    }
    R->n = R->maxneed = R->lo = R->hi = 0;
    if (s_pressure) egpu_advance_span(R,g);
    __atomic_store_n(&R->used, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&R->gen, g, __ATOMIC_SEQ_CST);
    __atomic_store_n(&s_gen, g, __ATOMIC_RELEASE);
    {   /* the quick test's bounds again, over the regions still intact */
        uint32_t l = ~0u, z = 0;
        for (uint32_t d = 0; d < s_nreg; d++) {
            const egpu_region* Q = egpu_region_back(g, d);
            if (!Q || !Q->hi) continue;
            if (Q->lo < l) l = Q->lo;
            if (Q->hi > z) z = Q->hi;
        }
        __atomic_store_n(&s_any_lo, l, __ATOMIC_RELEASE);
        __atomic_store_n(&s_any_hi, z, __ATOMIC_RELEASE);
        if (s_read_reuse) {
            egpu_share_bounds(l,z);
            __atomic_fetch_add(&s_read_epoch,1u,__ATOMIC_RELEASE);
        }
    }
    if (retire_cells) egpu_cell_write_step();
    pthread_mutex_unlock(&s_mu);
    SPU_EGPU_ADD(frames, 1);
    static uint32_t s_last;
    static int s_log = -1;
    if (s_log < 0) { const char* e = getenv("PS3RECOMP_EDGE_GPUSKIN_LOG"); s_log = e && e[0] == '1'; }
    if (s_log && g - s_last >= 60u) { s_last = g; spu_egpu_report(); s_demand_peak = 0; }
}

void spu_egpu_report(void)
{
    eg_mesh_report(s_upload.cache,spu_egpu_gen());
    if (s_pressure) {
        const uint32_t gen=spu_egpu_gen();
        const uint64_t window=__atomic_load_n(&s_reg[gen%PRESSURE_FRAMES].span.window,__ATOMIC_RELAXED);
#define PRESSURE_STAT(k) __atomic_load_n(&s_pressure_stats.k,__ATOMIC_RELAXED)
        fprintf(stderr,"[edge-pressure] frame=%u extra_jobs=%llu extra_bytes=%llu wrap_bytes=%llu short_frames=%llu short_hints=%llu short_rejects=%llu baseline=%u capacity=%u\n",
                gen,PRESSURE_STAT(extra_jobs),PRESSURE_STAT(extra_bytes),PRESSURE_STAT(wrap_bytes),
                PRESSURE_STAT(short_frames),PRESSURE_STAT(short_hints),PRESSURE_STAT(short_rejects),
                s_region,(uint32_t)(window>>32));
#undef PRESSURE_STAT
    }
    if (s_registry_index)
        fprintf(stderr, "[edge-registry] frame=%u indexed_regions=%llu shifted_slots=%llu\n",
                spu_egpu_gen(), (unsigned long long)__atomic_load_n(&s_indexed_regions,__ATOMIC_RELAXED),
                (unsigned long long)__atomic_load_n(&s_indexed_shifts,__ATOMIC_RELAXED));
    if (s_live_cells) fprintf(stderr,"[edge-cells] frame=%u separate_skipped=%llu combined_skipped=%llu\n",
            spu_egpu_gen(), (unsigned long long)__atomic_load_n(&s_cell_skips,__ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&s_cell_combined_skips,__ATOMIC_RELAXED));
    if (s_read_reuse) fprintf(stderr,"[edge-read] frame=%u reused=%llu\n",spu_egpu_gen(),
            (unsigned long long)__atomic_load_n(&s_reused_reads,__ATOMIC_RELAXED));
    if (__atomic_load_n(&s_page_filter,__ATOMIC_ACQUIRE))
        fprintf(stderr,"[edge-pages] frame=%u find_skipped=%llu revoke_skipped=%llu\n",spu_egpu_gen(),
            (unsigned long long)__atomic_load_n(&s_page_find_skips,__ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&s_page_revoke_skips,__ATOMIC_RELAXED));
#define PUT_STAT(k) (unsigned long long)__atomic_load_n(&s_put_stats.k, __ATOMIC_RELAXED)
    if (spu_egpu_put_batch())
        fprintf(stderr, "[edge-put] frame=%u combined=%llu separate=%llu copies_saved=%llu samples=%llu hits=%llu wait_ns=%llu hold_unlock_ns=%llu\n",
                spu_egpu_gen(), PUT_STAT(combined), PUT_STAT(separate), PUT_STAT(copies_saved),
                PUT_STAT(samples), PUT_STAT(hits), PUT_STAT(wait_ns), PUT_STAT(hold_ns));
#undef PUT_STAT
    const spu_egpu_stats* s = &g_spu_egpu_stats;
#define EG_STAT(field) __atomic_load_n(&s->field, __ATOMIC_RELAXED)
    fprintf(stderr, "[edge-blend] frame=%llu deferred=%llu published=%llu vertices=%llu bytes=%llu early_full=%llu materialized=%llu put_cpu=%llu retired_peak=%u capacity=%u\n",
            EG_STAT(frames), EG_STAT(blend_deferred), EG_STAT(blend_published), EG_STAT(blend_vertices),
            EG_STAT(blend_bytes), EG_STAT(blend_no_room), EG_STAT(blend_materialized),
            EG_STAT(blend_put_cpu), s_demand_peak, s_region);
#undef EG_STAT
    fprintf(stderr, "[edge-gpu] frames %llu: published %llu (no room %llu, not taken in %llu, revoked %llu, overwritten %llu); draws: finds %llu, "
                    "found %llu, stale stamp %llu, too old %llu, lost %llu; slots taken %llu in %llu jobs (frames back 0/1/2/3+: "
                    "%llu/%llu/%llu/%llu); materialized %llu (a slot the GPU cannot fill %llu)\n",
            s->frames, s->published, s->no_room, s->table_full, s->revoked, s->overwritten, s->finds, s->found, s->stale_stamp, s->too_old, s->lost,
            s->taken_slots, s->jobs, s->lag[0], s->lag[1], s->lag[2], s->lag[3], s->materialized, s->unfit);
}
