/* x86neon.h -- the NEON intrinsics the job 218 natives use, on x86-64 AVX2 + FMA, for the host test of the code the Switch runs.
 * (SIMDe's arm/neon.h is not in the tree: natives/spu/simde-0.8.2 only has its x86 half.) Same idea as
 * switch/natives/enemy/test/enemy_neon_x86.h, with more of the set. Each intrinsic is the Arm Architecture Reference
 * definition; a 64-bit (D) register is a __m128i whose low half is the value. Float ops take the rounding of the current
 * MXCSR (the test runs round-toward-zero + FTZ + DAZ, as the SPU run does): this proves the arithmetic and the logic through
 * the engine's own dispatch path; the Switch compile and its disassembly prove the instructions. */
#ifndef J218_X86NEON_H
#define J218_X86NEON_H
#include <immintrin.h>
#include <stdint.h>
#include <string.h>

typedef __m128 float32x4_t;
typedef __m128i uint32x4_t, int32x4_t, uint8x16_t, uint16x8_t, uint64x2_t, int64x2_t, int8x16_t, int16x8_t;
typedef __m128i uint8x8_t, uint16x4_t, uint32x2_t, int32x2_t, uint64x1_t;

/* loads, stores, casts */
static inline uint8x16_t vld1q_u8(const uint8_t* p) { return _mm_loadu_si128((const __m128i*)p); }
static inline uint32x4_t vld1q_u32(const uint32_t* p) { return _mm_loadu_si128((const __m128i*)p); }
static inline void vst1q_u8(uint8_t* p, uint8x16_t v) { _mm_storeu_si128((__m128i*)p, v); }
static inline void vst1q_u32(uint32_t* p, uint32x4_t v) { _mm_storeu_si128((__m128i*)p, v); }
static inline uint8x16_t vrev32q_u8(uint8x16_t v) { return _mm_shuffle_epi8(v, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)); }
#define vreinterpretq_u32_u8(v) (v)
#define vreinterpretq_u8_u32(v) (v)
#define vreinterpretq_u32_u64(v) (v)
#define vreinterpretq_u64_u32(v) (v)
#define vreinterpretq_s32_u32(v) (v)
#define vreinterpretq_u32_s32(v) (v)
#define vreinterpret_u32_u8(v) (v)
static inline float32x4_t vreinterpretq_f32_u32(uint32x4_t v) { return _mm_castsi128_ps(v); }
static inline uint32x4_t vreinterpretq_u32_f32(float32x4_t v) { return _mm_castps_si128(v); }
static inline uint8x8_t vcreate_u8(uint64_t x) { return _mm_cvtsi64_si128((long long)x); }

/* float */
static inline float32x4_t vaddq_f32(float32x4_t a, float32x4_t b) { return _mm_add_ps(a, b); }
static inline float32x4_t vsubq_f32(float32x4_t a, float32x4_t b) { return _mm_sub_ps(a, b); }
static inline float32x4_t vmulq_f32(float32x4_t a, float32x4_t b) { return _mm_mul_ps(a, b); }
static inline float32x4_t vfmaq_f32(float32x4_t a, float32x4_t b, float32x4_t c) { return _mm_fmadd_ps(b, c, a); }     /* a + b*c */
static inline float32x4_t vfmsq_f32(float32x4_t a, float32x4_t b, float32x4_t c) { return _mm_fnmadd_ps(b, c, a); }    /* a - b*c */
static inline float32x4_t vcvtq_f32_s32(int32x4_t v) { return _mm_cvtepi32_ps(v); }
static inline float32x4_t vcvtq_f32_u32(uint32x4_t v) { return _mm_cvtepi32_ps(v); }                 /* v < 2^31 (the callers test < 2^24) */
#define vcvtq_n_f32_u32(v, n) _mm_mul_ps(_mm_cvtepi32_ps(v), _mm_set1_ps(1.0f / (float)(1u << (n))))   /* v < 2^31 */
static inline uint32x4_t vcgtq_f32(float32x4_t a, float32x4_t b) { return _mm_castps_si128(_mm_cmpgt_ps(a, b)); }

