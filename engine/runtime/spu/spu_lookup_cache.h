/* PS3_SPU_LOOKUP_CACHE: a per-thread cache in front of spu_lookup (spu_channels.c).
 *
 * spu_lookup(addr, image_id) answers "which lifted function did this image register at this local-store address"
 * from a hash index over the whole registry: 131,072 buckets of 4 bytes (512 KB), a registry of 24-byte entries
 * (up to 262,144 of them, several MB) and a chain-link array, all read at random. Console run 132 has it at 0.92% of
 * the busy samples of the five SPU worker threads, and 76% of those samples sit on exactly two loads: the bucket
 * head (35%) and the first registry entry (41%): data cache misses, not instructions. It is called by the
 * indirect-branch resolver whenever the inline branch cache misses (65% of the samples), by the drain loop (21%)
 * and by a few rarer callers, with a small set of distinct (addr, image) pairs per thread.
 *
 * The answer is a pure function of the registry and of which images are marked relocatable, and everything that
 * changes either (spu_register_function, spu_replace_function, spu_overlay_register_region_reloc) bumps
 * g_spu_reg_gen with a release add after its writes. So each thread keeps its recent answers (positive and negative:
 * "no function here" costs a full chain walk, the dearest case) in a small direct-mapped table tagged with the
 * generation it was filled under, and throws the whole table away when it sees a different generation. An entry is
 * only ever filled by the walk, under a generation read with acquire BEFORE the walk (so a registry write that
 * produced that generation is visible to the walk, and a later write bumps the generation and flushes). A cache hit
 * returns exactly what the walk returned for the same (addr, image_id) in the same registry state.
 *
 * One thing differs, and only in the log: the walk reports a cross-image dispatch (spu_report_cross_image) each time
 * it serves another image's function; it deduplicates by (addr, wanted, served) up to 64 distinct combinations and
 * prints every further one. With the cache that report is made when the entry is filled, not at every hit.
 *
 * Modes (PS3_SPU_LOOKUP_CACHE, read once): 0 = off, spu_lookup is the walk as before; 1 = on (default); 2 = check:
 * every lookup runs the walk as well and the two answers are compared (a difference is counted, the first eight are
 * printed, the walk's answer is returned, totals at exit); 3 = on, with a line every 10 s of the hits and misses.
 * A first-use line tells which mode a run has. Mode 1's hit path is a plain inline sequence (one thread-local pointer that
 * is NULL in every other mode, the generation, the slot's key); every other case goes through the out-of-line function,
 * which also does the table's allocation, flush and fill.
 *
 * This header is included by spu_channels.c after its typedef of spu_fn, and by tests/test_spu_lookup_cache.c with
 * its own spu_fn and walk. It needs: spu_fn, volatile uint32_t g_spu_reg_gen, and a walk function
 * spu_fn walk(uint32_t addr, int image_id). */
#ifndef SPU_LOOKUP_CACHE_H
#define SPU_LOOKUP_CACHE_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _MSC_VER
#include <pthread.h>
#endif

#ifndef SPU_LK_SETS
#define SPU_LK_SETS 1024u                 /* entries per thread, a power of two: 16 KB */
#endif
#ifdef _MSC_VER
#define SPU_LK_TLS __declspec(thread)
#else
#define SPU_LK_TLS __thread
#endif

/* key = image_id in the high word, addr in the low word. SPU_LK_EMPTY is the key of a slot never filled: its
 * image id (INT32_MIN) is no image's, and its address is no local-store address. */
#define SPU_LK_EMPTY 0x80000000FFFFFFFFull
typedef struct { uint64_t key; spu_fn fn; } spu_lk_ent;
typedef struct { uint32_t gen; uint32_t pad[3]; spu_lk_ent e[SPU_LK_SETS]; } spu_lk_tab;

static int s_lk_mode = -1;                        /* -1 not read yet, 0 off, 1 on, 2 check, 3 on + stats */
static SPU_LK_TLS spu_lk_tab* t_lk_tab;           /* this thread's table (every mode but 0) */
static SPU_LK_TLS spu_lk_tab* t_lk_fast;          /* the same pointer in mode 1, else NULL: the inline path tests one pointer for "mode 1 and a table" */
static SPU_LK_TLS unsigned long long t_lk_hit, t_lk_miss, t_lk_flush;   /* this thread's counts since it last passed them on (modes 2, 3) */
static SPU_LK_TLS unsigned char t_lk_nomem;      /* this thread's table could not be allocated: walk, never ask malloc again */
static unsigned long long s_lk_hit, s_lk_miss, s_lk_flush, s_lk_t0, s_lk_ok, s_lk_bad;
#ifndef _MSC_VER
/* fp2 (review finding 3): the SPU host threads come and go with their thread groups, so each table is handed to a
 * pthread key whose destructor frees it when its thread ends (the natives free their per-thread copies the same way). */
