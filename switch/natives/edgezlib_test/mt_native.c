/* mt_native.c -- the native's per-thread state under real threads: 4 threads, each with its own spu_context, call ez_model (the native's
 * decision + decode + stores) on real PSARC blocks and compare the output bytes with a direct zlib inflate of the same block; threads end
 * (the pthread key destructor frees the per-thread zlib stream and buffers). Meant for -fsanitize=address,undefined or thread.
 *   mt_native <blocks.tsv> <calls per thread> */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <zlib.h>

#include "spu_context.h"
#include "spu_helpers.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*)) { (void)image_id; (void)addr; (void)fn; return 0; }
void (spu_drain_call)(spu_context* c, uint32_t pc) { (void)c; (void)pc; }
void spu_0000_at_007FA100_spu_func_00003D80(spu_context* c) { (void)c; }
void spu_halt(void* c) { (void)c; }
void spu_stop(void* c) { (void)c; }
#include "edgezlib_native.c"

static const char* g_tsv; static unsigned g_calls;
static long g_fail;

static void* worker(void* p)
{
    const unsigned id = (unsigned)(uintptr_t)p;
    spu_context* c = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~63ull);
    memset(c, 0, sizeof *c); c->ls = c->ls_store;
    FILE* f = fopen(g_tsv, "r");
    char line[1200], path[1100]; long off; unsigned cs, us, ei, n = 0;
    uint8_t* blk = (uint8_t*)malloc(0x10100); uint8_t* ref = (uint8_t*)malloc(0x10100);
    unsigned skip = id * 977 + 13;
    while (n < g_calls && fgets(line, sizeof line, f)) {
        if (skip) { skip--; continue; }
        skip = 7 + id;
        if (sscanf(line, "%1099[^\t]\t%ld\t%u\t%u\t%u", path, &off, &cs, &us, &ei) != 5 || cs > 0x10100) continue;
        int fd = open(path, O_RDONLY); if (fd < 0) continue;
        const ssize_t got = pread(fd, blk, cs, off); close(fd);
        if (got != (ssize_t)cs) continue;
        z_stream z; memset(&z, 0, sizeof z); inflateInit2(&z, -15);
        z.next_in = blk + 2; z.avail_in = cs - 2; z.next_out = ref; z.avail_out = us;
        const int r = inflate(&z, Z_FINISH); inflateEnd(&z);
        if (r != Z_STREAM_END) continue;
        const uint32_t in = 0xC480u + (n & 127), out = 0x1C500u + ((n * 7) & 127), sp = 0x3FE40u - 16u * (n & 31);
        memcpy(c->ls_store + in, blk + 2, cs - 2);
        memset(c->gpr, 0, sizeof c->gpr);
        c->gpr[0]._u32[0] = 0x3598; c->gpr[1]._u32[0] = sp; c->gpr[1]._u32[1] = sp - 0x36D80u;
        c->gpr[3]._u32[0] = out; c->gpr[4]._u32[0] = us; c->gpr[5]._u32[0] = in; c->gpr[6]._u32[0] = cs - 2;
        for (int k = 0; k < 8; k++) c->gpr[80 + k]._u32[0] = 0xA0 + k;
        unsigned why = 0;
        const int took = ez_model(c, &why);
        if (!took || memcmp(c->ls_store + out, ref, us) || c->gpr[3]._u32[0] || c->gpr[80]._u32[0] != 0xA0) {
            __atomic_add_fetch(&g_fail, 1, __ATOMIC_RELAXED);
            fprintf(stderr, "thread %u call %u: took %d why %u\n", id, n, took, why);
        }
        n++;
    }
    fclose(f); free(blk); free(ref); free(c);
    return 0;
}

int main(int argc, char** argv)
{
    g_tsv = argv[1]; g_calls = (unsigned)atoi(argv[2]);
    for (int round = 0; round < 3; round++) {            /* threads come and go: the key destructor runs at each end */
        pthread_t th[4];
        for (int i = 0; i < 4; i++) pthread_create(&th[i], 0, worker, (void*)(uintptr_t)i);
        for (int i = 0; i < 4; i++) pthread_join(th[i], 0);
    }
    printf("mt_native: 3 rounds x 4 threads x %u calls, failures %ld\n", g_calls, g_fail);
    return g_fail != 0;
}
