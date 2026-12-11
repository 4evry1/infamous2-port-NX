/* stubs223.c -- the runtime symbols the lifted Edge functions and the generated natives refer to, for the host unit test.
 * The channel operations are logged (the test compares the log of the native with the lifted function's), a read of the tag status returns the mask
 * last written, the decrementer counts down; the drain is a small dispatcher over the reference copies of the lifted functions (ref_table of ref_k.c):
 * a bail-out of a native (a trampoline transfer to a lifted entry) runs the lifted continuation there, as the real drain loop does. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "spu_context.h"
#include "spu_helpers.h"
#undef spu_wrch
#undef spu_rdch
#undef spu_drain_call
#undef spu_img_restore

typedef struct { uint32_t a; void (*f)(spu_context*); } ref_ent;
extern const ref_ent ref_table[];

#include "spu_patch.h"
volatile uint8_t g_spu_patch[SPU_PATCH_MAX];       /* every alternative 0 = the original code (mesh_trim too: the module's own default decides at run time) */
volatile int g_spu_direct = 1;
volatile int g_spu_const_bi = 1;
volatile int g_spu_jobrec_mode = 0;
uint8_t g_spu_stack_reset_hint[1024];
uint32_t g_spu_depth_max_pub = 1000;
int g_spu_drain_inline = 0, g_spu_fastch = 0, g_spu_rdch_inline = 0, g_spu_wrch_inline = 0, g_spu_cmd_fast = 0;
int g_h_stop;

typedef struct { uint32_t kind, ch, v[4]; } ChEv;
ChEv g_chlog[1 << 16];
int g_chn, g_chover;
static uint32_t s_tagmask, s_dec;
unsigned long g_drains, g_bails;
void ch_reset(void) { g_chn = 0; g_chover = 0; s_tagmask = 0; s_dec = 0x00FF0000u; g_drains = 0; }
int g_bail_at = -1;                              /* the test sets stop_request after this many channel operations (a bail-out at a chosen point of the run) */
static spu_context* s_ctx;
static void ch_log(uint32_t kind, uint32_t ch, const uint32_t* v)
{
    if (g_chn >= (1 << 16)) { g_chover = 1; return; }
    if (s_ctx && g_chn == g_bail_at) __atomic_store_n(&s_ctx->stop_request, 1, __ATOMIC_RELAXED);
    ChEv* e = &g_chlog[g_chn++];
    e->kind = kind; e->ch = ch;
    for (int i = 0; i < 4; i++) e->v[i] = v ? v[i] : 0;
}

void spu_wrch(spu_context* ctx, uint32_t ch, u128 v)
{
    s_ctx = ctx;
    ch_log(1, ch, v._u32);
    if (ch == MFC_WrTagMask) s_tagmask = v._u32[0];
}
u128 spu_rdch(spu_context* ctx, uint32_t ch)
{
    s_ctx = ctx;
    u128 r; memset(&r, 0, sizeof r);
    if (ch == MFC_RdTagStat) r._u32[0] = s_tagmask;
    else if (ch == SPU_RdDec) r._u32[0] = s_dec--;
    ch_log(2, ch, r._u32);
    return r;
}
u128 spu_rchcnt(spu_context* ctx, uint32_t ch)
{
    s_ctx = ctx;
    u128 r; memset(&r, 0, sizeof r);
    r._u32[0] = 1;
    ch_log(3, ch, r._u32);
    return r;
}
void spu_wrch_cmd_fast(spu_context* c, uint32_t v) { u128 x; memset(&x, 0, sizeof x); x._u32[0] = v; spu_wrch(c, MFC_Cmd, x); }
void spu_wrch_tagupd_fast(spu_context* c, uint32_t v) { u128 x; memset(&x, 0, sizeof x); x._u32[0] = v; spu_wrch(c, MFC_WrTagUpdate, x); }
int g_halted, g_badbr, g_stopped;                 /* the test skips a case whose lifted run halts, stops or branches to a pc without a lifted function */
void spu_halt(spu_context* c) { (void)c; g_halted = 1; }
void spu_stop(spu_context* c) { (void)c; g_stopped = 1; }

void spu_indirect_branch(spu_context* ctx)
{
    const uint32_t pc = ctx->pc & SPU_LS_MASK;
    for (const ref_ent* e = ref_table; e->a; e++)
        if (e->a == pc) { e->f(ctx); return; }
    g_badbr = 1;
}
/* the lite drain's loop: dispatch the pending transfer until the pc is the return pc */
uint32_t g_disp[4096];                           /* the pc of every dispatch through the trampoline, in order (the test compares the sequences) */
int g_dispn, g_badret;
void drain_run(spu_context* ctx, uint32_t return_pc)
{
    g_drains++;
    while (ctx->tramp_fn) {
        if (ctx->tramp_fn == spu_indirect_branch && (ctx->pc & SPU_LS_MASK) == (return_pc & SPU_LS_MASK)) {
            ctx->tramp_fn = 0; ctx->drain_ret_pc = 0;
            return;
        }
        void (*fn)(spu_context*) = ctx->tramp_fn;
        ctx->tramp_fn = 0;
        g_bails++;
        if (g_dispn < 4096) g_disp[g_dispn++] = ctx->pc & SPU_LS_MASK;
        fn(ctx);
    }
    if ((ctx->pc ^ return_pc) & SPU_LS_MASK) g_badret = 1;   /* the real drain would restart the dispatch here: a callee that came back at the wrong address */
}
void spu_drain_call(spu_context* ctx, uint32_t return_pc) { drain_run(ctx, return_pc); }

/* natives/spu/edge223_native.c's index-kernel check hook, called by the lifted D030 / D09C after their call of 0xC7B8 */
void edge_idx_check_after(spu_context* ctx) { (void)ctx; }