static pthread_key_t s_lk_key;
static pthread_once_t s_lk_once = PTHREAD_ONCE_INIT;
static int s_lk_key_ok;
static void spu_lk_tab_free(void* raw)   /* runs on the ending thread: its pointers go first, so nothing reads the freed table */
{
    t_lk_fast = NULL;
    t_lk_tab = NULL;
    free(raw);
}
static void spu_lk_key_make(void) { s_lk_key_ok = pthread_key_create(&s_lk_key, spu_lk_tab_free) == 0; }
#endif

static inline uint64_t spu_lk_key(uint32_t addr, int image_id) { return ((uint64_t)(uint32_t)image_id << 32) | addr; }
static inline unsigned spu_lk_index(uint32_t addr, int image_id)
{
    return ((addr >> 2) ^ (((uint32_t)image_id * 0x9E3779B1u) >> 22)) & (SPU_LK_SETS - 1u);
}

static void spu_lk_final(void)
{
    if (__atomic_load_n(&s_lk_mode, __ATOMIC_RELAXED) == 2)
        fprintf(stderr, "[spu-lookup] CHECK totals: %llu lookups agree with the walk, %llu differ\n",
                __atomic_load_n(&s_lk_ok, __ATOMIC_RELAXED), __atomic_load_n(&s_lk_bad, __ATOMIC_RELAXED));
}
static __attribute__((noinline, cold)) int spu_lk_init(void)
{
    const char* e = getenv("PS3_SPU_LOOKUP_CACHE");
    int m = 1;
    if (e && e[0] >= '0' && e[0] <= '3') m = e[0] - '0';
    int expect = -1;
    /* two threads can arrive here together: the one that sets the mode prints the line and registers the exit report */
    if (!__atomic_compare_exchange_n(&s_lk_mode, &expect, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return expect;
    if (m == 2) atexit(spu_lk_final);
    fprintf(stderr, "[spu-lookup] PS3_SPU_LOOKUP_CACHE: %s\n",
            m == 0 ? "off (spu_lookup walks the registry every time)" :
            m == 1 ? "on (per-thread cache, 1024 entries, flushed when the registry changes)" :
            m == 2 ? "CHECK (every lookup walks the registry as well and the answers are compared)" :
                     "on, with a hit/miss line every 10 s");
    return m;
}

static __attribute__((noinline, cold)) void spu_lk_report(void)
{
    /* hand this thread's counts to the totals; the thread that finds 10 s gone since the last line prints it */
    __atomic_fetch_add(&s_lk_hit, t_lk_hit, __ATOMIC_RELAXED); t_lk_hit = 0;
    __atomic_fetch_add(&s_lk_miss, t_lk_miss, __ATOMIC_RELAXED); t_lk_miss = 0;
    __atomic_fetch_add(&s_lk_flush, t_lk_flush, __ATOMIC_RELAXED); t_lk_flush = 0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    const unsigned long long now = (unsigned long long)ts.tv_sec;
    unsigned long long t0 = __atomic_load_n(&s_lk_t0, __ATOMIC_RELAXED);
    if (!t0) { __atomic_store_n(&s_lk_t0, now, __ATOMIC_RELAXED); return; }
    if (now - t0 < 10 || !__atomic_compare_exchange_n(&s_lk_t0, &t0, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    const unsigned long long h = __atomic_exchange_n(&s_lk_hit, 0, __ATOMIC_RELAXED);
    const unsigned long long m = __atomic_exchange_n(&s_lk_miss, 0, __ATOMIC_RELAXED);
    const unsigned long long f = __atomic_exchange_n(&s_lk_flush, 0, __ATOMIC_RELAXED);
    fprintf(stderr, "[spu-lookup] last 10 s: %llu hits, %llu misses (%.1f%% hit), %llu flushes", h, m,
            h + m ? 100.0 * (double)h / (double)(h + m) : 0.0, f);
    if (__atomic_load_n(&s_lk_mode, __ATOMIC_RELAXED) == 2)
        fprintf(stderr, "; check %llu agree, %llu differ", __atomic_load_n(&s_lk_ok, __ATOMIC_RELAXED),
                __atomic_load_n(&s_lk_bad, __ATOMIC_RELAXED));
    fputc('\n', stderr);
}

/* Everything the inline hit path does not take: the first call (mode), a thread's first lookup (the table), a changed
 * registry generation (flush), a miss (walk and fill), and the modes that count or compare. */
static __attribute__((noinline)) spu_fn spu_lk_slow(uint32_t addr, int image_id, spu_fn (*walk)(uint32_t, int))
{
    int m = __atomic_load_n(&s_lk_mode, __ATOMIC_RELAXED);
    if (__builtin_expect(m < 0, 0)) m = spu_lk_init();
    if (m == 0) return walk(addr, image_id);
    spu_lk_tab* t = t_lk_tab;
    if (__builtin_expect(!t, 0)) {
        if (t_lk_nomem) return walk(addr, image_id);
        void* raw = malloc(sizeof(spu_lk_tab) + 64);
        if (!raw) { t_lk_nomem = 1; return walk(addr, image_id); }
#ifndef _MSC_VER
        pthread_once(&s_lk_once, spu_lk_key_make);
        if (s_lk_key_ok) pthread_setspecific(s_lk_key, raw);   /* freed when this thread ends */
#endif
        t = (spu_lk_tab*)(((uintptr_t)raw + 63u) & ~(uintptr_t)63u);
        t->gen = 0;                                        /* never a live generation: g_spu_reg_gen starts at 1 and only grows */
        for (unsigned i = 0; i < SPU_LK_SETS; i++) { t->e[i].key = SPU_LK_EMPTY; t->e[i].fn = NULL; }
        t_lk_tab = t;
        if (m == 1) t_lk_fast = t;
    }
    /* the generation is read with acquire before anything is answered from the registry: a write that made this
     * generation is then visible to the walk below, and a later write moves the generation on */
    const uint32_t gen = __atomic_load_n(&g_spu_reg_gen, __ATOMIC_ACQUIRE);
    if (__builtin_expect(t->gen != gen, 0)) {
        for (unsigned i = 0; i < SPU_LK_SETS; i++) { t->e[i].key = SPU_LK_EMPTY; t->e[i].fn = NULL; }
        t->gen = gen;
        t_lk_flush++;
    }
    spu_lk_ent* const e = &t->e[spu_lk_index(addr, image_id)];
    const uint64_t key = spu_lk_key(addr, image_id);
    spu_fn fn;
    if (e->key == key) {
        fn = e->fn;
        t_lk_hit++;
        if (m == 2) {
            const spu_fn w = walk(addr, image_id);
            if (w == fn) __atomic_fetch_add(&s_lk_ok, 1, __ATOMIC_RELAXED);
            else {
                const unsigned long long n = __atomic_add_fetch(&s_lk_bad, 1, __ATOMIC_RELAXED);
                if (n <= 8)
                    fprintf(stderr, "[spu-lookup] CHECK DIFFER #%llu: addr 0x%05X image %d: cache %p, walk %p\n", n,
                            (unsigned)addr, image_id, (void*)fn, (void*)w);
                fn = w;
            }
        }
    } else {
        fn = walk(addr, image_id);
        if (key != SPU_LK_EMPTY) { e->key = key; e->fn = fn; }
        t_lk_miss++;
    }
    if (m >= 2 && ((t_lk_hit + t_lk_miss) & 0xFFFFu) == 0) spu_lk_report();
    return fn;
}

/* The lookup itself. Mode 1's hit path inline: the mode, this thread's table, the generation, the slot's key. */
static inline __attribute__((always_inline)) spu_fn spu_lk_lookup(uint32_t addr, int image_id, spu_fn (*walk)(uint32_t, int))
{
    spu_lk_tab* const t = t_lk_fast;
    if (__builtin_expect(t != NULL && t->gen == __atomic_load_n(&g_spu_reg_gen, __ATOMIC_RELAXED), 1)) {
        const spu_lk_ent* const e = &t->e[spu_lk_index(addr, image_id)];
        if (__builtin_expect(e->key == spu_lk_key(addr, image_id), 1)) return e->fn;
    }
    return spu_lk_slow(addr, image_id, walk);
}

#endif /* SPU_LOOKUP_CACHE_H */
