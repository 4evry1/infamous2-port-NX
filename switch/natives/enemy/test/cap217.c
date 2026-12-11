/* cap217.c -- capture the entry state of job-217 functions during a job replay (a native that always declines).
 * CAP217_DIR=<dir>: the first CAP217_MAX (default 300 per address; 0x46D0 only keeps every call up to the cap) calls of each hooked
 * address are written as <dir>/<addr>_<n>.cap: magic, then a header of 8 uint32 (addr, image_id, resident_ovl, pc, host_depth,
 * int_enable, call number, thread), the 128 registers (2048 bytes) and the 256 KB local store. Every call is counted; the counts go
 * to stderr at exit. The native returns 0: the lifted function runs and the replay compares as if nothing was there. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "spu_context.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));

#define NA 6
static const uint32_t k_addr[NA] = { 0x46D0, 0x6740, 0x5E58, 0x4078, 0x4150, 0x6CA8 };
static unsigned long s_calls[NA];
static unsigned s_max = 300;
static const char* s_dir;

static int cap(spu_context* ctx, int k)
{
    const unsigned long n = __atomic_add_fetch(&s_calls[k], 1, __ATOMIC_RELAXED);
    if (s_dir && n <= s_max) {
        char p[512];
        snprintf(p, sizeof p, "%s/%04X_%05lu.cap", s_dir, k_addr[k], n);
        FILE* f = fopen(p, "wb");
        if (f) {
            uint32_t h[8] = { k_addr[k], (uint32_t)ctx->image_id, (uint32_t)ctx->resident_ovl, ctx->pc, ctx->host_depth, (uint32_t)ctx->int_enable,
                              (uint32_t)n, (uint32_t)(uintptr_t)pthread_self() };
            fwrite("J217CAP1", 1, 8, f); fwrite(h, 4, 8, f); fwrite(ctx->gpr, 16, 128, f); fwrite(ctx->ls, 1, SPU_LS_SIZE, f);
            fclose(f);
        }
    }
    return 0;
}
#define W(k) static int cap_##k(spu_context* c) { return cap(c, k); }
W(0) W(1) W(2) W(3) W(4) W(5)
static int (*const k_fn[NA])(spu_context*) = { cap_0, cap_1, cap_2, cap_3, cap_4, cap_5 };

__attribute__((constructor)) static void cap_register(void)
{
    const char* m = getenv("CAP217_MAX");
    if (m && *m) s_max = (unsigned)atoi(m);
    s_dir = getenv("CAP217_DIR");
    for (int k = 0; k < NA; k++) spu_native_register(217, k_addr[k], k_fn[k]);
}
__attribute__((destructor)) static void cap_report(void)
{
    for (int k = 0; k < NA; k++) fprintf(stderr, "[cap217] 0x%X: %lu calls\n", k_addr[k], s_calls[k]);
}
