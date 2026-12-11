/* spu_list_pf.h (PS3_SPU_LIST_PF): the look-ahead prefetch of DMA lists. A prefetch cannot change what a list does, so what is
 * checked is that it is what it says: every element of a list is looked at exactly <depth> elements before it is copied (or at
 * the start of the list), never an element past the end of the list, only addresses inside the element's own transfer, the first
 * and the last line of it always, reads for GET lists and writes for PUT lists, none for an empty element, and that the
 * environment variable selects the depths.
 *
 * Build (host): cc -O2 -DPS3_SPU_LIST_PF_ENABLE=1 -I.. test_spu_list_pf.c -o t   Run: ./t [random-lists [seed]]
 * __builtin_prefetch is replaced by a recorder, so the test needs no memory behind vm_base. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include "../spu_context.h"

uint8_t* vm_base;                 /* never dereferenced here: the prefetch recorder only keeps the address */
static inline int mfc_is_get(uint32_t cmd) { return (cmd & 0x40) != 0; }
static inline int mfc_is_put(uint32_t cmd) { return (cmd & 0x20) != 0 && !mfc_is_get(cmd); }

#define PF_MAX 256                /* 40 elements x at most 5 prefetches */
static struct { const uint8_t* p; int rw; } pf[PF_MAX];
static int pf_n;
static void test_prefetch(const void* p, int rw, int loc) { (void)loc; if (pf_n < PF_MAX) { pf[pf_n].p = (const uint8_t*)p; pf[pf_n].rw = rw; } pf_n++; }
#define __builtin_prefetch(p, rw, loc) test_prefetch((p), (rw), (loc))
#include "../spu_list_pf.h"
#undef __builtin_prefetch

