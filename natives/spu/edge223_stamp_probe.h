/* Included by edge223_probe.h. Compare stamps and bytes observed after the
 * DMA wait. A pre-DMA cache would need an earlier snapshot of the versions. */
#include "../../engine/libs/video/rsx_wtrack.h"

typedef struct {
    uint32_t first_ea, first_bytes, second_ea, second_bytes;
    uint32_t kind, occupied;
    uint64_t stamp, hash;
} EpStampWay;

typedef struct {
    uint32_t lock, most_recent_way;
    EpStampWay ways[EP_TABLE_WAYS];
} __attribute__((aligned(EP_CACHE_LINE_BYTES))) EpStampSet;

static EpStampSet* g_ep_stamp_table;

static void ep_stamp_observe(EpStats* stats, uint32_t kind, uint32_t first_ea, uint32_t first_bytes,
                             uint32_t second_ea, uint32_t second_bytes, uint64_t hash)
{
    EP_ADD(stats->stamp_lookups[kind], 1);
    uint64_t stamp = 0;
    if (!first_bytes || !rsx_wt_geometry_arm_guest(first_ea, first_bytes, &stamp) ||
        (second_bytes && !rsx_wt_geometry_arm_guest(second_ea, second_bytes, &stamp))) return;
    const uint32_t set_index = ep_slot_index(kind, first_ea ^ second_ea, first_bytes + second_bytes, EP_DECODE_SETS);
    EpStampSet* set = &g_ep_stamp_table[set_index];
    uint32_t expected = EP_LOCK_FREE;
    if (!__atomic_compare_exchange_n(&set->lock, &expected, EP_LOCK_HELD, 0,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    uint32_t way = EP_TABLE_WAYS;
    for (uint32_t i = 0; i < EP_TABLE_WAYS; ++i) {
        const EpStampWay* entry = &set->ways[i];
        if (entry->occupied && entry->kind == kind && entry->first_ea == first_ea && entry->first_bytes == first_bytes &&
            entry->second_ea == second_ea && entry->second_bytes == second_bytes) {
            way = i;
            if (entry->stamp == stamp) {
                EP_ADD(stats->stamp_hits[kind], entry->hash == hash);
                EP_ADD(stats->stamp_misses[kind], entry->hash != hash);
            }
            break;
        }
    }
    if (way == EP_TABLE_WAYS)
        way = ep_victim_way(set->ways[0].occupied, set->ways[1].occupied, set->most_recent_way);
    set->ways[way] = (EpStampWay){first_ea, first_bytes, second_ea, second_bytes, kind, 1, stamp, hash};
    set->most_recent_way = way;
    ep_unlock(&set->lock);
}

static void ep_stamp_report(const EpStats* stats, uint64_t frame)
{
    for (uint32_t kind = 0; kind < EP_KEY_KINDS; ++kind) {
        const uint64_t hits = stats->stamp_hits[kind], lookups = stats->stamp_lookups[kind];
        fprintf(stderr, "[edge-probe] frame %llu, %s decode stamp after DMA: %llu of %llu verified repeats (%.1f%%), %llu stale predictions\n",
                (unsigned long long)frame, kind == EP_KEY_VERTEX ? "vertex" : "index",
                (unsigned long long)hits, (unsigned long long)lookups, ep_percent(hits, lookups),
                (unsigned long long)stats->stamp_misses[kind]);
    }
}
