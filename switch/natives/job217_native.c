/* job217_native.c -- inFAMOUS 2 (BCES01143): the random number generator of SPU job 217 (jobmod_a8878f357356_e58a0, the job that
 * appears only when enemies are on screen: the village fight of console run 94, +9.4 ms a frame of worker time). Switch build only
 * (switch/natives/); written for this port.
 *
 * What 0x9A78 is. A shuffled-table generator (Bays-Durham) over a linear congruential step x' = x * 1664525 + 1013904223 (mod 2^32;
 * the lifted code builds the 32 x 32 bit product from mpyh / mpyh / mpyu). It has 54 call sites in the job and returns a 30 bit
 * random number in r3 (the callers convert it with csflt and scale it). Its state sits in the job's data area:
 *     0x9E50  the state quad: the LCG state, one word a lane (all four lanes advance alike, only lane 0 is output)
 *     0x9F60  the flag quad: byte 0 is zero until the table has been filled (then bytes 0..12 are 1, 13..15 are 0)
 *     0x9F70  the last output quad: its word 0 picks the next table slot (word & 31)
 *     0x9F80  the table, 32 words (0x9F80..0x9FFF)
 *     0x9FF0  its last quad is also where the seed of the prefill comes from (after the table has been filled: the job reads it back
 *             as the first "last output")
 * First call of a job (flag byte 0 is zero): 8 steps of the LCG on the state, the table filled with the next 32 states, the state
 * quad stored, the flag quad stored, the last-output quad set to the seed rotated by 12 bytes. Every call: slot = (last output word 0)
 * & 31; the result is the table word at that slot, & 0x3FFFFFFF; the table word is replaced by the next state, the last-output quad is
 * the table quad rotated to the slot's word, the state quad is the next state. That is 40 sequential multiply-adds the first call
 * (about 1,500 lifted SPU instructions, 126 of the 1,466 busy samples of the module in the village runs) and a few quad moves after.
 *
 * What it replaces. The hook is at the head of 0x9A78 (natives-switch.txt; switch/natives/enemy/patch_hooks.py puts it into an
 * existing lift). A call the model takes does what the lifted function does: the local store (the five areas above, with the same
 * quad stores, so the other words of every quad are as the lifted code leaves them) and r3 (all four lanes, as the lifted code
 * leaves them). It changes no other register; the lifted function's temporaries r2, r4..r41 are volatile (SPU ABI: r3..r79) and
 * the 54 callers read only r3 after the call (checked in the lifted file); r0, r1 and r80..r127 are untouched. Integer only: no
 * float semantics, no FPCR dependence. It never declines for an input: every address is a constant of the module.
 *
 * PS3_NATIVE_J217: 1 (default) on, 0 off (the lifted code), 2 a check run: the native runs on the real context, the context and
 * the local store are put back, the lifted function runs for real (its result stays), then r0, r1, r3, r80..r127, the whole local
 * store and the call's link state are compared. PS3_SPU_NATIVE=0 turns every native rewrite off.
 * Every 10 s (per SPU thread, read on every 1024th call) the log gets one line: calls, native, declined (bypass: inside a check run), and in a
 * check run compared / differ.
 *
 * The enemy kernels 0x46D0 and 0x6740 (the second half of this file; PS3_NATIVE_J217_K). 0x84E0's element loop runs three stages on each 112-byte
 * element of the effect system's object: 0x5E58, then 0x6740 (which runs the normalised lerp 0x4078 inside), then 0x46D0; the loop goes on to the
 * next element when 0x46D0 returns zero in r3. 0x46D0 is the largest (2,500 lifted lines: a pass loop with three random draws a pass, half-float
 * packing through 0x97C0 / 0x9800 / 0x9830, vector helpers 0x9310 / 0x9478), 2.39% of the busy worker samples in the village fights of runs 91-94
 * and 105 (0.82% for 0x6740, 0.58% for 0x4078). Their roles are read from the structure of the lifted code, not decompiled.
 * They are not written by hand: switch/natives/enemy/gen217k.py makes job217_k_<addr>.inc from the lifted function and its callees (all inlined; the
 * random number generator is the model above): the same statements in the same order on local copies of the registers, with (1) the shuffle
 * controls that are constants (immediates, insert masks of an aligned stack or object address, three constant-pool quadwords) turned into lane
 * shuffles, (2) the sign of a zero in a float result left alone until something can see it (dflow217.py: the lanes of a raw result are flushed
 * where an integer consumer, a store or the return reads them, never a lane that holds data), (3) no call overhead. Exact in what a caller can
 * see: r0, r1, r3, r80..r127, every local-store write (the same quads in the same order), no channel access in these functions. The volatile
 * registers r2, r4..r79 are left as they were: callsites.py proves none is live after any call site (0x84E0 and 0x87B0 are the only callers).
 * A call that does not meet an assumption is declined before anything is written and the lifted function runs: FPCR not round-toward-zero +
 * flush-to-zero, r1 / r3 not quadword aligned, a stored-to base that could reach the constant pool, the pool not holding what it held in every
 * recording. PS3_NATIVE_J217_K: 1 on, 0 off, 2 a check run (the native, then the lifted function on the restored context, then r0 r1 r3 r80..r127,
 * the whole store and pc compared; one line a thread every 10 s, a total at exit); PS3_NATIVE_J217_K_FN: hex mask of the kernels (1 0x46D0,
 * 2 0x6740, 4 0x5E58). The random number generator stays PS3_NATIVE_J217's: the kernels use its model whatever that switch says.
 * The third kernel, 0x5E58 (the first stage of the element update: 860 lifted lines with 0x4150 and 0x9638 inlined at their call sites; 0.9% of the busy worker
 * samples in the village fight of run 105, 0x4150 another 0.27%, five sixths of it called from 0x5E58), is made the same way, with three more things in gen217k.py: the
 * constant pool is wider (the job's shuffle patterns 0x9C10..0x9C60 and 0x9E00..0x9E40: twelve quadwords checked at every entry, and the stores of unknown address
 * are guarded against the whole range 0x9BE0..0x9E4F), a quadword the function stored to a stack slot of the frame and loads back has the value the store
 * wrote (the callee-saved registers 0x4150 spills and restores keep their known values: the shuffle controls r85..r88 stay constants across the calls), and a constant that is a
 * canonical float in every lane is not flushed. Its callers (0x84E0, 0x87B0, 0x8290, 0x7970) read no volatile register after the call (callsites.py). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#include "spu_context.h"
#include "spu_helpers.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));

#define J217_IMAGE 217          /* jobmod_a8878f357356_e58a0 (jobmods_register.c) */
#define J217_PRNG  0x9A78u
#ifndef J217_K_DEFAULT
#define J217_K_DEFAULT 1        /* PS3_NATIVE_J217_K unset: 1 on, 0 off (the lifted kernels run), 2 check run */
#endif

