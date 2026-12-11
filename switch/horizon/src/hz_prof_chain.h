/* Call chains for the sampling profile (hz_tls.c, hz_profile_run). Kept free of libnx so that a host test compiles this very file
 * (FR/round6/prof/test). Besides pc and lr, a sample carries two short chains, both read while the thread is paused:
 *   host chain   the aarch64 frame records: x29 points to {previous x29, return address}. The lifted functions are compiled by
 *                clang without -fomit-frame-pointer (aarch64 clang keeps a frame record in every non-leaf function), so this is
 *                the real host call stack: lifted functions, ps3_indirect_call, hooks, runtime helpers.
 *   guest chain  the PPC64 back chain of the guest stack. The lifted code writes its stack pointer to ctx->gpr[1] and its link
 *                register to ctx->lr whenever it calls out and its callee restores them on return, so [r1] is a caller's stack
 *                pointer and [caller + 16] the return address saved there: each saved address lies in the caller of one frame.
 *                ctx->lr itself lies in the innermost caller that has called out; it is kept as guest_lr. Up to 16 frames are kept.
 * Every read is checked first. A host frame must be 16-aligned, inside the sampled thread's own stack and above the one before.
 * A guest word must be inside the guest address range and in memory the kernel says is mapped readable (the guest window is a
 * reservation with 2 MiB slabs committed on demand, so an address in range can still be unmapped and a read of it would abort),
 * and a guest stack pointer must rise. Nothing here locks; the only call out is the caller's readability query.
 *
 * File v2 ("HZPROF2"): hz_prof_header, then records of header.record_bytes. A record starts with exactly the 24 bytes of a v1
 * record {u32 thread, u32 zero, u64 pc, u64 lr}; the second word is now `meta`. Little-endian. v1 ("HZPROF1") has a 32-byte
 * header {magic, code_ref, rate, threads} and only those 24-byte records; it is what is written unless HZ_PROFILE_CHAINS=1.
 * A record keeps header.guest_frames saved return addresses: 16, or 6 (a 104-byte record) when the 16-frame buffer would cost more than
 * HZ_PROF_DEEP_EXTRA_BYTES_LIMIT over the 6-frame one (hz_prof_choose_guest_frames). The in-memory hz_prof_sample always has room for 16. */
#ifndef HZ_PROF_CHAIN_H
#define HZ_PROF_CHAIN_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define HZ_PROF_MAGIC_V2 "HZPROF2"
#define HZ_PROF_GUEST_LOW 0x10000u          /* below this the guest has no mapped memory (null page) */
#define HZ_PROF_GUEST_HIGH 0xE0000000u      /* end of the guest address space the lifted code reads inline */

#define HZ_PROF_DEEP_EXTRA_BYTES_LIMIT 8000000ull   /* the most the 16-frame records may add over 6-frame ones in one profile buffer */

enum {
    HZ_PROF_HOST_FRAMES = 6,
    HZ_PROF_GUEST_FRAMES = 16,
    HZ_PROF_GUEST_FRAMES_LEAN = 6,              /* the depth before the 16-frame records, kept for a buffer that would be over the limit */
    HZ_PROF_DEEP_EXTRA_BYTES_PER_SAMPLE = (int)sizeof(uint32_t) * (HZ_PROF_GUEST_FRAMES - HZ_PROF_GUEST_FRAMES_LEAN),
    HZ_PROF_V1_RECORD_BYTES = 24,
    HZ_PROF_META_HOST_DEPTH_MASK = 0xF,
    HZ_PROF_META_GUEST_DEPTH_SHIFT = 4,
    HZ_PROF_META_GUEST_DEPTH_MASK = 0xF,
    HZ_PROF_META_GUEST_DEPTH_16 = 1 << 10,      /* the guest depth is 16: bits 4-7 then hold 15, so a reader that knows only them sees 15 frames, not 0 */
    HZ_PROF_META_HAS_STACK_BOUNDS = 1 << 8,     /* the thread's stack range was known and contained its sp: the host walk ran */
    HZ_PROF_META_HAS_GUEST_CONTEXT = 1 << 9,    /* the thread's ppu_context was read: guest_sp and guest_lr are set */
    HZ_PROF_STACK_ALIGNMENT = 16,
    HZ_PROF_FRAME_RECORD_BYTES = 16,
    HZ_PROF_CODE_ALIGNMENT = 4,
    HZ_PROF_MIN_CODE_ADDRESS = 0x1000,
    HZ_PROF_SAVED_LR_OFFSET = 16,               /* PPC64 ELF ABI: a frame's return address sits 16 bytes above its caller's stack pointer */
    HZ_PROF_PPU_CTX_GPR1_OFFSET = 8,            /* offsetof(ppu_context, gpr[1]) and offsetof(ppu_context, lr) of engine/runtime/ppu/ppu_context.h: */
    HZ_PROF_PPU_CTX_LR_OFFSET = 1032,           /* that header cannot be included next to libnx (u128), so the host test checks them */
    HZ_PROF_PPU_CTX_READ_BYTES = HZ_PROF_PPU_CTX_LR_OFFSET + 8
};

