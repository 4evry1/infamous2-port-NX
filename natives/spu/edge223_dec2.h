/* edge223_dec2.h -- cheaper NEON forms of the two Edge decode loops of edge223_native.c, for the aarch64 build (the Nintendo Switch): the vertex positions
 * (dec_fast_pos_y) and the unit-vector pass (dec_fast_uv_pass_y). Included into edge223_native.c after dec_uv8, so everything it names exists.
 *
 * Why: on the console the position loop is the AVX2 form run through SIMDe (about 23.5 AArch64 instructions a vertex: the two-vertex 256-bit steps are
 * emulated as two 128-bit halves with a lane-3 blend and a byte-swap shuffle), and the unit-vector pass, although NEON-native since edge223_neon.h,
 * still spends a third of its instructions on the records' address arithmetic, the per-group mask reduction, the stores' address masks and the descriptor
 * field extraction (run 139: 0.55 % and 1.32 % of all busy samples).
 *
 * What is the same: every value. The integer steps and the IEEE single operations are the AVX2 forms' own, in the same order, with no fused operation that
 * the AVX2 form does not fuse; FPCR is RZ + FZ (CSR_FAST) as for the other NEON kernels. What is different:
 *  - positions: a vertex is one 16-byte load, one table lookup (the three big-endian halfwords into lanes 0..2, lane 3 zero), the add of X, a variable
 *    arithmetic shift right and signed convert (hi), a variable shift left and unsigned convert (the AVX2 form's hi16 * 65536 + lo16, which rounds
 *    once: the same as one convert), the multiply by 2^-32, the add, and the byte swap. Lane 3 of X is replaced by 1 << (16 - b), so that lane 3 is
 *    (1 >> 0) + 0 * 2^-32 = 1.0 with no blend (the AVX2 form blends F1 in).
 *  - unit vectors: the four record bytes of a vertex are decoded from the byte-swapped word (one swap instead of two, fewer shifts); the selector's
 *    descriptor is a byte whose bits are the lane masks (compare-with-bit instead of extract-and-compare); a selector past the table needs no special
 *    case (the table has 16 entries, 12..15 equal to 0, as dec_desc_init makes them); eight vertices a trip with plain pointer steps; the four quads of
 *    a group are one st4 of the four component registers (after one byte swap each) instead of eight zips, four swaps and four stores (DEC2_ST4 = 0
 *    keeps the zips); the record words and the reciprocal-square-root table words are four independent scalar loads packed into a vector through two
 *    64-bit halves, where four lane inserts into one register are a dependent chain; the vertices with a selector past the table are only flagged (one
 *    OR a group) and, when there are any, found by a scalar scan of the selectors afterwards (the same bad[] and return value as the loop of before).
 *
 * Switch: PS3_EDGE_DEC2 = 1 uses these kernels, 2 runs them and the loops of before on every call, compares the output (and the pass's flags) and keeps the
 * loops' result (a difference is counted and reported); unset or 0 runs the loops of before. The first use runs dec2_selftest() (the kernels against the
 * loops of before on pseudo-random inputs, at CSR_FAST) and keeps the loops of before when anything differs. Every kernel declines (the loops of before
 * run) on a call whose spans are not disjoint or leave the local store: the guard of edge_dec_core makes those cases impossible; the kernels re-check them.
 *
 * Host proof: the harness of the 2026-12-06 edge worker (codex-work/2026-12-06/fp3c/edge/t, not part of the tree) drives this header on x86 through the
 * NEON-on-SSE header against the AVX2 loops: every 24-bit unit-vector record in every lane, every halfword in every position component, fuzzed position
 * and pass calls, mutants. */
#ifndef EDGE223_DEC2_H
#define EDGE223_DEC2_H

#ifndef DEC2_ST4
#  define DEC2_ST4 1               /* 1: the four quads of a group by one st4 (after a byte swap of the four components); 0: the zips and four plain stores */
#endif
#ifndef DEC2_NOTE_MASK
#  define DEC2_NOTE_MASK 0xFFFFu   /* check mode reports its counts every DEC2_NOTE_MASK + 1 calls (and the first four differences); a replay build may ask for a shorter period */
#endif

