#include "job204_capture.h"

#if defined(__SWITCH__)
#include "spu_dma.h"
#include "../../libs/spurs/wws_sync.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    CAPTURE_LIMIT = 192,
    CAPTURE_SLOTS = 8,
    MAX_QUEUE_RECORDS = 100,
    QUEUE_RECORD_SIZE = 512,
    FIRST_CAPTURE_S = 85,
    NS_PER_MS = 1000000,
    CAPTURE_GAP_MS = 500,
    CURSOR_SEEN = 1u << 0,
    QUEUE_SEEN = 1u << 1,
    PARTITION_SEEN = 1u << 2,
    RANGES_SEEN = 1u << 3,
    JOB_RETURNED = 1u << 4,
    PUT_BYTES_SEEN = 1u << 5,
    GUEST_BYTES_SEEN = 1u << 6,
};

/* Numeric fields are little-endian. Raw descriptor, input, queue and PUT bytes
 * keep the guest byte order. The record ends after its captured queue records. */
typedef struct {
    uint32_t size, sequence, elapsed_ms, flags;
    uint32_t manager, slot, index, descriptor_ea, descriptor_size, list_ea, output_ea;
    uint32_t queue_ea, cursor, input_lsa, queue_lsa, queue_count, key0, key1, bucket;
    uint32_t split, parts, part, range_count;
    uint32_t put_count, atomic_write_count, last_put_eah, last_put_ea, last_put_size, last_put_cmd;
    uint8_t descriptor[512], list_prefix[24], inputs[0x510], put_bytes[32], guest_bytes[32];
    uint8_t queue[MAX_QUEUE_RECORDS * QUEUE_RECORD_SIZE];
} job204_record;

_Static_assert(offsetof(job204_record, queue) == 2012, "J204CAP1 layout");

typedef enum { SLOT_FREE, SLOT_WRITING, SLOT_READY } slot_state;
typedef struct {
    unsigned state;
    job204_record record;
} capture_slot;

unsigned job204_capture_inflight;
static capture_slot slots[CAPTURE_SLOTS];
static unsigned enabled, claimed;
static uint64_t start_ns, next_ns;
static _Thread_local capture_slot* active_slot;
static _Thread_local const spu_context* active_context;

static job204_record* record_for(const spu_context* ctx)
{
    return active_context == ctx && active_slot ? &active_slot->record : NULL;
}

static const uint8_t* guest_read(uint32_t ea, uint32_t size)
{
    if (ea < 0x10000 || !mfc_ea_range_committed(ea, size)) return NULL;
    return vm_base + ea;
}

