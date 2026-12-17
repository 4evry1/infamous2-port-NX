/* job218_native.c -- inFAMOUS 2 (BCES01143): kernels of SPU job 218 (jobmod_ab654d30fd90_efe70, the skeletal animation
 * job, internally job2025) natively: the pose blends 0x16320 and 0x17280, the rotation unpacker 0x1C510, the joint
 * matrix builder 0x17780, the matrix products 0x18B80 and the root transform loop 0x5814 (each has its own model,
 * below). Switch build only (switch/natives/: the PC build compiles every C file of natives/spu); written for this
 * port, not derived from another project.
 *
 * What 0x16320 does. It blends two arrays of joint transforms into a third, four joints at a time (a group is
 * 192 bytes: four joints of three quadwords each):
 *     r3 = destination   r5 = pose A   r7 = pose B   r9 = blend factor t (a float in word 0)   r10 = joints
 *     r6 / r8 = weight bytes of A / of B, one byte a joint (null = every byte 255)
 *     r4 = where the blended weight bytes go, one byte a joint
 * From the two weight bytes of a joint (w = byte * 256/255 / 256, all in SPU single precision) it takes a blend
 * factor s from t and the larger weight (a reciprocal estimate with one Newton step), and the output weight byte
 * (the weights blended by s, scaled by 255/256 plus 1/512, truncated to 0..255). A joint's first quadword (a
 * rotation quaternion) is blended along the shorter arc: |dot| is turned into an angle by the job's arccos
 * polynomial, and the two scales sin((1-s)*angle) / sin(angle) and sin(s*angle) / sin(angle) come from the job's
 * sine polynomial; nearly parallel quaternions (|dot| > 0.999) use (1-s) and s instead. Its other two quadwords
 * are blended linearly, a - a*s + b*s. A joint whose weight byte in A is zero takes B's three quadwords as they
 * are, and one whose byte in B is zero (and A's is not) takes A's. The padding joints of a last group that is
 * not full are computed and stored like the others, so the whole group's bytes match the lifted code's.
 * The lifted code is a software pipeline of this (the SPU code overlaps one group's loads and weight arithmetic
 * with the previous group's blend and stores); the model below is one group at a time, with the same operations
 * in the same order, so every float is the SPU's.
 *
 * What 0x17280 does. The same weights and zero-weight takes over arrays of one float a joint (a group is one
 * quadword): r3 = destination, r4 = output weight bytes, r5 / r7 = the arrays, r6 / r8 = their weight bytes,
 * r9 = flag bytes (null = none), r10 = t, r11 = joints. The float is blended linearly; where the joint's flag byte
 * has bit 0 set the result is clamped to 0..1. It spills no register and changes none a caller keeps.
 *
 * Three more (hz-0.134): 0x13FC0 copies N quadwords (the pose copy), 0x1A570 unpacks 48-bit "smallest three" quaternions with
 * 15-bit components, and 0x179C0 is the hierarchy pass that turns the local joints of one skeleton level into world joints (it
 * replaces the job's software pipeline 0x17F1C / 0x17DB8 and its one-group loop 0x18320 with the same statements on NEON registers,
 * four joints a group); each has its own model below. 0x179C0 alone was 1.8% of the village's busy worker samples lifted.
 *
 * Two more (hz-0.135): the keyframe samplers 0x19A20 and 0x1B5F0, the job's two biggest remaining lifted functions (1.9% of the village's
 * busy worker samples together). Each samples four animation tracks a pass: a bitmap of the frames that have a keyframe, the two keyframes
 * round the current frame decoded (0x19A20: 15-bit quaternions, as 0x1A570; 0x1B5F0: fields of the widths a header word gives, as 0x1C510)
 * and blended (a slerp for 0x19A20, a lerp or slerp for 0x1B5F0) into the joints their slots name. The formats are in the comments of the models
 * (trk_ints, the TRK section); 70% of the 0x1B5F0 calls are empty (a count of 0: just the register spill).
 * Registers of the two samplers: the lifted code leaves its temporaries in r2, r3, r14..r17 and r19..r79 (W, the 67 registers either function or
 * anything it calls writes); the models leave them at their value on entry. switch/natives/job218_test/liveproof/ (liveproof.py, run on the lifted
 * module, 8 call sites, whole-module backward liveness, with a selftest and negative controls) shows none of W is read after either function
 * returns before it is written, so the difference cannot be seen; the check run and the host tests compare every other register, r0, r1, r4..r13,
 * r18 and r80..r127, exactly (j218_dead_after). A host build with -DJ218_TEST_POISON fills W with garbage after each native call.
 *
 * What it replaces. The hooks are at the functions' entries (natives-switch.txt). A call the model takes does what
 * the lifted function does: the local store (the destination, the weight bytes, and for 0x16320 the 30 quadwords
 * it spills r80..r109 into below the stack pointer, which the lifted code restores unchanged), and the registers
 * a caller can see (none changes: every function here returns void, and none of the callers reads r2..r79 after a
 * call; 0x5814 is no function: it takes over a loop of the job's skeleton function and leaves every register as the
 * loop would). Anything the model does not cover declines before it writes: a FPCR other than
 * round-toward-zero + flush-to-zero, a pointer that is not quadword (data) or word (weights, flags) aligned or
 * whose range leaves the local store, more than 0x10000 joints, or ranges that overlap other than the destination
 * over exactly array A or array B, or the output weights over exactly A's or B's weights (the lifted code's order
 * of loads and stores gives the same result there; every other overlap, and 0x16320's spill area, would not).
 *
 * Floats. The arithmetic is SPU single precision: truncating, denormals as zero, no infinity (exponent 255 is a
 * number), a zero is always +0. Under FPCR round-toward-zero + FZ the host's NEON operations give those bits for
 * every value below FLT_MAX in magnitude except the sign of a zero. A group runs on one of three forms:
 *   raw    plain NEON operations, no checks and no per-operation flush of -0 (only the results stored per joint
 *          are flushed: nothing else can see the sign of a zero, the helpers that read estimates are fed nonzero
 *          values and the compares read through their own flush). Taken when every float of the group's data
 *          is below 2^56 in magnitude and |t| <= 8: then no operation can reach FLT_MAX (the largest intermediate
 *          is a blend scale of a few million times 2^56) and none sees exponent 255.
 *   spec   the helpers' speculative forms (spu_*_spec: the fast form of each operation and one accumulated
 *          verdict), for a group with larger or exponent-255 values: right when no operation reached FLT_MAX or
 *          took an exponent-255 operand;
 *   exact  the lean forms, per operation exact: the group is redone on them when spec's verdict is no.
 * spec and exact are the lifted code's own helpers called with the lifted code's operands. Two substitutions keep
 * lanes whose result is discarded from forcing a slower form: a joint with both weight bytes zero has its
 * reciprocal taken of 1.0 (its factor is +0 either way: the numerator is +0), and in 0x16320 a joint with
 * |dot| > 0.999 has its angle chain run on 0.5 (the lifted code selects 1-s and s over that chain's result).
 *
 * PS3_NATIVE_J218: 1 (default) on, 0 off (the lifted code), 2 a check run: every call the model takes runs on a
 * copy of the local store, then the lifted function runs on the real one and the two stores are compared whole
 * (and r0, r1, r80..r127 against the model's registers, and r3 for a function that returns a value, k_fn[].ret; the two
 * samplers every register outside their proven-dead set W);
 * the lifted result is what stays (for the samplers, W then takes the model's values, as in mode 1). For the loop 0x5814 (the lifted function cannot be run on its own: it goes on
 * to the rest of the job) the model runs on a copy of the store and of all 128 registers, the loop's lifted
 * statements (loop5814_pass) run on the real context, and the stores and every register are compared. The check
 * run's copy of the store is one buffer a thread, kept for the thread's life (freed when the thread ends).
 * PS3_NATIVE_J218_FN=<hex mask> chooses the functions (bit 0 0x16320, 1 0x17280, 2 0x1C510, 3 0x17780, 4 0x18B80, 5 the loop 0x5814, 6 0x13FC0,
 * 7 0x1A570, 8 0x179C0, 9 0x19A20, 10 0x1B5F0; default 7FF all): a function off its bit runs lifted (an on-device A/B of one model needs no rebuild).
 * PS3_SPU_NATIVE=0 turns every native rewrite off. The stats line (every 16384 calls) counts, per function, the
 * calls the model took and declined, the groups by form and, in the check run, the calls compared and the ones
 * that differ. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "spu_context.h"
#include "spu_helpers.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));
void (*spu_lookup(uint32_t addr, int image_id))(spu_context*);

#ifndef J218_FN_ATTR
#define J218_FN_ATTR                /* (an analysis build compiles the models as functions of their own: -DJ218_FN_ATTR='__attribute__((noinline))') */
#endif
#define J218_IMAGE 218          /* jobmod_ab654d30fd90_efe70 */

/* ---------------------------------------------------------------------------------- quads */
typedef uint32x4_t V;           /* a register: lane i = SPU word i (u128's _u32[i]) */
static inline u128 U_(V v) { u128 r; vst1q_u32(r._u32, v); return r; }
static inline V W_(u128 x) { return vld1q_u32(x._u32); }
#define K_(x) vdupq_n_u32(x)
/* lqd / stqd of the quad at a (16-byte aligned, inside the store): one load and one REV32 */
static inline V LQ(const uint8_t* ls, uint32_t a) { return vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(ls + a))); }
static inline void SQ(uint8_t* ls, uint32_t a, V v) { vst1q_u8(ls + a, vrev32q_u8(vreinterpretq_u8_u32(v))); }
/* r0..r3 are four joints' quadwords; x, y, z, w are word 0..3 of the four, one lane a joint */
static inline void tr4(V r0, V r1, V r2, V r3, V* x, V* y, V* z, V* w)
{
    const V t0 = vtrn1q_u32(r0, r1), t1 = vtrn2q_u32(r0, r1), t2 = vtrn1q_u32(r2, r3), t3 = vtrn2q_u32(r2, r3);
    *x = vreinterpretq_u32_u64(vtrn1q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2)));
    *y = vreinterpretq_u32_u64(vtrn1q_u64(vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3)));
    *z = vreinterpretq_u32_u64(vtrn2q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2)));
    *w = vreinterpretq_u32_u64(vtrn2q_u64(vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3)));
}

/* ---------------------------------------------------------------------------------- the group */
/* constants of the job's code, as words */
#define F_ONE   0x3F800000u
#define F_NEG1  0xBF800000u
#define F_HALF  0x3F000000u
#define F_WGT   0x3F808081u     /* 256/255: a weight byte b is (b / 256) * this */
#define F_K255  0x3F7F0000u     /* 255/256 */
#define F_K512  0x3B000000u     /* 1/512 */
#define F_PARA  0x3F7FBE77u     /* |dot| above this: nearly parallel */
#define F_AC0   0x3FC90FDAu     /* the arccos polynomial c0 - x*(c1 - x*(c2 - x*(x*c3))) */
#define F_AC1   0x3E5BBFCAu
#define F_AC2   0x3DB63A9Eu
#define F_AC3   0x3D4D8392u
#define F_S1    0xBE2AAAABu     /* the sine polynomial 1 + y*(s1 + y*(s3 + y*(s5 + y*s7))), y = angle^2 */
#define F_S3    0x3C088887u
#define F_S5    0xB9500C03u
#define F_S7    0x3638B94Fu
#define RAW_VMAX 0x5B800000u    /* the raw form needs |every input float| < 2^56 ... */
#define RAW_TMAX 0x41000000u    /* ... and |t| <= 8 */

enum { M_RAW = 0, M_SPEC = 1, M_EXACT = 2 };

/* The operations of the group, by form (m is a constant where these are inlined). The empty asm keeps the
 * compiler from doing a constant operation at compile time, where it would round to nearest. */
#if defined(__aarch64__)
#define OPAQUE_(v) __asm__("" : "+w"(v))
#else
#define OPAQUE_(v) __asm__("" : "+x"(v))
#endif
#define FV_(v) vreinterpretq_f32_u32(v)
#define UV_(v) vreinterpretq_u32_f32(v)
#define ALW static inline __attribute__((always_inline))
ALW V fm_(int m, spu_spec_acc* c, V x, V y)
{
    if (m == M_RAW) { float32x4_t f = FV_(x); OPAQUE_(f); return UV_(vmulq_f32(f, FV_(y))); }
    return m == M_SPEC ? W_(spu_fm_spec(U_(x), U_(y), c)) : W_(spu_fm_lean(U_(x), U_(y)));
}
ALW V fs_(int m, spu_spec_acc* c, V x, V y)
{
    if (m == M_RAW) { float32x4_t f = FV_(x); OPAQUE_(f); return UV_(vsubq_f32(f, FV_(y))); }
    return m == M_SPEC ? W_(spu_fs_spec(U_(x), U_(y), c)) : W_(spu_fs_lean(U_(x), U_(y)));
}
ALW V fma_(int m, spu_spec_acc* c, V x, V y, V z)                      /* x*y + z */
{
    if (m == M_RAW) { float32x4_t f = FV_(x); OPAQUE_(f); return UV_(vfmaq_f32(FV_(z), f, FV_(y))); }
    return m == M_SPEC ? W_(spu_fma_spec(U_(x), U_(y), U_(z), c)) : W_(spu_fma_lean(U_(x), U_(y), U_(z)));
}
ALW V fnms_(int m, spu_spec_acc* c, V x, V y, V z)                     /* z - x*y */
{
    if (m == M_RAW) { float32x4_t f = FV_(x); OPAQUE_(f); return UV_(vfmsq_f32(FV_(z), f, FV_(y))); }
    return m == M_SPEC ? W_(spu_fnms_spec(U_(x), U_(y), U_(z), c)) : W_(spu_fnms_lean(U_(x), U_(y), U_(z)));
}
ALW V cflts_(int m, spu_spec_acc* c, V x, int i8)
{
    return m == M_EXACT ? W_(spu_cflts(U_(x), i8)) : W_(spu_cflts_spec(U_(x), i8, c));
}
/* a computed result as the SPU leaves it: a zero is +0 (the raw form's operations leave -0 where a product of
 * zeros of different signs, or a sum of -0s, comes out; the other forms' operations flush every result) */
ALW V flush_(int m, V x) { return m == M_RAW ? vbicq_u32(x, vceqzq_u32(vandq_u32(x, K_(0x7F800000u)))) : x; }
ALW V fcgt_(V x, V y) { return W_(spu_fcgt_lean(U_(x), U_(y))); }
ALW V sel_(V a, V b, V mask) { return vbslq_u32(mask, b, a); }              /* selb: mask ? b : a */
ALW V recip_(V a, V est) { return W_(spu_fi(U_(a), U_(est))); }             /* fi(a, frest/frsqest(a)) */

/* The SPU's reciprocal and reciprocal square root ESTIMATES (frest, frsqest) on four lanes. The helpers of spu_helpers.h do them a lane at a time
 * (a scalar table lookup each); here the exponent is arithmetic on the words and the 23-bit fraction comes from the same tables (32 entries a function
 * of bits 22..18 for frest, 64 entries of bits 23..18 for frsqest), looked up as three byte planes with TBL. Bit for bit equal to spu_frest and
 * spu_frsqest on every input: job218_test/est_test.c runs all 2^32 words through both. */
static const uint8_t k_frest_hi[32] = { 0x7F, 0x7F, 0x70, 0x70, 0x63, 0x63, 0x57, 0x57, 0x4C, 0x4C, 0x43, 0x42, 0x3A, 0x39, 0x32, 0x31, 0x2A, 0x2A, 0x23, 0x23, 0x1D, 0x1D, 0x17, 0x17, 0x12, 0x12, 0x0D, 0x0D, 0x08, 0x08, 0x04, 0x04 };
static const uint8_t k_frest_mid[32] = { 0xFB, 0x87, 0xEF, 0x8B, 0x8B, 0x3A, 0x92, 0x4A, 0xCA, 0x92, 0x0A, 0xD6, 0x2E, 0xFD, 0x15, 0xF1, 0xA9, 0x85, 0xD5, 0xBD, 0x85, 0x85, 0xAD, 0xAD, 0x45, 0x45, 0x39, 0x39, 0x85, 0x85, 0x1D, 0x1D };
static const uint8_t k_frest_lo[32] = { 0xE0, 0xA6, 0x72, 0x40, 0x12, 0xEA, 0xC4, 0xA0, 0x7E, 0x62, 0x44, 0x2A, 0x12, 0xFA, 0xE4, 0xD2, 0xBE, 0xAC, 0x9A, 0x8E, 0x76, 0x76, 0x5A, 0x5A, 0x43, 0x43, 0x2D, 0x2D, 0x1A, 0x1A, 0x07, 0x07 };
static const uint8_t k_frsqest_hi[64] = { 0x35, 0x34, 0x2F, 0x2F, 0x2A, 0x2A, 0x26, 0x26, 0x21, 0x21, 0x1E, 0x1E, 0x1A, 0x1A, 0x16, 0x16, 0x13, 0x13, 0x10, 0x10, 0x0E, 0x0E, 0x0B, 0x0B, 0x08, 0x08, 0x06, 0x06, 0x04, 0x04, 0x02, 0x02, 0x7F, 0x7F, 0x78, 0x78, 0x71, 0x71, 0x6A, 0x6A, 0x64, 0x64, 0x5F, 0x5F, 0x5A, 0x5A, 0x55, 0x55, 0x51, 0x51, 0x4C, 0x4C, 0x48, 0x48, 0x45, 0x45, 0x41, 0x41, 0x3E, 0x3E, 0x3A, 0x3A, 0x37, 0x37 };
static const uint8_t k_frsqest_mid[64] = { 0x01, 0xE9, 0x99, 0x99, 0xA5, 0xA5, 0x19, 0x19, 0xE4, 0xE4, 0x00, 0x00, 0x5C, 0x5C, 0xF8, 0xF8, 0xCC, 0xCC, 0xCC, 0xCC, 0x00, 0x00, 0x58, 0x58, 0xD4, 0xD4, 0x74, 0x74, 0x30, 0x30, 0x0C, 0x0C, 0xFD, 0xD1, 0x59, 0x3D, 0x55, 0x55, 0xE5, 0xE5, 0xF5, 0xF5, 0x71, 0x71, 0x4D, 0x4D, 0x81, 0x81, 0x05, 0x05, 0xC8, 0xC8, 0xD0, 0xD0, 0x10, 0x10, 0x80, 0x80, 0x24, 0x24, 0xF4, 0xF4, 0xE8, 0xE8 };
static const uint8_t k_frsqest_lo[64] = { 0x60, 0x54, 0x3D, 0x3D, 0x23, 0x23, 0x0D, 0x0D, 0xF9, 0xF9, 0xE9, 0xE9, 0xD9, 0xD9, 0xCB, 0xCB, 0xC0, 0xC0, 0xB3, 0xB3, 0xAA, 0xAA, 0xA1, 0xA1, 0x98, 0x98, 0x91, 0x91, 0x89, 0x89, 0x83, 0x83, 0xF4, 0xDE, 0xC8, 0xBA, 0x9C, 0x9C, 0x7C, 0x7C, 0x61, 0x61, 0x49, 0x49, 0x33, 0x33, 0x1F, 0x1F, 0x0F, 0x0F, 0xFE, 0xFE, 0xF0, 0xF0, 0xE4, 0xE4, 0xD7, 0xD7, 0xCC, 0xCC, 0xC3, 0xC3, 0xBA, 0xBA };

ALW V frest_(V x)
{
    const V e = vandq_u32(vshrq_n_u32(x, 23), K_(0xFFu));
    const uint8x16_t ix = vreinterpretq_u8_u32(vandq_u32(vshrq_n_u32(x, 18), K_(0x1Fu)));        /* the index in each lane's low byte, the other bytes name entry 0 */
    const uint8x16x2_t th = { { vld1q_u8(k_frest_hi), vld1q_u8(k_frest_hi + 16) } }, tm = { { vld1q_u8(k_frest_mid), vld1q_u8(k_frest_mid + 16) } },
                       tl = { { vld1q_u8(k_frest_lo), vld1q_u8(k_frest_lo + 16) } };
    const V hi = vandq_u32(vreinterpretq_u32_u8(vqtbl2q_u8(th, ix)), K_(0xFFu)), mid = vandq_u32(vreinterpretq_u32_u8(vqtbl2q_u8(tm, ix)), K_(0xFFu)),
            lo = vandq_u32(vreinterpretq_u32_u8(vqtbl2q_u8(tl, ix)), K_(0xFFu));
    const V frac = vorrq_u32(vorrq_u32(vshlq_n_u32(hi, 16), vshlq_n_u32(mid, 8)), lo);
    /* the result's exponent: 255 for a zero (or denormal) operand, 0 from exponent 253 up, else 253 - e */
    const V rexp = vbslq_u32(vceqzq_u32(e), K_(255u), vbicq_u32(vsubq_u32(K_(253u), e), vcgeq_u32(e, K_(253u))));
    return vorrq_u32(vandq_u32(x, K_(0x80000000u)), vorrq_u32(vshlq_n_u32(rexp, 23), frac));
}
ALW V frsqest_(V x)
{
    const V e = vandq_u32(vshrq_n_u32(x, 23), K_(0xFFu));
    const uint8x16_t ix = vreinterpretq_u8_u32(vandq_u32(vshrq_n_u32(x, 18), K_(0x3Fu)));
    const uint8x16x4_t th = { { vld1q_u8(k_frsqest_hi), vld1q_u8(k_frsqest_hi + 16), vld1q_u8(k_frsqest_hi + 32), vld1q_u8(k_frsqest_hi + 48) } },
                       tm = { { vld1q_u8(k_frsqest_mid), vld1q_u8(k_frsqest_mid + 16), vld1q_u8(k_frsqest_mid + 32), vld1q_u8(k_frsqest_mid + 48) } },
                       tl = { { vld1q_u8(k_frsqest_lo), vld1q_u8(k_frsqest_lo + 16), vld1q_u8(k_frsqest_lo + 32), vld1q_u8(k_frsqest_lo + 48) } };
    const V hi = vandq_u32(vreinterpretq_u32_u8(vqtbl4q_u8(th, ix)), K_(0xFFu)), mid = vandq_u32(vreinterpretq_u32_u8(vqtbl4q_u8(tm, ix)), K_(0xFFu)),
            lo = vandq_u32(vreinterpretq_u32_u8(vqtbl4q_u8(tl, ix)), K_(0xFFu));
    const V frac = vorrq_u32(vorrq_u32(vshlq_n_u32(hi, 16), vshlq_n_u32(mid, 8)), lo);
    const V rexp = vbslq_u32(vceqzq_u32(e), K_(255u), vsubq_u32(K_(190u), vshrq_n_u32(vaddq_u32(e, K_(1u)), 1)));      /* 255 for a zero operand, else 190 - (e + 1) / 2 */
    return vorrq_u32(vshlq_n_u32(rexp, 23), frac);
}

/* sin(angle) polynomial: fma(fma(fma(fma(s7, y, s5), y, s3), y, s1), y, 1) */
ALW V sinp_(int m, spu_spec_acc* c, V y)
{
    V p = fma_(m, c, K_(F_S7), y, K_(F_S5));
    p = fma_(m, c, p, y, K_(F_S3));
    p = fma_(m, c, p, y, K_(F_S1));
    return fma_(m, c, p, y, K_(F_ONE));
}

/* The weights of four joints (lane e = joint e), shared by both functions. wa4 / wb4: the four weight bytes of A
 * and of B as read from the store in address order (byte j in bits 8j..); tt: t in all lanes. Gives the blend
 * factor s of each joint, the masks of the joints whose byte in A / in B is zero, and the four output weight
 * bytes (in address order) in *wo4. */
ALW void weights_(const int m, spu_spec_acc* c, uint32_t wa4, uint32_t wb4, V tt, V* s_, V* za_, V* zb_, uint32_t* wo4)
{
#define FM(x, y)       fm_(m, c, (x), (y))
#define FS(x, y)       fs_(m, c, (x), (y))
#define FMA(x, y, z)   fma_(m, c, (x), (y), (z))
#define FNMS(x, y, z)  fnms_(m, c, (x), (y), (z))
    const V one = K_(F_ONE);
    const V ba = vmovl_u16(vget_low_u16(vmovl_u8(vcreate_u8((uint64_t)wa4))));
    const V bb = vmovl_u16(vget_low_u16(vmovl_u8(vcreate_u8((uint64_t)wb4))));
    *za_ = vceqzq_u32(ba); *zb_ = vceqzq_u32(bb);                             /* byte == 0 */
    const V wa = FM(W_(spu_cuflt(U_(ba), 147)), K_(F_WGT));
    const V wb = FM(W_(spu_cuflt(U_(bb), 147)), K_(F_WGT));
    const V gt = fcgt_(wb, wa);                                               /* wb > wa */
    const V mx = sel_(wa, wb, gt);                                            /* max(wa, wb) */
    /* both weights zero: the factor is +0 whatever the reciprocal is (its numerator is +0), so take 1/1 */
    const V mp = sel_(mx, one, vceqzq_u32(vandq_u32(mx, K_(0x7F800000u))));
    const V e0 = recip_(mp, frest_(mp));
    const V e1 = FMA(FNMS(mp, e0, one), e0, e0);                              /* one Newton step */
    const V num = sel_(FM(tt, wb), FS(FMA(tt, wa, wb), wa), gt);
    const V s = FM(num, e1);                                                  /* the blend factor of each joint */
    *s_ = s;
    {   /* the output weights */
        const V l = FNMS(wa, s, FMA(wb, s, wa));                              /* wa + (wb - wa) * s */
        const V wi = cflts_(m, c, FMA(l, K_(F_K255), K_(F_K512)), 165);       /* * 256, truncated */
        const int32x4_t cl = vmaxq_s32(vminq_s32(vreinterpretq_s32_u32(wi), vdupq_n_s32(255)), vdupq_n_s32(0));
        *wo4 = vget_lane_u32(vreinterpret_u32_u8(vmovn_u16(vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(cl)),
                                                                        vdup_n_u16(0)))), 0);
    }
#undef FM
#undef FS
#undef FMA
#undef FNMS
}

/* Local to one blend call: tt and the FP mode are fixed, so the two packed
 * weight quads completely determine the raw result. Pose data is never reused. */
typedef struct {
    uint64_t key;
    V s, za, zb;
    uint32_t wo4;
    unsigned valid, hits;
} BlendWeights;
static int s_weight_reuse;
static int s_hier_fast;
static int s_blend_fast;
static int s_pose_fast;
static int s_track_fast;
static int s_joint_fast;
static int s_mix_fast;
static int s_fold_fast;
static int s_dense_fast;
enum { MIX_FOLDED = 2 };

/* Within a call, all active joints of binary-weight groups have the
 * same 255/255 factor. Keep the actual SPU result, including rounding. */
typedef struct {
    V factor;
    uint32_t weight;
    unsigned groups;
} BinaryBlend;

ALW int binary_weights(uint32_t a, uint32_t b)
{
    /* Adjacent bits in each byte must all agree. Exclude byte boundaries. */
    return (((a ^ (a << 1)) | (b ^ (b << 1))) & 0xFEFEFEFEu) == 0;
}