/* the selector's descriptor as lane masks (see dec2_init): bits 0..2 lane c takes ma, 3..5 lane c takes mb, 6 h is negative, 7 lane 3 is -1.0 */
static uint8_t g_dec2_dm[16] __attribute__((aligned(16)));
static void dec2_init(const uint32_t* dec_desc)   /* k_dec_desc, which dec_desc_init fills (entries 12..15 equal entry 0) */
{
    for (int s = 0; s < 16; s++) {
        const uint32_t d = dec_desc[s];
        uint32_t b = 0;
        for (int c = 0; c < 3; c++) {
            const uint32_t src = d >> (2 * c) & 3;
            if (src == 1) b |= 1u << c;
            if (src == 2) b |= 1u << (3 + c);
        }
        b |= (d >> 8 & 1) << 6 | (d >> 9 & 1) << 7;
        g_dec2_dm[s] = (uint8_t)b;
    }
}

/* ------------------------------------------------------------------ positions */
/* dec_pos_y_loop's result for k->n2 (even) vertices: the nine-byte records at k->P, three big-endian halfwords each, plus X, as a fixed-point number with b fraction bits
 * (b <= 16), to the quad at (k->U1 & LSQ) + 16 * i. The caller (dec2_pos) has checked the spans. */
static inline __attribute__((always_inline)) uint8x16_t dec2_pos1(const uint8_t* r, uint8x16_t ctl, uint32x4_t X, int32x4_t shr, int32x4_t shl, float32x4_t k32)
{
    const uint32x4_t raw = vreinterpretq_u32_u8(vqtbl1q_u8(vld1q_u8(r), ctl));       /* (r0 << 8 | r1, r2 << 8 | r3, r4 << 8 | r5, 0) */
    const uint32x4_t v = vaddq_u32(raw, X);
    const float32x4_t hi = vcvtq_f32_s32(vshlq_s32(vreinterpretq_s32_u32(v), shr));  /* arithmetic shift right by 16 - b, converted (RZ) */
    const float32x4_t uf = vcvtq_f32_u32(vshlq_u32(v, shl));                         /* hi16 * 65536 + lo16 of the low part: one rounding, as one convert */
    return vrev32q_u8(vreinterpretq_u8_f32(vaddq_f32(hi, vmulq_f32(uf, k32))));
}
static inline __attribute__((always_inline)) void dec_pos_n(uint8_t* ls, const Dec* k, uint32_t b)
{
    uint8x16_t ctl = { 1, 0, 255, 255, 3, 2, 255, 255, 5, 4, 255, 255, 255, 255, 255, 255 };
    ESN_OPAQUE(ctl);                                                                  /* keep it a table lookup */
    const uint32x4_t X = { k->X._u32[0], k->X._u32[1], k->X._u32[2], 1u << (16 - b) };
    const int32x4_t shr = vdupq_n_s32((int)b - 16), shl = vdupq_n_s32((int)(16 + b));  /* a negative count shifts right; a count of 32 gives 0, as the AVX2 shift does */
    const float32x4_t k32 = vdupq_n_f32(0x1p-32f);
    const uint8_t* r = ls + k->P;
    uint8_t* o = ls + (k->U1 & LSQ);
    uint32_t i = 0;
    for (; i + 4 <= k->n2; i += 4, r += 36, o += 64) {
        const uint8x16_t o0 = dec2_pos1(r, ctl, X, shr, shl, k32), o1 = dec2_pos1(r + 9, ctl, X, shr, shl, k32);
        const uint8x16_t o2 = dec2_pos1(r + 18, ctl, X, shr, shl, k32), o3 = dec2_pos1(r + 27, ctl, X, shr, shl, k32);
        vst1q_u8(o, o0); vst1q_u8(o + 16, o1); vst1q_u8(o + 32, o2); vst1q_u8(o + 48, o3);
    }
    if (i < k->n2) {                                                                  /* n2 is even: two vertices left */
        const uint8x16_t o0 = dec2_pos1(r, ctl, X, shr, shl, k32), o1 = dec2_pos1(r + 9, ctl, X, shr, shl, k32);
        vst1q_u8(o, o0); vst1q_u8(o + 16, o1);
    }
}
/* the loops of before as callable functions, for the self-test and the check mode */
static NOINL void dec2_pos_base(uint8_t* ls, const Dec* k, uint32_t b) { dec_pos_y_loop(ls, k, b); }
static NOINL void dec2_pos_kernel(uint8_t* ls, const Dec* k, uint32_t b) { dec_pos_n(ls, k, b); }
/* the call is one the kernel may do: b in range, the records and the output inside the local store, the two spans disjoint (the records' reads reach 7 bytes past the last record) */
static inline int dec2_pos_ok(const Dec* k, uint32_t b)
{
    const uint64_t P = k->P, U = k->U1 & LSQ, n2 = k->n2;
    return b <= 16 && n2 && !(n2 & 1) && P + 9 * n2 + 7 <= SPU_LS_SIZE && U + 16 * n2 <= SPU_LS_SIZE && (U + 16 * n2 <= P || P + 9 * n2 <= U);
}

