/* job217_fast.h -- helpers of the FAST variants of the job 217 enemy kernels (fp3c j217, 2026-12-06). Included by job217_native.c after the three
 * job217_k_<addr>.inc files and before job217_f_<addr>.inc (which job217_gen_fast.py makes from the same lifted functions). Switch build and host test.
 *
 * Why the fast variants are cheaper (run 139: k_46D0 2.16%, k_6740 1.20%, k_5E58 0.42% of all busy samples; dynamic aarch64 instruction counts per call in RESULT.md):
 *   K_LDB / K_STB   a local-store access whose address is an ENTRY base register + a constant (the generator's abstract value, the same one that classifies the
 *                   stores against the constant pool) goes through a pointer made once at the entry: `ldr q, [P, #off]` + `rev32`, where the lifted accessor's
 *                   form is `add` + `and 0x3FFF0` + `ldr` + `rev32` (spu_ls_read128 / spu_ls_write128 mask the address at every access). The base's alignment and
 *                   its range (base + lowest offset >= 0, base + highest offset + 16 <= 0x40000) are checked once at the entry (K_RANGE_BOUNDS); a call that
 *                   fails them is declined before anything is written and the lifted function runs. Inside that range the mask changes nothing, so the
 *                   accesses read and write the same quadwords, in the same order, as before.
 *   K_FI            spu_fi in 19 vector operations instead of 23 (algebra in the comment of k_fi); exhaustively tested against spu_fi_exact (j217/RESULT.md).
 *   K_POOL_OK_F     the three-quadword constant-pool check as three loads and byte compares without the byte swap.
 *   (the generated text also reads the speculation cap and the failure counters through locals: one load of the cap per call instead of one per speculative run.) */
#ifndef JOB217_FAST_H
#define JOB217_FAST_H

#if !(defined(SPU_LS_FASTPATH) && SPU_LS_FASTPATH)
#error "job217_fast.h needs SPU_LS_FASTPATH (the lifted accessors without the debug probes, ctx->ls_store as the store)"
#endif

/* ---- local-store access through a pointer into the store: the body of spu_ls_read128 / spu_ls_write128 (FASTPATH form) without the address mask ---- */
static inline __attribute__((always_inline)) u128 k_ldb(const uint8_t* p)
{
    u128 v;
#if SPU_LS_VEC
    _mm_storeu_si128((__m128i*)v._u8, spu_ls_bswap_words(_mm_loadu_si128((const __m128i*)p)));
#elif defined(__ARM_NEON)
    vst1q_u8(v._u8, vrev32q_u8(vld1q_u8(p)));
#else
    for (int i = 0; i < 4; i++)
        v._u32[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) | ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
#endif
    return v;
}
static inline __attribute__((always_inline)) void k_stb(uint8_t* p, u128 val)
{
#if SPU_LS_VEC
    _mm_storeu_si128((__m128i*)p, spu_ls_bswap_words(_mm_loadu_si128((const __m128i*)val._u8)));
#elif defined(__ARM_NEON)
    vst1q_u8(p, vrev32q_u8(vld1q_u8(val._u8)));
#else
    for (int i = 0; i < 4; i++) {
        const uint32_t w = val._u32[i];
        p[i * 4] = (uint8_t)(w >> 24); p[i * 4 + 1] = (uint8_t)(w >> 16); p[i * 4 + 2] = (uint8_t)(w >> 8); p[i * 4 + 3] = (uint8_t)w;
    }
#endif
}
#define K_LDB(P, off)        k_ldb((P) + (off))
#define K_STB(P, off, val)   k_stb((P) + (off), (val))

/* the accesses at b + lo .. b + hi (quadwords, so hi + 16 is the end) stay inside the 256 KB store (no wrap: the lifted accessor's mask is then the identity) */
static inline int K_RANGE_BOUNDS(uint32_t b, int lo, int hi)
{
    if (b >= 0x40000u) return 0;
    const int64_t a0 = (int64_t)b + lo, a1 = (int64_t)b + hi + 16;
    return a0 >= 0 && a1 <= 0x40000;
}

