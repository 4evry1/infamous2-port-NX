/* aud_bits_native.c -- inFAMOUS 2 (BCES01143): the audio decoder's codebook functions of relocmod_008f7300 (image 314), natively.
 * Switch build only (switch/natives/audio/); written for this port, not derived from another project.
 *
 * The three functions (hz-0.154 profiles of runs 112 / 115, the audio SPU thread's 67 ms per frame in a fight: 0x1068 3.5 ms, 0xEF0 2.2 ms, 0x1B78 1.8 ms) are the
 * vector-quantisation path of the decoder: 0x1B78 decodes a run of n values with one codebook record (r3): it allocates a symbol array on the stack, has 0x1068
 * read q = n / dimension variable-length symbols from the bit stream (r4 = the stream state record), then per symbol 0xEF0 unpacks and dequantises one vector
 * of `dimension` values into a temporary and an integer add loop adds it into the output array.
 *   0x1068  the variable-length (Huffman) decoder: r3 = the record, r4 = the stream state (three quadwords: bit position at +0, bytes left at +0x10, byte pointer at
 *           +0x20), r5 = how many symbols, r6 = the output words. A pass: 40 stream bits at the byte pointer (an unaligned quadword pair, byte-reversed by a module
 *           control quadword, shifted: a 128-bit shlqbi / shlqbybi sequence), a walk down a binary tree in the local store (one stream bit per level; entries of 32, 16
 *           or 8 bits by the record's words at +20 and +24: five variants of the loop), the state advanced, its three quadwords stored back, the symbol stored.
 *   0xEF0   one vector: the symbol's base-2^b digits (b = the record's word at +0x30) four to a quadword, then per quadword (int)(scale * (float)digit) >> s, plus an
 *           offset (the engine's csflt / fm / cflts on the quadword, the record's words at +0x20 .. +0x2C and the argument r7 give scale, shift and offset).
 *   0x1B78  the driver above: division, the stack frame (twelve spilled registers, a back chain, a symbol array), the loop over the symbols, the epilogue.
 * The lifted code does every step on whole quadwords (the stream fetch ~45 AArch64 instructions, a tree level ~35, an add-loop element ~60, the digit unpack ~17 a digit);
 * every lane that no store or branch reads is dead.
 *
 * What the natives are. WHOLE-FUNCTION natives, one hook at the head of each function (patch_lifted.py bits1068 / bitsef0 / bits1b78):
 * `if (spu_native_entry(ctx, KEY)) { SPU_RET(ctx); }`. 0x1B78's native runs the symbol decoder and the vector dequantiser as plain calls of the same cores, so the per-symbol
 * work pays no hook, no argument registers and no register file; 0x1068 and 0xEF0 also have hooks of their own for their other callers (0x1888, the standalone chunks).
 * The work is word-0 integer code (the tree walk, the stream window as a 40-bit little-endian integer shifted by the bit position: the lifted `shufb` + `shlqbi` +
 * `shlqbybi` leave exactly bits [pos, pos + 32) of the 5 bytes at the pointer in word 0, for a position 0..7; derivation in stream_bits()), the engine's own
 * vector helpers where four lanes are real (the three state quadwords, whose lanes 1..3 evolve as in the lifted code whatever the local store held; the float
 * chain of 0xEF0: csflt, fm with the speculation verdict and the exact lean path behind it, cflts, rotm, a). Every pass performs the same LS reads and writes in the
 * same order as the lifted pass (reads are live, the state quadwords and the output word are stored every pass, a word store at a & ~3 equals the lifted
 * read-modify-write of its quadword), so even a table, stream, output array or stack that overlaps another gives the lifted result.
 *
 * Contract (engine/runtime/spu/spu_channels.c, "a rewrite leaves the volatile registers r2, r4..r79 as the SPU ABI allows"): the local store is the lifted one;
 * r0, r1 and r80..r127 are the lifted function's (0x1B78 restores them from its spills exactly as the lifted epilogue, the other two never touch them); r2..r79 are
 * the function's scratch. tools/liveness.py of the 2026-11-27 aud-dec2 report checks every direct call site of the three functions in the module (0x1888, 0x1B78 and
 * their standalone chunk copies, 0x48F8's): no register r2..r79 is read after the call before it is written.
 *
 * What the natives decline (before anything is written; the lifted function then runs): 0xEF0 and 0x1B78: a FPCR other than round-toward-zero + flush-to-zero.
 * 0x1B78 also: a codebook dimension of 0 (the lifted function halts there after its first spills), a flag word at +28 other than 1 (the lifted function then calls
 * 0xD40, which is not modelled), and any overlap of the words 0x1B78 reads late (the flag word) with what it has written by then (its frame, the stream state, the
 * symbol array). Nothing else: the 0x1068 core takes the lifted code's own helper operations for the cases its fast path does not cover (a bit position above 7,
 * a stream control quadword other than the module's, an odd halfword table address), and 0xEF0 takes a two-pass path where its digit quadwords would overwrite the
 * record words it reads between its two loops.
 *
 * PS3_NATIVE_AUD / PS3_NATIVE_AUD_BITS / PS3_NATIVE_AUD_BIT1068 / _BITEF0 / _BIT1B78: 1 (default) on, 0 off, 2 a check run: the hook saves the quadwords of the
 * local store the function can write (the stream state, the output words, 0x1B78's frame and arrays: a few hundred bytes, never the whole store), runs the
 * native, saves what it wrote, puts the saved bytes back, runs the lifted function itself (a flag makes its own head hook stand aside) and compares those bytes and
 * r0, r1, r80..r127. A stats line every 10 s per thread and a line at the first native run. PS3_SPU_NATIVE=0 turns every native off. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_context.h"
#include "spu_helpers.h"
#include "aud_common.h"
#include "aud_float.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));

#define BITS_IMAGE 314u              /* relocmod_008f7300 in relocmods_register.c (lift_post.py checks it) */
#define AUD_BIT1068_SHA "98238088e874b989"   /* funcgen.py digests of the lifted functions' statements: patch_lifted.py checks them */
#define AUD_BITEF0_SHA "c865f7d3dc73f23c"
#define AUD_BIT1B78_SHA "57fe6c44b4c6fa8c"
#define AUD_BIT1888_SHA "652a3faebc31dd18"

/* the lifted functions (relocmod_008f7300/spu_recomp.c): the check run calls them from the hooks */
void relocmod_008f7300_spu_func_00001068(spu_context* ctx);
void relocmod_008f7300_spu_func_00000EF0(spu_context* ctx);
void relocmod_008f7300_spu_func_00001B78(spu_context* ctx);
void relocmod_008f7300_spu_func_00001888(spu_context* ctx);

#define LSM 0x3FFFFu                 /* local store address mask (256 KB) */

/* ---- local store access: SPU memory is big-endian, ls[a] is the byte at address a ---------------------------------------------------------------------- */
static inline uint32_t ld_be32(const uint8_t* p) { uint32_t w; memcpy(&w, p, 4); return __builtin_bswap32(w); }
static inline uint16_t ld_be16(const uint8_t* p) { uint16_t w; memcpy(&w, p, 2); return __builtin_bswap16(w); }
static inline void st_be32(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }

