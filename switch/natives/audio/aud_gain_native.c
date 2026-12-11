/* aud_gain_native.c -- inFAMOUS 2 (BCES01143): the per-channel gain curve of relocmod_00905b00, natively.
 * Switch build only (switch/natives/audio/); written for this port, not derived from another project.
 *
 * Where it is. relocmod_00905b00 (image 318 in relocmods_register.c; 7.5 KB, streamed in by the audio SPURS thread) is one big function,
 * 0x30, and it was the third hottest thing on that thread in runs 91 and 92: 5.9% of its samples (828 of 14,000), plus the float slow
 * paths it drives (spu_dfm 40, spu__ln_fm_slow 30, spu__ln_fa_slow 20 and a third of the spu__ln_fma_slow / spu__sf_sum samples:
 * about 300 more). Two thirds of the function's own samples are in one straight-line float block (lifted lines 1675..1899, label
 * loc_00001328, run once per channel): a curve evaluated from the channel's peak (r20), its history (r12, r19, r23) and constants the
 * function builds with ilhu/iohl before the loop: a clamp, a scaling by frest/fi reciprocals, a range reduction through a conversion
 * to integer (cflts / csflt / shli 23: the exponent assembled by hand), two polynomials in the reduced value (coefficients r50..r56,
 * r30..r36...), a double-precision multiply by a constant quad (r71: fesd, dfm, frds) and a select of the result. It reads and writes no
 * local store. The result is the channel's gain r9, and the updated r19, r20, r23 which the loop carries to the next channel and
 * stores at the end.
 *
 * Why it was slow lifted. Every statement is a whole-quadword operation, but the module is scalar code: words 1..3 of these registers
 * hold addresses, counters and neighbouring samples, and a word of exponent 255 in them sends the float operation (all four
 * words) to the exact integer lane functions (spu__ln_fma_slow -> spu__sf_sum); the speculative copy of the block (spu_spec_*) is then
 * thrown away and the block runs a second time through the lean operations.
 *
 * What the native does. The hook (switch/natives/audio/patch_lifted.py puts it right after the label, `if (spu_native_entry(ctx,
 * 0x1328u)) goto spu_spec_doneN;`) runs the block as scalar C on word 0 of the registers (aud_gain_block.inc: GENERATED from the lifted
 * statements by blocktool.py, one C statement per lifted statement, the float operations as aud_fma ... of aud_float.h, the rest as aud_ops.h; the
 * lift step checks the hash of the lifted text) and writes word 0 (splatted) of r9, r19, r20, r23 back. Two facts make that exact
 * (switch/natives/audio/test/lanes.py proves both on the lifted C, see RESULT.md):
 *   A. the block is closed on word 0: word 0 of everything it writes depends on word 0 of what it reads, and on words 0 and 1 of r71
 *      (the double constant: read as the real quadword);
 *   B. after the block, nothing observes words 1..3 of r9, r19, r20, r23, nor any word of the other 24 registers the block writes (r2..r8,
 *      r10..r16, r75..r80, r84..r86, r88: every path overwrites them before reading them, ends them in a store of a word insertion
 *      (shufb with a cwd/cwx pattern) or in a branch/address on word 0), so the native leaves those alone.
 * Declines: a FPCR other than round-toward-zero + flush-to-zero (the lifted TU's operations assume it).
 *
 * audio-fight 2026-11-27: the block's float chain stays in the floating-point registers (aud_float.h: every result's range test and exponent-0 -> +0 pass on the float, no
 * round trip through a general register per step), the double-precision step (spu_fesd / spu_dfm / spu_frds on word 0, two MSR FPCR and a call each in the
 * engine's SPU__DP_RN) is integer arithmetic for the common operand classes (aud_ops.h: aud_fesd1 / aud_dfm1 / aud_frds1; the rest goes to the engine's
 * functions), the 40 constants are read where they are used (blocktool.py), and the per-call counters are plain load + store, not LL/SC loops (this module
 * runs on the audio thread only; the counters are diagnostics). PS3_NATIVE_AUD_GAINDP=0 sends the double-precision step to the engine's functions again.
 *
 * PS3_NATIVE_AUD / PS3_NATIVE_AUD_GAIN: 1 (default) on, 0 off, 2 a check run: the hook computes the result and keeps it, the lifted block
 * runs, and the exit hook (0x1329, only called when g_aud_gain_check is set) compares word 0 of r9, r19, r20, r23 with it. A stats line
 * every 10 s and a line at the first native run. PS3_SPU_NATIVE=0 turns every native off. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_context.h"
#include "spu_helpers.h"
#include "aud_common.h"
#include "aud_float.h"
#include "aud_ops.h"
#include "gen/aud_gain_block.inc"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));

#define GAIN_IMAGE 318u          /* relocmod_00905b00 in relocmods_register.c (lift_post.py checks it) */
#define GAIN_ENTRY 0x1328u       /* the block's label */
#define GAIN_EXIT  0x1329u       /* not a code address: the key of the hook after the block (the check run's comparison) */

