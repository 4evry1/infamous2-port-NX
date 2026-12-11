/* edge223_skin_neon.h -- the NEON-native skinning batch of edge223_native.c (aarch64 / the Nintendo Switch), included after skin_run_y_t and before edge_skin_core.
 *
 * Why: skin_batch4_y is the AVX2 form run through SIMDe on NEON. SIMDe has no 256-bit permutes: every lane shuffle (the (row0|row1)/(row2|0) matrices to A, B, C, T,
 * yzx / zxy of every vector, the cofactors) is a chain of ext / zip / uzp / dup / mov-lane, about 740 instructions for a batch of four vertices (run 117: skin_run_y_1111 4.5 %,
 * skin_run_y_1110 2.1 % of the SPU workers' busy time). This file computes the same values with 128-bit NEON, one quad a register, with the same IEEE single operations in the
 * same order (fused multiply-add where the AVX2 code fuses: a blend is one multiply and three fused multiply-adds per lane), so every result bit is the AVX2 kernel's, which
 * is the SPU's. What changes is only how the bits get to the operations:
 *   - a vertex's weights are one vector (ucvtf of the four weight bytes, times 1/255: the same product the table g_wtab holds), multiplied in by element (fmul / fmla by lane);
 *   - the palette is stored as four quads per matrix (row0, row1, row2 with word 3 cleared; and T = (row0.w, row1.w, row2.w, 0)), so the blend gives A, B, C and T by the same
 *     four-step chain each, with no transposition. A's word 3 = 1.0 comes from the canonicalising add (A + (0, 0, 0, 1.0)), B's and C's word 3 is the exact +0 the blend of zeros gives;
 *   - canonical form (the SPU never makes a -0: "exponent 0 -> +0", canon()) is x + (+0.0): under round-toward-zero and flush-to-zero the only exponent-0 values are +-0, and
 *     -0 + +0 = +0, anything else adds exactly. T and the intermediate sums need no canonical form (a zero's sign never reaches a nonzero value; every output goes through it);
 *   - yzx / zxy of a loaded vector are one table lookup each straight from the big-endian bytes (byte reversal included);
 *   - the S60 cofactor row is computed negated (fmls) and negated back with the canonical subtract (+0 - x): the negation is exact and round-toward-zero is symmetric;
 *   - a matrix the fast path may not take (a word at or above 2^18 in magnitude, or exponent 255: okm == 0 in the AVX2 code) is marked in its T quad's word 3 (2^40); T's word 3
 *     is the exact +0 otherwise, and the blend of a marked matrix with any nonzero weight (>= 1/255) is at least 2^32, so "T.w != 0 in any of the batch's vertices" is exactly
 *     "a vertex names a bad matrix with a nonzero weight" (a zero weight picks the all-zero matrix 256 + index, as before).
 * Everything of a batch is computed before the outputs are stored; the scratch (A, B, C), which the exact path rewrites in full, is stored as it is computed.
 *
 * Gate: edge_neon_on() (the start-up self-test also runs this kernel against skin_batch4_y; PS3_EDGE_NEON=0 never uses it). */
#ifndef EDGE223_SKIN_NEON_H
#define EDGE223_SKIN_NEON_H

#define ESN_BAD 0x53800000u    /* 2^40 as a float: the mark of a bad matrix in T.w */

/* hz-0.158 console profiles (run 122 / 123): the skinning kernels of the kinds with one more stream than the 1110 kind (1111: position, one stream, S60) gained a tenth of what
 * the 1110 kind did (a half). The job lays its streams out one stream size apart: for a call of 1,024 vertices (the job's maximum, about half the recorded calls) the position,
 * the stream, S60 and the scratch are exactly 16 KB apart, and the Cortex-A57's L1 data cache is 32 KB, 2-way: the three streams of a batch map to ONE set. The kernel read a
 * vertex's three vectors one after the other (P, T, Q, P, T, Q, ...) and wrote them back the same way: with two ways every access is a miss (l1sim.py: 28 L1 misses a batch
 * with 1 stream, 5 with none). Now each batch reads the 64 bytes of one stream at a time (one `ld1` of four registers: one line, one miss) and writes them back the same way,
 * and the prefetch of such a call goes to the L2 (a prefetch into the L1 evicts the line of the stream next to it). A call whose streams are not within a few sets of each other
 * keeps the L1 prefetch two batches ahead. PS3_EDGE_SKIN_PF (read by the gate): 0 none, 1 per call as just said (default), 2 always the L1 prefetch (hz-0.158), 3 always the L2 one. */
