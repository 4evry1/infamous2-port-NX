/* edge223_neon.h -- NEON-native forms of hot Edge Geometry fast-path kernels of edge223_native.c, for the aarch64 build (the Nintendo Switch).
 *
 * Why: on aarch64 edge223_native.c runs its AVX2 code through SIMDe (edge_simde.h). SIMDe has no gather, no 256-bit permutes and no mask-register
 * stores on NEON; it emits them as per-lane scalar loads, a table copy through the stack and branches per lane (run 105: the unit-vector decode
 * dec_fast_uv_pass_y took 2.2 % of the SPU workers' busy time at about 75 instructions a vertex). The kernels here compute the same values
 * with 128-bit NEON: the same integer steps and the same IEEE single operations in the same order (fused multiply-add where the AVX2 code
 * fuses, everything else a plain add / subtract / multiply), so every result bit is the AVX2 kernel's, which is the SPU's. They are included into
 * edge223_native.c after the tables they read (k_rsq_lut, k_dec_desc) exist, replace nothing (the AVX2 forms stay for the PC build and as the
 * reference of the host proof), and are chosen at the call sites only on aarch64 (EDGE_USE_NEON).
 *
 * Host test: natives/spu/test/... drives the same header on x86 through a NEON-on-SSE header (neon_x86.h: every intrinsic written from the
 * Arm reference and self-tested), against the AVX2 kernels, on every input the kernel has (rsq: all 2^32 words; unit vectors: all 2^24
 * records in every lane). EDGE_NEON_TEST builds the file for x86 with the shim instead of the AVX2 form at the call sites.
 *
 * 2026-11-27 (edge-skin): norm_group8_n rewritten (the sign-free reciprocal-square-root estimate edge_rsq4n with one table word per entry, the "big factor" test done on the four
 * vectors' lanes at once instead of per vector, the factor applied by element, no stack arrays); the NEON-native skinning batch is in edge223_skin_neon.h. */
#ifndef EDGE223_NEON_H
#define EDGE223_NEON_H

typedef struct {
    uint32_t lut[64];     /* k_rsq_lut: frsqest's table, (base13 << 10) | step10, one word an index */
    uint32_t rsqw[64];    /* the same entry as rsq8's two table words in one: A | St, A = ((base13 | 0x2000) << 11) (bits 11..24), St = step10 (bits 0..9) */
    uint8_t desc[16];     /* k_dec_desc as a byte: src0 | src1 << 2 | src2 << 4 | (h negative) << 6 | (lane 3 is -1.0) << 7 */
} EdgeNeonTab;
static EdgeNeonTab g_nt __attribute__((aligned(16)));

static void edge_neon_init(const uint32_t* dec_desc)   /* dec_desc: k_dec_desc, which dec_desc_init fills */
{
    for (int i = 0; i < 64; i++) {
        g_nt.lut[i] = k_rsq_lut[i];
        g_nt.rsqw[i] = ((((k_rsq_lut[i] >> 10) & 0x1FFF) | 0x2000) << 11) | (k_rsq_lut[i] & 0x3FF);
    }
    for (int s = 0; s < 16; s++) {
        const uint32_t d = dec_desc[s];
        g_nt.desc[s] = (uint8_t)((d & 0x3F) | ((d >> 8 & 1) << 6) | ((d >> 9 & 1) << 7));
    }
}

#ifndef DEC_K1
#define DEC_K1 0x46352E7Cu    /* (the file defines the same two further down) */
#define DEC_K2 0xC6353150u
#endif
/* The NEON kernels have never run on the device. Their first use runs edge_neon_selftest() (edge223_native.c, after dec_uv8: the NEON kernels against the AVX2 forms they
 * replace, SIMDe on the Switch, on pseudo-random inputs at CSR_FAST, the skinning batch and the palette scan included) and keeps the SIMDe forms on any difference; PS3_EDGE_NEON=0 never uses them.
 * -1 untested, 2 testing (the other threads use the SIMDe forms meanwhile), 1 NEON kernels on, 0 off. */
