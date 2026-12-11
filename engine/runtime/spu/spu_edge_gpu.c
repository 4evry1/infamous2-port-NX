/* spu_edge_gpu.c (edge-gpu P3, 2026-12-05): see spu_edge_gpu.h. */
#include "spu_edge_gpu.h"
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

spu_egpu_stats g_spu_egpu_stats;

/* A region: the items of one renderer frame, sorted by ea0 (insertion from the end: the SPU jobs publish in nearly rising
 * address order). Its gen is the frame it holds, ~0 while it is being emptied. Writers (an SPU thread between its alloc and
 * its publish) are counted so the frame that empties a region waits for them. */
#define EGPU_CAP 8192u
typedef struct {
    uint32_t gen, n, maxneed, lo, hi;
    uint32_t used;     /* ring bytes allocated */
    uint32_t writers;
    spu_egpu_item it[EGPU_CAP];
} egpu_region;
static egpu_region s_reg[SPU_EGPU_MAX_REGIONS];
static uint32_t s_nreg = 4;
static uint8_t* s_ring;
static uint32_t s_region;   /* ring bytes a region */
static uint32_t s_gen;      /* the renderer's frame */
static uint64_t s_seq;
static int s_ready;
static uint32_t s_any_lo = ~0u, s_any_hi;   /* every intact region's items lie in [lo, hi) (spu_egpu_revoke_range's quick test) */
static void (*s_mat)(const spu_egpu_item*, const uint8_t*, uint8_t*);
static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;

int spu_egpu_ready(void) { return __atomic_load_n(&s_ready, __ATOMIC_ACQUIRE); }
uint8_t* spu_egpu_ring(void) { return s_ring; }
uint32_t spu_egpu_gen(void) { return __atomic_load_n(&s_gen, __ATOMIC_ACQUIRE); }
int spu_egpu_gpu_ok(const spu_egpu_item* it) { return spu_egpu_gen() - it->gen <= s_nreg - 2u; }

void spu_egpu_set_ring(uint8_t* ring, uint32_t bytes)
{
    const char* e = getenv("PS3RECOMP_EDGE_GPUSKIN");
    if (!ring || !e || e[0] != '1') { __atomic_store_n(&s_ready, 0, __ATOMIC_RELEASE); return; }
    const char* r = getenv("PS3RECOMP_EDGE_GPUSKIN_REGIONS");
    s_nreg = r ? (uint32_t)atoi(r) : 4u;
    if (s_nreg < 3u) s_nreg = 3u;
    if (s_nreg > SPU_EGPU_MAX_REGIONS) s_nreg = SPU_EGPU_MAX_REGIONS;
    s_ring = ring;
    s_region = (bytes / s_nreg) & ~15u;
    for (uint32_t i = 0; i < SPU_EGPU_MAX_REGIONS; i++) {
        s_reg[i].gen = i == s_gen % s_nreg ? s_gen : ~0u;
        s_reg[i].n = s_reg[i].maxneed = s_reg[i].lo = s_reg[i].hi = s_reg[i].used = 0;
    }
    __atomic_store_n(&s_ready, 1, __ATOMIC_RELEASE);
    fprintf(stderr, "[edge-gpu] ring ready: %u MB in %u regions (the GPU takes an item for %u frames, the CPU for %u)\n",
            bytes >> 20, s_nreg, s_nreg - 2u, s_nreg - 1u);
}

int spu_egpu_room(uint32_t bytes)
{
    if (!spu_egpu_ready()) return 0;
    const egpu_region* R = &s_reg[spu_egpu_gen() % s_nreg];
    return __atomic_load_n(&R->used, __ATOMIC_RELAXED) + bytes <= s_region;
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
    bytes = (bytes + 15u) & ~15u;
    const uint32_t off = __atomic_fetch_add(&R->used, bytes, __ATOMIC_RELAXED);
    if (off > s_region || bytes > s_region - off) {
        __atomic_fetch_sub(&R->writers, 1u, __ATOMIC_RELEASE);
        SPU_EGPU_ADD(no_room, 1);
        return NULL;
    }
    const uint32_t at = r * s_region + off;
    *word_off = at >> 2;
    *gen = g;
    return s_ring + at;
}