ALW V absent_joints(uint32_t weights)
{
    return vceqzq_u32(vmovl_u16(vget_low_u16(vmovl_u8(vcreate_u8((uint64_t)weights)))));
}

/* RZ/FZ is checked at entry. On finite arithmetic results this canonicalizes
 * signed zero and denormals. Never use it on a copied payload. */
ALW V finite_raw_store(V v)
{
    float32x4_t zero = FV_(K_(0));
    OPAQUE_(zero);
    return UV_(vaddq_f32(FV_(v), zero));
}

/* The checked 255/255 case of weights_. RZ gives (255/256)*F_WGT
 * exactly 1. fi(1, frest(1)) = 0x3f7ff800 and its Newton step rounds
 * 1 - 2^-26 down to 0x3f7fffff. Preserve that last multiply, including
 * at t = 1. For |t| <= 8 the error in (1+s)-s is below 2^-19, so the
 * final scaled/biased weight stays within 0.001 of 255.5 before truncation. */
ALW V mix_factor(V tt)
{
    return fm_(M_RAW, NULL, tt, K_(0x3f7fffffu));
}

ALW V binary_factor(BinaryBlend* binary, V tt, int mix)
{
    if (!binary->groups && mix) {
        binary->factor = mix_factor(tt);
        binary->weight = UINT32_MAX;
    } else if (!binary->groups) {
        V unused_a, unused_b;
        /* Conversion updates a speculative accumulator even on raw input. */
        spu_spec_acc acc = SPU_SPEC_INIT();
        weights_(M_RAW, &acc, UINT32_MAX, UINT32_MAX, tt, &binary->factor, &unused_a, &unused_b, &binary->weight);
    }
    ++binary->groups;
    return binary->factor;
}

/* The span guards prohibit partial overlaps with the output. In-place
 * selection is a no-op. A zero in A selects B even if B is also absent. */
ALW void copy_unblended(uint8_t* dst, const uint8_t* a, const uint8_t* b, uint32_t wa)
{
    if (!wa || wa == UINT32_MAX) {
        const uint8_t* src = wa ? a : b;
        if (dst != src) memcpy(dst, src, 192);
        return;
    }
    for (unsigned j = 0; j < 4; j++) {
        const uint8_t* src = (wa & (255u << (8*j))) ? a : b;
        if (dst != src) memcpy(dst + 48*j, src + 48*j, 48);
    }
}

/* One group of four joints of 0x16320. a / b: the group's 12 quadwords of pose A / B (joint e = quads 3e..3e+2).
 * Gives the 12 destination quadwords o and the four output weight bytes in *wo4. */
ALW void blend_group(const int m, spu_spec_acc* c, const V* a, const V* b, uint32_t wa4, uint32_t wb4, V tt, V* o,
                     uint32_t* wo4, BlendWeights* last, BinaryBlend* binary, const int mix)
{
#define FM(x, y)       fm_(m, c, (x), (y))
#define FS(x, y)       fs_(m, c, (x), (y))
#define FMA(x, y, z)   fma_(m, c, (x), (y), (z))
#define FNMS(x, y, z)  fnms_(m, c, (x), (y), (z))
    const V one = K_(F_ONE);
    V s, za, zb;
    const uint64_t key = ((uint64_t)wa4 << 32) | wb4;
    if (m == M_RAW && binary) {
        s = binary_factor(binary, tt, mix);
        za = absent_joints(wa4);
        zb = absent_joints(wb4);
        *wo4 = (wa4 ^ wb4) | (wa4 & wb4 & binary->weight);
    } else if (m == M_RAW && last && last->valid && last->key == key) {
        s = last->s; za = last->za; zb = last->zb; *wo4 = last->wo4;
        last->hits++;
    } else {
        weights_(m, c, wa4, wb4, tt, &s, &za, &zb, wo4);
        if (m == M_RAW && last) {
            last->key = key; last->valid = 1;
            last->s = s; last->za = za; last->zb = zb; last->wo4 = *wo4;
        }
    }
    /* Once weights have been written, a joint with either weight zero copies
     * source B when A is absent, even when both are absent. Keep raw bits. */
    if (m == M_RAW && !binary && vminvq_u32(vorrq_u32(za, zb))) {
        for (unsigned joint = 0; joint < 4; ++joint) {
            const V *src = ((wa4 >> (8u * joint)) & 255u) ? a : b;
            for (unsigned q = 3 * joint; q < 3 * joint + 3; ++q) o[q] = src[q];
        }
        return;
    }
    /* rotations: lane e = joint e */
    V ax, ay, az, aw, bx, by, bz, bw;
    tr4(a[0], a[3], a[6], a[9], &ax, &ay, &az, &aw);
    tr4(b[0], b[3], b[6], b[9], &bx, &by, &bz, &bw);
    const V dot = FMA(aw, bw, FMA(az, bz, FMA(ay, by, FM(ax, bx))));
    /* Only the bounded binary kernel uses this form. Its dot is finite
     * (four products below 2^112), and the ordered comparison keeps -0
     * on the positive arc. Fold the exact +/-1 into the four B factors
     * before broadcasting. RZ/FZ flushes subnormal B in either multiply. */
    const int fold = mix == MIX_FOLDED;
    const V sign = fold ? vandq_u32(vcgtq_f32(FV_(K_(0)), FV_(dot)), K_(0x80000000u)) : K_(0);
    const V sg = fold ? one : sel_(one, K_(F_NEG1), fcgt_(W_(spu_zero()), dot));
    const V x = fold ? veorq_u32(dot, sign) : FM(dot, sg);
    V par = fold ? vcgtq_f32(FV_(x), FV_(K_(F_PARA))) : fcgt_(x, K_(F_PARA));
    /* Disabled lanes select the original bits after interpolation. */
    const int full = fold && (wa4 & wb4) == UINT32_MAX;
    if (m == M_RAW && binary && !full) par = vorrq_u32(par, mix ? absent_joints(wa4 & wb4) : vorrq_u32(za, zb));
    const V om = FS(one, s);
    V ka = om, kb = s;
    /* The original select discards both angle weights for parallel rotations.
     * Speculative arithmetic must still see every intermediate for its bounds. */
    if (m != M_RAW || !vminvq_u32(par)) {
        const V xs = sel_(x, K_(F_HALF), par);                                    /* a parallel joint's angle chain is discarded */
        const V u = FS(one, xs);
        const V rs = recip_(u, frsqest_(u));                           /* 1/sqrt(1 - |dot|) */
        V ac = FM(xs, K_(F_AC3));
        ac = FNMS(xs, ac, K_(F_AC2));
        ac = FNMS(xs, ac, K_(F_AC1));
        ac = FNMS(xs, ac, K_(F_AC0));
        const V th = FM(ac, FNMS(rs, xs, rs));                                    /* the angle between the two */
        const V sth = FM(s, th), omt = FM(om, th);
        const V sn = FM(sinp_(m, c, FM(th, th)), th);                             /* sin(angle) */
        const V rc = recip_(sn, frest_(sn));
        kb = sel_(FM(FM(sinp_(m, c, FM(sth, sth)), sth), rc), s, par);    /* weight of B */
        ka = sel_(FM(FM(sinp_(m, c, FM(omt, omt)), omt), rc), om, par);   /* weight of A */
    }
    /* A binary group may contain absent lanes alongside active ones.
     * Select once per joint, keeping all copied bits. The common factor
     * is already broadcast. Preserve the two-step linear arithmetic. */
    if (mix) {
        if (fold) kb = veorq_u32(kb, sign);
#define MIX_JOINT(E) do {                                                                                  \
            const uint32_t bit = 1u << (8u*(E));                                                         \
            const V* pa = a + 3*(E); const V* pb = b + 3*(E); V* po = o + 3*(E);                         \
            if (!full && !(wa4 & wb4 & bit)) {                                                             \
                const V* src = (wa4 & bit) ? pa : pb;                                                     \
                po[0] = src[0]; po[1] = src[1]; po[2] = src[2];                                          \
            } else {                                                                                        \
                const V ar = FM(pa[0], vdupq_laneq_u32(ka, E));                                           \
                const V br = fold ? pb[0] : FM(pb[0], vdupq_laneq_u32(sg, E));                             \
                po[0] = finite_raw_store(FMA(br, vdupq_laneq_u32(kb, E), ar));                             \
                po[1] = finite_raw_store(FNMS(pa[1], s, FMA(pb[1], s, pa[1])));                           \
                po[2] = finite_raw_store(FNMS(pa[2], s, FMA(pb[2], s, pa[2])));                           \
            }                                                                                               \
        } while (0)
        MIX_JOINT(0); MIX_JOINT(1); MIX_JOINT(2); MIX_JOINT(3);
#undef MIX_JOINT
        return;
    }
    /* joints */
#define JOINT(E)                                                                                                 \
    do {                                                                                                         \
        const V sE = vdupq_laneq_u32(s, E), kbE = vdupq_laneq_u32(kb, E), kaE = vdupq_laneq_u32(ka, E);         \
        const V sgE = vdupq_laneq_u32(sg, E), zaE = vdupq_laneq_u32(za, E), zbE = vdupq_laneq_u32(zb, E);       \
        const V* pa = a + 3 * (E); const V* pb = b + 3 * (E);                                                    \
        const V r0 = flush_(m, FMA(FM(pb[0], sgE), kbE, FM(pa[0], kaE)));                                        \
        const V r1 = flush_(m, FNMS(pa[1], sE, FMA(pb[1], sE, pa[1])));                                          \
        const V r2 = flush_(m, FNMS(pa[2], sE, FMA(pb[2], sE, pa[2])));                                          \
        o[3 * (E)]     = vbslq_u32(zaE, pb[0], vbslq_u32(zbE, pa[0], r0));                                       \
        o[3 * (E) + 1] = vbslq_u32(zaE, pb[1], vbslq_u32(zbE, pa[1], r1));                                       \
        o[3 * (E) + 2] = vbslq_u32(zaE, pb[2], vbslq_u32(zbE, pa[2], r2));                                       \
    } while (0)
    JOINT(0); JOINT(1); JOINT(2); JOINT(3);
#undef JOINT
#undef FM
#undef FS
#undef FMA
#undef FNMS
}

ALW V channel_clamp(V r, uint32_t fl4)
{
    const V one = K_(F_ONE), zero = W_(spu_zero());
    V cl = sel_(r, one, fcgt_(r, one));
    cl = sel_(cl, zero, fcgt_(zero, r));
    const V fl = vmovl_u16(vget_low_u16(vmovl_u8(vcreate_u8((uint64_t)fl4))));
    return sel_(r, cl, vtstq_u32(fl, K_(1)));
}

/* One group of four joints of 0x17280 (one float a joint, lane e = joint e). a / b: the group's quadword of pose A /
 * B; fl: the four flag bytes (0 where there is no flag array). The blend factor, the zero-weight takes and the
 * output weight bytes are the same as 0x16320's; a joint whose flag has bit 0 set has its float clamped to 0..1. */
ALW V chan_group(const int m, spu_spec_acc* c, V a, V b, uint32_t wa4, uint32_t wb4, uint32_t fl4, V tt, uint32_t* wo4)
{
    V s, za, zb;
    weights_(m, c, wa4, wb4, tt, &s, &za, &zb, wo4);
    const V lerp = flush_(m, fnms_(m, c, a, s, fma_(m, c, b, s, a)));         /* a - a*s + b*s */
    const V r = sel_(sel_(lerp, a, zb), b, za);                               /* a zero weight takes the other pose */
    return channel_clamp(r, fl4);
}

/* the raw form's input test: every float of the given quadwords below RAW_VMAX in magnitude (the sign shifted
 * out; one unsigned maximum over all of them) */
ALW int raw_ok(const V* a, const V* b, int n)
{
    V mx = vshlq_n_u32(a[0], 1);
    for (int j = 1; j < n; j++) mx = vmaxq_u32(mx, vshlq_n_u32(a[j], 1));
    for (int j = 0; j < n; j++) mx = vmaxq_u32(mx, vshlq_n_u32(b[j], 1));
    return vmaxvq_u32(mx) < (RAW_VMAX << 1);
}
/* the same over n quadwords of one array */
ALW int raw_okv(const V* a, int n)
{
    V mx = vshlq_n_u32(a[0], 1);
    for (int j = 1; j < n; j++) mx = vmaxq_u32(mx, vshlq_n_u32(a[j], 1));
    return vmaxvq_u32(mx) < (RAW_VMAX << 1);
}

/* ---------------------------------------------------------------------------------- bit streams */
static inline uint32_t be32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
static inline uint32_t be16(const uint8_t* p) { return ((uint32_t)p[0] << 8) | p[1]; }
/* the 32 bits of the stream (big-endian bit order) that start at bit position pos; 8 bytes are read from pos >> 3 */
static inline uint32_t bits32(const uint8_t* ls, uint64_t pos)
{
    uint64_t v; memcpy(&v, ls + (pos >> 3), 8); v = __builtin_bswap64(v);
    return (uint32_t)((v << (pos & 7)) >> 32);
}
/* quadwords of the job's constant pool (local store 0x1E100 up): the shuffle patterns and masks a native's model assumes,
 * as the store holds them (big-endian words). A call checks the quadwords it relies on and declines when the store holds
 * anything else. */
typedef struct { uint32_t a; uint8_t b[16]; } PoolQ;
#define PB_(w) (uint8_t)((w) >> 24), (uint8_t)((w) >> 16), (uint8_t)((w) >> 8), (uint8_t)(w)
#define PQ(addr, w0, w1, w2, w3) { (addr), { PB_(w0), PB_(w1), PB_(w2), PB_(w3) } }
static int pool_ok(const uint8_t* ls, const PoolQ* p, int n)
{
    uint8x16_t d = vdupq_n_u8(0);
    for (int i = 0; i < n; i++) d = vorrq_u8(d, veorq_u8(vld1q_u8(ls + p[i].a), vld1q_u8(p[i].b)));
    return vmaxvq_u8(d) == 0;
}

/* ---------------------------------------------------------------------------------- 0x1C510: 3-of-4 quaternions */
/* What 0x1C510 does. It unpacks a bit-packed array of rotation quaternions that store three components (the fourth,
 * the largest, is rebuilt from them) and writes each to the joint its slot names:
 *     r3 = the stream (a byte address)   r4 = quaternions   r5 = joint array (a joint is 48 bytes, the quaternion its
 *     first quadword)   r6 = the slot array (a halfword each: joint number)   r7 = the header   r8 = flags
 * The header is a word H. Each of the three stored components has three fields: a sign width s (bit 31/21/11 of H,
 * 0 or 1), an exponent width e (4 bits below it) and a mantissa width m (5 bits below that); the component takes
 * s + e + m bits of the stream, one after the other for the three components and then item after item. H & 3 says
 * where the rebuilt component goes in the quaternion (the others take the stored ones in order). The word of the
 * stream at the component's first bit goes through three word rotates (by s, e, m: it is the job's code, rotating
 * where a width crosses the word's end): with e > 0 the component is the float of sign, exponent field
 * E + 128 - 2^(e-1) and mantissa M << (23 - m) (taken as bits); with e = 0 it is the two's complement number of the
 * sign and the mantissa field scaled by the reciprocal of 2^m - 1 (the job's Newton step). The fourth component is
 * sqrt(max(1 - x*x - y*y - z*z, 0)) in the job's estimate-and-refine form, or 1.0 where bit 0 of r8 is clear. The
 * job does four items at a time; the items past r4 in the last group are decoded and stored like the others (their
 * stream bits and slots are whatever follows the arrays).
 * It spills r80..r86 below the stack pointer and restores them, and leaves r0..r79 to the caller. The model runs on the
 * raw form only: the one operation that sees arbitrary bits, the rebuilt component's radicand, has its odd lanes handled
 * in q3_w. It declines a call whose stores would land in anything the job reads (the stream, the slots, the header, its
 * spill area: the job loads the next group before it stores a group) or outside the store. */
typedef struct {
    uint32_t s, e, m, w, smask, emask, mmask, bias, mshift;
    V rcp;                                                 /* e = 0: 1 / (2^m - 1) the way the job computes it */
} Q3C;

/* 1 / (2^m - 1) the way the job computes it (cuflt of the number, a reciprocal estimate, one Newton step), m = 0..31: a table
 * made on first use (the same values whoever makes it) */
static uint32_t s_rcp[32];
static int s_rcp_ready;
static uint32_t q3_rcp(uint32_t m)
{
    if (__builtin_expect(!__atomic_load_n(&s_rcp_ready, __ATOMIC_ACQUIRE), 0)) {
        for (uint32_t i = 0; i < 32; i++) {
            const u128 sc = spu_cuflt(spu_splat_u32(0x7FFFFFFFu >> (31 - i)), 155);
            const u128 est = spu_frest(sc);
            const u128 r0 = spu_fi(sc, est);
            const u128 r1 = spu_fma_lean(spu_fnms_lean(sc, r0, spu_splat_u32(F_ONE)), r0, r0);
            __atomic_store_n(&s_rcp[i], sc._u32[0] ? r1._u32[0] : 0u, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&s_rcp_ready, 1, __ATOMIC_RELEASE);
    }
    return __atomic_load_n(&s_rcp[m], __ATOMIC_RELAXED);
}

static void q3c_init(Q3C* c, uint32_t s, uint32_t e, uint32_t m)
{
    c->s = s; c->e = e; c->m = m; c->w = s + e + m;
    c->smask = s ? 1u : 0u; c->emask = e ? (1u << e) - 1u : 0u; c->mmask = m ? 0xFFFFFFFFu >> (32 - m) : 0u;
    c->bias = 128u - (e ? 1u << (e - 1) : 0u);
    c->mshift = (23u - m) & 63u;                           /* >= 32: the field's bits all shift out */
    c->rcp = e ? K_(0) : K_(q3_rcp(m));
}

ALW V q3_rot(V w, uint32_t n)                              /* each word rotated left by n (0..31) */
{
    return vorrq_u32(vshlq_u32(w, vdupq_n_s32((int32_t)n)), vshlq_u32(w, vdupq_n_s32((int32_t)n - 32)));
}

/* the four items' component (words w: the stream at the component's first bit) */
ALW V q3_comp(const int m, spu_spec_acc* acc, const Q3C* c, V w)
{
    const V w1 = q3_rot(w, c->s);
    const V sg = vandq_u32(w1, K_(c->smask));
    const V w2 = q3_rot(w1, c->e);
    const V w3 = q3_rot(w2, c->m);
    const V mt = vandq_u32(w3, K_(c->mmask));
    if (c->e) {
        const V ex = vshlq_n_u32(vaddq_u32(vandq_u32(w2, K_(c->emask)), K_(c->bias)), 23);
        const V mn = c->mshift < 32 ? vshlq_u32(mt, vdupq_n_s32((int32_t)c->mshift)) : K_(0);
        return vorrq_u32(vorrq_u32(ex, mn), vshlq_n_u32(sg, 31));
    }
    /* e = 0: the signed number (the sign field is the bits above the mantissa's: it extends them) times 1/(2^m - 1) */
    const V ng = vtstq_u32(sg, sg);
    const V si = vorrq_u32(mt, vandq_u32(ng, K_(c->m < 32 ? 0xFFFFFFFFu << c->m : 0u)));
    const V f = UV_(vcvtq_f32_s32(vreinterpretq_s32_u32(si)));
    return flush_(m, fm_(m, acc, f, c->rcp));
}

/* the rebuilt fourth component (flag: bit 0 of r8): sqrt(max(1 - a*a - b*b - c*c, 0)) by the job's estimate and one
 * refinement. A lane whose radicand is zero after the clamp has +0 for its result whatever the estimates give (the last
 * step multiplies by that zero, and a product with a zero is +0): the clamp takes every lane with a component of 2 or
 * more in magnitude (its square, however large, leaves the radicand below zero) and every lane that rounds to zero. In
 * the raw form those lanes go through the estimates as 1.0 (no operation then sees a value it must not) and are
 * cleared at the end; the other lanes' radicand is a normal number no greater than 1 and every operand below is bounded. */
ALW V q3_w(const int m, spu_spec_acc* acc, V a, V b, V cc, uint32_t flag)
{
    const V one = K_(F_ONE), zero = W_(spu_zero());
    if (!flag) return one;
    V t = fnms_(m, acc, a, a, one);
    t = fnms_(m, acc, b, b, t);
    t = fnms_(m, acc, cc, cc, t);
    t = sel_(t, zero, fcgt_(zero, t));                     /* max(t, 0) */
    V zl = K_(0);
    if (m == M_RAW) {
        const V mx = vmaxq_u32(vandq_u32(a, K_(0x7FFFFFFFu)), vmaxq_u32(vandq_u32(b, K_(0x7FFFFFFFu)), vandq_u32(cc, K_(0x7FFFFFFFu))));
        zl = vorrq_u32(vceqzq_u32(vandq_u32(t, K_(0x7F800000u))), vcgeq_u32(mx, K_(0x40000000u)));
        t = sel_(t, one, zl);
    }
    const V r = recip_(t, frsqest_(t));
    const V p = fm_(m, acc, t, r), h = fm_(m, acc, r, K_(F_HALF));
    const V g = fma_(m, acc, h, fnms_(m, acc, p, r, one), r);
    return vbicq_u32(fm_(m, acc, g, t), zl);
}

/* the pool quadwords of 0x1C510 */
static const PoolQ k_pool_q3[] = {
    PQ(0x1E150u, 0x0C0D0E0Fu, 0x1C1D1E1Fu, 0x08090A0Bu, 0x18191A1Bu), PQ(0x1E160u, 0x0C0D0E0Fu, 0x0C0D0E0Fu, 0x0C0D0E0Fu, 0x0C0D0E0Fu),
    PQ(0x1E170u, 0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu), PQ(0x1E180u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u, 0x14151617u),
    PQ(0x1E1A0u, 0x04050607u, 0x14151617u, 0x00010203u, 0x10111213u), PQ(0x1E1D0u, 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u),
    PQ(0x1E1E0u, 0x00010203u, 0x04050607u, 0x18191A1Bu, 0x1C1D1E1Fu), PQ(0x1E200u, 0x00010203u, 0x00010203u, 0x00010203u, 0x00010203u),
    PQ(0x1E340u, 0xE0000000u, 0xE0000000u, 0xE0000000u, 0xE0000000u), PQ(0x1E3A0u, 0x80800001u, 0x80800203u, 0x80800405u, 0x80800607u),
    PQ(0x1E4A0u, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu), PQ(0x1E4C0u, 0x00010203u, 0x10111213u, 0x80808080u, 0x80808080u),
    PQ(0x1E4E0u, 0x80808080u, 0x80808080u, 0x00010203u, 0x10111213u),
};

/* ---------------------------------------------------------------------------------- 0x17780: joint matrices */
/* What 0x17780 does. r3 = destination, r4 = source, r5 = joints. For each joint (a group is four: 192 bytes, three
 * quadwords a joint) it turns a rotation quaternion (quadword 0: x y z w), a translation (quadword 1) and a scale
 * (quadword 2: sx sy sz) into the joint's 3x4 matrix: three quadwords, the rows (R * S | t) with the rotation's
 * entries (0.5 - y*y - z*z) * (2 sx) and so on in the job's order of operations. Registers: none a caller can see.
 * The job's code is a software pipeline: it loads the next group before it stores a group, so a destination that
 * overlaps the source other than exactly (an in-place run) is declined. */
ALW void xform_group(const int m, spu_spec_acc* c, const V* a, V* o)
{
#define FM(x, y)       fm_(m, c, (x), (y))
#define FMA(x, y, z)   fma_(m, c, (x), (y), (z))
#define FNMS(x, y, z)  fnms_(m, c, (x), (y), (z))
    const V half = K_(F_HALF), two = K_(0x40000000u);
    V x, y, z, w, tx, ty, tz, tq, sx, sy, sz, sq;
    tr4(a[0], a[3], a[6], a[9], &x, &y, &z, &w);
    tr4(a[1], a[4], a[7], a[10], &tx, &ty, &tz, &tq);
    tr4(a[2], a[5], a[8], a[11], &sx, &sy, &sz, &sq);
    const V x2 = FNMS(x, x, half), xz = FM(x, z), y2 = FNMS(y, y, half), yz = FM(y, z);
    const V s2x = FM(sx, two), s2z = FM(sz, two), s2y = FM(sy, two);
    const V xy = FM(x, y);
    const V c22 = FNMS(y, y, x2), a20 = FNMS(w, y, xz), a12 = FNMS(w, x, yz), a02 = FMA(w, y, xz), a21 = FMA(w, x, yz);
    const V c00 = FNMS(z, z, y2), a01 = FNMS(w, z, xy);
    const V m22 = FM(c22, s2z), m20 = FM(a20, s2x), m02 = FM(a02, s2z);
    const V a10 = FMA(w, z, xy), c11 = FNMS(z, z, x2);
    const V m21 = FM(a21, s2y), m01 = FM(a01, s2y), m00 = FM(c00, s2x), m12 = FM(a12, s2z), m10 = FM(a10, s2x), m11 = FM(c11, s2y);
    V r[12];     /* row 0..2 of the four joints: (m r0, m r1, m r2, t r) as the lanes of a column each */
    tr4(flush_(m, m00), flush_(m, m01), flush_(m, m02), tx, &r[0], &r[3], &r[6], &r[9]);
    tr4(flush_(m, m10), flush_(m, m11), flush_(m, m12), ty, &r[1], &r[4], &r[7], &r[10]);
    tr4(flush_(m, m20), flush_(m, m21), flush_(m, m22), tz, &r[2], &r[5], &r[8], &r[11]);
    for (int i = 0; i < 12; i++) o[i] = r[i];
#undef FM
#undef FMA
#undef FNMS
}

/* ---------------------------------------------------------------------------------- 0x18B80: matrix products */
/* What 0x18B80 does. r3 = destination, r4 = matrices A, r5 = matrices B, r6 = count. A matrix is a 3x4 (three
 * quadwords, rows) and the job takes C[i] = A[i] * B[i] as affine transforms: row r of C is
 * A[r].x * B[0] + A[r].y * B[1] + A[r].z * B[2] + (0, 0, 0, A[r].w), the products added in that order (a
 * multiply, two multiply-adds, then the constant row (0 0 0 1) times A[r] added). The code loads the next
 * element's data before it stores an element: a destination that overlaps A or B other than exactly is declined. */
ALW void matmul_elem(const int m, spu_spec_acc* c, const V* a, const V* b, V k, V* o)
{
    for (int r = 0; r < 3; r++) {
        V t = fm_(m, c, b[0], vdupq_laneq_u32(a[r], 0));
        t = fma_(m, c, b[1], vdupq_laneq_u32(a[r], 1), t);
        t = fma_(m, c, b[2], vdupq_laneq_u32(a[r], 2), t);
        o[r] = flush_(m, fma_(m, c, k, a[r], t));
    }
}

static const PoolQ k_pool_x[] = {
    PQ(0x1E150u, 0x0C0D0E0Fu, 0x1C1D1E1Fu, 0x08090A0Bu, 0x18191A1Bu), PQ(0x1E170u, 0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu),
    PQ(0x1E180u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u, 0x14151617u), PQ(0x1E1A0u, 0x04050607u, 0x14151617u, 0x00010203u, 0x10111213u),
    PQ(0x1E1D0u, 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u),
};
static const PoolQ k_pool_mm[] = {
    PQ(0x1E190u, 0x08090A0Bu, 0x08090A0Bu, 0x08090A0Bu, 0x08090A0Bu), PQ(0x1E1B0u, 0x04050607u, 0x04050607u, 0x04050607u, 0x04050607u),
    PQ(0x1E200u, 0x00010203u, 0x00010203u, 0x00010203u, 0x00010203u), PQ(0x1E250u, 0x00000000u, 0x00000000u, 0x00000000u, 0x3F800000u),
};

/* ---------------------------------------------------------------------------------- 0x5814: the root transform loop */
/* What the loop at 0x5814 does. It is a loop inside the job's skeleton function (a "function" of its own in the lift:
 * the hook is at its entry and the job goes on at 0x5928 after it, natives-switch.txt). The joint matrices that 0x17780
 * made (r18 = the first, r25 = the end, three quadwords = rows a joint) are each multiplied by a 4x4 matrix whose
 * columns are r22, r21, r24, r23 (the matrix's fourth row is r86): with the rows R0 R1 R2 R3 = (R0, R1, R2, r86)
 * and column k of the element c_k = (R0[k], R1[k], R2[k], r86[k]), each result column is
 *     r22 * c_k.x + r21 * c_k.y + r24 * c_k.z + r23 * c_k.w   (a multiply, then three multiply-adds),
 * and the first three rows of the result take the element's place. r17, r19, r20 are the job's shuffle patterns (it
 * keeps them in registers; the model declines when they are not the ones it assumes). The loop does a pass first and
 * goes on while r25 > r18 (word 0, unsigned) after the pass's r18 += 48.
 * The registers: every pass leaves the same temporaries, so the model does the passes but the last natively and the
 * last one as the job's code has it (loop5814_pass, a transcription of the lifted statements): the registers and the
 * stores then are the loop's, exactly. */
static inline u128 ls_rd(const uint8_t* ls, uint32_t a) { return U_(LQ(ls, a & (SPU_LS_MASK & ~0xFu))); }
static inline void ls_wr(uint8_t* ls, uint32_t a, u128 v) { SQ(ls, a & (SPU_LS_MASK & ~0xFu), W_(v)); }

/* one pass of the lifted loop (its non-speculative statements), over the registers g and the store ls */
static void loop5814_pass(u128* g, uint8_t* ls)
{
    g[70] = ls_rd(ls, g[18]._u32[0] + 0x0);
    g[84] = ls_rd(ls, g[18]._u32[0] + 0x10);
    g[71] = ls_rd(ls, g[18]._u32[0] + 0x20);
    g[69] = spu_shufb(g[84], g[86], g[20]);
    g[5] = spu_shufb(g[70], g[71], g[20]);
    g[67] = spu_shufb(g[70], g[71], g[19]);
    g[68] = spu_shufb(g[84], g[86], g[19]);
    g[36] = spu_shufb(g[5], g[69], g[20]);
    g[39] = spu_shufb(g[5], g[69], g[19]);
    g[42] = spu_shufb(g[67], g[68], g[20]);
    g[44] = spu_shufb(g[67], g[68], g[19]);
    g[64] = spu_shufb(g[36], g[36], g[17]);
    g[63] = spu_shufb(g[39], g[39], g[17]);
    g[62] = spu_shufb(g[42], g[42], g[17]);
    g[61] = spu_shufb(g[44], g[44], g[17]);
    g[57] = spu_fm_lean(g[22], g[64]);
    g[60] = spu_rotqbyi(g[36], 4);
    g[51] = spu_fm_lean(g[22], g[63]);
    g[59] = spu_rotqbyi(g[44], 4);
    g[53] = spu_fm_lean(g[22], g[62]);
    g[58] = spu_rotqbyi(g[42], 4);
    g[55] = spu_fm_lean(g[22], g[61]);
    g[81] = spu_rotqbyi(g[39], 4);
    g[56] = spu_shufb(g[60], g[60], g[17]);
    g[54] = spu_shufb(g[59], g[59], g[17]);
    g[52] = spu_shufb(g[58], g[58], g[17]);
    g[50] = spu_shufb(g[81], g[81], g[17]);
    g[38] = spu_fma_lean(g[21], g[56], g[57]);
    g[49] = spu_rotqbyi(g[44], 8);
    g[46] = spu_fma_lean(g[21], g[54], g[55]);
    g[48] = spu_rotqbyi(g[42], 8);
    g[43] = spu_fma_lean(g[21], g[52], g[53]);
    g[47] = spu_rotqbyi(g[39], 8);
    g[41] = spu_fma_lean(g[21], g[50], g[51]);
    g[6] = spu_rotqbyi(g[36], 8);
    g[45] = spu_shufb(g[49], g[49], g[17]);
    g[14] = spu_shufb(g[48], g[48], g[17]);
    g[40] = spu_shufb(g[47], g[47], g[17]);
    g[37] = spu_shufb(g[6], g[6], g[17]);
    g[32] = spu_fma_lean(g[24], g[45], g[46]);
    g[35] = spu_rotqbyi(g[44], 12);
    g[15] = spu_fma_lean(g[24], g[14], g[43]);
    g[34] = spu_rotqbyi(g[42], 12);
    g[31] = spu_fma_lean(g[24], g[40], g[41]);
    g[33] = spu_rotqbyi(g[39], 12);
    g[29] = spu_fma_lean(g[24], g[37], g[38]);
    g[82] = spu_rotqbyi(g[36], 12);
    g[3] = spu_shufb(g[35], g[35], g[17]);
    g[10] = spu_shufb(g[34], g[34], g[17]);
    g[30] = spu_shufb(g[33], g[33], g[17]);
    g[28] = spu_shufb(g[82], g[82], g[17]);
    g[26] = spu_fma_lean(g[23], g[3], g[32]);
    g[13] = spu_fma_lean(g[23], g[10], g[15]);
    g[27] = spu_fma_lean(g[23], g[30], g[31]);
    g[7] = spu_fma_lean(g[23], g[28], g[29]);
    g[2] = spu_shufb(g[26], g[27], g[19]);
    g[4] = spu_shufb(g[13], g[7], g[19]);
    g[9] = spu_shufb(g[26], g[27], g[20]);
    g[11] = spu_shufb(g[13], g[7], g[20]);
    g[12] = spu_shufb(g[2], g[4], g[20]);
    g[79] = spu_shufb(g[2], g[4], g[19]);
    g[8] = spu_shufb(g[9], g[11], g[19]);
    ls_wr(ls, g[18]._u32[0] + 0x10, g[12]);
    ls_wr(ls, g[18]._u32[0] + 0x0, g[79]);
    ls_wr(ls, g[18]._u32[0] + 0x20, g[8]);
    g[18] = spu_ai(g[18], 48);
    g[78] = spu_clgt(g[25], g[18]);
}

ALW void loop_elem(const int m, spu_spec_acc* c, const V* r, V m22, V m21, V m24, V m23, V* o)
{
    V col[4];
#define COL(K)                                                                        \
    do {                                                                              \
        V a = fm_(m, c, m22, vdupq_laneq_u32(r[0], K));                               \
        a = fma_(m, c, m21, vdupq_laneq_u32(r[1], K), a);                             \
        a = fma_(m, c, m24, vdupq_laneq_u32(r[2], K), a);                             \
        col[K] = fma_(m, c, m23, vdupq_laneq_u32(r[3], K), a);                        \
    } while (0)
    COL(0); COL(1); COL(2); COL(3);
#undef COL
    V o0, o1, o2, o3;
    tr4(col[0], col[1], col[2], col[3], &o0, &o1, &o2, &o3);
    o[0] = flush_(m, o0); o[1] = flush_(m, o1); o[2] = flush_(m, o2);
}

/* Each output row is independent. For bounded finite operands, moving the
 * broadcast scalar to the other side of a product is exact. Keep every
 * multiply and fused addition in order, even for an unusual fourth row. */
ALW void root_rows(const V* r, V r3, V m22, V m21, V m24, V m23, V* o)
{
#define ROOT_ROW(i) do {                                                              \
    V t = fm_(M_RAW, NULL, r[0], vdupq_laneq_u32(m22, i));                           \
    t = fma_(M_RAW, NULL, r[1], vdupq_laneq_u32(m21, i), t);                        \
    t = fma_(M_RAW, NULL, r[2], vdupq_laneq_u32(m24, i), t);                        \
    o[i] = flush_(M_RAW, fma_(M_RAW, NULL, r3, vdupq_laneq_u32(m23, i), t));        \
} while (0)
    ROOT_ROW(0); ROOT_ROW(1); ROOT_ROW(2);
#undef ROOT_ROW
}