typedef struct {
    uint32_t thread, zero;
    uint64_t pc, lr;
} hz_prof_v1_sample;

typedef struct {
    uint32_t thread;
    uint32_t meta;                              /* v1: always 0. Bits 0-3 host depth, 4-7 guest depth (15 at most), then the HAS_ flags and DEPTH_16 */
    uint64_t pc, lr;
    uint64_t host[HZ_PROF_HOST_FRAMES];         /* return addresses from the frame records, innermost first; host[0] is the sampled function's caller if it has a frame */
    uint32_t guest[HZ_PROF_GUEST_FRAMES];       /* saved return addresses from the guest back chain, innermost first */
    uint32_t guest_sp;                          /* ctx->gpr[1] where the guest walk started */
    uint32_t guest_lr;                          /* ctx->lr, 0 if it is not a plausible guest code address */
} hz_prof_sample;

typedef struct {
    char magic[8];                              /* "HZPROF2\0" */
    uint64_t code_ref, rate, threads;           /* the first 32 bytes are the v1 header */
    uint32_t header_bytes, record_bytes, host_frames, guest_frames;
    uint32_t reserved[4];
} hz_prof_header;

_Static_assert(sizeof(hz_prof_v1_sample) == HZ_PROF_V1_RECORD_BYTES, "hz_prof_v1_sample is the on-disk v1 record");
_Static_assert(sizeof(hz_prof_sample) == 144, "hz_prof_sample is the on-disk v2 record");
_Static_assert(HZ_PROF_HOST_FRAMES <= HZ_PROF_META_HOST_DEPTH_MASK, "the host depth fits its 4 bits");
_Static_assert(HZ_PROF_GUEST_FRAMES <= HZ_PROF_META_GUEST_DEPTH_MASK + 1, "the guest depth fits its 4 bits plus the DEPTH_16 flag");
_Static_assert(HZ_PROF_META_GUEST_DEPTH_16 > HZ_PROF_META_HAS_GUEST_CONTEXT, "DEPTH_16 is a new bit: the bits an older file can have set stay as they were");
_Static_assert(offsetof(hz_prof_sample, pc) == 8 && offsetof(hz_prof_sample, lr) == 16, "a v2 record starts with the v1 record");
_Static_assert(HZ_PROF_V1_RECORD_BYTES == offsetof(hz_prof_sample, host), "v1 record = the first 24 bytes");
_Static_assert(sizeof(hz_prof_header) == 64, "hz_prof_header is the on-disk v2 header");
_Static_assert(offsetof(hz_prof_sample, guest_lr) == offsetof(hz_prof_sample, guest_sp) + sizeof(uint32_t), "guest_sp and guest_lr end the record together");
_Static_assert(sizeof(hz_prof_sample) == offsetof(hz_prof_sample, guest) + sizeof(uint32_t) * HZ_PROF_GUEST_FRAMES + 2 * sizeof(uint32_t),
               "a record is its fixed head, the guest frames, then guest_sp and guest_lr");
_Static_assert(sizeof(hz_prof_sample) - HZ_PROF_DEEP_EXTRA_BYTES_PER_SAMPLE == 104, "the 6-frame record is the 104 bytes of the round 6 file");

