#include "ps3emu/rsx_job204_handoff.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    SLOT_COUNT = 128,
    MAX_IO = 0x20000000,
    WORDS_PER_BLOCK = RSX_JOB204_BLOCK_BYTES / 4,
    MAX_METHODS = RSX_JOB204_MAX_BLOCKS * WORDS_PER_BLOCK / 2,
    SHADOW_CALLS = 256,
};

typedef struct {
    uint32_t ea, io, size, last_header;
} block_span;

typedef struct {
    uint16_t words, method_and_increment, count;
} method_span;

typedef struct {
    atomic_bool busy;
    bool valid;
    uint32_t caller_ea, block_count, method_count, method_bytes, steps;
    block_span blocks[RSX_JOB204_MAX_BLOCKS];
    rsx_job204_trace trace[RSX_JOB204_TRACE_COUNT];
    method_span methods[MAX_METHODS];
    uint32_t words[RSX_JOB204_MAX_BLOCKS * WORDS_PER_BLOCK];
} prepared_list;

static prepared_list slots[SLOT_COUNT];
static atomic_int mode = -1;
static atomic_uint_fast64_t offered, prepared, bound, matched, dispatched, stale, refused, busy;

static int handoff_mode(void)
{
    int current = atomic_load_explicit(&mode, memory_order_acquire);
    if (current >= 0) return current;
    const char* setting = getenv("PS3_RSX_JOB204_HANDOFF");
    const int value = setting && !strcmp(setting, "1") ? 1 : setting && !strcmp(setting, "2") ? 2 : 0;
    if (atomic_compare_exchange_strong_explicit(&mode, &current, value, memory_order_acq_rel, memory_order_acquire)) {
        if (value) fprintf(stderr, "[j204-rsx] mode %d (%s)\n", value, value == 1 ? "host after shadow warmup" : "shadow only");
        return value;
    }
    return current;
}

bool rsx_job204_enabled(void)
{
    return handoff_mode() != 0;
}

static prepared_list* try_lock(uint32_t ea)
{
    prepared_list* list = &slots[(ea / RSX_JOB204_BLOCK_BYTES) % SLOT_COUNT];
    bool unlocked = false;
    if (atomic_compare_exchange_strong_explicit(&list->busy, &unlocked, true, memory_order_acquire, memory_order_relaxed))
        return list;
    atomic_fetch_add_explicit(&busy, 1, memory_order_relaxed);
    return NULL;
}

static void unlock(prepared_list* list)
{
    atomic_store_explicit(&list->busy, false, memory_order_release);
}

static bool supported_method(uint32_t method, uint32_t high)
{
    /* The FIFO fast path handles these outside its ordinary burst consumer. */
    return high <= 0x1FFCu && !(method <= 0x50 && high >= 0x50) &&
           !(method <= 0x6C && high >= 0x64) && !(method <= 0x1800 && high >= 0x1800) &&
           !(method <= 0x1D74 && high >= 0x1D6C);
}

static bool decode(prepared_list* list)
{
    for (uint32_t k = 0; k < list->block_count; ++k) {
        block_span* block = &list->blocks[k];
        const uint32_t first = k * WORDS_PER_BLOCK;
        const uint32_t words = block->size / 4;
        const bool last_block = k + 1 == list->block_count;
        uint32_t pos = 0;
        for (; pos < words; ++pos) {
            const uint32_t header = __builtin_bswap32(list->words[first + pos]);
            const uint32_t io = block->io + pos * 4;
            list->trace[list->steps++ % RSX_JOB204_TRACE_COUNT] = (rsx_job204_trace){io, header};
            block->last_header = io;
            if (header == 0x00020000u) return last_block && pos + 1 == words;
            if ((header & 0xE0000003u) == 0x20000000u) {
                if (last_block || pos + 1 != words || (header & 0x1FFFFFFCu) != list->blocks[k + 1].io)
                    return false;
                break;
            }
            const uint32_t type = header >> 29;
            if ((type != 0 && type != 2) || (header & 3u) || ((header >> 13) & 7u)) return false;
            const uint32_t count = (header >> 18) & 0x7FFu;
            list->method_bytes += 4 + count * 4;
            if (!count) continue;
            const uint32_t method = header & 0x1FFCu;
            const uint32_t high = type == 0 ? method + (count - 1) * 4 : method;
            if (count >= words - pos || (io >> 20) != ((io + count * 4) >> 20) ||
                !supported_method(method, high) ||
                list->method_count == MAX_METHODS) return false;
            list->methods[list->method_count++] = (method_span){first + pos + 1, method | (type == 0), count};
            pos += count;
        }
        if (pos == words &&
            (last_block || block->size != RSX_JOB204_BLOCK_BYTES || block->io + block->size != list->blocks[k + 1].io))
            return false;
    }
    return false;
}

