/* PS3_SPU_LIST_PF: look-ahead prefetch for DMA lists (mfc_run_list in spu_dma.h).
 *
 * A GET list copies its elements one after the other, and every element's source is guest memory the SPU's own thread
 * has not touched for a while, so the first load of each copy goes to DRAM. In console run 132 gm_copy_from (the copy of
 * every GET, 100% called from mfc_lean_get) is 4.4% of the busy samples of the five SPU worker threads, and 85% of its
 * samples sit on the loads of the 64-byte and 16-byte copy loops, the first load of each line: memory latency, not
 * instructions (the function is 0x160 bytes of head/tail handling that is hardly ever sampled). A list's next element's
 * source has been prefetched since hz-0.46 (one element ahead), but one element's copy is tens of cycles and a DRAM
 * access is some two hundred, so the prefetch only just starts when the data is wanted. PUT lists have the same shape
 * on the store side: spu_put_copy is 1.04%, 78% of it on two instructions that wait for the stores of lines the core
 * does not own yet.
 *
 * With PS3_SPU_LIST_PF=<get>[,<put>[,<stat>]] a list prefetches <get> elements ahead (GET lists: the source lines for
 * reading) and <put> elements ahead (PUT lists: the destination lines for writing), the first ones at the start of the
 * list. 0 for <get> = the single-element look-ahead that was there before; <put> = 0 = none. Default 0,0 (the list code as it was
 * before this header: the depth is not yet timed on the console; PS3_SPU_LIST_PF=4,2 is the setting to try first).
 * <stat> = 1 prints, every 10 s, how many lists and elements went by.
 *
 * Exactness: a prefetch is a hint. It moves no data the program can see, orders against nothing, and cannot fault (an
 * address outside the committed guest memory just drops it; the one-element look-ahead it replaces already did the
 * same with the same addresses). It reads two words of the list element it looks at (size, address) from the local
 * store, as the loop itself does when it gets there; the list is not changed by the prefetch. So the guest-visible
 * result of a list is the same whatever the depth, and there is no check mode: nothing here can differ to compare.
 * The proof is that the replay oracle's final states are unchanged with it on (and with it at 1 and 16). */
#ifndef SPU_LIST_PF_H
#define SPU_LIST_PF_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* The Switch build has it; the PC builds keep their lists as they were unless -DPS3_SPU_LIST_PF_ENABLE=1 (the replay oracle does that). */
#ifndef PS3_SPU_LIST_PF_ENABLE
#  ifdef __SWITCH__
#    define PS3_SPU_LIST_PF_ENABLE 1
#  else
#    define PS3_SPU_LIST_PF_ENABLE 0
#  endif
#endif

#if PS3_SPU_LIST_PF_ENABLE
#  if defined(_MSC_VER)
__declspec(selectany) int g_spu_list_pf = -1;
#  else
__attribute__((weak)) int g_spu_list_pf = -1;     /* -1 not read yet; else get | put << 8 | stat << 16 */
#  endif
static SPU_THREAD_LOCAL unsigned long long t_lpf_lists[2], t_lpf_elems[2];     /* [0] GET, [1] PUT; handed on every 64K elements (stat) */
static unsigned long long s_lpf_lists[2], s_lpf_elems[2], s_lpf_t0;

