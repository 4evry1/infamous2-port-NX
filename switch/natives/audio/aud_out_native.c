/* aud_out_native.c -- inFAMOUS 2 (BCES01143): the audio decoder's sample output function 0x4398 of relocmod_008f7300 (image 314), natively.
 * Switch build only (switch/natives/audio/); written for this port, not derived from another project.
 *
 * What it is (hz-0.154 profile of run 112: 1.84 ms of the audio SPU thread's 67 ms per frame in a fight). The function turns the decoder's float samples into 16-bit samples:
 * twelve arguments (r3..r14: two window boundaries, two flags, source / destination pointers, an offset, a channel stride, two counts) are turned by a ~55-statement preamble into
 * window lengths and pointers, then four loops (loc_000044D8 / 45F8 / 4728 / 4858: ~70-90 statements each) run four floats per pass: scale by a module constant, (for the
 * two overlap windows: a second source, two word shuffles with module control quadwords, a fused multiply-add / subtract), clamp to [-32768, 32767] with two compare + select
 * pairs, truncate to integers (cflts) and store the four low halfwords at four positions of the output, 2 x stride bytes apart (the lifted code makes each store a quadword
 * read, a `shufb` with a `chd` / `chx` control, a quadword write: ~25 instructions a sample, the four loops are 70..90 statements of ~4 instructions each per four samples).
 *
 * What the native is. A WHOLE-FUNCTION native, one hook at the function's head (patch_lifted.py out4398): `if (spu_native_entry(ctx, 0x4398u)) { SPU_RET(ctx); }`. Its straight-line
 * part (gen/aud_out_4398.inc, made by gen_out.py from the lifted function) is the lifted statements text for text with the registers in locals: the preamble and the short
 * pieces between the loops run on the engine's own helpers. The four loops are replaced by hand-written functions (below) that do what the lifted loop does, as follows:
 *   - the float chain is the lifted one on the engine's quadword helpers (fm / fma / fms with the speculation verdict and the exact lean path behind it, the two fcgt + selb
 *     clamps, cflts), the constants are the module's quadwords read where the lifted code reads them;
 *   - the two shuffles by module control quadwords are lane permutations (SHUFW): the hook checks at every call that the three control quadwords (code_base + 0x57F0, 0x5800,
 *     0x5810) hold the bytes the permutations were derived from and declines otherwise;
 *   - the pointers and the loop counter are word-0 scalars (every address, every compare of the loop reads word 0 only); the registers the straight-line code reads after the
 *     loop (liveness over the lifted function: loop A r17 r22, B r13 r15 r19 r22 r24, C r19 r20, D none) are brought up to date as the lifted loop leaves them in ALL FOUR lanes,
 *     by closed forms (each is an additive recurrence: lane k + n times the lane's increment);
 *   - the four halfword stores of a pass are direct stores of the low 16 bits of the lane at (address & ~1): a lifted store is the read-modify-write of its quadword with the
 *     halfword inserted (chd / chx place it at address & 0xE), and the order of the four stores and of the reads is the lifted one (the quadword of the first store is read before
 *     the pass's first store, the others after the stores before them), so a destination that overlaps a source or another destination position gives the lifted result.
 *
 * Contract (engine/runtime/spu/spu_channels.c): the local store is the lifted one; the function writes r2..r79 only, no caller reads a register of that range after the call
 * (tools/liveness.py of the 2026-11-27 aud-dec2 report: the two call sites, 0x21D0 and its chunk copy 0x2258, read none), so the native leaves them alone.
 *
 * What it declines (before anything is written): a FPCR other than round-toward-zero + flush-to-zero; a control quadword of the module that is not the one the permutations
 * were derived from.
 *
 * PS3_NATIVE_AUD / PS3_NATIVE_AUD_OUT4398: 1 (default) on, 0 off, 2 a check run: the native runs with its halfword stores logged (old value, address), the logged stores are undone, the
 * lifted function runs (a flag makes its own head hook stand aside), and every halfword the native stored and the whole range between the lowest and the highest of them are compared
 * (a few kilobytes at most, never the whole store). A stats line every 10 s per thread and a line at the first native run. PS3_SPU_NATIVE=0 turns every native off. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_context.h"
#include "spu_helpers.h"
#include "aud_common.h"
#include "aud_float.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));

#define OUT_IMAGE 314u               /* relocmod_008f7300 in relocmods_register.c (lift_post.py checks it) */
#define AUD_OUT4398_SHA "931433aed014aa6f"   /* funcgen.py digest of the lifted function's statements (478): patch_lifted.py checks it */