static inline uint8x16_t vdupq_n_u8(uint8_t v) { return _mm_set1_epi8((char)v); }
static inline uint8x16_t vorrq_u8(uint8x16_t a, uint8x16_t b) { return _mm_or_si128(a, b); }
static inline uint8x16_t veorq_u8(uint8x16_t a, uint8x16_t b) { return _mm_xor_si128(a, b); }
static inline uint8x16_t vandq_u8(uint8x16_t a, uint8x16_t b) { return _mm_and_si128(a, b); }
static inline uint8_t vmaxvq_u8(uint8x16_t a)
{
    a = _mm_max_epu8(a, _mm_srli_si128(a, 8)); a = _mm_max_epu8(a, _mm_srli_si128(a, 4));
    a = _mm_max_epu8(a, _mm_srli_si128(a, 2)); a = _mm_max_epu8(a, _mm_srli_si128(a, 1));
    return (uint8_t)_mm_cvtsi128_si32(a);
}
/* integer, 32-bit lanes */
static inline uint32x4_t vandq_u32(uint32x4_t a, uint32x4_t b) { return _mm_and_si128(a, b); }
static inline uint32x4_t vorrq_u32(uint32x4_t a, uint32x4_t b) { return _mm_or_si128(a, b); }
static inline uint32x4_t veorq_u32(uint32x4_t a, uint32x4_t b) { return _mm_xor_si128(a, b); }
static inline uint32x4_t vbicq_u32(uint32x4_t a, uint32x4_t b) { return _mm_andnot_si128(b, a); }
static inline uint32x4_t vmvnq_u32(uint32x4_t a) { return _mm_xor_si128(a, _mm_set1_epi32(-1)); }
static inline uint32x4_t vbslq_u32(uint32x4_t m, uint32x4_t a, uint32x4_t b) { return _mm_blendv_epi8(b, a, m); }
static inline uint32x4_t vdupq_n_u32(uint32_t v) { return _mm_set1_epi32((int)v); }
static inline int32x4_t vdupq_n_s32(int32_t v) { return _mm_set1_epi32(v); }
static inline uint32x4_t vaddq_u32(uint32x4_t a, uint32x4_t b) { return _mm_add_epi32(a, b); }
static inline uint32x4_t vsubq_u32(uint32x4_t a, uint32x4_t b) { return _mm_sub_epi32(a, b); }
static inline uint32x4_t vmulq_u32(uint32x4_t a, uint32x4_t b) { return _mm_mullo_epi32(a, b); }
static inline uint32x4_t vceqzq_u32(uint32x4_t a) { return _mm_cmpeq_epi32(a, _mm_setzero_si128()); }
static inline uint32x4_t vceqq_u32(uint32x4_t a, uint32x4_t b) { return _mm_cmpeq_epi32(a, b); }
static inline uint32x4_t vtstq_u32(uint32x4_t a, uint32x4_t b) { return _mm_xor_si128(_mm_cmpeq_epi32(_mm_and_si128(a, b), _mm_setzero_si128()), _mm_set1_epi32(-1)); }
static inline uint32x4_t vcgeq_u32(uint32x4_t a, uint32x4_t b) { return _mm_cmpeq_epi32(_mm_max_epu32(a, b), a); }
static inline uint32x4_t vcgtq_u32(uint32x4_t a, uint32x4_t b) { return _mm_xor_si128(_mm_cmpeq_epi32(_mm_max_epu32(b, a), b), _mm_set1_epi32(-1)); }
static inline uint32x4_t vcltq_u32(uint32x4_t a, uint32x4_t b) { return vcgtq_u32(b, a); }
static inline uint32x4_t vmaxq_u32(uint32x4_t a, uint32x4_t b) { return _mm_max_epu32(a, b); }
static inline uint32x4_t vminq_u32(uint32x4_t a, uint32x4_t b) { return _mm_min_epu32(a, b); }
static inline int32x4_t vmaxq_s32(int32x4_t a, int32x4_t b) { return _mm_max_epi32(a, b); }
static inline int32x4_t vminq_s32(int32x4_t a, int32x4_t b) { return _mm_min_epi32(a, b); }
static inline uint32_t vmaxvq_u32(uint32x4_t a)
{
    a = _mm_max_epu32(a, _mm_shuffle_epi32(a, 0x4E));
    a = _mm_max_epu32(a, _mm_shuffle_epi32(a, 0xB1));
    return (uint32_t)_mm_cvtsi128_si32(a);
}
static inline uint32_t vminvq_u32(uint32x4_t a)
{
    a = _mm_min_epu32(a, _mm_shuffle_epi32(a, 0x4E));
    a = _mm_min_epu32(a, _mm_shuffle_epi32(a, 0xB1));
    return (uint32_t)_mm_cvtsi128_si32(a);
}
#define vshlq_n_u32(a, n) _mm_slli_epi32((a), (n))
#define vshrq_n_u32(a, n) _mm_srli_epi32((a), (n))
/* vshlq_u32: per-lane shift by the signed count's low byte: positive left, negative right, |n| >= 32 gives 0 */
static inline uint32x4_t vshlq_u32(uint32x4_t a, int32x4_t n)
{
    const __m128i nb = _mm_srai_epi32(_mm_slli_epi32(n, 24), 24);                       /* the low byte, signed */
    const __m128i left = _mm_sllv_epi32(a, _mm_max_epi32(nb, _mm_setzero_si128()));
    const __m128i right = _mm_srlv_epi32(a, _mm_max_epi32(_mm_sub_epi32(_mm_setzero_si128(), nb), _mm_setzero_si128()));
    return _mm_blendv_epi8(left, right, _mm_cmplt_epi32(nb, _mm_setzero_si128()));
}
#define vdupq_laneq_u32(a, l) _mm_shuffle_epi32((a), _MM_SHUFFLE(l, l, l, l))
#define vgetq_lane_u32(a, l) ((uint32_t)_mm_extract_epi32((a), (l)))
#define vsetq_lane_u32(x, a, l) _mm_insert_epi32((a), (int)(x), (l))
#define vget_lane_u32(a, l) ((uint32_t)_mm_extract_epi32((a), (l)))