static int g_edge_neon = -1;
static int edge_neon_selftest(void);
static inline int edge_neon_on(void)
{
    int on = __atomic_load_n(&g_edge_neon, __ATOMIC_ACQUIRE);
    if (__builtin_expect(on < 0, 0)) {
        int expect = -1;
        if (__atomic_compare_exchange_n(&g_edge_neon, &expect, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            const char* e = getenv("PS3_EDGE_NEON");
            const int r = (e && *e == '0') ? 0 : edge_neon_selftest();
            on = r > 0 ? 1 : 0;
            __atomic_store_n(&g_edge_neon, on, __ATOMIC_RELEASE);
        } else on = 0;
    }
    return on == 1;
}
#define EN_U(x) vdupq_n_u32(x)
/* hide a value from the optimiser (so that a bit-select with a constant mask stays one bsl instead of being turned into a lane insert, a table lookup with a constant index
 * into a chain of ext / zip / uzp): the value goes through an empty asm statement; not volatile, so it is hoisted out of loops like the constant it is */
#if defined(__aarch64__)
#  define ESN_OPAQUE(v) __asm__("" : "+w"(v))
#else
#  define ESN_OPAQUE(v) ((void)0)
#endif
/* fi(s, frsqest(s)) on four lanes: rsq8 (the AVX2 form) with its two gathers as one table word a lane (A = ((lut >> 10 & 0x1FFF) | 0x2000) << 11, St = lut & 0x3FF) */
static inline uint32x4_t edge_rsq4(uint32x4_t s)
{
    const uint32x4_t e = vandq_u32(vshrq_n_u32(s, 23), EN_U(0xFF));
    const uint32x4_t idx = vandq_u32(vshrq_n_u32(s, 18), EN_U(63));
    uint32x4_t t = EN_U(0);
    t = vsetq_lane_u32(g_nt.lut[vgetq_lane_u32(idx, 0)], t, 0);
    t = vsetq_lane_u32(g_nt.lut[vgetq_lane_u32(idx, 1)], t, 1);
    t = vsetq_lane_u32(g_nt.lut[vgetq_lane_u32(idx, 2)], t, 2);
    t = vsetq_lane_u32(g_nt.lut[vgetq_lane_u32(idx, 3)], t, 3);
    const uint32x4_t st = vandq_u32(t, EN_U(0x3FF));
    const uint32x4_t A = vorrq_u32(vandq_u32(vshlq_n_u32(t, 1), EN_U(0x00FFF800)), EN_U(0x01000000));   /* ((t >> 10 & 0x1FFF) | 0x2000) << 11 */
    const uint32x4_t y = vandq_u32(s, EN_U(0x7FFFF));
    const uint32x4_t mh = vsubq_u32(A, vshrq_n_u32(vaddq_u32(vmulq_u32(st, y), EN_U(255)), 8));
    const uint32x4_t below1 = vcgtq_s32(vdupq_n_s32(0x1000000), vreinterpretq_s32_u32(mh));   /* all ones where mh < 2^24 */
    const uint32x4_t frac = vandq_u32(vbslq_u32(below1, mh, vshrq_n_u32(mh, 1)), EN_U(0x7FFFFF));
    uint32x4_t rexp = vsubq_u32(EN_U(190), vshrq_n_u32(vaddq_u32(e, EN_U(1)), 1));
    rexp = vbslq_u32(vceqq_u32(e, EN_U(0)), EN_U(0xFF), rexp);
    rexp = vaddq_u32(rexp, below1);                                                          /* -1 where below1 */
    return vsliq_n_u32(frac, rexp, 23);
}

/* dec_uv8 (the AVX2 form: dec_fast_uv for eight vertices): the unit vector of the nv (<= 8, even) records at rec + stride * i, as one quad each
 * at dst + 16 * i; returns the vertices whose selector is past the table (bit i). Reads four bytes of each record, writes only the nv quads. */
static inline unsigned dec_uv8_n(uint8_t* ls, uint32_t rec, uint32_t stride, uint32_t dst, uint32_t nv)
{
    unsigned bits = 0;
    const uint8x16_t desc = vld1q_u8(g_nt.desc);
    for (uint32_t h = 0; h < nv; h += 4) {
        const uint32_t n = nv - h < 4 ? nv - h : 4;
        uint32x4_t w = EN_U(0);
        {   /* a record's four bytes into a lane (records of lanes past nv are not read; their lanes stay 0, as the masked gather leaves them) */
            uint32_t x;
            memcpy(&x, ls + rec + stride * h, 4); w = vsetq_lane_u32(x, w, 0);
            memcpy(&x, ls + rec + stride * (h + 1), 4); w = vsetq_lane_u32(x, w, 1);
            if (n > 2) {
                memcpy(&x, ls + rec + stride * (h + 2), 4); w = vsetq_lane_u32(x, w, 2);
                memcpy(&x, ls + rec + stride * (h + 3), 4); w = vsetq_lane_u32(x, w, 3);
            }
        }
        const uint32x4_t sel = vandq_u32(vshrq_n_u32(w, 16), EN_U(15));
        const uint32x4_t bad = vcgtq_u32(sel, EN_U(11));
        const uint32x4_t seli = vbicq_u32(sel, bad);                                            /* a bad selector takes selector 0's descriptor */
        const uint32x4_t ra = vandq_u32(vreinterpretq_u32_u8(vrev16q_u8(vreinterpretq_u8_u32(w))), EN_U(0xFFFF));                         /* b0 << 8 | b1 */
        const uint32x4_t rb = vandq_u32(vreinterpretq_u32_u8(vrev16q_u8(vreinterpretq_u8_u32(vshrq_n_u32(w, 8)))), EN_U(0xFFFF));        /* b1 << 8 | b2 */
        const uint32x4_t qa = vorrq_u32(EN_U(F1), vshrq_n_u32(ra, 6));
        const uint32x4_t qb = vorrq_u32(EN_U(F1), vandq_u32(vshrq_n_u32(rb, 4), EN_U(0x3FF)));
        const float32x4_t k1 = vreinterpretq_f32_u32(EN_U(DEC_K1)), k2 = vreinterpretq_f32_u32(EN_U(DEC_K2));
        const float32x4_t ma = vfmaq_f32(k2, k1, vreinterpretq_f32_u32(qa)), mb = vfmaq_f32(k2, k1, vreinterpretq_f32_u32(qb));
        const float32x4_t s = vsubq_f32(vreinterpretq_f32_u32(EN_U(F1)), vaddq_f32(vmulq_f32(ma, ma), vmulq_f32(mb, mb)));
        const uint32x4_t sb = vreinterpretq_u32_f32(s);
        const uint32x4_t hm = vreinterpretq_u32_f32(vmulq_f32(s, vreinterpretq_f32_u32(edge_rsq4(sb))));
        const uint32x4_t hh = vbicq_u32(hm, vceqq_u32(vandq_u32(sb, EN_U(0x7F800000)), EN_U(0)));        /* an exponent-0 s gives +0 */
        const uint32x4_t d = vreinterpretq_u32_u8(vqtbl1q_u8(desc, vreinterpretq_u8_u32(vorrq_u32(seli, EN_U(0xFFFFFF00u)))));
        const uint32x4_t hs = vorrq_u32(vandq_u32(hh, EN_U(0x7FFFFFFF)), vandq_u32(vshlq_n_u32(d, 25), EN_U(0x80000000u)));
        const uint32x4_t ma_u = vreinterpretq_u32_f32(ma), mb_u = vreinterpretq_u32_f32(mb);
        const uint32x4_t src0 = vandq_u32(d, EN_U(3)), src1 = vandq_u32(vshrq_n_u32(d, 2), EN_U(3)), src2 = vandq_u32(vshrq_n_u32(d, 4), EN_U(3));
        const uint32x4_t c0 = vbslq_u32(vceqq_u32(src0, EN_U(1)), ma_u, vbslq_u32(vceqq_u32(src0, EN_U(2)), mb_u, hs));
        const uint32x4_t c1 = vbslq_u32(vceqq_u32(src1, EN_U(1)), ma_u, vbslq_u32(vceqq_u32(src1, EN_U(2)), mb_u, hs));
        const uint32x4_t c2 = vbslq_u32(vceqq_u32(src2, EN_U(1)), ma_u, vbslq_u32(vceqq_u32(src2, EN_U(2)), mb_u, hs));
        const uint32x4_t c3 = vorrq_u32(EN_U(F1), vandq_u32(vshlq_n_u32(d, 24), EN_U(0x80000000u)));
        /* (c0 c1 c2 c3) of four vertices to one quad per vertex */
        const uint32x4_t t0 = vzip1q_u32(c0, c1), t1 = vzip2q_u32(c0, c1), t2 = vzip1q_u32(c2, c3), t3 = vzip2q_u32(c2, c3);
        const uint32x4_t q[4] = { vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2))),
                                  vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2))),
                                  vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3))),
                                  vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3))) };
        for (uint32_t k = 0; k < n; k++)
            vst1q_u8(ls + ((dst + 16 * (h + k)) & LSQ), vrev32q_u8(vreinterpretq_u8_u32(q[k])));
        const uint32x4_t lanebit = { 1u, 2u, 4u, 8u };
        bits |= vaddvq_u32(vandq_u32(bad, lanebit)) << h;
    }
    return bits;
}
/* edge_rsq4 for a non-negative s (sign bit clear: a sum of squares): the same steps with the sign mask of the exponent dropped and the table entry's two words as one
 * (rsqw = A | St, bits 11..24 and 0..9, so A = rsqw - St). 4 lanes. */