#define LCG_A 1664525u          /* 0x0019660D */
#define LCG_C 1013904223u       /* 0x3C6EF35F */

/* ---------------------------------------------------------------------------------- the model */
/* x after n steps of x' = x * A + C, in closed form: x * A^n + C * (A^(n-1) + ... + 1) (mod 2^32). n = 8 (the warm-up) and n = 40 (warm-up
 * plus the 32 table steps) are the two the first call needs; they are computed once, by iterating the step itself. */
static uint32_t s_a8, s_c8, s_a40, s_c40;
static void lcg_consts(void)
{
    uint32_t a = 1, c = 0;                              /* the affine map of n steps: x -> a * x + c */
    for (int n = 1; n <= 40; n++) {
        a = a * LCG_A; c = c * LCG_A + LCG_C;
        if (n == 8) { s_a8 = a; s_c8 = c; }
        if (n == 40) { s_a40 = a; s_c40 = c; }
    }
}

/* the function on (ctx): the registers it changes are r3; the store as the lifted code leaves it */
static void j217_model(spu_context* ctx)
{
    u128 state, last;
    if ((spu_ls_read128(ctx, 0x9F60u)._u32[0] >> 24) == 0) {         /* the table is not filled yet */
        const u128 x0 = spu_ls_read128(ctx, 0x9E50u);
        u128 s8, t;
        for (int l = 0; l < 4; l++) { s8._u32[l] = x0._u32[l] * s_a8 + s_c8; t._u32[l] = x0._u32[l] * s_a40 + s_c40; }
        spu_ls_write128(ctx, 0x9E50u, s8);                              /* (the lifted code stores the warm-up state first, then the final one) */
        /* the table: word k is lane 0 after 8 + k + 1 steps; the 32 words are the 8 quads 0x9F80..0x9FFF whole (nothing of the old
         * contents survives, so the quads are written without reading them) */
        uint32_t w = s8._u32[0];
        for (uint32_t q = 0; q < 8; q++) {
            u128 tq;
            for (int i = 0; i < 4; i++) { w = w * LCG_A + LCG_C; tq._u32[i] = w; }
            spu_ls_write128(ctx, 0x9F80u + 16u * q, tq);
        }
        const u128 seed = spu_ls_read128(ctx, 0x9FF0u);                 /* the table's last quad */
        spu_ls_write128(ctx, 0x9E50u, t);
        u128 flag;
        flag._u32[0] = flag._u32[1] = flag._u32[2] = 0x01010101u; flag._u32[3] = 0x01000000u;
        spu_ls_write128(ctx, 0x9F60u, flag);
        last._u32[0] = seed._u32[3]; last._u32[1] = seed._u32[0]; last._u32[2] = seed._u32[1]; last._u32[3] = seed._u32[2];   /* rotqbyi 12 */
        spu_ls_write128(ctx, 0x9F70u, last);
        state = t;
    } else {
        state = spu_ls_read128(ctx, 0x9E50u);
        last = spu_ls_read128(ctx, 0x9F70u);
    }
    const uint32_t slot = 0x9F80u + 4u * (last._u32[0] & 31u);
    u128 next;
    for (int l = 0; l < 4; l++) next._u32[l] = state._u32[l] * LCG_A + LCG_C;
    u128 tq = spu_ls_read128(ctx, slot);
    const uint32_t rot = (slot >> 2) & 3u;                              /* rotqby by (slot & 15) bytes */
    u128 out, rotq;
    for (int i = 0; i < 4; i++) { rotq._u32[i] = tq._u32[(i + rot) & 3u]; out._u32[i] = rotq._u32[i] & 0x3FFFFFFFu; }
    ctx->gpr[3] = out;
    spu_ls_write128(ctx, 0x9F70u, rotq);
    tq._u32[rot] = next._u32[0];
    spu_ls_write128(ctx, 0x9E50u, next);
    spu_ls_write128(ctx, slot, tq);
}

