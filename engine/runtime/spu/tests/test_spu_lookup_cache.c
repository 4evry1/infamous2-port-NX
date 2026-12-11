/* spu_lookup_cache.h against a model registry: every answer the cache gives must be the answer of the walk in the same
 * registry state. The walk here has spu_lookup_walk's rule (spu_channels.c): the first registered entry at the address
 * whose image fits (image_id 0 on either side matches any, a relocatable image answers only for its own id).
 *
 * Build (host, any compiler with GNU C): cc -O2 -I.. test_spu_lookup_cache.c -o t -lpthread
 * Run with PS3_SPU_LOOKUP_CACHE unset/1 (the cache), 2 (check mode: also compares inside), 3 (stats), 0 (off: the test then only
 * checks that the walk is called every time). Usage: test_spu_lookup_cache [random-ops [seed]].
 * Negative controls (mutated copies of the header, see codex-work/2026-12-06/fps-par/spulean/lk/): the test must FAIL on each. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct spu_context spu_context;
typedef void (*spu_fn)(spu_context*);
volatile uint32_t g_spu_reg_gen = 1;

#define MAXREG 512
static struct { uint32_t addr; int image; spu_fn fn; } reg[MAXREG];
static int nreg;
static unsigned char reloc_img[100100];
static unsigned long long n_walks;

static void fn_a(spu_context* c) { (void)c; }
static spu_fn fn_of(int i) { return (spu_fn)(uintptr_t)(0x1000u + 16u * (unsigned)i); }   /* distinct fake pointers, never called */

static int image_is_reloc(int img) { return img > 0 && img < 100100 && reloc_img[img]; }
static spu_fn walk(uint32_t addr, int image_id)
{
    __atomic_fetch_add(&n_walks, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < nreg; i++) {
        if (reg[i].addr == addr && (image_id == 0 || reg[i].image == 0 || reg[i].image == image_id) &&
            (reg[i].image == image_id || !image_is_reloc(reg[i].image)))
            return reg[i].fn;
    }
    return NULL;
}
/* a new registry: whoever empties the real one bumps the generation too (a test that did not would be asking the cache for a stale answer) */
static void reset_registry(void)
{
    nreg = 0; memset(reloc_img, 0, sizeof reloc_img);
    __atomic_add_fetch(&g_spu_reg_gen, 1, __ATOMIC_RELEASE);
}
static void do_register(uint32_t addr, int image)
{
    reg[nreg].addr = addr; reg[nreg].image = image; reg[nreg].fn = fn_of(nreg); nreg++;
    __atomic_add_fetch(&g_spu_reg_gen, 1, __ATOMIC_RELEASE);
}
static void do_replace(int i)
{
    reg[i].fn = fn_of(MAXREG + i);
    __atomic_add_fetch(&g_spu_reg_gen, 1, __ATOMIC_RELEASE);
}
static void do_mark_reloc(int img)
{
    reloc_img[img] = 1;
    __atomic_add_fetch(&g_spu_reg_gen, 1, __ATOMIC_RELEASE);
}

#include "spu_lookup_cache.h"

static long bad, total;
/* image ids for the random phase: 0..11 and, for images 1..5, another id whose slot (for the same address) is the same, so a key that
 * left the image out would answer for the wrong one */
static int imgs[32], nimgs;
static void make_images(void)
{
    nimgs = 0;
    for (int i = 0; i < 12; i++) imgs[nimgs++] = i;
    for (int a = 1; a <= 5; a++)
        for (int b = 12; b < 100000; b++)
            if (spu_lk_index(0x100, a) == spu_lk_index(0x100, b)) { imgs[nimgs++] = b; break; }
}
static void expect(const char* what, spu_fn got, spu_fn want, uint32_t addr, int img)
{
    total++;
    if (got != want) {
        if (bad++ < 8) printf("MISMATCH (%s): addr 0x%05X image %d: cache %p, walk %p\n", what, addr, img, (void*)got, (void*)want);
    }
}
static spu_fn lookup(uint32_t addr, int img) { return spu_lk_lookup(addr, img, walk); }

