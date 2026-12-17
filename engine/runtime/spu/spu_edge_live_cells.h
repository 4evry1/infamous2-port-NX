/* Internal to spu_edge_gpu.c. All writes below are serialized by s_mu.
 * One 64-bit load tests a KiB of guest memory at 128-byte granularity.
 * Address aliases share counters. A saturated lane stays occupied until
 * ring reset, so neither aliasing nor overflow can create a false hole. */
enum {
    CELL_SHIFT = 7, CELL_LANES = 8,
    CELL_WORDS = 65536, CELL_MAX_WORDS = 128
};
static uint64_t s_cell_words[CELL_WORDS];
static unsigned s_cell_wide;
static uint64_t s_cell_serial;
static _Atomic int s_live_cells;
static uint64_t s_cell_skips, s_cell_combined_skips;

static inline uint64_t egpu_cell_mask(uint32_t first, uint32_t last, uint32_t word)
{
    const unsigned start = word == first / CELL_LANES ? first % CELL_LANES : 0;
    const unsigned end = word == last / CELL_LANES ? last % CELL_LANES : CELL_LANES - 1;
    return (UINT64_MAX << (8 * start)) & (UINT64_MAX >> (8 * (CELL_LANES - 1 - end)));
}

/* Add once per published item and subtract once when killed or retired.
 * A wide or wrapped item holds the entire filter closed for its lifetime.
 * At most EGPU_CAP * SPU_EGPU_MAX_REGIONS such items can be live. */
static void egpu_cell_change(const spu_egpu_item *it, int adding)
{
    const uint32_t end = it->ea0 + it->need - 1u;
    const uint32_t first = it->ea0 >> CELL_SHIFT, last = end >> CELL_SHIFT;
    if (end < it->ea0 || last / CELL_LANES - first / CELL_LANES >= CELL_MAX_WORDS) {
        const unsigned n = __atomic_load_n(&s_cell_wide, __ATOMIC_RELAXED);
        __atomic_store_n(&s_cell_wide, adding ? n + 1u : n - 1u, __ATOMIC_RELEASE);
        return;
    }
    const uint64_t ones = UINT64_C(0x0101010101010101);
    for (uint32_t w = first / CELL_LANES; w <= last / CELL_LANES; ++w) {
        uint64_t *slot = &s_cell_words[w % CELL_WORDS];
        const uint64_t old = __atomic_load_n(slot, __ATOMIC_RELAXED);
        /* Values are 0..127. Adding one cannot carry across bytes. The
         * high bit of the sum marks a previously saturated byte. */
        const uint64_t saturated = ((old + ones) >> 7) & ones;
        const uint64_t delta = egpu_cell_mask(first, last, w) & ones & ~saturated;
        __atomic_store_n(slot, adding ? old + delta : old - delta, __ATOMIC_RELEASE);
    }
}

static inline int egpu_cells_clear(uint32_t lo, uint32_t hi)
{
    const uint32_t first = lo >> CELL_SHIFT, last = (hi - 1u) >> CELL_SHIFT;
    if (hi <= lo || last / CELL_LANES - first / CELL_LANES >= CELL_MAX_WORDS ||
        __atomic_load_n(&s_cell_wide, __ATOMIC_ACQUIRE)) return 0;
    for (uint32_t w = first / CELL_LANES; w <= last / CELL_LANES; ++w) {
        const uint64_t bits = __atomic_load_n(&s_cell_words[w % CELL_WORDS], __ATOMIC_ACQUIRE);
        if (bits && (bits & egpu_cell_mask(first, last, w))) return 0;
    }
    return 1;
}

/* A multiword scan must not span a replacement, or see a removal before
 * the reader cache has been invalidated. Keep the serial odd across both
 * updates. Acquiring a changed cell orders the final serial load after
 * that writer's odd store. No retry or spin on contention. */
static inline void egpu_cell_write_step(void)
{
    const uint64_t serial = __atomic_load_n(&s_cell_serial, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cell_serial, serial + 1u, __ATOMIC_RELEASE);
}

static inline int egpu_cell_gap(uint32_t lo, uint32_t hi)
{
    const uint64_t serial = __atomic_load_n(&s_cell_serial, __ATOMIC_ACQUIRE);
    return !(serial & 1u) && egpu_cells_clear(lo,hi) &&
           serial == __atomic_load_n(&s_cell_serial, __ATOMIC_ACQUIRE);
}

static inline void egpu_cell_kill(egpu_region *region, spu_egpu_item *it, int cells)
{
    if (cells && it->need) {
        egpu_cell_change(it, 0);
        --region->live;
    }
    it->need = 0;
}

static void egpu_cell_retire(egpu_region *region)
{
    /* No second pass over already exhausted regions. Stop at the last
     * intact entry. A tombstone was accounted for at revoke time. */
    for (uint32_t i = 0; region->live && i < region->n; ++i)
        if (region->it[i].need) egpu_cell_kill(region, &region->it[i], 1);
}