void spu_egpu_stamp(uint64_t seq, uint8_t out[16])
{
    const uint32_t m = 0x55504745u, nm = ~m;   /* 'EGPU' */
    memcpy(out, &m, 4);
    memcpy(out + 4, &seq, 8);
    memcpy(out + 12, &nm, 4);
}

/* (called once after every successful spu_egpu_alloc: it ends the write) */
int spu_egpu_publish(spu_egpu_item* it)
{
    egpu_region* R = &s_reg[it->gen % s_nreg];
    int ok = 0;
    pthread_mutex_lock(&s_mu);
    if (R->gen == it->gen && R->n < EGPU_CAP) {
        it->seq = ++s_seq;
        uint32_t i = R->n;
        while (i > 0 && R->it[i - 1].ea0 > it->ea0) { R->it[i] = R->it[i - 1]; i--; }
        R->it[i] = *it;
        R->n++;
        if (it->need > R->maxneed) R->maxneed = it->need;
        const uint32_t end = it->ea0 + it->need;
        if (!R->hi || it->ea0 < R->lo) R->lo = it->ea0;
        if (end > R->hi) R->hi = end;
        if (it->ea0 < s_any_lo) __atomic_store_n(&s_any_lo, it->ea0, __ATOMIC_RELEASE);
        if (end > s_any_hi) __atomic_store_n(&s_any_hi, end, __ATOMIC_RELEASE);
        ok = 1;
    }
    pthread_mutex_unlock(&s_mu);
    __atomic_fetch_sub(&R->writers, 1u, __ATOMIC_RELEASE);
    if (ok) SPU_EGPU_ADD(published, 1);
    else SPU_EGPU_ADD(table_full, 1);
    return ok;
}

/* the index of the last item with ea0 <= ea, -1 = none (s_mu held) */
static int egpu_search(const egpu_region* R, uint32_t ea)
{
    int lo = 0, hi = (int)R->n - 1, at = -1;
    while (lo <= hi) {
        const int m = (lo + hi) >> 1;
        if (R->it[m].ea0 <= ea) { at = m; lo = m + 1; } else hi = m - 1;
    }
    return at;
}

/* the region of the frame d back, while intact (d < R; s_mu held) */
static egpu_region* egpu_region_back(uint32_t cur, uint32_t d)
{
    if (d > cur) return NULL;
    const uint32_t g = cur - d;
    egpu_region* R = &s_reg[g % s_nreg];
    return R->gen == g && R->n ? R : NULL;
}

void spu_egpu_revoke(uint32_t ea0, uint64_t seq)
{
    pthread_mutex_lock(&s_mu);
    const uint32_t cur = s_gen;
    int done = 0;
    for (uint32_t d = 0; d < s_nreg && !done; d++) {
        egpu_region* R = egpu_region_back(cur, d);
        if (!R) continue;
        for (int j = egpu_search(R, ea0); j >= 0 && R->it[j].ea0 == ea0; j--)
            if (R->it[j].seq == seq) { R->it[j].need = 0; done = 1; break; }
    }
    pthread_mutex_unlock(&s_mu);
    SPU_EGPU_ADD(revoked, 1);
}

void spu_egpu_revoke_range(uint32_t lo, uint32_t hi, uint64_t keep)
{
    if (hi <= lo || hi <= __atomic_load_n(&s_any_lo, __ATOMIC_ACQUIRE) || lo >= __atomic_load_n(&s_any_hi, __ATOMIC_ACQUIRE))
        return;
    unsigned long long n = 0;
    pthread_mutex_lock(&s_mu);
    const uint32_t cur = s_gen;
    for (uint32_t d = 0; d < s_nreg; d++) {
        egpu_region* R = egpu_region_back(cur, d);
        if (!R || hi <= R->lo || lo >= R->hi) continue;
        for (int j = egpu_search(R, hi - 1u); j >= 0 && R->it[j].ea0 + R->maxneed > lo; j--) {
            spu_egpu_item* c = &R->it[j];
            if (c->need && c->ea0 + c->need > lo && c->seq != keep) { c->need = 0; n++; }
        }
    }
    pthread_mutex_unlock(&s_mu);
    if (n) SPU_EGPU_ADD(overwritten, n);
}

