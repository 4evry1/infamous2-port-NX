/* PS3_SPU_DMA_GET: a shorter copy for the DMA GETs and PUTs of the SPU runtime (mfc_lean_get / mfc_lean_put / spu_put_copy in spu_dma.h).
 *
 * Console run 139 (hz-0.166-fp3): gm_copy_from, the copy of every GET (100% called from mfc_lean_get), is 2.70% of the busy samples; its
 * samples sit on the loads (62% on the four loads of the 64-byte step, 19% on the prefetch of the step, 6% on the 16-byte loop) --
 * memory latency -- and the rest is the head/tail handling of a function written for any alignment and any size, which a GET of this
 * title never needs: of 270,754 recorded transfers of 16 bytes or more, none had its local-store and main-memory addresses other than
 * 16-byte aligned together, and the size of such a transfer is a multiple of 16 (mfc_lean_check). The sizes are small: 16, 32, 48, 64, 80,
 * 96, 128, 144, 176, 256 are 85% of the GETs of the recorded jobs. For such a transfer gm_copy_from runs ~40 instructions of setup and
 * loop control around the 2-4 quadwords it moves.
 *
 * PS3_SPU_DMA_GET=<bits> (default 0 = off, the code as it was; read once, first use prints one line to stderr):
 *    1  an aligned transfer (main-memory address and size multiples of 16, size >= 16; the local-store side is plain memory and may have
 *       any alignment, the MFC check already makes it equal to the main-memory one) takes a short path: up to 64 bytes straight-line
 *       (the loads of the quadwords, then the stores), above that a loop of 64 bytes with the prefetch gm_copy_from has (one line,
 *       256 bytes ahead, the same addresses) without its per-step test, and a straight tail of 0-3 quadwords.
 *       Anything else (size under 16, a residue) calls gm_copy_from / gm_copy_to unchanged. GET and PUT.
 *    2  + a hint at the start of mfc_lean_get / mfc_lean_put: prefetch the first lines of the transfer's main-memory side (for reading
 *       on a GET, for writing on a PUT) before the checks of the command (~35 instructions, two acquire loads) run.
 *    4  + a deeper look-ahead in the loop of a long copy: GET: one line 1024 bytes ahead into L2 (PRFM PLDL2STRM) on top of the 256-byte
 *       one; PUT: the destination line 256 bytes ahead for writing (PSTL1KEEP; gm_copy_to has none).
 *    8  check mode (also PS3_SPU_DMA_GET_CHECK=1, which implies bit 1): after each GET the local store is compared with a second read of
 *       the main memory by gm_copy_from, after each PUT main memory with the local store; differences are counted and logged.
 *       (A concurrent writer of the same bytes can cause a difference that is not an error of the copy.)
 *    So PS3_SPU_DMA_GET=1 is the exact short path alone; 3 and 7 add hints. Any non-zero value turns the short path on (2 and 4 alone
 *    behave as 3 and 5). Hints are PRFM: no data moves, nothing is ordered, no fault.
 *
 * Exactness of bit 1. GET: the loads are the loads of gm_copy_from for such an address and size -- one volatile 16-byte load (LDR Q,
 * 16-byte aligned, which the header guarantees as two single-copy-atomic doublewords) per quadword, each quadword once, none outside
 * [g, g + n) -- and the stores go to the local store, which only the SPU's own thread reads. The order of the loads differs from the
 * 64-byte step's (the loads of the step are issued before its stores in both) only in that the straight-line forms use no loop; main
 * memory is read by relaxed loads either way, so no order among them is guaranteed or relied upon. PUT: the stores are the stores of
 * gm_copy_to for such an address and size, quadword by quadword ascending, each a volatile 16-byte store (STR Q): the same addresses,
 * sizes and order as the base code makes. The descending PUT into RSX memory (gm_copy_to_desc / _wide) is not touched. The tests
 * (host/get_unit.c, host/dma_diff.c, the AArch64 trace test) compare bytes, loads and stores with the base functions.
 *
 * Default on the PC builds: not compiled (PS3_SPU_DMA_GET_ENABLE=0); -DPS3_SPU_DMA_GET_ENABLE=1 for the host tests (needs PS3_GM_WIDE_COPY). */
#ifndef SPU_DMA_GET_H
#define SPU_DMA_GET_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../memory/guest_mem_atomic.h"

