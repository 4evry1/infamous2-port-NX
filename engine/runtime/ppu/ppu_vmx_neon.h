/* ppu_vmx_neon.h -- NEON forms of the VMX helpers of ppu_vmx.h (main-hot2, 2026-11-27).
 *
 * ppu_vmx.h has had NEON forms of vmaddfp / vnmsubfp since hz-0.32 (56 AArch64 instructions a call); every other helper is still the
 * scalar loop, a four-lane byte-swap / flush / NaN-fix chain of 70 to 140 instructions per call (func_004ABB84, a 4x4 matrix routine of the
 * game's SIMD math library 0x004A0000..0x004AFFFF, is 5.8 KB of code for about 100 PPC instructions). The calls in the 230 functions with
 * the most MAIN samples of run119 / run123, weighted by those samples: vmaddfp 52%, vaddfp 12%, vnmsubfp 7%, vsubfp 6%, the float compares
 * 7.5%, vcfsx 3.7%, vrefp + vrsqrtefp 3.7%, vmaxfp + vminfp 2%, word / byte shifts 2.6%, word compares 2.1%, vctsxs + vctuxs 0.9%: this file
 * is the NEON form of every one of them, and a cheaper form of the two the console already had.
 *
 * Every function here is a lane-wise copy of its scalar namesake in ppu_vmx.h and gives the SAME 16 result bytes, the same VSCR update and
 * the same CR6 nibble for every input, whatever the FPCR:
 *   - the arithmetic is the one IEEE operation the scalar form performs on one lane (FADD, FSUB, FDIV, FSQRT, FMUL, FMLA, FCVT*), done under
 *     the same FPCR, so its result is the scalar form's;
 *   - NaN results never rely on what the hardware produces: the lanes the scalar form routes through vmx_vnan2 / vmx_vnan1 / vmx_fix are
 *     rebuilt here by the same rules (an A NaN quieted, else a B NaN quieted, else 0x7FC00000), from the operand lanes, not from the result;
 *   - VSCR[NJ] flushes (input and result) are vmx_flush's: a lane with exponent 0 keeps only its sign;
 *   - registers stay big-endian in memory: one rev32 in and one out, as vmx_ld4 / vmx_st4 do (the all-ones / zero results of the compares
 *     are the same in either byte order and are stored as they are).
 * Every helper loads all its operands before it stores, so the destination may alias any source (the scalar helpers compute into a
 * temporary first for the same reason).
 *
 * Cost: a flush is 3 instructions (CMTST, ORR, AND against the exponent mask), a NaN test one FCMEQ (x == x), the keep mask of VSCR[NJ] a
 * conditional select and a dup per call.  Instructions of one call, operands in memory, AArch64 compile of the Switch build (scalar form ->
 * this file): vaddfp 73 -> 37, vmaddfp 56 -> 37, vmaxfp 70 -> 40, vrefp 104 -> 29, vcmpgtfp 143 -> 34, vcfsx 54 -> 8, vctsxs 119 -> 20,
 * vslw 43 -> 10.
 *
 * Proof: engine/runtime/ppu/tests/vmxneon/ (host x86-64: these forms on an arm_neon.h written lane by lane, against the scalar helpers of
 * ppu_vmx.h, on a list of special words in every pair and on random operands, every VSCR[NJ] state, every scale / shift count; the REAL
 * lifted functions compiled both ways and run on random registers and memory), and at every boot of the console ppu_vmx_neon_selftest.h
 * (called from hz_vmx_selftest.c) repeats the comparison on the real CPU (the game does not start on a difference).
 *
 * Compile-time switches (the style of PPU_VMX_SCALAR, which still turns every NEON form off):
 *   -DPPU_VMX_NEON_OPS=<mask>   bit 0 vaddfp vsubfp, 1 vmaxfp vminfp, 2 vrefp vrsqrtefp, 3 vcmp{eq,ge,gt}fp, 4 vcfsx vcfux, 5 vctsxs vctuxs,
 *                               6 vslw vsrw vsraw vslb vsrb vsrab, 7 vcmpequw vcmpgtsw vcmpgtuw, 8 vmaddfp vnmsubfp (a cheaper form of the
 *                               existing NEON ones). Default 0x1FF. -DPPU_VMX_NEON_OPS=0 = ppu_vmx.h as it was.
 * This header is included by ppu_vmx.h inside its NEON block, after vmx_ld4 / vmx_st4.
 */