static int g_esn_pf = 1;
/* the mode of one call (Skin.pf): 0 none, 1 L1 two batches ahead, 2 L2 eight ahead. Streams within three sets (192 bytes, mod the 16 KB way size) of the position's: L2. */
static inline int esn_pf_mode(const Skin* k)
{
    const int g = __atomic_load_n(&g_esn_pf, __ATOMIC_RELAXED);
    if (g == 0) return 0;
    if (g == 2) return 1;
    if (g == 3) return 2;
    const uint32_t ps = k->pos >> 6;
    int near = 0;
#define ESN_NEAR3(a) ((((a) - ps + 3) & 255u) <= 6u)
    for (int s = 0; s < k->nst; s++) near += ESN_NEAR3(k->st[s] >> 6);
    if (k->r105) near += ESN_NEAR3(k->s60 >> 6);
#undef ESN_NEAR3
    return near >= 2 ? 2 : 1;                                   /* three streams (the position and two others) in one neighbourhood of sets */
}
static int g_esn_stats;      /* PS3_EDGE_SKIN_STATS=1: batch-level counts for the stats line (slots needed, equal records) */

/* the stats line of a thread: every 1,024th skinning call of the thread, cumulative (one line a thread, a few a minute) */
typedef struct {
    unsigned long long calls, verts, batches, slow, kcalls[2][4], kverts[2][4];
    unsigned long long same_set_calls, same_set_verts, full_calls, full_verts, pf_l2_calls;       /* the three streams within one L1 set; n4 = 1024 */
    unsigned long long need[5], alleq, eqprev, nbat;                                 /* with PS3_EDGE_SKIN_STATS=1 */
} EsnStat;
static _Thread_local EsnStat t_es;

/* the NEON palette: 64 bytes a matrix, (row0, row1, row2, T) in host order; rows have word 3 = +0, T = (row0.w, row1.w, row2.w, ESN_BAD or +0). Returns nothing; the matrices
 * m = 0..maxi are read from the LS at M + 48 m (the job's layout). Slots 256.. stay zero (the zero-weight bones). */
static void skin_pal_build_n(const uint8_t* ls, uint32_t M, uint32_t maxi, uint8_t* pal)
{
    const uint32x4_t lanes3 = { 0u, 0u, 0u, ~0u }, sign = EN_U(0x80000000u);
    for (uint32_t m = 0; m <= maxi; m++) {
        const uint8_t* src = ls + M + 48 * m;
        uint32x4_t r0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src)));
        uint32x4_t r1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 16)));
        uint32x4_t r2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 32)));
        const uint32x4_t mx = vmaxq_u32(vmaxq_u32(vbicq_u32(r0, sign), vbicq_u32(r1, sign)), vbicq_u32(r2, sign));
        const uint32_t bad = vmaxvq_u32(mx) >= (uint32_t)B_IN;          /* okm[m] == 0 */
        /* T = (r0.w, r1.w, r2.w, bad ? ESN_BAD : 0) */
        const uint32x4_t u0 = vzip2q_u32(r0, r1);                       /* r0.z r1.z r0.w r1.w */
        const uint32x4_t u1 = vzip2q_u32(r2, EN_U(0));                  /* r2.z 0 r2.w 0 */
        uint32x4_t T = vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(u0), vreinterpretq_u64_u32(u1)));   /* r0.w r1.w r2.w 0 */
        T = vorrq_u32(T, vandq_u32(vdupq_n_u32(bad ? ESN_BAD : 0u), lanes3));
        r0 = vbicq_u32(r0, lanes3); r1 = vbicq_u32(r1, lanes3); r2 = vbicq_u32(r2, lanes3);
        uint32_t* d = (uint32_t*)(pal + 64 * (size_t)m);
        vst1q_u32(d, r0); vst1q_u32(d + 4, r1); vst1q_u32(d + 8, r2); vst1q_u32(d + 12, T);
    }
}