/* transposes, 32- and 64-bit */
static inline uint32x4_t vtrn1q_u32(uint32x4_t a, uint32x4_t b)
{ return _mm_shuffle_epi32(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), _MM_SHUFFLE(2, 0, 2, 0))), _MM_SHUFFLE(3, 1, 2, 0)); }
static inline uint32x4_t vtrn2q_u32(uint32x4_t a, uint32x4_t b)
{ return _mm_shuffle_epi32(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), _MM_SHUFFLE(3, 1, 3, 1))), _MM_SHUFFLE(3, 1, 2, 0)); }
static inline uint64x2_t vtrn1q_u64(uint64x2_t a, uint64x2_t b) { return _mm_unpacklo_epi64(a, b); }
static inline uint64x2_t vtrn2q_u64(uint64x2_t a, uint64x2_t b) { return _mm_unpackhi_epi64(a, b); }

/* byte tables (ARM TBL: an index beyond the table gives 0) and arithmetic shifts */
typedef struct { uint8x16_t val[2]; } uint8x16x2_t;
typedef struct { uint8x16_t val[4]; } uint8x16x4_t;
static inline __m128i x86neon_tbl16(__m128i tab, __m128i ix, int base)      /* the bytes of ix in [base, base + 16) looked up in tab, 0 elsewhere */
{
    const __m128i d = _mm_sub_epi8(ix, _mm_set1_epi8((char)base)), valid = _mm_cmpeq_epi8(_mm_min_epu8(d, _mm_set1_epi8(15)), d);
    return _mm_shuffle_epi8(tab, _mm_blendv_epi8(_mm_set1_epi8((char)0x80), d, valid));
}
static inline uint8x16_t vqtbl2q_u8(uint8x16x2_t t, uint8x16_t ix) { return _mm_or_si128(x86neon_tbl16(t.val[0], ix, 0), x86neon_tbl16(t.val[1], ix, 16)); }
static inline uint8x16_t vqtbl4q_u8(uint8x16x4_t t, uint8x16_t ix)
{
    return _mm_or_si128(_mm_or_si128(x86neon_tbl16(t.val[0], ix, 0), x86neon_tbl16(t.val[1], ix, 16)),
                        _mm_or_si128(x86neon_tbl16(t.val[2], ix, 32), x86neon_tbl16(t.val[3], ix, 48)));
}
#define vshrq_n_s32(a, n) _mm_srai_epi32((a), (n))

/* widen / narrow / combine (D registers in the low half) */
#define vget_low_u16(q) (q)
#define vget_low_u32(q) (q)
static inline uint16x8_t vmovl_u8(uint8x8_t d) { return _mm_cvtepu8_epi16(d); }
static inline uint32x4_t vmovl_u16(uint16x4_t d) { return _mm_cvtepu16_epi32(d); }
static inline uint8x8_t vmovn_u16(uint16x8_t q) { return _mm_shuffle_epi8(q, _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, -1, -1, -1, -1, -1, -1, -1, -1)); }
static inline uint16x4_t vmovn_u32(uint32x4_t q) { return _mm_shuffle_epi8(q, _mm_setr_epi8(0, 1, 4, 5, 8, 9, 12, 13, -1, -1, -1, -1, -1, -1, -1, -1)); }
static inline uint16x8_t vcombine_u16(uint16x4_t lo, uint16x4_t hi) { return _mm_unpacklo_epi64(lo, hi); }
static inline uint16x4_t vdup_n_u16(uint16_t v) { return _mm_set1_epi16((short)v); }

static inline uint32x4_t vld1q_dup_u32(const uint32_t* p) { return _mm_set1_epi32((int)*p); }
#define vld1q_lane_u32(p, v, l) _mm_insert_epi32((v), (int)*(p), (l))

/* popcount, byte sums, leading zeros, 64-bit pairs (the sampler's integer stage) */
static inline uint8x16_t vcntq_u8(uint8x16_t v)
{
    const __m128i lut = _mm_setr_epi8(0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4), lo = _mm_set1_epi8(0x0F);
    return _mm_add_epi8(_mm_shuffle_epi8(lut, _mm_and_si128(v, lo)), _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(v, 4), lo)));
}
static inline uint8_t vaddvq_u8(uint8x16_t v)
{
    const __m128i s = _mm_sad_epu8(v, _mm_setzero_si128());
    return (uint8_t)(_mm_cvtsi128_si32(s) + _mm_extract_epi16(s, 4));
}
static inline uint32x4_t vclzq_u32(uint32x4_t v)
{
    uint32_t w[4];
    _mm_storeu_si128((__m128i*)w, v);
    for (int i = 0; i < 4; i++) w[i] = w[i] ? (uint32_t)__builtin_clz(w[i]) : 32u;
    return _mm_loadu_si128((const __m128i*)w);
}
static inline uint32x2_t vcreate_u32(uint64_t x) { return _mm_cvtsi64_si128((long long)x); }
static inline uint32x4_t vcombine_u32(uint32x2_t lo, uint32x2_t hi) { return _mm_unpacklo_epi64(lo, hi); }
#endif