/* ---------------------------------------------------------------------------------- entry, check run, stats */
/* The counters are per SPU thread (nothing shared is written on a call: five worker threads call this, and a shared counter's cache
 * line would bounce between cores on every call); the line every 10 s is the calling thread's. */
enum { DECL_BYPASS = 0, DECL_N };
static _Thread_local struct { unsigned long long calls, native, declined[DECL_N], cmp, bad_reg, bad_ls, bad_all; } s_st;
static int s_mode = -1;                                    /* PS3_NATIVE_J217 */
static _Thread_local unsigned long long s_next_ns;
static _Thread_local int t_bypass;                         /* the lifted function re-entered by a check run */
static _Thread_local uint8_t* t_ls;                        /* the check run's copy of the store: one a thread */
static pthread_key_t s_key;
static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static int s_key_ok;
static void key_make(void) { s_key_ok = pthread_key_create(&s_key, free) == 0; }

static unsigned long long now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static void stats(void)
{
    fprintf(stderr, "[j217] (this SPU thread) prng 0x%X: calls %llu, native %llu, declined %llu (bypass %llu)", J217_PRNG, s_st.calls, s_st.native,
            s_st.declined[DECL_BYPASS], s_st.declined[DECL_BYPASS]);
    if (s_mode == 2) fprintf(stderr, ", compared %llu, differ %llu (registers %llu, local store %llu)", s_st.cmp, s_st.bad_all, s_st.bad_reg, s_st.bad_ls);
    fputc('\n', stderr);
}

static inline void tick(unsigned long long n)
{
    if (n & 0x3FF) return;                                 /* the clock is read every 1024th call */
    const unsigned long long now = now_ns();
    if (!s_next_ns) { s_next_ns = now + 10000000000ull; return; }
    if (now >= s_next_ns) { s_next_ns = now + 10000000000ull; stats(); }
}

extern void jobmod_a8878f357356_e58a0_spu_func_00009A78(spu_context* ctx);