/* Keep the checked loops separate from the speculative and exact helpers.
 * The existing range and alias guards permit a pair of matrices to be read
 * before either is stored. Resume the old loop at the first unsafe pair. */
static __attribute__((noinline)) uint32_t root_pairs(uint8_t* ls, uint32_t count,
        V r3, V m22, V m21, V m24, V m23)
{
    uint32_t i = 0;
    for (; i + 1 < count; i += 2, ls += 96) {
        V r[6], o[6];
        for (int j = 0; j < 6; j++) r[j] = LQ(ls, 16u * j);
        if (!raw_okv(r, 6)) break;
        root_rows(r, r3, m22, m21, m24, m23, o);
        root_rows(r+3, r3, m22, m21, m24, m23, o+3);
        for (int j = 0; j < 6; j++) SQ(ls, 16u * j, o[j]);
    }
    return i;
}

static __attribute__((noinline)) uint32_t product_pairs(uint8_t* dst, const uint8_t* pa,
        const uint8_t* pb, uint32_t count, V k)
{
    uint32_t i = 0;
    for (; i + 1 < count; i += 2, pa += 96, pb += 96, dst += 96) {
        V a[6], b[6], o[6];
        for (int j = 0; j < 6; j++) { a[j] = LQ(pa, 16u*j); b[j] = LQ(pb, 16u*j); }
        if (!raw_ok(a, b, 6)) break;
        matmul_elem(M_RAW, NULL, a, b, k, o);
        matmul_elem(M_RAW, NULL, a+3, b+3, k, o+3);
        for (int j = 0; j < 6; j++) SQ(dst, 16u * j, o[j]);
    }
    return i;
}

static const uint32_t k_loop_pat[3][4] = {      /* r17, r19, r20 as the job holds them (checked against the registers) */
    { 0x00010203u, 0x00010203u, 0x00010203u, 0x00010203u }, { 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u },
    { 0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu },
};

/* ---------------------------------------------------------------------------------- the calls */
enum { DECL_NONE = 0, DECL_ARGS, DECL_OVERLAP, DECL_FPCR, DECL_SHORT, DECL_N };   /* short: a loop of one pass */
enum { FN_BLEND = 0, FN_CHAN, FN_Q3, FN_XFORM, FN_MATMUL, FN_LOOP, FN_COPY, FN_Q15, FN_HIER, FN_T15, FN_TRKG, FN_N };
typedef struct {
    unsigned long long calls, native, declined[DECL_N], groups, spec, exact, cmp, bad, regbad, map, reuse;
    unsigned long long inverse_misses, direct, binary, pose, track, discarded;
    unsigned long long joint, near_root, near_scale, mix, fold, dense;
} Stat;                                                    /* groups: all; on the spec form; redone exact */
/* The statistics are kept a thread (no atomic read-modify-write per call: the workers run these natives thousands of times a frame and one shared counter line
 * would bounce between their cores); the blocks of all threads are summed when the stats line is made. */
typedef struct StatBlk { Stat st[FN_N]; unsigned long long calls; struct StatBlk* next; } StatBlk;
static StatBlk* s_blks;                                    /* every thread's block (pushed once, never freed) */
static _Thread_local StatBlk* t_blk;
static StatBlk s_blk_fallback;                             /* when no block can be had: shared and racy, only counts are wrong */
static StatBlk* blk_get(void)
{
    StatBlk* b = t_blk;
    if (__builtin_expect(!b, 0)) {
        b = (StatBlk*)calloc(1, sizeof *b);
        if (!b) b = &s_blk_fallback;
        else {
            StatBlk* h = __atomic_load_n(&s_blks, __ATOMIC_RELAXED);
            do { b->next = h; } while (!__atomic_compare_exchange_n(&s_blks, &h, b, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
        }
        t_blk = b;
    }
    return b;
}
#define s_st (blk_get()->st)
static Stat stat_total(int f)                              /* the sum over the threads of function f's counters */
{
    Stat t;
    memset(&t, 0, sizeof t);
    for (const StatBlk* b = __atomic_load_n(&s_blks, __ATOMIC_ACQUIRE); b; b = b->next) {
        const Stat* s = &b->st[f];
        t.calls += s->calls; t.native += s->native; t.groups += s->groups; t.spec += s->spec; t.exact += s->exact; t.cmp += s->cmp; t.bad += s->bad;
        t.regbad += s->regbad; t.map += s->map; t.reuse += s->reuse;
        t.inverse_misses += s->inverse_misses;
        t.direct += s->direct; t.binary += s->binary;
        t.pose += s->pose;
        t.track += s->track; t.discarded += s->discarded;
        t.joint += s->joint; t.near_root += s->near_root; t.near_scale += s->near_scale;
        t.mix += s->mix;
        t.fold += s->fold;
        t.dense += s->dense;
        for (int d = 0; d < DECL_N; d++) t.declined[d] += s->declined[d];
    }
    return t;
}
static unsigned long long stat_calls(void)
{
    unsigned long long n = 0;
    for (const StatBlk* b = __atomic_load_n(&s_blks, __ATOMIC_ACQUIRE); b; b = b->next) n += b->calls;
    return n;
}
/* ret: returns a value in r3. xr: registers r2..r79 of the volatile set that a caller can still read after the call (the
 * static liveness over every call site of the job found none for the others) and that the native therefore sets as the
 * lifted function does: the check run compares them (copy: r13..r16, the shift count and the copies of its arguments). */
static const struct { const char* name; uint32_t addr; int ret; uint8_t xr[4]; } k_fn[FN_N] = {
    { "blend", 0x16320u, 0, {0} }, { "channel", 0x17280u, 0, {0} }, { "quat3", 0x1C510u, 0, {0} }, { "xform", 0x17780u, 0, {0} },
    { "matmul", 0x18B80u, 0, {0} }, { "xloop", 0x5814u, 0, {0} }, { "copy", 0x13FC0u, 0, { 13, 14, 15, 16 } },
    { "quat15", 0x1A570u, 0, {0} }, { "hier", 0x179C0u, 0, {0} }, { "track15", 0x19A20u, 0, {0} }, { "trackg", 0x1B5F0u, 0, {0} } };

#define OVL(l1, h1, l2, h2) ((l1) < (h2) && (l2) < (h1))
#define ADD(f, n) do { if (n) (f) += (n); } while (0)       /* the counters are the calling thread's own (s_st) */

/* the weights and flags of group k: the four bytes at p + 4k, or 255 each (flags: 0) where the array is absent */
static inline uint32_t grp4(const uint8_t* ls, uint32_t p, uint32_t k, uint32_t absent)
{
    uint32_t w = absent;
    if (p) memcpy(&w, ls + p + 4u * k, 4);
    return w;
}

/* Keep the frequent bounded binary path out of the speculative kernel.
 * The outer checks allow in-place output. Load every input before stores. */
ALW int mix_pose_kernel(uint8_t* dst, const uint8_t* pa, const uint8_t* pb,
        uint32_t wa, uint32_t wb, V tt, uint8_t* wo, BinaryBlend* binary, const int mix)
{
    V a[12], b[12], o[12];
    V mx = K_(0);
    for (unsigned j = 0; j < 12; ++j) {
        a[j] = LQ(pa, j*16u);
        b[j] = LQ(pb, j*16u);
        mx = vmaxq_u32(mx, vmaxq_u32(vshlq_n_u32(a[j], 1), vshlq_n_u32(b[j], 1)));
    }
    if (vmaxvq_u32(mx) >= (RAW_VMAX << 1)) return 0;
    uint32_t weight;
    blend_group(M_RAW, NULL, a, b, wa, wb, tt, o, &weight, NULL, binary, mix);
    for (unsigned j = 0; j < 12; ++j) SQ(dst, j*16u, o[j]);
    memcpy(wo, &weight, 4);
    return 1;
}

static __attribute__((noinline)) int mix_pose(uint8_t* dst, const uint8_t* pa, const uint8_t* pb,
        uint32_t wa, uint32_t wb, V tt, uint8_t* wo, BinaryBlend* binary, int fold)
{
    if (fold) return mix_pose_kernel(dst, pa, pb, wa, wb, tt, wo, binary, MIX_FOLDED);
    return mix_pose_kernel(dst, pa, pb, wa, wb, tt, wo, binary, 1);
}

/* With both weights full for every joint, the bounded kernel can omit
 * the absent-joint masks and all per-joint copy tests. The same range
 * checks and load-before-store rule cover in-place blends. */
static __attribute__((noinline)) int mix_dense_pose(uint8_t* dst, const uint8_t* pa, const uint8_t* pb,
        V tt, uint8_t* wo, BinaryBlend* binary)
{
    return mix_pose_kernel(dst, pa, pb, UINT32_MAX, UINT32_MAX, tt, wo, binary, MIX_FOLDED);
}

/* 0x16320 on (gpr, ls): 1 = done, 0 = declined (*why) and nothing written */
static J218_FN_ATTR int j218_blend(const u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t sp = gpr[1]._u32[0], dst = gpr[3]._u32[0], wo = gpr[4]._u32[0], pa = gpr[5]._u32[0],
                   wa = gpr[6]._u32[0], pb = gpr[7]._u32[0], wb = gpr[8]._u32[0], n = gpr[10]._u32[0];
    uint32_t groups = 0;
    if (n) {
        if (n > 0x10000u) { *why = DECL_ARGS; return 0; }
        groups = (n + 3) >> 2;
        const uint64_t span = 192ull * groups, ws = 4ull * groups, lim = SPU_LS_SIZE;
        if ((dst | pa | pb) & 15u || (wo | wa | wb) & 3u || sp < 0x1E0u || sp > lim ||
            dst + span > lim || pa + span > lim || pb + span > lim || wo + ws > lim || (wa && wa + ws > lim) ||
            (wb && wb + ws > lim)) { *why = DECL_ARGS; return 0; }
        const uint64_t dh = dst + span, ah = pa + span, bh = pb + span, oh = wo + ws, sl = sp - 0x1E0u;
        const uint64_t aeh = wa + ws, beh = wb + ws;
        /* data: the destination may sit exactly on a pose; the output weights exactly on a pose's weights */
        if ((dst != pa && OVL(dst, dh, pa, ah)) || (dst != pb && OVL(dst, dh, pb, bh)) ||
            OVL(dst, dh, wo, oh) || (wa && OVL(dst, dh, wa, aeh)) || (wb && OVL(dst, dh, wb, beh)) ||
            OVL(wo, oh, pa, ah) || OVL(wo, oh, pb, bh) ||
            (wa && wo != wa && OVL(wo, oh, wa, aeh)) || (wb && wo != wb && OVL(wo, oh, wb, beh)) ||
            OVL(sl, (uint64_t)sp, dst, dh) || OVL(sl, (uint64_t)sp, pa, ah) || OVL(sl, (uint64_t)sp, pb, bh) ||
            OVL(sl, (uint64_t)sp, wo, oh) || (wa && OVL(sl, (uint64_t)sp, wa, aeh)) ||
            (wb && OVL(sl, (uint64_t)sp, wb, beh))) { *why = DECL_OVERLAP; return 0; }
    }
    /* the spills of r80..r109 (the lifted code writes them first and restores them at the end) */
    for (int i = 0; i < 30; i++) SQ(ls, (sp - 0x10u * (uint32_t)(i + 1)) & (SPU_LS_MASK & ~0xFu), W_(gpr[80 + i]));
    if (!n) return 1;
    const uint32_t tw = gpr[9]._u32[0];
    const V tt = K_(tw);
    const int traw = (tw & 0x7FFFFFFFu) <= RAW_TMAX;       /* the raw form's bound on t */
    unsigned nspec = 0, nexact = 0;
    BlendWeights saved = {0};
    BlendWeights* last = __atomic_load_n(&s_weight_reuse, __ATOMIC_RELAXED) ? &saved : NULL;
    BinaryBlend binary = {0};
    unsigned direct = 0;
    const int fast = traw && __atomic_load_n(&s_blend_fast, __ATOMIC_RELAXED);
    const int mix = fast && __atomic_load_n(&s_mix_fast, __ATOMIC_RELAXED);
    const int fold = mix && __atomic_load_n(&s_fold_fast, __ATOMIC_RELAXED);
    const int dense = fold && __atomic_load_n(&s_dense_fast, __ATOMIC_RELAXED);
    unsigned dense_groups = 0;
    for (uint32_t k = 0; k < groups; k++) {
        const uint32_t ba = grp4(ls, wa, k, 0xFFFFFFFFu), bb = grp4(ls, wb, k, 0xFFFFFFFFu);
        const int full = dense && (ba & bb) == UINT32_MAX;
        if (full && mix_dense_pose(ls + dst + 192u*k, ls + pa + 192u*k, ls + pb + 192u*k,
                                   tt, ls + wo + 4u*k, &binary)) {
            ++dense_groups;
            continue;
        }
        const int use_binary = fast && binary_weights(ba, bb);
        if (use_binary && !(ba & bb)) {
            /* With bounded t, 255/0 gives s=0 and 0/255 gives the fixed
             * reciprocal refinement of weight 255. After rounding the
             * weight bytes are 255 in either case, 0 for 0/0. No pose
             * arithmetic survives the select, even for exceptional bits. */
            const uint32_t weight = ba | bb;
            copy_unblended(ls + dst + 192u*k, ls + pa + 192u*k, ls + pb + 192u*k, ba);
            memcpy(ls + wo + 4u*k, &weight, 4);
            ++direct;
            continue;
        }
        if (mix && use_binary && !full && mix_pose(ls + dst + 192u*k, ls + pa + 192u*k, ls + pb + 192u*k,
                                         ba, bb, tt, ls + wo + 4u*k, &binary, fold)) continue;
        V a[12], b[12], o[12];
        for (int j = 0; j < 12; j++) { a[j] = LQ(ls, pa + 192u * k + 16u * (uint32_t)j); b[j] = LQ(ls, pb + 192u * k + 16u * (uint32_t)j); }
        uint32_t wo4;
        spu_spec_acc acc = SPU_SPEC_INIT();
        if (traw && raw_ok(a, b, 12)) blend_group(M_RAW, &acc, a, b, ba, bb, tt, o, &wo4, last, use_binary ? &binary : NULL, 0);
        else {
            nspec++;
            blend_group(M_SPEC, &acc, a, b, ba, bb, tt, o, &wo4, NULL, NULL, 0);
            if (__builtin_expect(!SPU_SPEC_OK(acc), 0)) { blend_group(M_EXACT, &acc, a, b, ba, bb, tt, o, &wo4, NULL, NULL, 0); nexact++; }
        }
        for (int j = 0; j < 12; j++) SQ(ls, dst + 192u * k + 16u * (uint32_t)j, o[j]);
        memcpy(ls + wo + 4u * k, &wo4, 4);
    }
    ADD(s_st[FN_BLEND].groups, groups); ADD(s_st[FN_BLEND].spec, nspec); ADD(s_st[FN_BLEND].exact, nexact);
    ADD(s_st[FN_BLEND].reuse, saved.hits);
    ADD(s_st[FN_BLEND].direct, direct); ADD(s_st[FN_BLEND].binary, binary.groups);
    if (mix) ADD(s_st[FN_BLEND].mix, binary.groups);
    if (fold) ADD(s_st[FN_BLEND].fold, binary.groups);
    ADD(s_st[FN_BLEND].dense, dense_groups);
    return 1;
}

/* 0x17280 on (gpr, ls): the same, over one float a joint. r3 = destination, r4 = output weight bytes, r5 / r7 = the
 * two arrays, r6 / r8 = their weight bytes, r9 = flag bytes (null = none), r10 = t, r11 = joints. It spills nothing
 * and changes no register a caller keeps. */
static J218_FN_ATTR int j218_chan(const u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t dst = gpr[3]._u32[0], wo = gpr[4]._u32[0], pa = gpr[5]._u32[0], wa = gpr[6]._u32[0],
                   pb = gpr[7]._u32[0], wb = gpr[8]._u32[0], fl = gpr[9]._u32[0], n = gpr[11]._u32[0];
    if (!n) return 1;
    if (n > 0x10000u) { *why = DECL_ARGS; return 0; }
    const uint32_t groups = (n + 3) >> 2;
    const uint64_t span = 16ull * groups, ws = 4ull * groups, lim = SPU_LS_SIZE;
    if ((dst | pa | pb) & 15u || (wo | wa | wb | fl) & 3u || dst + span > lim || pa + span > lim || pb + span > lim ||
        wo + ws > lim || (wa && wa + ws > lim) || (wb && wb + ws > lim) || (fl && fl + ws > lim)) { *why = DECL_ARGS; return 0; }
    const uint64_t dh = dst + span, ah = pa + span, bh = pb + span, oh = wo + ws, aeh = wa + ws, beh = wb + ws, feh = fl + ws;
    if ((dst != pa && OVL(dst, dh, pa, ah)) || (dst != pb && OVL(dst, dh, pb, bh)) ||
        OVL(dst, dh, wo, oh) || (wa && OVL(dst, dh, wa, aeh)) || (wb && OVL(dst, dh, wb, beh)) || (fl && OVL(dst, dh, fl, feh)) ||
        OVL(wo, oh, pa, ah) || OVL(wo, oh, pb, bh) || (fl && OVL(wo, oh, fl, feh)) ||
        (wa && wo != wa && OVL(wo, oh, wa, aeh)) || (wb && wo != wb && OVL(wo, oh, wb, beh))) { *why = DECL_OVERLAP; return 0; }
    const uint32_t tw = gpr[10]._u32[0];
    const V tt = K_(tw);
    const int traw = (tw & 0x7FFFFFFFu) <= RAW_TMAX;
    unsigned nspec = 0, nexact = 0;
    const int mix = traw && __atomic_load_n(&s_mix_fast, __ATOMIC_RELAXED);
    BinaryBlend binary = {0};
    unsigned mixed = 0;
    for (uint32_t k = 0; k < groups; k++) {
        const V a = LQ(ls, pa + 16u * k), b = LQ(ls, pb + 16u * k);
        const uint32_t ba = grp4(ls, wa, k, 0xFFFFFFFFu), bb = grp4(ls, wb, k, 0xFFFFFFFFu), bf = grp4(ls, fl, k, 0);
        uint32_t wo4;
        V o;
        spu_spec_acc acc = SPU_SPEC_INIT();
        if (traw && raw_ok(&a, &b, 1)) {
            if (mix && binary_weights(ba, bb)) {
                /* A missing lane takes B even when both weights are zero.
                 * The per-channel clamp still applies after selection. */
                V r = sel_(a, b, absent_joints(ba));
                wo4 = ba ^ bb;
                if (ba & bb) {
                    const V s = binary_factor(&binary, tt, 1);
                    const V lerp = finite_raw_store(fnms_(M_RAW, NULL, a, s, fma_(M_RAW, NULL, b, s, a)));
                    r = sel_(lerp, r, absent_joints(ba & bb));
                    wo4 |= ba & bb & binary.weight;
                }
                o = (bf & 0x01010101u) ? channel_clamp(r, bf) : r;
                ++mixed;
            } else o = chan_group(M_RAW, &acc, a, b, ba, bb, bf, tt, &wo4);
        } else {
            nspec++;
            o = chan_group(M_SPEC, &acc, a, b, ba, bb, bf, tt, &wo4);
            if (__builtin_expect(!SPU_SPEC_OK(acc), 0)) { o = chan_group(M_EXACT, &acc, a, b, ba, bb, bf, tt, &wo4); nexact++; }
        }
        SQ(ls, dst + 16u * k, o);
        memcpy(ls + wo + 4u * k, &wo4, 4);
    }
    ADD(s_st[FN_CHAN].groups, groups); ADD(s_st[FN_CHAN].spec, nspec); ADD(s_st[FN_CHAN].exact, nexact);
    ADD(s_st[FN_CHAN].mix, mixed);
    return 1;
}

/* the stack frame's spills of r80..r(80+cnt-1) (below sp, the first thing the job's code does) */
static void spill_regs(const u128* gpr, uint8_t* ls, uint32_t sp, int cnt)
{
    if (__builtin_expect(sp >= 0x10u * (uint32_t)cnt && sp <= SPU_LS_SIZE && !(sp & 15u), 1)) {   /* no wrap, quadword aligned: the area is one run, r80 at the top */
        uint8_t* const base = ls + sp - 0x10u * (uint32_t)cnt;
        for (int i = 0; i < cnt; i++) vst1q_u8(base + 0x10u * (uint32_t)(cnt - 1 - i), vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(gpr[80 + i]._u32))));
        return;
    }
    for (int i = 0; i < cnt; i++) SQ(ls, (sp - 0x10u * (uint32_t)(i + 1)) & (SPU_LS_MASK & ~0xFu), W_(gpr[80 + i]));
}