enum { DECL_NONE = -1, DECL_FPCR = 0, DECL_N };
typedef struct { unsigned long long calls, native, declined[DECL_N], cmp, bad; } Stat;
static Stat s_st;
static int s_mode = -1;
static AudLog s_log;
int g_aud_gain_check;                    /* 1 in the check run: the exit hook is only called then (patch_lifted.py guards the call) */
#define ADD(f, n) __atomic_fetch_add(&(f), (n), __ATOMIC_RELAXED)
/* a counter bumped on every call: a relaxed load + store (no LL/SC loop on the Cortex-A57); only the audio thread runs this module, and a lost increment would
 * only move a diagnostic line */
static inline unsigned long long bump(unsigned long long* p)
{
    const unsigned long long v = __atomic_load_n(p, __ATOMIC_RELAXED) + 1;
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
    return v;
}

static const unsigned char s_out[4] = { 9, 19, 20, 23 };       /* the live-out registers (lanes.py B, minlive.py) */

static inline u128 splat(uint32_t v) { return aud_splat(v); }

/* the block on the context's registers: out[i] = word 0 of s_out[i] after it (the generated scalar function: blocktool.py) */
static inline void gain_run(const spu_context* ctx, uint32_t out[4]) { aud_gain_block(ctx, out); }

static void stats(unsigned long long n)
{
    fprintf(stderr, "[aud-gain] 10s stats: %llu calls: native %llu, declined %llu (fpcr %llu)", n, s_st.native, s_st.calls - s_st.native,
            s_st.declined[DECL_FPCR]);
    if (s_mode == 2) fprintf(stderr, ", check: compared %llu, differ %llu", s_st.cmp, s_st.bad);
    fputc('\n', stderr);
}

static int gain_mode(void)
{
    int m = __atomic_load_n(&s_mode, __ATOMIC_ACQUIRE);
    if (__builtin_expect(m < 0, 0)) {
        m = aud_mode_from_env("GAIN");
        int unset = -1;
        __atomic_store_n(&g_aud_gain_check, m == 2, __ATOMIC_RELEASE);
        __atomic_store_n(&g_aud_dp_fast, aud_mode_from_env("GAINDP") != 0, __ATOMIC_RELAXED);      /* before s_mode is published */
        if (__atomic_compare_exchange_n(&s_mode, &unset, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            fprintf(stderr, "[aud-gain] native channel gain curve (image %u at 0x%X, block sha %s): %s, double-precision step %s\n", GAIN_IMAGE, GAIN_ENTRY,
                    AUD_GAIN_BLOCK_SHA, m == 2 ? "check run against the lifted block" : m ? "on" : "off",
                    __atomic_load_n(&g_aud_dp_fast, __ATOMIC_RELAXED) ? "integer" : "the engine's");
    }
    return m;
}

typedef struct { int valid; uint32_t w[4]; } Expect;
static _Thread_local Expect t_exp;

int aud_gain_hook(spu_context* ctx)
{
    const int m = gain_mode();
    if (!m) return 0;
    const unsigned long long call = bump(&s_st.calls);
    if (aud_stats_due(&s_log, call)) stats(call);
    if (!aud_fp_ok()) { ADD(s_st.declined[DECL_FPCR], 1); return 0; }
    uint32_t out[4];
    gain_run(ctx, out);
    if (m == 2) {                                   /* keep the result; the lifted block runs; the exit hook compares */
        memcpy(t_exp.w, out, sizeof out);
        t_exp.valid = 1;
        return 0;
    }
    for (int i = 0; i < 4; i++) ctx->gpr[s_out[i]] = splat(out[i]);
    bump(&s_st.native);
    if (aud_first_run(&s_log)) fprintf(stderr, "[aud-gain] first native run: gain word %08X\n", out[0]);
    return 1;
}

/* after the block: only the check run has anything to do */
int aud_gain_exit(spu_context* ctx)
{
    if (gain_mode() != 2 || !t_exp.valid) return 0;
    t_exp.valid = 0;
    int bad = 0;
    for (int i = 0; i < 4; i++) bad |= ctx->gpr[s_out[i]]._u32[0] != t_exp.w[i];
    ADD(s_st.cmp, 1);
    if (aud_first_run(&s_log)) fprintf(stderr, "[aud-gain] first check run: native and lifted block compared\n");
    if (bad) {
        const unsigned long long nb = __atomic_add_fetch(&s_st.bad, 1, __ATOMIC_RELAXED);
        if (nb <= 12)
            fprintf(stderr, "[aud-gain] check DIFFER #%llu: r9 %08X/%08X r19 %08X/%08X r20 %08X/%08X r23 %08X/%08X (lifted/native)\n", nb,
                    ctx->gpr[9]._u32[0], t_exp.w[0], ctx->gpr[19]._u32[0], t_exp.w[1], ctx->gpr[20]._u32[0], t_exp.w[2],
                    ctx->gpr[23]._u32[0], t_exp.w[3]);
    }
    return 0;
}

__attribute__((constructor)) static void aud_gain_register(void)
{
    spu_native_register((int)GAIN_IMAGE, GAIN_ENTRY, aud_gain_hook);
    spu_native_register((int)GAIN_IMAGE, GAIN_EXIT, aud_gain_exit);
}
