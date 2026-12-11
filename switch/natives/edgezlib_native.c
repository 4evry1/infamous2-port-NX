/* edgezlib_native.c -- inFAMOUS 2 (BCES01143): the game's Edge Zlib raw inflate (SPU image 1, spu_0000_at_007FA100, the SPURS task
 * edgezlib_inflate_task.cpp). Switch build only (switch/natives/); written for this port.
 *
 * What 0x3D80 is. edgeZlibInflateRawData (edgezlib_inflate_raw_data.cpp): a whole-buffer raw inflate in local store.
 *     r3 = output LS address, r4 = output size, r5 = input LS address, r6 = input size, returns r3 = 0 or a zlib error code.
 * It builds a z_stream on its stack, runs the SPU build of zlib 1.2.3 (inflateInit2_(-15) / inflate(Z_FINISH) / inflateEnd) and returns 0
 * only if inflate ends in Z_STREAM_END with total_out == the output size. The task (main loop 0x3118) calls it for every queue element
 * whose compressed and uncompressed sizes are both <= 64 KiB; the 64224 compressed PSARC blocks of the game's archives are all of that
 * kind (block size 64 KiB). A bigger element takes the streaming path (0x3740, partial inflate() calls with DMA between them), which is
 * not hooked: it runs lifted. Cost in console run 104: 5.1% of the SPU workers' busy time, 4.4% of it in inflate_fast (0x8300).
 *
 * What it replaces. The hook is at the head of 0x3D80 (switch/natives-switch.txt: the lifter puts `if (spu_native_entry(ctx, 0x3D80u))
 * { SPU_RET(ctx); }` there). A call the native takes does what the lifted function does when it returns 0 without printing:
 *   - the output bytes: LS[out .. out + size), written at once from a private buffer after a complete decode (so a decline changes nothing);
 *   - r3 = 0 in all four lanes (inflateEnd's il 0);
 *   - the quadword stores the lifted code makes into the caller's frame and below its stack pointer that are not zlib scratch: r0 at sp+0x10
 *     (the link slot), r80..r84 and r126 at sp-0x10 .. sp-0x60 (the callee-saved registers the function saves and restores), the back chain
 *     at sp-0xC0. They are dead per the SPU ABI, but they are cheap and the check run then needs no exception for them;
 *   - nothing else it can be observed to leave: r0, r1, r80..r127 are as they were (the lifted epilogue reloads them from the slots above),
 *     the volatile registers r2, r4..r79 are not matched (SPU ABI: r3..r79 volatile; the two call sites, 0x3118 and its split copy 0x3580,
 *     read only r3 after the call and r80+ values: checked in tools/live_after_call.py), and zlib's own scratch is not reproduced: the
 *     z_stream and the callees' frames below sp-0xC0 (dead stack: the deepest a lifted call went in the replay is 624 bytes below sp), and
 *     the inflate state, which is a static at LS 0x34600..0x361C0 (inflateInit2_ / inflateReset rewrite every field the next call reads;
 *     the replay harness poisons it between calls to prove no result depends on it).
 * It DECLINES (the lifted function runs, nothing was changed) for everything it does not model: an argument outside what the lifted
 * function's own asserts accept or whose ranges leave the store or touch the code, the inflate state or the stack, an input that is not a
 * complete deflate stream that ends exactly at the output size (corrupt data, short or long output: the lifted code prints and returns an
 * error code there), or a failed allocation.
 *
 * The decode itself is zlib's (portlibs zlib 1.3.1, linked by switch/scripts/link.sh as -lz). The SPU build is 1.2.3: the two accept the
 * same raw streams except where 1.3.1 is stricter (it rejects a dynamic block without an end-of-block code, which cannot end a stream
 * anyway); a stream the native accepts and the lifted code would reject is the one thing that would be wrong, and the replay harness
 * (switch/natives/edgezlib_test/) looks for it with corrupted, truncated and hand-built streams.
 *
 * Where it runs (2026-11-27). The task is a SPURS task: the kernel's policy module loads its ELF to LS 0x3000 (spu_workloads.c:
 * spu_overlay_register_region_at(0x80A200, 0x3000, 0x9350, 1) turns that GET into a resident_code slot of image 1), and every thread that
 * runs it carries the kernel's ids (image_id 100, resident_ovl 0 or the policy's overlay, code_base 0), never 1. Registered as
 * spu_native_register(1, ..) the native therefore missed every call on the console (run 106 / 108: "[spu-native] MISS ... registered for
 * image 1, but context image 100, resident_ovl 0, code_base 0x0"). It is registered with spu_native_register_resident instead: the
 * engine (spu_channels.c, spu_native_slot_running) also matches while a non-relocatable resident_code slot of image 1 covers 0x3D80 and
 * the slot's word there is still the module's own -- the rule the dispatcher itself uses to give that address to image 1's function.
 * The hook exists only in image 1's lifted 0x3D80, so no other function can reach this native; the slot says the task's code is the
 * code that is resident. A context with no such slot (a GET overwrote the span, or another image owns it) declines as before.
 *
 * PS3_NATIVE_EDGEZLIB: 1 (default) on, 0 off (the lifted code), 2 a check run: the native runs on the real context, the context and the
 * local store are put back, the lifted function runs for real (its result stays), then r0, r1, r3, r80..r127, pc and the local store
 * (all but the dead stack and the inflate state) are compared. PS3_SPU_NATIVE=0 turns every native rewrite off.
 * Every 10 s (per SPU thread, read on every 64th call) the log gets one line: calls, native, declined by reason, bytes in and out, and in
 * a check run compared / differ. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <zlib.h>

#include "spu_context.h"
#include "spu_helpers.h"

int spu_native_register_resident(int image_id, uint32_t addr, int (*fn)(spu_context*));   /* spu_channels.c: matches by the image's resident code slot too */

