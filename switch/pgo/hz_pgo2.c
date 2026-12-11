/* fp3e pgo2: profile writer for the NON-renderer groups (SPU runtime, SPU natives, lifted SPU, lifted PPU).
 *
 * Same idea as hz_renderer_pgo.c (compiler-rt's own writer, bare-metal ELF, counters placed by a patched switch.ld,
 * a checkpoint from the launcher thread, fsync'd), with two differences:
 *   - one raw profile file per group. The patched linker script (switch/pgo/pgo2_build.py) places the profile sections of
 *     every group in its own contiguous range and defines __pgo2_<group>_{data,cnts,names}_{b,e} around it, so a group
 *     is written with lprofWriteDataImpl() over its own sub-ranges. A group file is a complete, self-contained raw profile.
 *   - the file is streamed through a private 64 KB copy buffer (s_copy, see sink_write); there is no whole-profile buffer.
 *     The lifted PPU group has counters of about 23 MB and the heap is not for that. Counters are plain 64-bit words that other cores may still be
 *     incrementing (-fprofile-update=single); an aligned 8-byte load is single-copy atomic on AArch64, so a word is always a
 *     value it held, never a torn one. A checkpoint is not a perfect snapshot (counters of one function may be a few events
 *     apart); for frequencies that is irrelevant.
 *
 * Files: <dir>/pgo2-<group>-<a|b>.profraw, slot alternating per group (a power loss during a write leaves the other slot
 * intact). Log: "[pgo2] t=NNNs <group> <slot> saved <bytes> B (<n> functions)" on stderr after the fsync.
 */
#include "InstrProfilingInternal.h"
#include "InstrProfiling.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef HZ_PGO2_DIR
#define HZ_PGO2_DIR "sdmc:/switch/infamous2-port/logs"
#endif

/* Bare-metal ELF: no atexit writer; the launcher thread checkpoints. */
int __llvm_profile_runtime;

#define PGO2_DECL(g) \
    extern char __pgo2_##g##_data_b[], __pgo2_##g##_data_e[], __pgo2_##g##_cnts_b[], __pgo2_##g##_cnts_e[], \
                __pgo2_##g##_names_b[], __pgo2_##g##_names_e[]
PGO2_DECL(rt);
PGO2_DECL(nat);
PGO2_DECL(spu);
PGO2_DECL(ppu);
PGO2_DECL(rest);

struct pgo2_group {
    const char *name;
    const __llvm_profile_data *data_b, *data_e;
    const char *cnts_b, *cnts_e, *names_b, *names_e;
    unsigned slot;   /* next slot to write: 0 = a, 1 = b */
};
#define PGO2_G(g) { #g, (const __llvm_profile_data *)__pgo2_##g##_data_b, (const __llvm_profile_data *)__pgo2_##g##_data_e, \
                    __pgo2_##g##_cnts_b, __pgo2_##g##_cnts_e, __pgo2_##g##_names_b, __pgo2_##g##_names_e, 0 }
static struct pgo2_group s_groups[] = { PGO2_G(rt), PGO2_G(nat), PGO2_G(spu), PGO2_G(ppu), PGO2_G(rest) };

typedef struct { FILE *file; uint64_t bytes; int failed; } pgo2_sink;

/* hz-0.186 (review): never hand the live counters to fwrite. A piece of at least the stdio buffer size goes to fsFileWrite
 * straight from the caller's memory, and Horizon reprotects the fully covered pages of an IPC send buffer to UserRead for
 * the duration of the request: a game thread bumping a counter in those pages would fault. Copy each piece into this
 * private, page-aligned buffer first (only the launcher thread writes it). */
static char s_copy[1 << 16] __attribute__((aligned(4096)));