/* 0x1C510 on (gpr, ls): see the model above */
static J218_FN_ATTR int j218_q3(const u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t sp = gpr[1]._u32[0], r3 = gpr[3]._u32[0], n = gpr[4]._u32[0], dst = gpr[5]._u32[0], slots = gpr[6]._u32[0],
                   hp = gpr[7]._u32[0], flag = gpr[8]._u32[0] & 1u;
    const uint64_t lim = SPU_LS_SIZE;
    if (sp < 0x80u || sp > lim) { *why = DECL_ARGS; return 0; }
    if (!n) { spill_regs(gpr, ls, sp, 7); return 1; }
    if (n > 0x10000u || (slots & 7u) || hp + 32ull > lim) { *why = DECL_ARGS; return 0; }
    if (!pool_ok(ls, k_pool_q3, (int)(sizeof k_pool_q3 / sizeof k_pool_q3[0]))) { *why = DECL_ARGS; return 0; }
    const uint32_t groups = (n + 3) >> 2;
    const uint32_t hdr = be32(ls + hp);                    /* (the job reads it after its spills: checked off below) */
    Q3C ca, cb, cc;
    q3c_init(&ca, (hdr >> 31) & 1u, (hdr >> 27) & 15u, (hdr >> 22) & 31u);
    q3c_init(&cb, (hdr >> 21) & 1u, (hdr >> 17) & 15u, (hdr >> 12) & 31u);
    q3c_init(&cc, (hdr >> 11) & 1u, (hdr >> 7) & 15u, (hdr >> 2) & 31u);
    const uint32_t wa = ca.w, wb = cb.w, wtot = wa + wb + cc.w, place = hdr & 3u;
    const uint64_t bit0 = (uint64_t)r3 * 8u;
    /* read ranges: the stream (item windows are two quadwords; the job also loads the next group's), the slot array
     * (the next group's as well), the header's two quadwords */
    const uint64_t sLo = r3 & ~15ull, sHi = (((bit0 + (4ull * groups + 3) * wtot) >> 3) & ~15ull) + 32;
    const uint64_t aLo = slots & ~15ull, aHi = ((slots + 8ull * groups) & ~15ull) + 16;
    const uint64_t hLo = hp & ~15ull, hHi = hLo + 32;
    const uint64_t spLo = (sp - 0x70u) & ~15ull, spHi = ((sp - 0x10u) & ~15ull) + 16;
    /* the model's own reads reach a few bytes past the windows the job loads: all of them must be in the store */
    if (r3 + (((4ull * groups + 3) * wtot) >> 3) + 48 > lim || aHi > lim) { *why = DECL_ARGS; return 0; }
    if (OVL(spLo, spHi, sLo, sHi) || OVL(spLo, spHi, aLo, aHi) || OVL(spLo, spHi, hLo, hHi)) { *why = DECL_OVERLAP; return 0; }
    for (uint32_t i = 0; i < 4u * groups; i++) {           /* where each item goes: inside the store, off every range read or spilled */
        const uint64_t at = (uint64_t)dst + 48ull * be16(ls + slots + 2u * i);
        const uint64_t lo = at & ~15ull;
        if (at + 16 > lim || OVL(lo, lo + 16, sLo, sHi) || OVL(lo, lo + 16, aLo, aHi) || OVL(lo, lo + 16, hLo, hHi) ||
            OVL(lo, lo + 16, spLo, spHi)) { *why = at + 16 > lim ? DECL_ARGS : DECL_OVERLAP; return 0; }
    }
    spill_regs(gpr, ls, sp, 7);
    for (uint32_t g = 0; g < groups; g++) {
        uint32_t xa[4], xb[4], xc[4], at[4];
        for (uint32_t k = 0; k < 4; k++) {
            const uint64_t pos = bit0 + (uint64_t)(4u * g + k) * wtot;
            xa[k] = bits32(ls, pos); xb[k] = bits32(ls, pos + wa); xc[k] = bits32(ls, pos + wa + wb);
            at[k] = (uint32_t)(dst + 48u * be16(ls + slots + 2u * (4u * g + k))) & (SPU_LS_MASK & ~0xFu);
        }
        spu_spec_acc acc = SPU_SPEC_INIT();
        const V va = q3_comp(M_RAW, &acc, &ca, vld1q_u32(xa)), vb = q3_comp(M_RAW, &acc, &cb, vld1q_u32(xb)),
                vc = q3_comp(M_RAW, &acc, &cc, vld1q_u32(xc));
        const V w = q3_w(M_RAW, &acc, va, vb, vc, flag);
        V q0, q1, q2, q3;
        switch (place) {
        case 0:  q0 = w;  q1 = va; q2 = vb; q3 = vc; break;
        case 1:  q0 = va; q1 = w;  q2 = vb; q3 = vc; break;
        case 2:  q0 = va; q1 = vb; q2 = w;  q3 = vc; break;
        default: q0 = va; q1 = vb; q2 = vc; q3 = w;  break;
        }
        V i0, i1, i2, i3;
        tr4(q0, q1, q2, q3, &i0, &i1, &i2, &i3);
        SQ(ls, at[0], i0); SQ(ls, at[1], i1); SQ(ls, at[2], i2); SQ(ls, at[3], i3);
    }
    ADD(s_st[FN_Q3].groups, groups);
    return 1;
}

/* 0x17780 on (gpr, ls): see the model above */
static J218_FN_ATTR int j218_xform(const u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t dst = gpr[3]._u32[0], src = gpr[4]._u32[0], n = gpr[5]._u32[0];
    if (!n) return 1;
    if (n > 0x10000u) { *why = DECL_ARGS; return 0; }
    const uint32_t groups = (n + 3) >> 2;
    const uint64_t span = 192ull * groups, lim = SPU_LS_SIZE;
    if ((dst | src) & 15u || dst + span > lim || src + span > lim ||
        !pool_ok(ls, k_pool_x, (int)(sizeof k_pool_x / sizeof k_pool_x[0]))) { *why = DECL_ARGS; return 0; }
    if (dst != src && OVL(dst, dst + span, src, src + span)) { *why = DECL_OVERLAP; return 0; }
    unsigned nspec = 0, nexact = 0;
    for (uint32_t g = 0; g < groups; g++) {
        V a[12], o[12];
        for (int j = 0; j < 12; j++) a[j] = LQ(ls, src + 192u * g + 16u * (uint32_t)j);
        /* the floats that are operated on: the rotations and the scales (a translation is only moved);
         * a product of three of them must stay below FLT_MAX: 2^36 */
        const V qs[8] = { a[0], a[3], a[6], a[9], a[2], a[5], a[8], a[11] };
        V mx = vshlq_n_u32(qs[0], 1);
        for (int j = 1; j < 8; j++) mx = vmaxq_u32(mx, vshlq_n_u32(qs[j], 1));
        spu_spec_acc acc = SPU_SPEC_INIT();
        if (vmaxvq_u32(mx) < (0x51800000u << 1)) xform_group(M_RAW, &acc, a, o);
        else {
            nspec++;
            xform_group(M_SPEC, &acc, a, o);
            if (__builtin_expect(!SPU_SPEC_OK(acc), 0)) { xform_group(M_EXACT, &acc, a, o); nexact++; }
        }
        for (int j = 0; j < 12; j++) SQ(ls, dst + 192u * g + 16u * (uint32_t)j, o[j]);
    }
    ADD(s_st[FN_XFORM].groups, groups); ADD(s_st[FN_XFORM].spec, nspec); ADD(s_st[FN_XFORM].exact, nexact);
    return 1;
}

/* 0x18B80 on (gpr, ls): see the model above */
static J218_FN_ATTR int j218_matmul(const u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t dst = gpr[3]._u32[0], pa = gpr[4]._u32[0], pb = gpr[5]._u32[0], n = gpr[6]._u32[0];
    if (!n) return 1;
    if (n > 0x10000u) { *why = DECL_ARGS; return 0; }
    const uint64_t span = 48ull * n, lim = SPU_LS_SIZE;
    if ((dst | pa | pb) & 15u || dst + span > lim || pa + span > lim || pb + span > lim ||
        !pool_ok(ls, k_pool_mm, (int)(sizeof k_pool_mm / sizeof k_pool_mm[0]))) { *why = DECL_ARGS; return 0; }
    if ((dst != pa && OVL(dst, dst + span, pa, pa + span)) || (dst != pb && OVL(dst, dst + span, pb, pb + span))) { *why = DECL_OVERLAP; return 0; }
    const V k = LQ(ls, 0x1E250u);
    unsigned nspec = 0, nexact = 0;
    const uint32_t prefix = __atomic_load_n(&s_pose_fast, __ATOMIC_RELAXED)
        ? product_pairs(ls + dst, ls + pa, ls + pb, n, k) : 0;
    ADD(s_st[FN_MATMUL].pose, prefix);
    for (uint32_t e = prefix; e < n; e++) {
        V a[3], b[3], o[3];
        for (int j = 0; j < 3; j++) { a[j] = LQ(ls, pa + 48u * e + 16u * (uint32_t)j); b[j] = LQ(ls, pb + 48u * e + 16u * (uint32_t)j); }
        spu_spec_acc acc = SPU_SPEC_INIT();
        if (raw_ok(a, b, 3)) matmul_elem(M_RAW, &acc, a, b, k, o);
        else {
            nspec++;
            matmul_elem(M_SPEC, &acc, a, b, k, o);
            if (__builtin_expect(!SPU_SPEC_OK(acc), 0)) { matmul_elem(M_EXACT, &acc, a, b, k, o); nexact++; }
        }
        for (int j = 0; j < 3; j++) SQ(ls, dst + 48u * e + 16u * (uint32_t)j, o[j]);
    }
    ADD(s_st[FN_MATMUL].groups, n); ADD(s_st[FN_MATMUL].spec, nspec); ADD(s_st[FN_MATMUL].exact, nexact);
    return 1;
}

/* 0x5814 on (g, ls): the passes but the last natively, the last one as the job has it; see the model above */
static int j218_loop(u128* g, uint8_t* ls, int* why)
{
    const uint32_t a = g[18]._u32[0], e = g[25]._u32[0];
    const uint64_t lim = SPU_LS_SIZE;
    for (int i = 0; i < 3; i++) {
        const u128* pr = &g[i == 0 ? 17 : i == 1 ? 19 : 20];
        for (int k = 0; k < 4; k++) if (pr->_u32[k] != k_loop_pat[i][k]) { *why = DECL_ARGS; return 0; }
    }
    if (a & 15u) { *why = DECL_ARGS; return 0; }
    const uint64_t passes = e > a ? ((uint64_t)(e - a) + 47) / 48 : 1;
    if (a + 48 * passes > lim) { *why = DECL_ARGS; return 0; }
    if (passes < 2) { *why = DECL_SHORT; return 0; }              /* one pass: nothing to do natively */
    const V m22 = W_(g[22]), m21 = W_(g[21]), m24 = W_(g[24]), m23 = W_(g[23]), r3 = W_(g[86]);
    const V mm[5] = { m22, m21, m24, m23, r3 };
    const int mraw = raw_okv(mm, 5);
    unsigned nspec = 0, nexact = 0;
    const uint32_t prefix = mraw && __atomic_load_n(&s_pose_fast, __ATOMIC_RELAXED)
        ? root_pairs(ls + a, (uint32_t)passes - 1, r3, m22, m21, m24, m23) : 0;
    ADD(s_st[FN_LOOP].pose, prefix);
    for (uint64_t k = prefix; k + 1 < passes; k++) {
        const uint32_t at = a + 48u * (uint32_t)k;
        V r[4] = { LQ(ls, at), LQ(ls, at + 16), LQ(ls, at + 32), r3 }, o[3];
        spu_spec_acc acc = SPU_SPEC_INIT();
        if (mraw && raw_okv(r, 3)) loop_elem(M_RAW, &acc, r, m22, m21, m24, m23, o);
        else {
            nspec++;
            loop_elem(M_SPEC, &acc, r, m22, m21, m24, m23, o);
            if (__builtin_expect(!SPU_SPEC_OK(acc), 0)) { loop_elem(M_EXACT, &acc, r, m22, m21, m24, m23, o); nexact++; }
        }
        SQ(ls, at, o[0]); SQ(ls, at + 16, o[1]); SQ(ls, at + 32, o[2]);
    }
    const uint32_t adv = 48u * (uint32_t)(passes - 1);
    for (int k = 0; k < 4; k++) g[18]._u32[k] += adv;
    loop5814_pass(g, ls);
    ADD(s_st[FN_LOOP].groups, passes); ADD(s_st[FN_LOOP].spec, nspec); ADD(s_st[FN_LOOP].exact, nexact);
    return 1;
}

/* ---------------------------------------------------------------------------------- 0x13FC0: quadword copy */
/* What 0x13FC0 does. r3 = destination, r4 = source, r5 = a count of quadwords: the job's copy of whole 48-byte joints (a pose copy:
 * the callers pass 3 quadwords a joint). The lifted code copies 128 bytes at a time (it loads eight quadwords, then stores them) and
 * the rest a quadword at a time, forwards; with the two ranges disjoint (or the same range) that is a plain copy, and the model
 * declines every other overlap (the lifted order of loads and stores gives another result there). The pointers are used as the
 * local store does (a quadword access ignores the low four bits). It returns nothing and the callers read none of r2..r79 after it
 * but r13..r16 (the static liveness over its two call sites: 0x15850 and 0xEFD0), which it sets as the lifted code does: r13 =
 * the count >> 3 (each lane), r14 = the source, r15 = the destination, r16 = the count (each lane a copy of the argument's). */
static J218_FN_ATTR int j218_copy(u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t dst = gpr[3]._u32[0], src = gpr[4]._u32[0], n = gpr[5]._u32[0];
    const uint64_t lim = SPU_LS_SIZE;
    if (n > lim / 16u) { *why = DECL_ARGS; return 0; }
    const uint32_t d = dst & (SPU_LS_MASK & ~15u), s = src & (SPU_LS_MASK & ~15u);
    const uint64_t span = 16ull * n;
    if (n && (d + span > lim || s + span > lim)) { *why = DECL_ARGS; return 0; }
    if (n && d != s && OVL(d, d + span, s, s + span)) { *why = DECL_OVERLAP; return 0; }
    for (int k = 0; k < 4; k++) {
        gpr[13]._u32[k] = gpr[5]._u32[k] >> 3; gpr[14]._u32[k] = gpr[4]._u32[k];
        gpr[15]._u32[k] = gpr[3]._u32[k]; gpr[16]._u32[k] = gpr[5]._u32[k];
    }
    if (n && d != s) memcpy(ls + d, ls + s, (size_t)span);
    return 1;
}

/* ---------------------------------------------------------------------------------- 0x1A570: 15-bit quaternions */
/* What 0x1A570 does. It unpacks quaternions stored as 48 bits and writes each to the joint its slot names:
 *     r3 = the joint array (a joint is 48 bytes, the quaternion its first quadword)   r4 = the packed data (6 bytes a quaternion)
 *     r5 = the number of quaternions   r6 = the slot array (a halfword each: the joint number)   r7 = four shuffle patterns
 * A record is a halfword h and a word w: three components a = h / 2^15, b = (w >> 17) / 2^15, c = ((w >> 2) & 0x7FFF) / 2^15, each
 * scaled to x * sqrt(2) - sqrt(2)/2 (a multiply-add), and the two low bits of w (the index of the largest component, which is not
 * stored); the largest one is rebuilt as sqrt(1 - a*a - b*b - c*c) in the job's estimate-and-refine form (the one of 0x1C510, but
 * without its clamp of a negative radicand: the estimates take whatever the radicand is), and the pattern the index selects out of
 * the four at r7 puts it back in place: w x y z for 0, x w y z, x y w z, x y z w. The job does eight quaternions a pass (the
 * first four and the second four of a 48-byte block), the last pass in full, and reads one block and one slot quadword ahead; a
 * pass stores its eight in a fixed order (3 6 1 7 5 0 4 2) which the model keeps, so two slots that name one joint end as the job's.
 * The model declines a call whose stores could land in anything the job reads (the data and the slot array with the block read
 * ahead, the patterns, the job's constant pool) or outside the store: it then reads and stores in one order and sees what the job sees.
 * The floats are exact for any 16- and 15-bit fields (they are below 2^16, so every conversion is exact); only the radicand needs
 * a form: the raw one when it is in [2^-100, 2) on every lane (a positive normal number: the estimates and the products stay
 * finite), the speculative one and then the exact one otherwise, as the other models here. */
#define F_SQ2   0x3FB504F3u                                /* sqrt(2) */
#define F_NSQ2H 0xBF3504F3u                                /* -sqrt(2)/2: (-1/2) * sqrt(2) as the SPU multiplies them */
static const PoolQ k_pool_q15[] = {
    PQ(0x1E150u, 0x0C0D0E0Fu, 0x1C1D1E1Fu, 0x08090A0Bu, 0x18191A1Bu), PQ(0x1E170u, 0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu),
    PQ(0x1E180u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u, 0x14151617u), PQ(0x1E1A0u, 0x04050607u, 0x14151617u, 0x00010203u, 0x10111213u),
    PQ(0x1E1D0u, 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u), PQ(0x1E3A0u, 0x80800001u, 0x80800203u, 0x80800405u, 0x80800607u),
    PQ(0x1E430u, 0x80800809u, 0x80800E0Fu, 0x80801415u, 0x80801A1Bu), PQ(0x1E440u, 0x80800809u, 0x80800A0Bu, 0x80800C0Du, 0x80800E0Fu),
    PQ(0x1E450u, 0x80800001u, 0x80800607u, 0x80800C0Du, 0x80801213u), PQ(0x1E460u, 0x0A0B0C0Du, 0x10111213u, 0x16171819u, 0x1C1D1E1Fu),
    PQ(0x1E470u, 0x02030405u, 0x08090A0Bu, 0x0E0F1011u, 0x14151617u),
};
static const uint8_t k_perm_q15[4][16] = {                 /* the four patterns at r7, by the index */
    { PB_(0x0C0D0E0Fu), PB_(0x00010203u), PB_(0x04050607u), PB_(0x08090A0Bu) },
    { PB_(0x00010203u), PB_(0x0C0D0E0Fu), PB_(0x04050607u), PB_(0x08090A0Bu) },
    { PB_(0x00010203u), PB_(0x04050607u), PB_(0x0C0D0E0Fu), PB_(0x08090A0Bu) },
    { PB_(0x00010203u), PB_(0x04050607u), PB_(0x08090A0Bu), PB_(0x0C0D0E0Fu) } };
#define Q15_POOL_LO 0x1E140u
#define Q15_POOL_HI 0x1E480u

ALW V q15_cvt(V x) { return UV_(vcvtq_n_f32_u32(x, 15)); }   /* cuflt(x, 140): x / 2^15, exact below 2^16 */

/* four quaternions: h = the halfwords, w = the words (lane i = quaternion i). Gives a b c and the rebuilt fourth, and the radicand */
ALW void q15_set(const int m, spu_spec_acc* c, V h, V w, V* a_, V* b_, V* c_, V* w_, V* t_)
{
    const V sq2 = K_(F_SQ2), nh = K_(F_NSQ2H), one = K_(F_ONE);
    const V a = fma_(m, c, q15_cvt(h), sq2, nh);
    const V b = fma_(m, c, q15_cvt(vshrq_n_u32(w, 17)), sq2, nh);
    const V cc = fma_(m, c, q15_cvt(vandq_u32(vshrq_n_u32(w, 2), K_(0x7FFFu))), sq2, nh);
    V t = fnms_(m, c, a, a, one);
    t = fnms_(m, c, b, b, t);
    t = fnms_(m, c, cc, cc, t);
    const V r = recip_(t, frsqest_(t));
    const V p = fm_(m, c, t, r), hh = fm_(m, c, r, K_(F_HALF));
    const V g = fma_(m, c, hh, fnms_(m, c, p, r, one), r);
    *a_ = a; *b_ = b; *c_ = cc; *t_ = t;
    *w_ = fm_(m, c, g, t);
}

static J218_FN_ATTR int j218_q15(const u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t dst = gpr[3]._u32[0], data = gpr[4]._u32[0], n = gpr[5]._u32[0], list = gpr[6]._u32[0], tab = gpr[7]._u32[0];
    if (!n) return 1;
    if (n > 0x10000u || ((dst | data | list | tab) & 15u)) { *why = DECL_ARGS; return 0; }
    const uint32_t K = (n + 7) >> 3;                       /* passes */
    const uint64_t lim = SPU_LS_SIZE, dEnd = data + 48ull * (K + 1), lEnd = list + 16ull * (K + 1);   /* each read one block ahead */
    if (dEnd > lim || lEnd > lim || tab + 64ull > lim || dst >= lim || !pool_ok(ls, k_pool_q15, (int)(sizeof k_pool_q15 / sizeof k_pool_q15[0])) ||
        memcmp(ls + tab, k_perm_q15, sizeof k_perm_q15)) { *why = DECL_ARGS; return 0; }
    /* where the stores go, against everything the job reads: the extent of the slots first (the stores are then in one run of the store,
     * away from the reads), else every store on its own */
    {
        uint32_t smin = ~0u, smax = 0;
        for (uint64_t i = 0; i < 8ull * K; i++) { const uint32_t sl = be16(ls + list + 2 * i); smin = sl < smin ? sl : smin; smax = sl > smax ? sl : smax; }
        const uint64_t da = dst & (SPU_LS_MASK & ~15u), w0 = da + 48ull * smin, w1 = da + 48ull * smax + 16;
        if (w1 > lim || OVL(w0, w1, data, dEnd) || OVL(w0, w1, list, lEnd) || OVL(w0, w1, tab, tab + 64ull) || OVL(w0, w1, Q15_POOL_LO, Q15_POOL_HI))
            for (uint64_t i = 0; i < 8ull * K; i++) {
                const uint64_t at = ((uint64_t)dst + 48ull * be16(ls + list + 2 * i)) & (SPU_LS_MASK & ~15u);
                if (OVL(at, at + 16, data, dEnd) || OVL(at, at + 16, list, lEnd) || OVL(at, at + 16, tab, tab + 64ull) ||
                    OVL(at, at + 16, Q15_POOL_LO, Q15_POOL_HI)) { *why = DECL_OVERLAP; return 0; }
            }
    }
    unsigned nspec = 0, nexact = 0;
    for (uint32_t g = 0; g < K; g++) {
        const uint8_t* P = ls + data + 48u * g;
        const uint8_t* L = ls + list + 16u * g;
        uint32_t hv[8], wv[8], sl[8];
        float fa[8], fb[8], fc[8], fw[8];
        for (int j = 0; j < 8; j++) { hv[j] = be16(P + 6 * j); wv[j] = be32(P + 6 * j + 2); sl[j] = be16(L + 2 * j); }
        for (int s = 0; s < 2; s++) {
            const V h = vld1q_u32(&hv[4 * s]), w = vld1q_u32(&wv[4 * s]);
            V a, b, c, wq, t;
            spu_spec_acc acc = SPU_SPEC_INIT();
            q15_set(M_RAW, &acc, h, w, &a, &b, &c, &wq, &t);
            if (__builtin_expect(vmaxvq_u32(vsubq_u32(t, K_(0x0D800000u))) >= 0x32800000u, 0)) {   /* not a positive normal in [2^-100, 2) */
                nspec++;
                q15_set(M_SPEC, &acc, h, w, &a, &b, &c, &wq, &t);
                if (__builtin_expect(!SPU_SPEC_OK(acc), 0)) { q15_set(M_EXACT, &acc, h, w, &a, &b, &c, &wq, &t); nexact++; }
            }
            vst1q_u32((uint32_t*)&fa[4 * s], a); vst1q_u32((uint32_t*)&fb[4 * s], b);
            vst1q_u32((uint32_t*)&fc[4 * s], c); vst1q_u32((uint32_t*)&fw[4 * s], wq);
        }
        static const uint8_t order[8] = { 3, 6, 1, 7, 5, 0, 4, 2 };
        for (int k = 0; k < 8; k++) {
            const int j = order[k];
            uint32_t xa, xb, xc, xw, o[4];
            memcpy(&xa, &fa[j], 4); memcpy(&xb, &fb[j], 4); memcpy(&xc, &fc[j], 4); memcpy(&xw, &fw[j], 4);
            switch (wv[j] & 3u) {
            case 0:  o[0] = xw; o[1] = xa; o[2] = xb; o[3] = xc; break;
            case 1:  o[0] = xa; o[1] = xw; o[2] = xb; o[3] = xc; break;
            case 2:  o[0] = xa; o[1] = xb; o[2] = xw; o[3] = xc; break;
            default: o[0] = xa; o[1] = xb; o[2] = xc; o[3] = xw; break;
            }
            SQ(ls, (dst + 48u * sl[j]) & (SPU_LS_MASK & ~15u), vld1q_u32(o));
        }
    }
    ADD(s_st[FN_Q15].groups, K); ADD(s_st[FN_Q15].spec, nspec); ADD(s_st[FN_Q15].exact, nexact);
    return 1;
}

