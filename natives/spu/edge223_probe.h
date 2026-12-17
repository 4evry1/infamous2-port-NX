/* edge223_probe.h (edge job 0, 2026-12-10; identity counters reworked in fix job B; content-keyed counter, wider hash, lazy tables in fix job B2):
 * counters only, no change to what job 223 reads, writes, publishes or DMAs. Measures how often the compressed vertex and index inputs repeat (a decode
 * cache keyed by guest address and length) and how often a segment's inputs equal what the same identity had in the previous frame (output reuse).
 * Included by edge223_native.c after edge223_gpu.h (it calls that file's edge_cull_trim_off).
 * PS3_EDGE_PROBE: 0 or unset = off (each hook returns at its first test, nothing is allocated), 1 = counters, [edge-probe] lines every ~10 s.
 * Hooks (edge223_rest/edge223_rest_k_5740.inc, emitted by gen223k.py): edge_probe_segment_begin (after the segment's DMA lists are waited, before
 * any stage runs), edge_probe_note_blend (the 0x41F8 call), edge_probe_segment_end (nat_exit; the segment's vertex PUT, which publishes its Edge item
 * and sets t_eg.pseq and t_eg.ea0, has run by then). The inputs are found the way the job finds them: the 80-byte configuration (guest addresses,
 * sizes), the descriptor (where the two DMA lists landed in the local store) and the job context.
 * Frames: the frame tag is cellGcm_flip_request_count() when the segment begins. An Edge job that runs after its game frame's flip request gets the
 * next tag, so some same-frame comparisons count as previous-frame ones; the census cannot show that.
 * The begin hook reads and hashes the inputs; the segment is classified at its end, when the blend call (if any) has added the blend weight, so a
 * segment's hash covers everything the stages read: configuration, matrix palette bytes, job words 0 and 1, the descriptor's header, weights and tail
 * parts, the vertex and index streams, the job context's view words when mesh_trim culling is on, and for a blend segment the blend weight. Not hashed:
 * the two streams 0x41F8 blends (J+0x5C and J+0x60): local-store work buffers above every input part in the 168 segments dumped from 40 recordings, which
 * the stages before 0x41F8 fill from the hashed inputs (stage order only, no output comparison was made; RESULT.md). */
#ifndef EDGE223_PROBE_H
#define EDGE223_PROBE_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#define EP_DECODE_SETS 4096u
#define EP_IDENTITY_SETS 4096u
#define EP_CONTENT_SETS 4096u
#define EP_TABLE_WAYS 2u
#define EP_MAX_SLOTS 64
#define EP_REPORT_INTERVAL_NS 10000000000ull
#define EP_CLOCK_CHECK_MASK 0x3Full
#define EP_NS_PER_MS 1000000.0
#define EP_PERCENT 100.0
#define EP_HASH_SEED 0x45504850524F4245ull
#define EP_IDENTITY_SEED 0x45504944454E5459ull
#define EP_INSTANCE_SEED 0x4550494E5354414Eull
#define EP_BLEND_SEED 0x4550424C454E4455ull
#define EP_KEY_MIX 0x9E3779B97F4A7C15ull
#define EP_SLOT_INDEX_SHIFT 40
#define EP_LOCK_FREE 0u
#define EP_LOCK_HELD 1u
#define EP_NO_EVICTION (-1)
#define EP_CACHE_LINE_BYTES 64
#define EP_STATS_ALIGNMENT 128
#define EP_REPORT_LINE_BYTES 3072
#define EP_BYTES_PER_KIB 1024u

#define EP_WORD_BYTES 4u
#define EP_HALFWORD_BYTES 2u
#define EP_DMA_ELEMENT_BYTES 8u
#define EP_BITS_PER_BYTE 8
#define EP_RECORD_CONFIG_EA_OFFSET 4u
#define EP_RECORD_BLEND_WEIGHT_OFFSET 0x18u
#define EP_RECORD_BYTES 0x20u
#define EP_CONFIG_BYTES 80u
#define EP_CONFIG_INDEX_EA_OFFSET 16u
#define EP_CONFIG_VERTEX1_EA_OFFSET 20u
#define EP_CONFIG_VERTEX2_EA_OFFSET 24u
#define EP_CONFIG_SKIN_WEIGHTS_EA_OFFSET 32u
#define EP_CONFIG_PALETTE_EA_OFFSET 60u
#define EP_CONFIG_INDEX_AND_VERTEX1_BYTES_OFFSET 36u
#define EP_CONFIG_VERTEX2_BYTES_OFFSET 40u
#define EP_CONFIG_PALETTE_BYTES_A_OFFSET 0x36u
#define EP_CONFIG_PALETTE_BYTES_B_OFFSET 0x38u
#define EP_CONFIG_HIGH_HALF_SHIFT 16
#define EP_CONFIG_LOW_HALF_MASK 0xFFFFu
#define EP_SEGMENT_IDENTITY_WORDS 5u
#define EP_DESCRIPTOR_HEADER_OFFSET 0u
#define EP_DESCRIPTOR_HEADER_END_OFFSET 8u
#define EP_DESCRIPTOR_INDEX_OFFSET 8u
#define EP_DESCRIPTOR_PALETTE_OFFSET 12u
#define EP_DESCRIPTOR_WEIGHTS_OFFSET 16u
#define EP_DESCRIPTOR_VERTEX1_OFFSET 20u
#define EP_DESCRIPTOR_VERTEX2_OFFSET 24u
#define EP_DESCRIPTOR_TAIL_OFFSET 0x1Cu
#define EP_DESCRIPTOR_BYTES 28u
#define EP_DESCRIPTOR_LISTS_BYTES 0x100u
#define EP_DESCRIPTOR_PALETTE_LIST_COUNT_OFFSET 0x98u
#define EP_DESCRIPTOR_PALETTE_LIST_ELEMENTS_OFFSET 0xA0u
#define EP_DESCRIPTOR_TAIL_LIST_END_OFFSET 0xF4u
#define EP_DMA_LIST_MAX_ELEMENTS 8u
#define EP_PART_MAX_BYTES 0x10000u
#define EP_TAIL_MAX_BYTES 0x400u
#define EP_JOB_CONTEXT_WORDS_BYTES 8u
#define EP_JOB_VIEW_OFFSET 0xB0u
#define EP_JOB_VIEW_BYTES 0x100u
#define EP_JOB_FORMAT_OFFSET 4u
#define EP_PALETTE_MATRIX_BYTES 48u
#define EP_PALETTE_STRIDE_WIDE 64u
#define EP_SKIN_NO_BODY_FLAG 0x10u
#define EP_JOB_FLAGS_SHIFT 24
#define EP_SKIN_TYPE_SHIFT 8
#define EP_SKIN_TYPE_MASK 15u
#define EP_SKIN_FORMAT_MASK 0xFFu
#define EP_SKIN_FORMAT_WIDE_FIRST 1u
#define EP_SKIN_FORMAT_WIDE_LAST 2u

enum { EP_MODE_UNREAD = -1, EP_MODE_OFF = 0, EP_MODE_COUNTERS = 1 };
enum { EP_KEY_VERTEX = 0, EP_KEY_INDEX = 1, EP_KEY_KINDS = 2 };
enum { EP_KEY_HIT = 0, EP_KEY_STALE = 1, EP_KEY_NEW = 2, EP_KEY_RESULTS = 3 };
enum { EP_IDENTITY_CONFIG = 0, EP_IDENTITY_SEGMENT = 1, EP_IDENTITY_INSTANCE = 2, EP_IDENTITY_KINDS = 3 };
enum { EP_EVICTED_VERTEX_KEY = EP_KEY_VERTEX, EP_EVICTED_INDEX_KEY = EP_KEY_INDEX, EP_EVICTED_IDENTITY = EP_KEY_KINDS,
       EP_EVICTED_CONTENT = EP_KEY_KINDS + EP_IDENTITY_KINDS, EP_EVICTION_KINDS = EP_KEY_KINDS + 2 * EP_IDENTITY_KINDS };