#define EZ_IMAGE    1            /* spu_0000_at_007FA100 (spu_workloads.c: spu_begin_image(1)) */
#define EZ_INFLATE  0x3D80u      /* edgeZlibInflateRawData */

/* local-store areas (the SPU ELF: text + rodata 0x3000..0xC350, data 0xC380.., bss up to 0x36D80, the stack below 0x3FFD0) */
#define EZ_CODE_LO     0x03000u  /* code and rodata: the tables inflate reads */
#define EZ_CODE_HI     0x0C380u
#define EZ_STATE_LO    0x34600u  /* zlib's inflate_state, static (inflateInit2_ stores strm->state = 0x34600) */
#define EZ_STATE_HI    0x36D80u  /* ... and the rest of the bss up to the stack's lower bound (no buffer may lie in it) */
#define EZ_STATE_DEAD  0x36200u  /* the part of it a lifted call writes (1328 + 1444 * 4 bytes of state, rounded up): dead after the call */
#define EZ_TEMP_LO     0x36B30u  /* one more 16-byte static the lifted inflate_fast writes (data-dependent bytes, a spill: written before read) */
#define EZ_TEMP_HI     0x36B40u
#define EZ_SP_LO       0x36D80u
#define EZ_SP_HI       0x40000u
#define EZ_STACK_DEAD  0x400u    /* bytes below sp a lifted call may use (measured over the replay: 624 bytes; the harness fails above this) */
#define EZ_ROOM_MIN    0x800u    /* stack space left (r1 word 1) below which a lifted call could halt on its stack check */
#define EZ_MAX_OUT     0x40000u

/* ---------------------------------------------------------------------------------- the model */
enum { DECL_BYPASS = 0, DECL_ARGS, DECL_OVERLAP, DECL_STREAM, DECL_NOMEM, DECL_N };
static const char* const k_decl_name[DECL_N] = { "bypass", "arguments", "overlap", "stream", "memory" };

