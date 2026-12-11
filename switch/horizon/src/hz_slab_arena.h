/* Horizon layer: PS3_HZ_SLAB_ALIGN=2m, 2 MiB aligned backing for the guest memory slabs (hz_mman.c).
 *
 * Why: the kernel maps a slab with one 2 MiB block entry only if the slab's address in the guest window and its physical backing are
 * both 2 MiB aligned (and the backing is one contiguous run); with 4 KiB entries the 748 MiB of guest memory is reached through
 * ~190,000 pages against a 1,024 entry second-level TLB. Two things are needed and both come from this switch:
 *   - the window base is 2 MiB aligned (libnx virtmemFindAslr only aligns to 4 KiB: its second argument is a guard size);
 *   - each slab's backing is a 2 MiB aligned piece of a larger aligned chunk (one memalign per chunk, not per slab, so newlib's heap is
 *     not fragmented by 2 MiB padding in front of every slab).
 * Unset (or 0/off): none of this runs; hz_mman.c behaves exactly as before.
 *
 * PS3_HZ_SLAB_ALIGN = 2m        on
 * PS3_HZ_SLAB_CHUNK_MB = <n>    chunk size in MiB, even, 2..256 (default 32)
 * PS3_HZ_SLAB_TEST = 1          at start-up, time a random page walk over 64 MiB of heap and of the window (hz_slab_test.c)
 *
 * take/give_back are called with hz_mman's lock held. hz_slab_align_2m is read once. */
#ifndef HZ_SLAB_ARENA_H
#define HZ_SLAB_ARENA_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { HZ_SLAB_ARENA_SLAB = 0x200000 };

int hz_slab_align_2m(void);                   /* 1 when PS3_HZ_SLAB_ALIGN=2m (logs once) */
void *hz_slab_arena_take(void);               /* a 2 MiB aligned 2 MiB backing, or NULL: off / no memory (use the 4 KiB aligned path) */
int hz_slab_arena_give_back(void *backing);   /* 1 if the arena owned it (kept for reuse, never freed), else 0 */
size_t hz_slab_arena_stats(char *out, size_t cap);   /* one stderr line for the 10 s stats; 0 when the switch is off */
void hz_slab_selftest(void *guest0, uintptr_t window_base);   /* PS3_HZ_SLAB_TEST=1: page-walk timing, heap against window */

/* Test hooks (the host test replaces them). Defaults: memalign and free. */
extern void *(*hz_slab_arena_alloc)(size_t alignment, size_t bytes);
extern void (*hz_slab_arena_release)(void *p);

#ifdef __cplusplus
}
#endif
#endif
