/* A decoded mesh can move to a new LS address. Its bytes and decode parameters must agree. */
#include <assert.h>
#include <stdlib.h>
#include "../../natives/spu/edge223_mesh.h"

static void exercise(EdgeMeshCache *cache, unsigned n, unsigned tangents)
{
    uint8_t input[9*1024] = {0}, tangent[3*1024] = {0};
    uint8_t planes[3][16*1024], moved[3][16*1024];
    EdgeMeshKey key = {n, tangents, 5, 0x1f80, {4, 7, 9, 0}};
    EdgeMeshView v = {key, input, tangents ? tangent : NULL,
                      {planes[0], planes[1], tangents ? planes[2] : NULL}};
    EdgeMeshClaim c, busy;
    for (unsigned i = 0; i < 3; i++) memset(planes[i], 11+i, sizeof planes[i]);
    assert(!edge_mesh_try(cache, &v, &c) && c.set);
    assert(!edge_mesh_try(cache, &v, &busy) && !busy.set);
    assert(edge_mesh_finish(&c, &v));
    memset(moved, 0, sizeof moved);
    for (unsigned i = 0; i < 2+tangents; i++) v.out[i] = moved[i];
    assert(edge_mesh_try(cache, &v, &c) && !c.set);
    for (unsigned i = 0; i < 2+tangents; i++)
        assert(!memcmp(moved[i], planes[i], n*16));
    cache->check = 1;
    assert(!edge_mesh_try(cache, &v, &c) && c.check);
    assert(edge_mesh_finish(&c, &v));
    assert(!edge_mesh_try(cache, &v, &c) && c.check);
    moved[0][7]++;
    assert(!edge_mesh_finish(&c, &v));
    assert(!edge_mesh_try(cache, &v, &c) && !c.check);
    cache->check = 0;
    assert(edge_mesh_finish(&c, &v));
    /* Mutate bytes away from sampled words, while reusing the addresses. */
    input[11]++;
    assert(!edge_mesh_try(cache, &v, &c));
    assert(edge_mesh_finish(&c, &v));
    if (tangents) {
        tangent[3*n-1]++;
        assert(!edge_mesh_try(cache, &v, &c));
        assert(edge_mesh_finish(&c, &v));
    }
    v.key.shift++;
    assert(!edge_mesh_try(cache, &v, &c));
    assert(edge_mesh_finish(&c, &v));
    v.key.csr++;
    assert(!edge_mesh_try(cache, &v, &c));
    assert(edge_mesh_finish(&c, &v));
    v.key.offset[1]++;
    /* Hold the sample constant so both slot count and ring wrap are exercised. */
    for (unsigned i=0; i<24; i++) {
        input[11] = (uint8_t)(2+i);
        assert(!edge_mesh_try(cache, &v, &c) && c.set);
        memset(moved[1], i, n*16);
        assert(edge_mesh_finish(&c, &v));
        memset(moved[1], 0, n*16);
        assert(edge_mesh_try(cache, &v, &c));
        assert(moved[1][16*n-1] == i);
    }
    input[11] = 2;
    assert(!edge_mesh_try(cache, &v, &c) && c.set);
    assert(edge_mesh_finish(&c, &v));
    v.key.count = 1026;
    assert(!edge_mesh_try(cache, &v, &c) && !c.set);
    v.key.count = 63;
    assert(!edge_mesh_try(cache, &v, &c) && !c.set);
}

int main(void)
{
    EdgeMeshCache *cache = calloc(1, sizeof *cache);
    assert(cache && sizeof *cache <= 6556672);
    exercise(cache, 64, 0);
    exercise(cache, 258, 1);
    exercise(cache, 1024, 1);
    free(cache);
    return 0;
}