/* skin_maxi_multi_y: the highest index byte named with a nonzero weight byte before it, over the n bytes (n a multiple of 32) of (weight, index) pairs at p */
static uint32_t skin_maxi_multi_n(const uint8_t* p, uint32_t n)
{
    uint16x8_t m0 = vdupq_n_u16(0), m1 = vdupq_n_u16(0);
    const uint16x8_t lowbyte = vdupq_n_u16(0x00FF);
    for (uint32_t i = 0; i < n; i += 32) {
        const uint16x8_t h0 = vreinterpretq_u16_u8(vld1q_u8(p + i)), h1 = vreinterpretq_u16_u8(vld1q_u8(p + i + 16));     /* a pair: weight in the low byte, index in the high byte */
        m0 = vmaxq_u16(m0, vandq_u16(vshrq_n_u16(h0, 8), vtstq_u16(h0, lowbyte)));
        m1 = vmaxq_u16(m1, vandq_u16(vshrq_n_u16(h1, 8), vtstq_u16(h1, lowbyte)));
    }
    return vmaxvq_u16(vmaxq_u16(m0, m1));
}

/* four vertices v..v+3 (scratch slots sv..sv+3) of a multi-matrix skin; 0 if the batch must go the exact way. The caller's FPCR is CSR_FAST (round toward zero, flush to zero). */
static inline __attribute__((always_inline)) int skin_batch4_n(uint8_t* ls, const Skin* k, uint32_t v, uint32_t sv, uint32_t iw, const int R105, const int NST)
{
    const float32x4_t Zero = vdupq_n_f32(0.0f);
    const uint32x4_t K3u = { 0u, 0u, 0u, F1 };
    const float32x4_t K3 = vreinterpretq_f32_u32(K3u);                 /* (0, 0, 0, 1.0): A = blend + K3 */
    const uint32x4_t SGN = EN_U(0x80000000u);
    uint8x16_t YZX = { 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3, 12, 13, 14, 15 }, ZXY = { 8, 9, 10, 11, 0, 1, 2, 3, 4, 5, 6, 7, 12, 13, 14, 15 };
    uint8x16_t BS_ZXY = { 11, 10, 9, 8, 3, 2, 1, 0, 7, 6, 5, 4, 15, 14, 13, 12 };      /* zxy and the byte reversal of a store in one lookup */
    /* the compiler turns a table lookup with a constant index into a shuffle, which on NEON is a chain of ext / uzp / zip / mov (about 2.6 instructions for these rotations);
     * one tbl is cheaper: the index vectors are made opaque to it (one register each, hoisted out of the loop) */
    ESN_OPAQUE(YZX); ESN_OPAQUE(ZXY); ESN_OPAQUE(BS_ZXY);
    const uint8_t* const pb = (const uint8_t*)k->pal;

    /* the bone bytes of the four vertices: weights (even bytes), the matrix offsets: (index | zero weight << 8) * 64 */
    const uint8_t* const b = ls + (iw & LSQ) + 8 * v;
    /* prefetch (k->pf, from PS3_EDGE_SKIN_PF and the layout of the call): 2: to the L2 only, eight batches (512 bytes) ahead: the L1 set of a batch's three stream lines has room for
     * two of them, a prefetch into it would evict a line the batch is about to use; 1: the L1 prefetch of hz-0.158, two batches ahead. A prefetch past the end of an array is harmless
     * (no fault); uintptr_t keeps the C clean. The bone bytes are on a set of their own: L1, eight batches ahead in mode 2. */
    const int pf = k->pf;
    if (pf == 2) {
        __builtin_prefetch((const void*)((uintptr_t)ls + k->pos + 16 * (v + 32)), 1, 2);
#pragma GCC unroll 3
        for (int s = 0; s < NST; s++) __builtin_prefetch((const void*)((uintptr_t)ls + k->st[s] + 16 * (v + 32)), 1, 2);
        if (R105) __builtin_prefetch((const void*)((uintptr_t)ls + k->s60 + 16 * (v + 32)), 1, 2);
        __builtin_prefetch((const void*)((uintptr_t)b + 256), 0, 3);
    } else if (pf == 1) {
        __builtin_prefetch((const void*)((uintptr_t)ls + k->pos + 16 * (v + 8)), 1, 3);
#pragma GCC unroll 3
        for (int s = 0; s < NST; s++) __builtin_prefetch((const void*)((uintptr_t)ls + k->st[s] + 16 * (v + 8)), 1, 3);
        if (R105) __builtin_prefetch((const void*)((uintptr_t)ls + k->s60 + 16 * (v + 8)), 1, 3);
        __builtin_prefetch((const void*)((uintptr_t)b + 64), 0, 3);
    }
    /* the batch's vectors, one stream at a time, 64 bytes (one cache line, if aligned) each, before anything is stored: the loads touch one line of a set, then the next, and
     * never go back (the stores below wait for the range check, so the lines are used twice, and with three streams in a two-way set the second use is a miss anyway) */
    const uint8x16x4_t praw = vld1q_u8_x4(ls + k->pos + 16 * v);
    uint8x16x4_t traw[3];
#pragma GCC unroll 3
    for (int s = 0; s < NST; s++) traw[s] = vld1q_u8_x4(ls + k->st[s] + 16 * v);
    uint8x16x4_t sraw;
    if (R105) sraw = vld1q_u8_x4(ls + k->s60 + 16 * v);
    const uint8x16_t b0 = vld1q_u8(b), b1 = vld1q_u8(b + 16);
    const uint8x16_t wb = vuzp1q_u8(b0, b1), ib = vuzp2q_u8(b0, b1);
    const uint8x16_t zm = vceqq_u8(wb, vdupq_n_u8(0)), z1 = vshrq_n_u8(zm, 7);
    /* a zero weight takes the zero matrix 256 + index in the AVX2 form: all of slots 256.. are zero, so slot 256 does as well, and the zero-weight bones (about half of all of them,
     * with garbage indexes) then read one hot line instead of 64 bytes each from a line of their own (256 lines = 16 KB, the L1's way size) */
    const uint8x16_t ibm = vbicq_u8(ib, zm);
    const uint16x8_t olo = vshlq_n_u16(vreinterpretq_u16_u8(vzip1q_u8(ibm, z1)), 6), ohi = vshlq_n_u16(vreinterpretq_u16_u8(vzip2q_u8(ibm, z1)), 6);
    const uint64_t ox[4] = { vgetq_lane_u64(vreinterpretq_u64_u16(olo), 0), vgetq_lane_u64(vreinterpretq_u64_u16(olo), 1),
                             vgetq_lane_u64(vreinterpretq_u64_u16(ohi), 0), vgetq_lane_u64(vreinterpretq_u64_u16(ohi), 1) };
    /* weights: 255 * 1/255 products, as g_wtab (an integer up to 255 converts exactly) */
    const float32x4_t inv255 = vreinterpretq_f32_u32(EN_U(INV255));
    const uint16x8_t wl = vmovl_u8(vget_low_u8(wb)), wh = vmovl_high_u8(wb);
    const float32x4_t wv[4] = { vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(wl))), inv255), vmulq_f32(vcvtq_f32_u32(vmovl_high_u16(wl)), inv255),
                                vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(wh))), inv255), vmulq_f32(vcvtq_f32_u32(vmovl_high_u16(wh)), inv255) };

    uint32x4_t mi = EN_U(0), tw = EN_U(0);
    float32x4_t po[4], os[4][4];                          /* the position; the streams, then S60 */
    uint8_t* const scr = ls + k->scr + 48 * sv;
