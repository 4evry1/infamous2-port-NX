#pragma once

/* Private to the engine's inline XXH3 instance. The public hash and merge
 * stay identical. Only its full-stripe accumulator changes. */
#if defined(__aarch64__) && XXH_VECTOR == XXH_NEON && defined(__AARCH64EL__)
#include <arm_neon.h>
static inline __attribute__((always_inline)) void rsx_pair_stripe(
    xxh_u64 *restrict acc, const xxh_u8 *restrict data, const xxh_u8 *restrict secret)
{
    /* Four adjacent lanes share one low/high word deinterleave. */
    for (size_t i = 0; i < XXH_STRIPE_LEN; i += 32) {
        uint64x2_t a = vreinterpretq_u64_u8(vld1q_u8(data + i));
        uint64x2_t b = vreinterpretq_u64_u8(vld1q_u8(data + i + 16));
        uint32x4_t ka = vreinterpretq_u32_u64(veorq_u64(a, vreinterpretq_u64_u8(vld1q_u8(secret + i))));
        uint32x4_t kb = vreinterpretq_u32_u64(veorq_u64(b, vreinterpretq_u64_u8(vld1q_u8(secret + i + 16))));
        uint32x4_t lo = vuzp1q_u32(ka,kb), hi = vuzp2q_u32(ka,kb);
        uint64x2_t d0 = vmlal_u32(vextq_u64(a,a,1),vget_low_u32(lo),vget_low_u32(hi));
        uint64x2_t d1 = vmlal_high_u32(vextq_u64(b,b,1),lo,hi);
        XXH_COMPILER_GUARD_CLANG_NEON(d0);
        XXH_COMPILER_GUARD_CLANG_NEON(d1);
        uint8_t *p = (uint8_t *)acc + i;
        vst1q_u8(p,vreinterpretq_u8_u64(vaddq_u64(vreinterpretq_u64_u8(vld1q_u8(p)),d0)));
        vst1q_u8(p+16,vreinterpretq_u8_u64(vaddq_u64(vreinterpretq_u64_u8(vld1q_u8(p+16)),d1)));
    }
}
#else
#define rsx_pair_stripe XXH3_accumulate_512
#endif

static inline __attribute__((always_inline)) void rsx_pair_accumulate(
    xxh_u64 *restrict acc, const xxh_u8 *restrict data, const xxh_u8 *restrict secret, size_t stripes)
{
    for (; stripes >= 2; stripes -= 2) {
        __builtin_prefetch((const void *)((uintptr_t)data + XXH_PREFETCH_DIST));
        __builtin_prefetch((const void *)((uintptr_t)data + XXH_PREFETCH_DIST + XXH_STRIPE_LEN));
        rsx_pair_stripe(acc,data,secret);
        rsx_pair_stripe(acc,data+XXH_STRIPE_LEN,secret+XXH_SECRET_CONSUME_RATE);
        data += 2*XXH_STRIPE_LEN;
        secret += 2*XXH_SECRET_CONSUME_RATE;
    }
    if (stripes) rsx_pair_stripe(acc,data,secret);
}

static __attribute__((noinline)) uint64_t rsx_hash_pair_long(
    const void *src, size_t n, const unsigned char *secret)
{
    return XXH3_hashLong_64b_internal(src,n,secret,XXH_SECRET_DEFAULT_SIZE,
                                      rsx_pair_accumulate,XXH3_scrambleAcc);
}