/* word 0 of rotqby(lq(a), a): the word at a. Exact for every address: a word that is not 4-aligned is read with the wrap inside its quadword that the
 * lifted rotate has */
static inline uint32_t ldw(const uint8_t* ls, uint32_t a)
{
    const uint8_t* q = ls + (a & 0x3FFF0u);
    const unsigned r = a & 15u;
    if (__builtin_expect((r & 3u) == 0, 1)) return ld_be32(q + r);
    return ((uint32_t)q[r] << 24) | ((uint32_t)q[(r + 1) & 15] << 16) | ((uint32_t)q[(r + 2) & 15] << 8) | q[(r + 3) & 15];
}
/* the low byte of word 0 of rotqby(lq(a), a + 13) (the byte tables): the byte at a */
static inline uint32_t ldb(const uint8_t* ls, uint32_t a) { return ls[a & LSM]; }
/* the low halfword of word 0 of rotqby(lq(a), a + 14): the halfword at a; ldh for an EVEN address (no wrap inside the quadword), ldh_gen for any */
static inline uint32_t ldh(const uint8_t* ls, uint32_t a) { return ld_be16(ls + (a & (LSM - 1u))); }
static inline uint32_t ldh_gen(const uint8_t* ls, uint32_t a)
{
    const uint8_t* q = ls + (a & 0x3FFF0u);
    const unsigned r = (a + 14u) & 15u;
    return ((uint32_t)q[(r + 2) & 15] << 8) | q[(r + 3) & 15];
}
/* the word insertion cwd + shufb + stq: the word at (a & ~3) */
static inline void stw(uint8_t* ls, uint32_t a, uint32_t v) { st_be32(ls + (a & (LSM - 3u)), v); }

static inline uint32_t shl_w(uint32_t a, uint32_t n) { n &= 0x3Fu; return n > 31u ? 0u : a << n; }                                  /* spu_shl, one lane */
static inline uint32_t sar_w(uint32_t a, uint32_t n) { n &= 0x3Fu; return n > 31u ? (uint32_t)((int32_t)a >> 31) : (uint32_t)((int32_t)a >> n); }   /* spu_rotma */
static inline uint32_t mask_of(uint32_t nbits) { return shl_w(1u, nbits) - 1u; }
/* do the circular intervals [a, a + la) and [b, b + lb) of the 256 KB store share a byte (la, lb <= 0x40000) */
static inline int ovl(uint32_t a, uint32_t la, uint32_t b, uint32_t lb) { return ((a - b) & LSM) < lb || ((b - a) & LSM) < la; }

/* ======================================================================================================================================================== 0x1068 */
/* The stream window of every pass: the lifted statements (lq r15, lq r15 + 16, shlqby, rotqmby, or, shufb with the control quadword of code_base + 0x57B0,
 * shlqbi, shlqbybi by 8 - pos) leave in word 0 the bits [pos, pos + 32) of the 40-bit little-endian integer V made of the stream bytes at p, p+1, .. p+4
 * (byte address (p + i) & 0x3FFFF: the second quadword wraps at the end of the store), for pos 0..7:
 *   the control 04 03 02 01 00 80 80 .. puts window bytes 4,3,2,1,0 in result bytes 0..4 (the rest zero), i.e. T = V << 88 as a 128-bit big-endian integer;
 *   shlqbi by (8 - pos) & 7 bits then shlqbybi by ((8 - pos) >> 3) & 0x1F bytes is a left shift by (8 - pos) bits in both cases (pos 0: 0 bits + 1 byte;
 *   pos 1..7: 8 - pos bits + 0 bytes), and word 0 of T << s is bits [96, 128) = (V << s) >> 8 truncated to 32 bits = (V >> pos) truncated to 32 bits. */
static inline uint32_t stream_bits(const uint8_t* ls, uint32_t p, uint32_t pos)
{
    const uint32_t P = p & LSM;
    uint64_t v;
    if (__builtin_expect(P <= 0x40000u - 8u, 1)) {
        memcpy(&v, ls + P, 8);                                      /* little-endian host: ls[P] is the low byte */
    } else {
        v = 0;
        for (int i = 4; i >= 0; i--) v = (v << 8) | ls[(P + (uint32_t)i) & LSM];
    }
    return (uint32_t)((v & 0xFFFFFFFFFFull) >> pos);
}
/* the same window for any position and any control quadword: the lifted statements themselves, on the engine's helpers (cold: the module's control quadword and a
 * bit position of 0..7 are what the game has) */
static __attribute__((noinline)) uint32_t stream_bits_gen(spu_context* ctx, uint32_t p, uint32_t pos, u128 ctrl)
{
    const u128 q0 = spu_ls_read128(ctx, p), q1 = spu_ls_read128(ctx, p + 0x10u);
    const u128 a29 = spu_splat_u32(p & 15u), a27 = spu_ai(a29, -16);
    const u128 r6 = spu_or(spu_rotqmby(q1, a27), spu_shlqby(q0, a29));
    const u128 r4 = spu_shufb(r6, r6, ctrl);
    const u128 r5 = spu_sfi(spu_splat_u32(pos), 8);
    return spu_shlqbybi(spu_shlqbi(r4, r5), r5)._u32[0];
}

/* the state of the stream: three quadwords of four equal-or-not lanes, as the lifted code carries them (r14 bit position, r15 byte pointer, r17 bytes left) */
typedef struct { u128 q14, q15, q17; } Strm;
/* the variants share: st = the state record address (r16), out = the output pointer (r12, +4 per pass), count = r21 (passes: while (int)count > (int)i, at least 1),
 * tbl = the table address (word at +16), nb = the record's bits (word at +12, r11) */
typedef struct { spu_context* ctx; uint8_t* ls; uint32_t st, out, count, tbl, nb; Strm s; u128 ctrl; int fast; } Job;

/* the end of every pass: the bits used advance the state (position + used: low 3 bits stay, the rest moves the pointer and the count), the three quadwords
 * are stored in the lifted order (+0, +0x20, +0x10 of the state record), the symbol goes into the output array */
static inline void adv(spu_context* ctx, Strm* s, uint32_t st, uint32_t used)
{
    const u128 t = spu_a(spu_splat_u32(used), s->q14);                /* r49 = splat(used) + r14 */
    const u128 d = spu_rotmi(t, -3);                                  /* r47 = r49 >> 3 */
    s->q14 = spu_andi(t, 7);
    spu_ls_write128(ctx, st + 0x0u, s->q14);
    s->q15 = spu_a(s->q15, d);
    spu_ls_write128(ctx, st + 0x20u, s->q15);
    s->q17 = spu_sf(d, s->q17);
    spu_ls_write128(ctx, st + 0x10u, s->q17);
}

#define FETCH() ((__builtin_expect(j->fast, 1) && j->s.q14._u32[0] <= 7u) ? stream_bits(ls, j->s.q15._u32[0], j->s.q14._u32[0]) \
                                                                         : stream_bits_gen(j->ctx, j->s.q15._u32[0], j->s.q14._u32[0], j->ctrl))