/* ------------------------------------------------------------------ unit vectors */
/* four words in the lanes of a vector by two 64-bit halves (a scalar or, a move to a double register, an insert of the upper half): the four loads stay independent, where four
 * lane inserts into one register are a chain (each insert reads the register the one before wrote) */
static inline __attribute__((always_inline)) uint32x4_t dec2_pack4(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    return vreinterpretq_u32_u64(vcombine_u64(vcreate_u64((uint64_t)a | (uint64_t)b << 32), vcreate_u64((uint64_t)c | (uint64_t)d << 32)));
}
/* edge_rsq4n (edge223_neon.h) with the table lookups as four independent loads and a pack, for the same words */
static inline __attribute__((always_inline)) uint32x4_t dec2_rsq4n(uint32x4_t s)
{
    const uint32x4_t idx = vandq_u32(vshrq_n_u32(s, 18), EN_U(63));
    const uint64_t i01 = vgetq_lane_u64(vreinterpretq_u64_u32(idx), 0), i23 = vgetq_lane_u64(vreinterpretq_u64_u32(idx), 1);
    const uint32x4_t t = dec2_pack4(g_nt.rsqw[(uint32_t)i01], g_nt.rsqw[i01 >> 32], g_nt.rsqw[(uint32_t)i23], g_nt.rsqw[i23 >> 32]);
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
/* dec_uv8_n for four vertices, from the records at p0..p3 (their first four bytes), the quads to out (64 bytes); acc collects the vertices whose selector is past the table */
static inline __attribute__((always_inline)) void dec_uv4_m(uint8_t* out, const uint8_t* p0, const uint8_t* p1, const uint8_t* p2, const uint8_t* p3, uint8x16_t dm, uint32x4_t* acc)
{
    uint32_t x0, x1, x2, x3;
    memcpy(&x0, p0, 4); memcpy(&x1, p1, 4); memcpy(&x2, p2, 4); memcpy(&x3, p3, 4);          /* four independent scalar loads (the records are nine or three bytes apart) */
    const uint32x4_t w = dec2_pack4(x0, x1, x2, x3);
    const uint32x4_t W = vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u32(w)));   /* b0 << 24 | b1 << 16 | b2 << 8 | b3 */
    const uint32x4_t sel = vandq_u32(vshrq_n_u32(W, 8), EN_U(15));                    /* b2 & 15 */
    *acc = vorrq_u32(*acc, vcgtq_u32(sel, EN_U(11)));
    const uint32x4_t qa = vorrq_u32(EN_U(F1), vshrq_n_u32(W, 22));                    /* (b0 << 8 | b1) >> 6 */
    const uint32x4_t qb = vorrq_u32(EN_U(F1), vandq_u32(vshrq_n_u32(W, 12), EN_U(0x3FF)));   /* ((b1 << 8 | b2) >> 4) & 0x3FF */
    const float32x4_t k1 = vreinterpretq_f32_u32(EN_U(DEC_K1)), k2 = vreinterpretq_f32_u32(EN_U(DEC_K2));
    const float32x4_t ma = vfmaq_f32(k2, k1, vreinterpretq_f32_u32(qa)), mb = vfmaq_f32(k2, k1, vreinterpretq_f32_u32(qb));
    const float32x4_t s = vsubq_f32(vreinterpretq_f32_u32(EN_U(F1)), vaddq_f32(vmulq_f32(ma, ma), vmulq_f32(mb, mb)));
    const uint32x4_t sb = vreinterpretq_u32_f32(s);
    const uint32x4_t hm = vreinterpretq_u32_f32(vmulq_f32(s, vreinterpretq_f32_u32(dec2_rsq4n(sb))));
    const uint32x4_t hh = vbicq_u32(hm, vceqq_u32(vandq_u32(sb, EN_U(0x7F800000)), EN_U(0)));        /* an exponent-0 s gives +0 */
    /* the descriptor byte of the selector in byte 0 of each lane (the other bytes are table entries too and are never read: every use below tests or shifts out a bit of byte 0) */
    const uint32x4_t d = vreinterpretq_u32_u8(vqtbl1q_u8(dm, vreinterpretq_u8_u32(sel)));
    const uint32x4_t hs = vorrq_u32(vandq_u32(hh, EN_U(0x7FFFFFFF)), vandq_u32(vshlq_n_u32(d, 25), EN_U(0x80000000u)));
    const uint32x4_t ma_u = vreinterpretq_u32_f32(ma), mb_u = vreinterpretq_u32_f32(mb);
    /* the lane masks by one compare-with-bit each (opaque: the compiler would turn "bit set" into an and and a compare with zero, two instructions, and swap the bit-select's operands) */
