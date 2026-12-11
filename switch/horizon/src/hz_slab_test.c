/* Horizon layer: PS3_HZ_SLAB_TEST=1, a start-up measurement of the guest window's TLB reach.
 *
 * A random page walk (one load per 4 KiB page, 16,384 pages = 64 MiB, the lines spread over the cache sets so the 1 MiB of lines stays
 * in the L2 cache) is timed over 64 MiB of newlib heap (the heap is mapped by the kernel in big blocks) and over 64 MiB of the guest
 * window (4 KiB entries unless PS3_HZ_SLAB_ALIGN=2m got 2 MiB blocks). The loads hit the cache in both; what differs is the page walk:
 * 16,384 pages against a 1,024 entry second-level TLB. If the window is as fast as the heap it has block mappings; if it is much
 * slower (typically 1.5x or more) it has 4 KiB entries. Run it once with the switch off and once on.
 *
 * Runs inside the engine's first big mmap, after the precommit, before the game has touched anything: the 64 MiB of guest memory it
 * uses (guest 0x08000000..0x0C000000, inside the precommitted main memory) is zeroed again afterwards. Default off. */
#include "hz_slab_arena.h"
#include <hz_layer.h>
#include <switch.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PAGES = 16384, REGION = PAGES * 4096, STEPS = 3000000, RUNS = 3 };

static uint32_t s_order[PAGES];

/* one cycle through all pages (Sattolo), so the walk visits every page before it repeats */
static void make_order(void)
{
    uint64_t x = 0x9E3779B97F4A7C15ull;
    uint32_t i;
    for (i = 0; i < PAGES; ++i) s_order[i] = i;
    for (i = PAGES - 1; i > 0; --i) {
        uint32_t j, t;
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        j = (uint32_t)(x % i);
        t = s_order[i]; s_order[i] = s_order[j]; s_order[j] = t;
    }
}

static inline volatile uint32_t *node(uint8_t *base, uint32_t page)
{
    return (volatile uint32_t *)(base + (size_t)page * 4096 + ((page * 64u) & 4095u));
}

static void fill(uint8_t *base)
{
    uint32_t i;
    for (i = 0; i < PAGES; ++i) *node(base, s_order[i]) = s_order[(i + 1) % PAGES];
}

static double walk_ns(uint8_t *base, uint32_t *sink)
{
    uint32_t p = 0;
    const u64 t0 = armGetSystemTick();
    int i;
    for (i = 0; i < STEPS; ++i) p = *node(base, p);
    *sink += p;
    return (double)armTicksToNs(armGetSystemTick() - t0) / (double)STEPS;
}

void hz_slab_selftest(void *guest0, uintptr_t window_base)
{
    const char *e = getenv("PS3_HZ_SLAB_TEST");
    uint8_t *win = (uint8_t *)guest0 + 0x08000000u, *heap;
    int c0 = 0, c1 = 0, run;
    double best_heap = 1e9, best_win = 1e9;
    uint32_t sink = 0;
    if (!e || !*e || !strcmp(e, "0")) return;
    hz_mman_query(win, &c0);
    hz_mman_query(win + REGION - 1, &c1);
    if (!c0 || !c1) { fprintf(stderr, "[hz-slab-test] skipped: guest 0x08000000..0x0C000000 is not committed\n"); return; }
    heap = memalign(0x200000, REGION);
    if (!heap) { fprintf(stderr, "[hz-slab-test] skipped: no 64 MiB of heap\n"); return; }
    make_order();
    fill(heap);
    fill(win);
    (void)walk_ns(heap, &sink);   /* warm-up: the PTEs and the lines */
    (void)walk_ns(win, &sink);
    for (run = 0; run < RUNS; ++run) {
        const double h = walk_ns(heap, &sink), w = walk_ns(win, &sink);
        if (h < best_heap) best_heap = h;
        if (w < best_win) best_win = w;
    }
    memset(win, 0, REGION);
    free(heap);
    fprintf(stderr, "[hz-slab-test] 16384-page random walk, best of %d: heap %.1f ns/load, guest window %.1f ns/load, window/heap %.2f "
                    "(window base 0x%llx, slabs 2 MiB aligned: %s; PS3_HZ_SLAB_ALIGN %s; sink %u)\n", RUNS, best_heap, best_win, best_win / best_heap,
            (unsigned long long)window_base, (window_base & 0x1FFFFF) ? "no" : "yes", hz_slab_align_2m() ? "on" : "off", (unsigned)sink);
}