#define PASS_END(used_, sym_) do {                                                                  \
        adv(j->ctx, &j->s, j->st, (used_));                                                         \
        stw(j->ls, j->out, (sym_));                                                                 \
        i += 1u;                                                                                    \
        if (!((int32_t)j->count > (int32_t)i)) return;                                              \
        j->out += 4u;                                                                               \
    } while (0)
#define AINL static inline __attribute__((always_inline))

/* type 0 / 3 / other: 32-bit entries, bit 31 = leaf, the child pair of node E at words 2E, 2E + 1 (lifted loop loc_000010E8) */
static void loop_z(Job* j)
{
    const uint8_t* ls = j->ls;
    const uint32_t mask = mask_of(j->nb), tbl = j->tbl, nb = j->nb;
    const int nz = (int32_t)nb > 0;
    uint32_t i = 0;
    for (;;) {
        uint32_t sym = 0, used = 1;
        if (nz) {
            uint32_t b = FETCH() & mask;
            uint32_t e = ldw(ls, tbl + ((b & 1u) << 2));
            sym = e & 0x7FFFFFFFu;
            if ((int32_t)e >= 0) {
                uint32_t d = 0;
                for (;;) {
                    b = (uint32_t)((int32_t)b >> 1);
                    d += 1u;
                    const uint32_t idx = 2u * e + (b & 1u);
                    if (nb == d) break;
                    e = ldw(ls, tbl + (idx << 2));
                    if ((int32_t)e < 0) break;
                }
                used = d + 1u;
                sym = e & 0x7FFFFFFFu;
            }
        }
        PASS_END(used, sym);
    }
}

/* type 2, flag != 1: 16-bit entries, bit 15 = leaf; a leaf's symbol is the leaf halfword (15 bits) over the halfword after the entry that the leaf rule
 * selects (lifted loops loc_00001250 / 12F8 / 12C8 / 1370) */
AINL void loop_2a_t(Job* j, const int odd)
{
    const uint8_t* ls = j->ls;
    const uint32_t mask = mask_of(j->nb), tbl = j->tbl, nb = j->nb;
    const int nz = (int32_t)nb > 0;
    uint32_t i = 0;
#define LDH(a) (odd ? ldh_gen(ls, (a)) : ldh(ls, (a)))
    for (;;) {
        uint32_t sym = 0, used = 1;
        if (nz) {
            uint32_t b = FETCH() & mask;
            uint32_t bit = b & 1u, idx = bit, parent = 0, h = LDH(tbl + 2u * bit), d = 0;
            int leaf = (h & 0x8000u) != 0;
            if (leaf) {
                used = 1;
            } else {
                for (;;) {                                                        /* 12F8 */
                    b = (uint32_t)((int32_t)b >> 1);
                    parent = h;
                    d += 1u;
                    bit = b & 1u;
                    if (nb == d) break;                                           /* depth limit: the current node entry is the symbol */
                    idx = bit + parent;                                           /* 12C8 */
                    h = LDH(tbl + 2u * idx);
                    if (h & 0x8000u) { leaf = 1; used = d + 1u; break; }
                }
            }
            if (leaf) {                                                           /* 1370 */
                const uint32_t hp = LDH(tbl + 2u * parent);
                const uint32_t sel = bit == 0 ? 1u : ((hp & 0x8000u) ? 1u : 0u);
                const uint32_t lo = LDH(tbl + 2u * (sel + idx) + 2u);
                sym = ((h << 16) | lo) & 0x7FFFFFFFu;
            } else {
                sym = h & 0x7FFFFFFFu;
                used = nb + 1u;
            }
        }
        PASS_END(used, sym);
    }
#undef LDH
}
static void loop_2a(Job* j) { loop_2a_t(j, 0); }
static void loop_2a_odd(Job* j) { loop_2a_t(j, 1); }

/* type 2, flag == 1: 16-bit entries, bit 15 = leaf, the symbol is the leaf halfword & 0x7FFF (lifted loop loc_00001608) */
AINL void loop_2b_t(Job* j, const int odd)
{
    const uint8_t* ls = j->ls;
    const uint32_t mask = mask_of(j->nb), tbl = j->tbl, nb = j->nb;
    const int nz = (int32_t)nb > 0;
    uint32_t i = 0;
#define LDH(a) (odd ? ldh_gen(ls, (a)) : ldh(ls, (a)))
    for (;;) {
        uint32_t sym = 0, used = 1;
        if (nz) {
            uint32_t b = FETCH() & mask;
            uint32_t h = LDH(tbl + 2u * (b & 1u));
            sym = h & 0x7FFFu;
            if (!(h & 0x8000u)) {
                uint32_t d = 0;
                for (;;) {                                                        /* 169C */
                    b = (uint32_t)((int32_t)b >> 1);
                    d += 1u;
                    const uint32_t idx = 2u * h + (b & 1u);
                    if (nb == d) { sym = h & 0x7FFFu; used = nb + 1u; break; }
                    h = LDH(tbl + 2u * idx);
                    if (h & 0x8000u) { used = d + 1u; sym = h & 0x7FFFu; break; }
                }
            }
        }
        PASS_END(used, sym);
    }
#undef LDH
}
static void loop_2b(Job* j) { loop_2b_t(j, 0); }
static void loop_2b_odd(Job* j) { loop_2b_t(j, 1); }

/* type 1, flag != 1: 8-bit entries, bit 7 = leaf; a leaf's symbol is ((leaf byte << 8) | the byte after the entry the leaf rule selects) & 0x7FFF (lifted loops
 * loc_00001430 / 14E0 / 14B0 / 1558) */
static void loop_1a(Job* j)
{
    const uint8_t* ls = j->ls;
    const uint32_t mask = mask_of(j->nb), tbl = j->tbl, nb = j->nb;
    const int nz = (int32_t)nb > 0;
    uint32_t i = 0;
    for (;;) {
        uint32_t sym = 0, used = 1;
        if (nz) {
            uint32_t b = FETCH() & mask;
            uint32_t bit = b & 1u, idx = bit, parent = 0, e = ldb(ls, tbl + bit), d = 0;
            int leaf = (e & 0x80u) != 0;
            if (leaf) {
                used = 1;
            } else {
                for (;;) {                                                        /* 14E0 */
                    b = (uint32_t)((int32_t)b >> 1);
                    parent = e;
                    d += 1u;
                    bit = b & 1u;
                    if (nb == d) break;
                    idx = bit + parent;                                           /* 14B0 */
                    e = ldb(ls, tbl + idx);
                    if (e & 0x80u) { leaf = 1; used = d + 1u; break; }
                }
            }
            if (leaf) {                                                           /* 1558 */
                const uint32_t tp = ldb(ls, tbl + parent);
                const uint32_t sel = bit == 0 ? 1u : ((tp & 0x80u) ? 1u : 0u);
                const uint32_t b2 = ldb(ls, tbl + sel + idx + 1u);
                sym = ((e << 8) | b2) & 0x7FFFu;
            } else {
                sym = e & 0x7FFFu;
                used = nb + 1u;
            }
        }
        PASS_END(used, sym);
    }
}