int spu_egpu_find(uint32_t ea, spu_egpu_item* out)
{
    SPU_EGPU_ADD(finds, 1);
    int found = 0;
    pthread_mutex_lock(&s_mu);
    const uint32_t cur = s_gen;
    for (uint32_t d = 0; d < s_nreg && !found; d++) {
        const egpu_region* R = egpu_region_back(cur, d);
        if (!R || ea < R->lo || ea >= R->hi) continue;
        uint64_t best = 0;
        for (int j = egpu_search(R, ea); j >= 0 && R->it[j].ea0 + R->maxneed > ea; j--) {
            const spu_egpu_item* c = &R->it[j];
            if (ea - c->ea0 < c->need && c->seq > best) { best = c->seq; *out = *c; found = 1; }
        }
    }
    pthread_mutex_unlock(&s_mu);
    if (found) SPU_EGPU_ADD(found, 1);
    return found;
}

/* a copy of spu_egpu_find without the counters: spu_egpu_find keeps the control flow its PGO record was taken from */
int spu_egpu_peek(uint32_t ea, spu_egpu_item* out)
{
    int found = 0;
    pthread_mutex_lock(&s_mu);
    const uint32_t cur = s_gen;
    for (uint32_t d = 0; d < s_nreg && !found; d++) {
        const egpu_region* R = egpu_region_back(cur, d);
        if (!R || ea < R->lo || ea >= R->hi) continue;
        uint64_t best = 0;
        for (int j = egpu_search(R, ea); j >= 0 && R->it[j].ea0 + R->maxneed > ea; j--) {
            const spu_egpu_item* c = &R->it[j];
            if (ea - c->ea0 < c->need && c->seq > best) { best = c->seq; *out = *c; found = 1; }
        }
    }
    pthread_mutex_unlock(&s_mu);
    return found;
}

void spu_egpu_bounds(uint32_t* lo, uint32_t* hi)
{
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
    if (!s_mat || !s_ring) return 0;
    s_mat(it, s_ring, host_ea0);
    spu_egpu_revoke(it->ea0, it->seq);
    SPU_EGPU_ADD(materialized, 1);
    return 1;
}

void spu_egpu_frame(void)
{
    if (!s_ring) return;
    const uint32_t g = s_gen + 1u;
    egpu_region* R = &s_reg[g % s_nreg];
    /* the region frame g takes over held frame g - R's items: none may be taken any more, and the GPU work of the frames that
     * could (g - 2 at the latest) has completed (the caller waited for it). An SPU thread still writing into it (held up since
     * frame g - R) is waited for: it finds the region closed at its publish. */
    __atomic_store_n(&R->gen, ~0u, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&R->writers, __ATOMIC_SEQ_CST)) sched_yield();
    pthread_mutex_lock(&s_mu);
    R->n = R->maxneed = R->lo = R->hi = 0;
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
    }
    pthread_mutex_unlock(&s_mu);
    SPU_EGPU_ADD(frames, 1);
    static uint32_t s_last;
    static int s_log = -1;
    if (s_log < 0) { const char* e = getenv("PS3RECOMP_EDGE_GPUSKIN_LOG"); s_log = e && e[0] == '1'; }
    if (s_log && g - s_last >= 300u) { s_last = g; spu_egpu_report(); }
}

void spu_egpu_report(void)
{
    const spu_egpu_stats* s = &g_spu_egpu_stats;
    fprintf(stderr, "[edge-gpu] frames %llu: published %llu (no room %llu, not taken in %llu, revoked %llu, overwritten %llu); draws: finds %llu, "
                    "found %llu, stale stamp %llu, too old %llu, lost %llu; slots taken %llu in %llu jobs (frames back 0/1/2/3+: "
                    "%llu/%llu/%llu/%llu); materialized %llu (a slot the GPU cannot fill %llu)\n",
            s->frames, s->published, s->no_room, s->table_full, s->revoked, s->overwritten, s->finds, s->found, s->stale_stamp, s->too_old, s->lost,
            s->taken_slots, s->jobs, s->lag[0], s->lag[1], s->lag[2], s->lag[3], s->materialized, s->unfit);
}
