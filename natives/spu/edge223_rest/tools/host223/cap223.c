/* cap223.c -- capture the entry state of Edge (image 223) functions during a job replay (a native that always declines).
 * CAP223_ADDRS=<hex,hex,...> (up to 32 addresses; the lifted copy must have a hook at each), CAP223_DIR=<dir>, CAP223_MAX (default 300 per address):
 * the first calls of each address are written as <dir>/<ADDR>_<n>.cap: magic "E223CAP1", 8 uint32 (addr, image_id, resident_ovl, pc, host_depth,
 * int_enable, call number, thread), the 128 registers (2048 bytes), the 256 KB local store, then event_mask, event_status, irq_saved.
 * Every call is counted; the counts go to stderr at exit. The native returns 0: the lifted function runs and the replay compares as if nothing was there. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "spu_context.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));

#define NA 32
static uint32_t k_addr[NA];
static int k_n;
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
            fwrite("E223CAP1", 1, 8, f); fwrite(h, 4, 8, f); fwrite(ctx->gpr, 16, 128, f); fwrite(ctx->ls, 1, SPU_LS_SIZE, f);
            uint32_t e[3] = { (uint32_t)ctx->event_mask, (uint32_t)ctx->event_status, (uint32_t)ctx->irq_saved };
            fwrite(e, 4, 3, f);
            fclose(f);
        }
    }
    return 0;
}
#define W(k) static int cap_##k(spu_context* c) { return cap(c, k); }
W(0) W(1) W(2) W(3) W(4) W(5) W(6) W(7) W(8) W(9) W(10) W(11) W(12) W(13) W(14) W(15)
W(16) W(17) W(18) W(19) W(20) W(21) W(22) W(23) W(24) W(25) W(26) W(27) W(28) W(29) W(30) W(31)
static int (*const k_fn[NA])(spu_context*) = { cap_0, cap_1, cap_2, cap_3, cap_4, cap_5, cap_6, cap_7, cap_8, cap_9, cap_10, cap_11, cap_12, cap_13, cap_14, cap_15,
                                               cap_16, cap_17, cap_18, cap_19, cap_20, cap_21, cap_22, cap_23, cap_24, cap_25, cap_26, cap_27, cap_28, cap_29, cap_30, cap_31 };

__attribute__((constructor)) static void cap_register(void)
{
    const char* m = getenv("CAP223_MAX");
    if (m && *m) s_max = (unsigned)atoi(m);
    s_dir = getenv("CAP223_DIR");
    const char* a = getenv("CAP223_ADDRS");
    while (a && *a && k_n < NA) {
        char* end;
        k_addr[k_n] = (uint32_t)strtoul(a, &end, 16);
        if (end == a) break;
        a = *end == ',' ? end + 1 : end;
        spu_native_register(223, k_addr[k_n], k_fn[k_n]);
        k_n++;
    }
}
__attribute__((destructor)) static void cap_report(void)
{
    for (int k = 0; k < k_n; k++) fprintf(stderr, "[cap223] 0x%X: %lu calls\n", k_addr[k], s_calls[k]);
}