enum { EP_SEEN_NEW = 0, EP_SEEN_GAP = 1, EP_SEEN_PREVIOUS_SAME = 2, EP_SEEN_PREVIOUS_DIFF = 3, EP_SEEN_REPEAT_SAME = 4, EP_SEEN_REPEAT_DIFF = 5,
       EP_SEEN_LATE = 6, EP_SEEN_OUTCOMES = 7 };
enum { EP_SINGLE_SAME = 0, EP_SINGLE_DIFF = 1, EP_SINGLE_OUTCOMES = 2 };
enum { EP_CONTENT_NEVER = 0, EP_CONTENT_OLDER = 1, EP_CONTENT_PREVIOUS_FIRST = 2, EP_CONTENT_PREVIOUS_AGAIN = 3, EP_CONTENT_FRAME_ONLY = 4,
       EP_CONTENT_LATE = 5, EP_CONTENT_OUTCOMES = 6 };
enum { EP_CLASS_GPU = 0, EP_CLASS_CPU = 1, EP_CLASS_BLEND = 2, EP_CLASSES = 3 };
enum { EP_CONTENT_FLAG_OCCUPIED = 1u, EP_CONTENT_FLAG_CARRIED = 2u };

typedef struct {
    uint32_t occupied, kind, address, length;
    uint64_t hash;
} EpDecodeWay;

typedef struct {
    uint32_t lock, most_recent_way;
    EpDecodeWay way[EP_TABLE_WAYS];
} __attribute__((aligned(EP_CACHE_LINE_BYTES))) EpDecodeSet;

typedef struct {
    uint64_t identity, hash, published_sequence;
    uint32_t occupied, frame, published_address, sightings_in_frame;
} EpIdentityWay;

typedef struct {
    uint32_t lock, most_recent_way;
    EpIdentityWay way[EP_TABLE_WAYS];
} __attribute__((aligned(EP_STATS_ALIGNMENT))) EpIdentitySet;

typedef struct {
    uint64_t identity, hash;
    uint32_t frame, flags;
} EpContentWay;

typedef struct {
    uint32_t lock, most_recent_way;
    EpContentWay way[EP_TABLE_WAYS];
} __attribute__((aligned(EP_CACHE_LINE_BYTES))) EpContentSet;

typedef struct {
    int outcome, evicted;
    uint32_t previous_published_address, previous_sightings;
    uint64_t previous_published_sequence;
} EpIdentityLookup;

typedef struct {
    int outcome, evicted;
} EpContentLookup;

typedef struct {
    uint64_t segments[EP_CLASSES];
    uint64_t keys[EP_KEY_KINDS][EP_KEY_RESULTS];
    uint64_t identities[EP_IDENTITY_KINDS][EP_CLASSES][EP_SEEN_OUTCOMES];
    uint64_t singles[EP_IDENTITY_KINDS][EP_SINGLE_OUTCOMES];
    uint64_t content[EP_IDENTITY_KINDS][EP_CLASSES][EP_CONTENT_OUTCOMES];
    uint64_t evictions[EP_EVICTION_KINDS];
    uint64_t probe_ns, keys_unavailable, unfinished, item_alive, item_gone, item_not_published, item_lookups;
    uint64_t views_hashed, blend_hashed, parts_missing, instance_unavailable, incomplete_segments;
#ifdef __SWITCH__
    uint64_t stamp_lookups[EP_KEY_KINDS], stamp_hits[EP_KEY_KINDS], stamp_misses[EP_KEY_KINDS];
#endif
} __attribute__((aligned(EP_STATS_ALIGNMENT))) EpStats;

#ifdef __SWITCH__
#define EP_STATS_WORDS (offsetof(EpStats, stamp_misses) / sizeof(uint64_t) + EP_KEY_KINDS)
#else
#define EP_STATS_WORDS (offsetof(EpStats, incomplete_segments) / sizeof(uint64_t) + 1)
#endif

/* allocated at the first use with the probe on (ep_allocate_tables); with the probe off the header holds these pointers and nothing else */
static EpDecodeSet* g_ep_decode_table;
static EpIdentitySet* g_ep_identity_tables[EP_IDENTITY_KINDS];
static EpContentSet* g_ep_content_tables[EP_IDENTITY_KINDS];
static EpStats* g_ep_stats;
static EpStats g_ep_reported;
static int g_ep_stats_slots;
static int g_ep_mode = EP_MODE_UNREAD;
static uint64_t g_ep_next_report_ns, g_ep_reported_frames;
static pthread_mutex_t g_ep_report_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local EpStats* t_ep_stats;
static _Thread_local uint64_t t_ep_calls;

#define EP_LIKELY(x) __builtin_expect(!!(x), 1)
#define EP_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define EP_ADD(field, n) __atomic_store_n(&(field), __atomic_load_n(&(field), __ATOMIC_RELAXED) + (uint64_t)(n), __ATOMIC_RELAXED)

extern unsigned cellGcm_flip_request_count(void);

static inline void ep_lock(uint32_t* word)
{
    while (__atomic_exchange_n(word, EP_LOCK_HELD, __ATOMIC_ACQUIRE) != EP_LOCK_FREE) {}
}
static inline void ep_unlock(uint32_t* word) { __atomic_store_n(word, EP_LOCK_FREE, __ATOMIC_RELEASE); }

static inline uint32_t ep_slot_index(uint32_t kind, uint32_t address, uint32_t length, uint32_t sets)
{
    uint64_t x = ((uint64_t)address << 32 | length) ^ ((uint64_t)kind * EP_KEY_MIX);
    x *= EP_KEY_MIX;
    return (uint32_t)(x >> EP_SLOT_INDEX_SHIFT) % sets;
}
static inline uint32_t ep_identity_set_index(uint64_t identity, uint32_t sets)
{
    return (uint32_t)((identity * EP_KEY_MIX) >> EP_SLOT_INDEX_SHIFT) % sets;
}
static inline uint32_t ep_content_set_index(uint64_t identity, uint64_t hash, uint32_t sets)
{
    return (uint32_t)(((identity ^ (hash * EP_KEY_MIX)) * EP_KEY_MIX) >> EP_SLOT_INDEX_SHIFT) % sets;
}

_Static_assert(EP_TABLE_WAYS == 2u, "ep_victim_way chooses between exactly two ways: a table with another way count needs another victim rule");
static inline uint32_t ep_victim_way(int isFirstOccupied, int isSecondOccupied, uint32_t mostRecentWay)
{
    if (!isFirstOccupied) return 0;
    if (!isSecondOccupied) return 1;
    return (mostRecentWay + 1u) % EP_TABLE_WAYS;
}

/* returns EP_KEY_HIT, EP_KEY_STALE or EP_KEY_NEW; *evictedKind is EP_NO_EVICTION or the kind of the key that was displaced (a key that comes back after that counts as new, not stale) */
static int ep_decode_table_observe(EpDecodeSet* table, uint32_t kind, uint32_t address, uint32_t length, uint64_t hash, int* evictedKind)
{
    EpDecodeSet* set = &table[ep_slot_index(kind, address, length, EP_DECODE_SETS)];
    int result = EP_KEY_NEW;
    *evictedKind = EP_NO_EVICTION;
    ep_lock(&set->lock);
    uint32_t chosen = EP_TABLE_WAYS;
    for (uint32_t way = 0; way < EP_TABLE_WAYS; way++) {
        const EpDecodeWay* entry = &set->way[way];
        if (entry->occupied && entry->kind == kind && entry->address == address && entry->length == length) chosen = way;
    }
    if (chosen < EP_TABLE_WAYS) result = set->way[chosen].hash == hash ? EP_KEY_HIT : EP_KEY_STALE;
    else {
        chosen = ep_victim_way(set->way[0].occupied, set->way[1].occupied, set->most_recent_way);
        if (set->way[chosen].occupied) *evictedKind = (int)set->way[chosen].kind;
    }
    EpDecodeWay* entry = &set->way[chosen];
    entry->occupied = 1; entry->kind = kind; entry->address = address; entry->length = length; entry->hash = hash;
    set->most_recent_way = chosen;
    ep_unlock(&set->lock);
    return result;
}