static uint64_t s_rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { s_rng ^= s_rng >> 12; s_rng ^= s_rng << 25; s_rng ^= s_rng >> 27; return s_rng * 0x2545F4914F6CDD1Dull; }

/* ---- 1. the cases a cache gets wrong ---------------------------------------------------------------------------- */
static void directed(void)
{
    reset_registry();
    expect("empty registry", lookup(0x100, 3), NULL, 0x100, 3);
    expect("empty registry again", lookup(0x100, 3), NULL, 0x100, 3);                 /* a cached "none" */
    do_register(0x100, 3);                                                              /* ... which a registration must end */
    expect("registered after a cached none", lookup(0x100, 3), walk(0x100, 3), 0x100, 3);
    if (lookup(0x100, 3) == NULL) { bad++; printf("MISMATCH: registration not seen after a cached none\n"); }
    do_register(0x100, 5);
    expect("two images, same address, image 3", lookup(0x100, 3), fn_of(0), 0x100, 3);
    expect("two images, same address, image 5", lookup(0x100, 5), fn_of(1), 0x100, 5);
    expect("image 0 matches the first", lookup(0x100, 0), fn_of(0), 0x100, 0);
    expect("image 4 (wildcard-less): first entry has image 3, 5 is not 4", lookup(0x100, 4), walk(0x100, 4), 0x100, 4);
    do_replace(0);                                                                      /* a replaced function */
    expect("after replace", lookup(0x100, 3), fn_of(MAXREG + 0), 0x100, 3);
    do_register(0x200, 7);
    expect("image 7 own", lookup(0x200, 7), fn_of(2), 0x200, 7);
    expect("image 0 asks for 0x200: any image fits", lookup(0x200, 0), fn_of(2), 0x200, 0);
    expect("image 9 asks for 0x200: not 7, not a wildcard", lookup(0x200, 9), NULL, 0x200, 9);
    do_mark_reloc(7);                                                                   /* image 7 becomes relocatable: it answers only for itself */
    expect("image 0 asks for 0x200 after 7 is relocatable", lookup(0x200, 0), NULL, 0x200, 0);
    expect("image 7 still answers for itself", lookup(0x200, 7), fn_of(2), 0x200, 7);
    /* the two slots of one index: lookups that collide must not answer for each other */
    uint32_t a = 0x40, b = a + 4u * SPU_LK_SETS;
    do_register(a, 11); do_register(b, 11);
    for (int i = 0; i < 6; i++) {
        expect("collision a", lookup(a, 11), walk(a, 11), a, 11);
        expect("collision b", lookup(b, 11), walk(b, 11), b, 11);
    }
    /* same address, image ids that share a slot: each must get its own function */
    {
        int c = 0;
        for (int b = 12; b < 100000 && !c; b++) if (spu_lk_index(0x700, 5) == spu_lk_index(0x700, b)) c = b;
        reset_registry();
        do_register(0x700, 5); do_register(0x700, c);
        for (int i = 0; i < 6; i++) {
            expect("colliding image 5", lookup(0x700, 5), fn_of(0), 0x700, 5);
            expect("colliding image c", lookup(0x700, c), fn_of(1), 0x700, c);
        }
    }
    /* same address, image ids that collide in the index */
    for (int i = 0; i < 6; i++) { expect("image 1", lookup(0x100, 1), walk(0x100, 1), 0x100, 1); expect("image 2", lookup(0x100, 2), walk(0x100, 2), 0x100, 2); }
    /* negative image ids and the largest address */
    expect("image -1", lookup(0x100, -1), walk(0x100, -1), 0x100, -1);
    expect("addr 0 image 0 on an empty slot", lookup(0, 0), walk(0, 0), 0, 0);
    expect("image INT32_MAX", lookup(0x100, 0x7FFFFFFF), walk(0x100, 0x7FFFFFFF), 0x100, 0x7FFFFFFF);
}

