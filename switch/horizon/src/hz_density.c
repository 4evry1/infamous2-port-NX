/*
 * hz_density.c -- fewer ambient pedestrians and cars (fps3 round, worker "density", 2026-12-09). Default off.
 *
 *   HZ_PED_DENSITY=<0..1>   scales the number of ambient pedestrians the game's pedestrian spawner keeps alive.
 *   HZ_TRAFFIC=<0..1>       scales the number of ambient vehicles the traffic manager keeps alive; 0 = no ambient traffic.
 *
 * Both are read once, by hz_density_configure(), which hz_entry.c calls before it starts the game thread. Unset, empty,
 * not a number or outside 0..1: the game's own values (a value that rounds to 1.0 is "off" as well). Nothing in the game's
 * data or memory is written: the two lifted units that read the game's own limit call the helpers below, but only while
 * the matching hz_density_*_q16 word is not 65536, so with both toggles off the guest runs the code it always ran.
 *
 * Where the limits live (static analysis of the retail EBOOT_upd104.elf, reflection tables decoded; see
 * codex-work/2026-12-09/fps3/density/RESULT.md):
 *   pedestrians  CPedSpawner (ctor 0x002E1318). Its data object (SPedSpawnerData, pointer at spawner+0x14) holds a table of
 *                seven ints at data+0x54, read through func_002E0944 (index, 0..6; 0 for larger). The populate loop
 *                func_002E3D98 (run when the spawner leaves state 2) takes limit = min(table[2], spawner+6724) and creates
 *                peds (func_002E2494) while fewer than `limit` are alive. ppu_recomp_006.cpp scales table[2] there.
 *   traffic      CTrafficManager. Seven vehicle categories, 24-byte records at *(manager+0x70); word 0 of a record is the
 *                category's maximum (set by the DRIVER_MAX script action, func_003B77F8). func_003B6D08 sums the seven
 *                maxima; func_003BA7F8 (per frame) uses the sum as the target number of vehicles (0 while the manager
 *                is disabled) and spawns while the current count is below it. ppu_recomp_016.cpp scales that sum.
 * Mission-owned actors are scripted objects created by task graphs, not by these two limits, so they are not counted here.
 *
 * Each helper logs its first few distinct (game value -> value used) pairs to stderr.
 *
 * hz-0.191 diagnostics (log only, same gate: they run only while HZ_PED_DENSITY is set below 1; each line is logged once per distinct
 * value, with a cap). They tell which of the reasons for a silent pedestrian hook holds (see fps3/hz191/NOTES.md):
 *   hz_density_ped            also logs non-positive game values ("not scaled"): hook ran, but table[2] <= 0
 *   hz_density_ped_state_note the spawner state at each entry of its state driver (func_002E4F08): none = driver never ran, -1 = not started
 *   hz_density_ped_tier_note  the tier func_002E0ABC returned and table[tier] (copy 2 in func_002E46E8)
 *   hz_density_ped_budget_note the per-iteration budget func_002E46E8 hands to the spawn job, with its inputs
 *
 * hz-0.192 diagnostics (log only, same gate) for fps3/hz191/PEDS-OWNED.md: which system builds the pedestrians and which
 * callers put them in the spawner's state lists. Lines start "[hz] ped create:" and "[hz] ped register:"; addresses are guest
 * addresses in hex, so they map onto the lifted func_XXXXXXXX names.
 *   hz_density_ped_create_note   entry of func_001F4594 (the constructor every pedestrian passes through): the call chain
 *                                (return address into the caller, then the return addresses of up to 5 frames above it,
 *                                walked through the guest stack's back chain), one line per distinct chain (24 at most),
 *                                counts per chain, a summary of the busiest chains at 256 constructions and each doubling (8)
 *   hz_density_ped_register_note entry of func_002E3534 (the only function that puts a pedestrian into a spawner state list):
 *                                a table of (return address, new state) pairs with call counts and how many calls changed the
 *                                pedestrian's state, one line per new pair (16 at most), the whole table at 4096 calls and
 *                                each doubling (8)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdarg.h>

extern uint8_t *vm_base;        /* guest memory base; guest words are big-endian (engine/runtime/ppu/ppu_loader.cpp) */
extern uint32_t ppu_vm_size;    /* 0 = the whole guest space is backed; else the end of the backed range */