static EpIdentityLookup ep_identity_observe(EpIdentitySet* table, uint64_t identity, uint32_t frame, uint64_t hash)
{
    EpIdentitySet* set = &table[ep_identity_set_index(identity, EP_IDENTITY_SETS)];
    EpIdentityLookup lookup = { EP_SEEN_NEW, 0, 0, 0, 0 };
    uint32_t sightings = 1;
    ep_lock(&set->lock);
    uint32_t chosen = EP_TABLE_WAYS;
    for (uint32_t way = 0; way < EP_TABLE_WAYS; way++)
        if (set->way[way].occupied && set->way[way].identity == identity) chosen = way;
    if (chosen == EP_TABLE_WAYS) {
        chosen = ep_victim_way(set->way[0].occupied, set->way[1].occupied, set->most_recent_way);
        lookup.evicted = (int)set->way[chosen].occupied;
    } else {
        const EpIdentityWay* known = &set->way[chosen];
        const int32_t framesSince = (int32_t)(frame - known->frame);
        const int isSame = known->hash == hash;
        if (framesSince < 0) lookup.outcome = EP_SEEN_LATE;
        else if (framesSince == 0) {
            lookup.outcome = isSame ? EP_SEEN_REPEAT_SAME : EP_SEEN_REPEAT_DIFF;
            sightings = known->sightings_in_frame + (known->sightings_in_frame != UINT32_MAX);
        } else if (framesSince == 1) {
            lookup.outcome = isSame ? EP_SEEN_PREVIOUS_SAME : EP_SEEN_PREVIOUS_DIFF;
            lookup.previous_published_address = known->published_address;
            lookup.previous_published_sequence = known->published_sequence;
            lookup.previous_sightings = known->sightings_in_frame;
        } else lookup.outcome = EP_SEEN_GAP;
    }
    if (lookup.outcome != EP_SEEN_LATE) {
        EpIdentityWay* entry = &set->way[chosen];
        entry->occupied = 1; entry->identity = identity; entry->frame = frame; entry->hash = hash; entry->sightings_in_frame = sightings;
        entry->published_address = 0; entry->published_sequence = 0;
    }
    set->most_recent_way = chosen;
    ep_unlock(&set->lock);
    return lookup;
}

static void ep_identity_note_published(EpIdentitySet* table, uint64_t identity, uint32_t frame, uint32_t address, uint64_t sequence)
{
    EpIdentitySet* set = &table[ep_identity_set_index(identity, EP_IDENTITY_SETS)];
    ep_lock(&set->lock);
    for (uint32_t way = 0; way < EP_TABLE_WAYS; way++) {
        EpIdentityWay* entry = &set->way[way];
        if (entry->occupied && entry->identity == identity && entry->frame == frame) { entry->published_address = address; entry->published_sequence = sequence; }
    }
    ep_unlock(&set->lock);
}

/* The content-keyed counter: a table keyed by (identity, hash) that holds the last frame tag the exact inputs were seen in and whether they were also seen
 * in the frame before it. A sighting is classified whatever its order and however many segments share the identity: it is a hit for an output cache that
 * keeps last frame's outputs when these inputs were seen for this identity in the previous frame. */
static EpContentLookup ep_content_observe(EpContentSet* table, uint64_t identity, uint64_t hash, uint32_t frame)
{
    EpContentSet* set = &table[ep_content_set_index(identity, hash, EP_CONTENT_SETS)];
    EpContentLookup lookup = { EP_CONTENT_NEVER, 0 };
    ep_lock(&set->lock);
    uint32_t chosen = EP_TABLE_WAYS;
    for (uint32_t way = 0; way < EP_TABLE_WAYS; way++) {
        const EpContentWay* entry = &set->way[way];
        if ((entry->flags & EP_CONTENT_FLAG_OCCUPIED) && entry->identity == identity && entry->hash == hash) chosen = way;
    }
    if (chosen == EP_TABLE_WAYS) {
        chosen = ep_victim_way(set->way[0].flags & EP_CONTENT_FLAG_OCCUPIED, set->way[1].flags & EP_CONTENT_FLAG_OCCUPIED, set->most_recent_way);
        lookup.evicted = (set->way[chosen].flags & EP_CONTENT_FLAG_OCCUPIED) != 0;
        EpContentWay* entry = &set->way[chosen];
        entry->identity = identity; entry->hash = hash; entry->frame = frame; entry->flags = EP_CONTENT_FLAG_OCCUPIED;
    } else {
        EpContentWay* entry = &set->way[chosen];
        const int32_t framesSince = (int32_t)(frame - entry->frame);
        const int isCarried = (entry->flags & EP_CONTENT_FLAG_CARRIED) != 0;
        if (framesSince < 0) lookup.outcome = EP_CONTENT_LATE;
        else if (framesSince == 0) lookup.outcome = isCarried ? EP_CONTENT_PREVIOUS_AGAIN : EP_CONTENT_FRAME_ONLY;
        else if (framesSince == 1) {
            lookup.outcome = EP_CONTENT_PREVIOUS_FIRST;
            entry->frame = frame; entry->flags = EP_CONTENT_FLAG_OCCUPIED | EP_CONTENT_FLAG_CARRIED;
        } else {
            lookup.outcome = EP_CONTENT_OLDER;
            entry->frame = frame; entry->flags = EP_CONTENT_FLAG_OCCUPIED;
        }
    }
    set->most_recent_way = chosen;
    ep_unlock(&set->lock);
    return lookup;
}

static uint64_t ep_identity_sum(const EpStats* stats, int kind, int outcome)
{
    uint64_t sum = 0;
    for (int cls = 0; cls < EP_CLASSES; cls++) sum += stats->identities[kind][cls][outcome];
    return sum;
}
static uint64_t ep_identity_first_sightings(const EpStats* stats, int kind)
{
    return ep_identity_sum(stats, kind, EP_SEEN_NEW) + ep_identity_sum(stats, kind, EP_SEEN_GAP) + ep_identity_sum(stats, kind, EP_SEEN_PREVIOUS_SAME) +
           ep_identity_sum(stats, kind, EP_SEEN_PREVIOUS_DIFF);
}
static uint64_t ep_identity_sightings(const EpStats* stats, int kind)
{
    return ep_identity_first_sightings(stats, kind) + ep_identity_sum(stats, kind, EP_SEEN_REPEAT_SAME) + ep_identity_sum(stats, kind, EP_SEEN_REPEAT_DIFF) +
           ep_identity_sum(stats, kind, EP_SEEN_LATE);
}
static uint64_t ep_content_sum(const EpStats* stats, int kind, int outcome)
{
    uint64_t sum = 0;
    for (int cls = 0; cls < EP_CLASSES; cls++) sum += stats->content[kind][cls][outcome];
    return sum;
}
static uint64_t ep_content_class_hits(const EpStats* stats, int kind, int cls)
{
    return stats->content[kind][cls][EP_CONTENT_PREVIOUS_FIRST] + stats->content[kind][cls][EP_CONTENT_PREVIOUS_AGAIN];
}
static uint64_t ep_content_class_sightings(const EpStats* stats, int kind, int cls)
{
    uint64_t sum = 0;
    for (int outcome = 0; outcome < EP_CONTENT_OUTCOMES; outcome++)
        if (outcome != EP_CONTENT_LATE) sum += stats->content[kind][cls][outcome];
    return sum;
}
static uint64_t ep_content_hits(const EpStats* stats, int kind)
{
    return ep_content_sum(stats, kind, EP_CONTENT_PREVIOUS_FIRST) + ep_content_sum(stats, kind, EP_CONTENT_PREVIOUS_AGAIN);
}
static uint64_t ep_content_sightings(const EpStats* stats, int kind)
{
    uint64_t sum = 0;
    for (int cls = 0; cls < EP_CLASSES; cls++) sum += ep_content_class_sightings(stats, kind, cls);
    return sum;
}
static double ep_percent(uint64_t part, uint64_t whole) { return whole ? EP_PERCENT * (double)part / (double)whole : 0.0; }
static double ep_ratio(uint64_t part, uint64_t whole) { return whole ? (double)part / (double)whole : 0.0; }