static uint32_t be32(const uint8_t* p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void capture_descriptor(job204_record* r, uint32_t ea, uint32_t size)
{
    if (!size || size > sizeof r->descriptor) return;
    const uint8_t* data = guest_read(ea, size);
    if (!data) return;
    r->descriptor_size = size;
    memcpy(r->descriptor, data, size);
    for (uint32_t i = 0; i + 8 <= size; i += 8) {
        const uint32_t flags = be32(r->descriptor + i);
        const unsigned command = (flags >> 9) & 7;
        if (command == 5) break;
        if (command != 2 || (flags & 0xC000u) != 0xC000u || flags >> 18 < 2) continue;
        const uint32_t list_ea = be32(r->descriptor + i + 4) & ~15u;
        const uint8_t* list = guest_read(list_ea, sizeof r->list_prefix);
        if (!list || (be32(list) & 0x7FFF) != 0x380 || (be32(list + 8) & 0x7FFF) != 0x180 ||
            (be32(list + 16) & 0x7FFF) != 0x10) continue;
        if (r->list_ea) {
            r->list_ea = 0;
            memset(r->list_prefix, 0, sizeof r->list_prefix);
            return;
        }
        r->list_ea = list_ea;
        memcpy(r->list_prefix, list, sizeof r->list_prefix);
    }
}

int job204_capture_begin(spu_context* ctx, uint32_t manager, uint32_t slot, uint32_t index,
                         uint32_t descriptor, uint32_t descriptor_size, uint32_t output_ea)
{
    if (!__atomic_load_n(&enabled, __ATOMIC_ACQUIRE) || active_slot ||
        __atomic_load_n(&claimed, __ATOMIC_RELAXED) >= CAPTURE_LIMIT) return 0;
    const uint64_t now = wws_ns();
    uint64_t due = __atomic_load_n(&next_ns, __ATOMIC_RELAXED);
    if (now < due || !__atomic_compare_exchange_n(&next_ns, &due, now + CAPTURE_GAP_MS * NS_PER_MS,
                                                  0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return 0;
    for (unsigned i = 0; i < CAPTURE_SLOTS; ++i) {
        unsigned state = SLOT_FREE;
        if (!__atomic_compare_exchange_n(&slots[i].state, &state, SLOT_WRITING,
                                         0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
        const unsigned sequence = __atomic_fetch_add(&claimed, 1, __ATOMIC_RELAXED);
        if (sequence >= CAPTURE_LIMIT) {
            __atomic_store_n(&slots[i].state, SLOT_FREE, __ATOMIC_RELEASE);
            return 0;
        }
        active_slot = &slots[i];
        active_context = ctx;
        job204_record* r = &active_slot->record;
        memset(r, 0, offsetof(job204_record, queue));
        r->sequence = sequence;
        r->elapsed_ms = (uint32_t)((now - start_ns) / NS_PER_MS);
        r->manager = manager;
        r->slot = slot;
        r->index = index;
        r->descriptor_ea = descriptor;
        r->output_ea = output_ea;
        capture_descriptor(r, descriptor, descriptor_size);
        __atomic_add_fetch(&job204_capture_inflight, 1, __ATOMIC_RELAXED);
        return 1;
    }
    return 0;
}

void job204_capture_cursor(spu_context* ctx)
{
    job204_record* r = record_for(ctx);
    if (!r) return;
    r->queue_ea = ctx->gpr[22]._u32[0];
    r->cursor = ctx->gpr[4]._u32[0];
    r->flags |= CURSOR_SEEN;
}

void job204_capture_queue(spu_context* ctx)
{
    job204_record* r = record_for(ctx);
    if (!r) return;
    const uint32_t input = ctx->gpr[81]._u32[0];
    const uint32_t queue = ctx->gpr[84]._u32[0];
    const uint32_t count = ctx->gpr[83]._u32[0];
    if (input > SPU_LS_SIZE - sizeof r->inputs || queue > SPU_LS_SIZE ||
        count > MAX_QUEUE_RECORDS || count * QUEUE_RECORD_SIZE > SPU_LS_SIZE - queue) return;
    r->input_lsa = input;
    r->queue_lsa = queue;
    r->queue_count = count;
    r->key0 = ctx->gpr[23]._u32[0];
    r->key1 = ctx->gpr[24]._u32[0];
    r->bucket = ctx->gpr[5]._u32[0];
    memcpy(r->inputs, ctx->ls + input, sizeof r->inputs);
    memcpy(r->queue, ctx->ls + queue, count * QUEUE_RECORD_SIZE);
    r->flags |= QUEUE_SEEN;
}

void job204_capture_partition(spu_context* ctx)
{
    job204_record* r = record_for(ctx);
    if (!r) return;
    r->split = ctx->gpr[25]._u16[0] != 0;
    r->parts = ctx->gpr[20]._u32[0];
    r->part = ctx->gpr[19]._u32[0];
    r->flags |= PARTITION_SEEN;
}

void job204_capture_ranges(spu_context* ctx)
{
    job204_record* r = record_for(ctx);
    if (!r) return;
    r->range_count = ctx->gpr[3]._u32[0];
    r->flags |= RANGES_SEEN;
}

void job204_capture_command(spu_context* ctx, uint32_t command)
{
    job204_record* r = record_for(ctx);
    if (!r) return;
    command &= 0xFF;
    if (command == 0xB0 || command == 0xB4 || command == 0xB8) ++r->atomic_write_count;
    if ((command & 0xE0) != 0x20) return;
    ++r->put_count;
    r->last_put_eah = ctx->mfc_eah;
    r->last_put_ea = ctx->mfc_eal;
    r->last_put_size = ctx->mfc_size;
    r->last_put_cmd = command;
    r->flags &= ~PUT_BYTES_SEEN;
    const uint32_t lsa = ctx->mfc_lsa & SPU_LS_MASK;
    if (command == 0x20 && !ctx->mfc_eah && ctx->mfc_size == sizeof r->put_bytes &&
        lsa <= SPU_LS_SIZE - sizeof r->put_bytes) {
        memcpy(r->put_bytes, ctx->ls + lsa, sizeof r->put_bytes);
        r->flags |= PUT_BYTES_SEEN;
    }
}

void job204_capture_end(spu_context* ctx, int returned)
{
    job204_record* r = record_for(ctx);
    if (!r) return;
    if (returned) {
        r->flags |= JOB_RETURNED;
        if ((r->flags & PUT_BYTES_SEEN) && r->last_put_ea == r->output_ea) {
            const uint8_t* bytes = guest_read(r->output_ea, sizeof r->guest_bytes);
            if (bytes) {
                memcpy(r->guest_bytes, bytes, sizeof r->guest_bytes);
                r->flags |= GUEST_BYTES_SEEN;
            }
        }
    }
    r->size = (uint32_t)(offsetof(job204_record, queue) + r->queue_count * QUEUE_RECORD_SIZE);
    capture_slot* done = active_slot;
    active_context = NULL;
    active_slot = NULL;
    __atomic_sub_fetch(&job204_capture_inflight, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&done->state, SLOT_READY, __ATOMIC_RELEASE);
}

static void* capture_writer(void* unused)
{
    (void)unused;
    FILE* file = NULL;
    unsigned saved = 0;
    while (saved < CAPTURE_LIMIT) {
        unsigned batch = 0;
        for (unsigned i = 0; i < CAPTURE_SLOTS; ++i) {
            if (__atomic_load_n(&slots[i].state, __ATOMIC_ACQUIRE) != SLOT_READY) continue;
            if (!file) {
                file = fopen("sdmc:/switch/infamous2-port/logs/job204-capture.bin", "wb");
                if (!file || fwrite("J204CAP1", 1, 8, file) != 8) goto failed;
            }
            const job204_record* r = &slots[i].record;
            if (fwrite(r, 1, r->size, file) != r->size) goto failed;
            ++batch;
            __atomic_store_n(&slots[i].state, SLOT_FREE, __ATOMIC_RELEASE);
        }
        if (batch) {
            if (fflush(file)) goto failed;
            saved += batch;
            if (saved == batch || saved / 32 != (saved - batch) / 32)
                fprintf(stderr, "[j204-cap] %u/%u records flushed\n", saved, CAPTURE_LIMIT);
        }
        if (saved < CAPTURE_LIMIT) {
            const struct timespec pause = { .tv_nsec = 250 * NS_PER_MS };
            nanosleep(&pause, NULL);
        }
    }
    const int close_failed = fclose(file);
    file = NULL;
    if (close_failed) goto failed;
    __atomic_store_n(&enabled, 0, __ATOMIC_RELEASE);
    return NULL;
failed:
    if (file) fclose(file);
    __atomic_store_n(&enabled, 0, __ATOMIC_RELEASE);
    fprintf(stderr, "[j204-cap] write failed after %u records\n", saved);
    return NULL;
}

void job204_capture_start(void)
{
    const char* setting = getenv("PS3_JOB204_CAPTURE");
    if (!setting || strcmp(setting, "1")) return;
    start_ns = wws_ns();
    next_ns = start_ns + (uint64_t)FIRST_CAPTURE_S * 1000000000u;
    pthread_t writer;
    if (pthread_create(&writer, NULL, capture_writer, NULL)) {
        fprintf(stderr, "[j204-cap] could not start writer\n");
        return;
    }
    pthread_detach(writer);
    __atomic_store_n(&enabled, 1, __ATOMIC_RELEASE);
    fprintf(stderr, "[j204-cap] armed: %u jobs from %u s, at most one every %u ms\n",
            CAPTURE_LIMIT, FIRST_CAPTURE_S, CAPTURE_GAP_MS);
}
#endif