#ifndef PPU_VMX_NEON_H
#define PPU_VMX_NEON_H

#ifndef PPU_VMX_NEON_OPS
#define PPU_VMX_NEON_OPS 0x1FF
#endif

/* ---- helpers ---- */
VMX_INL uint32x4_t vmxn_ldraw(const void* p) { return vreinterpretq_u32_u8(vld1q_u8((const uint8_t*)p)); }   /* no byte swap */
VMX_INL void vmxn_straw(void* p, uint32x4_t v) { vst1q_u8((uint8_t*)p, vreinterpretq_u8_u32(v)); }
VMX_INL float32x4_t vmxn_f(uint32x4_t x) { return vreinterpretq_f32_u32(x); }
VMX_INL uint32x4_t vmxn_u(float32x4_t x) { return vreinterpretq_u32_f32(x); }
/* VSCR[NJ] as a keep mask: all ones, or only the sign bit with NJ.  vmxn_flush(x, k) is vmx_flush on four lanes: a lane whose exponent field
 * is 0 (a zero or a denormal) keeps only the bits of k (the sign with NJ, everything without), any other lane is unchanged. */
VMX_INL uint32x4_t vmxn_keep(uint32_t vscr) { return vdupq_n_u32((vscr & VMX_NJ) ? 0x80000000u : 0xFFFFFFFFu); }
VMX_INL uint32x4_t vmxn_flush(uint32x4_t x, uint32x4_t keep) {
    return vandq_u32(x, vorrq_u32(vtstq_u32(x, vdupq_n_u32(0x7F800000u)), keep));
}
/* an all-ones mask where the lane is NOT a NaN (any sign, any payload): x == x is false only for a NaN */
VMX_INL uint32x4_t vmxn_notnan(uint32x4_t x) { return vceqq_f32(vmxn_f(x), vmxn_f(x)); }
VMX_INL uint32x4_t vmxn_qnan(void) { return vdupq_n_u32(0x7FC00000u); }
/* vmx_fix: any NaN lane becomes 0x7FC00000 */
VMX_INL uint32x4_t vmxn_fix(uint32x4_t r) { return vbslq_u32(vmxn_notnan(r), r, vmxn_qnan()); }
/* vmx_vnan2(r, a, b) on four lanes: A a NaN -> A | 0x7FC00000, else B a NaN -> B | 0x7FC00000, else vmx_fix(r) */
VMX_INL uint32x4_t vmxn_nan2(uint32x4_t r, uint32x4_t a, uint32x4_t b) {
    const uint32x4_t q = vmxn_qnan();
    const uint32x4_t rb = vbslq_u32(vmxn_notnan(b), vmxn_fix(r), vorrq_u32(b, q));
    return vbslq_u32(vmxn_notnan(a), rb, vorrq_u32(a, q));
}
/* vmx_vnan1(r, b) on four lanes: B a NaN -> B | 0x7FC00000, else vmx_fix(r) */
VMX_INL uint32x4_t vmxn_nan1(uint32x4_t r, uint32x4_t b) {
    return vbslq_u32(vmxn_notnan(b), vmxn_fix(r), vorrq_u32(b, vmxn_qnan()));
}
/* the float 2^e built from its exponent field (e within -31..31 here): the scale the scalar forms of ppu_vmx.h multiply by */
VMX_INL float vmxn_p2(int e) { return vmx_f((uint32_t)(127 + e) << 23); }
/* the CR6 nibble [all, 0, none, 0] of a compare's all-ones / zero lane mask */
VMX_INL uint32_t vmxn_cr6(uint32x4_t m) { return (uint32_t)((vminvq_u32(m) != 0) << 3 | (vmaxvq_u32(m) == 0) << 1); }

#if (PPU_VMX_NEON_OPS) & 256
/* vmaddfp: flush(fix(fmaf(a, c, b))) with a, b, c flushed.  vnmsubfp: flush(fix(-fmaf(a, c, -b))): the fused a*c - b, then its sign flipped
 * (not FMLS: -(+0) is -0 where b - a*c would give +0). */