#define DEC2_TST(bit) ({ uint32x4_t m_ = vtstq_u32(d, EN_U(bit)); ESN_OPAQUE(m_); m_; })
    const uint32x4_t c0 = vbslq_u32(DEC2_TST(1), ma_u, vbslq_u32(DEC2_TST(8), mb_u, hs));
    const uint32x4_t c1 = vbslq_u32(DEC2_TST(2), ma_u, vbslq_u32(DEC2_TST(16), mb_u, hs));
    const uint32x4_t c2 = vbslq_u32(DEC2_TST(4), ma_u, vbslq_u32(DEC2_TST(32), mb_u, hs));
#undef DEC2_TST
    const uint32x4_t c3 = vorrq_u32(EN_U(F1), vandq_u32(vshlq_n_u32(d, 24), EN_U(0x80000000u)));
#define DEC2_BS(c) vreinterpretq_u8_u32(c)
#if DEC2_ST4
    uint32x4x4_t q;
    q.val[0] = vreinterpretq_u32_u8(vrev32q_u8(DEC2_BS(c0))); q.val[1] = vreinterpretq_u32_u8(vrev32q_u8(DEC2_BS(c1)));
    q.val[2] = vreinterpretq_u32_u8(vrev32q_u8(DEC2_BS(c2))); q.val[3] = vreinterpretq_u32_u8(vrev32q_u8(DEC2_BS(c3)));
    vst4q_u32((uint32_t*)out, q);
#else
    const uint32x4_t t0 = vzip1q_u32(c0, c1), t1 = vzip2q_u32(c0, c1), t2 = vzip1q_u32(c2, c3), t3 = vzip2q_u32(c2, c3);
    vst1q_u8(out, vrev32q_u8(DEC2_BS(vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2))))));
    vst1q_u8(out + 16, vrev32q_u8(DEC2_BS(vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2))))));
    vst1q_u8(out + 32, vrev32q_u8(DEC2_BS(vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3))))));
    vst1q_u8(out + 48, vrev32q_u8(DEC2_BS(vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3))))));