/* type 1, flag == 1: 8-bit entries, bit 7 = leaf, the symbol is the leaf byte & 0x7F; the child pair of node E at bytes 2E, 2E + 1 (lifted loop loc_00001760) */
static void loop_1b(Job* j)
{
    const uint8_t* ls = j->ls;
    const uint32_t mask = mask_of(j->nb), tbl = j->tbl, nb = j->nb;
    const int nz = (int32_t)nb > 0;
    uint32_t i = 0;
    for (;;) {
        uint32_t sym = 0, used = 1;
        if (nz) {
            uint32_t b = FETCH() & mask;
            uint32_t e = ldb(ls, tbl + (b & 1u));
            sym = e & 127u;
            if (!(e & 0x80u)) {
                uint32_t d = 0;
                for (;;) {                                                        /* 17FC */
                    b = (uint32_t)((int32_t)b >> 1);
                    d += 1u;
                    const uint32_t a = 2u * e + tbl + (b & 1u);
                    if (nb == d) { sym = e & 127u; used = nb + 1u; break; }
                    e = ldb(ls, a);                                               /* 17D8 */
                    if (e & 0x80u) { used = d + 1u; sym = e & 127u; break; }
                }
            }
        }
        PASS_END(used, sym);
    }
}

/* the module's control quadword at code_base + 0x57B0 (the stream window's byte reversal): 04 03 02 01 00 80 80 80 80 80 80 80 80 80 80 80 */
static int ctrl_ok(const uint8_t* ls, uint32_t code_base)
{
    const uint8_t* q = ls + ((code_base + 0x57B0u) & 0x3FFF0u);
    return ld_be32(q) == 0x04030201u && ld_be32(q + 4) == 0x00808080u && ld_be32(q + 8) == 0x80808080u && ld_be32(q + 12) == 0x80808080u;
}

/* the lifted function's work, for any input: r3 = the record, r4 = the state record, r5 = the pass count, r6 = the output pointer */
static void core_1068(spu_context* ctx, uint8_t* ls, uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6)
{
    Job j;
    j.ctx = ctx; j.ls = ls; j.st = r4; j.out = r6; j.count = r5;
    j.nb = ldw(ls, r3 + 12u);
    j.tbl = ldw(ls, r3 + 0x10u);
    const uint32_t type = ldw(ls, r3 + 20u);
    j.s.q14 = spu_ls_read128(ctx, r4 + 0x0u);
    j.s.q15 = spu_ls_read128(ctx, r4 + 0x20u);
    j.s.q17 = spu_ls_read128(ctx, r4 + 0x10u);
    j.ctrl = spu_ls_read128(ctx, ctx->code_base + 0x57B0u);
    j.fast = ctrl_ok(ls, ctx->code_base);
    if (type == 1u) {
        if (ldw(ls, r3 + 24u) == 1u) loop_1b(&j); else loop_1a(&j);
    } else if (type == 2u) {
        const int odd = (int)(j.tbl & 1u);
        if (ldw(ls, r3 + 24u) == 1u) { if (odd) loop_2b_odd(&j); else loop_2b(&j); }
        else { if (odd) loop_2a_odd(&j); else loop_2a(&j); }
    } else {
        loop_z(&j);
    }
}

/* ======================================================================================================================================================== 0xEF0 */
/* One vector (lifted 0xEF0): r3 = the record (its word at +0 = the dimension d, +0x30 = the bits b of a digit, +0x20 .. +0x2C the dequantiser's integer, shift base,
 * scale (an integer converted to a float) and shift), r5 = the destination quadwords, r6 = the symbol, r7 = the shift argument, sp = r1 (the digits go to the lanes
 * the lifted `cwd` of r1 selects).
 * Loop 1 writes ceil(d / 4) quadwords of the symbol's digits (digit k = (symbol >> k b) & (2^b - 1), the shifts one b at a time, arithmetic), loop 2 turns each into
 * ((int)(scale * (float)digit) >>> s) + offset (cflts truncating; s = (r7 - word at +0x2C) & 0x3F, a logical shift right). The two loops are fused unless the
 * quadwords of loop 1 would overwrite the record words the lifted code reads between them: then the lifted order is kept (digits stored, words read, quadwords
 * read back). */
typedef struct { u128 scale, shift, off; } EfParams;

/* the four digits of one quadword of the symbol, digit k in lane (rot + k) & 3 (rot = (r1 >> 2) & 3: the lifted `cwd` of r1 + 4k picks the slot); shn = min(b & 63, 31):
 * the lifted rotma shifts by b & 63 and fills with the sign above 31, which an arithmetic shift by 31 does too */
static inline __attribute__((always_inline)) u128 ef_digits(uint32_t* sym, uint32_t shn, uint32_t mask, const unsigned rot)
{
    uint32_t s = *sym, d[4];
    d[0] = s & mask; s = (uint32_t)((int32_t)s >> shn);
    d[1] = s & mask; s = (uint32_t)((int32_t)s >> shn);
    d[2] = s & mask; s = (uint32_t)((int32_t)s >> shn);
    d[3] = s & mask; s = (uint32_t)((int32_t)s >> shn);
    *sym = s;
    u128 q;
    q._u32[0] = d[(0u - rot) & 3u]; q._u32[1] = d[(1u - rot) & 3u]; q._u32[2] = d[(2u - rot) & 3u]; q._u32[3] = d[(3u - rot) & 3u];
    return q;
}
static inline EfParams ef_params(const uint8_t* ls, uint32_t cb, uint32_t r7arg)
{
    const uint32_t p20 = ldw(ls, cb + 0x20u), p24 = ldw(ls, cb + 0x24u), p28 = ldw(ls, cb + 0x28u), p2c = ldw(ls, cb + 0x2Cu);
    const uint32_t delta = r7arg - p24;
    EfParams p;
    p.scale = spu_csflt(spu_splat_u32(p28), 155);
    p.off = spu_splat_u32((int32_t)delta > 0 ? sar_w(p20, delta) : shl_w(p20, 0u - delta));
    p.shift = spu_splat_u32(p2c - r7arg);
    return p;
}
/* loop 2 on one quadword: the lifted statements (csflt, fm and cflts with the speculation verdict, the lean path when it fails, rotm, a) */
static inline u128 ef_quad(u128 v, const EfParams* p)
{
    spu_spec_acc sa = SPU_SPEC_INIT();
    const u128 f = spu_csflt(v, 155);
    const u128 m = spu_fm_spec(p->scale, f, &sa);
    const u128 z = spu_cflts_spec(m, 173, &sa);
    if (__builtin_expect(SPU_SPEC_OK(sa), 1)) return spu_a(spu_rotm(z, p->shift), p->off);
    return spu_a(spu_rotm(spu_cflts(spu_fm_lean(p->scale, f), 173), p->shift), p->off);
}