static void ep_stats_subtract(EpStats* out, const EpStats* later, const EpStats* earlier)
{
    const uint64_t* a = (const uint64_t*)later; const uint64_t* b = (const uint64_t*)earlier; uint64_t* o = (uint64_t*)out;
    memset(out, 0, sizeof *out);
    for (size_t i = 0; i < EP_STATS_WORDS; i++) o[i] = a[i] - b[i];
}
static void ep_stats_accumulate(EpStats* total, const EpStats* thread)
{
    const uint64_t* in = (const uint64_t*)thread; uint64_t* o = (uint64_t*)total;
    for (size_t i = 0; i < EP_STATS_WORDS; i++) o[i] += __atomic_load_n(&in[i], __ATOMIC_RELAXED);
}

static const char* const k_ep_identity_names[EP_IDENTITY_KINDS] = {
    "config identity (configuration address)", "segment identity (index, vertex, skin weights and table addresses)",
    "instance identity (segment identity and the matrix palette source addresses of the job's DMA list)" };
static const char* const k_ep_content_names[EP_IDENTITY_KINDS] = { "config identity", "segment identity (the decision number)", "instance identity" };

#ifdef __SWITCH__
#include "edge223_stamp_probe.h"
#endif

static int ep_format_line(char* out, size_t size, const EpStats* s, uint64_t frames)
{
    const uint64_t segments = s->segments[EP_CLASS_GPU] + s->segments[EP_CLASS_CPU] + s->segments[EP_CLASS_BLEND];
    const uint64_t frameDivisor = frames ? frames : 1;
    const uint64_t vertexHit = s->keys[EP_KEY_VERTEX][EP_KEY_HIT], vertexStale = s->keys[EP_KEY_VERTEX][EP_KEY_STALE], vertexNew = s->keys[EP_KEY_VERTEX][EP_KEY_NEW];
    const uint64_t indexHit = s->keys[EP_KEY_INDEX][EP_KEY_HIT], indexStale = s->keys[EP_KEY_INDEX][EP_KEY_STALE], indexNew = s->keys[EP_KEY_INDEX][EP_KEY_NEW];
    return snprintf(out, size,
                    "[edge-probe] segs %llu/f (gpu %llu, cpu %llu, blend %llu); vtx key hit %llu stale %llu new %llu (%.1f%% hit); "
                    "idx key hit %llu stale %llu new %llu (%.1f%%); a key seen again in the same frame counts as a hit; probe %.1f ms",
                    (unsigned long long)(segments / frameDivisor), (unsigned long long)s->segments[EP_CLASS_GPU],
                    (unsigned long long)s->segments[EP_CLASS_CPU], (unsigned long long)s->segments[EP_CLASS_BLEND],
                    (unsigned long long)vertexHit, (unsigned long long)vertexStale, (unsigned long long)vertexNew,
                    ep_percent(vertexHit, vertexHit + vertexStale + vertexNew), (unsigned long long)indexHit, (unsigned long long)indexStale,
                    (unsigned long long)indexNew, ep_percent(indexHit, indexHit + indexStale + indexNew), (double)s->probe_ns / EP_NS_PER_MS);
}

static int ep_format_evictions(char* out, size_t size, const EpStats* s)
{
    uint64_t identity = 0, content = 0;
    for (int kind = 0; kind < EP_IDENTITY_KINDS; kind++) { identity += s->evictions[EP_EVICTED_IDENTITY + kind]; content += s->evictions[EP_EVICTED_CONTENT + kind]; }
    return snprintf(out, size,
                    "[edge-probe] table evictions (2-way tables; a key, identity or content entry that comes back after its eviction counts as new, so the hit, "
                    "stale, previous-frame and content hit counts are low by at most these): vtx key %llu, idx key %llu, identity tables %llu (config %llu, "
                    "segment %llu, instance %llu), content tables %llu (config %llu, segment %llu, instance %llu)",
                    (unsigned long long)s->evictions[EP_EVICTED_VERTEX_KEY], (unsigned long long)s->evictions[EP_EVICTED_INDEX_KEY], (unsigned long long)identity,
                    (unsigned long long)s->evictions[EP_EVICTED_IDENTITY + EP_IDENTITY_CONFIG], (unsigned long long)s->evictions[EP_EVICTED_IDENTITY + EP_IDENTITY_SEGMENT],
                    (unsigned long long)s->evictions[EP_EVICTED_IDENTITY + EP_IDENTITY_INSTANCE], (unsigned long long)content,
                    (unsigned long long)s->evictions[EP_EVICTED_CONTENT + EP_IDENTITY_CONFIG], (unsigned long long)s->evictions[EP_EVICTED_CONTENT + EP_IDENTITY_SEGMENT],
                    (unsigned long long)s->evictions[EP_EVICTED_CONTENT + EP_IDENTITY_INSTANCE]);
}

static int ep_format_census(char* out, size_t size, const EpStats* s, uint64_t frames)
{
    const uint64_t frameDivisor = frames ? frames : 1;
    const uint64_t configFirsts = ep_identity_first_sightings(s, EP_IDENTITY_CONFIG), segmentFirsts = ep_identity_first_sightings(s, EP_IDENTITY_SEGMENT);
    const uint64_t instanceFirsts = ep_identity_first_sightings(s, EP_IDENTITY_INSTANCE);
    return snprintf(out, size,
                    "[edge-probe] frames %llu (the frame tag is the PPU flip-request count when the segment begins: an Edge job that runs after its frame's flip "
                    "request is counted in the next frame, so some same-frame repeats count as previous-frame comparisons); distinct identities per frame: config "
                    "%.1f, segment %.1f, instance %.1f; sightings per identity per frame: config %.2f, segment %.2f, instance %.2f (about 1 means the identity "
                    "names one segment; more means several segments, or passes, share it)",
                    (unsigned long long)frames, (double)configFirsts / (double)frameDivisor, (double)segmentFirsts / (double)frameDivisor,
                    (double)instanceFirsts / (double)frameDivisor, ep_ratio(ep_identity_sightings(s, EP_IDENTITY_CONFIG), configFirsts),
                    ep_ratio(ep_identity_sightings(s, EP_IDENTITY_SEGMENT), segmentFirsts), ep_ratio(ep_identity_sightings(s, EP_IDENTITY_INSTANCE), instanceFirsts));
}