/* ---------------------------------------------------------------------------------- 0x179C0: the hierarchy pass */
/* What 0x179C0 does. It makes the joints of one level of the skeleton: a list of words, four to a quadword, each naming a joint
 * (the high halfword, d) and its parent (the low 15 bits, p; 0x4000 and up = no parent: the record at r5, the identity) with a flag
 * (bit 15: the inverse scale). For each, with the arrays
 *     r3 = P, the world joints (48 bytes each: rotation q0, translation q1, scale q2; the pass writes P[d]; P[p] is the parent's)
 *     r4 = Q, the local joints (Q[d] is the joint's own, Q[p].q2 the parent's local scale)   r5 = the record of "no parent"
 *     r6 = the list   r7 = the number of words
 * it computes the rotation q = (parent rotation) * (local rotation) as four quaternions at a time (the lanes are four joints),
 * normalises it by the estimate and one Newton step, rotates the local translation by the parent's rotation (2 * cross products)
 * and adds the parent's translation, and multiplies the two scales, the parent's scale divided where the flag says so (a
 * reciprocal by the estimate and one Newton step). The code is the transposes of four joints' quadwords, 85 float operations and
 * 12 stores a group of four joints; the model is that code statement by statement on NEON registers (the numbers in the
 * comments are the lifted statements' own), in one group at a time: the job's long list is a software pipeline of the same
 * group (0x17F1C and 0x17DB8 loop; 0x18320 is the loop for one group) and the model replaces both, which gives the same stores
 * when no joint's record is read after another one's is written (a level of the skeleton only names parents of the levels
 * before it); the model checks that and declines otherwise. It also checks that no store lands in the list (the job reads one
 * group ahead), the constants, or is made twice. The padding words of the last group are computed and stored like the others.
 * Spills r80..r110 below the stack pointer first (and the lifted code restores them), leaves r2..r79 to the caller.
 * Floats: the raw form when every quadword loaded is zero or a normal number in [2^-24, 2^20] in magnitude (the reciprocals'
 * operands nonzero) and the squared length of each rotation is in [2^-100, 2^100]: then no operation can overflow or come
 * out denormal, and only the sign of a zero can differ (the stores flush it). Otherwise the speculative form, then the exact one. */
static const PoolQ k_pool_h[] = {
    PQ(0x1E150u, 0x0C0D0E0Fu, 0x1C1D1E1Fu, 0x08090A0Bu, 0x18191A1Bu), PQ(0x1E160u, 0x0C0D0E0Fu, 0x0C0D0E0Fu, 0x0C0D0E0Fu, 0x0C0D0E0Fu),
    PQ(0x1E170u, 0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu), PQ(0x1E180u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u, 0x14151617u),
    PQ(0x1E190u, 0x08090A0Bu, 0x08090A0Bu, 0x08090A0Bu, 0x08090A0Bu), PQ(0x1E1A0u, 0x04050607u, 0x14151617u, 0x00010203u, 0x10111213u),
    PQ(0x1E1B0u, 0x04050607u, 0x04050607u, 0x04050607u, 0x04050607u), PQ(0x1E1D0u, 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u),
    PQ(0x1E200u, 0x00010203u, 0x00010203u, 0x00010203u, 0x00010203u),
};
ALW V fa_(int m, spu_spec_acc* c, V x, V y)
{
    if (m == M_RAW) { float32x4_t f = FV_(x); OPAQUE_(f); return UV_(vaddq_f32(f, FV_(y))); }
    return m == M_SPEC ? W_(spu_fa_spec(U_(x), U_(y), c)) : W_(spu_fa_lean(U_(x), U_(y)));
}
ALW V est_(V x) { return frest_(x); }
ALW V rsqest_(V x) { return frsqest_(x); }

/* Two adjacent estimate bins straddling 1, all lanes, positive only. */
ALW int hier_near_one(V x)
{
    return vmaxvq_u32(vsubq_u32(x, K_(0x3f7c0000u))) < 0x80000u;
}

/* Exact fi(x, frest(x)) or fi(x, frsqest(x)) for hier_near_one.
 * The two possible estimate exponents are 127 and 126 in either case.
 * In all four lookup rows, (base << 19) >= step * 0x7ffff. This is
 * the non-borrow case of spu_fi, with no possible exponent underflow. */
ALW V hier_near_fi(V x, int root)
{
    const uint32_t lo = root ? spu_frsqest_fraction_lut[31] : spu_frest_fraction_lut[31];
    const uint32_t hi = root ? spu_frsqest_fraction_lut[32] : spu_frest_fraction_lut[0];
    const V high = vcgeq_u32(x, K_(F_ONE));
    const V base = vbslq_u32(high, K_((hi >> 10) << 19), K_((lo >> 10) << 19));
    const V step = vbslq_u32(high, K_(hi & 1023u), K_(lo & 1023u));
    const V d = vsubq_u32(base, vmulq_u32(step, vandq_u32(x, K_(0x7ffffu))));
    const V exp = vbslq_u32(high, K_(126u << 23), K_(127u << 23));
    return vorrq_u32(exp, vshrq_n_u32(d, 9));
}

/* Preserve the SPU estimate and refinement even for a scale of exactly one. */
ALW V hier_inverse(int m, spu_spec_acc* c, V scale)
{
    const V inverse = recip_(scale, est_(scale));
    const V error = fnms_(m, c, scale, inverse, K_(F_ONE));
    return fma_(m, c, error, inverse, inverse);
}

/* Raw only: 0 is outside the checked reciprocal range, so zero keys start
 * empty. A slot collision costs a recomputation. Equality uses all 128 bits.
 * The cache never outlives the call or bypasses speculative accounting. */
enum { HIER_INVERSE_SLOTS = 8 };
typedef struct {
    V key[HIER_INVERSE_SLOTS], inverse[HIER_INVERSE_SLOTS];
    unsigned hits, misses, near_root, near_scale;
    int joint;
} HierCache;

ALW V hier_cached_inverse(HierCache* cache, V scale, uint32_t enabled)
{
    if (!enabled) return K_(F_ONE);
    const unsigned slot = (vgetq_lane_u32(scale, 0) ^ (vgetq_lane_u32(scale, 1) << 1)) & (HIER_INVERSE_SLOTS - 1);
    if (!vmaxvq_u32(veorq_u32(cache->key[slot], scale))) {
        cache->hits++;
        return cache->inverse[slot];
    }
    cache->misses++;
    cache->key[slot] = scale;
    if (cache->joint && hier_near_one(scale)) {
        ++cache->near_scale;
        const V inverse = hier_near_fi(scale, 0);
        const V error = fnms_(M_RAW, NULL, scale, inverse, K_(F_ONE));
        return cache->inverse[slot] = fma_(M_RAW, NULL, error, inverse, inverse);
    }
    return cache->inverse[slot] = hier_inverse(M_RAW, NULL, scale);
}

/* One group of four joints (lane = joint). pq0 / pt / pps: the parents' rotation, translation, scale quadwords; qps: the parents'
 * local scale (reciprocated); lq0 / lt / lsc: the joints' own local rotation, translation, scale; flag: the inverse-scale masks.
 * Gives the 12 stored quadwords: rot, tr, sc of each joint, and the squared length of the rotations (for the raw form's bound). */
ALW void hier_group(const int m, spu_spec_acc* c, const V* pq0, const V* pt, const V* pps, const V* qps, const V* lq0, const V* lt,
                    const V* lsc, V flag, V* rot, V* tr, V* sc, V* len2, HierCache* cache, const int repeated)
{
#define FM(x, y)       fm_(m, c, (x), (y))
#define FA(x, y)       fa_(m, c, (x), (y))
#define FMA(x, y, z)   fma_(m, c, (x), (y), (z))
#define FNMS(x, y, z)  fnms_(m, c, (x), (y), (z))
    const V one = K_(F_ONE), half = K_(F_HALF), two = K_(0x40000000u);
    /* The checked pool patterns implement a four by four word transpose.
     * The same operation packs the results back into joint order. */
    V r17, r16, r18, L30_27, L73_30, L76_31, L102_33, r69;
    tr4(pq0[0], pq0[1], pq0[2], pq0[3], &r17, &r16, &r18, &L30_27);
    tr4(lq0[0], lq0[1], lq0[2], lq0[3], &L73_30, &L76_31, &L102_33, &r69);
    const V L107_32 = FM(L30_27, L73_30);                                                             /* 49 */
    const V L92_34 = FM(L30_27, L76_31), L89_36 = FM(L30_27, L102_33), L77_39 = FM(L30_27, r69);    /* 53, 55, 58 */
    const V L72_41 = FMA(r17, r69, L107_32);                                                          /* 60 */
    const V L66_44 = FNMS(r17, L102_33, L92_34), L39_46 = FMA(r17, L76_31, L89_36);                 /* 63, 65 */
    const V L23_47 = FM(lt[2], pps[2]);                                                               /* 67 */
    const V L25_51 = FMA(r16, L102_33, L72_41), L74_53 = FMA(r16, r69, L66_44);                     /* 72, 74 */
    const V L70_55 = FNMS(r16, L73_30, L39_46);                                                       /* 76 */
    const V r77 = FNMS(r17, L73_30, L77_39);                                                          /* 78 */
    const V L24_58 = repeated ? L23_47 : FM(lt[3], pps[3]), L31_60 = repeated ? L23_47 : FM(lt[0], pps[0]); /* 80, 82 */
    const V r9 = FNMS(r18, L76_31, L25_51), r8 = FMA(r18, L73_30, L74_53);                           /* 84, 86 */
    const V L29_63 = repeated ? L23_47 : FM(lt[1], pps[1]);                                            /* 88 */
    const V r7 = FMA(r18, r69, L70_55);                                                               /* 90 */
    const V L103_65 = FNMS(r16, L76_31, r77);                                                         /* 92 */
    const V r68 = FM(r9, r9);                                                                         /* 97 */
    const V r107 = FNMS(r18, L102_33, L103_65);                                                       /* 102 */
    V L105_76, L108_77, L103_79, unused_w;
    tr4(L31_60, L29_63, L23_47, L24_58, &L105_76, &L108_77, &L103_79, &unused_w);
    const V r38 = FMA(r8, r8, r68);                                                                   /* 108 */
    const V r37 = FM(r18, L105_76), r39 = FM(r16, L103_79), r40 = FM(r17, L108_77);                  /* 112, 114, 116 */
    const V r32 = FMA(r7, r7, r38);                                                                   /* 119 */
    const V L31_84 = FNMS(r17, L103_79, r37), r33 = FNMS(r18, L108_77, r39), r34 = FNMS(r16, L105_76, r40);   /* 121-123 */
    const V r92 = FMA(r107, r107, r32);                                                               /* 125 */
    const V L91_85 = FMA(L30_27, L108_77, L31_84), L93_86 = FMA(L30_27, L105_76, r33), r94 = FMA(L30_27, L103_79, r34);   /* 127-129 */
    const V r23 = FM(r17, L91_85), r87 = FM(r18, L93_86);                                            /* 134, 135 */
    V r71;
    if (m == M_RAW && cache && cache->joint && hier_near_one(r92)) {
        ++cache->near_root;
        r71 = hier_near_fi(r92, 1);
    } else {
        r71 = recip_(r92, rsqest_(r92));                                                             /* 132, 136 */
    }
    const V L88_89 = FM(r16, r94);                                                                    /* 137 */
    const V r27 = FNMS(r16, L93_86, r23), L72_91 = FNMS(r17, r94, r87);                              /* 139, 140 */
    const V r36 = FM(lsc[1], pps[1]);                                                                 /* 141 */
    const V r75 = FM(r92, r71);                                                                       /* 142 */
    const V L110_92 = FNMS(r18, L91_85, L88_89);                                                      /* 143 */
    const V L74_93 = FM(r71, half);                                                                   /* 144 */
    const V r88 = FMA(two, r27, L103_79), r85 = FMA(two, L72_91, L108_77);                           /* 145, 146 */
    const V L73_94 = FM(lsc[2], pps[2]);                                                              /* 147 */
    const V r91 = FNMS(r75, r71, one);                                                                /* 148 */
    const V r79 = FMA(two, L110_92, L105_76);                                                         /* 149 */
    V r95, r93, r98, L108_96;
    if (m == M_RAW && cache) {
        r95 = hier_cached_inverse(cache, qps[0], vgetq_lane_u32(flag, 0));
        r93 = repeated ? r95 : hier_cached_inverse(cache, qps[1], vgetq_lane_u32(flag, 1));
        r98 = repeated ? r95 : hier_cached_inverse(cache, qps[2], vgetq_lane_u32(flag, 2));
        L108_96 = repeated ? r95 : hier_cached_inverse(cache, qps[3], vgetq_lane_u32(flag, 3));
    } else if (m == M_RAW && !vmaxvq_u32(flag)) {
        r95 = r93 = r98 = L108_96 = one;
    } else {
        const V first = hier_inverse(m, c, qps[0]);
        const int same = m == M_RAW && !vmaxvq_u32(vorrq_u32(veorq_u32(qps[0], qps[1]),
            vorrq_u32(veorq_u32(qps[0], qps[2]), veorq_u32(qps[0], qps[3]))));
        r95 = sel_(one, first, vdupq_laneq_u32(flag, 0));
        r93 = sel_(one, same ? first : hier_inverse(m, c, qps[1]), vdupq_laneq_u32(flag, 1));
        r98 = sel_(one, same ? first : hier_inverse(m, c, qps[2]), vdupq_laneq_u32(flag, 2));
        L108_96 = sel_(one, same ? first : hier_inverse(m, c, qps[3]), vdupq_laneq_u32(flag, 3));
    }
    const V r90 = FM(lsc[3], pps[3]);                                                                 /* 152 */
    const V r13 = FM(L73_94, r98);                                                                    /* 153 */
    const V r10 = FMA(L74_93, r91, r71);                                                              /* 155 */
    const V r66 = FM(lsc[0], pps[0]);                                                                 /* 156 */
    const V r25 = FM(r90, L108_96);                                                                   /* 162 */
    const V r72 = FM(r9, r10), r73 = FM(r8, r10);                                                     /* 165, 166 */
    const V r74 = FM(r7, r10), r76 = FM(r107, r10);                                                   /* 168, 169 */
    V r12, r14, r70, r63;
    tr4(r79, r85, r88, one, &r12, &r14, &r70, &r63);
    const V L62_97 = FA(r12, pt[0]);                                                                  /* 170 */
    const V r100 = FM(r66, r95);                                                                      /* 172 */
    const V r78 = FA(r14, pt[1]);                                                                     /* 173 */
    const V r105 = FM(r36, r93);                                                                      /* 175 */
    const V r101 = FA(r70, pt[2]);                                                                    /* 177 */
    const V r102 = FA(r63, pt[3]);                                                                    /* 179 */
    tr4(r72, r73, r74, r76, &rot[0], &rot[1], &rot[2], &rot[3]);
    tr[0] = L62_97; tr[1] = r78; tr[2] = r101; tr[3] = r102;
    sc[0] = r100; sc[1] = r105; sc[2] = r13; sc[3] = r25;
    *len2 = r92;
#undef FM
#undef FA
#undef FMA
#undef FNMS
}

/* A fully repeated list word includes the parent, inverse flag and destination.
 * The four reads all precede any store, so they see a single input record,
 * even for a self-parent or a wrapped address. Retain the vector arithmetic
 * and only commit one copy after the original raw checks pass. */
static __attribute__((noinline)) int hier_repeated(uint8_t* ls, uint32_t P, uint32_t Q, uint32_t FB,
        uint32_t word, HierCache* cache)
{
    const uint32_t qm = SPU_LS_MASK & ~15u;
    const uint32_t p = word & 0x7fffu, d = 48u * (word >> 16);
    const uint32_t pb = p > 0x3fffu ? FB : P + 48u*p, qb = p > 0x3fffu ? FB : Q + 48u*p;
    const V parent[3] = {LQ(ls, pb & qm), LQ(ls, (pb+16) & qm), LQ(ls, (pb+32) & qm)};
    const V local[3] = {LQ(ls, (Q+d) & qm), LQ(ls, (Q+d+16) & qm), LQ(ls, (Q+d+32) & qm)};
    const V scale = LQ(ls, (qb+32) & qm);
    const V mag = K_(0x7fffffffu);
    V mx = K_(0);
    for (int i = 0; i < 3; i++) {
        mx = vmaxq_u32(mx, vandq_u32(parent[i], mag));
        mx = vmaxq_u32(mx, vandq_u32(local[i], mag));
    }
    if (vmaxvq_u32(mx) >= 0x4b800000u ||
        vmaxvq_u32(vsubq_u32(vandq_u32(scale, mag), K_(0x33800000u))) >= 0x18000000u) return 0;
    const V flag = K_((word & 0x8000u) ? ~0u : 0);
    V rot[4], tr[4], sc[4], len2;
#define FOUR_LANES(x) ((const V[4]){(x), (x), (x), (x)})
    hier_group(M_RAW, NULL, FOUR_LANES(parent[0]), FOUR_LANES(parent[1]), FOUR_LANES(parent[2]),
               FOUR_LANES(scale), FOUR_LANES(local[0]), FOUR_LANES(local[1]), FOUR_LANES(local[2]),
               flag, rot, tr, sc, &len2, cache, 1);
#undef FOUR_LANES
    if (vmaxvq_u32(vsubq_u32(len2, K_(0x0d800000u))) >= (201u << 23)) return 0;
    SQ(ls, (P+d) & qm, flush_(M_RAW, rot[0]));
    SQ(ls, (P+d+16) & qm, flush_(M_RAW, tr[0]));
    SQ(ls, (P+d+32) & qm, flush_(M_RAW, sc[0]));
    return 1;
}

/* the raw form's input bounds: a word that is operated on may be anything of magnitude below 2^24 (a denormal is a zero to the SPU and to the
 * NEON in flush mode alike, and a product that underflows is flushed by both); a word that is reciprocated must be a normal number in
 * [2^-24, 2^24) (its reciprocal is then one too, and no product below can leave the range of a float: the largest is 2^24 * 2^24 * 2^24 * 2^24
 * and the squared lengths are checked besides). A word of exponent 255 or beyond 2^24 is for the other forms. */
/* Every accepted raw result is finite. Under the checked RZ/FZ mode,
 * adding positive zero canonicalizes either zero sign and denormals
 * exactly as flush_(M_RAW) does. No stored payload is passed through. */
ALW V hier_raw_store(V v)
{
    return finite_raw_store(v);
}

/* Select this leaf only after proving the whole hierarchy's reads and
 * writes cannot wrap. No world stores until all four lanes are validated.
 * On failure hier_one rereads the unchanged inputs for speculative/exact
 * execution. Any raw inverse-cache accesses have already happened once. */
static __attribute__((noinline)) int hier_linear(uint8_t* ls, uint32_t P, uint32_t Q, uint32_t FB, V words, HierCache* cache)
{
    const uint32_t QM = SPU_LS_MASK & ~15u;
    const uint32_t world = P & QM, local = Q & QM, fallback = FB & QM;
    V pq0[4], pt[4], pps[4], qps[4], lq0[4], lt[4], lsc[4];
    uint32_t addr[4], w[4];
    vst1q_u32(w, words);
    V mx = K_(0), mr = K_(0);
    for (int k = 0; k < 4; k++) {
        const uint32_t p = w[k] & 0x7fffu;
        const uint32_t pb = p > 0x3fffu ? fallback : world + 48u*p;
        const uint32_t qb = p > 0x3fffu ? fallback : local + 48u*p;
        const uint32_t d = 48u * (w[k] >> 16);
        addr[k] = world + d;
        pq0[k] = LQ(ls, pb); pt[k] = LQ(ls, pb+16); pps[k] = LQ(ls, pb+32);
        qps[k] = LQ(ls, qb+32);
        lq0[k] = LQ(ls, local+d); lt[k] = LQ(ls, local+d+16); lsc[k] = LQ(ls, local+d+32);
        const V mag = K_(0x7fffffffu);
        mx = vmaxq_u32(mx, vmaxq_u32(vandq_u32(pq0[k],mag), vandq_u32(lq0[k],mag)));
        mx = vmaxq_u32(mx, vmaxq_u32(vandq_u32(pt[k],mag), vandq_u32(lt[k],mag)));
        mx = vmaxq_u32(mx, vmaxq_u32(vandq_u32(pps[k],mag), vandq_u32(lsc[k],mag)));
        mr = vmaxq_u32(mr, vsubq_u32(vandq_u32(qps[k],mag), K_(0x33800000u)));
    }
    if (vmaxvq_u32(mx) >= 0x4b800000u || vmaxvq_u32(mr) >= 0x18000000u) return 0;
    const V flag = vtstq_u32(words, K_(0x8000u));
    V rot[4], tr[4], sc[4], len2;
    hier_group(M_RAW, NULL, pq0, pt, pps, qps, lq0, lt, lsc, flag, rot, tr, sc, &len2, cache, 0);
    if (vmaxvq_u32(vsubq_u32(len2, K_(0x0d800000u))) >= (201u << 23)) return 0;
    /* The three quadwords within a record are disjoint. Retain the joint
     * store order in case multiple lanes name the same destination. */
    for (int k = 0; k < 4; k++) {
        SQ(ls, addr[k], hier_raw_store(rot[k]));
        SQ(ls, addr[k]+16, hier_raw_store(tr[k]));
        SQ(ls, addr[k]+32, hier_raw_store(sc[k]));
    }
    return 1;
}

/* one group of four words of the list */
static J218_FN_ATTR void hier_one(uint8_t* ls, uint32_t P, uint32_t Q, uint32_t FB, V joint_words, unsigned* nspec, unsigned* nexact, HierCache* cache, int skip_raw)
{
    const uint32_t QM = SPU_LS_MASK & ~15u;
    uint32_t words[4];
    vst1q_u32(words, joint_words);
    V pq0[4], pt[4], pps[4], qps[4], lq0[4], lt[4], lsc[4];
    uint32_t dd[4];
    for (int k = 0; k < 4; k++) {
        const uint32_t w = words[k], p = w & 0x7FFFu;
        const uint32_t pb = p > 0x3FFFu ? FB : P + 48u * p, qb = p > 0x3FFFu ? FB : Q + 48u * p, d = 48u * (w >> 16);
        dd[k] = d;
        pq0[k] = LQ(ls, pb & QM); pt[k] = LQ(ls, (pb + 0x10u) & QM); pps[k] = LQ(ls, (pb + 0x20u) & QM);
        qps[k] = LQ(ls, (qb + 0x20u) & QM);
        lq0[k] = LQ(ls, (Q + d) & QM); lt[k] = LQ(ls, (Q + d + 0x10u) & QM); lsc[k] = LQ(ls, (Q + d + 0x20u) & QM);
    }
    /* Keep flag extraction separate so the shared dispatcher can use its existing PGO counts. */
    uint32_t flag_words[4];
    for (int k = 0; k < 4; k++) flag_words[k] = words[k];
    const V flag = vreinterpretq_u32_s32(vshrq_n_s32(vreinterpretq_s32_u32(vshlq_n_u32(vld1q_u32(flag_words), 16)), 31));
    V rot[4], tr[4], sc[4], len2;
    spu_spec_acc acc = SPU_SPEC_INIT();
    int raw;
    {   /* the raw form's input bounds over all 28 quadwords: one maximum of the operated-on magnitudes, one of the reciprocated words' distance below 2^-24 */
        V mx = K_(0), mr = K_(0);
#define MXQ(x) mx = vmaxq_u32(mx, vandq_u32((x), K_(0x7FFFFFFFu)))
        for (int k = 0; k < 4; k++) {
            MXQ(pq0[k]); MXQ(pt[k]); MXQ(pps[k]); MXQ(lq0[k]); MXQ(lt[k]); MXQ(lsc[k]);
            mr = vmaxq_u32(mr, vsubq_u32(vandq_u32(qps[k], K_(0x7FFFFFFFu)), K_(0x33800000u)));
        }
#undef MXQ
        raw = !skip_raw && vmaxvq_u32(mx) < 0x4B800000u && vmaxvq_u32(mr) < 0x18000000u;   /* operated on: < 2^24; reciprocated: in [2^-24, 2^24) (zero and below wrap above) */
    }
    if (raw) {
        hier_group(M_RAW, &acc, pq0, pt, pps, qps, lq0, lt, lsc, flag, rot, tr, sc, &len2, cache, 0);
        raw = vmaxvq_u32(vsubq_u32(len2, K_(0x0D800000u))) < (201u << 23);    /* every squared length in [2^-100, 2^100] */
    }
    if (!raw) {
        (*nspec)++;
        hier_group(M_SPEC, &acc, pq0, pt, pps, qps, lq0, lt, lsc, flag, rot, tr, sc, &len2, NULL, 0);
        if (__builtin_expect(!SPU_SPEC_OK(acc), 0)) { hier_group(M_EXACT, &acc, pq0, pt, pps, qps, lq0, lt, lsc, flag, rot, tr, sc, &len2, NULL, 0); (*nexact)++; }
    }
    /* the stores, in the lifted order (joint 0: tr sc rot; 1: tr rot sc; 2: rot tr sc; 3: rot tr sc; only a repeated joint could tell) */
#define STQ(off, base, v) SQ(ls, (base + dd[off] ) & QM, flush_(raw ? M_RAW : M_SPEC, v))
    STQ(0, P + 16u, tr[0]); STQ(0, P + 32u, sc[0]); STQ(0, P, rot[0]);
    STQ(1, P + 16u, tr[1]); STQ(1, P, rot[1]); STQ(1, P + 32u, sc[1]);
    STQ(2, P, rot[2]); STQ(2, P + 16u, tr[2]); STQ(2, P + 32u, sc[2]);
    STQ(3, P, rot[3]); STQ(3, P + 16u, tr[3]); STQ(3, P + 32u, sc[3]);
#undef STQ

}

static _Thread_local uint8_t* t_hmap;                       /* the hazard map: one byte a quadword of the store, all zero between calls (made on first use: a thread's static TLS stays small) */
static _Thread_local uint16_t* t_hlist;                    /* the quadwords marked in it, to clear them */
static int hmap_get(void)
{
    if (!t_hmap) t_hmap = (uint8_t*)calloc(SPU_LS_SIZE / 16, 1);
    if (!t_hlist) t_hlist = (uint16_t*)malloc(3u * 1024u * sizeof(uint16_t));
    return t_hmap && t_hlist;
}