static inline uint32x4_t edge_rsq4n(uint32x4_t s)
{
    const uint32x4_t idx = vandq_u32(vshrq_n_u32(s, 18), EN_U(63));
    uint32x4_t t = vdupq_n_u32(0);
    t = vsetq_lane_u32(g_nt.rsqw[vgetq_lane_u32(idx, 0)], t, 0);
    t = vsetq_lane_u32(g_nt.rsqw[vgetq_lane_u32(idx, 1)], t, 1);
    t = vsetq_lane_u32(g_nt.rsqw[vgetq_lane_u32(idx, 2)], t, 2);
    t = vsetq_lane_u32(g_nt.rsqw[vgetq_lane_u32(idx, 3)], t, 3);
    const uint32x4_t e = vshrq_n_u32(s, 23);                                                 /* the exponent: the sign bit is clear */
    const uint32x4_t st = vandq_u32(t, EN_U(0x3FF));
    const uint32x4_t y = vandq_u32(s, EN_U(0x7FFFF));
    const uint32x4_t mh = vsubq_u32(vsubq_u32(t, st), vshrq_n_u32(vaddq_u32(vmulq_u32(st, y), EN_U(255)), 8));
    const uint32x4_t below1 = vcgtq_s32(vdupq_n_s32(0x1000000), vreinterpretq_s32_u32(mh));   /* all ones where mh < 2^24 */
    const uint32x4_t frac = vandq_u32(vbslq_u32(below1, mh, vshrq_n_u32(mh, 1)), EN_U(0x7FFFFF));
    uint32x4_t rexp = vsubq_u32(EN_U(190), vshrq_n_u32(vaddq_u32(e, EN_U(1)), 1));
    rexp = vbslq_u32(vceqq_u32(e, EN_U(0)), EN_U(0xFF), rexp);
    rexp = vaddq_u32(rexp, below1);                                                          /* -1 where below1 */
    return vsliq_n_u32(frac, rexp, 23);
}
/* norm_group8's arithmetic on four vectors: x, y, z of the four in three registers (one vector a lane), s = z*z + (y*y + x*x), r = fi(s, frsqest(s)), v * (r, r, r, 1) in
 * canonical form. A lane whose factor is exponent-255-sized (s tiny) takes 0 as its factor and, when the vector has a nonzero component, sets its lane of *kb (the group is
 * then declined). The product by lane: all four lanes are multiplied by r, word 3 is then replaced by the vector's own word 3 (v.w * 1.0, and the canonical add below). */