#endif
#undef DEC2_BS
}
/* bad[g] for every group of eight: bit j = the selector of vertex 8g + j is past the table; returns the OR of all (dec_uv8's masks, collected as the pass of before does) */
static unsigned dec2_uv_scan(const uint8_t* ls, uint32_t rec, uint32_t stride, uint32_t o, uint32_t n2, uint8_t* bad)
{
    unsigned any = 0;
    for (uint32_t i = 0; i < n2; i += 8) {
        unsigned m = 0;
        for (uint32_t j = 0; j < 8 && i + j < n2; j++) m |= (unsigned)((ls[rec + o + stride * (i + j) + 2] & 15) > 11) << j;
        bad[i / 8] = (uint8_t)m; any |= m;
    }
    return any;
}
/* dec_fast_uv_pass_y's result (the quads at dst, bad[] and the return value) for n2 vertices; the caller (dec2_uv_pass) has checked the spans. noinline: the compiler does not
 * order arithmetic against FPCR writes. */
static NOINL unsigned dec_uv_pass_m(uint8_t* ls, uint32_t rec, uint32_t stride, uint32_t o, uint32_t dst, uint32_t n2, uint8_t* bad)
{
    const uint8x16_t dm = vld1q_u8(g_dec2_dm);
    uint32x4_t acc = EN_U(0);
    const uint8_t* p = ls + rec + o;
    uint8_t* q = ls + dst;
    const size_t s = stride;
    uint32_t i = 0;
    for (; i + 8 <= n2; i += 8, p += 8 * s, q += 128) {
        dec_uv4_m(q, p, p + s, p + 2 * s, p + 3 * s, dm, &acc);
        dec_uv4_m(q + 64, p + 4 * s, p + 5 * s, p + 6 * s, p + 7 * s, dm, &acc);
    }
    unsigned tail = 0;
    if (i < n2) tail = dec_uv8_n(ls, rec + stride * i + o, stride, dst + 16 * i, n2 - i);   /* 2, 4 or 6 vertices left: the kernel of before */
    if (vmaxvq_u32(acc) | tail) return dec2_uv_scan(ls, rec, stride, o, n2, bad);
    return 0;
}
/* the pass of before (dec_uv_pass_loop with the NEON kernel) and the reference of the self-test (the same with dec_uv8, the AVX2 form) as functions */
static NOINL unsigned dec2_uv_base(uint8_t* ls, uint32_t rec, uint32_t stride, uint32_t o, uint32_t dst, uint32_t n2, uint8_t* bad) { return dec_uv_pass_loop(ls, rec, stride, o, dst, n2, bad, 1); }
static NOINL unsigned dec2_uv_ref(uint8_t* ls, uint32_t rec, uint32_t stride, uint32_t o, uint32_t dst, uint32_t n2, uint8_t* bad) { return dec_uv_pass_loop(ls, rec, stride, o, dst, n2, bad, 0); }
static inline int dec2_uv_ok(uint32_t rec, uint32_t stride, uint32_t o, uint32_t dst, uint32_t n2)
{
    const uint64_t rd = (uint64_t)rec + o, rd_end = rd + (uint64_t)stride * (n2 - 1) + 4, wr = dst, wr_end = wr + 16ull * n2;
    return n2 && !(n2 & 1) && stride >= 3 && rd_end <= SPU_LS_SIZE && wr_end <= SPU_LS_SIZE && (wr_end <= rd || rd_end <= wr);
}