static __attribute__((noinline, cold)) int spu_list_pf_init(void)
{
    const char* e = getenv("PS3_SPU_LIST_PF");
    long g = 0, p = 0, st = 0;                        /* off by default until the depth has been timed on the console */
    if (e && *e) {
        char* q;
        g = strtol(e, &q, 10);
        if (*q == ',') { p = strtol(q + 1, &q, 10); if (*q == ',') st = strtol(q + 1, &q, 10); } else p = g > 0 ? 2 : 0;
        if (g < 0) g = 0;
        if (g > 32) g = 32;
        if (p < 0) p = 0;
        if (p > 32) p = 32;
    }
    const int v = (int)g | ((int)p << 8) | ((st ? 1 : 0) << 16);
    int expect = -1;
    if (!__atomic_compare_exchange_n(&g_spu_list_pf, &expect, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return expect;   /* another thread read it first: it prints the line */
    fprintf(stderr, "[spu-dma] PS3_SPU_LIST_PF: GET lists prefetch %ld element(s) ahead%s, PUT lists %ld%s%s\n",
            g ? g : 1L, g ? "" : " (the single-element look-ahead, as before)", p, p ? "" : " (none)",
            st ? "; a line every 10 s" : "");
    return v;
}

static __attribute__((noinline, cold)) void spu_list_pf_report(void)
{
    for (int k = 0; k < 2; k++) {
        __atomic_fetch_add(&s_lpf_lists[k], t_lpf_lists[k], __ATOMIC_RELAXED); t_lpf_lists[k] = 0;
        __atomic_fetch_add(&s_lpf_elems[k], t_lpf_elems[k], __ATOMIC_RELAXED); t_lpf_elems[k] = 0;
    }
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    const unsigned long long now = (unsigned long long)ts.tv_sec;
    unsigned long long t0 = __atomic_load_n(&s_lpf_t0, __ATOMIC_RELAXED);
    if (!t0) { __atomic_store_n(&s_lpf_t0, now, __ATOMIC_RELAXED); return; }
    if (now - t0 < 10 || !__atomic_compare_exchange_n(&s_lpf_t0, &t0, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    const unsigned long long gl = __atomic_exchange_n(&s_lpf_lists[0], 0, __ATOMIC_RELAXED), ge = __atomic_exchange_n(&s_lpf_elems[0], 0, __ATOMIC_RELAXED);
    const unsigned long long pl = __atomic_exchange_n(&s_lpf_lists[1], 0, __ATOMIC_RELAXED), pe = __atomic_exchange_n(&s_lpf_elems[1], 0, __ATOMIC_RELAXED);
    fprintf(stderr, "[spu-dma] list prefetch, last 10 s: %llu GET lists (%llu elements, %.1f each), %llu PUT lists (%llu elements, %.1f each)\n",
            gl, ge, gl ? (double)ge / (double)gl : 0.0, pl, pe, pl ? (double)pe / (double)pl : 0.0);
}

/* Prefetch the lines of list element `el` (a local-store address): GET = the source for reading, PUT = the destination for writing */
static inline void spu_list_pf_elem(spu_context* spu, uint32_t el, int get)
{
    el &= SPU_LS_MASK;
    const uint32_t nsz = spu_ls_read32(spu, el) & 0x7FFF;
    if (!nsz) return;
    const uint8_t* const p = vm_base + spu_ls_read32(spu, el + 4);
    const uint8_t* const last = p + (nsz - 1);
    if (get) {
        __builtin_prefetch(p, 0, 0);                                           /* PRFM PLDL1STRM: as the one-element look-ahead did */
        if (((uintptr_t)p ^ (uintptr_t)last) >> 6) __builtin_prefetch(last, 0, 0);
        if (nsz > 128) { __builtin_prefetch(p + 64, 0, 0); __builtin_prefetch(p + 128, 0, 0); }
    } else {
        __builtin_prefetch(p, 1, 3);                                           /* PRFM PSTL1KEEP */
        if (((uintptr_t)p ^ (uintptr_t)last) >> 6) __builtin_prefetch(last, 1, 3);
        if (nsz > 128) { __builtin_prefetch(p + 64, 1, 3); __builtin_prefetch(p + 128, 1, 3); }
    }
}

/* At the start of a list of `num_left` elements from local-store address `elem_lsa`: the look-ahead depth for this
 * kind of list (0 = the caller's own one-element look-ahead), with the first elements already prefetched. */
static inline unsigned spu_list_pf_begin(spu_context* spu, uint32_t elem_lsa, uint32_t num_left, uint32_t cmd)
{
    int v = __atomic_load_n(&g_spu_list_pf, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) v = spu_list_pf_init();
    const int get = mfc_is_get(cmd);
    if (!get && !mfc_is_put(cmd)) return 0;
    const unsigned d = get ? (unsigned)(v & 0xFF) : (unsigned)((v >> 8) & 0xFF);
    if (__builtin_expect(v >> 16, 0)) {
        t_lpf_lists[!get]++; t_lpf_elems[!get] += num_left;
        if (((t_lpf_elems[0] + t_lpf_elems[1]) & 0xFFFFu) < num_left) spu_list_pf_report();
    }
    for (unsigned k = 0; k < d && k < num_left; k++) spu_list_pf_elem(spu, elem_lsa + k * 8u, get);
    return d;
}
#else
static inline unsigned spu_list_pf_begin(spu_context* spu, uint32_t elem_lsa, uint32_t num_left, uint32_t cmd)
{ (void)spu; (void)elem_lsa; (void)num_left; (void)cmd; return 0; }
static inline void spu_list_pf_elem(spu_context* spu, uint32_t el, int get) { (void)spu; (void)el; (void)get; }
#endif

#endif /* SPU_LIST_PF_H */
