#include "rsx_direct_reuse.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

enum { LIMIT = RSX_DIRECT_MAX + 1 };

static void check(rsx_direct_cache *cache, const u8 *data, u32 count, u32 base)
{
    u32 original[LIMIT], temporary[LIMIT], lazy, expected_lazy;
    rsx_vertex_ref refs[LIMIT], expected[LIMIT];
    rsx_vertex_ref_bounds a, b;
    rsx_vertex_remap normal = {.occurrence_to_unique = original, .occurrence_capacity = LIMIT};
    rsx_vertex_remap working = {.occurrence_to_unique = temporary, .occurrence_capacity = LIMIT};
    const u32 *borrowed = NULL;
    const u32 reference = rsx_decode_direct_remap_impl(data, expected, count, 0, base,
                                                      &normal, &a, &expected_lazy);
    const u32 span = rsx_decode_direct_cached(cache, data, refs, count, base, &working,
                                              &b, &lazy, &borrowed);
    assert(span == reference && lazy == expected_lazy && !memcmp(&a, &b, sizeof a));
    assert(!memcmp(expected, refs, sizeof(*refs) * (lazy ? 1 : span ? span : count)));
    assert(working.occurrence_to_unique == temporary && working.occurrence_capacity == LIMIT);
    if (span) assert(!memcmp(original, borrowed ? borrowed : temporary, count * sizeof(u32)));
    else assert(!borrowed);
}

int main(void)
{
    rsx_direct_cache *cache = calloc(1, sizeof(*cache));
    assert(cache && sizeof(*cache) < (2u << 20));
    for (u32 n = 1; n <= LIMIT; n += (n < 128 || n >= LIMIT-6 ? 1 : 7)) {
        u8 *raw = malloc(1 + 2*n);
        assert(raw);
        u8 *p = raw+1;
        for (u32 i=0; i<n; i++) {
            u16 v=__builtin_bswap16((u16)(i%97));
            memcpy(p+2*i,&v,2);
        }
        check(NULL,p,n,0);
        check(cache,p,n,0);
        const u64 hits=cache->hits;
        check(cache,p,n,47);
        if (n >= RSX_DIRECT_MIN && n <= RSX_DIRECT_MAX) assert(cache->hits==hits+1);
        else assert(cache->hits==hits);
        check(cache,p,n,0xfffffu);
        if (n>32) {
            /* Change a byte outside the tag samples, then introduce a sparse span. */
            p[25]^=1;
            u64 before=cache->hits;
            check(cache,p,n,47);
            assert(before==cache->hits);
            p[24]=0xff;
            check(cache,p,n,47);
            p[24]=0;
            check(cache,p,n,47);
            for (u32 i=0;i<n;++i) p[2*i+1]+=10;
            check(cache,p,n,129);
            check(cache,p,n,130);
            memset(p,0,2*n);
            check(cache,p,n,129);
            check(cache,p,n,130);
        }
        free(raw);
    }
    assert(cache->hits && cache->indices && cache->copied);
    free(cache);
    puts("direct reuse ok");
}