static inline __attribute__((always_inline)) void edge_norm4n(const uint32x4_t v0, const uint32x4_t v1, const uint32x4_t v2, const uint32x4_t v3, uint32x4_t* kb, float32x4_t o[4])
{
    const uint32x4_t t0 = vzip1q_u32(v0, v1), t1 = vzip2q_u32(v0, v1), t2 = vzip1q_u32(v2, v3), t3 = vzip2q_u32(v2, v3);
    const uint32x4_t Xu = vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2)));
    const uint32x4_t Yu = vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2)));
    const uint32x4_t Zu = vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3)));
    const float32x4_t X = vreinterpretq_f32_u32(Xu), Yc = vreinterpretq_f32_u32(Yu), Zc = vreinterpretq_f32_u32(Zu);
    const float32x4_t s = vfmaq_f32(vfmaq_f32(vmulq_f32(X, X), Yc, Yc), Zc, Zc);           /* z*z + (y*y + x*x) */
    const uint32x4_t R = edge_rsq4n(vreinterpretq_u32_f32(s));
    const uint32x4_t big = vcgeq_u32(vandq_u32(R, EN_U(0x7FFFFFFF)), EN_U(B_RSQ));
    const uint32x4_t nz = vtstq_u32(vorrq_u32(vorrq_u32(Xu, Yu), Zu), EN_U(0x7FFFFFFF));   /* a nonzero (bit pattern) component in x, y or z */
    *kb = vorrq_u32(*kb, vandq_u32(big, nz));
    const float32x4_t Rf = vreinterpretq_f32_u32(vbicq_u32(R, big));
    const float32x4_t Zero = vdupq_n_f32(0.0f);
    uint32x4_t w3 = { 0u, 0u, 0u, ~0u };
    ESN_OPAQUE(w3);
    const float32x4_t a0 = vreinterpretq_f32_u32(v0), a1 = vreinterpretq_f32_u32(v1), a2 = vreinterpretq_f32_u32(v2), a3 = vreinterpretq_f32_u32(v3);
    o[0] = vaddq_f32(vbslq_f32(w3, a0, vmulq_laneq_f32(a0, Rf, 0)), Zero);       /* word 3 from the vector itself, words 0..2 the products */
    o[1] = vaddq_f32(vbslq_f32(w3, a1, vmulq_laneq_f32(a1, Rf, 1)), Zero);
    o[2] = vaddq_f32(vbslq_f32(w3, a2, vmulq_laneq_f32(a2, Rf, 2)), Zero);
    o[3] = vaddq_f32(vbslq_f32(w3, a3, vmulq_laneq_f32(a3, Rf, 3)), Zero);
}
/* norm_group8 (the AVX2 form: eight vectors at a, normalised as 0x6E98 does -- v * (r, r, r, 1), r = fi(s, frsqest(s)), s = z*z + (y*y + x*x)): returns 0 and
 * writes nothing when a vector is outside the fast path's bounds (a word at or above 2^18 in magnitude, or a vector that would need an exponent-255 factor
 * and has a nonzero component), 1 when all eight were done. */