/* ------------------------------------------------------------------ the gate, the hooks */
static int g_dec2 = -1;                              /* -1 untested, 2 testing (the other threads run the loops of before meanwhile), 1 on, 0 off */
static unsigned long g_dec2_calls[2], g_dec2_diff[2];   /* check mode: position and pass calls compared, and the ones that differed */
static _Thread_local uint8_t* t_dec2_stash;
static int dec2_selftest(void);
static inline int dec2_on(void)
{
    int on = __atomic_load_n(&g_dec2, __ATOMIC_ACQUIRE);
    if (__builtin_expect(on < 0, 0)) {
        int expect = -1;
        if (__atomic_compare_exchange_n(&g_dec2, &expect, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            const int r = dec2_selftest();
            on = r > 0 ? 1 : 0;
            __atomic_store_n(&g_dec2, on, __ATOMIC_RELEASE);
        } else on = 0;
    }
    return on == 1;
}
static inline void dec2_note(int which, int differ, const char* what, uint32_t n2)
{
    const unsigned long c = __atomic_add_fetch(&g_dec2_calls[which], 1, __ATOMIC_RELAXED);
    unsigned long d = __atomic_load_n(&g_dec2_diff[which], __ATOMIC_RELAXED);
    if (differ) d = __atomic_add_fetch(&g_dec2_diff[which], 1, __ATOMIC_RELAXED);
    if ((differ && d <= 4) || (c & DEC2_NOTE_MASK) == 0) fprintf(stderr, "[edge] dec2 check (%s): %lu calls compared, %lu differ%s (n2 %u)\n", what, c, d, differ ? ": THIS CALL" : "", n2);
}
/* the hook of dec_fast_pos_y: 1 when the result is in the local store (the kernel's, or in check mode the loop's), 0 when the caller runs the loop of before */
static int dec2_pos(uint8_t* ls, const Dec* k, uint32_t b)
{
    if (!dec2_on() || !dec2_pos_ok(k, b)) return 0;
    if (g_dec2_req == 1) { dec_pos_n(ls, k, b); return 1; }
    const size_t n = 16 * (size_t)k->n2;
    if (unlikely(!t_dec2_stash)) t_dec2_stash = (uint8_t*)malloc(SPU_LS_SIZE);
    if (!t_dec2_stash) return 0;
    dec_pos_n(ls, k, b);
    memcpy(t_dec2_stash, ls + (k->U1 & LSQ), n);
    dec_pos_y_loop(ls, k, b);
    dec2_note(0, memcmp(t_dec2_stash, ls + (k->U1 & LSQ), n) != 0, "positions", k->n2);
    return 1;
}
/* the hook of dec_fast_uv_pass_y (the caller holds the NEON gate): 1 with the pass's return value in *r */
static int dec2_uv_pass(uint8_t* ls, uint32_t rec, uint32_t stride, uint32_t o, uint32_t dst, uint32_t n2, uint8_t* bad, unsigned* r)
{
    if (!dec2_on() || !dec2_uv_ok(rec, stride, o, dst, n2)) return 0;
    if (g_dec2_req == 1) { *r = dec_uv_pass_m(ls, rec, stride, o, dst, n2, bad); return 1; }
    const size_t n = 16 * (size_t)n2;
    if (unlikely(!t_dec2_stash)) t_dec2_stash = (uint8_t*)malloc(SPU_LS_SIZE);
    if (!t_dec2_stash) return 0;
    uint8_t bm[SPU_LS_SIZE / 16 / 8 + 8];
    const unsigned rm = dec_uv_pass_m(ls, rec, stride, o, dst, n2, bm);
    memcpy(t_dec2_stash, ls + dst, n);
    *r = dec2_uv_base(ls, rec, stride, o, dst, n2, bad);
    int differ = memcmp(t_dec2_stash, ls + dst, n) != 0 || rm != *r;
    if (!differ && *r) differ = memcmp(bm, bad, (n2 + 7) / 8) != 0;
    dec2_note(1, differ, "unit vectors", n2);
    return 1;
}

/* ------------------------------------------------------------------ the self-test */
/* the kernels against the loops of before on pseudo-random inputs (positions) and against the AVX2 pass (unit vectors, with selectors past the table); the caller of the gate may hold any
 * FPCR: it is set to CSR_FAST here and restored. Returns 1 when all agree, -1 when memory is short. */
static int dec2_selftest(void)
{
    enum { BUF = 0x8000, PTRIALS = 4000, UTRIALS = 4000 };
    uint8_t* a = (uint8_t*)malloc(BUF);
    uint8_t* b = (uint8_t*)malloc(BUF);
    uint8_t* bada = (uint8_t*)malloc(512);
    uint8_t* badb = (uint8_t*)malloc(512);
    if (!a || !b || !bada || !badb) { free(a); free(b); free(bada); free(badb); return -1; }
    uint32_t s = 0x7E3C5A91u;
    const uint32_t csr_in = _mm_getcsr();
    _mm_setcsr(CSR_FAST);
    int dpos = 0, duv = 0, nbad = 0;
    for (int t = 0; t < PTRIALS; t++) {
        Dec k; memset(&k, 0, sizeof k);
        const uint32_t r = edge_neon_rng(&s);
        k.n2 = 2 * (1 + edge_neon_rng(&s) % 64);
        k.P = 0x100 + (r & 0x3F); k.U1 = 0x4000 + 16 * (r >> 8 & 0x1F);
        for (int i = 0; i < 4; i++) { const uint32_t q = edge_neon_rng(&s); k.X._u32[i] = (q & 3) == 0 ? edge_neon_rng(&s) : ((q >> 2 & 1) ? 0xFFFF0000u : 0u) | (edge_neon_rng(&s) & 0xFFFF); }
        const uint32_t bb = (r >> 16) % 5 == 0 ? ((r >> 24) & 1 ? 16u : 0u) : (r >> 20) % 17;
        memset(a, 0xA5, BUF);                                             /* only the records are random: the rest of the store is a constant, which still shows a missing or a stray store */
        for (uint32_t i = k.P & ~3u; i < k.P + 9 * k.n2 + 16; i += 4) { const uint32_t w = edge_neon_rng(&s); memcpy(a + i, &w, 4); }
        if ((t & 7) == 3) memset(a + k.P, 0xFF, 9 * k.n2 + 16); else if ((t & 7) == 5) memset(a + k.P, 0, 9 * k.n2 + 16);
        memcpy(b, a, BUF);
        dec2_pos_base(a, &k, bb);
        dec2_pos_kernel(b, &k, bb);
        if (memcmp(a, b, BUF)) dpos++;
    }
    for (int t = 0; t < UTRIALS; t++) {
        const uint32_t r = edge_neon_rng(&s);
        const uint32_t n2 = 2 * (1 + edge_neon_rng(&s) % 50), stride = (r & 3) == 0 ? 3 : (r & 3) == 1 ? 9 : 4 + (r >> 4 & 15) % 13, o = (r & 3) == 0 ? 0 : (r & 3) == 1 ? 6 : (r >> 8 & 3);
        const uint32_t rec = 0x100 + (r >> 12 & 15), dst = 0x4000 + 16 * (r >> 16 & 31);
        memset(a, 0xA5, BUF);
        for (uint32_t i = rec & ~3u; i < rec + o + stride * n2 + 16; i += 4) { const uint32_t w = edge_neon_rng(&s); memcpy(a + i, &w, 4); }
        if (r >> 24 & 1) for (uint32_t i = 0; i < n2; i++) a[rec + o + stride * i + 2] = (uint8_t)((a[rec + o + stride * i + 2] & 0xF0) | (edge_neon_rng(&s) % 12));   /* selectors inside the table */
        else if (r >> 25 & 1) for (uint32_t i = 0; i < n2; i += 1 + edge_neon_rng(&s) % 7) a[rec + o + stride * i + 2] = (uint8_t)((a[rec + o + stride * i + 2] & 0xF0) | (12 + edge_neon_rng(&s) % 4));   /* a few past it */
        memcpy(b, a, BUF);
        memset(bada, 0xA5, 512); memset(badb, 0xA5, 512);
        const unsigned ra = dec2_uv_ref(a, rec, stride, o, dst, n2, bada), rb = dec_uv_pass_m(b, rec, stride, o, dst, n2, badb);
        nbad += ra != 0;
        if (ra != rb || memcmp(a, b, BUF) || (ra && memcmp(bada, badb, (n2 + 7) / 8))) duv++;
    }
    free(a); free(b); free(bada); free(badb);
    _mm_setcsr(csr_in);
    const int differ = dpos + duv;
    fprintf(stderr, "[edge] dec2 kernels (NEON position decode, unit-vector pass): %d position calls + %d passes (%d with a selector past the table) checked, %d differ -> %s\n",
            PTRIALS, UTRIALS, nbad, differ, differ ? "kept the loops of before" : (g_dec2_req == 2 ? "dec2 on, check mode" : "dec2 on"));
    return differ ? 0 : 1;
}

#endif