void relocmod_008f7300_spu_func_00004398(spu_context* ctx);

#define LSM 0x3FFFFu

typedef uint32_t v4u __attribute__((vector_size(16)));
static inline v4u v_of(u128 x) { v4u v; memcpy(&v, &x, 16); return v; }
static inline u128 u_of(v4u v) { u128 x; memcpy(&x, &v, 16); return x; }
#define SHUFW(a, b, i0, i1, i2, i3) u_of(__builtin_shufflevector(v_of(a), v_of(b), (i0), (i1), (i2), (i3)))   /* lanes 0..3 = a, 4..7 = b */

/* ---- the check run's log of halfword stores ---------------------------------------------------------------------------------------------------------- */
#define REC_MAX 65536u
typedef struct { uint32_t n, over, lo, hi; uint32_t addr[REC_MAX]; uint16_t old[REC_MAX]; } Rec;
static _Thread_local Rec* t_rec;

/* one halfword store: the low 16 bits of v at (a & ~1): what the lifted `lq` + `shufb` by a chd / chx control + `stq` leaves in the local store */
static inline __attribute__((always_inline)) void hs(uint8_t* ls, uint32_t a, uint32_t v, const int rec)
{
    uint8_t* const p = ls + (a & (LSM - 1u));
    if (__builtin_expect(rec, 0)) {
        Rec* r = t_rec;
        if (r->n < REC_MAX) { r->addr[r->n] = a & (LSM - 1u); memcpy(&r->old[r->n], p, 2); r->n++; } else r->over = 1;
        if ((a & (LSM - 1u)) < r->lo) r->lo = a & (LSM - 1u);
        if ((a & (LSM - 1u)) > r->hi) r->hi = a & (LSM - 1u);
    }
    const uint16_t w = __builtin_bswap16((uint16_t)v);
    memcpy(p, &w, 2);
}

/* lane k of v plus n times lane k of inc (the closed form of `n passes of v = a(v, inc)`) */
static inline u128 lanes_madd(u128 v, u128 inc, uint32_t n)
{
    u128 r;
    for (int k = 0; k < 4; k++) r._u32[k] = v._u32[k] + n * inc._u32[k];
    return r;
}

/* the clamp and conversion tail the loops A, B, C, D share: min / max with the two bound quadwords by the SPU float compare + select, then cflts */
#define CLAMP(m_, lo_, hi_, g_, c_, h_, d_) \
    const u128 g_ = spu_fcgt_lean((m_), (lo_)); const u128 c_ = spu_selb((lo_), (m_), g_); const u128 h_ = spu_fcgt_lean(c_, (hi_)); const u128 d_ = spu_selb(c_, (hi_), h_)