static __attribute__((noinline)) int norm_group8_n(uint8_t* ls, uint32_t a)   /* noinline as norm_group8: the compiler does not order floating point against FPCR writes */
{
    uint8_t* const p0 = ls + ((a) & LSQ), * const p1 = ls + ((a + 32) & LSQ), * const p2 = ls + ((a + 64) & LSQ), * const p3 = ls + ((a + 96) & LSQ);
    /* the two cache lines of the group after next (the vectors are read and written in place; run 117: a fifth of this kernel's samples sat on its first loads) */
    __builtin_prefetch((const void*)((uintptr_t)ls + a + 256), 1, 3);
    __builtin_prefetch((const void*)((uintptr_t)ls + a + 320), 1, 3);
    const uint32x4_t v0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p0))), v1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p0 + 16)));   /* two quads from one 32-byte load, as the AVX2 form reads them */
    const uint32x4_t v2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p1))), v3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p1 + 16)));
    const uint32x4_t v4 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p2))), v5 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p2 + 16)));
    const uint32x4_t v6 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p3))), v7 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p3 + 16)));
#define EN_ABS(x) vbicq_u32((x), EN_U(0x80000000u))
    const uint32x4_t mi = vmaxq_u32(vmaxq_u32(vmaxq_u32(EN_ABS(v0), EN_ABS(v1)), vmaxq_u32(EN_ABS(v2), EN_ABS(v3))),
                                    vmaxq_u32(vmaxq_u32(EN_ABS(v4), EN_ABS(v5)), vmaxq_u32(EN_ABS(v6), EN_ABS(v7))));
#undef EN_ABS
    if (vmaxvq_u32(mi) >= (uint32_t)B_IN) return 0;
    uint32x4_t kb = EN_U(0);
    float32x4_t o[8];
    edge_norm4n(v0, v1, v2, v3, &kb, o);
    edge_norm4n(v4, v5, v6, v7, &kb, o + 4);
    if (vmaxvq_u32(kb)) return 0;
    vst1q_u8(p0, vrev32q_u8(vreinterpretq_u8_f32(o[0]))); vst1q_u8(p0 + 16, vrev32q_u8(vreinterpretq_u8_f32(o[1])));
    vst1q_u8(p1, vrev32q_u8(vreinterpretq_u8_f32(o[2]))); vst1q_u8(p1 + 16, vrev32q_u8(vreinterpretq_u8_f32(o[3])));
    vst1q_u8(p2, vrev32q_u8(vreinterpretq_u8_f32(o[4]))); vst1q_u8(p2 + 16, vrev32q_u8(vreinterpretq_u8_f32(o[5])));
    vst1q_u8(p3, vrev32q_u8(vreinterpretq_u8_f32(o[6]))); vst1q_u8(p3 + 16, vrev32q_u8(vreinterpretq_u8_f32(o[7])));
    return 1;
}

#endif