static uint64_t s_rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { s_rng ^= s_rng >> 12; s_rng ^= s_rng << 25; s_rng ^= s_rng >> 27; return s_rng * 0x2545F4914F6CDD1Dull; }
static long bad, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { if (bad++ < 12) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static spu_context* ctx;
static int s_errfd = -1;
static void quiet(int on)             /* the header prints one line each time it reads the variable; the test reads it often */
{
    fflush(stderr);
    if (on) { s_errfd = dup(2); int n = open("/dev/null", O_WRONLY); if (n >= 0) { dup2(n, 2); close(n); } }
    else if (s_errfd >= 0) { dup2(s_errfd, 2); close(s_errfd); s_errfd = -1; }
}
static void put32(uint32_t lsa, uint32_t v) { ctx->ls[lsa] = (uint8_t)(v >> 24); ctx->ls[lsa + 1] = (uint8_t)(v >> 16); ctx->ls[lsa + 2] = (uint8_t)(v >> 8); ctx->ls[lsa + 3] = (uint8_t)v; }

/* what mfc_run_list does with the helpers (spu_dma.h), over the list at `lsa` of `n` elements; returns the iteration of each prefetch */
static unsigned run_pf(uint32_t lsa, uint32_t n, uint32_t cmd, int at_iter[PF_MAX], int* count)
{
    pf_n = 0;
    const unsigned d = spu_list_pf_begin(ctx, lsa, n, cmd);
    int c = 0;
    for (int k = 0; k < pf_n && k < PF_MAX; k++) at_iter[k] = -1;          /* at the start of the list */
    for (uint32_t i = 0; i < n; i++) {
        const int before = pf_n;
        if (d && i + d < n) spu_list_pf_elem(ctx, lsa + (i + d) * 8u, mfc_is_get(cmd));
        for (int k = before; k < pf_n && k < PF_MAX; k++) at_iter[k] = (int)i;
    }
    c = pf_n;
    *count = c;
    return d;
}

static void one_list(uint32_t n, uint32_t cmd, unsigned want_depth)
{
    const uint32_t lsa = 0x1000;
    uint32_t size[64], ea[64];
    memset(ctx->ls, 0xFF, SPU_LS_SIZE);                /* anything read beyond the list is wild: 0x7FFF size, ea 0xFFFFFFFF */
    const uint32_t base = (uint32_t)(rnd() >> 24) & 0x07E00000u;     /* one base per list */
    for (uint32_t k = 0; k < n; k++) {
        const uint64_t r = rnd();
        size[k] = (r & 7) == 0 ? 0 : (r & 7) < 5 ? 1 + (uint32_t)((r >> 8) % 160) : (uint32_t)((r >> 8) % 0x4000);
        /* elements never overlap, so a prefetched address belongs to exactly one of them: slot k of a random base, a random start inside it */
        ea[k] = base + k * 0x8000u + (uint32_t)((r >> 40) & 0x3FFFu) % (0x7FFFu - (size[k] ? size[k] : 1u));
        put32(lsa + 8 * k, size[k] | ((uint32_t)(r >> 45) & 0x7FFF8000u) | ((r >> 60) & 1 ? 0x80000000u : 0u));   /* bits 15..31 (stall bit and reserved bits) are ignored: size = low 15 bits */
        put32(lsa + 8 * k + 4, ea[k]);
    }
    int at_iter[PF_MAX], count;
    const unsigned d = run_pf(lsa, n, cmd, at_iter, &count);
    CHECK(d == want_depth, "depth %u, wanted %u (cmd 0x%X, %u elements)", d, want_depth, cmd, n);
    if (!d) { CHECK(count == 0, "depth 0 but %d prefetches", count); return; }
    const int get = mfc_is_get(cmd);
    /* each prefetch belongs to exactly one element: classify by address */
    int lines_first[64] = {0}, lines_last[64] = {0}, seen_any[64] = {0}, mid1[64] = {0}, mid2[64] = {0};
    for (int k = 0; k < count && k < PF_MAX; k++) {
        int owner = -1;
        for (uint32_t e = 0; e < n; e++) {
            const uint8_t* p0 = vm_base + ea[e];
            if (size[e] && pf[k].p >= p0 && pf[k].p < p0 + size[e]) {
                if (owner >= 0 && ea[e] == ea[owner]) { continue; }          /* equal addresses (duplicate elements): take the first */
                owner = (int)e;
            }
        }
        CHECK(owner >= 0, "prefetch %d (%p) is inside no element's transfer", k, (const void*)pf[k].p);
        CHECK(pf[k].rw == (get ? 0 : 1), "prefetch %d is %s for a %s list", k, pf[k].rw ? "for write" : "for read", get ? "GET" : "PUT");
        if (owner < 0) continue;
        seen_any[owner] = 1;
        const uint8_t* p0 = vm_base + ea[owner];
        const uintptr_t line = (uintptr_t)pf[k].p >> 6;
        if (line == ((uintptr_t)p0 >> 6)) lines_first[owner] = 1;
        if (line == ((uintptr_t)(p0 + size[owner] - 1) >> 6)) lines_last[owner] = 1;
        if (pf[k].p == p0 + 64) mid1[owner] = 1;
        if (pf[k].p == p0 + 128) mid2[owner] = 1;
        /* the look-ahead: element `owner` is looked at at the start of the list (iteration -1) if it is among the first d, else at iteration owner - d */
        const int want_iter = (int)owner < (int)d ? -1 : (int)owner - (int)d;
        CHECK(at_iter[k] == want_iter, "element %d prefetched at iteration %d, wanted %d (depth %u)", owner, at_iter[k], want_iter, d);
    }
    for (uint32_t e = 0; e < n; e++) {
        CHECK(!size[e] == !seen_any[e], "element %u (size %u): prefetched %d", e, size[e], seen_any[e]);
        if (size[e]) {
            CHECK(lines_first[e], "element %u: first line not prefetched", e);
            CHECK(lines_last[e], "element %u: last line not prefetched", e);
            /* the address +64 is also the plain "last byte" of a 65-byte transfer */
            CHECK(!!mid1[e] == (size[e] > 128 || size[e] == 65) && !!mid2[e] == (size[e] > 128),
                  "element %u (size %u): the addresses +64 and +128 are %d,%d", e, size[e], mid1[e], mid2[e]);
        }
    }
    /* exactly the lines of the plan and no others: 1 (first line) + 1 if the last line differs + 2 for a transfer over 128 bytes; each element once.
     * An element past the list's end would be wild here (the store is 0xFF there: size 0x7FFF, address 0xFFFFFFFF) and fails the owner check above too. */
    int want_count = 0;
    for (uint32_t e = 0; e < n; e++)
        if (size[e]) {
            const uintptr_t a = (uintptr_t)(vm_base + ea[e]);
            want_count += 1 + (((a ^ (a + size[e] - 1)) >> 6) != 0) + (size[e] > 128 ? 2 : 0);
        }
    CHECK(count == want_count, "%d prefetches for the list, wanted %d", count, want_count);
}

static void env_case(const char* v, unsigned want_get, unsigned want_put, int want_stat)
{
    if (v) setenv("PS3_SPU_LIST_PF", v, 1); else unsetenv("PS3_SPU_LIST_PF");
    __atomic_store_n(&g_spu_list_pf, -1, __ATOMIC_RELAXED);
    int at_iter[PF_MAX], count;
    memset(ctx->ls, 0, SPU_LS_SIZE);
    const unsigned g = spu_list_pf_begin(ctx, 0x1000, 0, 0x44);
    const unsigned p = spu_list_pf_begin(ctx, 0x1000, 0, 0x24);
    (void)at_iter; (void)count;
    CHECK(g == want_get && p == want_put, "PS3_SPU_LIST_PF=%s: depths %u,%u, wanted %u,%u", v ? v : "(unset)", g, p, want_get, want_put);
    CHECK(((__atomic_load_n(&g_spu_list_pf, __ATOMIC_RELAXED) >> 16) & 1) == want_stat, "PS3_SPU_LIST_PF=%s: stat flag", v ? v : "(unset)");
}

int main(int argc, char** argv)
{
    const long lists = argc > 1 ? atol(argv[1]) : 200000;
    if (argc > 2) s_rng ^= (uint64_t)atol(argv[2]) * 0xD1342543DE82EF95ull;
    ctx = (spu_context*)calloc(1, sizeof(spu_context));
    vm_base = (uint8_t*)(uintptr_t)0x100000000000ull;
    if (!ctx) { puts("no memory"); return 2; }
    ctx->ls = ctx->ls_store;           /* what spu_context_init does for an ordinary context */
    quiet(1);
    /* the environment variable */
    env_case(NULL, 0, 0, 0);               /* off by default */
    env_case("4,2", 4, 2, 0);
    env_case("0", 0, 0, 0);
    env_case("6", 6, 2, 0);
    env_case("8,3", 8, 3, 0);
    env_case("2,0", 2, 0, 0);
    env_case("0,5", 0, 5, 0);
    env_case("4,2,1", 4, 2, 1);
    env_case("99,99", 32, 32, 0);
    env_case("-3,-4", 0, 0, 0);
    /* lists at the depths the variable can give, GET and PUT, lengths 0..40 */
    static const char* const settings[] = { "4,2", "1,1", "16,16", "32,32", "3,5", "0,0", "7,0", "0,7" };
    for (long it = 0; it < lists; it++) {
        const char* s = settings[it % (sizeof settings / sizeof settings[0])];
        if (it % 5000 == 0 || it < 8) { setenv("PS3_SPU_LIST_PF", s, 1); __atomic_store_n(&g_spu_list_pf, -1, __ATOMIC_RELAXED); }
        if (it >= 8 && it % 5000) { /* keep the setting of the block */ }
        const int v = __atomic_load_n(&g_spu_list_pf, __ATOMIC_RELAXED);
        const uint32_t n = (uint32_t)(rnd() % 41);
        const int get = (rnd() & 1);
        const uint32_t cmd = get ? ((rnd() & 1) ? 0x44u : 0x4Cu) : ((rnd() & 1) ? 0x24u : 0x2Cu);
        unsigned want = v < 0 ? 0 : (unsigned)(get ? (v & 0xFF) : ((v >> 8) & 0xFF));
        if (v < 0) { (void)spu_list_pf_begin(ctx, 0x1000, 0, cmd); want = (unsigned)(get ? (g_spu_list_pf & 0xFF) : ((g_spu_list_pf >> 8) & 0xFF)); }
        one_list(n, cmd, want);
    }
    quiet(0);
    free(ctx);
    if (bad) { printf("test_spu_list_pf: FAILED, %ld of %ld checks\n", bad, checks); return 1; }
    printf("test_spu_list_pf: ok (%ld checks over %ld random lists and the environment cases)\n", checks, lists);
    return 0;
}