VMX_INL void vmx_vmaddfp_nx(VMX_D, VMX_A, VMX_B, VMX_C, uint32_t vscr) {
    const uint32x4_t k = vmxn_keep(vscr);
    const uint32x4_t x = vmxn_flush(vmx_ld4(a_), k), y = vmxn_flush(vmx_ld4(b_), k), z = vmxn_flush(vmx_ld4(c_), k);
    vmx_st4(d_, vmxn_flush(vmxn_fix(vmxn_u(vfmaq_f32(vmxn_f(y), vmxn_f(x), vmxn_f(z)))), k));   /* x*z + y */
}
VMX_INL void vmx_vnmsubfp_nx(VMX_D, VMX_A, VMX_B, VMX_C, uint32_t vscr) {
    const uint32x4_t k = vmxn_keep(vscr);
    const uint32x4_t x = vmxn_flush(vmx_ld4(a_), k), y = vmxn_flush(vmx_ld4(b_), k), z = vmxn_flush(vmx_ld4(c_), k);
    vmx_st4(d_, vmxn_flush(vmxn_fix(vmxn_u(vnegq_f32(vfmaq_f32(vnegq_f32(vmxn_f(y)), vmxn_f(x), vmxn_f(z))))), k));   /* -(x*z - y) */
}
#endif

#if (PPU_VMX_NEON_OPS) & 1
/* VMX_FBIN with flush_in = 1: vaddfp / vsubfp */
VMX_INL void vmx_vaddfp_neon(VMX_D, VMX_A, VMX_B, uint32_t vscr) {
    const uint32x4_t k = vmxn_keep(vscr);
    const uint32x4_t x = vmxn_flush(vmx_ld4(a_), k), y = vmxn_flush(vmx_ld4(b_), k);
    vmx_st4(d_, vmxn_flush(vmxn_nan2(vmxn_u(vaddq_f32(vmxn_f(x), vmxn_f(y))), x, y), k));
}
VMX_INL void vmx_vsubfp_neon(VMX_D, VMX_A, VMX_B, uint32_t vscr) {
    const uint32x4_t k = vmxn_keep(vscr);
    const uint32x4_t x = vmxn_flush(vmx_ld4(a_), k), y = vmxn_flush(vmx_ld4(b_), k);
    vmx_st4(d_, vmxn_flush(vmxn_nan2(vmxn_u(vsubq_f32(vmxn_f(x), vmxn_f(y))), x, y), k));
}
#endif

#if (PPU_VMX_NEON_OPS) & 2
/* VMX_FBIN with flush_in = 0: vmaxfp / vminfp, step for step the scalar vmx_maxf / vmx_minf (compares by FCMEQ / FCMGT / FCMLT, so
 * the denormal rule of the FPCR is the scalar compare's too): a NaN lane -> vmx_vnan2; both operands equal to zero -> max takes
 * B if A is negative (else A), min takes A if A is negative (else B); otherwise max is A > B ? A : B and min is A < B ? A : B.
 * The result is flushed. */
VMX_INL void vmx_vmaxfp_neon(VMX_D, VMX_A, VMX_B, uint32_t vscr) {
    const uint32x4_t k = vmxn_keep(vscr);
    const uint32x4_t x = vmx_ld4(a_), y = vmx_ld4(b_);
    const uint32x4_t zz = vandq_u32(vceqzq_f32(vmxn_f(x)), vceqzq_f32(vmxn_f(y)));
    const uint32x4_t neg = vreinterpretq_u32_s32(vshrq_n_s32(vreinterpretq_s32_u32(x), 31));
    const uint32x4_t z = vbslq_u32(zz, vbslq_u32(neg, y, x), vbslq_u32(vcgtq_f32(vmxn_f(x), vmxn_f(y)), x, y));
    vmx_st4(d_, vmxn_flush(vmxn_nan2(z, x, y), k));
}
VMX_INL void vmx_vminfp_neon(VMX_D, VMX_A, VMX_B, uint32_t vscr) {
    const uint32x4_t k = vmxn_keep(vscr);
    const uint32x4_t x = vmx_ld4(a_), y = vmx_ld4(b_);
    const uint32x4_t zz = vandq_u32(vceqzq_f32(vmxn_f(x)), vceqzq_f32(vmxn_f(y)));
    const uint32x4_t neg = vreinterpretq_u32_s32(vshrq_n_s32(vreinterpretq_s32_u32(x), 31));
    const uint32x4_t z = vbslq_u32(zz, vbslq_u32(neg, x, y), vbslq_u32(vcltq_f32(vmxn_f(x), vmxn_f(y)), x, y));
    vmx_st4(d_, vmxn_flush(vmxn_nan2(z, x, y), k));
}
#endif