#define HZ_Q16_ONE 65536u

/* read by the lifted units (ppu_recomp_006.cpp, ppu_recomp_016.cpp); 65536 = the game's own value */
volatile uint32_t hz_density_ped_q16 = HZ_Q16_ONE;
volatile uint32_t hz_density_traffic_q16 = HZ_Q16_ONE;

enum {
    HZ_DENSITY_SEEN_MAX = 8,
    HZ_DENSITY_NOT_SCALED_SEEN_MAX = 4,
    HZ_DENSITY_STATE_SEEN_MAX = 8,
    HZ_DENSITY_TIER_SEEN_MAX = 8,
    HZ_DENSITY_BUDGET_SEEN_MAX = 16,
    HZ_DENSITY_TIER_UNKNOWN = -1
};

static uint32_t hz_density_parse(const char *name, double *shown)
{
    const char *e = getenv(name);
    *shown = 1.0;
    if (!e) return HZ_Q16_ONE;
    while (isspace((unsigned char)*e)) ++e;
    if (!*e) return HZ_Q16_ONE;
    char *end;
    const double v = strtod(e, &end);
    /* env.txt lines may carry a whitespace-separated annotation after the value (as for HZ_DETAIL_STEP) */
    if (end == e || (*end && !isspace((unsigned char)*end)) || !(v >= 0.0 && v <= 1.0)) {
        fprintf(stderr, "[hz] %s=%s ignored (want a number from 0 to 1); the game's own values stay\n", name, e);
        return HZ_Q16_ONE;
    }
    const uint32_t q = (uint32_t)(v * (double)HZ_Q16_ONE + 0.5);
    *shown = (double)q / (double)HZ_Q16_ONE;
    return q >= HZ_Q16_ONE ? HZ_Q16_ONE : q;
}

void hz_density_configure(void)
{
    double ped, traffic;
    const uint32_t qp = hz_density_parse("HZ_PED_DENSITY", &ped);
    const uint32_t qt = hz_density_parse("HZ_TRAFFIC", &traffic);
    hz_density_ped_q16 = qp;
    hz_density_traffic_q16 = qt;
    if (qp == HZ_Q16_ONE && qt == HZ_Q16_ONE) return;
    fprintf(stderr, "[hz] ambient population: pedestrian cap x%.3f (HZ_PED_DENSITY), traffic cap x%.3f (HZ_TRAFFIC); "
                    "the game's own limits are scaled where it reads them, mission-owned actors are not counted by either\n",
            ped, traffic);
}

static int32_t hz_density_scale(int32_t v, uint32_t q)
{
    if (v <= 0 || q >= HZ_Q16_ONE) return v;
    return (int32_t)(((int64_t)v * (int64_t)q) >> 16);   /* rounds down: 1 of 2 at x0.5 is 0 */
}