static void core_ef0(spu_context* ctx, uint8_t* ls, uint32_t cb, uint32_t dst, uint32_t sym, uint32_t r7arg, uint32_t sp)
{
    const uint32_t dim = ldw(ls, cb), b = ldw(ls, cb + 0x30u);
    const uint32_t t5 = dim + 3u, t3 = (int32_t)t5 > -1 ? t5 : dim + 6u;
    const int32_t n4 = (int32_t)t3 >> 2;
    const uint32_t iters = n4 > 1 ? (uint32_t)n4 : 1u;
    const uint32_t mask = mask_of(b);
    const unsigned rot = (sp >> 2) & 3u;
    const uint32_t shn = (b & 0x3Fu) > 31u ? 31u : (b & 0x3Fu);
    /* the record words read between the loops (the quadwords at +0x20, +0x24, +0x28, +0x2C) against the destination quadwords (iters of them from dst) */
    const uint32_t dlo = dst & 0x3FFF0u;
    const uint32_t qa = (cb + 0x20u) & 0x3FFF0u, qb = (cb + 0x24u) & 0x3FFF0u, qc = (cb + 0x28u) & 0x3FFF0u, qd = (cb + 0x2Cu) & 0x3FFF0u;
    const uint64_t dlen = 16ull * iters;
    const int clash = dlen >= 0x40000u || ovl(dlo, (uint32_t)dlen, qa, 16) || ovl(dlo, (uint32_t)dlen, qb, 16) || ovl(dlo, (uint32_t)dlen, qc, 16) || ovl(dlo, (uint32_t)dlen, qd, 16);
    if (__builtin_expect(!clash, 1)) {
        const EfParams p = ef_params(ls, cb, r7arg);
        if (rot == 0) {
            for (uint32_t j = 0; j < iters; j++) spu_ls_write128(ctx, dst + 16u * j, ef_quad(ef_digits(&sym, shn, mask, 0u), &p));
        } else {
            for (uint32_t j = 0; j < iters; j++) spu_ls_write128(ctx, dst + 16u * j, ef_quad(ef_digits(&sym, shn, mask, rot), &p));
        }
        return;
    }
    for (uint32_t j = 0; j < iters; j++) spu_ls_write128(ctx, dst + 16u * j, ef_digits(&sym, shn, mask, rot));
    const EfParams p = ef_params(ls, cb, r7arg);
    for (uint32_t j = 0; j < iters; j++) spu_ls_write128(ctx, dst + 16u * j, ef_quad(spu_ls_read128(ctx, dst + 16u * j), &p));
}

/* ======================================================================================================================================================== 0x1B78 */
static inline int is_fp_ok(void) { return aud_fp_ok(); }

/* What the lifted call statements leave in the context besides the registers and the store, after the last of their calls: spu_img_restore (the image id the call
 * bracket saved, or the persistent LS-0xA00 module's) and the front case of spu_drain_call (the pending transfer and the drain return address cleared). The call depth
 * ring (a diagnostic of the depth guard) is not reproduced: the drivers make no calls here. */
static inline void calls_done(spu_context* ctx)
{
    ctx->image_id = ctx->module_img_a00 ? ctx->module_img_a00 : ctx->image_id;
    ctx->tramp_fn = 0;
    ctx->drain_ret_pc = 0;
}

/* lifted 0x1B78 (EF0 path): r3 = the record, r4 = the output array, r5 = the stream state record, r6 = n values, r7 = the shift argument. Returns 0 = declined. */
static int run_1b78(spu_context* ctx, unsigned long long* declined, int* why)
{
    uint8_t* const ls = SPU_LS_BASE(ctx);
    const uint32_t cb = ctx->gpr[3]._u32[0], outb = ctx->gpr[4]._u32[0], stp = ctx->gpr[5]._u32[0], n = ctx->gpr[6]._u32[0], r7arg = ctx->gpr[7]._u32[0];
    if (!is_fp_ok()) { declined[0]++; *why = 0; return 0; }
    const uint32_t dim0 = ldw(ls, cb);
    if (dim0 == 0) { declined[1]++; *why = 1; return 0; }
    if (ldw(ls, cb + 28u) != 1u) { declined[2]++; *why = 2; return 0; }
    /* q = n / dim (truncating, signed; the lifted shift-and-subtract division, INT_MIN included: magnitudes divided as unsigned) */
    const int n_nonneg = (int32_t)n >= 0, d_nonneg = (int32_t)dim0 >= 0;
    const uint32_t un = n_nonneg ? n : 0u - n, ud = d_nonneg ? dim0 : 0u - dim0;
    const uint32_t qm = un / ud;
    const uint32_t q = (n_nonneg != d_nonneg) ? 0u - qm : qm;
    const uint32_t sp0 = ctx->gpr[1]._u32[0];
    const uint32_t l18 = sp0 - 224u, sp1 = l18 - ((q << 4) + 16u), tmp = l18 + 32u, symb = sp1 + 32u;
    /* the flag word is read after the spills, the back chain and the symbol decoder have written: they must not have touched it */
    const uint32_t fq = (cb + 28u) & 0x3FFF0u;
    const uint32_t nsym = (int32_t)q > 1 ? q : 1u;
    if (ovl(fq, 16, (sp0 - 0xE0u) & 0x3FFF0u, 0x100u) || ovl(fq, 16, sp1 & 0x3FFF0u, 16) || ovl(fq, 16, stp & 0x3FFF0u, 0x40u) ||
        nsym >= 0x10000u || ovl(fq, 16, symb & 0x3FFF0u, 4u * nsym + 32u)) { declined[3]++; *why = 3; return 0; }
    /* the spills, in the lifted order */
    spu_ls_write128(ctx, sp0 - 0x50u, ctx->gpr[84]);
    spu_ls_write128(ctx, sp0 - 0x60u, ctx->gpr[85]);
    spu_ls_write128(ctx, sp0 - 0x70u, ctx->gpr[86]);
    spu_ls_write128(ctx, sp0 - 0x80u, ctx->gpr[87]);
    spu_ls_write128(ctx, sp0 - 0x10u, ctx->gpr[80]);
    spu_ls_write128(ctx, sp0 - 0x20u, ctx->gpr[81]);
    spu_ls_write128(ctx, sp0 - 0x30u, ctx->gpr[82]);
    spu_ls_write128(ctx, sp0 - 0x40u, ctx->gpr[83]);
    spu_ls_write128(ctx, sp0 - 0xA0u, ctx->gpr[127]);
    spu_ls_write128(ctx, sp0 + 0x10u, ctx->gpr[0]);
    spu_ls_write128(ctx, sp0 - 0x90u, ctx->gpr[126]);
    spu_ls_write128(ctx, sp0 - 0xE0u, ctx->gpr[1]);
    spu_ls_write128(ctx, sp1 + 0x0u, spu_ls_read128(ctx, l18 + 0x0u));          /* the back chain: the quadword just stored at sp0 - 0xE0, copied to the new frame */
    core_1068(ctx, ls, cb, stp, q, symb);
    /* the vectors: one symbol, one 0xEF0, `dimension` words added into the output */
    uint32_t r80 = 0, r81 = 0, r82 = symb;
    for (;;) {
        const uint32_t sym = ldw(ls, r82);
        r82 += 4u;
        core_ef0(ctx, ls, cb, tmp, sym, r7arg, sp1);
        uint32_t d = outb + r80, s = tmp;
        const uint32_t dim = ldw(ls, cb);
        uint32_t i = 0;
        for (;;) {
            i += 1u;
            r81 += 1u;
            r80 += 4u;
            const uint32_t a = ldw(ls, d), c = ldw(ls, s);
            stw(ls, d, a + c);
            d += 4u; s += 4u;
            if (!((int32_t)dim > (int32_t)i)) break;
        }
        if (!((int32_t)n > (int32_t)r81)) break;
    }
    /* the epilogue: r1 back from the frame's back chain, then the registers the prologue spilled, from the new r1 */
    ctx->gpr[1] = spu_ls_read128(ctx, sp1 + 0x0u);
    const uint32_t nsp = ctx->gpr[1]._u32[0];
    ctx->gpr[0] = spu_ls_read128(ctx, nsp + 0x10u);
    ctx->gpr[80] = spu_ls_read128(ctx, nsp - 0x10u);
    ctx->gpr[81] = spu_ls_read128(ctx, nsp - 0x20u);
    ctx->gpr[82] = spu_ls_read128(ctx, nsp - 0x30u);
    ctx->gpr[83] = spu_ls_read128(ctx, nsp - 0x40u);
    ctx->gpr[84] = spu_ls_read128(ctx, nsp - 0x50u);
    ctx->gpr[85] = spu_ls_read128(ctx, nsp - 0x60u);
    ctx->gpr[86] = spu_ls_read128(ctx, nsp - 0x70u);
    ctx->gpr[87] = spu_ls_read128(ctx, nsp - 0x80u);
    ctx->gpr[126] = spu_ls_read128(ctx, nsp - 0x90u);
    ctx->gpr[127] = spu_ls_read128(ctx, nsp - 0xA0u);
    calls_done(ctx);
    return 1;
}