#if (PPU_VMX_NEON_OPS) & 4
/* VMX_FUN with flush_in = 1, nanmode 2: vrefp = 1.0f / f (IEEE division), vrsqrtefp = 1.0f / sqrtf(f) */
VMX_INL void vmx_vrefp_neon(VMX_D, VMX_B, uint32_t vscr) {
    const uint32x4_t k = vmxn_keep(vscr);
    const uint32x4_t y = vmxn_flush(vmx_ld4(b_), k);
    vmx_st4(d_, vmxn_flush(vmxn_nan1(vmxn_u(vdivq_f32(vdupq_n_f32(1.0f), vmxn_f(y))), y), k));
}
VMX_INL void vmx_vrsqrtefp_neon(VMX_D, VMX_B, uint32_t vscr) {
    const uint32x4_t k = vmxn_keep(vscr);
    const uint32x4_t y = vmxn_flush(vmx_ld4(b_), k);
    vmx_st4(d_, vmxn_flush(vmxn_nan1(vmxn_u(vdivq_f32(vdupq_n_f32(1.0f), vsqrtq_f32(vmxn_f(y)))), y), k));
}
#endif

#if (PPU_VMX_NEON_OPS) & 8
/* VMX_CMPF: the operands flushed (VSCR[NJ]), an ordered compare (a NaN lane is false), all-ones / zero lanes,
 * the CR6 nibble. The lane masks are the same in either byte order. */
#define VMXN_CMPF(name, cmp) \
VMX_INL uint32_t name(VMX_D, VMX_A, VMX_B, uint32_t vscr) { \
    const uint32x4_t k = vmxn_keep(vscr); \
    const float32x4_t x = vmxn_f(vmxn_flush(vmx_ld4(a_), k)), y = vmxn_f(vmxn_flush(vmx_ld4(b_), k)); \
    const uint32x4_t m = cmp(x, y); \
    vmxn_straw(d_, m); \
    return vmxn_cr6(m); }
VMXN_CMPF(vmx_vcmpeqfp_neon, vceqq_f32)
VMXN_CMPF(vmx_vcmpgefp_neon, vcgeq_f32)
VMXN_CMPF(vmx_vcmpgtfp_neon, vcgtq_f32)
#endif

#if (PPU_VMX_NEON_OPS) & 16
/* vcfux / vcfsx: (float)(uint32) / (float)(int32) lane times the exact power of two 2^-uimm (vmx_p2, as the scalar
 * forms of ppu_vmx.h do on the Switch) */
VMX_INL void vmx_vcfux_neon(VMX_D, VMX_B, unsigned uimm) {
    vmx_st4(d_, vmxn_u(vmulq_f32(vcvtq_f32_u32(vmx_ld4(b_)), vdupq_n_f32(vmxn_p2(-(int)uimm)))));
}
VMX_INL void vmx_vcfsx_neon(VMX_D, VMX_B, unsigned uimm) {
    vmx_st4(d_, vmxn_u(vmulq_f32(vcvtq_f32_s32(vreinterpretq_s32_u32(vmx_ld4(b_))), vdupq_n_f32(vmxn_p2(-(int)uimm)))));
}
#endif

#if (PPU_VMX_NEON_OPS) & 32
/* vctsxs / vctuxs: f = lane * 2^uimm; FCVTZS / FCVTZU truncate toward zero, saturate and give 0 for a NaN, which is what
 * the scalar branches return; VSCR[SAT] is set when a non-NaN lane is out of range (f < -2^31 or f >= 2^31; f < 0 or
 * f >= 2^32). */
VMX_INL void vmx_vctsxs_neon(VMX_D, VMX_B, unsigned uimm, uint32_t* vscr) {
    const float32x4_t f = vmulq_f32(vmxn_f(vmx_ld4(b_)), vdupq_n_f32(vmxn_p2((int)uimm)));
    const uint32x4_t sat = vorrq_u32(vcltq_f32(f, vdupq_n_f32(-2147483648.0f)), vcgeq_f32(f, vdupq_n_f32(2147483648.0f)));
    if (vmaxvq_u32(sat)) *vscr |= VMX_SAT;
    vmx_st4(d_, vreinterpretq_u32_s32(vcvtq_s32_f32(f)));
}
VMX_INL void vmx_vctuxs_neon(VMX_D, VMX_B, unsigned uimm, uint32_t* vscr) {
    const float32x4_t f = vmulq_f32(vmxn_f(vmx_ld4(b_)), vdupq_n_f32(vmxn_p2((int)uimm)));
    const uint32x4_t sat = vorrq_u32(vcltq_f32(f, vdupq_n_f32(0.0f)), vcgeq_f32(f, vdupq_n_f32(4294967296.0f)));
    if (vmaxvq_u32(sat)) *vscr |= VMX_SAT;
    vmx_st4(d_, vcvtq_u32_f32(f));
}
#endif