#ifdef K_VERIFY
/* the claim of the generator: the (masked) address of the lifted access equals the entry base + the offset the fast access uses */
#define K_VER_A(ADDR, E, off, id) do { const uint32_t _a = (uint32_t)(ADDR) & 0x3FFF0u, _b = ((uint32_t)((E) + (uint32_t)(off))) & 0x3FFF0u; if (_a != _b) { \
    fprintf(stderr, "K_VERIFY: access claim %s wrong: %05X against %05X\n", id, _a, _b); abort(); } } while (0)
#endif

/* ---- spu_fi: floating interpolate (the Newton step after frest / frsqest), the lanes of spu_fi's NEON form with fewer operations.
 * With est = the estimate (b) and y = the low 19 bits of the operand (a), spu_fi computes (spu_fi_exact: the 64-bit magnitude, then truncation)
 *     hi = base << 19, base = est bits 10..22;  p = step * y, step = est bits 0..9;  d = hi - p (mod 2^32);  brw = hi < p
 *     frac = (brw ? d >> 8 : d >> 9) & 0x7FFFFF;  e2 = e - brw, e = est bits 23..30;  zero when e == 0 or e2 == 0;
 *     result = sign | e2 << 23 | frac, or +0.
 * Here: hi = (est << 9) & 0xFFF80000 (the same field); d + (d & brw) = d << 1 where brw, so one shift by 9 gives both fractions and the 23-bit
 * width makes the mask unnecessary (bit 8..30 of d where brw: the lifted (d >> 8) & 0x7FFFFF); the exponent field (est & 0x7F800000) minus 1 << 23 where
 * brw is e2 << 23 mod 2^32, and a result is +0 exactly when e2 << 23 is outside 1 << 23 .. 255 << 23 (e = 0 gives 0 or 0xFF800000, e2 = 0 gives 0):
 * (x - 0x00800000) > 0x7F000000, unsigned. Plain vector extensions: the same text runs on the host test and on aarch64. */
static inline __attribute__((always_inline)) u128 k_fi(u128 a, u128 b)
{
    const kv4 est = K_V(b);
    const kv4 y = K_V(a) & (kv4){ 0x7FFFFu, 0x7FFFFu, 0x7FFFFu, 0x7FFFFu };
    const kv4 hi = (est << 9) & (kv4){ 0xFFF80000u, 0xFFF80000u, 0xFFF80000u, 0xFFF80000u };
    const kv4 p = (est & (kv4){ 0x3FFu, 0x3FFu, 0x3FFu, 0x3FFu }) * y;
    const kv4 d = hi - p;
    const kv4 brw = (kv4)(hi < p);                                   /* all ones where the subtraction borrowed */
    const kv4 frac = (d + (d & brw)) >> 9;
    const kv4 e2s = (est & (kv4){ 0x7F800000u, 0x7F800000u, 0x7F800000u, 0x7F800000u }) + (brw << 23);
    const kv4 zero = (kv4)((e2s - (kv4){ 0x00800000u, 0x00800000u, 0x00800000u, 0x00800000u }) > (kv4){ 0x7F000000u, 0x7F000000u, 0x7F000000u, 0x7F000000u });
    const kv4 res = ((est & (kv4){ 0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u }) | e2s | frac) & ~zero;
    return K_U(res);
}
#define K_FI(a, b) k_fi((a), (b))

/* ---- the constant pool of 0x46D0 / 0x6740 (the three quadwords of k_pool in job217_native.c) compared on the store's own byte order: three loads, no byte swap ---- */
static inline int K_POOL_OK_F(const spu_context* ctx)
{
    static const uint8_t be[3][16] = {
        { 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13 },
        { 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17 },
        { 0x3F, 0x80, 0x00, 0x00, 0xBF, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } };
    const uint8_t* p = &SPU_LS_BASE(ctx)[0x9BE0u];
    uint64_t d = 0;
    for (int q = 0; q < 3; q++) {
        uint64_t a, b, c, e;
        memcpy(&a, p + 16 * q, 8); memcpy(&b, p + 16 * q + 8, 8); memcpy(&c, be[q], 8); memcpy(&e, be[q] + 8, 8);
        d |= (a ^ c) | (b ^ e);
    }
    return d == 0;
}

#endif /* JOB217_FAST_H */