struct ez_tls {
    z_stream zs;
    int zs_ok;
    uint8_t* tmp;                /* the decode's private output */
    size_t cap;
    uint8_t* chk_in;             /* check run: the context before, the native's result */
    uint8_t* chk_nat;
};
static _Thread_local struct ez_tls* t_tls;
static pthread_key_t s_key;
static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static int s_key_ok;
static void tls_free(void* p)
{
    struct ez_tls* t = (struct ez_tls*)p;
    if (!t) return;
    if (t_tls == t) t_tls = 0;   /* hz-0.137 (review): no dangling pointer if the thread goes on after its key destructor
                                  * (hz-0.138: compared before the free) */
    if (t->zs_ok) inflateEnd(&t->zs);
    free(t->tmp); free(t->chk_in); free(t->chk_nat); free(t);
}
static void key_make(void) { s_key_ok = pthread_key_create(&s_key, tls_free) == 0; }
static struct ez_tls* tls_get(void)
{
    if (t_tls) return t_tls;
    pthread_once(&s_once, key_make);
    if (!s_key_ok) return 0;
    struct ez_tls* t = (struct ez_tls*)calloc(1, sizeof *t);
    if (!t) return 0;
    if (pthread_setspecific(s_key, t)) { free(t); return 0; }
    t_tls = t;
    return t;
}

static inline int ranges_overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn)   /* [a, a+an) and [b, b+bn), no wrap (checked before) */
{
    return a < b + bn && b < a + an;
}

/* 1: the call was done (the store changed as the lifted function leaves it), 0: declined with *why, nothing changed */
static int ez_model(spu_context* ctx, unsigned* why)
{
    const uint32_t out = ctx->gpr[3]._u32[0], outsz = ctx->gpr[4]._u32[0], in = ctx->gpr[5]._u32[0], insz = ctx->gpr[6]._u32[0];
    const uint32_t sp = ctx->gpr[1]._u32[0];
    /* what the lifted function's own asserts accept (out, in <= 0x3FFFF), a non-NULL stream pointer pair (next_out / next_in NULL is
     * Z_STREAM_ERROR there), a non-empty input, ranges inside the store, and a stack pointer the frame layout below assumes.
     * r1's second word is the stack space left: the lifted frames check it (heqi on the sign-extended word after each `ai r1, r1, -frame`
     * halts the SPU when it went negative). A call used 624 bytes at the most; below EZ_ROOM_MIN the lifted code runs and halts as it did */
    if (!out || out > 0x3FFFFu || !in || in > 0x3FFFFu || !insz || outsz > EZ_MAX_OUT - out || insz > 0x40000u - in ||
        (sp & 0xFu) || sp < EZ_SP_LO + EZ_STACK_DEAD || sp > EZ_SP_HI - 0x20u || (int32_t)ctx->gpr[1]._u32[1] < (int32_t)EZ_ROOM_MIN) {
        *why = DECL_ARGS; return 0;
    }
    if (ranges_overlap(out, outsz, in, insz) ||
        ranges_overlap(out, outsz, EZ_CODE_LO, EZ_CODE_HI - EZ_CODE_LO) || ranges_overlap(in, insz, EZ_CODE_LO, EZ_CODE_HI - EZ_CODE_LO) ||
        ranges_overlap(out, outsz, EZ_STATE_LO, EZ_STATE_HI - EZ_STATE_LO) || ranges_overlap(in, insz, EZ_STATE_LO, EZ_STATE_HI - EZ_STATE_LO) ||
        ranges_overlap(out, outsz, sp - EZ_STACK_DEAD, EZ_STACK_DEAD + 0x20u) || ranges_overlap(in, insz, sp - EZ_STACK_DEAD, EZ_STACK_DEAD + 0x20u)) {
        *why = DECL_OVERLAP; return 0;
    }
    struct ez_tls* t = tls_get();
    if (!t) { *why = DECL_NOMEM; return 0; }
    if (!t->zs_ok) {
        memset(&t->zs, 0, sizeof t->zs);
        if (inflateInit2(&t->zs, -15) != Z_OK) { *why = DECL_NOMEM; return 0; }
        t->zs_ok = 1;
    }
    if (outsz + 16u > t->cap) {
        free(t->tmp);
        t->cap = (outsz + 16u + 0xFFFFu) & ~0xFFFFu;
        t->tmp = (uint8_t*)malloc(t->cap);
        if (!t->tmp) { t->cap = 0; *why = DECL_NOMEM; return 0; }
    }
    uint8_t* const ls = SPU_LS_BASE(ctx);   /* hz-0.137 (review): the same base spu_ls_write128 uses */
    z_stream* zs = &t->zs;
    if (inflateReset(zs) != Z_OK) { *why = DECL_NOMEM; return 0; }
    zs->next_in = ls + in; zs->avail_in = insz;
    zs->next_out = t->tmp; zs->avail_out = outsz;
    const int r = inflate(zs, Z_FINISH);
    if (r != Z_STREAM_END || zs->total_out != outsz) { *why = DECL_STREAM; return 0; }
    /* complete: from here on the call is done */
    memcpy(ls + out, t->tmp, outsz);
    spu_ls_write128(ctx, sp + 0x10u, ctx->gpr[0]);               /* stqd r0, 16(r1)   (3DB8) */
    spu_ls_write128(ctx, sp - 0xC0u, ctx->gpr[1]);               /* stqd r1, -192(r1) (3DB8) */
    spu_ls_write128(ctx, sp - 0x10u, ctx->gpr[80]);              /* the callee-saved registers 3D80 saves ... */
    spu_ls_write128(ctx, sp - 0x20u, ctx->gpr[81]);
    spu_ls_write128(ctx, sp - 0x30u, ctx->gpr[82]);
    spu_ls_write128(ctx, sp - 0x40u, ctx->gpr[83]);
    spu_ls_write128(ctx, sp - 0x50u, ctx->gpr[84]);
    spu_ls_write128(ctx, sp - 0x60u, ctx->gpr[126]);
    u128 z; memset(&z, 0, sizeof z);
    ctx->gpr[3] = z;                                              /* inflateEnd's `il 0` (all four lanes) */
    return 1;
}