/* The on-disk record with `guest_frames` guest frames (at most HZ_PROF_GUEST_FRAMES). */
static inline uint32_t hz_prof_record_bytes(unsigned guest_frames)
{
    return (uint32_t)(offsetof(hz_prof_sample, guest) + sizeof(uint32_t) * guest_frames + 2 * sizeof(uint32_t));
}

/* 16 guest frames while the whole buffer's extra over 6-frame records stays within HZ_PROF_DEEP_EXTRA_BYTES_LIMIT, else 6. */
static inline unsigned hz_prof_choose_guest_frames(uint64_t capacity)
{
    return capacity <= HZ_PROF_DEEP_EXTRA_BYTES_LIMIT / HZ_PROF_DEEP_EXTRA_BYTES_PER_SAMPLE ? HZ_PROF_GUEST_FRAMES : HZ_PROF_GUEST_FRAMES_LEAN;
}

/* Writes `sample` as an on-disk record of `guest_frames` guest frames at `record`. */
static inline void hz_prof_pack_record(uint8_t *record, const hz_prof_sample *sample, unsigned guest_frames)
{
    const size_t guest_offset = offsetof(hz_prof_sample, guest);
    const size_t guest_bytes = sizeof(uint32_t) * guest_frames;
    memcpy(record, sample, guest_offset);
    memcpy(record + guest_offset, sample->guest, guest_bytes);
    memcpy(record + guest_offset + guest_bytes, &sample->guest_sp, 2 * sizeof(uint32_t));
}

static inline uint32_t hz_prof_record_meta(const uint8_t *record)
{
    uint32_t meta;
    memcpy(&meta, record + offsetof(hz_prof_sample, meta), sizeof meta);
    return meta;
}

static inline void hz_prof_fill_header(hz_prof_header *header, uint64_t code_ref, uint64_t rate, uint64_t threads, unsigned guest_frames)
{
    memset(header, 0, sizeof *header);
    memcpy(header->magic, HZ_PROF_MAGIC_V2, sizeof header->magic);
    header->code_ref = code_ref;
    header->rate = rate;
    header->threads = threads;
    header->header_bytes = (uint32_t)sizeof *header;
    header->record_bytes = hz_prof_record_bytes(guest_frames);
    header->host_frames = HZ_PROF_HOST_FRAMES;
    header->guest_frames = guest_frames;
}

/* A guest depth up to 15 is stored in its 4 bits exactly as before (older files decode unchanged); 16 is 15 plus the DEPTH_16 flag. */
static inline uint32_t hz_prof_pack_depths(unsigned host_depth, unsigned guest_depth)
{
    const unsigned stored_guest_depth = guest_depth < HZ_PROF_META_GUEST_DEPTH_MASK ? guest_depth : HZ_PROF_META_GUEST_DEPTH_MASK;
    const uint32_t depth_16 = guest_depth > HZ_PROF_META_GUEST_DEPTH_MASK ? HZ_PROF_META_GUEST_DEPTH_16 : 0;
    return (host_depth & HZ_PROF_META_HOST_DEPTH_MASK) | (stored_guest_depth << HZ_PROF_META_GUEST_DEPTH_SHIFT) | depth_16;
}

static inline unsigned hz_prof_meta_guest_depth(uint32_t meta)
{
    const unsigned stored_guest_depth = (meta >> HZ_PROF_META_GUEST_DEPTH_SHIFT) & HZ_PROF_META_GUEST_DEPTH_MASK;
    return stored_guest_depth + ((meta & HZ_PROF_META_GUEST_DEPTH_16) ? 1u : 0u);
}

/* What the records of a profile buffer hold: the end-of-run coverage line is printed from these counts. */
typedef struct {
    uint64_t stack_bounds, host, host_frames, guest_context, guest, guest_frames;
} hz_prof_coverage;