/* lifted 0x1888 (EF0 path): the same driver for a two-channel output: r3 = the record, r4 = a table of two output pointers (words at +0 and +4), r5 = the first position,
 * r6 and r8 = the factors of the value count n (the low 32 bits of r8 * r6: the lifted mpyh / mpyu sum), r7 = the stream state record, r9 = the shift argument. The loop adds
 * element i of each vector into channel (i & 1)'s array at word position r80, which advances after every odd element; it ends once r80 reaches r8 + r5. */
static int run_1888(spu_context* ctx, unsigned long long* declined, int* why)
{
    uint8_t* const ls = SPU_LS_BASE(ctx);
    const uint32_t cb = ctx->gpr[3]._u32[0], tab = ctx->gpr[4]._u32[0], pos0 = ctx->gpr[5]._u32[0], f6 = ctx->gpr[6]._u32[0], stp = ctx->gpr[7]._u32[0], f8 = ctx->gpr[8]._u32[0], r9arg = ctx->gpr[9]._u32[0];
    if (!is_fp_ok()) { declined[0]++; *why = 0; return 0; }
    const uint32_t dim0 = ldw(ls, cb);
    if (dim0 == 0) { declined[1]++; *why = 1; return 0; }
    if (ldw(ls, cb + 28u) != 1u) { declined[2]++; *why = 2; return 0; }
    const uint32_t n = f8 * f6;                                          /* mpyh + mpyh + mpyu: the low 32 bits of the product */
    const uint32_t endp = f8 + pos0;                                     /* r86 */
    const int n_nonneg = (int32_t)n >= 0, d_nonneg = (int32_t)dim0 >= 0;
    const uint32_t un = n_nonneg ? n : 0u - n, ud = d_nonneg ? dim0 : 0u - dim0;
    const uint32_t qm = un / ud;
    const uint32_t q = (n_nonneg != d_nonneg) ? 0u - qm : qm;
    const uint32_t sp0 = ctx->gpr[1]._u32[0];
    const uint32_t m256 = sp0 - 256u, spn = m256 - ((q << 4) + 16u), tmpb = m256 + 32u, symq = spn + 32u;
    const uint32_t fq = (cb + 28u) & 0x3FFF0u;
    const uint32_t nsy = (int32_t)q > 1 ? q : 1u;
    if (ovl(fq, 16, (sp0 - 0x100u) & 0x3FFF0u, 0x120u) || ovl(fq, 16, spn & 0x3FFF0u, 16) || ovl(fq, 16, stp & 0x3FFF0u, 0x40u) ||
        nsy >= 0x10000u || ovl(fq, 16, symq & 0x3FFF0u, 4u * nsy + 32u)) { declined[3]++; *why = 3; return 0; }
    spu_ls_write128(ctx, sp0 - 0x10u, ctx->gpr[80]);
    spu_ls_write128(ctx, sp0 - 0x30u, ctx->gpr[82]);
    spu_ls_write128(ctx, sp0 - 0x80u, ctx->gpr[87]);
    spu_ls_write128(ctx, sp0 - 0x90u, ctx->gpr[88]);
    spu_ls_write128(ctx, sp0 - 0x70u, ctx->gpr[86]);
    spu_ls_write128(ctx, sp0 - 0x20u, ctx->gpr[81]);
    spu_ls_write128(ctx, sp0 - 0x40u, ctx->gpr[83]);
    spu_ls_write128(ctx, sp0 - 0x50u, ctx->gpr[84]);
    spu_ls_write128(ctx, sp0 - 0xC0u, ctx->gpr[127]);
    spu_ls_write128(ctx, sp0 + 0x10u, ctx->gpr[0]);
    spu_ls_write128(ctx, sp0 - 0x60u, ctx->gpr[85]);
    spu_ls_write128(ctx, sp0 - 0xA0u, ctx->gpr[89]);
    spu_ls_write128(ctx, sp0 - 0xB0u, ctx->gpr[126]);
    spu_ls_write128(ctx, sp0 - 0x100u, ctx->gpr[1]);
    spu_ls_write128(ctx, spn + 0x0u, spu_ls_read128(ctx, m256 + 0x0u));          /* the back chain */
    core_1068(ctx, ls, cb, stp, q, symq);
    uint32_t r80 = pos0, r81 = 0, r82 = symq;
    for (;;) {
        const uint32_t sym = ldw(ls, r82);
        r82 += 4u;
        core_ef0(ctx, ls, cb, tmpb, sym, r9arg, spn);
        const uint32_t dim = ldw(ls, cb);
        uint32_t src = tmpb, i = 0;
        for (;;) {
            i += 1u;
            const uint32_t s = ldw(ls, src);
            const uint32_t tv = ldw(ls, tab + 4u * r81);                       /* the output pointer of this channel */
            const uint32_t addr = (r80 << 2) + tv;
            const uint32_t cur = ldw(ls, addr);
            stw(ls, addr, cur + s);
            r80 += r81;
            r81 = (r81 + 1u) & 1u;
            src += 4u;
            if (!((int32_t)dim > (int32_t)i)) break;
        }
        if (!((int32_t)endp > (int32_t)r80)) break;
    }
    ctx->gpr[1] = spu_ls_read128(ctx, spn + 0x0u);
    const uint32_t nsp = ctx->gpr[1]._u32[0];
    ctx->gpr[0] = spu_ls_read128(ctx, nsp + 0x10u);
    ctx->gpr[80] = spu_ls_read128(ctx, nsp - 0x10u);
    ctx->gpr[81] = spu_ls_read128(ctx, nsp - 0x20u);
    ctx->gpr[82] = spu_ls_read128(ctx, nsp - 0x30u);
    ctx->gpr[83] = spu_ls_read128(ctx, nsp - 0x40u);
    ctx->gpr[84] = spu_ls_read128(ctx, nsp - 0x50u);
    ctx->gpr[85] = spu_ls_read128(ctx, nsp - 0x60u);
    ctx->gpr[86] = spu_ls_read128(ctx, nsp - 0x70u);
    ctx->gpr[87] = spu_ls_read128(ctx, nsp - 0x80u);
    ctx->gpr[88] = spu_ls_read128(ctx, nsp - 0x90u);
    ctx->gpr[89] = spu_ls_read128(ctx, nsp - 0xA0u);
    ctx->gpr[126] = spu_ls_read128(ctx, nsp - 0xB0u);
    ctx->gpr[127] = spu_ls_read128(ctx, nsp - 0xC0u);
    calls_done(ctx);
    return 1;
}