#pragma GCC unroll 4
    for (int j = 0; j < 4; j++) {
        const uint64_t x = ox[j];
        const float32x4x4_t m0 = vld1q_f32_x4((const float*)(pb + (x & 0xFFFF))), m1 = vld1q_f32_x4((const float*)(pb + ((x >> 16) & 0xFFFF))),
                            m2 = vld1q_f32_x4((const float*)(pb + ((x >> 32) & 0xFFFF))), m3 = vld1q_f32_x4((const float*)(pb + (x >> 48)));
        const float32x4_t w = wv[j];
        /* acc = fm(w0, m0); acc = fma(w1, m1, acc); acc = fma(w2, m2, acc); acc = fma(w3, m3, acc) -- for each of the rows and T */
        float32x4_t r0 = vmulq_laneq_f32(m0.val[0], w, 0), r1 = vmulq_laneq_f32(m0.val[1], w, 0), r2 = vmulq_laneq_f32(m0.val[2], w, 0), t = vmulq_laneq_f32(m0.val[3], w, 0);
        r0 = vfmaq_laneq_f32(r0, m1.val[0], w, 1); r1 = vfmaq_laneq_f32(r1, m1.val[1], w, 1); r2 = vfmaq_laneq_f32(r2, m1.val[2], w, 1); t = vfmaq_laneq_f32(t, m1.val[3], w, 1);
        r0 = vfmaq_laneq_f32(r0, m2.val[0], w, 2); r1 = vfmaq_laneq_f32(r1, m2.val[1], w, 2); r2 = vfmaq_laneq_f32(r2, m2.val[2], w, 2); t = vfmaq_laneq_f32(t, m2.val[3], w, 2);
        r0 = vfmaq_laneq_f32(r0, m3.val[0], w, 3); r1 = vfmaq_laneq_f32(r1, m3.val[1], w, 3); r2 = vfmaq_laneq_f32(r2, m3.val[2], w, 3); t = vfmaq_laneq_f32(t, m3.val[3], w, 3);
        tw = vorrq_u32(tw, vreinterpretq_u32_f32(t));
        const float32x4_t a = vaddq_f32(r0, K3), bq = vaddq_f32(r1, Zero), c = vaddq_f32(r2, Zero);   /* canonical; A.w = 1.0 */
        vst1q_u8(scr + 48 * j, vrev32q_u8(vreinterpretq_u8_f32(a)));
        vst1q_u8(scr + 48 * j + 16, vrev32q_u8(vreinterpretq_u8_f32(bq)));
        vst1q_u8(scr + 48 * j + 32, vrev32q_u8(vreinterpretq_u8_f32(c)));
        {   /* position: fma(zxy p, C, fma(yzx p, B, fma(p, A, T))) */
            const uint8x16_t pu = vrev32q_u8(praw.val[j]);
            const float32x4_t p = vreinterpretq_f32_u8(pu), py = vreinterpretq_f32_u8(vqtbl1q_u8(pu, YZX)), pz = vreinterpretq_f32_u8(vqtbl1q_u8(pu, ZXY));
            mi = vmaxq_u32(mi, vbicq_u32(vreinterpretq_u32_f32(p), SGN));
            float32x4_t acc = vfmaq_f32(t, p, a);
            acc = vfmaq_f32(acc, py, bq);
            acc = vfmaq_f32(acc, pz, c);
            po[j] = vaddq_f32(acc, Zero);
        }
#pragma GCC unroll 3
        for (int s = 0; s < NST; s++) {   /* fma(zxy x, C, fma(yzx x, B, fm(x, A))) */
            const uint8x16_t xu = vrev32q_u8(traw[s].val[j]);
            const float32x4_t xv = vreinterpretq_f32_u8(xu), xy = vreinterpretq_f32_u8(vqtbl1q_u8(xu, YZX)), xz = vreinterpretq_f32_u8(vqtbl1q_u8(xu, ZXY));
            mi = vmaxq_u32(mi, vbicq_u32(vreinterpretq_u32_f32(xv), SGN));
            float32x4_t acc = vmulq_f32(xv, a);
            acc = vfmaq_f32(acc, xy, bq);
            acc = vfmaq_f32(acc, xz, c);
            os[s][j] = vaddq_f32(acc, Zero);
        }
        if (R105) {
            /* The cofactor rows, d = fms(a, b, fm(c, e)) = a*b - c*e, in a frame shifted by one lane: lane j of every vector here is lane j+1 (mod 3, word 3 fixed) of the AVX2 form, so the
             * same operands meet in the same operations and only three rotations of the matrix (zxy of A, B, C) are needed instead of six. e = c - a*b = -d (fmls), the products with x
             * are negated back by the canonical subtract (0 - x), and the result is rotated back (zxy) together with the byte reversal of the store. */
            const uint8x16_t xu = vrev32q_u8(sraw.val[j]);
            const float32x4_t x0 = vreinterpretq_f32_u8(xu), x1 = vreinterpretq_f32_u8(vqtbl1q_u8(xu, YZX)), x2 = vreinterpretq_f32_u8(vqtbl1q_u8(xu, ZXY));
            mi = vmaxq_u32(mi, vbicq_u32(vreinterpretq_u32_f32(x0), SGN));
            const float32x4_t A2 = vreinterpretq_f32_u8(vqtbl1q_u8(vreinterpretq_u8_f32(a), ZXY));
            const float32x4_t B2 = vreinterpretq_f32_u8(vqtbl1q_u8(vreinterpretq_u8_f32(bq), ZXY));
            const float32x4_t C2 = vreinterpretq_f32_u8(vqtbl1q_u8(vreinterpretq_u8_f32(c), ZXY));
            const float32x4_t e1 = vfmsq_f32(vmulq_f32(c, B2), A2, a);       /* -d1 = fm(zxy C, yzx B) - yzx A * zxy A, shifted */
            const float32x4_t e2 = vfmsq_f32(vmulq_f32(C2, a), bq, B2);      /* -d2 = fm(yzx C, zxy A) - zxy B * yzx B */
            const float32x4_t e3 = vfmsq_f32(vmulq_f32(bq, A2), C2, c);      /* -d3 = fm(zxy B, yzx A) - yzx C * zxy C */
            float32x4_t acc = vmulq_f32(e1, x1);                              /* fm(d1, x), fma(d2, yzx x, .), fma(d3, zxy x, .) */
            acc = vfmaq_f32(acc, e2, x2);
            acc = vfmaq_f32(acc, e3, x0);
            os[NST][j] = vsubq_f32(Zero, acc);
        }
    }
    /* the batch's checks, before any output is stored: a word at or above 2^18 in magnitude (or exponent 255) in what it reads, a bad matrix named with a nonzero weight */
    if (unlikely((vmaxvq_u32(mi) >= (uint32_t)B_IN) | (vgetq_lane_u32(tw, 3) != 0))) return 0;
    /* stream-major, 64 bytes at a time */
    {
        uint8x16x4_t o;
#pragma GCC unroll 4
        for (int j = 0; j < 4; j++) o.val[j] = vrev32q_u8(vreinterpretq_u8_f32(po[j]));
        vst1q_u8_x4(ls + k->pos + 16 * v, o);
    }