/* loop A (lifted loc_000044D8): one source quadword a pass, going down from r17 while r17 > r26 */
static inline __attribute__((always_inline)) void aud_out_loop_a(spu_context* ctx, u128* R, const int rec)
{
    uint8_t* const ls = SPU_LS_BASE(ctx);
    uint32_t p17 = R[17]._u32[0], p15 = R[15]._u32[0], p22 = R[22]._u32[0];
    const uint32_t p26 = R[26]._u32[0], p18 = R[18]._u32[0], p21 = R[21]._u32[0], p16 = R[16]._u32[0], p23 = R[23]._u32[0], p24 = R[24]._u32[0];
    const u128 k29 = R[29], k28 = R[28], k27 = R[27];
    uint32_t n = 0;
    int more;
    do {
        p17 -= 16u;
        const uint32_t a63 = p24 + p22;
        more = p17 > p26;
        const u128 x = spu_ls_read128(ctx, p17);
        spu_spec_acc sa = SPU_SPEC_INIT();
        u128 m = spu_fm_spec(k29, x, &sa);
        CLAMP(m, k28, k27, g, c, h, d);
        u128 v = spu_cflts_spec(d, 173, &sa);
        if (__builtin_expect(!SPU_SPEC_OK(sa), 0)) {
            m = spu_fm_lean(k29, x);
            CLAMP(m, k28, k27, g2, c2, h2, d2);
            v = spu_cflts(d2, 173);
        }
        hs(ls, p15, v._u32[3], rec);
        hs(ls, p15 + p18, v._u32[2], rec);
        hs(ls, p15 + p21, v._u32[1], rec);
        p15 += p23;
        hs(ls, p16 + a63, v._u32[0], rec);
        p22 += p23;
        n++;
    } while (more);
    R[17] = spu_ai(R[17], (int32_t)(0u - 16u * n));
    R[22] = lanes_madd(R[22], R[23], n);
}

/* loop B (lifted loc_000045F8): two source windows, a fused multiply-add, four sources' quadwords a pass */
static inline __attribute__((always_inline)) void aud_out_loop_b(spu_context* ctx, u128* R, const int rec)
{
    uint8_t* const ls = SPU_LS_BASE(ctx);
    uint32_t p15 = R[15]._u32[0], p19 = R[19]._u32[0], p24 = R[24]._u32[0], p22 = R[22]._u32[0], p13 = R[13]._u32[0];
    const uint32_t p16 = R[16]._u32[0], p17 = R[17]._u32[0], p18 = R[18]._u32[0], p21 = R[21]._u32[0], p23 = R[23]._u32[0], p28 = R[28]._u32[0];
    const u128 k32 = R[32], k29 = R[29], k27 = R[27], k26 = R[26];                 /* (the control quadwords r30 / r31 are the lane permutations below) */
    uint32_t n = 0;
    int more;
    do {
        p15 -= 16u;
        const u128 q65 = spu_ls_read128(ctx, p19 - 0x10u);
        p24 -= 16u;
        const u128 q63 = spu_ls_read128(ctx, p22);
        p19 -= 32u;
        const u128 q67 = spu_ls_read128(ctx, p15);
        const uint32_t a39 = p16 + p13;
        const u128 q68 = spu_ls_read128(ctx, p24);
        more = p15 > p28;
        const u128 q66 = spu_ls_read128(ctx, p19);
        p22 += 16u;
        const u128 r62 = SHUFW(q65, q66, 2, 0, 6, 4);                              /* shufb by the control quadword 0x57F0 */
        spu_spec_acc sa = SPU_SPEC_INIT();
        const u128 r64 = spu_fm_spec(q67, q68, &sa);
        const u128 r61 = SHUFW(r64, k32, 3, 2, 1, 0);                              /* shufb by the control quadword 0x5810 */
        const u128 r60 = spu_fma_spec(q63, r62, r61, &sa);
        u128 r59 = spu_fm_spec(r60, k29, &sa);
        CLAMP(r59, k27, k26, g, c, h, d);
        u128 v = spu_cflts_spec(d, 173, &sa);
        if (__builtin_expect(!SPU_SPEC_OK(sa), 0)) {
            const u128 l64 = spu_fm_lean(q67, q68);
            const u128 l61 = SHUFW(l64, k32, 3, 2, 1, 0);
            const u128 l60 = spu_fma_lean(q63, r62, l61);
            r59 = spu_fm_lean(l60, k29);
            CLAMP(r59, k27, k26, g2, c2, h2, d2);
            v = spu_cflts(d2, 173);
        }
        hs(ls, p13 + p16, v._u32[0], rec);
        p13 += p23;
        hs(ls, p17 + a39, v._u32[1], rec);
        hs(ls, p21 + a39, v._u32[2], rec);
        hs(ls, p18 + a39, v._u32[3], rec);
        n++;
    } while (more);
    R[13] = lanes_madd(R[13], R[23], n);
    R[15] = spu_ai(R[15], (int32_t)(0u - 16u * n));
    R[19] = spu_ai(R[19], (int32_t)(0u - 32u * n));
    R[22] = spu_ai(R[22], (int32_t)(16u * n));
    R[24] = spu_ai(R[24], (int32_t)(0u - 16u * n));
}