/* ======================================================================================================================================================== the hooks */
enum { F_1068 = 0, F_EF0, F_1B78, F_1888, F_N };
enum { DECL_MAX = 4 };
typedef struct { unsigned long long calls, native, declined[DECL_MAX], cmp, bad, unver; } Stat;
static _Thread_local Stat t_st[F_N];              /* per thread: the audio SPURS thread runs these; no shared counter is written per call */
static int s_mode[F_N] = { -1, -1, -1, -1 };
static AudLog s_log, s_first[F_N];
static _Thread_local int t_in_check;              /* the check run is inside the lifted function: its own head hook must stand aside */
void aud_bits_reset(void) { t_in_check = 0; }     /* (the replay test, after it abandoned a hung lifted run) */

/* the check run's windows: the quadwords a function can write (the lifted functions' only store sites), kept as (quad address, 16 bytes) lists */
#define CHK_MAXQ 4096u
typedef struct { uint32_t n; uint32_t a[CHK_MAXQ]; uint8_t pre[CHK_MAXQ * 16], post[CHK_MAXQ * 16]; } Chk;
static _Thread_local Chk* t_chk;
static int chk_range(Chk* c, uint32_t addr, uint64_t len)       /* the quadwords covering len bytes from addr (circular); 0 = does not fit */
{
    if (len == 0) return 1;
    const uint32_t first = addr & 0x3FFF0u;
    const uint64_t nq = (((uint64_t)(addr & 15u) + len) + 15u) >> 4;
    if (nq > CHK_MAXQ || c->n + nq > CHK_MAXQ) return 0;
    for (uint64_t k = 0; k < nq; k++) c->a[c->n++] = (first + 16u * (uint32_t)k) & 0x3FFF0u;
    return 1;
}
static int win_1068(spu_context* ctx, Chk* c)
{
    const uint32_t st = ctx->gpr[4]._u32[0], out = ctx->gpr[6]._u32[0], cnt = ctx->gpr[5]._u32[0];
    const uint64_t n = (int32_t)cnt > 0 ? cnt : 1u;
    return chk_range(c, st, 0x30) && chk_range(c, out, 4 * n);
}
static int win_ef0(spu_context* ctx, Chk* c)
{
    const uint8_t* ls = SPU_LS_BASE(ctx);
    const uint32_t dim = ldw(ls, ctx->gpr[3]._u32[0]), t5 = dim + 3u, t3 = (int32_t)t5 > -1 ? t5 : dim + 6u;
    const int32_t n4 = (int32_t)t3 >> 2;
    return chk_range(c, ctx->gpr[5]._u32[0], 16ull * (n4 > 1 ? (uint32_t)n4 : 1u));
}
static int win_1b78(spu_context* ctx, Chk* c)
{
    const uint8_t* ls = SPU_LS_BASE(ctx);
    const uint32_t cb = ctx->gpr[3]._u32[0], outb = ctx->gpr[4]._u32[0], stp = ctx->gpr[5]._u32[0], n = ctx->gpr[6]._u32[0], sp0 = ctx->gpr[1]._u32[0];
    const uint32_t dim = ldw(ls, cb);
    if (dim == 0) return 1;                                   /* declined by the native */
    const int nn = (int32_t)n >= 0, dn = (int32_t)dim >= 0;
    const uint32_t q = (nn != dn) ? 0u - (nn ? n : 0u - n) / (dn ? dim : 0u - dim) : (nn ? n : 0u - n) / (dn ? dim : 0u - dim);
    const uint32_t l18 = sp0 - 224u, sp1 = l18 - ((q << 4) + 16u);
    const uint64_t nsym = (int32_t)q > 1 ? q : 1u;
    const uint64_t tot = (uint64_t)((int32_t)n > 0 ? n : 1u) + dim + 4;       /* output words: at least n, at most n + dim */
    const uint64_t n4 = ((uint64_t)dim + 6) >> 2;
    return chk_range(c, sp0 - 0xE0u, 0x100) && chk_range(c, sp1, 16) && chk_range(c, stp, 0x30) && chk_range(c, sp1 + 32u, 4 * nsym) &&
           chk_range(c, l18 + 32u, 16 * (n4 > 0 ? n4 : 1)) && chk_range(c, outb, 4 * tot);
}

static int win_1888(spu_context* ctx, Chk* c)
{
    const uint8_t* ls = SPU_LS_BASE(ctx);
    const uint32_t cb = ctx->gpr[3]._u32[0], tab = ctx->gpr[4]._u32[0], pos0 = ctx->gpr[5]._u32[0], f6 = ctx->gpr[6]._u32[0], stp = ctx->gpr[7]._u32[0], f8 = ctx->gpr[8]._u32[0], sp0 = ctx->gpr[1]._u32[0];
    const uint32_t dim = ldw(ls, cb);
    if (dim == 0) return 1;                                   /* declined by the native */
    const uint32_t n = f8 * f6;
    const int nn = (int32_t)n >= 0, dn = (int32_t)dim >= 0;
    const uint32_t qm = (nn ? n : 0u - n) / (dn ? dim : 0u - dim), q = (nn != dn) ? 0u - qm : qm;
    const uint32_t m256 = sp0 - 256u, spn = m256 - ((q << 4) + 16u);
    const uint64_t nsym = (int32_t)q > 1 ? q : 1u;
    const uint64_t n4 = ((uint64_t)dim + 6) >> 2;
    const uint64_t span = 4ull * ((uint64_t)f8 + 6u + dim);                   /* the positions r80 .. r8 + r5 (+ one vector's worth), four bytes each, per channel */
    return chk_range(c, sp0 - 0x100u, 0x120) && chk_range(c, spn, 16) && chk_range(c, stp, 0x30) && chk_range(c, spn + 32u, 4 * nsym) &&
           chk_range(c, m256 + 32u, 16 * (n4 > 0 ? n4 : 1)) && chk_range(c, ldw(ls, tab) + 4u * pos0, span) && chk_range(c, ldw(ls, tab + 4u) + 4u * pos0, span);
}

typedef struct { const char* name; uint32_t addr; const char* sha; const char* why[DECL_MAX]; int (*win)(spu_context*, Chk*); void (*lifted)(spu_context*); } FnInfo;
static const FnInfo k_fn[F_N] = {
    { "BIT1068", 0x1068u, AUD_BIT1068_SHA, { "-", "-", "-", "-" }, win_1068, relocmod_008f7300_spu_func_00001068 },
    { "BITEF0", 0x0EF0u, AUD_BITEF0_SHA, { "fpcr", "-", "-", "-" }, win_ef0, relocmod_008f7300_spu_func_00000EF0 },
    { "BIT1B78", 0x1B78u, AUD_BIT1B78_SHA, { "fpcr", "dimension 0", "flag not 1", "aliasing" }, win_1b78, relocmod_008f7300_spu_func_00001B78 },
    { "BIT1888", 0x1888u, AUD_BIT1888_SHA, { "fpcr", "dimension 0", "flag not 1", "aliasing" }, win_1888, relocmod_008f7300_spu_func_00001888 },
};