static inline hz_prof_coverage hz_prof_measure_coverage(const uint8_t *records, size_t record_bytes, uint64_t used)
{
    hz_prof_coverage coverage = { 0 };
    for (uint64_t k = 0; k < used; ++k) {
        const uint32_t meta = hz_prof_record_meta(records + k * record_bytes);
        const unsigned host_depth = meta & HZ_PROF_META_HOST_DEPTH_MASK;
        const unsigned guest_depth = hz_prof_meta_guest_depth(meta);
        coverage.host += host_depth != 0; coverage.host_frames += host_depth;
        coverage.guest += guest_depth != 0; coverage.guest_frames += guest_depth;
        coverage.guest_context += (meta & HZ_PROF_META_HAS_GUEST_CONTEXT) != 0;
        coverage.stack_bounds += (meta & HZ_PROF_META_HAS_STACK_BOUNDS) != 0;
    }
    return coverage;
}

/* Follows the frame records from `fp` (x29 of the paused thread) and stores up to `max` return addresses, innermost first;
 * returns how many. A record is read only if fp is 16-aligned, at or above the thread's sp and the whole 16-byte record is below
 * `stack_high` (the thread's own stack, known to be mapped). It is followed only to a higher address; a zero, unaligned or
 * tiny return address ends the chain (the outermost frame has x29 = 0 and x30 = 0). */
static inline unsigned hz_prof_walk_host_chain(uint64_t fp, uint64_t sp, uint64_t stack_high, uint64_t *frames, unsigned max)
{
    unsigned depth = 0;
    while (depth < max) {
        if (fp & (HZ_PROF_STACK_ALIGNMENT - 1)) break;
        if (fp < sp || stack_high < HZ_PROF_FRAME_RECORD_BYTES || fp > stack_high - HZ_PROF_FRAME_RECORD_BYTES) break;
        const uint64_t *record = (const uint64_t *)(uintptr_t)fp;
        const uint64_t next = record[0], return_address = record[1];
        if (return_address < HZ_PROF_MIN_CODE_ADDRESS || (return_address & (HZ_PROF_CODE_ALIGNMENT - 1))) break;
        frames[depth++] = return_address;
        if (next <= fp) break;
        fp = next;
    }
    return depth;
}

/* The end of the guest memory that may be read: the whole space below HZ_PROF_GUEST_HIGH, or the backed range ppu_vm_size. */
static inline uint32_t hz_prof_guest_limit(uint32_t ppu_vm_size)
{
    return ppu_vm_size && ppu_vm_size < HZ_PROF_GUEST_HIGH ? ppu_vm_size : HZ_PROF_GUEST_HIGH;
}

/* Asks whether the byte at `address` is mapped readable. If it is, stores the whole readable block around it, [*block_low,
 * *block_high), and returns non-zero; the answer must hold for every byte of that block (hz_tls.c: svcQueryMemory). */
typedef int (*hz_prof_query_readable_fn)(void *context, uintptr_t address, uintptr_t *block_low, uintptr_t *block_high);

/* One guest-stack walk's view of guest memory. The last block the query reported readable is kept, so the words of a walk that
 * lie in the same block (a guest stack is one or two slabs) cost one query, not one each. Make a new reader for every walk:
 * a block that was readable for one sample may be gone for the next. */
typedef struct {
    const uint8_t *guest_base;
    uint32_t guest_limit;
    hz_prof_query_readable_fn query_readable;
    void *query_context;
    uintptr_t readable_low, readable_high;      /* the cached block; empty until the first query succeeds */
} hz_prof_guest_reader;

static inline void hz_prof_guest_reader_init(hz_prof_guest_reader *reader, const uint8_t *guest_base, uint32_t guest_limit,
                                             hz_prof_query_readable_fn query_readable, void *query_context)
{
    reader->guest_base = guest_base;
    reader->guest_limit = guest_limit;
    reader->query_readable = query_readable;
    reader->query_context = query_context;
    reader->readable_low = reader->readable_high = 0;
}

static inline int hz_prof_block_contains(uintptr_t low, uintptr_t high, uintptr_t address, size_t bytes)
{
    return address >= low && address <= high && bytes <= high - address;
}