/* ---- 2. random operations against the walk ------------------------------------------------------------------------ */
static void randomized(long ops)
{
    reset_registry();
    for (long it = 0; it < ops; it++) {
        const uint64_t r = rnd();
        const unsigned kind = (unsigned)(r % 1000);
        if (kind < 6 && nreg < MAXREG - 1) do_register((uint32_t)((r >> 10) % 64) * 4u + (((r >> 20) & 1) ? 4u * SPU_LK_SETS : 0u), imgs[(r >> 30) % (uint64_t)nimgs]);
        else if (kind < 8 && nreg) do_replace((int)((r >> 10) % (unsigned)nreg));
        else if (kind < 9) do_mark_reloc(imgs[(r >> 10) % (uint64_t)nimgs]);
        else {
            const uint32_t addr = (uint32_t)((r >> 10) % 70) * 4u + (((r >> 20) & 1) ? 4u * SPU_LK_SETS : 0u);
            const int img = imgs[(r >> 30) % (uint64_t)nimgs];
            expect("random", lookup(addr, img), walk(addr, img), addr, img);
        }
    }
}

/* ---- 3. threads: a lookup made after the generation of a registration is seen must find it ------------------------- */
static volatile int stop;
static uint32_t pub_gen[256];                 /* pub_gen[k]: the generation after registration k (written before the flag) */
static volatile int pub_n;
static void* reader(void* arg)
{
    (void)arg;
    long seen = 0;
    while (!stop) {
        const int n = __atomic_load_n(&pub_n, __ATOMIC_ACQUIRE);
        for (int k = 0; k < n; k++) {
            if (__atomic_load_n(&g_spu_reg_gen, __ATOMIC_ACQUIRE) >= pub_gen[k]) {
                if (lookup(0x8000u + 4u * (uint32_t)k, 21) == NULL) { __atomic_fetch_add(&bad, 1, __ATOMIC_RELAXED); printf("MISMATCH (thread): registration %d not seen\n", k); }
                seen++;
            }
        }
    }
    return (void*)(uintptr_t)seen;
}
static void threads(void)
{
    reset_registry();
    pthread_t th[3];
    stop = 0; pub_n = 0;
    for (int i = 0; i < 3; i++) pthread_create(&th[i], NULL, reader, NULL);
    for (int k = 0; k < 200; k++) {
        /* registry writes are single-threaded in the real runtime (registration, then the SPUs run); the readers only read */
        do_register(0x8000u + 4u * (uint32_t)k, 21);
        pub_gen[k] = g_spu_reg_gen;
        __atomic_store_n(&pub_n, k + 1, __ATOMIC_RELEASE);
        for (volatile int spin = 0; spin < 20000; spin++) {}
    }
    stop = 1;
    for (int i = 0; i < 3; i++) pthread_join(th[i], NULL);
}

int main(int argc, char** argv)
{
    const long ops = argc > 1 ? atol(argv[1]) : 2000000;
    if (argc > 2) s_rng ^= (uint64_t)atol(argv[2]) * 0xD1342543DE82EF95ull;
    const char* e = getenv("PS3_SPU_LOOKUP_CACHE");
    const int mode = e ? e[0] - '0' : 1;
    (void)fn_a;
    make_images();
    directed();
    randomized(ops);
    threads();
    /* the cache must save walks (mode 1 or 3), and must not (mode 0) */
    n_walks = 0;
    reset_registry(); do_register(0x300, 2);
    for (int i = 0; i < 1000; i++) (void)lookup(0x300, 2);
    const unsigned long long w = n_walks;
    if (mode == 0 ? w != 1000 : (mode == 2 ? w != 1000 : w > 3)) { bad++; printf("MISMATCH: %llu walks for 1000 lookups of one address in mode %d\n", w, mode); }
    if (bad) { printf("test_spu_lookup_cache: FAILED, %ld of %ld lookups differ (mode %d)\n", bad, total, mode); return 1; }
    printf("test_spu_lookup_cache: ok (%ld lookups compared with the walk, mode %d, %llu walks for 1000 repeated lookups)\n", total, mode, w);
    return 0;
}