static int ep_format_content(char* out, size_t size, const EpStats* s, int kind)
{
    const uint64_t hits = ep_content_hits(s, kind);
    const uint64_t sightings = kind == EP_IDENTITY_SEGMENT
        ? s->segments[EP_CLASS_GPU] + s->segments[EP_CLASS_CPU] + s->segments[EP_CLASS_BLEND]
        : ep_content_sightings(s, kind);
    const uint64_t first = ep_content_sum(s, kind, EP_CONTENT_PREVIOUS_FIRST), again = ep_content_sum(s, kind, EP_CONTENT_PREVIOUS_AGAIN);
    const uint64_t gpuHits = ep_content_class_hits(s, kind, EP_CLASS_GPU), gpuSightings = ep_content_class_sightings(s, kind, EP_CLASS_GPU);
    const uint64_t cpuHits = ep_content_class_hits(s, kind, EP_CLASS_CPU), cpuSightings = ep_content_class_sightings(s, kind, EP_CLASS_CPU);
    const uint64_t blendHits = ep_content_class_hits(s, kind, EP_CLASS_BLEND), blendSightings = ep_content_class_sightings(s, kind, EP_CLASS_BLEND);
    return snprintf(out, size,
                    "[edge-probe] previous-frame hit rate of an output cache that keeps last frame's outputs, keyed by %s and the inputs hash: %.1f%% (hit %llu of "
                    "%llu sightings: first sighting in the frame %llu, again in the frame %llu; by class: gpu %llu of %llu (%.1f%%), cpu %llu of %llu (%.1f%%), "
                    "blend %llu of %llu (%.1f%%)); misses: never seen or evicted %llu, last seen 2 or more frames ago %llu, seen earlier in this frame only %llu; "
                    "older frame tag %llu",
                    k_ep_content_names[kind], ep_percent(hits, sightings), (unsigned long long)hits, (unsigned long long)sightings, (unsigned long long)first,
                    (unsigned long long)again, (unsigned long long)gpuHits, (unsigned long long)gpuSightings, ep_percent(gpuHits, gpuSightings),
                    (unsigned long long)cpuHits, (unsigned long long)cpuSightings, ep_percent(cpuHits, cpuSightings), (unsigned long long)blendHits,
                    (unsigned long long)blendSightings, ep_percent(blendHits, blendSightings), (unsigned long long)ep_content_sum(s, kind, EP_CONTENT_NEVER),
                    (unsigned long long)ep_content_sum(s, kind, EP_CONTENT_OLDER), (unsigned long long)ep_content_sum(s, kind, EP_CONTENT_FRAME_ONLY),
                    (unsigned long long)ep_content_sum(s, kind, EP_CONTENT_LATE));
}

static int ep_format_identity(char* out, size_t size, const EpStats* s, int kind)
{
    const uint64_t firsts = ep_identity_first_sightings(s, kind);
    const uint64_t same = ep_identity_sum(s, kind, EP_SEEN_PREVIOUS_SAME), diff = ep_identity_sum(s, kind, EP_SEEN_PREVIOUS_DIFF);
    const uint64_t repeatSame = ep_identity_sum(s, kind, EP_SEEN_REPEAT_SAME), repeatDiff = ep_identity_sum(s, kind, EP_SEEN_REPEAT_DIFF);
    const uint64_t singleSame = s->singles[kind][EP_SINGLE_SAME], singleDiff = s->singles[kind][EP_SINGLE_DIFF];
    return snprintf(out, size,
                    "[edge-probe] %s, first sighting in a frame compared with the previous frame's LAST sighting of that identity (this pair is not a reuse rate "
                    "when several segments share the identity): new %llu, not in the previous frame %llu, previous frame same %llu (gpu %llu, cpu %llu, blend %llu) "
                    "diff %llu (%.1f%% same of those seen in the previous frame, %.1f%% of all first sightings); first sightings whose identity had exactly one "
                    "sighting in the previous frame %llu of %llu (%.1f%%), for those same %llu diff %llu; repeats within a frame: same %llu diff %llu (%.1f%% same); "
                    "older frame tag %llu",
                    k_ep_identity_names[kind], (unsigned long long)ep_identity_sum(s, kind, EP_SEEN_NEW), (unsigned long long)ep_identity_sum(s, kind, EP_SEEN_GAP),
                    (unsigned long long)same, (unsigned long long)s->identities[kind][EP_CLASS_GPU][EP_SEEN_PREVIOUS_SAME],
                    (unsigned long long)s->identities[kind][EP_CLASS_CPU][EP_SEEN_PREVIOUS_SAME],
                    (unsigned long long)s->identities[kind][EP_CLASS_BLEND][EP_SEEN_PREVIOUS_SAME], (unsigned long long)diff, ep_percent(same, same + diff),
                    ep_percent(same, firsts), (unsigned long long)(singleSame + singleDiff), (unsigned long long)firsts, ep_percent(singleSame + singleDiff, firsts),
                    (unsigned long long)singleSame, (unsigned long long)singleDiff, (unsigned long long)repeatSame, (unsigned long long)repeatDiff,
                    ep_percent(repeatSame, repeatSame + repeatDiff), (unsigned long long)ep_identity_sum(s, kind, EP_SEEN_LATE));
}

static int ep_format_detail(char* out, size_t size, const EpStats* s)
{
    return snprintf(out, size,
                    "[edge-probe] segment identity, previous frame same and a published previous output: Edge GPU item alive %llu, revoked or recycled %llu; "
                    "previous frame same, previous output not on the GPU %llu; keys unavailable %llu; segments unfinished %llu; Edge GPU table lookups by "
                    "the probe %llu (not part of the [edge-gpu] finds); hash scope: view words hashed for %llu segments (mesh_trim culling on), blend weight "
                    "hashed for %llu segments, descriptor or view parts outside the store %llu, instance identity unavailable %llu",
                    (unsigned long long)s->item_alive, (unsigned long long)s->item_gone, (unsigned long long)s->item_not_published,
                    (unsigned long long)s->keys_unavailable, (unsigned long long)s->unfinished, (unsigned long long)s->item_lookups,
                    (unsigned long long)s->views_hashed, (unsigned long long)s->blend_hashed, (unsigned long long)s->parts_missing,
                    (unsigned long long)s->instance_unavailable);
}

static void ep_report(int isFinal)
{
    char line[EP_REPORT_LINE_BYTES];
    EpStats total, delta;
    memset(&total, 0, sizeof total);
    pthread_mutex_lock(&g_ep_report_lock);
    for (int i = 0; i < EP_MAX_SLOTS; i++) ep_stats_accumulate(&total, &g_ep_stats[i]);
    ep_stats_subtract(&delta, &total, &g_ep_reported);
    const uint64_t frameNow = cellGcm_flip_request_count();
    const uint64_t frames = frameNow - g_ep_reported_frames;
    g_ep_reported = total;
    g_ep_reported_frames = frameNow;
    pthread_mutex_unlock(&g_ep_report_lock);
    const uint64_t segments = delta.segments[EP_CLASS_GPU] + delta.segments[EP_CLASS_CPU] + delta.segments[EP_CLASS_BLEND];
    if (isFinal && !segments) return;
    ep_format_line(line, sizeof line, &delta, frames);
    fprintf(stderr, "%s\n", line);
#ifdef __SWITCH__
    ep_stamp_report(&delta, frameNow);
#endif
    fprintf(stderr, "[edge-probe] frame %llu, incomplete segments %llu (excluded from reuse hits)\n",
            (unsigned long long)frameNow, (unsigned long long)delta.incomplete_segments);
    ep_format_evictions(line, sizeof line, &delta);
    fprintf(stderr, "%s\n", line);
    ep_format_census(line, sizeof line, &delta, frames);
    fprintf(stderr, "%s\n", line);
    for (int kind = 0; kind < EP_IDENTITY_KINDS; kind++) {
        ep_format_content(line, sizeof line, &delta, kind);
        fprintf(stderr, "%s\n", line);
    }
    for (int kind = 0; kind < EP_IDENTITY_KINDS; kind++) {
        ep_format_identity(line, sizeof line, &delta, kind);
        fprintf(stderr, "%s\n", line);
    }
    ep_format_detail(line, sizeof line, &delta);
    fprintf(stderr, "%s\n", line);
}

static void* ep_allocate_zeroed(size_t bytes)
{
    void* memory = _aligned_malloc(bytes, EP_STATS_ALIGNMENT);
    if (memory) memset(memory, 0, bytes);
    return memory;
}