/* a byte of the store that a lifted call may leave different from the native's: zlib's scratch (the stack below sp-0x60 except the back
 * chain quadword, the inflate state) */
static int ez_dead(uint32_t sp, uint32_t a)
{
    if (a >= EZ_STATE_LO && a < EZ_STATE_DEAD) return 1;
    if (a >= EZ_TEMP_LO && a < EZ_TEMP_HI) return 1;
    if (a >= sp - EZ_STACK_DEAD && a < sp - 0x60u) return !(a >= sp - 0xC0u && a < sp - 0xB0u);
    return 0;
}

/* ---------------------------------------------------------------------------------- entry, check run, stats */
static _Thread_local struct { unsigned long long calls, native, declined[DECL_N], in_bytes, out_bytes, cmp, bad_reg, bad_ls, bad_all; } s_st;
static int s_mode = -1;                                    /* PS3_NATIVE_EDGEZLIB */
static _Thread_local unsigned long long s_next_ns;
static _Thread_local int t_bypass;                         /* the lifted function re-entered by a check run */

static unsigned long long now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static void stats(void)
{
    fprintf(stderr, "[edgezlib] (this SPU thread) raw inflate 0x%X: calls %llu, native %llu (%llu bytes in, %llu out), declined:", EZ_INFLATE,
            s_st.calls, s_st.native, s_st.in_bytes, s_st.out_bytes);
    for (int i = 0; i < DECL_N; i++) fprintf(stderr, " %s %llu", k_decl_name[i], s_st.declined[i]);
    if (s_mode == 2) fprintf(stderr, "; compared %llu, differ %llu (registers %llu, local store %llu)", s_st.cmp, s_st.bad_all, s_st.bad_reg, s_st.bad_ls);
    fputc('\n', stderr);
}

static inline void tick(unsigned long long n)
{
    if (n & 0x3F) return;                                  /* the clock is read every 64th call */
    const unsigned long long now = now_ns();
    if (!s_next_ns) { s_next_ns = now + 10000000000ull; return; }
    if (now >= s_next_ns) { s_next_ns = now + 10000000000ull; stats(); }
}

extern void spu_0000_at_007FA100_spu_func_00003D80(spu_context* ctx);