static int j217_check(spu_context* ctx)
{
    if (!t_ls) {
        pthread_once(&s_once, key_make);
        if (!s_key_ok) return 0;
        uint8_t* b = (uint8_t*)malloc(SPU_LS_SIZE);
        if (!b) return 0;
        if (pthread_setspecific(s_key, b)) { free(b); return 0; }
        t_ls = b;
    }
    u128 g_in[128];
    memcpy(g_in, ctx->gpr, sizeof g_in);
    const uint32_t pc_in = ctx->pc, hd_in = ctx->host_depth;
    uint8_t* const cp = t_ls;
    memcpy(cp, ctx->ls, SPU_LS_SIZE);
    j217_model(ctx);                                       /* the native, on the real context */
    u128 g_nat[128];
    memcpy(g_nat, ctx->gpr, sizeof g_nat);
    static _Thread_local uint8_t* nat_ls;
    if (!nat_ls) nat_ls = (uint8_t*)malloc(SPU_LS_SIZE);   /* kept for the thread's life (check runs only) */
    if (!nat_ls) { memcpy(ctx->gpr, g_in, sizeof g_in); memcpy(ctx->ls, cp, SPU_LS_SIZE); return 0; }
    memcpy(nat_ls, ctx->ls, SPU_LS_SIZE);
    memcpy(ctx->gpr, g_in, sizeof g_in);                   /* the context back, then the lifted function for real */
    memcpy(ctx->ls, cp, SPU_LS_SIZE);
    ctx->pc = pc_in; ctx->host_depth = hd_in;
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t r0 = ctx->gpr[0]._u32[0];
    t_bypass = 1;
    ctx->host_depth++; jobmod_a8878f357356_e58a0_spu_func_00009A78(ctx); spu_drain_call(ctx, r0); ctx->host_depth--;
    spu_img_restore(ctx, si);
    t_bypass = 0;
    int reg = -1;
    for (int k = 0; k < 128 && reg < 0; k++)
        if ((k < 2 || k == 3 || k >= 80) && memcmp(&ctx->gpr[k], &g_nat[k], 16)) reg = k;
    uint32_t first = 0, bytes = 0;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (!memcmp(ctx->ls + i, nat_ls + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++) if (ctx->ls[k] != nat_ls[k]) { if (!bytes) first = k; bytes++; }
    }
    s_st.cmp++;
    if (reg >= 0) s_st.bad_reg++;
    if (bytes) s_st.bad_ls++;
    if (reg >= 0 || bytes) {
        const unsigned long long nb = ++s_st.bad_all;
        if (nb <= 12)
            fprintf(stderr, "[j217] check DIFFER #%llu: register r%d; %u local-store bytes differ (first at 0x%05X: lifted %02X native %02X)\n",
                    nb, reg, bytes, first, bytes ? ctx->ls[first] : 0, bytes ? nat_ls[first] : 0);
    }
    ctx->pc = ctx->gpr[0]._u32[0];
    return 1;
}

static int j217_entry(spu_context* ctx)
{
    if (t_bypass) { s_st.declined[DECL_BYPASS]++; return 0; }
    if (__builtin_expect(__atomic_load_n(&s_mode, __ATOMIC_ACQUIRE) < 0, 0)) {
        const char* e = getenv("PS3_NATIVE_J217");
        const int m = e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : 1;
        fprintf(stderr, "[j217] native random number generator (image %d, 0x%X): %s\n", J217_IMAGE, J217_PRNG,
                m == 2 ? "check run against the lifted code" : m ? "on" : "off");
        __atomic_store_n(&s_mode, m, __ATOMIC_RELEASE);
    }
    if (!s_mode) return 0;
    const unsigned long long n = ++s_st.calls;
    tick(n);
    if (s_mode == 2) {
        const int r = j217_check(ctx);
        if (r) s_st.native++;
        return r;
    }
    j217_model(ctx);
    s_st.native++;
    return 1;
}

/* ---------------------------------------------------------------------------------- the enemy kernels (PS3_NATIVE_J217_K) */
/* What the kernels are, how the natives are made, what they take and what they decline: the comment block of job217_k_<addr>.inc (written by
 * switch/natives/enemy/gen217k.py, which reads the lifted function; the generated text is the function, this part is its gate: the environment
 * switch, the declines, the check run, the statistics).
 *     PS3_NATIVE_J217_K     1 on, 0 off (the lifted kernels run), 2 check run: the native runs on the real context, the context and the local
 *                           store are put back, the lifted function runs for real (its result stays), and r0, r1, r3, r80..r127, the whole local
 *                           store and pc are compared (one line every 10 s per SPU thread, and a total at exit)
 *                           3 = the native runs as in mode 1 and every 64th call of a kernel is such a check run with a TIMING (native, lifted, native again, each on
 *                           the same inputs, ticks of cntpct_el0): the first real A57 times of these natives, one line every 10 s per SPU thread (2026-11-27, fight-jobs)
 *     PS3_NATIVE_J217_K_FN  hex mask of the kernels (bit 0 0x46D0, bit 1 0x6740, bit 2 0x5E58; default all), for an on-device A/B of one kernel without a rebuild */