/* 0 when a table could not be allocated: the probe then stays off */
static size_t ep_allocate_tables(void)
{
    size_t bytes = 0;
    if (!g_ep_decode_table && !(g_ep_decode_table = (EpDecodeSet*)ep_allocate_zeroed(sizeof(EpDecodeSet) * EP_DECODE_SETS))) return 0;
    bytes += sizeof(EpDecodeSet) * EP_DECODE_SETS;
#ifdef __SWITCH__
    if (!g_ep_stamp_table &&
        !(g_ep_stamp_table = (EpStampSet*)ep_allocate_zeroed(sizeof(EpStampSet) * EP_DECODE_SETS))) return 0;
    bytes += sizeof(EpStampSet) * EP_DECODE_SETS;
#endif
    for (int kind = 0; kind < EP_IDENTITY_KINDS; kind++) {
        if (!g_ep_identity_tables[kind] && !(g_ep_identity_tables[kind] = (EpIdentitySet*)ep_allocate_zeroed(sizeof(EpIdentitySet) * EP_IDENTITY_SETS))) return 0;
        if (!g_ep_content_tables[kind] && !(g_ep_content_tables[kind] = (EpContentSet*)ep_allocate_zeroed(sizeof(EpContentSet) * EP_CONTENT_SETS))) return 0;
        bytes += sizeof(EpIdentitySet) * EP_IDENTITY_SETS + sizeof(EpContentSet) * EP_CONTENT_SETS;
    }
    if (!g_ep_stats && !(g_ep_stats = (EpStats*)ep_allocate_zeroed(sizeof(EpStats) * EP_MAX_SLOTS))) return 0;
    return bytes + sizeof(EpStats) * EP_MAX_SLOTS;
}