/* loop C (lifted loc_00004728): the same with a fused multiply-subtract, going up */
static inline __attribute__((always_inline)) void aud_out_loop_c(spu_context* ctx, u128* R, const int rec)
{
    uint8_t* const ls = SPU_LS_BASE(ctx);
    uint32_t p22 = R[22]._u32[0], p19 = R[19]._u32[0], p20 = R[20]._u32[0], p23 = R[23]._u32[0], p17 = R[17]._u32[0], p15 = R[15]._u32[0];
    const uint32_t p26 = R[26]._u32[0], p25 = R[25]._u32[0], p28 = R[28]._u32[0], p16 = R[16]._u32[0], p18 = R[18]._u32[0], p21 = R[21]._u32[0];
    const u128 k34 = R[34], k31 = R[31], k29 = R[29], k27 = R[27];
    uint32_t n = 0;
    int more;
    do {
        p22 -= 16u;
        const u128 q57 = spu_ls_read128(ctx, p19 + 0x10u);
        const uint32_t a71 = p26 + p20;
        const u128 q56 = spu_ls_read128(ctx, p19);
        p20 += p25;
        const u128 q53 = spu_ls_read128(ctx, p23);
        p19 += 32u;
        const u128 q55 = spu_ls_read128(ctx, p22);
        p23 += 16u;
        const u128 q52 = spu_ls_read128(ctx, p17);
        p17 += 16u;
        more = p28 > p17;
        const u128 r54 = SHUFW(q56, q57, 0, 2, 4, 6);                              /* shufb by the control quadword 0x5800 */
        const u128 r51 = SHUFW(q55, k34, 3, 2, 1, 0);                              /* shufb by the control quadword 0x5810 */
        spu_spec_acc sa = SPU_SPEC_INIT();
        const u128 r50 = spu_fm_spec(q53, r54, &sa);
        const u128 r49 = spu_fms_spec(q52, r51, r50, &sa);
        u128 r48 = spu_fm_spec(r49, k31, &sa);
        CLAMP(r48, k29, k27, g, c, h, d);
        u128 v = spu_cflts_spec(d, 173, &sa);
        if (__builtin_expect(!SPU_SPEC_OK(sa), 0)) {
            const u128 l50 = spu_fm_lean(q53, r54);
            const u128 l49 = spu_fms_lean(q52, r51, l50);
            r48 = spu_fm_lean(l49, k31);
            CLAMP(r48, k29, k27, g2, c2, h2, d2);
            v = spu_cflts(d2, 173);
        }
        hs(ls, p15, v._u32[0], rec);
        hs(ls, p15 + p18, v._u32[1], rec);
        hs(ls, p15 + p21, v._u32[2], rec);
        p15 += p25;
        hs(ls, p16 + a71, v._u32[3], rec);
        n++;
    } while (more);
    R[19] = spu_ai(R[19], (int32_t)(32u * n));
    R[20] = lanes_madd(R[20], R[25], n);
}