static int run_fn(int f, spu_context* ctx, unsigned long long* declined)
{
    if (f == F_1068) {
        core_1068(ctx, SPU_LS_BASE(ctx), ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0], ctx->gpr[6]._u32[0]);
        return 1;
    }
    if (f == F_EF0) {
        if (!is_fp_ok()) { declined[0]++; return 0; }
        core_ef0(ctx, SPU_LS_BASE(ctx), ctx->gpr[3]._u32[0], ctx->gpr[5]._u32[0], ctx->gpr[6]._u32[0], ctx->gpr[7]._u32[0], ctx->gpr[1]._u32[0]);
        return 1;
    }
    int why = 0;
    return f == F_1B78 ? run_1b78(ctx, declined, &why) : run_1888(ctx, declined, &why);
}

static void stats(void)
{
    fprintf(stderr, "[aud-bits] 10s stats (this thread):");
    for (int f = 0; f < F_N; f++) {
        const Stat* st = &t_st[f];
        if (!st->calls) continue;
        fprintf(stderr, " | 0x%X: %llu calls, native %llu, declined %llu (", k_fn[f].addr, st->calls, st->native, st->calls - st->native);
        for (int d = 0; d < DECL_MAX; d++) if (k_fn[f].why[d][0] != '-') fprintf(stderr, "%s%s %llu", d ? ", " : "", k_fn[f].why[d], st->declined[d]);
        fputc(')', stderr);
        if (s_mode[f] == 2) fprintf(stderr, ", check: compared %llu, differ %llu, unverified %llu", st->cmp, st->bad, st->unver);
    }
    fputc('\n', stderr);
}

static int env_mode(const char* name)
{
    const char* e = getenv(name);
    return e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : -1;
}

static int bits_mode(int f)
{
    int m = __atomic_load_n(&s_mode[f], __ATOMIC_ACQUIRE);
    if (__builtin_expect(m < 0, 0)) {
        char var[48];
        snprintf(var, sizeof var, "PS3_NATIVE_AUD_%s", k_fn[f].name);
        m = env_mode(var);
        if (m < 0) m = env_mode("PS3_NATIVE_AUD_BITS");
        if (m < 0) m = aud_mode_from_env("BITS");
        int unset = -1;
        if (__atomic_compare_exchange_n(&s_mode[f], &unset, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            fprintf(stderr, "[aud-bits] native audio decoder function 0x%X, whole function (image %u, lift digest %s): %s\n", k_fn[f].addr, BITS_IMAGE, k_fn[f].sha,
                    m == 2 ? "check run against the lifted function" : m ? "on" : "off");
    }
    return m;
}

static inline int bits_hook(int f, spu_context* ctx)
{
    if (__builtin_expect(t_in_check, 0)) return 0;           /* (the lifted function a check run called from here) */
    const int m = bits_mode(f);
    if (!m) return 0;
    Stat* st = &t_st[f];
    st->calls++;
    if (aud_stats_due(&s_log, t_st[0].calls + t_st[1].calls + t_st[2].calls + t_st[3].calls)) stats();
    if (__builtin_expect(m == 2, 0)) {
        if (!t_chk && !(t_chk = (Chk*)malloc(sizeof(Chk)))) return 0;
        Chk* c = t_chk;
        c->n = 0;
        if (!k_fn[f].win(ctx, c)) { st->unver++; return 0; }
        uint8_t* const ls = SPU_LS_BASE(ctx);
        for (uint32_t k = 0; k < c->n; k++) memcpy(c->pre + 16u * k, ls + c->a[k], 16);
        u128 keep[128];
        memcpy(keep, ctx->gpr, sizeof keep);
        if (!run_fn(f, ctx, st->declined)) return 0;          /* declined: nothing was written; the lifted function runs by itself */
        for (uint32_t k = 0; k < c->n; k++) memcpy(c->post + 16u * k, ls + c->a[k], 16);
        u128 mine[128];
        memcpy(mine, ctx->gpr, sizeof mine);
        for (uint32_t k = c->n; k-- > 0;) memcpy(ls + c->a[k], c->pre + 16u * k, 16);      /* (in reverse: a quadword listed twice ends as its first pre-image) */
        memcpy(ctx->gpr, keep, sizeof keep);
        t_in_check = 1;
        k_fn[f].lifted(ctx);
        t_in_check = 0;
        int bad = 0;
        for (uint32_t k = 0; k < c->n; k++) bad |= memcmp(ls + c->a[k], c->post + 16u * k, 16) != 0;
        const int reg_bad = memcmp(&ctx->gpr[0], &mine[0], 32) != 0 || memcmp(&ctx->gpr[80], &mine[80], 16 * 48) != 0;   /* r0, r1, r80..r127 */
        st->cmp++;
        if (st->cmp == 1) fprintf(stderr, "[aud-bits] first check run of 0x%X: native and lifted function compared (the quadwords it writes, r0 r1 r80..r127)\n", k_fn[f].addr);
        if (bad || reg_bad) {
            const unsigned long long nb = ++st->bad;
            if (nb <= 12) fprintf(stderr, "[aud-bits] check DIFFER 0x%X #%llu: local store %s, registers %s\n", k_fn[f].addr, nb, bad ? "differs" : "same", reg_bad ? "differ" : "same");
        }
        return 1;                                             /* (the lifted function has run: the caller's SPU_RET is a second, identical, return) */
    }
    if (!run_fn(f, ctx, st->declined)) return 0;
    st->native++;
    if (aud_first_run(&s_first[f])) fprintf(stderr, "[aud-bits] first native run: whole function 0x%X (r3 0x%X, r4 0x%X, r5 0x%X, r6 0x%X)\n", k_fn[f].addr,
                                            ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0], ctx->gpr[6]._u32[0]);
    return 1;
}

int aud_bits_hook_1068(spu_context* ctx) { return bits_hook(F_1068, ctx); }
int aud_bits_hook_ef0(spu_context* ctx) { return bits_hook(F_EF0, ctx); }
int aud_bits_hook_1b78(spu_context* ctx) { return bits_hook(F_1B78, ctx); }
int aud_bits_hook_1888(spu_context* ctx) { return bits_hook(F_1888, ctx); }

__attribute__((constructor)) static void aud_bits_register(void)
{
    spu_native_register((int)BITS_IMAGE, k_fn[F_1068].addr, aud_bits_hook_1068);
    spu_native_register((int)BITS_IMAGE, k_fn[F_EF0].addr, aud_bits_hook_ef0);
    spu_native_register((int)BITS_IMAGE, k_fn[F_1B78].addr, aud_bits_hook_1b78);
    spu_native_register((int)BITS_IMAGE, k_fn[F_1888].addr, aud_bits_hook_1888);
}