static J218_FN_ATTR int j218_hier(const u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t sp = gpr[1]._u32[0], P = gpr[3]._u32[0], Q = gpr[4]._u32[0], FB = gpr[5]._u32[0], list = gpr[6]._u32[0], n = gpr[7]._u32[0];
    const uint64_t lim = SPU_LS_SIZE;
    if (n > 0x400u || sp < 0x1F0u || sp > lim) { *why = DECL_ARGS; return 0; }
    const uint32_t groups = (n + 3) >> 2, QM = SPU_LS_MASK & ~15u;
    const int use_cache = __atomic_load_n(&s_hier_fast, __ATOMIC_RELAXED);
    const int use_joint = use_cache && __atomic_load_n(&s_joint_fast, __ATOMIC_RELAXED);
    int linear = 0;
    if (n) {
        if (!pool_ok(ls, k_pool_h, (int)(sizeof k_pool_h / sizeof k_pool_h[0]))) { *why = DECL_ARGS; return 0; }
        const uint32_t lo = list & QM, lq = 16u * (groups + 1);
        if (lo + (uint64_t)lq > lim || OVL(lo, lo + (uint64_t)lq, sp - 0x1F0u, sp)) { *why = DECL_ARGS; return 0; }   /* the list reads the job spills over */
        const uint32_t ne = 4u * groups;
        /* hazards. The pass reads the world array's parents and writes its joints: that order is kept (the stores of a group come before the
         * next group's loads, as in the lifted pipeline; the fuzz in switch/natives/job218_test shows it). What it must not do is store into
         * what is read AHEAD of the stores in the job (the list, the constants) or read the local array and the no-parent record after a
         * store (they are read early in the job's pipeline). The common case is told by the extents of the joints named: all of the stores in
         * one run of the world array, away from the list, the constants and the other reads. Otherwise a map of the stored quadwords decides. */
        uint32_t dmin = ~0u, dmax = 0, pmin = ~0u, pmax = 0;
        int anyfb = 0;
        if (use_cache) {
            /* Keep all four words of the last group, including padding. A
             * no-parent word contributes neither a minimum nor a maximum. */
            V dl = K_(~0u), dh = K_(0), pl = K_(~0u), ph = K_(0), fb = K_(0);
            for (uint32_t g = 0; g < groups; g++) {
                const V w = LQ(ls, lo + 16u * g);
                const V d = vshrq_n_u32(w, 16), p = vandq_u32(w, K_(0x7fffu));
                const V none = vcgtq_u32(p, K_(0x3fffu));
                dl = vminq_u32(dl, d); dh = vmaxq_u32(dh, d);
                pl = vminq_u32(pl, vorrq_u32(p, none)); ph = vmaxq_u32(ph, vbicq_u32(p, none));
                fb = vorrq_u32(fb, none);
            }
            dmin = vminvq_u32(dl); dmax = vmaxvq_u32(dh);
            pmin = vminvq_u32(pl); pmax = vmaxvq_u32(ph);
            anyfb = vmaxvq_u32(fb) != 0;
        } else for (uint32_t e = 0; e < ne; e++) {
            const uint32_t w = be32(ls + lo + 4u * e), d = w >> 16, p = w & 0x7FFFu;
            dmin = d < dmin ? d : dmin; dmax = d > dmax ? d : dmax;
            if (p > 0x3FFFu) anyfb = 1; else { pmin = p < pmin ? p : pmin; pmax = p > pmax ? p : pmax; }
        }
        const uint64_t Pa = P & QM, Qa = Q & QM, Fa = FB & QM;
        int fast = Pa + 48ull * dmax + 48 <= lim && Qa + 48ull * dmax + 48 <= lim && (!anyfb || Fa + 48 <= lim) && (pmax < pmin || Qa + 48ull * pmax + 48 <= lim);
        if (fast) {
            const uint64_t w0 = Pa + 48ull * dmin, w1 = Pa + 48ull * dmax + 48;
            if (OVL(w0, w1, lo, lo + (uint64_t)lq) || OVL(w0, w1, 0x1E100u, 0x1E500u) || OVL(w0, w1, Qa + 48ull * dmin, Qa + 48ull * dmax + 48) ||
                (pmax >= pmin && OVL(w0, w1, Qa + 48ull * pmin + 32, Qa + 48ull * pmax + 48)) || (anyfb && OVL(w0, w1, Fa, Fa + 48))) fast = 0;
        }
        /* The normal hazard check allows world-parent wrapping. The
         * direct-load variant also requires those parents in bounds. */
        linear = use_joint && fast && (pmax < pmin || Pa + 48ull * pmax + 48 <= lim);
        if (!fast) {
            ADD(s_st[FN_HIER].map, 1);
            if (!hmap_get()) { *why = DECL_ARGS; return 0; }
            uint8_t* const map = t_hmap;
            uint16_t* const marked = t_hlist;
            uint32_t nm = 0;
            int bad = 0;
            for (uint32_t e = 0; e < ne; e++) {                                /* the quadwords stored */
                const uint32_t d = 48u * (be32(ls + lo + 4u * e) >> 16);
                for (uint32_t k = 0; k < 3; k++) {
                    const uint32_t q = ((P + d + 16u * k) & QM) >> 4;
                    if (!map[q]) { map[q] = 1; marked[nm++] = (uint16_t)q; }  /* (two words naming one joint are fine: the stores keep the lifted order) */
                }
            }
            for (uint32_t q = lo >> 4; q < (lo >> 4) + groups + 1; q++) bad |= map[q];                /* ... not in the list */
            for (uint32_t q = 0x1E100u >> 4; q < 0x1E500u >> 4; q++) bad |= map[q];                   /* ... nor the constants */
            for (uint32_t e = 0; e < ne && !bad; e++) {                        /* ... nor in what the other arrays are read from */
                const uint32_t w = be32(ls + lo + 4u * e), p = w & 0x7FFFu, d = 48u * (w >> 16);
                const uint32_t qb = p > 0x3FFFu ? FB : Q + 48u * p;
                for (uint32_t k = 0; k < 3; k++)
                    if (map[((Q + d + 16u * k) & QM) >> 4] || (p > 0x3FFFu && map[((FB + 16u * k) & QM) >> 4])) bad = 1;
                if (map[((qb + 0x20u) & QM) >> 4]) bad = 1;
            }
            for (uint32_t i = 0; i < nm; i++) map[marked[i]] = 0;
            if (bad) { *why = DECL_OVERLAP; return 0; }
        }
    }
    spill_regs(gpr, ls, sp, 31);
    if (!n) return 1;
    unsigned nspec = 0, nexact = 0;
    HierCache cache;
    if (use_cache) {
        memset(cache.key, 0, sizeof cache.key);
        cache.hits = cache.misses = 0;
        cache.joint = use_joint;
        cache.near_root = cache.near_scale = 0;
    }
    unsigned repeated = 0;
    const int use_pose = __atomic_load_n(&s_pose_fast, __ATOMIC_RELAXED);
    HierCache* active_cache = use_cache ? &cache : NULL;
    for (uint32_t g = 0; g < groups; g++) {
        const V words = LQ(ls, (list & QM) + 16u * g);
        if (use_pose && !vmaxvq_u32(veorq_u32(words, vdupq_laneq_u32(words, 0))) &&
            hier_repeated(ls, P, Q, FB, vgetq_lane_u32(words, 0), active_cache)) {
            ++repeated;
            continue;
        }
        if (linear && hier_linear(ls, P, Q, FB, words, active_cache)) continue;
        hier_one(ls, P, Q, FB, words, &nspec, &nexact, active_cache, linear);
    }
    ADD(s_st[FN_HIER].pose, repeated);
    if (use_cache) {
        ADD(s_st[FN_HIER].reuse, cache.hits);
        ADD(s_st[FN_HIER].inverse_misses, cache.misses);
        if (use_joint) {
            ADD(s_st[FN_HIER].joint, groups);
            ADD(s_st[FN_HIER].near_root, cache.near_root);
            ADD(s_st[FN_HIER].near_scale, cache.near_scale);
        }
    }
    ADD(s_st[FN_HIER].groups, groups); ADD(s_st[FN_HIER].spec, nspec); ADD(s_st[FN_HIER].exact, nexact);
    return 1;
}

/* ---------------------------------------------------------------------------------- 0x19A20, 0x1B5F0: keyframe tracks */
/* What 0x19A20 does. It samples rotation tracks. A track (an "item") is a bitmap of the frames that have a keyframe, in the stream r3 points
 * at (a BIT position, one for each of the four lanes of r3: item k starts at bit r3[k]; the next pass of four starts 4 * r20 bits on), and
 * the keyframes themselves, 48-bit records (see 0x1A570: a halfword and a word, three 15-bit components of a unit quaternion and the index
 * of the one that is rebuilt), in three arrays: r14 = the stream of the keyframes of all items one after the other, r15 = a first
 * record for each item and r16 = a last record for each item (lane k of r14, r15, r16 = a byte address; the passes advance r15 and r16
 * by 24 and r14 by 6 * the keyframes of the items just done). The call samples every item at one time:
 *     r4..r7 = the four words of a mask A, r8..r11 = the words of a mask B (lane k = item k's; the lifted code ANDs them with the item's
 *     128-bit window of the bitmap)   r12 = the current frame (a number a lane)   r13 = the fraction of a frame (a float a lane)
 *     r17 = the number of items   r18 = the joint array (a joint is 48 bytes; the quaternion its first quadword)
 *     r19 = the slot array (a halfword each: the joint number)   r20 = the item's width in bits
 * With nA = popcount(window & A) keyframes in the item and nB = popcount(window & B) of them at or before the frame, the previous keyframe
 * is record nB - 1 of the item's run in r14 (r15's record when nB = 0) and the next one record nB (r16's when nB = nA); the time between them
 * comes from the positions of the last set bit of window & B and the first of window & A & ~B (counted by clz over the four words, the
 * lifted code's own sums: the code below is those sums), t = (r13 + frames since the previous) / (frames between). The two quaternions
 * (each three decoded components and the rebuilt one placed by the index, as 0x1A570 does) are blended along the shorter arc by the
 * job's arccos / sine polynomials, the same code as 0x16320 (blend_group), and stored to the joint each slot names. Four items a pass,
 * the last pass in full (the padding items are decoded and stored like the others, from whatever the stream and the slot array hold).
 * It spills r80..r111 below the stack pointer and restores them, and leaves r2..r79 to the caller (none is read after: live.py over
 * the call sites in 0x1996C and 0x18F08).
 * The lifted function is a software pipeline: the data of the next pass (bitmap windows, records, slots) is read BEFORE the stores of the
 * pass before. The model reads everything of the call first and stores last, in the lifted order (pass by pass, items 3 0 2 1), and
 * declines when a store could land on anything the call reads (the bitmaps, the records, the slots) or on the spilled registers.
 * Floats: the raw form when each rebuilt component's radicand is a normal number of either sign in [2^-100, 2^100] in magnitude (the
 * estimates are then fed a number whose reciprocal root and every product below it are normal numbers: a radicand below zero comes
 * from a decoded record whose three components are more than a unit long, and is not clamped here), |t| <= 8 and the time quantities in
 * range; otherwise the speculative form, then the exact one (as 0x16320). */
#define TRK_MAXN 1024u                                     /* items a call (the model keeps the results of a call until its stores: a buffer a thread, made on first use) */
static const PoolQ k_pool_t15[] = {
    PQ(0x1E140u, 0x10111213u, 0x14151617u, 0x18191A1Bu, 0x1C1D1E1Fu), PQ(0x1E150u, 0x0C0D0E0Fu, 0x1C1D1E1Fu, 0x08090A0Bu, 0x18191A1Bu),
    PQ(0x1E170u, 0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu), PQ(0x1E180u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u, 0x14151617u),
    PQ(0x1E1A0u, 0x04050607u, 0x14151617u, 0x00010203u, 0x10111213u), PQ(0x1E1C0u, 0x03070B0Fu, 0x03070B0Fu, 0x03070B0Fu, 0x03070B0Fu),
    PQ(0x1E1D0u, 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u), PQ(0x1E1E0u, 0x00010203u, 0x04050607u, 0x18191A1Bu, 0x1C1D1E1Fu),
    PQ(0x1E1F0u, 0x00010203u, 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu), PQ(0x1E200u, 0x00010203u, 0x00010203u, 0x00010203u, 0x00010203u),
    PQ(0x1E340u, 0xE0000000u, 0xE0000000u, 0xE0000000u, 0xE0000000u), PQ(0x1E350u, 0xBE2AAAABu, 0xBE2AAAABu, 0xBE2AAAABu, 0xBE2AAAABu),
    PQ(0x1E360u, 0xB9500C03u, 0xB9500C03u, 0xB9500C03u, 0xB9500C03u), PQ(0x1E370u, 0x80808080u, 0x80808080u, 0x80800001u, 0x80801011u),
    PQ(0x1E380u, 0x80808080u, 0x80808080u, 0x02030405u, 0x12131415u), PQ(0x1E390u, 0x80800001u, 0x80801011u, 0x80808080u, 0x80808080u),
    PQ(0x1E3A0u, 0x80800001u, 0x80800203u, 0x80800405u, 0x80800607u), PQ(0x1E3B0u, 0x3FC90FDAu, 0x3FC90FDAu, 0x3FC90FDAu, 0x3FC90FDAu),
    PQ(0x1E3C0u, 0x3E5BBFCAu, 0x3E5BBFCAu, 0x3E5BBFCAu, 0x3E5BBFCAu), PQ(0x1E3D0u, 0x3DB63A9Eu, 0x3DB63A9Eu, 0x3DB63A9Eu, 0x3DB63A9Eu),
    PQ(0x1E3E0u, 0x3D4D8392u, 0x3D4D8392u, 0x3D4D8392u, 0x3D4D8392u), PQ(0x1E3F0u, 0x3C088887u, 0x3C088887u, 0x3C088887u, 0x3C088887u),
    PQ(0x1E400u, 0x3638B94Fu, 0x3638B94Fu, 0x3638B94Fu, 0x3638B94Fu), PQ(0x1E410u, 0x13808080u, 0x03178080u, 0x03071B80u, 0x03070B1Fu),
    PQ(0x1E420u, 0x02030405u, 0x12131415u, 0x80808080u, 0x80808080u),
};
static inline uint64_t be64_(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return __builtin_bswap64(v); }

typedef struct { uint32_t A[4][4], B[4][4]; } TrkMask;     /* [lane][word]: mask words r4..r7 (A) and r8..r11 (B) */
typedef struct { uint32_t nA, nB, y1, y2; } TrkInt;

static inline void trk_masks(const u128* g, TrkMask* m)
{
    for (int k = 0; k < 4; k++) for (int w = 0; w < 4; w++) { m->A[k][w] = g[4 + w]._u32[k]; m->B[k][w] = g[8 + w]._u32[k]; }
}

/* One item of a pass: the 128 bits of the bitmap that start at bit pos (the lifted code's two quadword loads, byte-rotated and bit-
 * rotated), the keyframe counts under the two masks, and the two position sums. y1 = 127 - (the stream index of the last set bit of
 * window & B) and y2 = the stream index of the first set bit of window & A & ~B (128 + for none, a position outside A counts as set):
 * the lifted code's sums over the four words (c[w] = 31 - the index inside the word, or 32 for a word without one; cl[w] = the index inside
 * the word). The four words go through NEON together (a popcount of the masked window, a clz of the isolated lowest set bit and of the
 * first candidate), the sums are then made from the lanes. */
ALW TrkInt trk_ints(const uint8_t* ls, uint32_t pos, const uint32_t* Am, const uint32_t* Bm)
{
    const uint8_t* p = ls + (pos >> 3);
    uint64_t hi = be64_(p), lo = be64_(p + 8);
    const unsigned s = pos & 7u;
    if (s) { const uint64_t ext = p[16]; hi = (hi << s) | (lo >> (64 - s)); lo = (lo << s) | (ext >> (8 - s)); }
    const V W = vcombine_u32(vcreate_u32((hi >> 32) | (hi << 32)), vcreate_u32((lo >> 32) | (lo << 32)));      /* words 0..3 in lanes 0..3 */
    const V A = vld1q_u32(Am), B = vld1q_u32(Bm);
    const V a = vandq_u32(W, A), b = vandq_u32(W, B);
    TrkInt o;
    o.nA = vaddvq_u8(vcntq_u8(vreinterpretq_u8_u32(a)));
    o.nB = vaddvq_u8(vcntq_u8(vreinterpretq_u8_u32(b)));
    const V lb = vclzq_u32(vandq_u32(b, vsubq_u32(K_(0), b)));                  /* the stream index of the word's last set bit of window & B, 32 for none */
    const V cl = vclzq_u32(vorrq_u32(vbicq_u32(a, B), vmvnq_u32(A)));           /* the index of the first set bit of window & A & ~B or outside A, 32 for none */
    const V e = vceqq_u32(lb, K_(32)), f = vceqq_u32(cl, K_(32));
    const V c = vbslq_u32(e, K_(32), vsubq_u32(K_(31), lb));
    uint32_t cv[4], ev[4], clv[4], fv[4];
    vst1q_u32(cv, c); vst1q_u32(ev, e); vst1q_u32(clv, cl); vst1q_u32(fv, f);
    o.y1 = cv[3] + (ev[3] & cv[2]) + (ev[3] & ev[2] & cv[1]) + (ev[3] & ev[2] & ev[1] & cv[0]);
    o.y2 = clv[0] + (fv[0] & clv[1]) + (fv[0] & fv[1] & clv[2]) + (fv[0] & fv[1] & fv[2] & clv[3]);
    return o;
}

/* Keep the bitmap in stream order. The original sums are a trailing zero
 * count on B and a leading zero count on the next-key candidates. Neither
 * mask has to be contiguous, and an empty 128-bit set gives 128. */
ALW uint32_t trk_popcount(uint64_t hi, uint64_t lo)
{
#if defined(__aarch64__)
    const V pair = vcombine_u32(vcreate_u32(hi), vcreate_u32(lo));
    return vaddvq_u8(vcntq_u8(vreinterpretq_u8_u32(pair)));
#else
    return __builtin_popcountll(hi) + __builtin_popcountll(lo);
#endif
}

ALW TrkInt trk_ints_fast(const uint8_t* ls, uint32_t pos, const uint32_t* Am, const uint32_t* Bm)
{
    const uint8_t* p = ls + (pos >> 3);
    const unsigned s = pos & 7u;
    const uint64_t tail = be64_(p + 8);
    /* Only the same 17 bytes covered by the bounds and hazard checks. */
    const uint64_t hi = (be64_(p) << s) | ((tail >> 56) >> (8u - s));
    const uint64_t lo = (tail << s) | (p[16] >> (8u - s));
    const uint64_t ah = ((uint64_t)Am[0] << 32) | Am[1], al = ((uint64_t)Am[2] << 32) | Am[3];
    const uint64_t bh = hi & (((uint64_t)Bm[0] << 32) | Bm[1]), bl = lo & (((uint64_t)Bm[2] << 32) | Bm[3]);
    const uint64_t next_hi = (hi & ~bh) | ~ah, next_lo = (lo & ~bl) | ~al;
    const uint64_t prev = bl ? bl : bh, next = next_hi ? next_hi : next_lo;
    TrkInt o;
    o.nA = trk_popcount(hi & ah, lo & al);
    o.nB = trk_popcount(bh, bl);
    o.y1 = (bl ? 0u : 64u) + (prev ? (uint32_t)__builtin_ctzll(prev) : 64u);
    o.y2 = (next_hi ? 0u : 64u) + (next ? (uint32_t)__builtin_clzll(next) : 64u);
    return o;
}

/* With zero bits in the low half of BOTH masks, B has 64 trailing
 * zeros and next_lo is all ones. No lower bitmap bits can affect a
 * count or position. The hazard range remains the original 17 bytes. */
ALW TrkInt trk_ints_short(const uint8_t* ls, uint32_t pos, const uint32_t* Am, const uint32_t* Bm)
{
    const uint8_t* p = ls + (pos >> 3);
    const unsigned s = pos & 7u;
    const uint64_t hi = (be64_(p) << s) | (p[8] >> (8u - s));
    const uint64_t ah = ((uint64_t)Am[0] << 32) | Am[1];
    const uint64_t bh = hi & (((uint64_t)Bm[0] << 32) | Bm[1]);
    const uint64_t next_hi = (hi & ~bh) | ~ah;
    TrkInt o;
    o.nA = __builtin_popcountll(hi & ah);
    o.nB = __builtin_popcountll(bh);
    o.y1 = bh ? 64u + (uint32_t)__builtin_ctzll(bh) : 128u;
    o.y2 = next_hi ? (uint32_t)__builtin_clzll(next_hi) : 64u;
    return o;
}

/* cuflt(u, 155): an unsigned integer as a float, truncated (exact below 2^24) */
ALW V u2f_(V u) { return vmaxvq_u32(u) < 0x1000000u ? UV_(vcvtq_f32_u32(u)) : W_(spu_cuflt(U_(u), 155)); }

/* a rebuilt quaternion's four components in their places: the stored components a b c in order, the rebuilt one w at index i (lane word) */
ALW void trk_place(V idx, V a, V b, V c, V w, V* o)
{
    const V m1 = vcgtq_u32(idx, K_(0)), m2 = vcgtq_u32(idx, K_(1)), m3 = vcgtq_u32(idx, K_(2));
    const V n180 = sel_(a, w, m1), n194 = sel_(b, n180, m2);
    o[0] = sel_(w, a, m1);
    o[1] = sel_(n180, b, m2);
    o[2] = sel_(n194, c, m3);
    o[3] = sel_(c, n194, m3);
}

/* the blend of two quaternions X and Y (four lanes) by the fraction s along the shorter arc: 0x16320's rotation code (blend_group) */
ALW void trk_slerp(const int m, spu_spec_acc* c, const V* X, const V* Y, V s, V* out, unsigned* discarded)
{
#define FM(x, y)       fm_(m, c, (x), (y))
#define FS(x, y)       fs_(m, c, (x), (y))
#define FMA(x, y, z)   fma_(m, c, (x), (y), (z))
#define FNMS(x, y, z)  fnms_(m, c, (x), (y), (z))
    const V one = K_(F_ONE);
    const V dot = FMA(X[3], Y[3], FMA(X[2], Y[2], FMA(X[1], Y[1], FM(X[0], Y[0]))));
    const V sg = sel_(one, K_(F_NEG1), fcgt_(W_(spu_zero()), dot));           /* -1 where dot < 0: the shorter arc */
    const V x = FM(dot, sg);
    const V par = fcgt_(x, K_(F_PARA));                                       /* nearly parallel: the factors are 1 - s and s */
    const V om = FS(one, s);
    /* Only raw lanes can discard intermediate arithmetic. The speculative
     * accumulator still has to see the entire angle chain. */
    if (m == M_RAW && discarded && vminvq_u32(par)) {
        ++*discarded;
        for (int j = 0; j < 4; j++) out[j] = flush_(m, FMA(FM(Y[j], sg), s, FM(X[j], om)));
        return;
    }
    const V xs = sel_(x, K_(F_HALF), par);                                    /* a parallel lane's angle chain is discarded */
    const V u = FS(one, xs);
    const V rs = recip_(u, frsqest_(u));
    V ac = FM(xs, K_(F_AC3));
    ac = FNMS(xs, ac, K_(F_AC2));
    ac = FNMS(xs, ac, K_(F_AC1));
    ac = FNMS(xs, ac, K_(F_AC0));
    const V th = FM(ac, FNMS(rs, xs, rs));
    const V sth = FM(s, th), omt = FM(om, th);
    const V sn = FM(sinp_(m, c, FM(th, th)), th);
    const V rc = recip_(sn, frest_(sn));
    const V kb = sel_(FM(FM(sinp_(m, c, FM(sth, sth)), sth), rc), s, par);
    const V ka = sel_(FM(FM(sinp_(m, c, FM(omt, omt)), omt), rc), om, par);
    for (int j = 0; j < 4; j++) out[j] = flush_(m, FMA(FM(Y[j], sg), kb, FM(X[j], ka)));
#undef FM
#undef FS
#undef FMA
#undef FNMS
}

/* one pass of 0x19A20 on form m (the four items' previous / next records hX, wX / hY, wY; the times n150 and f2; r13). Gives the four
 * blended components (lane = item) and, for the raw form's bounds, the radicands, n210 and t. */
ALW void trk15_float(const int m, spu_spec_acc* c, V hX, V wX, V hY, V wY, V r13, V n150, V f2, V* out, V* tx_, V* ty_, V* n210_, V* s_, unsigned* discarded)
{
    const V one = K_(F_ONE);
    V xa, xb, xc, xw, ya, yb, yc, yw;
    q15_set(m, c, hX, wX, &xa, &xb, &xc, &xw, tx_);
    q15_set(m, c, hY, wY, &ya, &yb, &yc, &yw, ty_);
    V X[4], Y[4];
    trk_place(vandq_u32(wX, K_(3)), xa, xb, xc, xw, X);
    trk_place(vandq_u32(wY, K_(3)), ya, yb, yc, yw, Y);
    const V n210 = fa_(m, c, n150, f2);                                       /* frames between the two keyframes */
    const V e0 = recip_(n210, frest_(n210));
    const V e1 = fma_(m, c, fnms_(m, c, n210, e0, one), e0, e0);
    const V s = fm_(m, c, fa_(m, c, r13, n150), e1);                          /* t */
    *n210_ = n210; *s_ = s;
    trk_slerp(m, c, X, Y, s, out, discarded);
}

typedef struct { V outq[TRK_MAXN / 4][4]; uint32_t at[TRK_MAXN / 4][4]; } TrkBuf;
static _Thread_local TrkBuf* t_trk;                        /* 20 KB a thread, made on first use (a thread's static TLS stays small; never freed, like t_hmap) */
static TrkBuf* trk_buf(void)
{
    if (!t_trk) {
        void* const raw = malloc(sizeof(TrkBuf) + 16u);
        if (raw) t_trk = (TrkBuf*)(((uintptr_t)raw + 15u) & ~(uintptr_t)15u);
    }
    return t_trk;
}

#define TRK_UNROLL _Pragma("clang loop unroll(full)")          /* the four lanes of a pass: straight-line code */
#ifndef TRK_PASS_ATTR
#define TRK_PASS_ATTR static inline                        /* (an analysis build: -DTRK_PASS_ATTR='static __attribute__((noinline))' makes a pass a function of its own) */
#endif
/* what a call has read so far (byte ranges, for the hazard check) and the running sums of its passes */
typedef struct {
    uint32_t cum;                                          /* 0x19A20: the keyframes of the items of the passes before (r14 advances 6 bytes each) */
    uint32_t p14, p15, p16;                                /* 0x1B5F0: the bit positions of the three arrays at this pass */
    uint32_t bLo, bHi, k14Lo, k14Hi, k15Lo, k15Hi, k16Lo, k16Hi;
    unsigned nspec, nexact, discarded;
} TrkAcc;
static inline void trk_acc_init(TrkAcc* a)
{
    memset(a, 0, sizeof *a);
    a->bLo = a->k14Lo = a->k15Lo = a->k16Lo = ~0u;
}
#define TRK_NOTE(lo, hi, a0, a1) do { if ((a0) < (lo)) (lo) = (a0); if ((a1) > (hi)) (hi) = (a1); } while (0)
/* the call's arguments */
typedef struct {
    TrkMask M;
    V r13;
    uint32_t r3l[4], r12l[4], r14l[4], r15l[4], r16l[4];
    uint32_t stride, slp, dst, hdp;
    int slerp, fast, short_mask;
} TrkCtx;

ALW void trk_prepare_masks(TrkCtx* c, const u128* gpr)
{
    trk_masks(gpr, &c->M);
    c->fast = __atomic_load_n(&s_track_fast, __ATOMIC_RELAXED);
    c->short_mask = c->fast && !vmaxvq_u32(vorrq_u32(vorrq_u32(W_(gpr[6]), W_(gpr[7])),
                                                    vorrq_u32(W_(gpr[10]), W_(gpr[11]))));
}