/* loop D (lifted loc_00004858): one source window, no overlap */
static inline __attribute__((always_inline)) void aud_out_loop_d(spu_context* ctx, u128* R, const int rec)
{
    uint8_t* const ls = SPU_LS_BASE(ctx);
    uint32_t p19 = R[19]._u32[0], p13 = R[13]._u32[0], p15 = R[15]._u32[0];
    const uint32_t p21 = R[21]._u32[0], p20 = R[20]._u32[0], p14 = R[14]._u32[0], p17 = R[17]._u32[0], p18 = R[18]._u32[0], p16 = R[16]._u32[0];
    const u128 k24 = R[24], k23 = R[23], k22 = R[22];
    int more;
    do {
        const uint32_t a29 = p21 + p19;
        const u128 q78 = spu_ls_read128(ctx, p13 + 0x10u);
        p19 += p20;
        const u128 q77 = spu_ls_read128(ctx, p13);
        p13 += 32u;
        more = p14 > p13;
        const u128 r76 = SHUFW(q77, q78, 0, 2, 4, 6);                              /* shufb by the control quadword 0x5800 */
        spu_spec_acc sa = SPU_SPEC_INIT();
        u128 r75 = spu_fm_spec(r76, k24, &sa);
        CLAMP(r75, k23, k22, g, c, h, d);
        u128 v = spu_cflts_spec(d, 173, &sa);
        if (__builtin_expect(!SPU_SPEC_OK(sa), 0)) {
            r75 = spu_fm_lean(r76, k24);
            CLAMP(r75, k23, k22, g2, c2, h2, d2);
            v = spu_cflts(d2, 173);
        }
        hs(ls, p15, v._u32[0], rec);
        hs(ls, p15 + p17, v._u32[1], rec);
        hs(ls, p15 + p18, v._u32[2], rec);
        p15 += p20;
        hs(ls, p16 + a29, v._u32[3], rec);
    } while (more);
}

#include "gen/aud_out_4398.inc"
_Static_assert(__builtin_strcmp(AUD_OUT_GEN_SHA, AUD_OUT4398_SHA) == 0, "gen/aud_out_4398.inc was generated from another lifted function than the one this native states");

static int aud_out_run(spu_context* ctx) { return aud_out_4398_t(ctx, 0); }
static int aud_out_run_rec(spu_context* ctx) { return aud_out_4398_t(ctx, 1); }

/* the module's control quadwords the lane permutations stand for (code_base + 0x57F0, 0x5800, 0x5810), as big-endian words */
static int ctrl_ok(const spu_context* ctx)
{
    static const uint32_t want[3][4] = { { 0x08090A0Bu, 0x00010203u, 0x18191A1Bu, 0x10111213u }, { 0x00010203u, 0x08090A0Bu, 0x10111213u, 0x18191A1Bu }, { 0x0C0D0E0Fu, 0x08090A0Bu, 0x04050607u, 0x00010203u } };
    static const uint32_t off[3] = { 0x57F0u, 0x5800u, 0x5810u };
    uint32_t diff = 0;
    for (int k = 0; k < 3; k++) {
        const u128 q = spu_ls_read128(ctx, ctx->code_base + off[k]);
        for (int w = 0; w < 4; w++) diff |= q._u32[w] ^ want[k][w];
    }
    return diff == 0;
}

enum { DECL_FPCR = 0, DECL_CTRL, DECL_N };
typedef struct { unsigned long long calls, native, declined[DECL_N], cmp, bad, unver; } Stat;
static _Thread_local Stat t_st;
static int s_mode = -1;
static AudLog s_log, s_first;
static _Thread_local int t_in_check;
void aud_out_reset(void) { t_in_check = 0; }

static void stats(void)
{
    fprintf(stderr, "[aud-out] 10s stats (this thread) 0x4398: %llu calls, native %llu, declined %llu (fpcr %llu, control quadwords %llu)", t_st.calls, t_st.native, t_st.calls - t_st.native,
            t_st.declined[DECL_FPCR], t_st.declined[DECL_CTRL]);
    if (s_mode == 2) fprintf(stderr, ", check: compared %llu, differ %llu, unverified %llu", t_st.cmp, t_st.bad, t_st.unver);
    fputc('\n', stderr);
}

static int env_mode(const char* name)
{
    const char* e = getenv(name);
    return e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : -1;
}