static void ep_init(void)
{
    const char* setting = getenv("PS3_EDGE_PROBE");
    int mode = setting && setting[0] == '1' ? EP_MODE_COUNTERS : EP_MODE_OFF;
    if (mode == EP_MODE_COUNTERS) {
        const size_t bytes = ep_allocate_tables();
        if (!bytes) {
            fprintf(stderr, "[edge-probe] PS3_EDGE_PROBE=1: the counter tables could not be allocated, probe off\n");
            mode = EP_MODE_OFF;
        } else {
            fprintf(stderr, "[edge-probe] PS3_EDGE_PROBE=1: counters on; mesh_trim culling %s at first use (%s); counter tables %zu KiB, allocated now\n",
                    edge_cull_trim_off() ? "off" : "on",
                    edge_cull_trim_off() ? "the job takes its no-cull path, so the view words are not hashed" : "the job culls by the view, so the view words are hashed",
                    bytes / EP_BYTES_PER_KIB);
            __atomic_store_n(&g_ep_next_report_ns, em_clock_ns() + EP_REPORT_INTERVAL_NS, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&g_ep_mode, mode, __ATOMIC_RELEASE);
}
static pthread_once_t g_ep_once = PTHREAD_ONCE_INIT;
static inline int ep_is_off(void)
{
    int mode = __atomic_load_n(&g_ep_mode, __ATOMIC_ACQUIRE);
    if (EP_UNLIKELY(mode == EP_MODE_UNREAD)) {
        pthread_once(&g_ep_once, ep_init);
        mode = __atomic_load_n(&g_ep_mode, __ATOMIC_ACQUIRE);
    }
    return mode != EP_MODE_COUNTERS;
}
static void ep_report_at_exit(void)
{
    if (__atomic_load_n(&g_ep_mode, __ATOMIC_ACQUIRE) == EP_MODE_COUNTERS) ep_report(1);
}
static EpStats* ep_thread_stats(void)
{
    if (EP_UNLIKELY(!t_ep_stats)) {
        const int slot = __atomic_fetch_add(&g_ep_stats_slots, 1, __ATOMIC_RELAXED);
        t_ep_stats = &g_ep_stats[slot < EP_MAX_SLOTS ? slot : EP_MAX_SLOTS - 1];
    }
    return t_ep_stats;
}
static void ep_report_if_due(uint64_t now)
{
    uint64_t due = __atomic_load_n(&g_ep_next_report_ns, __ATOMIC_RELAXED);
    if (now < due) return;
    if (__atomic_compare_exchange_n(&g_ep_next_report_ns, &due, now + EP_REPORT_INTERVAL_NS, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) ep_report(0);
}

typedef struct { uint32_t address, length; uint64_t hash; int available; } EpInput;
typedef struct { uint32_t local_store_address, bytes; } EpPart;
typedef struct {
    int armed, blend, observed, incomplete;
    uint32_t frame, record_quad;
    const uint8_t* local_store;
    int has_identity[EP_IDENTITY_KINDS];
    uint64_t identity[EP_IDENTITY_KINDS];
    uint64_t hash, blend_hash;
    uint64_t sequence_before;
} EpSegment;
static _Thread_local EpSegment t_ep_segment;

static inline int ep_ls_range_ok(uint32_t address, uint32_t length) { return address <= SPU_LS_SIZE && length <= SPU_LS_SIZE - address; }
static inline uint32_t ep_read_halfword(const uint8_t* ls, uint32_t address) { return (uint32_t)ls[address] << EP_BITS_PER_BYTE | ls[address + 1]; }

#define EP_PART_COUNT(parts) (sizeof(parts) / sizeof((parts)[0]))

static EpInput ep_hash_parts(const uint8_t* ls, uint32_t guestAddress, const EpPart* parts, size_t partCount)
{
    EpInput input = { guestAddress, 0, EP_HASH_SEED, 0 };
    for (size_t i = 0; i < partCount; i++) {
        if (!parts[i].bytes) continue;
        if (!ep_ls_range_ok(parts[i].local_store_address, parts[i].bytes)) { input.available = 0; return input; }
        input.hash = em_hash_bytes(input.hash, ls + parts[i].local_store_address, parts[i].bytes);
        input.length += parts[i].bytes;
    }
    input.available = input.length != 0;
    return input;
}

static EpInput ep_read_vertex_input(const uint8_t* ls, uint32_t configuration, uint32_t descriptor)
{
    const uint32_t firstBytes = be32(ls + configuration + EP_CONFIG_INDEX_AND_VERTEX1_BYTES_OFFSET) & EP_CONFIG_LOW_HALF_MASK;
    const uint32_t secondBytes = be32(ls + configuration + EP_CONFIG_VERTEX2_BYTES_OFFSET) >> EP_CONFIG_HIGH_HALF_SHIFT;
    const uint32_t secondAddress = be32(ls + descriptor + EP_DESCRIPTOR_VERTEX2_OFFSET);
    const EpPart parts[] = { { be32(ls + descriptor + EP_DESCRIPTOR_VERTEX1_OFFSET), firstBytes }, { secondAddress, secondAddress ? secondBytes : 0 } };
    return ep_hash_parts(ls, be32(ls + configuration + EP_CONFIG_VERTEX1_EA_OFFSET), parts, EP_PART_COUNT(parts));
}

static EpInput ep_read_index_input(const uint8_t* ls, uint32_t configuration, uint32_t descriptor)
{
    const uint32_t bytes = be32(ls + configuration + EP_CONFIG_INDEX_AND_VERTEX1_BYTES_OFFSET) >> EP_CONFIG_HIGH_HALF_SHIFT;
    const EpPart parts[] = { { be32(ls + descriptor + EP_DESCRIPTOR_INDEX_OFFSET), bytes } };
    return ep_hash_parts(ls, be32(ls + configuration + EP_CONFIG_INDEX_EA_OFFSET), parts, EP_PART_COUNT(parts));
}

static uint32_t ep_palette_bytes(const uint8_t* ls, uint32_t configuration, uint32_t jobContext)
{
    const uint32_t word0 = be32(ls + jobContext), word1 = be32(ls + jobContext + EP_JOB_FORMAT_OFFSET);
    const uint32_t type = (word1 >> EP_SKIN_TYPE_SHIFT) & EP_SKIN_TYPE_MASK, format = word1 & EP_SKIN_FORMAT_MASK;
    const uint32_t bytesA = ep_read_halfword(ls, configuration + EP_CONFIG_PALETTE_BYTES_A_OFFSET);
    const uint32_t bytesB = ep_read_halfword(ls, configuration + EP_CONFIG_PALETTE_BYTES_B_OFFSET);
    const uint32_t matrices = (bytesA + bytesB) / EP_PALETTE_MATRIX_BYTES;
    const int hasBody = !((word0 >> EP_JOB_FLAGS_SHIFT) & EP_SKIN_NO_BODY_FLAG) && matrices && type;
    const int isWide = format >= EP_SKIN_FORMAT_WIDE_FIRST && format <= EP_SKIN_FORMAT_WIDE_LAST;
    return hasBody ? matrices * (isWide ? EP_PALETTE_STRIDE_WIDE : EP_PALETTE_MATRIX_BYTES) : 0;
}

static int ep_pointers_ok(uint32_t recordQuad, uint32_t configuration, uint32_t descriptor, uint32_t jobContext)
{
    return ep_ls_range_ok(recordQuad, EP_RECORD_BYTES) && ep_ls_range_ok(configuration, EP_CONFIG_BYTES) &&
           ep_ls_range_ok(descriptor, EP_DESCRIPTOR_BYTES) && ep_ls_range_ok(jobContext, EP_JOB_CONTEXT_WORDS_BYTES);
}

static void ep_note_decode_key(EpStats* stats, int kind, const EpInput* input)
{
    int evictedKind;
    if (!input->available) { EP_ADD(stats->keys_unavailable, 1); return; }
    const int result = ep_decode_table_observe(g_ep_decode_table, (uint32_t)kind, input->address, input->length, input->hash, &evictedKind);
    EP_ADD(stats->keys[kind][result], 1);
    if (evictedKind != EP_NO_EVICTION) EP_ADD(stats->evictions[evictedKind], 1);
}

static uint64_t ep_segment_identity(const uint8_t* ls, uint32_t configuration)
{
    const uint32_t words[EP_SEGMENT_IDENTITY_WORDS] = {
        be32(ls + configuration + EP_CONFIG_INDEX_EA_OFFSET), be32(ls + configuration + EP_CONFIG_VERTEX1_EA_OFFSET),
        be32(ls + configuration + EP_CONFIG_VERTEX2_EA_OFFSET), be32(ls + configuration + EP_CONFIG_SKIN_WEIGHTS_EA_OFFSET),
        be32(ls + configuration + EP_CONFIG_PALETTE_EA_OFFSET) };
    return em_hash_bytes(EP_IDENTITY_SEED, (const uint8_t*)words, sizeof words);
}

/* The matrix palette of a segment is a per-instance guest buffer. Its source addresses are in the job's second DMA list (control words at descriptor +
 * 0x90, elements of size and guest address from +0xA0): the elements strictly between the index stream's and the skin weights' element. 0 = the list does
 * not have that shape. The layout was read from 168 segments (T/replay/analyze_explore.py) and is checked here, not trusted. */
static int ep_instance_identity(const uint8_t* ls, uint32_t configuration, uint32_t descriptor, uint64_t segmentIdentity, uint64_t* identity)
{
    if (!ep_ls_range_ok(descriptor, EP_DESCRIPTOR_LISTS_BYTES)) return 0;
    const uint32_t count = be32(ls + descriptor + EP_DESCRIPTOR_PALETTE_LIST_COUNT_OFFSET);
    if (!count || count > EP_DMA_LIST_MAX_ELEMENTS) return 0;
    const uint8_t* elements = ls + descriptor + EP_DESCRIPTOR_PALETTE_LIST_ELEMENTS_OFFSET;
    const uint32_t indexAddress = be32(ls + configuration + EP_CONFIG_INDEX_EA_OFFSET), weightsAddress = be32(ls + configuration + EP_CONFIG_SKIN_WEIGHTS_EA_OFFSET);
    uint32_t indexElement = count, weightsElement = count;
    for (uint32_t element = count; element-- > 0;) {
        const uint32_t address = be32(elements + element * EP_DMA_ELEMENT_BYTES + EP_WORD_BYTES);
        if (address == indexAddress) indexElement = element;
        if (address == weightsAddress) weightsElement = element;
    }
    if (indexElement >= count || weightsElement >= count || indexElement >= weightsElement) return 0;
    uint64_t hash = em_hash_bytes(EP_INSTANCE_SEED, (const uint8_t*)&segmentIdentity, sizeof segmentIdentity);
    for (uint32_t element = indexElement + 1; element < weightsElement; element++) hash = em_hash_bytes(hash, elements + element * EP_DMA_ELEMENT_BYTES, EP_DMA_ELEMENT_BYTES);
    *identity = hash;
    return 1;
}

static uint64_t ep_hash_span(uint64_t hash, const uint8_t* ls, uint32_t from, uint32_t to, uint32_t maxBytes, int* isMissing)
{
    if (to < from || to - from > maxBytes || !ep_ls_range_ok(from, to - from)) { *isMissing = 1; return hash; }
    return em_hash_bytes(hash, ls + from, to - from);
}

/* the parts of the descriptor that ep_read_vertex_input, ep_read_index_input and the palette do not cover: the header (descriptor words 0 and 4 up to the
 * index), the skin indexes and weights (word 16 up to the vertex stream), and the tail the second DMA list delivers after the vertex streams */
static uint64_t ep_hash_descriptor_parts(uint64_t hash, const uint8_t* ls, uint32_t descriptor, int* isMissing)
{
    const uint32_t headerFirst = be32(ls + descriptor + EP_DESCRIPTOR_HEADER_OFFSET), headerSecond = be32(ls + descriptor + EP_WORD_BYTES);
    hash = ep_hash_span(hash, ls, headerFirst < headerSecond ? headerFirst : headerSecond, be32(ls + descriptor + EP_DESCRIPTOR_HEADER_END_OFFSET),
                        EP_PART_MAX_BYTES, isMissing);
    hash = ep_hash_span(hash, ls, be32(ls + descriptor + EP_DESCRIPTOR_WEIGHTS_OFFSET), be32(ls + descriptor + EP_DESCRIPTOR_VERTEX1_OFFSET), EP_PART_MAX_BYTES,
                        isMissing);
    if (!ep_ls_range_ok(descriptor, EP_DESCRIPTOR_LISTS_BYTES)) { *isMissing = 1; return hash; }
    return ep_hash_span(hash, ls, be32(ls + descriptor + EP_DESCRIPTOR_TAIL_OFFSET), be32(ls + descriptor + EP_DESCRIPTOR_TAIL_LIST_END_OFFSET), EP_TAIL_MAX_BYTES,
                        isMissing);
}

static uint64_t ep_segment_hash(const uint8_t* ls, uint32_t configuration, uint32_t descriptor, uint32_t jobContext, const EpInput* vertex, const EpInput* index,
                                int isViewHashed, int* isMissing)
{
    const uint32_t paletteAddress = be32(ls + descriptor + EP_DESCRIPTOR_PALETTE_OFFSET) & LSQ;
    const uint32_t paletteBytes = ep_palette_bytes(ls, configuration, jobContext);
    uint64_t hash = em_hash_bytes(EP_HASH_SEED, ls + configuration, EP_CONFIG_BYTES);
    if (paletteBytes) {
        if (ep_ls_range_ok(paletteAddress, paletteBytes)) hash = em_hash_bytes(hash, ls + paletteAddress, paletteBytes);
        else *isMissing = 1;
    }
    hash = em_hash_bytes(hash, ls + jobContext, EP_JOB_CONTEXT_WORDS_BYTES);
    hash = ep_hash_descriptor_parts(hash, ls, descriptor, isMissing);
    if (isViewHashed) hash = ep_hash_span(hash, ls, jobContext + EP_JOB_VIEW_OFFSET, jobContext + EP_JOB_VIEW_OFFSET + EP_JOB_VIEW_BYTES, EP_JOB_VIEW_BYTES, isMissing);
    const uint64_t inputHashes[EP_KEY_KINDS] = { vertex->hash, index->hash };
    return em_hash_bytes(hash, (const uint8_t*)inputHashes, sizeof inputHashes);
}

static void ep_note_previous_output(EpStats* stats, const EpIdentityLookup* lookup)
{
    spu_egpu_item previous;
    if (!lookup->previous_published_sequence) { EP_ADD(stats->item_not_published, 1); return; }
    EP_ADD(stats->item_lookups, 1);
    if (spu_egpu_peek(lookup->previous_published_address, &previous) && previous.seq == lookup->previous_published_sequence) EP_ADD(stats->item_alive, 1);
    else EP_ADD(stats->item_gone, 1);
}

static void ep_note_inputs(EpStats* stats, EpSegment* segment, const uint8_t* ls, uint32_t recordQuad, uint32_t configuration, uint32_t descriptor,
                           uint32_t jobContext, const EpInput* vertex, const EpInput* index)
{
    const int isViewHashed = !edge_cull_trim_off();
    int isMissing = 0;
    segment->hash = ep_segment_hash(ls, configuration, descriptor, jobContext, vertex, index, isViewHashed, &isMissing);
    EP_ADD(stats->views_hashed, isViewHashed);
    EP_ADD(stats->parts_missing, isMissing);
    segment->incomplete = isMissing || !vertex->available || !index->available;
    segment->identity[EP_IDENTITY_CONFIG] = be32(ls + recordQuad + EP_RECORD_CONFIG_EA_OFFSET);
    segment->identity[EP_IDENTITY_SEGMENT] = ep_segment_identity(ls, configuration);
    segment->has_identity[EP_IDENTITY_CONFIG] = segment->has_identity[EP_IDENTITY_SEGMENT] = 1;
    segment->has_identity[EP_IDENTITY_INSTANCE] =
        ep_instance_identity(ls, configuration, descriptor, segment->identity[EP_IDENTITY_SEGMENT], &segment->identity[EP_IDENTITY_INSTANCE]);
    EP_ADD(stats->instance_unavailable, !segment->has_identity[EP_IDENTITY_INSTANCE]);
    segment->observed = 1;
}

/* the segment ends: every identity is looked up with the final hash (the blend weight is in it for a blend segment) */
static void ep_note_identities(EpStats* stats, EpSegment* segment, int cls)
{
    const uint64_t hash = segment->blend ? em_hash_bytes(segment->hash, (const uint8_t*)&segment->blend_hash, sizeof segment->blend_hash) : segment->hash;
    for (int kind = 0; kind < EP_IDENTITY_KINDS; kind++) {
        if (!segment->has_identity[kind]) continue;
        const EpIdentityLookup lookup = ep_identity_observe(g_ep_identity_tables[kind], segment->identity[kind], segment->frame, hash);
        EP_ADD(stats->identities[kind][cls][lookup.outcome], 1);
        EP_ADD(stats->evictions[EP_EVICTED_IDENTITY + kind], lookup.evicted);
        if ((lookup.outcome == EP_SEEN_PREVIOUS_SAME || lookup.outcome == EP_SEEN_PREVIOUS_DIFF) && lookup.previous_sightings == 1)
            EP_ADD(stats->singles[kind][lookup.outcome == EP_SEEN_PREVIOUS_SAME ? EP_SINGLE_SAME : EP_SINGLE_DIFF], 1);
        if (kind == EP_IDENTITY_SEGMENT && lookup.outcome == EP_SEEN_PREVIOUS_SAME) ep_note_previous_output(stats, &lookup);
        if (!segment->incomplete) {
            const EpContentLookup content = ep_content_observe(g_ep_content_tables[kind], segment->identity[kind], hash, segment->frame);
            EP_ADD(stats->content[kind][cls][content.outcome], 1);
            EP_ADD(stats->evictions[EP_EVICTED_CONTENT + kind], content.evicted);
        }
    }
}

static __attribute__((noinline)) void edge_probe_segment_begin(spu_context* ctx, uint32_t recordQuad, uint32_t configuration, uint32_t descriptor,
                                                               uint32_t jobContext)
{
    if (ep_is_off()) return;
    const uint64_t startNs = em_clock_ns();
    EpStats* stats = ep_thread_stats();
    EpSegment* segment = &t_ep_segment;
    if (segment->armed) EP_ADD(stats->unfinished, 1);
    memset(segment, 0, sizeof *segment);
    segment->frame = cellGcm_flip_request_count();
    const uint8_t* ls = ctx->ls;
    segment->local_store = ls;
    segment->record_quad = recordQuad;
    if (ep_pointers_ok(recordQuad, configuration, descriptor, jobContext)) {
        const EpInput vertex = ep_read_vertex_input(ls, configuration, descriptor);
        const EpInput index = ep_read_index_input(ls, configuration, descriptor);
        ep_note_decode_key(stats, EP_KEY_VERTEX, &vertex);
        ep_note_decode_key(stats, EP_KEY_INDEX, &index);
#ifdef __SWITCH__
        const uint32_t first_bytes = be32(ls + configuration + EP_CONFIG_INDEX_AND_VERTEX1_BYTES_OFFSET) & EP_CONFIG_LOW_HALF_MASK;
        const uint32_t second_bytes = be32(ls + descriptor + EP_DESCRIPTOR_VERTEX2_OFFSET) && vertex.length >= first_bytes
            ? vertex.length - first_bytes : 0;
        const uint32_t second_ea = second_bytes ? be32(ls + configuration + EP_CONFIG_VERTEX2_EA_OFFSET) : 0;
        ep_stamp_observe(stats, EP_KEY_VERTEX, vertex.address, vertex.available ? first_bytes : 0, second_ea, second_bytes, vertex.hash);
        ep_stamp_observe(stats, EP_KEY_INDEX, index.address, index.available ? index.length : 0, 0, 0, index.hash);
#endif
        ep_note_inputs(stats, segment, ls, recordQuad, configuration, descriptor, jobContext, &vertex, &index);
    } else {
        EP_ADD(stats->keys_unavailable, EP_KEY_KINDS);
#ifdef __SWITCH__
        EP_ADD(stats->stamp_lookups[EP_KEY_VERTEX], 1);
        EP_ADD(stats->stamp_lookups[EP_KEY_INDEX], 1);
#endif
    }
    segment->sequence_before = t_eg.pseq;
    segment->armed = 1;
    const uint64_t endNs = em_clock_ns();
    EP_ADD(stats->probe_ns, endNs - startNs);
    if (!(++t_ep_calls & EP_CLOCK_CHECK_MASK)) ep_report_if_due(endNs);
}

/* 0x41F8 reads the job context's count (J+8, a halfword of configuration word 2), the two stream pointers J+0x5C and J+0x60 and the quads they point at,
 * which the decode and skinning stages made from the hashed inputs; its r4 is the half-float weight at record + 0x18, the one input nothing else covers */
static __attribute__((noinline)) void edge_probe_note_blend(void)
{
    if (ep_is_off()) return;
    EpSegment* segment = &t_ep_segment;
    segment->blend = 1;
    if (!segment->armed || !segment->observed) return;
    const uint8_t* weight = segment->local_store + segment->record_quad + EP_RECORD_BLEND_WEIGHT_OFFSET;
    segment->blend_hash = em_hash_bytes(EP_BLEND_SEED, weight, EP_HALFWORD_BYTES);
    EP_ADD(ep_thread_stats()->blend_hashed, 1);
}

static __attribute__((noinline)) void edge_probe_segment_end(void)
{
    if (ep_is_off()) return;
    EpSegment* segment = &t_ep_segment;
    if (!segment->armed) return;
    const uint64_t startNs = em_clock_ns();
    EpStats* stats = ep_thread_stats();
    const int isPublished = t_eg.pseq != segment->sequence_before;
    const int cls = isPublished ? EP_CLASS_GPU : segment->blend ? EP_CLASS_BLEND : EP_CLASS_CPU;
    EP_ADD(stats->segments[cls], 1);
    EP_ADD(stats->incomplete_segments, !segment->observed || segment->incomplete);
    if (segment->observed) {
        ep_note_identities(stats, segment, cls);
        if (isPublished) ep_identity_note_published(g_ep_identity_tables[EP_IDENTITY_SEGMENT], segment->identity[EP_IDENTITY_SEGMENT], segment->frame, t_eg.ea0, t_eg.pseq);
    }
    segment->armed = 0;
    EP_ADD(stats->probe_ns, em_clock_ns() - startNs);
}
#endif