enum { K_ID_46D0 = 0, K_ID_6740, K_ID_5E58, K_N };
static const struct { uint32_t addr; const char* name; } k_info[K_N] = { { 0x46D0u, "0x46D0" }, { 0x6740u, "0x6740" }, { 0x5E58u, "0x5E58" } };
static unsigned char k_spec_fail[256];                     /* the speculative float runs' failure counts (the lifted module's spu_spec_fail, kept apart) */
enum { KD_BYPASS = 0, KD_FPCR, KD_PRE, KD_N };             /* declines: re-entered by a check run; FPCR not round-toward-zero + flush-to-zero; an entry assumption */
typedef struct { unsigned long long calls, native, declined[KD_N], cmp, bad_reg, bad_ls, bad_all, t_n, t_nc, t_l, t_nw; } KStat;
static _Thread_local KStat s_kst[K_N];
#define K_PRE_FAIL(id) (s_kst[(id)].declined[KD_PRE]++)
static int s_kmode = -1;                                   /* PS3_NATIVE_J217_K */
static unsigned s_kfn = (1u << K_N) - 1u;                  /* PS3_NATIVE_J217_K_FN */
static _Thread_local unsigned long long s_knext_ns;
static _Thread_local int t_kbypass;
static _Thread_local uint8_t* t_kls;                       /* the check run's copies of the store: two a thread */
static _Thread_local uint8_t* t_knat;
static pthread_key_t s_kkey;
static pthread_once_t s_konce = PTHREAD_ONCE_INIT;
static int s_kkey_ok;
static _Thread_local uint8_t* t_klift;                      /* the timing run (mode 3): the lifted result, kept while the native runs a second time (the third buffer of the thread) */
static void kkey_free(void* p)   /* hz-0.138 (review): also clear the thread's pointers, so nothing dangles after the destructor */
{
    if (!p) return;
    uint8_t** pair = (uint8_t**)p;
    if (t_kls == pair[0]) { t_kls = 0; t_knat = 0; t_klift = 0; }
    free(pair[0]); free(pair[1]); free(pair[2]); free(p);
}
static void kkey_make(void) { s_kkey_ok = pthread_key_create(&s_kkey, kkey_free) == 0; }
static inline int k_fpcr_ok(void)
{
#if SPU_A64_FPCR
    return (spu__fpcr_get() & SPU_FPCR_RZFZ) == SPU_FPCR_RZFZ;     /* what the lifted float code and the generated natives both assume */
#else
    return 1;
#endif
}
#define K_PRECONDITIONS(R) do { } while (0)
/* The constant pool of the job (read-only shuffle patterns the kernels' shufb use): three quadwords. The generated code folds shufb on them
 * into lane shuffles; it declines a call at the entry when the store does not hold them, and keeps a flag that a store may have reached them. */
static const uint32_t k_pool[3][4] = { { 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u }, { 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u, 0x14151617u },
                                       { 0x3F800000u, 0xBF800000u, 0x00000000u, 0x00000000u } };
static inline int K_POOL_OK(const spu_context* ctx)
{
    for (int q = 0; q < 3; q++) {
        const u128 v = spu_ls_read128(ctx, 0x9BE0u + 16u * (uint32_t)q);
        if (memcmp(v._u32, k_pool[q], 16)) return 0;
    }
    return 1;
}
/* stores at (entry word 0 of a register) + lo..hi (quadwords, so hi + 16 is the end) stay inside the store and clear of the pool 0x9BE0..0x9C0F */
static inline int K_RANGE_OK(uint32_t b, int lo, int hi)
{
    if (b >= 0x40000u) return 0;
    const int64_t a0 = (int64_t)b + lo, a1 = (int64_t)b + hi + 16;
    return a0 >= 0 && a1 <= 0x40000 && (a1 <= 0x9BE0 || a0 >= 0x9C10);
}
#include "job217_k_46D0.inc"
#include "job217_k_6740.inc"
#include "job217_k_5E58.inc"
/* PS3_J217_FAST (fp3c j217, 2026-12-06): the fast variants of the three kernels, made by job217_gen_fast.py from the same lifted functions: the same statements in the
 * same order; the local-store accesses of an entry base + a constant through a pointer made once (no per-access mask), the speculation gate through locals, a cheaper spu_fi.
 * Default off (the kernels above run). They are included after the three base .inc files (the helpers, the 0x5E58 pool and the header macros come from there). */