static int out_mode(void)
{
    int m = __atomic_load_n(&s_mode, __ATOMIC_ACQUIRE);
    if (__builtin_expect(m < 0, 0)) {
        m = env_mode("PS3_NATIVE_AUD_OUT4398");
        if (m < 0) m = aud_mode_from_env("OUT");
        int unset = -1;
        if (__atomic_compare_exchange_n(&s_mode, &unset, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            fprintf(stderr, "[aud-out] native audio decoder sample output, function 0x4398 (image %u, lift digest %s): %s\n", OUT_IMAGE, AUD_OUT4398_SHA,
                    m == 2 ? "check run against the lifted function" : m ? "on" : "off");
    }
    return m;
}

static _Thread_local uint8_t* t_win;                        /* the check run's copy of the range the native stored into (post image) */

int aud_out_hook(spu_context* ctx)
{
    if (__builtin_expect(t_in_check, 0)) return 0;
    const int m = out_mode();
    if (!m) return 0;
    t_st.calls++;
    if (aud_stats_due(&s_log, t_st.calls)) stats();
    if (!aud_fp_ok()) { t_st.declined[DECL_FPCR]++; return 0; }
    if (!ctrl_ok(ctx)) { t_st.declined[DECL_CTRL]++; return 0; }
    if (__builtin_expect(m == 2, 0)) {
        if (!t_rec && !(t_rec = (Rec*)malloc(sizeof(Rec)))) return 0;
        Rec* r = t_rec;
        r->n = 0; r->over = 0; r->lo = 0xFFFFFFFFu; r->hi = 0;
        uint8_t* const ls = SPU_LS_BASE(ctx);
        aud_out_run_rec(ctx);
        if (r->n == 0) { t_st.cmp++; return 1; }
        const uint32_t lo = r->lo & ~15u, hi = (r->hi | 15u);
        if (r->over) { t_st.unver++; return 1; }               /* more stores than the log holds: the native's result stands, unverified (the lifted function cannot run on it) */
        if (hi - lo > 0x10000u) {                              /* a range too big to compare: undo and let the lifted function run alone */
            for (uint32_t k = r->n; k-- > 0;) memcpy(ls + r->addr[k], &r->old[k], 2);
            t_st.unver++;
            return 0;
        }
        if (!t_win && !(t_win = (uint8_t*)malloc(0x10010))) return 0;
        memcpy(t_win, ls + lo, hi - lo + 1);                   /* the native's result over the range */
        for (uint32_t k = r->n; k-- > 0;) memcpy(ls + r->addr[k], &r->old[k], 2);   /* undo, newest first */
        t_in_check = 1;
        relocmod_008f7300_spu_func_00004398(ctx);
        t_in_check = 0;
        const int bad = memcmp(ls + lo, t_win, hi - lo + 1) != 0;
        t_st.cmp++;
        if (t_st.cmp == 1) fprintf(stderr, "[aud-out] first check run of 0x4398: native and lifted function compared (every halfword the native stored and the range around them)\n");
        if (bad) {
            const unsigned long long nb = ++t_st.bad;
            if (nb <= 12) fprintf(stderr, "[aud-out] check DIFFER 0x4398 #%llu: the local store over 0x%X..0x%X differs\n", nb, lo, hi);
        }
        return 1;
    }
    aud_out_run(ctx);
    t_st.native++;
    if (aud_first_run(&s_first)) fprintf(stderr, "[aud-out] first native run: whole function 0x4398 (r3 0x%X, r4 0x%X, r5 0x%X, r6 0x%X, r11 0x%X, r12 0x%X)\n", ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0],
                                         ctx->gpr[5]._u32[0], ctx->gpr[6]._u32[0], ctx->gpr[11]._u32[0], ctx->gpr[12]._u32[0]);
    return 1;
}

__attribute__((constructor)) static void aud_out_register(void)
{
    spu_native_register((int)OUT_IMAGE, 0x4398u, aud_out_hook);
}
