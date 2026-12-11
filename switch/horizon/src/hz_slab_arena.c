/* Horizon layer: PS3_HZ_SLAB_ALIGN=2m. See hz_slab_arena.h. */
#include "hz_slab_arena.h"
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_CHUNKS = 128, MAX_FREE = 64, DEFAULT_CHUNK_MB = 32, MAX_CHUNK_MB = 256 };

void *(*hz_slab_arena_alloc)(size_t alignment, size_t bytes) = memalign;
void (*hz_slab_arena_release)(void *p) = free;

static int s_state;                       /* 0 = not read, 1 = off, 2 = on */
static size_t s_chunk_bytes = (size_t)DEFAULT_CHUNK_MB << 20;
static uint8_t *s_cur;                    /* next unused slab of the current chunk */
static size_t s_left;                     /* bytes left in the current chunk */
static struct { uint8_t *base; size_t bytes; } s_chunks[MAX_CHUNKS];
static int s_nchunks;
static void *s_free[MAX_FREE];            /* slabs given back after a failed map */
static int s_nfree;
/* slabs handed out, chunks made, takes the heap could not serve, slabs given back */
static uint64_t s_stats[4];

static int env_is_2m(const char *v)
{
    return (v[0] == '2') && (v[1] == 'm' || v[1] == 'M') && (!v[2] || ((v[2] == 'i' || v[2] == 'I') && (v[3] == 'b' || v[3] == 'B') && !v[4]));
}

int hz_slab_align_2m(void)
{
    int state = __atomic_load_n(&s_state, __ATOMIC_ACQUIRE);
    if (!state) {
        const char *v = getenv("PS3_HZ_SLAB_ALIGN");
        state = 1;
        if (v && *v && strcmp(v, "0") && strcmp(v, "off")) {
            if (env_is_2m(v)) {
                const char *c = getenv("PS3_HZ_SLAB_CHUNK_MB");
                const long mb = c && *c ? strtol(c, NULL, 10) : DEFAULT_CHUNK_MB;
                if (mb >= 2 && mb <= MAX_CHUNK_MB) s_chunk_bytes = ((size_t)mb & ~(size_t)1) << 20;
                else if (c && *c) fprintf(stderr, "[hz-mman] PS3_HZ_SLAB_CHUNK_MB=%s out of range 2..%d: %d MiB\n", c, MAX_CHUNK_MB, DEFAULT_CHUNK_MB);
                state = 2;
                fprintf(stderr, "[hz-mman] PS3_HZ_SLAB_ALIGN=2m: guest window base and slab backings 2 MiB aligned, "
                                "backings cut from %zu MiB aligned chunks\n", s_chunk_bytes >> 20);
            } else {
                fprintf(stderr, "[hz-mman] PS3_HZ_SLAB_ALIGN=%s not understood (want 2m): off\n", v);
            }
        }
        __atomic_store_n(&s_state, state, __ATOMIC_RELEASE);
    }
    return state == 2;
}

void *hz_slab_arena_take(void)
{
    void *p;
    if (!hz_slab_align_2m()) return NULL;
    if (s_nfree) { ++s_stats[0]; return s_free[--s_nfree]; }
    if (!s_left) {
        size_t bytes = s_chunk_bytes;
        void *chunk = NULL;
        if (s_nchunks < MAX_CHUNKS) {
            chunk = hz_slab_arena_alloc(HZ_SLAB_ARENA_SLAB, bytes);
            if (!chunk && bytes > HZ_SLAB_ARENA_SLAB) { bytes = HZ_SLAB_ARENA_SLAB; chunk = hz_slab_arena_alloc(HZ_SLAB_ARENA_SLAB, bytes); }
            if (chunk && ((uintptr_t)chunk & (HZ_SLAB_ARENA_SLAB - 1))) { hz_slab_arena_release(chunk); chunk = NULL; }
        }
        if (!chunk) {
            if (!s_stats[2]++) fprintf(stderr, "[hz-mman] slab arena: no 2 MiB aligned memory (chunks %d): slabs fall back to 4 KiB aligned backing\n", s_nchunks);
            return NULL;
        }
        s_chunks[s_nchunks].base = chunk;
        s_chunks[s_nchunks].bytes = bytes;
        ++s_nchunks;
        s_cur = chunk;
        s_left = bytes;
        ++s_stats[1];
        if (s_stats[1] <= 2 || !(s_stats[1] & (s_stats[1] - 1)))
            fprintf(stderr, "[hz-mman] slab arena chunk %d: %p, %zu MiB (2 MiB aligned)\n", s_nchunks, chunk, bytes >> 20);
    }
    p = s_cur;
    s_cur += HZ_SLAB_ARENA_SLAB;
    s_left -= HZ_SLAB_ARENA_SLAB;
    ++s_stats[0];
    return p;
}

int hz_slab_arena_give_back(void *backing)
{
    int i;
    for (i = 0; i < s_nchunks; ++i) {
        const uint8_t *b = backing;
        if (b >= s_chunks[i].base && b < s_chunks[i].base + s_chunks[i].bytes) {
            if (s_nfree < MAX_FREE) s_free[s_nfree++] = backing;   /* a full list drops it: a 2 MiB hole after repeated failures */
            ++s_stats[3];
            return 1;
        }
    }
    return 0;
}

size_t hz_slab_arena_stats(char *out, size_t cap)
{
    if (s_state != 2) return 0;
    return (size_t)snprintf(out, cap, "[hz-mman] slab arena: %llu slabs from %llu chunk(s) of %zu MiB, %d chunk(s) held, %llu returned after a failed map, "
                            "%llu takes the heap could not serve", (unsigned long long)s_stats[0], (unsigned long long)s_stats[1],
                            s_chunk_bytes >> 20, s_nchunks, (unsigned long long)s_stats[3], (unsigned long long)s_stats[2]);
}