#include "job217_fast.h"
#include "job217_f_46D0.inc"
#include "job217_f_6740.inc"
#include "job217_f_5E58.inc"

extern void jobmod_a8878f357356_e58a0_spu_func_000046D0(spu_context* ctx);
extern void jobmod_a8878f357356_e58a0_spu_func_00006740(spu_context* ctx);
extern void jobmod_a8878f357356_e58a0_spu_func_00005E58(spu_context* ctx);
typedef struct { int (*native)(spu_context*); void (*lifted)(spu_context*); } KFn;
static const KFn k_fn[K_N] = { { k_46D0, jobmod_a8878f357356_e58a0_spu_func_000046D0 }, { k_6740, jobmod_a8878f357356_e58a0_spu_func_00006740 },
                               { k_5E58, jobmod_a8878f357356_e58a0_spu_func_00005E58 } };

static int (*const kf_fn[K_N])(spu_context*) = { k_46D0f, k_6740f, k_5E58f };
static unsigned s_kfast;                                   /* PS3_J217_FAST: hex mask of the kernels that run their fast variant (bit 0 0x46D0, 1 0x6740, 2 0x5E58); default 0 */
static inline int k_native(spu_context* ctx, int id) { return ((s_kfast >> id) & 1u) ? kf_fn[id](ctx) : k_fn[id].native(ctx); }

static unsigned long long s_gcmp, s_gbad;                  /* the check run's totals over all threads, printed at exit */
#ifndef J217_K_SAMPLE
#define J217_K_SAMPLE 64                 /* mode 3: every 64th call of a kernel is a check run with timing (the host test builds with 1) */
#endif
/* the timing run (PS3_NATIVE_J217_K=3): the clock. aarch64: the architectural counter cntpct_el0 (readable at EL0; 19.2 MHz on the Switch), after an isb; the host test: CLOCK_MONOTONIC in ns */
static inline unsigned long long k_ticks(void)
{
#if defined(__aarch64__)
    unsigned long long v;
    __asm__ __volatile__("isb\n\tmrs %0, cntpct_el0" : "=r"(v) : : "memory");
    return v;
#else
    return (unsigned long long)now_ns();
#endif
}
static inline double k_tick_us(void)
{
#if defined(__aarch64__)
    unsigned long long f;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(f));
    return 1e6 / (double)(f ? f : 19200000ull);
#else
    return 1e-3;
#endif
}
static void kstats(int id)
{
    const KStat* t = &s_kst[id];
    fprintf(stderr, "[j217k] (this SPU thread) kernel %s: calls %llu, native %llu, declined %llu (bypass %llu, fpcr %llu, entry assumptions %llu)",
            k_info[id].name, t->calls, t->native, t->declined[KD_BYPASS] + t->declined[KD_FPCR] + t->declined[KD_PRE],
            t->declined[KD_BYPASS], t->declined[KD_FPCR], t->declined[KD_PRE]);
    if (s_kmode >= 2) fprintf(stderr, ", compared %llu, differ %llu (registers %llu, local store %llu)", t->cmp, t->bad_all, t->bad_reg, t->bad_ls);
    if (t->t_n) {                                           /* the timing run: the same call, three runs in a row on the same inputs (see j217k_check) */
        const double us = k_tick_us(), n = (double)t->t_n;
        fprintf(stderr, " [timing of %llu calls: native first run %.2f us, lifted %.2f us, native second run %.2f us per call; lifted / native second run = %.2f]",
                t->t_n, (double)t->t_nc * us / n, (double)t->t_l * us / n, (double)t->t_nw * us / n, t->t_nw ? (double)t->t_l / (double)t->t_nw : 0.0);
    }
    fputc('\n', stderr);
}

static inline void ktick(unsigned long long n)
{
    if (n & 0xFF) return;                                  /* the clock is read every 256th call of a kernel */
    const unsigned long long now = now_ns();
    if (!s_knext_ns) { s_knext_ns = now + 10000000000ull; return; }
    if (now >= s_knext_ns) { s_knext_ns = now + 10000000000ull; for (int i = 0; i < K_N; i++) if (s_kst[i].calls) kstats(i); }
}