static uint32_t sink_write(ProfDataWriter *writer, ProfDataIOVec *vectors, uint32_t count)
{
    static const char zeros[64];
    pgo2_sink *sink = writer->WriterCtx;
    for (uint32_t i = 0; i < count; ++i) {
        const ProfDataIOVec *v = &vectors[i];
        size_t length = v->ElmSize * v->NumElm;
        sink->bytes += length;
        if (v->Data) {
            const char *source = v->Data;
            for (size_t left = length; left && !sink->failed;) {
                size_t chunk = left < sizeof s_copy ? left : sizeof s_copy;
                memcpy(s_copy, source, chunk);
                if (fwrite(s_copy, 1, chunk, sink->file) != chunk) sink->failed = 1;
                source += chunk;
                left -= chunk;
            }
        } else if (v->UseZeroPadding) {
            for (size_t left = length; left;) {
                size_t chunk = left < sizeof zeros ? left : sizeof zeros;
                if (fwrite(zeros, 1, chunk, sink->file) != chunk) sink->failed = 1;
                left -= chunk;
            }
        }
    }
    return sink->failed ? 1 : 0;
}

/* Writes one group; returns the bytes written, 0 when the group is empty, -1 on failure. */
static long long write_group(struct pgo2_group *g, unsigned seconds)
{
    const uint64_t num_data = (uint64_t)(g->data_e - g->data_b);
    if (!num_data) return 0;
    char path[160];
    snprintf(path, sizeof path, HZ_PGO2_DIR "/pgo2-%s-%c.profraw", g->name, g->slot ? 'b' : 'a');
    const char *bits = __llvm_profile_begin_bitmap();   /* no MC/DC bitmaps: an empty range */
    const uint64_t expect = __llvm_profile_get_size_for_buffer_internal(
        g->data_b, g->data_e, g->cnts_b, g->cnts_e, bits, bits, g->names_b, g->names_e, NULL, NULL, NULL, NULL);
    FILE *file = fopen(path, "wb");
    if (!file) { fprintf(stderr, "[pgo2] t=%us %s open %s failed errno %d\n", seconds, g->name, path, errno); return -1; }
    static char io_buffer[1 << 16] __attribute__((aligned(4096)));
    setvbuf(file, io_buffer, _IOFBF, sizeof io_buffer);
    pgo2_sink sink = {file, 0, 0};
    ProfDataWriter writer = {sink_write, &sink};
    int ok = lprofWriteDataImpl(&writer, g->data_b, g->data_e, g->cnts_b, g->cnts_e, bits, bits, NULL, g->names_b, g->names_e,
                                NULL, NULL, NULL, NULL, 0, __llvm_profile_get_version()) == 0
             && !sink.failed && sink.bytes == expect;
    ok = ok && fflush(file) == 0 && fsync(fileno(file)) == 0;
    if (fclose(file) != 0) ok = 0;
    if (!ok) {
        fprintf(stderr, "[pgo2] t=%us %s %c FAILED (wrote %llu of %llu B)\n", seconds, g->name, g->slot ? 'b' : 'a',
                (unsigned long long)sink.bytes, (unsigned long long)expect);
        return -1;
    }
    fprintf(stderr, "[pgo2] t=%us %s %c saved %llu B (%llu functions)\n", seconds, g->name, g->slot ? 'b' : 'a',
            (unsigned long long)sink.bytes, (unsigned long long)num_data);
    g->slot ^= 1;
    return (long long)sink.bytes;
}

/* One checkpoint of every non-empty group; returns the number of groups written. Called from the launcher thread. */
int hz_pgo2_checkpoint(unsigned seconds)
{
    int written = 0;
    for (unsigned i = 0; i < sizeof s_groups / sizeof *s_groups; ++i)
        if (write_group(&s_groups[i], seconds) > 0) ++written;
    fflush(stderr);
    return written;
}

/* Seconds between checkpoints: PS3_PGO2_INTERVAL (env.txt), default 30 as the renderer writer. */
unsigned hz_pgo2_interval(void)
{
    const char *value = getenv("PS3_PGO2_INTERVAL");
    unsigned long v = value && *value ? strtoul(value, NULL, 0) : 30;
    return v >= 5 && v <= 3600 ? (unsigned)v : 30;
}

/* Start-up line: which groups carry counters (the build's group choice, checked on the console). */
void hz_pgo2_report(void)
{
    for (unsigned i = 0; i < sizeof s_groups / sizeof *s_groups; ++i) {
        const struct pgo2_group *g = &s_groups[i];
        fprintf(stderr, "[pgo2] group %s: %llu functions, counters %llu B\n", g->name,
                (unsigned long long)(g->data_e - g->data_b), (unsigned long long)(g->cnts_e - g->cnts_b));
    }
}