bool rsx_job204_register(const rsx_job204_block* blocks, uint32_t count, uint32_t io_delta)
{
    if (!count || count > RSX_JOB204_MAX_BLOCKS || !handoff_mode()) return false;
    atomic_fetch_add_explicit(&offered, 1, memory_order_relaxed);
    prepared_list* list = try_lock(blocks[0].ea);
    if (!list) return false;
    list->valid = false;
    list->caller_ea = 0;
    list->block_count = count;
    list->method_count = list->method_bytes = list->steps = 0;
    for (uint32_t k = 0; k < count; ++k) {
        const rsx_job204_block* in = &blocks[k];
        const uint32_t io = in->ea + io_delta;
        if (!in->bytes || !in->used || in->used > RSX_JOB204_BLOCK_BYTES ||
            ((in->ea | in->used | io) & 3u) ||
            io > MAX_IO - in->used || in->ea > UINT32_MAX - RSX_JOB204_BLOCK_BYTES) goto done;
        for (uint32_t j = 0; j < k; ++j) {
            const block_span* prior = &list->blocks[j];
            if (prior->ea < in->ea + RSX_JOB204_BLOCK_BYTES && in->ea < prior->ea + RSX_JOB204_BLOCK_BYTES)
                goto done;
        }
        list->blocks[k] = (block_span){in->ea, io, in->used, 0};
        memcpy(list->words + k * WORDS_PER_BLOCK, in->bytes, in->used);
    }
    list->valid = decode(list) && list->method_count != 0;
done:;
    const bool valid = list->valid;
    unlock(list);
    if (valid) atomic_fetch_add_explicit(&prepared, 1, memory_order_relaxed);
    return valid;
}

void rsx_job204_bind_call(uint32_t caller_ea, uint32_t first_block_ea, uint32_t target_io)
{
    if (!caller_ea || (caller_ea & 3u) || !handoff_mode()) return;
    prepared_list* list = try_lock(first_block_ea);
    if (!list) return;
    if (list->valid && list->blocks[0].ea == first_block_ea && list->blocks[0].io == target_io) {
        list->caller_ea = caller_ea;
        atomic_fetch_add_explicit(&bound, 1, memory_order_relaxed);
    }
    unlock(list);
}

bool rsx_job204_call(uint32_t caller_ea, uint32_t io, uint32_t ea, uint32_t put, uint32_t budget,
                    rsx_job204_mirror mirror, void* memory, rsx_job204_burst burst,
                    rsx_job204_replay* replay)
{
    const int current = handoff_mode();
    if (!current) return false;
    prepared_list* list = try_lock(ea);
    if (!list) return false;
    bool used = false;
    if (!list->valid || !caller_ea || list->caller_ea != caller_ea ||
        list->blocks[0].ea != ea || list->blocks[0].io != io) goto done;
    /* Leave room for the original walk's outer-loop checks at block boundaries. */
    if (budget < list->steps + 2 * list->block_count) {
        atomic_fetch_add_explicit(&refused, 1, memory_order_relaxed);
        goto done;
    }
    uint32_t last_ring_offset = 0;
    for (uint32_t k = 0; k < list->block_count; ++k) {
        const block_span* block = &list->blocks[k];
        if (put >= block->io && put - block->io < block->size) {
            atomic_fetch_add_explicit(&refused, 1, memory_order_relaxed);
            goto done;
        }
        const void* source = mirror(memory, block->io, block->ea, block->size);
        if (!source || memcmp(source, list->words + k * WORDS_PER_BLOCK, block->size) != 0) {
            atomic_fetch_add_explicit(&stale, 1, memory_order_relaxed);
            list->valid = false;
            goto done;
        }
        if (block->io < put) last_ring_offset = block->last_header + 4;
    }
    const uint64_t previous_matches = atomic_fetch_add_explicit(&matched, 1, memory_order_relaxed);
    if (current == 2 || previous_matches < SHADOW_CALLS) goto done;
    for (uint32_t i = 0; i < list->method_count; ++i) {
        const method_span* method = &list->methods[i];
        burst(method->method_and_increment & ~1u, method->method_and_increment & 1u,
              list->words + method->words, method->count);
    }
    replay->steps = list->steps;
    replay->method_bytes = list->method_bytes;
    replay->last_ring_offset = last_ring_offset;
    const uint32_t trace_count = list->steps < RSX_JOB204_TRACE_COUNT ? list->steps : RSX_JOB204_TRACE_COUNT;
    memcpy(replay->trace, list->trace, trace_count * sizeof replay->trace[0]);
    used = true;
    atomic_fetch_add_explicit(&dispatched, 1, memory_order_relaxed);
done:
    unlock(list);
    return used;
}

void rsx_job204_report(uint64_t now_ms)
{
    static uint64_t last_report;
    if (!rsx_job204_enabled() || now_ms - last_report < 10000) return;
    last_report = now_ms;
    fprintf(stderr, "[j204-rsx] offered %" PRIuFAST64 " prepared %" PRIuFAST64 " bound %" PRIuFAST64 " matched %" PRIuFAST64
                    " dispatched %" PRIuFAST64 " stale %" PRIuFAST64 " refused %" PRIuFAST64 " busy %" PRIuFAST64 "\n",
            atomic_load_explicit(&offered, memory_order_relaxed),
            atomic_load_explicit(&prepared, memory_order_relaxed),
            atomic_load_explicit(&bound, memory_order_relaxed),
            atomic_load_explicit(&matched, memory_order_relaxed),
            atomic_load_explicit(&dispatched, memory_order_relaxed),
            atomic_load_explicit(&stale, memory_order_relaxed),
            atomic_load_explicit(&refused, memory_order_relaxed),
            atomic_load_explicit(&busy, memory_order_relaxed));
}