/* The check run: the native on the real context; when it took the call, its registers and store are kept, the context and the store are put
 * back, the lifted function runs for real (its result stays), and r0, r1, r3, r80..r127 and the whole store are compared. */
static int j217k_check(spu_context* ctx, int id)
{
    KStat* st = &s_kst[id];
    if (!t_kls) {
        pthread_once(&s_konce, kkey_make);
        if (!s_kkey_ok) return 0;
        uint8_t** pair = (uint8_t**)calloc(3, sizeof(uint8_t*));
        if (!pair) return 0;
        pair[0] = (uint8_t*)malloc(SPU_LS_SIZE); pair[1] = (uint8_t*)malloc(SPU_LS_SIZE);
        if (s_kmode == 3) pair[2] = (uint8_t*)malloc(SPU_LS_SIZE);          /* (the timing run keeps the lifted result in a third copy) */
        if (!pair[0] || !pair[1] || (s_kmode == 3 && !pair[2]) || pthread_setspecific(s_kkey, pair)) { kkey_free(pair); return 0; }
        t_kls = pair[0]; t_knat = pair[1]; t_klift = pair[2];
    }
    /* the timing run (mode 3: every J217_K_SAMPLE-th call of a kernel goes through this check run, the others run natively as in mode 1): the call is also timed -- the native, the
     * lifted function (its own run, without the caller's drain, which both versions pay), and the native a second time, each on the same inputs in this order, so that the lifted
     * function and the second native run both find the call's data in the caches. The second native run is made after the comparison, on the input state, and the lifted
     * result is put back after it (the extra copies of the store are outside the timed stretches). */
    const int tm = s_kmode == 3 && t_klift;
    unsigned long long ta0 = 0, ta1 = 0, tb0 = 0, tb1 = 0;
    u128 g_in[128], g_nat[128];
    memcpy(g_in, ctx->gpr, sizeof g_in);
    const uint32_t pc_in = ctx->pc, hd_in = ctx->host_depth;
    memcpy(t_kls, ctx->ls, SPU_LS_SIZE);
    if (tm) ta0 = k_ticks();
    const int took = k_native(ctx, id);                    /* the native, on the real context */
    if (tm) ta1 = k_ticks();
    if (!took) return 0;                                   /* declined: nothing changed, the lifted function runs as it is */
    memcpy(g_nat, ctx->gpr, sizeof g_nat);
    memcpy(t_knat, ctx->ls, SPU_LS_SIZE);
    memcpy(ctx->gpr, g_in, sizeof g_in);                   /* the context back, then the lifted function for real */
    memcpy(ctx->ls, t_kls, SPU_LS_SIZE);
    ctx->pc = pc_in; ctx->host_depth = hd_in;
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t r0 = ctx->gpr[0]._u32[0];
    t_kbypass = 1;
    ctx->host_depth++;
    if (tm) tb0 = k_ticks();
    k_fn[id].lifted(ctx);
    if (tm) tb1 = k_ticks();
    spu_drain_call(ctx, r0); ctx->host_depth--;
    spu_img_restore(ctx, si);
    t_kbypass = 0;
    int reg = -1;
    for (int k = 0; k < 128 && reg < 0; k++)
        if ((k < 2 || k == 3 || k >= 80) && memcmp(&ctx->gpr[k], &g_nat[k], 16)) reg = k;
    uint32_t first = 0, bytes = 0;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (!memcmp(ctx->ls + i, t_knat + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++) if (ctx->ls[k] != t_knat[k]) { if (!bytes) first = k; bytes++; }
    }
    st->cmp++;
    __atomic_fetch_add(&s_gcmp, 1, __ATOMIC_RELAXED);
    if (reg >= 0) st->bad_reg++;
    if (bytes) st->bad_ls++;
    if (reg >= 0 || bytes) {
        __atomic_fetch_add(&s_gbad, 1, __ATOMIC_RELAXED);
        const unsigned long long nb = ++st->bad_all;
        if (nb <= 12)
            fprintf(stderr, "[j217k] check DIFFER (kernel %s) #%llu: register r%d; %u local-store bytes differ (first at 0x%05X: lifted %02X native %02X)\n",
                    k_info[id].name, nb, reg, bytes, first, bytes ? ctx->ls[first] : 0, bytes ? t_knat[first] : 0);
    }
    ctx->pc = ctx->gpr[0]._u32[0];
    if (tm) {
        u128 g_lift[128];
        const uint32_t pc_lift = ctx->pc, hd_lift = ctx->host_depth;
        memcpy(g_lift, ctx->gpr, sizeof g_lift);           /* the lifted result: put back after the second native run */
        memcpy(t_klift, ctx->ls, SPU_LS_SIZE);
        memcpy(ctx->gpr, g_in, sizeof g_in);
        memcpy(ctx->ls, t_kls, SPU_LS_SIZE);
        ctx->pc = pc_in; ctx->host_depth = hd_in;
        const unsigned long long tc0 = k_ticks();
        (void)k_native(ctx, id);
        const unsigned long long tc1 = k_ticks();
        memcpy(ctx->gpr, g_lift, sizeof g_lift);
        memcpy(ctx->ls, t_klift, SPU_LS_SIZE);
        ctx->pc = pc_lift; ctx->host_depth = hd_lift;
        st->t_n++; st->t_nc += ta1 - ta0; st->t_l += tb1 - tb0; st->t_nw += tc1 - tc0;
    }
    return 1;
}