#pragma GCC unroll 3
    for (int s = 0; s < NST; s++) {
        uint8x16x4_t o;
#pragma GCC unroll 4
        for (int j = 0; j < 4; j++) o.val[j] = vrev32q_u8(vreinterpretq_u8_f32(os[s][j]));
        vst1q_u8_x4(ls + k->st[s] + 16 * v, o);
    }
    if (R105) {
        uint8x16x4_t o;
#pragma GCC unroll 4
        for (int j = 0; j < 4; j++) o.val[j] = vqtbl1q_u8(vreinterpretq_u8_f32(os[NST][j]), BS_ZXY);
        vst1q_u8_x4(ls + k->s60 + 16 * v, o);
    }
    return 1;
}
/* PS3_EDGE_SKIN_STATS=1: what the batches look like (the records of a batch: weights and indexes, 8 bytes a vertex) */
static NOINL void esn_stats_batch(const uint8_t* b)
{
    uint64_t r[4]; memcpy(r, b, 32);
    unsigned mask = 0;
    for (int q = 0; q < 4; q++) for (int i = 0; i < 4; i++) if (b[8 * q + 2 * i]) mask |= 1u << i;
    int need = 0; for (int i = 0; i < 4; i++) if (mask >> i & 1) need = i + 1;
    t_es.need[need]++; t_es.nbat++;
    t_es.alleq += r[0] == r[1] && r[1] == r[2] && r[2] == r[3];
    t_es.eqprev += (r[1] == r[0]) + (r[2] == r[1]) + (r[3] == r[2]);
}
static inline __attribute__((always_inline)) void skin_run_n_t(uint8_t* ls, const Skin* k, uint32_t n4, uint32_t chunk, uint32_t iw, uint32_t csr, const int R105, const int NST)
{
    const int stats = __atomic_load_n(&g_esn_stats, __ATOMIC_RELAXED);
    for (uint32_t rem = n4, base = 0; rem; ) {
        const uint32_t cnt = rem > chunk ? chunk : rem;
        for (uint32_t j = 0; j < cnt; j += 4) {
            if (unlikely(stats)) esn_stats_batch(ls + (iw & LSQ) + 8 * (base + j));
            if (unlikely(!skin_batch4_n(ls, k, base + j, j, iw, R105, NST))) { t_es.slow++; skin_slow4(ls, k, base + j, j, iw, csr); }
        }
        base += cnt;
        rem -= cnt;
    }
}
/* one more skinning call of this thread (after the run): counts and, every 1,024th call, the thread's line */
static void esn_stat_call(const Skin* k, uint32_t n4)
{
    EsnStat* t = &t_es;
    t->calls++; t->verts += n4; t->batches += n4 / 4;
    t->kcalls[k->r105][k->nst]++; t->kverts[k->r105][k->nst] += n4;
    const uint32_t s0 = k->pos >> 6, s1 = (k->nst ? k->st[0] : k->s60) >> 6, s2 = k->s60 >> 6;
#define ESN_NEAR(a, b) ((((a) - (b) + 1) & 255u) <= 2u)                 /* the two lines are in the same L1 set or the next one (16 KB apart, 256 sets of 64 bytes) */
    if (k->nst && k->r105 && ESN_NEAR(s0, s1) && ESN_NEAR(s0, s2) && ESN_NEAR(s1, s2)) { t->same_set_calls++; t->same_set_verts += n4; }
#undef ESN_NEAR
    if (n4 == 1024) { t->full_calls++; t->full_verts += n4; }
    t->pf_l2_calls += k->pf == 2;
    if (t->calls & 1023) return;
    fprintf(stderr, "[edge-skin] (this SPU thread) NEON skinning: calls %llu, %llu vertices, exact-path batches %llu of %llu; kinds (r105 nst: calls / vertices) 10 %llu / %llu, 11 %llu / %llu, 12 %llu / %llu, 13 %llu / %llu, "
            "00 %llu / %llu; position, stream and S60 within one L1 set: %llu calls, %llu vertices; calls of 1024 vertices: %llu, %llu vertices; prefetch to the L2 in %llu calls (PS3_EDGE_SKIN_PF %d)",
            t->calls, t->verts, t->slow, t->batches, t->kcalls[1][0], t->kverts[1][0], t->kcalls[1][1], t->kverts[1][1], t->kcalls[1][2], t->kverts[1][2], t->kcalls[1][3], t->kverts[1][3],
            t->kcalls[0][0], t->kverts[0][0], t->same_set_calls, t->same_set_verts, t->full_calls, t->full_verts, t->pf_l2_calls, __atomic_load_n(&g_esn_pf, __ATOMIC_RELAXED));
    if (t->nbat) fprintf(stderr, "; batches %llu: slots needed 1 %llu, 2 %llu, 3 %llu, 4 %llu, four equal records %llu, vertices equal to the one before %llu", t->nbat, t->need[0] + t->need[1], t->need[2], t->need[3], t->need[4], t->alleq, t->eqprev);
    fputc('\n', stderr);
}
#define SKIN_RUN_N(x, n) \
    static NOINL void skin_run_n_##x##n(uint8_t* ls, const Skin* k, uint32_t n4, uint32_t c, uint32_t iw, uint32_t csr) \
    { skin_run_n_t(ls, k, n4, c, iw, csr, x, n); }
SKIN_RUN_N(0, 0) SKIN_RUN_N(0, 1) SKIN_RUN_N(0, 2) SKIN_RUN_N(0, 3) SKIN_RUN_N(1, 0) SKIN_RUN_N(1, 1) SKIN_RUN_N(1, 2) SKIN_RUN_N(1, 3)
/* [r105][nst]; multi-matrix kinds only (the single-matrix kinds never occur in the recordings or the console runs and keep the SIMDe form) */
static const SkinRun k_skin_run_n[2][4] = {
    { skin_run_n_00, skin_run_n_01, skin_run_n_02, skin_run_n_03 },
    { skin_run_n_10, skin_run_n_11, skin_run_n_12, skin_run_n_13 },
};
#endif