/* true the first time `key` is offered, until `capacity` distinct keys are held; the helpers run on guest threads, so the table is atomic */
static int hz_density_first_sighting(int64_t *seen, int *count, int capacity, int64_t key)
{
    const int n = __atomic_load_n(count, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n && i < capacity; ++i)
        if (__atomic_load_n(&seen[i], __ATOMIC_RELAXED) == key) return 0;
    if (n >= capacity) return 0;
    int expect = n;
    if (!__atomic_compare_exchange_n(count, &expect, n + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    __atomic_store_n(&seen[n], key, __ATOMIC_RELAXED);
    return 1;
}

static void hz_density_note(int64_t *seen, int *count, int32_t game, int32_t used, const char *what, const char *env, uint32_t q)
{
    if (!hz_density_first_sighting(seen, count, HZ_DENSITY_SEEN_MAX, game)) return;
    fprintf(stderr, "[hz] %s: game %d -> %d (%s x%.3f)\n", what, (int)game, (int)used, env, (double)q / (double)HZ_Q16_ONE);
}

/* the pedestrian spawner's limit (table[2], see above): game value in, value the spawn loop uses out */
int32_t hz_density_ped(int32_t game)
{
    static int64_t seen[HZ_DENSITY_SEEN_MAX];
    static int count;
    static int64_t seen_not_scaled[HZ_DENSITY_NOT_SCALED_SEEN_MAX];
    static int count_not_scaled;
    const uint32_t q = hz_density_ped_q16;
    const int32_t used = hz_density_scale(game, q);
    if (game > 0)
        hz_density_note(seen, &count, game, used, "ambient pedestrian cap", "HZ_PED_DENSITY", q);
    else if (hz_density_first_sighting(seen_not_scaled, &count_not_scaled, HZ_DENSITY_NOT_SCALED_SEEN_MAX, game))
        fprintf(stderr, "[hz] ambient pedestrian cap: game %d (not scaled)\n", (int)game);
    return used;
}

/* the spawner state (spawner+0x170) at each entry of its state driver func_002E4F08, once per distinct state:
 * no line = the driver never ran with a spawner; -1 = it ran but the spawner was never started (the driver does nothing then) */
void hz_density_ped_state_note(int32_t state)
{
    static int64_t seen[HZ_DENSITY_STATE_SEEN_MAX];
    static int count;
    if (!hz_density_first_sighting(seen, &count, HZ_DENSITY_STATE_SEEN_MAX, state)) return;
    fprintf(stderr, "[hz] ped spawner driver: entered with state %d (-1 = never started, the driver does nothing then)\n", (int)state);
}

static int s_ped_last_tier = HZ_DENSITY_TIER_UNKNOWN;   /* written by the tier note, read by the budget note that follows it in func_002E46E8 */

/* copy 2 of func_002E0944 (guest 0x2E47B8): the tier func_002E0ABC returned and the table[tier] it read */
void hz_density_ped_tier_note(int32_t tier, int32_t tier_cap)
{
    static int64_t seen[HZ_DENSITY_TIER_SEEN_MAX];
    static int count;
    __atomic_store_n(&s_ped_last_tier, (int)tier, __ATOMIC_RELAXED);
    const int64_t key = (int64_t)(((uint64_t)(uint32_t)tier << 32) | (uint32_t)tier_cap);
    if (!hz_density_first_sighting(seen, &count, HZ_DENSITY_TIER_SEEN_MAX, key)) return;
    fprintf(stderr, "[hz] ped tier: func_002E0ABC -> %d, table[%d]=%d (copy 2, guest 0x2E47B8)\n", (int)tier, (int)tier, (int)tier_cap);
}

/* guest 0x2E4884 in func_002E46E8: budget = max(0, min(table[tier], table[6] - (live - owned))), 0 while the disable counter is above 0;
 * it is stored at spawner+0x1A4C and handed to the spawn job. Once per distinct (disabled, tier, table[tier], budget), at most 16 lines */
void hz_density_ped_budget_note(int32_t tier_cap, int32_t cap6, int32_t live, int32_t owned, int32_t disable_count, int32_t budget)
{
    static int64_t seen[HZ_DENSITY_BUDGET_SEEN_MAX];
    static int count;
    const int32_t tier = __atomic_load_n(&s_ped_last_tier, __ATOMIC_RELAXED);
    const uint64_t key = ((uint64_t)(disable_count > 0) << 63) | (((uint64_t)(uint8_t)tier & 0x7Fu) << 56)
                         | (((uint64_t)(uint32_t)tier_cap & 0xFFFFFFu) << 32) | (uint32_t)budget;
    if (!hz_density_first_sighting(seen, &count, HZ_DENSITY_BUDGET_SEEN_MAX, (int64_t)key)) return;
    fprintf(stderr, "[hz] ped budget: tier %d table[tier]=%d table[6]=%d live %d owned %d disabled %d -> budget %d "
                    "(table[tier] from copy 2 0x2E47B8, table[6] from copy 3 0x2E4838)\n",
            (int)tier, (int)tier_cap, (int)cap6, (int)live, (int)owned, (int)disable_count, (int)budget);
}

#define HZ_DENSITY_GUEST_LOW 0x10000u          /* below this the guest has no mapped memory (null page) */
#define HZ_DENSITY_GUEST_HIGH 0xE0000000u      /* end of the guest address space the lifted code reads inline */
#define HZ_DENSITY_FNV_OFFSET 0xcbf29ce484222325ull
#define HZ_DENSITY_FNV_PRIME 0x100000001b3ull

enum {
    HZ_DENSITY_STACK_ALIGNMENT = 16,
    HZ_DENSITY_SAVED_LR_OFFSET = 16,           /* PPC64 ELF ABI: the callee saves its return address at 16 bytes above the caller's stack pointer */
    HZ_DENSITY_INSTRUCTION_ALIGNMENT = 4,
    HZ_DENSITY_CHAIN_FRAMES = 5,               /* frames walked above the entry return address */
    HZ_DENSITY_CHAIN_LENGTH = 1 + HZ_DENSITY_CHAIN_FRAMES,
    HZ_DENSITY_CREATE_CHAINS_MAX = 24,
    HZ_DENSITY_CREATE_SUMMARY_FIRST = 256,     /* constructions before the first summary; it repeats at each doubling */
    HZ_DENSITY_CREATE_SUMMARY_TOP = 6,
    HZ_DENSITY_REGISTER_PAIRS_MAX = 16,
    HZ_DENSITY_REGISTER_SUMMARY_FIRST = 4096,  /* calls before the first summary; it repeats at each doubling */
    HZ_DENSITY_SUMMARY_COUNT_MAX = 8,
    HZ_DENSITY_PED_SPAWNER_STATE_OFFSET = 0x2094,   /* ped+0x2094: its spawner state list, -1 = in none (written by func_002E3534) */
    HZ_DENSITY_STATE_UNREADABLE = -2,
    HZ_DENSITY_LINE_MAX = 1536
};

static int hz_density_guest_readable(uint32_t ea, uint32_t bytes)
{
    if (!vm_base || ea < HZ_DENSITY_GUEST_LOW || ea >= HZ_DENSITY_GUEST_HIGH) return 0;
    const uint64_t end = (uint64_t)ea + bytes;
    return end <= HZ_DENSITY_GUEST_HIGH && (ppu_vm_size == 0 || end <= ppu_vm_size);
}

static int hz_density_guest_read32(uint32_t ea, uint32_t *value)
{
    if ((ea & 3u) || !hz_density_guest_readable(ea, 4)) return 0;
    *value = __builtin_bswap32(__atomic_load_n((const uint32_t *)(vm_base + ea), __ATOMIC_RELAXED));
    return 1;
}

static int hz_density_guest_read64(uint32_t ea, uint64_t *value)
{
    if ((ea & 7u) || !hz_density_guest_readable(ea, 8)) return 0;
    *value = __builtin_bswap64(__atomic_load_n((const uint64_t *)(vm_base + ea), __ATOMIC_RELAXED));
    return 1;
}

typedef struct {
    uint32_t frames[HZ_DENSITY_CHAIN_LENGTH];   /* [0] = return address into the called function's caller, then the frames above it */
    int depth;
    uint64_t hash;
} hz_density_chain;

/* the entry return address, then the return addresses found by following the guest stack's back chain from the caller's
 * stack pointer (`sp`, the value of r1 at the callee's entry). Each step needs a 16-aligned back chain word that points
 * higher up the stack and a 4-aligned saved return address, both inside the guest's memory; the walk stops at the first
 * word that fails (0 ends the stack) */
static void hz_density_walk_guest_chain(uint32_t entry_lr, uint32_t sp, hz_density_chain *chain)
{
    chain->frames[0] = entry_lr;
    chain->depth = 1;
    for (int frame = 0; frame < HZ_DENSITY_CHAIN_FRAMES; ++frame) {
        uint64_t back_chain, saved_lr;
        if (sp % HZ_DENSITY_STACK_ALIGNMENT) break;
        if (!hz_density_guest_read64(sp, &back_chain) || back_chain > UINT32_MAX) break;
        const uint32_t caller_sp = (uint32_t)back_chain;
        if (caller_sp <= sp || caller_sp % HZ_DENSITY_STACK_ALIGNMENT) break;
        if (!hz_density_guest_read64(caller_sp + HZ_DENSITY_SAVED_LR_OFFSET, &saved_lr) || saved_lr == 0 || saved_lr > UINT32_MAX) break;
        if ((uint32_t)saved_lr % HZ_DENSITY_INSTRUCTION_ALIGNMENT) break;
        chain->frames[chain->depth++] = (uint32_t)saved_lr;
        sp = caller_sp;
    }
    uint64_t hash = HZ_DENSITY_FNV_OFFSET;
    for (int i = 0; i < chain->depth; ++i)
        for (int shift = 0; shift < 32; shift += 8) {
            hash ^= (chain->frames[i] >> shift) & 0xFFu;
            hash *= HZ_DENSITY_FNV_PRIME;
        }
    chain->hash = hash ? hash : 1;   /* 0 marks a table slot nobody has published yet */
}

__attribute__((format(printf, 4, 5)))
static size_t hz_density_append(char *buffer, size_t capacity, size_t used, const char *format, ...)
{
    if (used + 1 >= capacity) return used;
    va_list args;
    va_start(args, format);
    const int written = vsnprintf(buffer + used, capacity - used, format, args);
    va_end(args);
    if (written < 0) return used;
    return (size_t)written >= capacity - used ? capacity - 1 : used + (size_t)written;
}

static size_t hz_density_append_chain(char *buffer, size_t capacity, size_t used, const uint32_t *frames, int depth)
{
    for (int i = 0; i < depth; ++i)
        used = hz_density_append(buffer, capacity, used, i ? " 0x%08x" : "0x%08x", (unsigned)frames[i]);
    return used;
}

/* true when `count` is `first` or one of its seven doublings: at most 8 summaries, the last one after first * 128 events */
static int hz_density_summary_due(uint32_t count, uint32_t first)
{
    return count >= first && (count & (count - 1)) == 0 && count <= first << (HZ_DENSITY_SUMMARY_COUNT_MAX - 1);
}

typedef struct {
    uint64_t hash;      /* 0 = not published yet; written last, with release, so a reader that sees it sees the frames */
    uint32_t frames[HZ_DENSITY_CHAIN_LENGTH];
    int depth;
    uint32_t calls;
} hz_density_create_slot;

static hz_density_create_slot s_create_slots[HZ_DENSITY_CREATE_CHAINS_MAX];
static int s_create_slot_count;
static uint32_t s_create_total;
static uint32_t s_create_unlisted;   /* constructions whose chain did not get a slot (table full, or lost a claim race) */
static int s_create_table_full_reported;

static void hz_density_create_summary(uint32_t total)
{
    uint32_t calls[HZ_DENSITY_CREATE_CHAINS_MAX];
    int order[HZ_DENSITY_CREATE_CHAINS_MAX];
    const int known = __atomic_load_n(&s_create_slot_count, __ATOMIC_ACQUIRE);
    int listed = 0;
    for (int i = 0; i < known; ++i) {
        if (!__atomic_load_n(&s_create_slots[i].hash, __ATOMIC_ACQUIRE)) continue;
        calls[i] = __atomic_load_n(&s_create_slots[i].calls, __ATOMIC_RELAXED);
        order[listed++] = i;
    }
    for (int rank = 0; rank < listed && rank < HZ_DENSITY_CREATE_SUMMARY_TOP; ++rank) {
        int best = rank;
        for (int i = rank + 1; i < listed; ++i)
            if (calls[order[i]] > calls[order[best]]) best = i;
        const int swap = order[rank];
        order[rank] = order[best];
        order[best] = swap;
    }
    char line[HZ_DENSITY_LINE_MAX];
    size_t used = hz_density_append(line, sizeof line, 0, "[hz] ped create: summary after %u constructions, %d distinct chains, %u not listed; busiest:",
                                    (unsigned)total, listed, (unsigned)__atomic_load_n(&s_create_unlisted, __ATOMIC_RELAXED));
    for (int rank = 0; rank < listed && rank < HZ_DENSITY_CREATE_SUMMARY_TOP; ++rank) {
        const hz_density_create_slot *slot = &s_create_slots[order[rank]];
        used = hz_density_append(line, sizeof line, used, " [%u x chain ", (unsigned)calls[order[rank]]);
        used = hz_density_append_chain(line, sizeof line, used, slot->frames, slot->depth);
        used = hz_density_append(line, sizeof line, used, "]");
    }
    fprintf(stderr, "%s\n", line);
}

/* func_001F4594 (guest 0x1F4594, the constructor every pedestrian object passes through; ppu_recomp_004.cpp) at its entry:
 * `lr` = ctx->lr, `sp` = r1 before the prologue, obj = r3 (the object being built); r4 and r5 are logged as they arrive,
 * but the constructor takes only `this`, so they are whatever the allocation call in the factory left there. The chain
 * read from the guest stack is the identity of the creating system, so the table is keyed by it, not by the object */
void hz_density_ped_create_note(uint32_t lr, uint32_t sp, uint32_t obj, uint32_t r4, uint32_t r5)
{
    hz_density_chain chain;
    hz_density_walk_guest_chain(lr, sp, &chain);
    const uint32_t total = __atomic_add_fetch(&s_create_total, 1, __ATOMIC_RELAXED);
    const int known = __atomic_load_n(&s_create_slot_count, __ATOMIC_ACQUIRE);
    int index = -1;
    int claimed = 0;
    for (int i = 0; i < known; ++i)
        if (__atomic_load_n(&s_create_slots[i].hash, __ATOMIC_ACQUIRE) == chain.hash) { index = i; break; }
    if (index < 0 && known < HZ_DENSITY_CREATE_CHAINS_MAX) {
        int expected = known;
        if (__atomic_compare_exchange_n(&s_create_slot_count, &expected, known + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            hz_density_create_slot *slot = &s_create_slots[known];
            for (int i = 0; i < chain.depth; ++i) slot->frames[i] = chain.frames[i];
            slot->depth = chain.depth;
            __atomic_store_n(&slot->hash, chain.hash, __ATOMIC_RELEASE);
            index = known;
            claimed = 1;
        }
    }
    if (index >= 0) __atomic_add_fetch(&s_create_slots[index].calls, 1, __ATOMIC_RELAXED);
    else __atomic_add_fetch(&s_create_unlisted, 1, __ATOMIC_RELAXED);
    if (claimed) {
        char line[HZ_DENSITY_LINE_MAX];
        size_t used = hz_density_append(line, sizeof line, 0, "[hz] ped create: new chain #%d (construction %u): ", index + 1, (unsigned)total);
        used = hz_density_append_chain(line, sizeof line, used, chain.frames, chain.depth);
        hz_density_append(line, sizeof line, used, " (return address into the caller of func_001F4594, then the callers' own return addresses outward); obj 0x%08x r4 0x%08x r5 0x%08x",
                          (unsigned)obj, (unsigned)r4, (unsigned)r5);
        fprintf(stderr, "%s\n", line);
    } else if (index < 0 && known >= HZ_DENSITY_CREATE_CHAINS_MAX && !__atomic_exchange_n(&s_create_table_full_reported, 1, __ATOMIC_RELAXED)) {
        fprintf(stderr, "[hz] ped create: chain table full (%d); further new chains are only counted as 'not listed'\n", HZ_DENSITY_CREATE_CHAINS_MAX);
    }
    if (hz_density_summary_due(total, HZ_DENSITY_CREATE_SUMMARY_FIRST)) hz_density_create_summary(total);
}

typedef struct {
    uint64_t key;       /* 0 = not published yet; written last, with release */
    uint32_t calls;
    uint32_t moved;     /* calls that changed the pedestrian's state (old state != new state) */
} hz_density_register_slot;

#define HZ_DENSITY_REGISTER_KEY_LIVE (1ull << 40)   /* keeps a published key non-zero */

static hz_density_register_slot s_register_slots[HZ_DENSITY_REGISTER_PAIRS_MAX];
static int s_register_slot_count;
static uint32_t s_register_total;
static uint32_t s_register_unlisted;
static int s_register_table_full_reported;

static void hz_density_register_summary(uint32_t total)
{
    int order[HZ_DENSITY_REGISTER_PAIRS_MAX];
    uint32_t calls[HZ_DENSITY_REGISTER_PAIRS_MAX];
    const int known = __atomic_load_n(&s_register_slot_count, __ATOMIC_ACQUIRE);
    int listed = 0;
    uint32_t moved_total = 0;
    for (int i = 0; i < known; ++i) {
        if (!__atomic_load_n(&s_register_slots[i].key, __ATOMIC_ACQUIRE)) continue;
        calls[i] = __atomic_load_n(&s_register_slots[i].calls, __ATOMIC_RELAXED);
        moved_total += __atomic_load_n(&s_register_slots[i].moved, __ATOMIC_RELAXED);
        order[listed++] = i;
    }
    for (int rank = 0; rank < listed; ++rank) {
        int best = rank;
        for (int i = rank + 1; i < listed; ++i)
            if (calls[order[i]] > calls[order[best]]) best = i;
        const int swap = order[rank];
        order[rank] = order[best];
        order[best] = swap;
    }
    char line[HZ_DENSITY_LINE_MAX];
    size_t used = hz_density_append(line, sizeof line, 0, "[hz] ped register: summary after %u calls, %u changed a state, %u not listed; (caller, new state) x calls / moved:",
                                    (unsigned)total, (unsigned)moved_total, (unsigned)__atomic_load_n(&s_register_unlisted, __ATOMIC_RELAXED));
    for (int rank = 0; rank < listed; ++rank) {
        const uint64_t key = __atomic_load_n(&s_register_slots[order[rank]].key, __ATOMIC_ACQUIRE);
        used = hz_density_append(line, sizeof line, used, " [0x%08x, %d] x %u / %u", (unsigned)(key >> 8), (int)(int8_t)(key & 0xFFu),
                                 (unsigned)calls[order[rank]], (unsigned)__atomic_load_n(&s_register_slots[order[rank]].moved, __ATOMIC_RELAXED));
    }
    fprintf(stderr, "%s\n", line);
}

/* func_002E3534 (guest 0x2E3534, spawner->ped, new state; ppu_recomp_016.cpp) at its entry: `lr` = ctx->lr (the call site),
 * `ped` = r4, `new_state` = r5. Per call this is a few loads, one guest read of the pedestrian's current state and two
 * relaxed atomic adds; the table is only searched, never locked */
void hz_density_ped_register_note(uint32_t lr, uint32_t ped, int32_t new_state)
{
    uint32_t raw_state;
    const int32_t old_state = hz_density_guest_read32(ped + HZ_DENSITY_PED_SPAWNER_STATE_OFFSET, &raw_state) ? (int32_t)raw_state : HZ_DENSITY_STATE_UNREADABLE;
    const uint64_t key = ((uint64_t)lr << 8) | (uint64_t)(uint8_t)new_state | HZ_DENSITY_REGISTER_KEY_LIVE;
    const uint32_t total = __atomic_add_fetch(&s_register_total, 1, __ATOMIC_RELAXED);
    const int known = __atomic_load_n(&s_register_slot_count, __ATOMIC_ACQUIRE);
    int index = -1;
    int claimed = 0;
    for (int i = 0; i < known; ++i)
        if (__atomic_load_n(&s_register_slots[i].key, __ATOMIC_ACQUIRE) == key) { index = i; break; }
    if (index < 0 && known < HZ_DENSITY_REGISTER_PAIRS_MAX) {
        int expected = known;
        if (__atomic_compare_exchange_n(&s_register_slot_count, &expected, known + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_register_slots[known].key, key, __ATOMIC_RELEASE);
            index = known;
            claimed = 1;
        }
    }
    if (index >= 0) {
        __atomic_add_fetch(&s_register_slots[index].calls, 1, __ATOMIC_RELAXED);
        if (old_state != new_state) __atomic_add_fetch(&s_register_slots[index].moved, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_add_fetch(&s_register_unlisted, 1, __ATOMIC_RELAXED);
    }
    if (claimed)
        fprintf(stderr, "[hz] ped register: new caller 0x%08x registers into state %d (pair #%d, call %u; ped 0x%08x was in state %d, -1 = none, -2 = unreadable)\n",
                (unsigned)lr, (int)new_state, index + 1, (unsigned)total, (unsigned)ped, (int)old_state);
    else if (index < 0 && known >= HZ_DENSITY_REGISTER_PAIRS_MAX && !__atomic_exchange_n(&s_register_table_full_reported, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "[hz] ped register: caller table full (%d); further new (caller, state) pairs are only counted as 'not listed'\n", HZ_DENSITY_REGISTER_PAIRS_MAX);
    if (hz_density_summary_due(total, HZ_DENSITY_REGISTER_SUMMARY_FIRST)) hz_density_register_summary(total);
}

/* the traffic manager's target vehicle count (sum of the seven category maxima) */
int32_t hz_density_traffic(int32_t game)
{
    static int64_t seen[HZ_DENSITY_SEEN_MAX];
    static int count;
    const uint32_t q = hz_density_traffic_q16;
    const int32_t used = hz_density_scale(game, q);
    if (game > 0) hz_density_note(seen, &count, game, used, "ambient traffic target", "HZ_TRAFFIC", q);
    return used;
}