#if (PPU_VMX_NEON_OPS) & 64
/* integer shifts: the count is the low bits of the matching element of B (vsl/vsr/vsra w: 5 bits, b: 3 bits). USHL / SSHL take the
 * count as a signed byte of each lane: positive = left, negative = right. */
VMX_INL void vmx_vslw_neon(VMX_D, VMX_A, VMX_B) {
    vmx_st4(d_, vshlq_u32(vmx_ld4(a_), vreinterpretq_s32_u32(vandq_u32(vmx_ld4(b_), vdupq_n_u32(31)))));
}
VMX_INL void vmx_vsrw_neon(VMX_D, VMX_A, VMX_B) {
    vmx_st4(d_, vshlq_u32(vmx_ld4(a_), vnegq_s32(vreinterpretq_s32_u32(vandq_u32(vmx_ld4(b_), vdupq_n_u32(31))))));
}
VMX_INL void vmx_vsraw_neon(VMX_D, VMX_A, VMX_B) {
    vmx_st4(d_, vreinterpretq_u32_s32(vshlq_s32(vreinterpretq_s32_u32(vmx_ld4(a_)),
                                                vnegq_s32(vreinterpretq_s32_u32(vandq_u32(vmx_ld4(b_), vdupq_n_u32(31)))))));
}
VMX_INL void vmx_vslb_neon(VMX_D, VMX_A, VMX_B) {
    const int8x16_t n = vreinterpretq_s8_u8(vandq_u8(vld1q_u8((const uint8_t*)b_), vdupq_n_u8(7)));
    vst1q_u8((uint8_t*)d_, vshlq_u8(vld1q_u8((const uint8_t*)a_), n));
}
VMX_INL void vmx_vsrb_neon(VMX_D, VMX_A, VMX_B) {
    const int8x16_t n = vnegq_s8(vreinterpretq_s8_u8(vandq_u8(vld1q_u8((const uint8_t*)b_), vdupq_n_u8(7))));
    vst1q_u8((uint8_t*)d_, vshlq_u8(vld1q_u8((const uint8_t*)a_), n));
}
VMX_INL void vmx_vsrab_neon(VMX_D, VMX_A, VMX_B) {
    const int8x16_t n = vnegq_s8(vreinterpretq_s8_u8(vandq_u8(vld1q_u8((const uint8_t*)b_), vdupq_n_u8(7))));
    vst1q_u8((uint8_t*)d_, vreinterpretq_u8_s8(vshlq_s8(vreinterpretq_s8_u8(vld1q_u8((const uint8_t*)a_)), n)));
}
#endif

#if (PPU_VMX_NEON_OPS) & 128
/* word compares (record forms return the CR6 nibble): all-ones / zero lanes, stored as they are */
VMX_INL uint32_t vmx_vcmpequw_neon(VMX_D, VMX_A, VMX_B) {
    const uint32x4_t m = vceqq_u32(vmxn_ldraw(a_), vmxn_ldraw(b_));   /* equality does not depend on the byte order */
    vmxn_straw(d_, m);
    return vmxn_cr6(m);
}
VMX_INL uint32_t vmx_vcmpgtsw_neon(VMX_D, VMX_A, VMX_B) {
    const uint32x4_t m = vcgtq_s32(vreinterpretq_s32_u32(vmx_ld4(a_)), vreinterpretq_s32_u32(vmx_ld4(b_)));
    vmxn_straw(d_, m);
    return vmxn_cr6(m);
}
VMX_INL uint32_t vmx_vcmpgtuw_neon(VMX_D, VMX_A, VMX_B) {
    const uint32x4_t m = vcgtq_u32(vmx_ld4(a_), vmx_ld4(b_));
    vmxn_straw(d_, m);
    return vmxn_cr6(m);
}
#endif

#endif /* PPU_VMX_NEON_H */