#ifndef PS3_SPU_DMA_GET_ENABLE
#  if defined(__SWITCH__) && defined(__aarch64__) && defined(PS3_GM_WIDE_COPY) && PS3_GM_WIDE_COPY
#    define PS3_SPU_DMA_GET_ENABLE 1
#  else
#    define PS3_SPU_DMA_GET_ENABLE 0
#  endif
#endif

#if PS3_SPU_DMA_GET_ENABLE

#ifdef PS3_SPU_DMA_TEST_COUNT                     /* host tests only */
extern unsigned long g_t_dmaget_fast, g_t_dmaget_fall, g_t_dmaput_fast, g_t_dmaput_fall;
#  define SPU_DMAGET_COUNT(c) ((void)__atomic_fetch_add(&(c), 1ul, __ATOMIC_RELAXED))
#else
#  define SPU_DMAGET_COUNT(c) ((void)0)
#endif

#define SPU_DMA_GET_COPY    1
#define SPU_DMA_GET_PF      2
#define SPU_DMA_GET_DEEP    4
#define SPU_DMA_GET_CHECK   8

#if defined(_MSC_VER)
__declspec(selectany) int g_spu_dma_get_cfg = -1;
#else
__attribute__((weak)) int g_spu_dma_get_cfg = -1;   /* -1 not read yet; else the bits above */
#endif
static __attribute__((noinline, cold)) int spu_dma_get_cfg_init(void)
{
    const char* e = getenv("PS3_SPU_DMA_GET");
    const char* c = getenv("PS3_SPU_DMA_GET_CHECK");
    long v = e && *e ? strtol(e, NULL, 10) : 0;
    if (v < 0) v = 0;
    if (v > 15) v = 15;
    if (c && c[0] == '1') v |= SPU_DMA_GET_CHECK | SPU_DMA_GET_COPY;
    if (v & SPU_DMA_GET_CHECK) v |= SPU_DMA_GET_COPY;
    int expect = -1;
    if (!__atomic_compare_exchange_n(&g_spu_dma_get_cfg, &expect, (int)v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return expect;                              /* another thread read it first: it prints the line */
    fprintf(stderr, "[spu-dma] PS3_SPU_DMA_GET=%ld: %s%s%s%s\n", v,
            v ? "aligned GET/PUT short path" : "off (gm_copy_from / gm_copy_to as before)",
            (v & SPU_DMA_GET_PF) ? ", early prefetch of the transfer's main-memory side" : "",
            (v & SPU_DMA_GET_DEEP) ? ", deeper prefetch in long copies" : "",
            (v & SPU_DMA_GET_CHECK) ? ", CHECK mode (every copy verified, differences logged)" : "");
    return (int)v;
}
static inline __attribute__((always_inline)) int spu_dma_get_cfg(void)
{
    int v = __atomic_load_n(&g_spu_dma_get_cfg, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) v = spu_dma_get_cfg_init();
    return v;
}

/* Only the opt-in flag is private to the channel owner. Keep sampling the
 * shared copy mode for GET, including when a diagnostic changes it. */
#if defined(SPU_DMA_STREAM_OWNER)
#define SPU_DMA_GET_STREAM 16
static int s_dma_stream = -1;
static __attribute__((cold, noinline)) int spu_dma_stream_init(void)
{
    const char* e = getenv("PS3_SPU_GET_STREAM");
    const int enabled = e && !strcmp(e, "1");
    int expected = -1;
    if (!__atomic_compare_exchange_n(&s_dma_stream, &expected, enabled, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return expected;
    if (enabled)
        fprintf(stderr, "[spu-dma] PS3_SPU_GET_STREAM=1: early GET hints, 128-byte loop\n");
    return enabled;
}
static inline __attribute__((always_inline)) int spu_dma_read_cfg(void)
{
    const int cfg = spu_dma_get_cfg();
    if (!cfg || (cfg & SPU_DMA_GET_DEEP)) return cfg;
    int enabled = __atomic_load_n(&s_dma_stream, __ATOMIC_RELAXED);
    if (__builtin_expect(enabled < 0, 0)) enabled = spu_dma_stream_init();
    return enabled ? cfg | SPU_DMA_GET_STREAM | SPU_DMA_GET_PF : cfg;
}
#else
#define spu_dma_read_cfg spu_dma_get_cfg
#endif

/* the hints */
#if defined(__aarch64__)
#  define SPU_DMA_PF_L2(p) __asm__ __volatile__("prfm pldl2strm, [%0]" : : "r"(p))
#else
#  define SPU_DMA_PF_L2(p) __builtin_prefetch((p), 0, 1)
#endif
/* a transfer's main-memory side: the first line, and the second for a transfer of more than 64 bytes. A prefetch does not fault. */
static inline __attribute__((always_inline)) void spu_dma_pf_get(uint64_t ea, uint32_t size)
{
    /* A hint may precede address validation. Do not form an out-of-bounds
     * C pointer by adding an untrusted offset to the guest mapping. */
    const uintptr_t p = (uintptr_t)vm_base + (uint32_t)ea;
    __builtin_prefetch((const void*)p, 0, 0);
    if (size > 64) __builtin_prefetch((const void*)(p + 64), 0, 0);
}
static inline __attribute__((always_inline)) void spu_dma_pf_put(uint64_t ea, uint32_t size)
{
    const uint8_t* p = vm_base + (uint32_t)ea;
    __builtin_prefetch(p, 1, 3);
    if (size > 64) __builtin_prefetch(p + 64, 1, 3);
}

#if defined(SPU_DMA_STREAM_OWNER)
/* Only the destination is private. Keep each guest read volatile, in order
 * and exactly once even at the tail. LS destinations can be unaligned. */
static inline __attribute__((always_inline)) void spu_dma_get_pair(uint8_t* d, const uint8_t* g)
{
    const gm_v128 a = gm_ld128(g), b = gm_ld128(g + 16), c = gm_ld128(g + 32), e = gm_ld128(g + 48);
    const gm_v128 f = gm_ld128(g + 64), h = gm_ld128(g + 80), j = gm_ld128(g + 96), k = gm_ld128(g + 112);
    memcpy(d, &a, 16); memcpy(d + 16, &b, 16); memcpy(d + 32, &c, 16); memcpy(d + 48, &e, 16);
    memcpy(d + 64, &f, 16); memcpy(d + 80, &h, 16); memcpy(d + 96, &j, 16); memcpy(d + 112, &k, 16);
}
static __attribute__((noinline)) void spu_dma_get_stream(uint8_t* d, const uint8_t* g, size_t n)
{
    enum { STEP = 128, AHEAD = 4 * STEP };
    while (n >= AHEAD + STEP) {
        __builtin_prefetch(g + AHEAD, 0, 0);
        __builtin_prefetch(g + AHEAD + STEP / 2, 0, 0);
        spu_dma_get_pair(d, g);
        n -= STEP; d += STEP; g += STEP;
    }
    while (n >= STEP) {
        spu_dma_get_pair(d, g);
        n -= STEP; d += STEP; g += STEP;
    }
    for (size_t i = 0; i < n; i += 16) {
        const gm_v128 a = gm_ld128(g + i);
        memcpy(d + i, &a, 16);
    }
}
#endif

/* ---- GET: main memory -> local store; g and d 16-byte aligned, n a multiple of 16, n > 64 ---- */
static __attribute__((noinline)) void spu_dma_get_big(uint8_t* d, const uint8_t* g, size_t n, int cfg)
{
    size_t i = 0;
    if (n > 256) {
        const size_t lim = n - 256;                 /* steps with a line to prefetch 256 bytes ahead: gm_copy_from's `i + 256 < n` */
        if ((cfg & SPU_DMA_GET_DEEP) && n > 1280) {
            const size_t lim2 = n - 1024;
            for (; i < lim2; i += 64) {
                SPU_DMA_PF_L2(g + i + 1024);
                __builtin_prefetch(g + i + 256, 0, 0);
                const gm_v128 a = gm_ld128(g + i), b = gm_ld128(g + i + 16), c = gm_ld128(g + i + 32), e = gm_ld128(g + i + 48);
                memcpy(d + i, &a, 16); memcpy(d + i + 16, &b, 16); memcpy(d + i + 32, &c, 16); memcpy(d + i + 48, &e, 16);
            }
        }
        for (; i < lim; i += 64) {
            __builtin_prefetch(g + i + 256, 0, 0);
            const gm_v128 a = gm_ld128(g + i), b = gm_ld128(g + i + 16), c = gm_ld128(g + i + 32), e = gm_ld128(g + i + 48);
            memcpy(d + i, &a, 16); memcpy(d + i + 16, &b, 16); memcpy(d + i + 32, &c, 16); memcpy(d + i + 48, &e, 16);
        }
    }
    for (; i + 64 <= n; i += 64) {
        const gm_v128 a = gm_ld128(g + i), b = gm_ld128(g + i + 16), c = gm_ld128(g + i + 32), e = gm_ld128(g + i + 48);
        memcpy(d + i, &a, 16); memcpy(d + i + 16, &b, 16); memcpy(d + i + 32, &c, 16); memcpy(d + i + 48, &e, 16);
    }
    if (i < n) {                                    /* 16, 32 or 48 bytes left */
        const size_t r = n - i;
        const gm_v128 a = gm_ld128(g + i);
        if (r == 16) { memcpy(d + i, &a, 16); return; }
        const gm_v128 b = gm_ld128(g + i + 16);
        if (r == 32) { memcpy(d + i, &a, 16); memcpy(d + i + 16, &b, 16); return; }
        const gm_v128 c = gm_ld128(g + i + 32);
        memcpy(d + i, &a, 16); memcpy(d + i + 16, &b, 16); memcpy(d + i + 32, &c, 16);
    }
}

/* the CHECK mode's comparison: a second read of main memory by gm_copy_from against what the copy left in the local store */
static unsigned long s_dmaget_chk_n, s_dmaget_chk_bad;
static __attribute__((noinline, cold)) void spu_dma_chk_cmp(const char* what, const uint8_t* ls, const uint8_t* g, size_t n, int put)
{
    uint8_t tmp[4096];
    int bad = 0;
    for (size_t off = 0; off < n && !bad; off += sizeof tmp) {
        const size_t k = n - off < sizeof tmp ? n - off : sizeof tmp;
        gm_copy_from(tmp, g + off, k);
        if (memcmp(tmp, ls + off, k)) bad = 1;
    }
    const unsigned long total = __atomic_add_fetch(&s_dmaget_chk_n, 1ul, __ATOMIC_RELAXED);
    if (bad) {
        const unsigned long nb = __atomic_add_fetch(&s_dmaget_chk_bad, 1ul, __ATOMIC_RELAXED);
        if (nb <= 8)
            fprintf(stderr, "[spu-dma] PS3_SPU_DMA_GET CHECK: %s of %zu bytes at ls=%p g=%p DIFFERS (%lu of %lu so far)\n", what, n, (const void*)ls, (const void*)g, nb, total);
    }
    (void)put;
    if ((total & 0xFFFFFul) == 0)
        fprintf(stderr, "[spu-dma] PS3_SPU_DMA_GET CHECK: %lu transfers checked, %lu differ\n", total, __atomic_load_n(&s_dmaget_chk_bad, __ATOMIC_RELAXED));
}

/* GET of n bytes from main memory g into the local store at d (cfg != 0). Only g and n decide: the destination is plain memory written with
 * memcpy, any alignment of it is exact (the local store of a SPURS job is 16-byte aligned anyway). The loads are 16-byte quadwords at
 * 16-byte-aligned guest addresses (as gm_copy_from's), each quadword of [g, g + n) once, nothing outside. A 16-byte GET at an aligned
 * address is gm_copy_from's own special case; anything else that is not "g aligned, n a multiple of 16, n != 0" is gm_copy_from. */
static inline __attribute__((always_inline)) void spu_dma_get_copy(void* dst, const uint8_t* g, size_t n, int cfg)
{
    uint8_t* d = (uint8_t*)dst;
    if (n == 16) {
        if (__builtin_expect(((uintptr_t)g & 15u) != 0, 0)) { SPU_DMAGET_COUNT(g_t_dmaget_fall); gm_copy_from(d, g, n); }
        else { SPU_DMAGET_COUNT(g_t_dmaget_fast); const gm_v128 a = gm_ld128(g); memcpy(d, &a, 16); }
    } else if (__builtin_expect((((uintptr_t)g | n) & 15u) != 0 || n == 0, 0)) {
        SPU_DMAGET_COUNT(g_t_dmaget_fall);
        gm_copy_from(d, g, n);
    } else {
        SPU_DMAGET_COUNT(g_t_dmaget_fast);
        if (n <= 64) {                              /* 32, 48 or 64 */
            const gm_v128 a = gm_ld128(g), b = gm_ld128(g + 16);
            if (n == 32) { memcpy(d, &a, 16); memcpy(d + 16, &b, 16); }
            else {
                const gm_v128 c = gm_ld128(g + 32);
                if (n == 64) { const gm_v128 e = gm_ld128(g + 48); memcpy(d, &a, 16); memcpy(d + 16, &b, 16); memcpy(d + 32, &c, 16); memcpy(d + 48, &e, 16); }
                else { memcpy(d, &a, 16); memcpy(d + 16, &b, 16); memcpy(d + 32, &c, 16); }
            }
        }
#if defined(SPU_DMA_STREAM_OWNER)
        else if ((cfg & SPU_DMA_GET_STREAM) && n >= 128 && !(cfg & SPU_DMA_GET_DEEP))
            spu_dma_get_stream(d, g, n);
#endif
        else spu_dma_get_big(d, g, n, cfg);
    }
    if (__builtin_expect(cfg & SPU_DMA_GET_CHECK, 0)) spu_dma_chk_cmp("GET", d, g, n, 0);
}

/* ---- PUT: local store -> main memory, ascending; g and s 16-byte aligned, n a multiple of 16, n > 64 ---- */
static __attribute__((noinline)) void spu_dma_put_big(uint8_t* g, const uint8_t* s, size_t n, int cfg)
{
    size_t i = 0;
    if ((cfg & SPU_DMA_GET_DEEP) && n > 256) {
        const size_t lim = n - 256;
        for (; i < lim; i += 64) {
            __builtin_prefetch(g + i + 256, 1, 3);
            gm_v128 a, b, c, e;
            memcpy(&a, s + i, 16); memcpy(&b, s + i + 16, 16); memcpy(&c, s + i + 32, 16); memcpy(&e, s + i + 48, 16);
            gm_st128(g + i, a); gm_st128(g + i + 16, b); gm_st128(g + i + 32, c); gm_st128(g + i + 48, e);
        }
    }
    for (; i + 64 <= n; i += 64) {
        gm_v128 a, b, c, e;
        memcpy(&a, s + i, 16); memcpy(&b, s + i + 16, 16); memcpy(&c, s + i + 32, 16); memcpy(&e, s + i + 48, 16);
        gm_st128(g + i, a); gm_st128(g + i + 16, b); gm_st128(g + i + 32, c); gm_st128(g + i + 48, e);
    }
    if (i < n) {                                    /* 16, 32 or 48 bytes left */
        const size_t r = n - i;
        gm_v128 a, b, c;
        memcpy(&a, s + i, 16);
        gm_st128(g + i, a);
        if (r == 16) return;
        memcpy(&b, s + i + 16, 16);
        gm_st128(g + i + 16, b);
        if (r == 32) return;
        memcpy(&c, s + i + 32, 16);
        gm_st128(g + i + 32, c);
    }
}
/* PUT of n bytes (n >= 16, a multiple of 16, g 16-byte aligned: the caller tested; the local-store source is read with memcpy, any alignment is
 * exact) from the local store to main memory, quadword stores ascending: gm_copy_to's stores for such an address and size. */
static inline __attribute__((always_inline)) void spu_dma_put_copy(uint8_t* g, const void* src, size_t n, int cfg)
{
    const uint8_t* s = (const uint8_t*)src;
    SPU_DMAGET_COUNT(g_t_dmaput_fast);
    if (n <= 32) {                                  /* 16 or 32 */
        gm_v128 a;
        memcpy(&a, s, 16);
        gm_st128(g, a);
        if (n == 32) { gm_v128 b; memcpy(&b, s + 16, 16); gm_st128(g + 16, b); }
    } else if (n <= 64) {                           /* 48 or 64 */
        gm_v128 a, b, c;
        memcpy(&a, s, 16); memcpy(&b, s + 16, 16); memcpy(&c, s + 32, 16);
        gm_st128(g, a); gm_st128(g + 16, b); gm_st128(g + 32, c);
        if (n == 64) { gm_v128 e; memcpy(&e, s + 48, 16); gm_st128(g + 48, e); }
    } else spu_dma_put_big(g, s, n, cfg);
    if (__builtin_expect(cfg & SPU_DMA_GET_CHECK, 0)) spu_dma_chk_cmp("PUT", s, g, n, 1);
}

#endif /* PS3_SPU_DMA_GET_ENABLE */
#endif /* SPU_DMA_GET_H */