/* Shared by both stream formats. Keep one mode decision per four tracks. */
ALW int trk_scan(const uint8_t* ls, const TrkCtx* c, TrkAcc* a, uint32_t g, TrkInt* ti, int* why)
{
    uint32_t pos[4];
    TRK_UNROLL
    for (int k = 0; k < 4; k++) {
        pos[k] = c->r3l[k] + g * 4u * c->stride;
        if (pos[k] >= (SPU_LS_SIZE - 24u) * 8u) { *why = DECL_ARGS; return 0; }
        TRK_NOTE(a->bLo, a->bHi, pos[k] >> 3, (pos[k] >> 3) + 17u);
    }
    if (c->short_mask) {
        TRK_UNROLL
        for (int k = 0; k < 4; k++) ti[k] = trk_ints_short(ls, pos[k], c->M.A[k], c->M.B[k]);
    } else if (c->fast) {
        TRK_UNROLL
        for (int k = 0; k < 4; k++) ti[k] = trk_ints_fast(ls, pos[k], c->M.A[k], c->M.B[k]);
    } else {
        TRK_UNROLL
        for (int k = 0; k < 4; k++) ti[k] = trk_ints(ls, pos[k], c->M.A[k], c->M.B[k]);
    }
    return 1;
}

/* one pass of 0x19A20: the four items' counts and keyframe addresses, the blended quaternions (oq, items' quadwords) and the store addresses (at) */
TRK_PASS_ATTR int trk15_pass(const uint8_t* ls, const TrkCtx* c, TrkAcc* a, uint32_t g, V* oq, uint32_t* at, int* why)
{
    const uint64_t lim = SPU_LS_SIZE;
    const uint32_t QM = SPU_LS_MASK & ~15u;
    TrkInt ti[4];
    uint32_t pv[4], nx[4], u1[4], u2[4], cum_k = 0;
    if (!trk_scan(ls, c, a, g, ti, why)) return 0;
    TRK_UNROLL
    for (int k = 0; k < 4; k++) {
        const uint32_t idx = cum_k + ti[k].nB;             /* the keyframes of the items before + those of this item up to the frame */
        cum_k += ti[k].nA;
        const uint32_t base = c->r14l[k] + 6u * (a->cum + idx);
        const int from14p = ti[k].nB != 0, from14n = ti[k].nB != ti[k].nA;
        pv[k] = from14p ? base - 6u : c->r15l[k] + 24u * g;
        nx[k] = from14n ? base : c->r16l[k] + 24u * g;
        if (pv[k] + 8ull > lim || nx[k] + 8ull > lim) { *why = DECL_ARGS; return 0; }
        if (from14p) TRK_NOTE(a->k14Lo, a->k14Hi, pv[k], pv[k] + 6u); else TRK_NOTE(a->k15Lo, a->k15Hi, pv[k], pv[k] + 6u);
        if (from14n) TRK_NOTE(a->k14Lo, a->k14Hi, nx[k], nx[k] + 6u); else TRK_NOTE(a->k16Lo, a->k16Hi, nx[k], nx[k] + 6u);
        u1[k] = ti[k].y1 + c->r12l[k] - 128u;              /* frames since the previous keyframe, less one: y1 - (128 - r12) */
        u2[k] = ti[k].y2 + 1u - c->r12l[k];                /* the next keyframe's frame + 1 - r12 */
    }
    a->cum += cum_k;
    uint32_t hX[4], wX[4], hY[4], wY[4];
    TRK_UNROLL
    for (int k = 0; k < 4; k++) {
        hX[k] = be16(ls + pv[k]); wX[k] = be32(ls + pv[k] + 2);
        hY[k] = be16(ls + nx[k]); wY[k] = be32(ls + nx[k] + 2);
    }
    const V vhX = vld1q_u32(hX), vwX = vld1q_u32(wX), vhY = vld1q_u32(hY), vwY = vld1q_u32(wY);
    const V vu1 = vld1q_u32(u1), vu2 = vld1q_u32(u2);
    const V n150 = u2f_(vu1), f2 = u2f_(vu2), r13 = c->r13;
    V o[4], tx, ty, n210, s;
    spu_spec_acc acc = SPU_SPEC_INIT();
    int raw = vmaxvq_u32(vmaxq_u32(vu1, vu2)) < 0x1000000u && vmaxvq_u32(vandq_u32(r13, K_(0x7FFFFFFFu))) < 0x7F800000u;
    if (raw) {
        trk15_float(M_RAW, &acc, vhX, vwX, vhY, vwY, r13, n150, f2, o, &tx, &ty, &n210, &s, c->fast ? &a->discarded : NULL);
        raw = vmaxvq_u32(vsubq_u32(vandq_u32(tx, K_(0x7FFFFFFFu)), K_(0x0D800000u))) < (201u << 23) &&
              vmaxvq_u32(vsubq_u32(vandq_u32(ty, K_(0x7FFFFFFFu)), K_(0x0D800000u))) < (201u << 23) &&
              vmaxvq_u32(vsubq_u32(n210, K_(0x33800000u))) < 0x18000000u && vmaxvq_u32(vandq_u32(s, K_(0x7FFFFFFFu))) <= RAW_TMAX;
    }
    if (!raw) {
        a->nspec++;
        trk15_float(M_SPEC, &acc, vhX, vwX, vhY, vwY, r13, n150, f2, o, &tx, &ty, &n210, &s, NULL);
        if (__builtin_expect(!SPU_SPEC_OK(acc), 0)) { trk15_float(M_EXACT, &acc, vhX, vwX, vhY, vwY, r13, n150, f2, o, &tx, &ty, &n210, &s, NULL); a->nexact++; }
    }
    tr4(o[0], o[1], o[2], o[3], &oq[0], &oq[1], &oq[2], &oq[3]);
    /* the slots: four halfwords from the slot array's quadword, rotated left by the address's low bits (they wrap inside it) */
    const uint32_t sa = c->slp + 8u * g;
    const uint8_t* sq = ls + (sa & QM);
    TRK_UNROLL
    for (int k = 0; k < 4; k++) at[k] = (c->dst + 48u * be16(sq + ((sa + 2u * (uint32_t)k) & 15u))) & QM;
    return 1;
}

/* the hazards of a call, common to both samplers: the lifted code reads a pass's data before the stores of the pass before; the model reads all first and
 * stores last, so any store that could land on a byte the call reads (or, for the spilled registers, restores) is declined. rd: the extra range (the headers) */
static int trk_hazard(const TrkAcc* a, uint32_t P, uint32_t slp, uint32_t sp, uint32_t spill, uint32_t hLo, uint32_t hHi, int pool, const uint32_t (*at)[4])
{
    const uint32_t QM = SPU_LS_MASK & ~15u;
    const uint32_t sLo = slp & QM, sHi = ((slp + 8u * (P - 1u)) & QM) + 16u;
    const uint64_t spLo = sp - spill, spHi = sp;
    const uint64_t rd[8][2] = { { a->bLo, a->bHi }, { a->k14Lo, a->k14Hi }, { a->k15Lo, a->k15Hi }, { a->k16Lo, a->k16Hi }, { sLo, sHi }, { hLo, hHi },
                                { 0x1E100ull, pool ? 0x1E500ull : 0x1E100ull }, { spLo, spHi } };
    uint32_t w0 = ~0u, w1 = 0;
    for (uint32_t g = 0; g < P; g++) for (int k = 0; k < 4; k++) { w0 = at[g][k] < w0 ? at[g][k] : w0; w1 = at[g][k] + 16u > w1 ? at[g][k] + 16u : w1; }
    for (int i = 0; i < 7; i++)                            /* what it reads must not be what it spills over (the spill is written first) */
        if (OVL(spLo, spHi, rd[i][0], rd[i][1])) return 0;
    if (OVL(spLo, spHi, 0x1E100ull, 0x1E500ull)) return 0;                 /* nor the pool (read after the spills, by the prologue) */
    int any = 0;
    for (int i = 0; i < 8; i++) any |= OVL(rd[i][0], rd[i][1], (uint64_t)w0, (uint64_t)w1);
    if (!any) return 1;
    for (uint32_t g = 0; g < P; g++) for (int k = 0; k < 4; k++) {
        const uint64_t lo = at[g][k], hi = lo + 16;
        for (int i = 0; i < 8; i++) if (OVL(rd[i][0], rd[i][1], lo, hi)) return 0;
    }
    return 1;
}

static J218_FN_ATTR int j218_trk15(const u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t sp = gpr[1]._u32[0], n = gpr[17]._u32[0];
    const uint64_t lim = SPU_LS_SIZE;
    if (!n) { spill_regs(gpr, ls, sp, 32); return 1; }
    TrkCtx c;
    c.stride = gpr[20]._u32[0]; c.slp = gpr[19]._u32[0]; c.dst = gpr[18]._u32[0]; c.hdp = 0; c.slerp = 0;
    /* hz-0.138 (review): an odd slot pointer (the lifted rotqby wraps inside the quadword, the model's 16-bit read would not) and
     * an unaligned stack pointer (the spill range of the overlap check assumes 16) decline */
    if (sp < 0x210u || sp > lim || (sp & 15u) || (c.slp & 1u) || n > TRK_MAXN || c.stride > 0xFFFFu || c.slp + 8ull * ((n + 3) >> 2) > lim ||
        !pool_ok(ls, k_pool_t15, (int)(sizeof k_pool_t15 / sizeof k_pool_t15[0]))) { *why = DECL_ARGS; return 0; }
    const uint32_t P = (n + 3) >> 2;
    trk_prepare_masks(&c, gpr);
    c.r13 = W_(gpr[13]);
    for (int k = 0; k < 4; k++) { c.r3l[k] = gpr[3]._u32[k]; c.r12l[k] = gpr[12]._u32[k]; c.r14l[k] = gpr[14]._u32[k]; c.r15l[k] = gpr[15]._u32[k]; c.r16l[k] = gpr[16]._u32[k]; }
    TrkBuf* const tb = trk_buf();
    if (!tb) { *why = DECL_ARGS; return 0; }
    TrkAcc a;
    trk_acc_init(&a);
    for (uint32_t g = 0; g < P; g++) if (!trk15_pass(ls, &c, &a, g, tb->outq[g], tb->at[g], why)) return 0;
    if (!trk_hazard(&a, P, c.slp, sp, 0x200u, 0u, 0u, 0, (const uint32_t (*)[4])tb->at)) { *why = DECL_OVERLAP; return 0; }
    spill_regs(gpr, ls, sp, 32);
    for (uint32_t g = 0; g < P; g++) { SQ(ls, tb->at[g][3], tb->outq[g][3]); SQ(ls, tb->at[g][0], tb->outq[g][0]); SQ(ls, tb->at[g][2], tb->outq[g][2]); SQ(ls, tb->at[g][1], tb->outq[g][1]); }
    ADD(s_st[FN_T15].groups, P); ADD(s_st[FN_T15].spec, a.nspec); ADD(s_st[FN_T15].exact, a.nexact);
    if (c.fast) { ADD(s_st[FN_T15].track, P); ADD(s_st[FN_T15].discarded, a.discarded); }
    return 1;
}

/* What 0x1B5F0 does. The same sampler as 0x19A20 (same bitmap, masks, counts, times, slots and stores) for tracks whose keyframes are not
 * 15-bit quaternions but three fields of widths the track's header gives: r21 = the headers, one word an item (four to a pass, 16 bytes a
 * pass), each word the three components' (sign width s, exponent width e, mantissa width m) as 0x1C510's header (bits 31, 30..27, 26..22 for
 * the first, 21, 20..17, 16..12 for the second, 11, 10..7, 6..2 for the third; bits 1..0 = where the rebuilt fourth component goes). A
 * keyframe is the three fields one after the other (s + e + m bits each, wtot bits in all), the keyframes of an item one after the other, and
 * r14 / r15 / r16 (lane 0, BIT positions here: byte address * 8) are the same three arrays: all items' keyframes in order (item k's run
 * starts after the nA * wtot bits of the items before it), one first and one last keyframe a track in order (wtot bits each). Each component
 * is decoded as 0x1C510 does (a word of the stream through three rotates by s, e, m: a float of the sign, exponent and mantissa fields when
 * e > 0, a signed integer over 2^m - 1 when e = 0) but with each lane's own widths; the rebuilt fourth component sqrt(max(1 - a*a - b*b - c*c, 0))
 * in the job's estimate form (q3_w). The two keyframes' four components (rebuilt one placed by the header's low bits) are then blended
 * with t: where r22 bit 0 is clear the first three components linearly, a - a*t + b*t, and the fourth is 1.0 (vectors: positions, scales);
 * where it is set all four along the shorter arc (trk_slerp, as 0x19A20). The real calls (60 recordings) are all vectors.
 * Spills r80..r123 below the stack pointer; the hazards are those of 0x19A20 plus the headers and the job's pool (the loop reads
 * quadwords of it every pass). The raw float form needs every decoded component below 2^56 in magnitude and the time quantities in range. */
static const PoolQ k_pool_tg[] = {
    PQ(0x1E140u, 0x10111213u, 0x14151617u, 0x18191A1Bu, 0x1C1D1E1Fu), PQ(0x1E160u, 0x0C0D0E0Fu, 0x0C0D0E0Fu, 0x0C0D0E0Fu, 0x0C0D0E0Fu),
    PQ(0x1E170u, 0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu), PQ(0x1E180u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u, 0x14151617u),
    PQ(0x1E1D0u, 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u), PQ(0x1E1E0u, 0x00010203u, 0x04050607u, 0x18191A1Bu, 0x1C1D1E1Fu),
    PQ(0x1E1F0u, 0x00010203u, 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu), PQ(0x1E200u, 0x00010203u, 0x00010203u, 0x00010203u, 0x00010203u),
    PQ(0x1E340u, 0xE0000000u, 0xE0000000u, 0xE0000000u, 0xE0000000u), PQ(0x1E350u, 0xBE2AAAABu, 0xBE2AAAABu, 0xBE2AAAABu, 0xBE2AAAABu),
    PQ(0x1E360u, 0xB9500C03u, 0xB9500C03u, 0xB9500C03u, 0xB9500C03u), PQ(0x1E3A0u, 0x80800001u, 0x80800203u, 0x80800405u, 0x80800607u),
    PQ(0x1E3B0u, 0x3FC90FDAu, 0x3FC90FDAu, 0x3FC90FDAu, 0x3FC90FDAu), PQ(0x1E3C0u, 0x3E5BBFCAu, 0x3E5BBFCAu, 0x3E5BBFCAu, 0x3E5BBFCAu),
    PQ(0x1E3D0u, 0x3DB63A9Eu, 0x3DB63A9Eu, 0x3DB63A9Eu, 0x3DB63A9Eu), PQ(0x1E3E0u, 0x3D4D8392u, 0x3D4D8392u, 0x3D4D8392u, 0x3D4D8392u),
    PQ(0x1E3F0u, 0x3C088887u, 0x3C088887u, 0x3C088887u, 0x3C088887u), PQ(0x1E400u, 0x3638B94Fu, 0x3638B94Fu, 0x3638B94Fu, 0x3638B94Fu),
    PQ(0x1E490u, 0xBF800000u, 0xBF800000u, 0xBF800000u, 0xBF800000u), PQ(0x1E4A0u, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu),
    PQ(0x1E4B0u, 0x3F7FBE77u, 0x3F7FBE77u, 0x3F7FBE77u, 0x3F7FBE77u), PQ(0x1E4C0u, 0x00010203u, 0x10111213u, 0x80808080u, 0x80808080u),
    PQ(0x1E4D0u, 0x00000001u, 0x00000001u, 0x00000001u, 0x00000001u),
};

typedef struct { V s, e, m, smask, emask, mmask, bias, mshift, rcp, mlow, isint; } Q3V;
/* per-lane parameters of one component (lane k: sign / exponent / mantissa width s, e, m) */
static void q3v_init(Q3V* q, const uint32_t* s, const uint32_t* e, const uint32_t* m)
{
    uint32_t sm[4], em[4], mm[4], bi[4], ms[4], rc[4], ml[4], ii[4];
    TRK_UNROLL
    for (int k = 0; k < 4; k++) {
        sm[k] = s[k] ? 1u : 0u; em[k] = e[k] ? (1u << e[k]) - 1u : 0u; mm[k] = m[k] ? 0xFFFFFFFFu >> (32 - m[k]) : 0u;
        bi[k] = 128u - (e[k] ? 1u << (e[k] - 1) : 0u); ms[k] = (23u - m[k]) & 63u; rc[k] = q3_rcp(m[k]); ml[k] = 0xFFFFFFFFu << m[k];
        ii[k] = e[k] ? 0u : 0xFFFFFFFFu;
    }
    q->s = vld1q_u32(s); q->e = vld1q_u32(e); q->m = vld1q_u32(m);
    q->smask = vld1q_u32(sm); q->emask = vld1q_u32(em); q->mmask = vld1q_u32(mm); q->bias = vld1q_u32(bi); q->mshift = vld1q_u32(ms);
    q->rcp = vld1q_u32(rc); q->mlow = vld1q_u32(ml); q->isint = vld1q_u32(ii);
}
/* The header supplies s <= 1, e <= 15 and m <= 31. Build each mask
 * once across four tracks. (1 << e) >> 1 also handles e == 0. */
static void q3v_init_fast(Q3V* q, const uint32_t* s, const uint32_t* e, const uint32_t* m)
{
    q->s = vld1q_u32(s); q->e = vld1q_u32(e); q->m = vld1q_u32(m);
    q->smask = q->s;
    const V exp = vshlq_u32(K_(1), vreinterpretq_s32_u32(q->e));
    q->emask = vsubq_u32(exp, K_(1));
    q->bias = vsubq_u32(K_(128), vshrq_n_u32(exp, 1));
    q->mlow = vshlq_u32(K_(UINT32_MAX), vreinterpretq_s32_u32(q->m));
    q->mmask = vmvnq_u32(q->mlow);
    q->mshift = vandq_u32(vsubq_u32(K_(23), q->m), K_(63));
    q->isint = vceqzq_u32(q->e);
    uint32_t rc[4];
    TRK_UNROLL
    for (int k = 0; k < 4; k++) rc[k] = q3_rcp(m[k]);
    q->rcp = vld1q_u32(rc);
}

ALW V rotv_(V w, V n)                                      /* each word rotated left by its lane's count (0..31) */
{
    return vorrq_u32(vshlq_u32(w, vreinterpretq_s32_u32(n)), vshlq_u32(w, vreinterpretq_s32_u32(vsubq_u32(n, K_(32)))));
}
/* one component of four items (words w: the stream at the component's first bit), each with its own widths: q3_comp with a lane's parameters */
ALW V q3v_comp(const int m, spu_spec_acc* acc, const Q3V* c, V w)
{
    const V w1 = rotv_(w, c->s);
    const V sg = vandq_u32(w1, c->smask);
    const V w2 = rotv_(w1, c->e);
    const V w3 = rotv_(w2, c->m);
    const V mt = vandq_u32(w3, c->mmask);
    const V ex = vshlq_n_u32(vaddq_u32(vandq_u32(w2, c->emask), c->bias), 23);
    const V mn = vshlq_u32(mt, vreinterpretq_s32_u32(c->mshift));
    const V fl = vorrq_u32(vorrq_u32(ex, mn), vshlq_n_u32(sg, 31));
    const V ng = vtstq_u32(sg, sg);
    const V si = vorrq_u32(mt, vandq_u32(ng, c->mlow));
    const V f = UV_(vcvtq_f32_s32(vreinterpretq_s32_u32(si)));
    const V iv = flush_(m, fm_(m, acc, f, c->rcp));
    return sel_(fl, iv, c->isint);
}

/* the two keyframes' components (lanes = items) of a pass, X from the words xa, xb, xc and Y from ya, yb, yc, with the headers' parameters: blended with s */
ALW void trkg_float(const int m, spu_spec_acc* c, const Q3V* qa, const Q3V* qb, const Q3V* qc, V idx, V xa, V xb, V xc, V ya, V yb, V yc, V r13,
                    V n150, V f2, int slerp, V* out, V* mx_, V* n210_, V* s_, V* t2_, unsigned* discarded)
{
    const V one = K_(F_ONE);
    const V a1 = q3v_comp(m, c, qa, xa), b1 = q3v_comp(m, c, qb, xb), c1 = q3v_comp(m, c, qc, xc);
    const V a2 = q3v_comp(m, c, qa, ya), b2 = q3v_comp(m, c, qb, yb), c2 = q3v_comp(m, c, qc, yc);
    /* the first keyframe's rebuilt component is clamped (q3_w: a negative radicand gives +0), the second's is not (the lifted code uses its radicand as it
     * is: a negative one goes through the estimates, the job's own asymmetry) */
    V t2 = fnms_(m, c, a2, a2, one);
    t2 = fnms_(m, c, b2, b2, t2);
    t2 = fnms_(m, c, c2, c2, t2);
    *t2_ = t2;
    V X[4], Y[4];
#ifndef J218_TRK_DEBUG
    /* A vector stores 1 in lane 3. Only when every index names lane 3
     * can BOTH reconstructed components be dropped. Keep t2 for the
     * original raw gate, even though its reciprocal root is dead. */
    if (m == M_RAW && discarded && !slerp && vminvq_u32(idx) == 3u) {
        ++*discarded;
        X[0] = a1; X[1] = b1; X[2] = c1;
        Y[0] = a2; Y[1] = b2; Y[2] = c2;
    } else
#endif
    {
        const V w1 = q3_w(m, c, a1, b1, c1, 1u);
        const V r2 = recip_(t2, frsqest_(t2));
        const V p2 = fm_(m, c, t2, r2), h2 = fm_(m, c, r2, K_(F_HALF));
        const V w2 = fm_(m, c, fma_(m, c, h2, fnms_(m, c, p2, r2, one), r2), t2);
        trk_place(idx, a1, b1, c1, w1, X);
        trk_place(idx, a2, b2, c2, w2, Y);
#ifdef J218_TRK_DEBUG
    { uint32_t d[6][4]; vst1q_u32(d[0], a1); vst1q_u32(d[1], b1); vst1q_u32(d[2], c1); vst1q_u32(d[3], a2); vst1q_u32(d[4], b2); vst1q_u32(d[5], c2);
      uint32_t ww[8]; vst1q_u32(ww, w1); vst1q_u32(ww + 4, w2);
      for (int k = 0; k < 4; k++) fprintf(stderr, "[trkg]   form %d lane %d: X %08X %08X %08X w %08X  Y %08X %08X %08X w %08X\n", m, k, d[0][k], d[1][k], d[2][k], ww[k], d[3][k], d[4][k], d[5][k], ww[4 + k]); }
#endif
    }
    const V msk = K_(0x7FFFFFFFu);
    *mx_ = vmaxq_u32(vmaxq_u32(vmaxq_u32(vandq_u32(a1, msk), vandq_u32(b1, msk)), vmaxq_u32(vandq_u32(c1, msk), vandq_u32(a2, msk))),
                     vmaxq_u32(vandq_u32(b2, msk), vandq_u32(c2, msk)));
    const V n210 = fa_(m, c, n150, f2);
    const V e0 = recip_(n210, frest_(n210));
    const V e1 = fma_(m, c, fnms_(m, c, n210, e0, one), e0, e0);
    const V s = fm_(m, c, fa_(m, c, r13, n150), e1);
    *n210_ = n210; *s_ = s;
    if (slerp) { trk_slerp(m, c, X, Y, s, out, discarded); return; }
    for (int j = 0; j < 3; j++) out[j] = flush_(m, fnms_(m, c, X[j], s, fma_(m, c, Y[j], s, X[j])));      /* a - a*t + b*t */
    out[3] = one;
}