static int j217k_entry(spu_context* ctx, int id)
{
    if (t_kbypass) { s_kst[id].declined[KD_BYPASS]++; return 0; }
    if (__builtin_expect(__atomic_load_n(&s_kmode, __ATOMIC_ACQUIRE) < 0, 0)) {
        const char* e = getenv("PS3_NATIVE_J217_K");
        const int m = e && e[0] ? (e[0] == '3' ? 3 : e[0] == '2' ? 2 : e[0] != '0') : J217_K_DEFAULT;
        const char* f = getenv("PS3_NATIVE_J217_K_FN");
        if (f && f[0]) s_kfn = (unsigned)strtoul(f, NULL, 16) & ((1u << K_N) - 1u);
        const char* fa = getenv("PS3_J217_FAST");              /* hex mask of the kernels that run their fast variant (job217_f_<addr>.inc); unset / 0 = none */
        if (fa && fa[0]) s_kfast = (unsigned)strtoul(fa, NULL, 16) & ((1u << K_N) - 1u);
        if (s_kfast) fprintf(stderr, "[j217k] fast kernel variants (PS3_J217_FAST mask %X: bit 0 0x46D0, bit 1 0x6740, bit 2 0x5E58): %s\n", s_kfast, m ? "on" : "set, but the native kernels are off (PS3_NATIVE_J217_K=0)");
        fprintf(stderr, "[j217k] native enemy kernels (image %d, 0x46D0 0x6740 0x5E58; mask %X): %s\n", J217_IMAGE, s_kfn,
                m == 3 ? "on, and every 64th call of a kernel a check run against the lifted code with timing" : m == 2 ? "check run against the lifted code" : m ? "on" : "off");
        __atomic_store_n(&s_kmode, m, __ATOMIC_RELEASE);
    }
    if (!s_kmode || !((s_kfn >> id) & 1u)) return 0;
    const unsigned long long n = ++s_kst[id].calls;
    ktick(n);
    if (!k_fpcr_ok()) { s_kst[id].declined[KD_FPCR]++; return 0; }
    if (s_kmode == 2 || (s_kmode == 3 && (n % J217_K_SAMPLE) == 0)) {
        const int r = j217k_check(ctx, id);
        if (r) s_kst[id].native++;
        return r;
    }
    const int r = k_native(ctx, id);
    if (r) s_kst[id].native++;
    return r;
}
static int j217k_entry_46D0(spu_context* ctx) { return j217k_entry(ctx, K_ID_46D0); }
static int j217k_entry_6740(spu_context* ctx) { return j217k_entry(ctx, K_ID_6740); }
static int j217k_entry_5E58(spu_context* ctx) { return j217k_entry(ctx, K_ID_5E58); }

__attribute__((destructor)) static void j217k_exit(void)
{
    if (s_kmode >= 2)
        fprintf(stderr, "[j217k] check run totals (all SPU threads): %llu calls compared against the lifted kernels, %llu differ\n", s_gcmp, s_gbad);
}

__attribute__((constructor)) static void j217_register(void)
{
    lcg_consts();
    spu_native_register(J217_IMAGE, J217_PRNG, j217_entry);
    spu_native_register(J217_IMAGE, k_info[K_ID_46D0].addr, j217k_entry_46D0);
    spu_native_register(J217_IMAGE, k_info[K_ID_6740].addr, j217k_entry_6740);
    spu_native_register(J217_IMAGE, k_info[K_ID_5E58].addr, j217k_entry_5E58);
}