static int ez_check(spu_context* ctx)
{
    struct ez_tls* t = tls_get();
    if (!t) return 0;
    if (!t->chk_in) t->chk_in = (uint8_t*)malloc(SPU_LS_SIZE);
    if (!t->chk_nat) t->chk_nat = (uint8_t*)malloc(SPU_LS_SIZE);
    if (!t->chk_in || !t->chk_nat) return 0;
    u128 g_in[128];
    memcpy(g_in, ctx->gpr, sizeof g_in);
    const uint32_t pc_in = ctx->pc, hd_in = ctx->host_depth, sp = ctx->gpr[1]._u32[0];
    memcpy(t->chk_in, SPU_LS_BASE(ctx), SPU_LS_SIZE);
    unsigned why = 0;
    if (!ez_model(ctx, &why)) { s_st.declined[why]++; return 0; }   /* declined: nothing changed, the lifted function runs by itself */
    u128 g_nat[128];
    memcpy(g_nat, ctx->gpr, sizeof g_nat);
    memcpy(t->chk_nat, SPU_LS_BASE(ctx), SPU_LS_SIZE);
    memcpy(ctx->gpr, g_in, sizeof g_in);                   /* the context back, then the lifted function for real */
    memcpy(SPU_LS_BASE(ctx), t->chk_in, SPU_LS_SIZE);
    ctx->pc = pc_in; ctx->host_depth = hd_in;
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t r0 = ctx->gpr[0]._u32[0];
    t_bypass = 1;
    ctx->host_depth++; spu_0000_at_007FA100_spu_func_00003D80(ctx); spu_drain_call(ctx, r0); ctx->host_depth--;
    spu_img_restore(ctx, si);
    t_bypass = 0;
    int reg = -1;
    for (int k = 0; k < 128 && reg < 0; k++)
        if ((k < 2 || k == 3 || k >= 80) && memcmp(&ctx->gpr[k], &g_nat[k], 16)) reg = k;
    uint32_t first = 0, bytes = 0;
    const uint8_t* lf = SPU_LS_BASE(ctx);
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 16) {
        if (!memcmp(lf + i, t->chk_nat + i, 16)) continue;
        for (uint32_t k = i; k < i + 16; k++)
            if (lf[k] != t->chk_nat[k] && !ez_dead(sp, k)) { if (!bytes) first = k; bytes++; }
    }
    s_st.cmp++;
    if (reg >= 0) s_st.bad_reg++;
    if (bytes) s_st.bad_ls++;
    if (reg >= 0 || bytes) {
        const unsigned long long nb = ++s_st.bad_all;
        if (nb <= 12)
            fprintf(stderr, "[edgezlib] check DIFFER #%llu: register r%d; %u local-store bytes differ (first at 0x%05X: lifted %02X native %02X)\n",
                    nb, reg, bytes, first, bytes ? lf[first] : 0, bytes ? t->chk_nat[first] : 0);
    }
    s_st.in_bytes += g_in[6]._u32[0]; s_st.out_bytes += g_in[4]._u32[0];
    ctx->pc = ctx->gpr[0]._u32[0];
    return 1;
}

static int ez_entry(spu_context* ctx)
{
    if (t_bypass) { s_st.declined[DECL_BYPASS]++; return 0; }
    if (__builtin_expect(__atomic_load_n(&s_mode, __ATOMIC_ACQUIRE) < 0, 0)) {
        const char* e = getenv("PS3_NATIVE_EDGEZLIB");
        const int m = e && e[0] ? (e[0] == '2' ? 2 : e[0] != '0') : 1;
        fprintf(stderr, "[edgezlib] native Edge Zlib raw inflate (image %d, 0x%X): %s, zlib %s\n", EZ_IMAGE, EZ_INFLATE,
                m == 2 ? "check run against the lifted code" : m ? "on" : "off", zlibVersion());
        __atomic_store_n(&s_mode, m, __ATOMIC_RELEASE);
    }
    if (!s_mode) return 0;
    const unsigned long long n = ++s_st.calls;
    tick(n);
    if (s_mode == 2) {
        const int r = ez_check(ctx);
        if (r) s_st.native++;
        return r;
    }
    const uint32_t insz = ctx->gpr[6]._u32[0], outsz = ctx->gpr[4]._u32[0];
    unsigned why = 0;
    if (!ez_model(ctx, &why)) { s_st.declined[why]++; return 0; }
    s_st.native++; s_st.in_bytes += insz; s_st.out_bytes += outsz;
    return 1;
}

__attribute__((constructor)) static void ez_register(void)
{
    spu_native_register_resident(EZ_IMAGE, EZ_INFLATE, ez_entry);
}