/* one pass of 0x1B5F0 (the arguments of trk15_pass; the headers, the three arrays' bit positions and the lerp / slerp flag are in c and a) */
TRK_PASS_ATTR int trkg_pass(const uint8_t* ls, const TrkCtx* c, TrkAcc* a, uint32_t g, V* oq, uint32_t* at, int* why)
{
    const uint64_t lim = SPU_LS_SIZE, bitlim = (lim - 16u) * 8u;
    const uint32_t QM = SPU_LS_MASK & ~15u;
    TrkInt ti[4];
    uint32_t H[4], sw[3][4], ew[3][4], mw[3][4], wt[4], wA[4], wB[4], pvp[4], nxp[4], u1[4], u2[4], idxv[4];
    uint32_t exW = 0, exD = 0;
    if (!trk_scan(ls, c, a, g, ti, why)) return 0;
    TRK_UNROLL
    for (int k = 0; k < 4; k++) {
        H[k] = be32(ls + c->hdp + 16u * g + 4u * (uint32_t)k);
        sw[0][k] = H[k] >> 31; ew[0][k] = (H[k] >> 27) & 15u; mw[0][k] = (H[k] >> 22) & 31u;
        sw[1][k] = (H[k] >> 21) & 1u; ew[1][k] = (H[k] >> 17) & 15u; mw[1][k] = (H[k] >> 12) & 31u;
        sw[2][k] = (H[k] >> 11) & 1u; ew[2][k] = (H[k] >> 7) & 15u; mw[2][k] = (H[k] >> 2) & 31u;
        wA[k] = sw[0][k] + ew[0][k] + mw[0][k]; wB[k] = sw[1][k] + ew[1][k] + mw[1][k];
        wt[k] = wA[k] + wB[k] + sw[2][k] + ew[2][k] + mw[2][k];
        idxv[k] = H[k] & 3u;
    }
    TRK_UNROLL
    for (int k = 0; k < 4; k++) {
        const uint32_t at14 = a->p14 + exD + ti[k].nB * wt[k];                 /* the item's nB-th keyframe in the r14 run */
        const int fromP = ti[k].nB != 0, fromN = ti[k].nB != ti[k].nA;
        pvp[k] = fromP ? at14 - wt[k] : a->p15 + exW;
        nxp[k] = fromN ? at14 : a->p16 + exW;
        if ((uint64_t)pvp[k] + wt[k] + 40u > bitlim || (uint64_t)nxp[k] + wt[k] + 40u > bitlim) { *why = DECL_ARGS; return 0; }
        {
            const uint32_t b0 = pvp[k] >> 3, b1 = ((pvp[k] + wt[k] + 7u) >> 3) + 4u;
            if (fromP) TRK_NOTE(a->k14Lo, a->k14Hi, b0, b1); else TRK_NOTE(a->k15Lo, a->k15Hi, b0, b1);
        }
        {
            const uint32_t b0 = nxp[k] >> 3, b1 = ((nxp[k] + wt[k] + 7u) >> 3) + 4u;
            if (fromN) TRK_NOTE(a->k14Lo, a->k14Hi, b0, b1); else TRK_NOTE(a->k16Lo, a->k16Hi, b0, b1);
        }
        exW += wt[k]; exD += ti[k].nA * wt[k];
        u1[k] = ti[k].y1 + c->r12l[k] - 128u;
        u2[k] = ti[k].y2 + 1u - c->r12l[k];
    }
    a->p14 += exD; a->p15 += exW; a->p16 += exW;                              /* the arrays' positions at the next pass */
    uint32_t xw[3][4], yw[3][4];
    TRK_UNROLL
    for (int k = 0; k < 4; k++) {
        xw[0][k] = bits32(ls, pvp[k]); xw[1][k] = bits32(ls, pvp[k] + wA[k]); xw[2][k] = bits32(ls, pvp[k] + wA[k] + wB[k]);
        yw[0][k] = bits32(ls, nxp[k]); yw[1][k] = bits32(ls, nxp[k] + wA[k]); yw[2][k] = bits32(ls, nxp[k] + wA[k] + wB[k]);
    }
    Q3V qa, qb, qc;
    if (c->fast) {
        q3v_init_fast(&qa, sw[0], ew[0], mw[0]); q3v_init_fast(&qb, sw[1], ew[1], mw[1]); q3v_init_fast(&qc, sw[2], ew[2], mw[2]);
    } else {
        q3v_init(&qa, sw[0], ew[0], mw[0]); q3v_init(&qb, sw[1], ew[1], mw[1]); q3v_init(&qc, sw[2], ew[2], mw[2]);
    }
    const V idx = vld1q_u32(idxv), r13 = c->r13;
    const V vu1 = vld1q_u32(u1), vu2 = vld1q_u32(u2);
    const V n150 = u2f_(vu1), f2 = u2f_(vu2);
    const V vxa = vld1q_u32(xw[0]), vxb = vld1q_u32(xw[1]), vxc = vld1q_u32(xw[2]), vya = vld1q_u32(yw[0]), vyb = vld1q_u32(yw[1]), vyc = vld1q_u32(yw[2]);
    V o[4], mx, n210, s, t2;
    spu_spec_acc acc = SPU_SPEC_INIT();
#ifdef J218_TRK_DEBUG
    TRK_UNROLL
    for (int k = 0; k < 4; k++)
        fprintf(stderr, "[trkg] pass %u item %d: H %08X wt %u (%u %u) nA %u nB %u y1 %u y2 %u pv %u nx %u xw %08X %08X %08X yw %08X %08X %08X\n", g, k, H[k], wt[k], wA[k], wB[k],
                ti[k].nA, ti[k].nB, ti[k].y1, ti[k].y2, pvp[k], nxp[k], xw[0][k], xw[1][k], xw[2][k], yw[0][k], yw[1][k], yw[2][k]);
#endif
    int raw = vmaxvq_u32(vmaxq_u32(vu1, vu2)) < 0x1000000u && vmaxvq_u32(vandq_u32(r13, K_(0x7FFFFFFFu))) < 0x7F800000u;
    if (raw) {
        trkg_float(M_RAW, &acc, &qa, &qb, &qc, idx, vxa, vxb, vxc, vya, vyb, vyc, r13, n150, f2, c->slerp, o, &mx, &n210, &s, &t2, c->fast ? &a->discarded : NULL);
        raw = vmaxvq_u32(mx) < RAW_VMAX && vmaxvq_u32(vsubq_u32(vandq_u32(t2, K_(0x7FFFFFFFu)), K_(0x0D800000u))) < (201u << 23) &&
              vmaxvq_u32(vsubq_u32(n210, K_(0x33800000u))) < 0x18000000u &&
              vmaxvq_u32(vandq_u32(s, K_(0x7FFFFFFFu))) <= RAW_TMAX;
    }
    if (!raw) {
        a->nspec++;
        trkg_float(M_SPEC, &acc, &qa, &qb, &qc, idx, vxa, vxb, vxc, vya, vyb, vyc, r13, n150, f2, c->slerp, o, &mx, &n210, &s, &t2, NULL);
        if (__builtin_expect(!SPU_SPEC_OK(acc), 0)) {
            trkg_float(M_EXACT, &acc, &qa, &qb, &qc, idx, vxa, vxb, vxc, vya, vyb, vyc, r13, n150, f2, c->slerp, o, &mx, &n210, &s, &t2, NULL); a->nexact++;
        }
    }
    tr4(o[0], o[1], o[2], o[3], &oq[0], &oq[1], &oq[2], &oq[3]);
    const uint32_t sa = c->slp + 8u * g;
    const uint8_t* sq = ls + (sa & QM);
    TRK_UNROLL
    for (int k = 0; k < 4; k++) at[k] = (c->dst + 48u * be16(sq + ((sa + 2u * (uint32_t)k) & 15u))) & QM;
    return 1;
}

static J218_FN_ATTR int j218_trkg(const u128* gpr, uint8_t* ls, int* why)
{
    const uint32_t sp = gpr[1]._u32[0], n = gpr[17]._u32[0];
    const uint64_t lim = SPU_LS_SIZE;
    if (!n) { spill_regs(gpr, ls, sp, 44); return 1; }
    TrkCtx c;
    c.stride = gpr[20]._u32[0]; c.slp = gpr[19]._u32[0]; c.dst = gpr[18]._u32[0]; c.hdp = gpr[21]._u32[0]; c.slerp = (int)(gpr[22]._u32[0] & 1u);
    if (sp < 0x2D0u || sp > lim || (sp & 15u) || n > TRK_MAXN || c.stride > 0xFFFFu || c.slp + 8ull * ((n + 3) >> 2) > lim || c.hdp + 16ull * ((n + 3) >> 2) > lim ||
        !pool_ok(ls, k_pool_tg, (int)(sizeof k_pool_tg / sizeof k_pool_tg[0]))) { *why = DECL_ARGS; return 0; }
    const uint32_t P = (n + 3) >> 2;
    trk_prepare_masks(&c, gpr);
    c.r13 = W_(gpr[13]);
    for (int k = 0; k < 4; k++) { c.r3l[k] = gpr[3]._u32[k]; c.r12l[k] = gpr[12]._u32[k]; }
    TrkBuf* const tb = trk_buf();
    if (!tb) { *why = DECL_ARGS; return 0; }
    TrkAcc a;
    trk_acc_init(&a);
    a.p14 = gpr[14]._u32[0] << 3; a.p15 = gpr[15]._u32[0] << 3; a.p16 = gpr[16]._u32[0] << 3;     /* bit positions of the three arrays, pass by pass */
    for (uint32_t g = 0; g < P; g++) if (!trkg_pass(ls, &c, &a, g, tb->outq[g], tb->at[g], why)) return 0;
    if (!trk_hazard(&a, P, c.slp, sp, 0x2C0u, c.hdp, c.hdp + 16u * P + 16u, 1, (const uint32_t (*)[4])tb->at)) { *why = DECL_OVERLAP; return 0; }
    spill_regs(gpr, ls, sp, 44);
    for (uint32_t g = 0; g < P; g++) { SQ(ls, tb->at[g][0], tb->outq[g][0]); SQ(ls, tb->at[g][2], tb->outq[g][2]); SQ(ls, tb->at[g][1], tb->outq[g][1]); SQ(ls, tb->at[g][3], tb->outq[g][3]); }
    ADD(s_st[FN_TRKG].groups, P); ADD(s_st[FN_TRKG].spec, a.nspec); ADD(s_st[FN_TRKG].exact, a.nexact);
    if (c.fast) { ADD(s_st[FN_TRKG].track, P); ADD(s_st[FN_TRKG].discarded, a.discarded); }
    return 1;
}

static int j218_core(int fn, u128* gpr, uint8_t* ls, int* why)
{
    switch (fn) {
    case FN_BLEND: return j218_blend(gpr, ls, why);
    case FN_CHAN:  return j218_chan(gpr, ls, why);
    case FN_XFORM: return j218_xform(gpr, ls, why);
    case FN_MATMUL: return j218_matmul(gpr, ls, why);
    case FN_LOOP:  return j218_loop(gpr, ls, why);
    case FN_COPY:  return j218_copy(gpr, ls, why);
    case FN_Q15:   return j218_q15(gpr, ls, why);
    case FN_HIER:  return j218_hier(gpr, ls, why);
    case FN_T15:   return j218_trk15(gpr, ls, why);
    case FN_TRKG:  return j218_trkg(gpr, ls, why);
    default:       return j218_q3(gpr, ls, why);
    }
}

/* ---------------------------------------------------------------------------------- entry, check run, stats */
static int s_mode = -1;                                    /* PS3_NATIVE_J218 */
static unsigned s_fnmask = (1u << FN_N) - 1u;              /* PS3_NATIVE_J218_FN: the functions that may run natively, bit = FN_ index (default all; 1FF = without the two samplers) */
static _Thread_local uint8_t* t_ls;                        /* the check run's copy of the store: one a thread */
static _Thread_local int t_bypass;                         /* the lifted function runs inside a check run */
static pthread_key_t s_ls_key;
static pthread_once_t s_ls_once = PTHREAD_ONCE_INIT;
static int s_ls_key_ok;
static void ls_key_make(void) { s_ls_key_ok = pthread_key_create(&s_ls_key, free) == 0; }   /* the copy is freed when its thread ends */

/* this thread's copy buffer (allocated once, kept for the thread's life), or null */
static uint8_t* check_buf(void)
{
    if (t_ls) return t_ls;
    pthread_once(&s_ls_once, ls_key_make);
    if (!s_ls_key_ok) return 0;                            /* no key: no check run (the native still runs) */
    uint8_t* b = (uint8_t*)malloc(SPU_LS_SIZE);
    if (!b) return 0;
    if (pthread_setspecific(s_ls_key, b)) { free(b); return 0; }
    return t_ls = b;
}

static void stats(unsigned long long n)
{
    fprintf(stderr, "[j218] %llu calls", n);
    for (int f = 0; f < FN_N; f++) {
        const Stat tot = stat_total(f);
        const Stat* t = &tot;
        fprintf(stderr, "; %s 0x%X: native %llu, declined %llu (args %llu, overlap %llu, fpcr %llu, short %llu), groups %llu "
                "(%llu not raw, %llu of those redone exact)", k_fn[f].name, k_fn[f].addr, t->native,
                t->declined[DECL_ARGS] + t->declined[DECL_OVERLAP] + t->declined[DECL_FPCR] + t->declined[DECL_SHORT],
                t->declined[DECL_ARGS], t->declined[DECL_OVERLAP], t->declined[DECL_FPCR], t->declined[DECL_SHORT], t->groups,
                t->spec, t->exact);
        if (f == FN_HIER) fprintf(stderr, ", hazard map %llu", t->map);
        if (f == FN_HIER && __atomic_load_n(&s_hier_fast, __ATOMIC_RELAXED))
            fprintf(stderr, ", inverse hits %llu, inverse misses %llu", t->reuse, t->inverse_misses);
        if (f == FN_BLEND) fprintf(stderr, ", weights reused %llu", t->reuse);
        if (f == FN_BLEND && __atomic_load_n(&s_blend_fast, __ATOMIC_RELAXED))
            fprintf(stderr, ", direct %llu, binary %llu", t->direct, t->binary);
        if ((f == FN_BLEND || f == FN_CHAN) && __atomic_load_n(&s_mix_fast, __ATOMIC_RELAXED))
            fprintf(stderr, ", mix fast %llu", t->mix);
        if (f == FN_BLEND && __atomic_load_n(&s_fold_fast, __ATOMIC_RELAXED))
            fprintf(stderr, ", folded %llu", t->fold);
        if (f == FN_BLEND && __atomic_load_n(&s_dense_fast, __ATOMIC_RELAXED))
            fprintf(stderr, ", dense %llu", t->dense);
        if ((f == FN_HIER || f == FN_LOOP || f == FN_MATMUL) && __atomic_load_n(&s_pose_fast, __ATOMIC_RELAXED))
            fprintf(stderr, ", pose fast %llu", t->pose);
        if (f == FN_HIER && __atomic_load_n(&s_joint_fast, __ATOMIC_RELAXED))
            fprintf(stderr, ", joint fast %llu, near root %llu, near scale %llu", t->joint, t->near_root, t->near_scale);
        if ((f == FN_T15 || f == FN_TRKG) && __atomic_load_n(&s_track_fast, __ATOMIC_RELAXED))
            fprintf(stderr, ", track fast %llu, raw shortcuts %llu", t->track, t->discarded);
        if (s_mode == 2) fprintf(stderr, ", compared %llu, differ %llu (%llu in registers)", t->cmp, t->bad, t->regbad);
    }
    fputc('\n', stderr);
}

/* The keyframe samplers 0x19A20 / 0x1B5F0 leave r2..r79 as the lifted code's temporaries; the model does not compute them (it leaves each at its value
 * on entry). W = {r2, r3, r14..r17, r19..r79} is every register of r2..r79 that either lifted function (or anything it calls) writes (the 'W' line
 * of tools/liveproof.py); the proof (codex-work/2026-11-26/spu-natives/tools/liveproof.py, run on the lifted module, 6 call sites of 0x1B5F0 and
 * 2 of 0x19A20, whole-module liveness) finds none of them live after any return: each is written before it is read on every path that follows.
 * So a difference in them is not an observable difference, and the check run (and a poisoned test build) treat them as dead. Every other register
 * (r0, r1, r4..r13, r18, r80..r127) is compared exactly.
 * hz-0.138 (review): the proof closes under two premises that no tool checks: (a) the module's 11 unresolved jump-table branches reach only
 * the 62 function starts it found (all 14 other targets seen were return continuations), and (b) the policy-module services 0x1760 / 0x2EB0
 * read only r3..r10: they also read r76..r79, the interrupt handler's register saves, which go through its own LS slots (0x3F9C0..0x3FEBF,
 * 0x1520) and are restored; counted as reads, the proof does not close. Those slots therefore hold different dead bytes in mode 1. */
static inline int j218_dead_after(int fn, int r)
{
    return (fn == FN_T15 || fn == FN_TRKG) && (r == 2 || r == 3 || (r >= 14 && r <= 17) || (r >= 19 && r <= 79));
}

/* mode 2: the model on a copy, the lifted function on the real store, then the comparison. The registers a caller can
 * rely on are compared: r0, r1, the callee-saved r80..r127 and, for a function that returns a value, r3 (none of
 * these do: each returns void, and the callers never read r2..r79 after the call); the two samplers compare every register but the
 * proven-dead ones above. */
static int j218_check(spu_context* ctx, int fn)
{
    Stat* st = &s_st[fn];
    void (*lifted)(spu_context*) = spu_lookup(k_fn[fn].addr, ctx->resident_ovl);
    if (!lifted) return 0;
    uint8_t* const cp = check_buf();
    if (!cp) return 0;
    memcpy(cp, ctx->ls, SPU_LS_SIZE);
    int why = DECL_NONE;
    u128 g[128];
    memcpy(g, ctx->gpr, sizeof g);
    if (fn == FN_LOOP) {
        /* a loop inside the job's function: it cannot be run as a function (it goes on to the rest of the job). The model
         * runs on a copy of the store and of every register; the loop's passes then run on the real context as the
         * job's code has them (loop5814_pass), and the stores and all 128 registers are compared. */
        if (!j218_core(fn, g, cp, &why)) { ADD(st->declined[why], 1); return 0; }
        unsigned pass = 0;
        do { loop5814_pass(ctx->gpr, ctx->ls); } while (ctx->gpr[78]._u32[0] != 0 && ++pass < 0x10000);
        uint32_t first = 0, last = 0, bytes = 0;
        for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
            if (!memcmp(ctx->ls + i, cp + i, 16)) continue;
            for (uint32_t k = i; k < i + 16; k++)
                if (ctx->ls[k] != cp[k]) { if (!bytes) first = k; last = k; bytes++; }
        }
        int reg = -1;
        for (int r = 0; r < 128 && reg < 0; r++) if (memcmp(&ctx->gpr[r], &g[r], 16)) reg = r;
        ADD(st->cmp, 1);
        if (reg >= 0) ADD(st->regbad, 1);
        if (bytes || reg >= 0) {
            const unsigned long long nb = __atomic_add_fetch(&st->bad, 1, __ATOMIC_RELAXED);
            if (nb <= 12)
                fprintf(stderr, "[j218] check DIFFER (%s) #%llu: r18=%X r25=%X: %u bytes differ in 0x%05X..0x%05X, register r%d\n",
                        k_fn[fn].name, nb, ctx->gpr[18]._u32[0], ctx->gpr[25]._u32[0], bytes, first, last, reg);
        }
        return 1;                                      /* the loop's result (the job's) is what stays */
    }
    u128 gn[128];                                          /* the model's registers (it may set some: copy sets r13..r16) */
    memcpy(gn, ctx->gpr, sizeof gn);
    if (!j218_core(fn, gn, cp, &why)) { ADD(st->declined[why], 1); return 0; }
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t r0 = ctx->gpr[0]._u32[0];
    t_bypass = 1;
    ctx->host_depth++; lifted(ctx); spu_drain_call(ctx, r0); ctx->host_depth--;
    spu_img_restore(ctx, si);
    t_bypass = 0;
    uint32_t first = 0, last = 0, bytes = 0;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (!memcmp(ctx->ls + i, cp + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++)
            if (ctx->ls[k] != cp[k]) { if (!bytes) first = k; last = k; bytes++; }
    }
    int reg = -1;
    for (int r = 0; r < 128 && reg < 0; r++)
        if (!j218_dead_after(fn, r) && (fn == FN_T15 || fn == FN_TRKG || r < 2 || r >= 80 || (r == 3 && k_fn[fn].ret)) &&
            memcmp(&ctx->gpr[r], &gn[r], 16)) reg = r;
    for (int k = 0; k < 4 && reg < 0; k++) {               /* the registers the model sets the way the lifted code does */
        const int r = k_fn[fn].xr[k];
        if (r && memcmp(&ctx->gpr[r], &gn[r], 16)) reg = r;
    }
    ADD(st->cmp, 1);
    if (reg >= 0) ADD(st->regbad, 1);
    if (bytes || reg >= 0) {
        const unsigned long long nb = __atomic_add_fetch(&st->bad, 1, __ATOMIC_RELAXED);
        if (nb <= 12)
            fprintf(stderr, "[j218] check DIFFER (%s) #%llu: r1=%05X r3..r9 = %X %X %X %X %X %X %X: %u bytes differ in "
                    "0x%05X..0x%05X (lifted %02X native %02X at the first), register r%d\n", k_fn[fn].name, nb, g[1]._u32[0],
                    g[3]._u32[0], g[4]._u32[0], g[5]._u32[0], g[6]._u32[0], g[7]._u32[0], g[8]._u32[0], g[9]._u32[0],
                    bytes, first, last, bytes ? ctx->ls[first] : 0, bytes ? cp[first] : 0, reg);
    }
    /* hz-0.138 (review): the job goes on with the model's values in the proven-dead registers, as it does in mode 1, so a check
     * run also exercises the liveness proof (with the lifted values left there it could never show a wrong "dead" register) */
    if (fn == FN_T15 || fn == FN_TRKG)
        for (int r = 2; r < 80; r++)
            if (j218_dead_after(fn, r)) ctx->gpr[r] = gn[r];
    ctx->pc = ctx->gpr[0]._u32[0];
    return 1;
}

static int j218_entry(spu_context* ctx, int fn)
{
    if (t_bypass) return 0;
    if (__builtin_expect(__atomic_load_n(&s_mode, __ATOMIC_ACQUIRE) < 0, 0)) {
        const char* e = getenv("PS3_NATIVE_J218");
        const int m = e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : 1;
        const char* fe = getenv("PS3_NATIVE_J218_FN");
        const char* reuse = getenv("PS3_J218_WEIGHT_REUSE");
        __atomic_store_n(&s_weight_reuse, reuse && !strcmp(reuse, "1"), __ATOMIC_RELAXED);
        const char* hier = getenv("PS3_J218_HIER_FAST");
        const int use_cache = hier && !strcmp(hier, "1");
        __atomic_store_n(&s_hier_fast, use_cache, __ATOMIC_RELAXED);
        if (use_cache) fprintf(stderr, "[j218] hierarchy fast path enabled\n");
        const char* blend = getenv("PS3_J218_BLEND_FAST");
        const int use_binary = blend && !strcmp(blend, "1");
        __atomic_store_n(&s_blend_fast, use_binary, __ATOMIC_RELAXED);
        if (use_binary) fprintf(stderr, "[j218] blend fast path enabled\n");
        const char* pose = getenv("PS3_J218_POSE_FAST");
        const int use_pose = pose && !strcmp(pose, "1");
        __atomic_store_n(&s_pose_fast, use_pose, __ATOMIC_RELAXED);
        if (use_pose) fprintf(stderr, "[j218] pose fast path enabled\n");
        const char* track = getenv("PS3_J218_TRACK_FAST");
        const int use_track = track && !strcmp(track, "1");
        __atomic_store_n(&s_track_fast, use_track, __ATOMIC_RELAXED);
        if (use_track) fprintf(stderr, "[j218] track fast path enabled\n");
        const char* joint = getenv("PS3_J218_JOINT_FAST");
        const int use_joint = joint && !strcmp(joint, "1");
        __atomic_store_n(&s_joint_fast, use_joint, __ATOMIC_RELAXED);
        if (use_joint) fprintf(stderr, "[j218] joint fast path enabled\n");
        const char* mix = getenv("PS3_J218_MIX_FAST");
        const int use_mix = mix && !strcmp(mix, "1");
        __atomic_store_n(&s_mix_fast, use_mix, __ATOMIC_RELAXED);
        if (use_mix) fprintf(stderr, "[j218] mix fast path enabled\n");
        const char* fold = getenv("PS3_J218_238");
        const int use_fold = use_mix && use_binary && fold && !strcmp(fold, "1");
        __atomic_store_n(&s_fold_fast, use_fold, __ATOMIC_RELAXED);
        if (use_fold) fprintf(stderr, "[j218] 238 folded binary rotation enabled\n");
        const char* dense = getenv("PS3_J218_240");
        const int use_dense = use_fold && dense && !strcmp(dense, "1");
        __atomic_store_n(&s_dense_fast, use_dense, __ATOMIC_RELAXED);
        if (use_dense) fprintf(stderr, "[j218] 240 dense binary rotation enabled\n");
        if (fe && fe[0]) __atomic_store_n(&s_fnmask, (unsigned)strtoul(fe, 0, 16) & ((1u << FN_N) - 1u), __ATOMIC_RELAXED);
        fprintf(stderr, "[j218] native skeletal animation kernels (image %d, %d functions, mask 0x%X): %s\n", J218_IMAGE, FN_N,
                __atomic_load_n(&s_fnmask, __ATOMIC_RELAXED), m == 2 ? "check run against the lifted code" : m ? "on" : "off");
        __atomic_store_n(&s_mode, m, __ATOMIC_RELEASE);
    }
    if (!s_mode || !((__atomic_load_n(&s_fnmask, __ATOMIC_RELAXED) >> fn) & 1u)) return 0;
    StatBlk* const blk = blk_get();
    Stat* st = &blk->st[fn];
    if (!(++blk->calls & 0x3FFF)) stats(stat_calls());
    st->calls++;
#if SPU_A64_FPCR
    /* the helpers of this TU assume the SPU run's FPCR (RZ + FZ): any other, the lifted code decides */
    if ((spu__fpcr_get() & SPU_FPCR_RZFZ) != SPU_FPCR_RZFZ) { ADD(st->declined[DECL_FPCR], 1); return 0; }
#endif
#ifdef J218_TEST_HOOK
    J218_TEST_HOOK(ctx, fn);                               /* host test only (switch/natives/job218_test): differential fuzz round */
#endif
    if (s_mode == 2) {
        const int r = j218_check(ctx, fn);
        if (r) ADD(st->native, 1);
        return r;
    }
    int why = DECL_NONE;
    if (!j218_core(fn, ctx->gpr, ctx->ls, &why)) { ADD(st->declined[why], 1); return 0; }
#ifdef J218_TEST_POISON
    /* host test only: every register the liveness proof calls dead is filled with garbage after a native sampler call; a replay that still passes
     * shows (for the executions it covers) that nothing reads them */
#ifndef J218_POISON_ALSO
#define J218_POISON_ALSO                                   /* a control: -DJ218_POISON_ALSO='|| r == 13' poisons a register that is live, the replay must then fail */
#endif
    for (int r = 0; r < 128; r++)
        if (j218_dead_after(fn, r) J218_POISON_ALSO)
            for (int k = 0; k < 4; k++) ctx->gpr[r]._u32[k] = 0xA5000000u ^ ((uint32_t)r << 16) ^ (0x1234u * (uint32_t)(k + 1)) ^ (uint32_t)(st->calls & 0xFFFF);
#endif
    ADD(st->native, 1);
    return 1;
}
static int j218_entry_blend(spu_context* ctx) { return j218_entry(ctx, FN_BLEND); }
static int j218_entry_chan(spu_context* ctx) { return j218_entry(ctx, FN_CHAN); }
static int j218_entry_q3(spu_context* ctx) { return j218_entry(ctx, FN_Q3); }
static int j218_entry_xform(spu_context* ctx) { return j218_entry(ctx, FN_XFORM); }
static int j218_entry_matmul(spu_context* ctx) { return j218_entry(ctx, FN_MATMUL); }
static int j218_entry_loop(spu_context* ctx) { return j218_entry(ctx, FN_LOOP); }
static int j218_entry_copy(spu_context* ctx) { return j218_entry(ctx, FN_COPY); }
static int j218_entry_q15(spu_context* ctx) { return j218_entry(ctx, FN_Q15); }
static int j218_entry_hier(spu_context* ctx) { return j218_entry(ctx, FN_HIER); }
static int j218_entry_t15(spu_context* ctx) { return j218_entry(ctx, FN_T15); }
static int j218_entry_trkg(spu_context* ctx) { return j218_entry(ctx, FN_TRKG); }

__attribute__((constructor)) static void j218_register(void)
{
    spu_native_register(J218_IMAGE, k_fn[FN_BLEND].addr, j218_entry_blend);
    spu_native_register(J218_IMAGE, k_fn[FN_CHAN].addr, j218_entry_chan);
    spu_native_register(J218_IMAGE, k_fn[FN_Q3].addr, j218_entry_q3);
    spu_native_register(J218_IMAGE, k_fn[FN_XFORM].addr, j218_entry_xform);
    spu_native_register(J218_IMAGE, k_fn[FN_MATMUL].addr, j218_entry_matmul);
    spu_native_register(J218_IMAGE, k_fn[FN_LOOP].addr, j218_entry_loop);
    spu_native_register(J218_IMAGE, k_fn[FN_COPY].addr, j218_entry_copy);
    spu_native_register(J218_IMAGE, k_fn[FN_Q15].addr, j218_entry_q15);
    spu_native_register(J218_IMAGE, k_fn[FN_HIER].addr, j218_entry_hier);
    spu_native_register(J218_IMAGE, k_fn[FN_T15].addr, j218_entry_t15);
    spu_native_register(J218_IMAGE, k_fn[FN_TRKG].addr, j218_entry_trkg);
}

/* the stats line at the end of a run too (a check run on a host: its counts are what the test reads) */
__attribute__((destructor)) static void j218_at_exit(void)
{
    if (s_mode == 2 || (s_mode > 0 && getenv("PS3_NATIVE_J218_STATS"))) stats(stat_calls());
}
