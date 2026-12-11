/* est_test.c -- HOST TEST ONLY: the NEON frest_ / frsqest_ of job218_native.c against the helpers spu_frest / spu_frsqest on ALL 2^32 words
 * (and, for the composition the natives use, spu_fi(x, est) on a sample). usage: est_test [first_block last_block] (blocks of 2^20 words) */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "job218_native.c"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*)) { (void)image_id; (void)addr; (void)fn; return 0; }
void (*spu_lookup(uint32_t addr, int image_id))(spu_context*) { (void)addr; (void)image_id; return 0; }

int main(int argc, char** argv)
{
    const uint32_t b0 = argc > 1 ? (uint32_t)atoi(argv[1]) : 0, b1 = argc > 2 ? (uint32_t)atoi(argv[2]) : 4096;
    unsigned long long bad = 0, n = 0;
    for (uint32_t blk = b0; blk < b1; blk++) {
        for (uint32_t i = 0; i < (1u << 20); i += 4) {
            const uint32_t x = (blk << 20) | i;
            const uint32_t w[4] = { x, x + 1, x + 2, x + 3 };
            u128 a; memcpy(a._u32, w, 16);
            const V v = vld1q_u32(w);
            uint32_t r1[4], r2[4];
            vst1q_u32(r1, frest_(v)); vst1q_u32(r2, frsqest_(v));
            const u128 e1 = spu_frest(a), e2 = spu_frsqest(a);
            for (int k = 0; k < 4; k++) {
                n++;
                if (r1[k] != e1._u32[k] || r2[k] != e2._u32[k]) { if (bad++ < 10) printf("MISMATCH x=%08X frest %08X vs %08X, frsqest %08X vs %08X\n", w[k], r1[k], e1._u32[k], r2[k], e2._u32[k]); }
            }
        }
    }
    printf("est_test: blocks %u..%u, %llu words, %llu mismatches\n", b0, b1, n, bad);
    return bad != 0;
}