static inline int hz_prof_guest_host_readable(hz_prof_guest_reader *reader, uintptr_t host_address, size_t bytes)
{
    uintptr_t low, high;
    if (hz_prof_block_contains(reader->readable_low, reader->readable_high, host_address, bytes)) return 1;
    if (!reader->query_readable || !reader->query_readable(reader->query_context, host_address, &low, &high)) return 0;
    if (!hz_prof_block_contains(low, high, host_address, bytes)) return 0;
    reader->readable_low = low;
    reader->readable_high = high;
    return 1;
}

static inline int hz_prof_guest_read64(hz_prof_guest_reader *reader, uint32_t ea, uint64_t *value)
{
    uint64_t raw;
    if (!reader->guest_base || (ea & 7u) || ea < HZ_PROF_GUEST_LOW || (uint64_t)ea + sizeof raw > reader->guest_limit) return 0;
    if (!hz_prof_guest_host_readable(reader, (uintptr_t)(reader->guest_base + ea), sizeof raw)) return 0;
    memcpy(&raw, reader->guest_base + ea, sizeof raw);
    *value = __builtin_bswap64(raw);
    return 1;
}

/* A guest return address as it is kept in a 64-bit register: a 4-aligned, non-zero 32-bit code address. */
static inline int hz_prof_guest_code_address(uint64_t address)
{
    return address >= HZ_PROF_GUEST_LOW && address <= UINT32_MAX && !(address & (HZ_PROF_CODE_ALIGNMENT - 1));
}

/* Follows the PPC64 back chain from the guest stack pointer `sp` and stores up to `max` saved return addresses, innermost
 * first; returns how many. Each step reads the 16-aligned back chain word at sp (the caller's stack pointer, which must be
 * above sp and 16-aligned) and the return address saved at caller + 16; the walk ends at the first word that fails the checks,
 * including a word the kernel does not report as readable. */
static inline unsigned hz_prof_walk_guest_chain(hz_prof_guest_reader *reader, uint32_t sp, uint32_t *frames, unsigned max)
{
    unsigned depth = 0;
    while (depth < max) {
        uint64_t back_chain, saved_lr;
        if (sp & (HZ_PROF_STACK_ALIGNMENT - 1)) break;
        if (!hz_prof_guest_read64(reader, sp, &back_chain) || back_chain > UINT32_MAX) break;
        const uint32_t caller_sp = (uint32_t)back_chain;
        if (caller_sp <= sp || (caller_sp & (HZ_PROF_STACK_ALIGNMENT - 1))) break;
        if (caller_sp > UINT32_MAX - HZ_PROF_SAVED_LR_OFFSET) break;
        if (!hz_prof_guest_read64(reader, caller_sp + HZ_PROF_SAVED_LR_OFFSET, &saved_lr)) break;
        if (!hz_prof_guest_code_address(saved_lr)) break;
        frames[depth++] = (uint32_t)saved_lr;
        sp = caller_sp;
    }
    return depth;
}

/* gpr[1] and lr of a ppu_context that is already known to be readable for HZ_PROF_PPU_CTX_READ_BYTES. */
static inline void hz_prof_read_ppu_context(const void *context, uint64_t *gpr1, uint64_t *lr)
{
    memcpy(gpr1, (const uint8_t *)context + HZ_PROF_PPU_CTX_GPR1_OFFSET, sizeof *gpr1);
    memcpy(lr, (const uint8_t *)context + HZ_PROF_PPU_CTX_LR_OFFSET, sizeof *lr);
}

/* The guest part of a sample from the context's gpr[1] and lr, at most `max_frames` (HZ_PROF_GUEST_FRAMES at most) back-chain
 * frames. Returns the number stored. */
static inline unsigned hz_prof_fill_guest(hz_prof_sample *sample, hz_prof_guest_reader *reader, uint64_t gpr1, uint64_t lr, unsigned max_frames)
{
    unsigned depth = 0;
    sample->guest_lr = hz_prof_guest_code_address(lr) ? (uint32_t)lr : 0;
    if (gpr1 <= UINT32_MAX) {
        sample->guest_sp = (uint32_t)gpr1;
        depth = hz_prof_walk_guest_chain(reader, (uint32_t)gpr1, sample->guest, max_frames);
    }
    return depth;
}

#endif
