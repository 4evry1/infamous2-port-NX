/* aud_cbook_native.c -- inFAMOUS 2 (BCES01143): the Vorbis codebook builder of relocmod_008ff380 (image 315), the two hot loops, natively.
 * Switch build only (switch/natives/audio/); written for this port, not derived from another project.
 *
 * Where it is. relocmod_008ff380 (0x4A80 bytes, streamed into the audio SPURS thread's local store) sets a codebook up when a Wwise voice
 * starts: it counts the codeword lengths, assigns the codewords (a table of 32 "next free codeword" markers on the stack) and inserts every
 * codeword into a binary decode tree (an array of node pairs in the local store). It is lifted as ~290 small chunk functions that hand over
 * to each other with SPU_DIRECT, and the profile of runs 155 / 156 (hz-0.172-fp3g) has about 50 busy samples of 36,754 (0.14%, 0.28% of the audio
 * thread's own time) in two loops of it:
 *   WALK  chunks 0xC24 + 0xBD0: insert one codeword into the tree. Per bit of the codeword (r12 - r10 bits left, MSB first, r86 = the codeword):
 *         the child slot of the current node r5 is word (2 * r5 + bit) of the tree at r80; a zero slot is set to the node count r85, the
 *         slot's value becomes the current node; a node number >= r85 (a child that does not exist yet) is allocated first (r85 + 1,
 *         written as the node's first word, a 0 word after it).
 *   MARK  chunks 0xDF8 + 0xDD4: the loop over the 32 length markers: marker = 2 * marker, stored at r6; goes on while the next marker >> 1
 *         equals the previous marker.
 * Each lifted iteration is ~25 whole-quadword statements with every register in ctx->gpr[] and a SPU_DIRECT (tail call, interrupt and
 * stack-reset tests) between the two chunks, a chain of dependent local-store loads (node -> slot -> node); the native does the same
 * thing on 32-bit words in registers.
 *
 * Why it is exact (chunklanes.py, a taint analysis over the lifted module's chunk graph, proves both parts on the lifted C; see RESULT.md):
 *   A. both loops are closed on word 0: word 0 of everything they compute depends on word 0 of what they read (and on the local store), so the loops can
 *      run on the words alone.
 *   B. after the loop nothing observes words 1..3 of the registers the native writes, nor any word of the other registers the loops assign
 *      (they are overwritten before any read on every path to the end of the module: the exit chunk's whole future). WALK writes word 0 of r5, r10
 *      and r85; MARK writes word 0 of r5 and r6 (it would not even have to).
 * The local store is written exactly as the lifted loops write it: the same words, in the same order (a read-modify-write of a quadword changes
 * one word). Declined, before anything is written (the lifted chunk then runs): an address that is not word aligned (the lifted code would rotate
 * or insert at a byte offset), a walk of 0 or more than 64 bits, a marker count that is not 0..32 (the loop would run for ~2^32 passes).
 *
 * PS3_NATIVE_AUD_CBOOK: 0 or unset = off (DEFAULT: this native is proven on the host only, not yet on the console), 1 on, 2 a check run: the native runs
 * on a copy of the whole context, the lifted chunks run on the real one, the exit hooks (keys 0xC89 / 0xAF5, only called when g_aud_cbook_check is set)
 * compare the registers it writes and the whole 256 KB store. A first-use line, a first-run line and a stats line every 10 s ([aud-cbook]).
 * PS3_SPU_NATIVE=0 turns every native off. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_context.h"
#include "spu_helpers.h"
#include "aud_common.h"
#include "aud_float.h"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));

#define CB_IMAGE 315u            /* relocmod_008ff380 in relocmods_register.c (lift_post.py checks it) */
#define CB_WALK 0xC24u           /* the walk's first chunk; it exits to 0xC88 */
#define CB_WALK_EXIT 0xC89u      /* not a code address: the check run's comparison hook at the head of chunk 0xC88 */
#define CB_MARK 0xDF8u           /* the marker loop's first chunk; it exits to 0xAF4 */
#define CB_MARK_EXIT 0xAF5u      /* the same at the head of chunk 0xAF4 */
#define CB_MAX_WALK 64u          /* codeword bits (a codeword has at most 32; the lifted loop would run ~2^32 passes for a count of 0) */

/* digests of the lifted text the model was written for (funcgen.py digest_of; patch_lifted.py cbookwalk / cbookmark check them) */
#define AUD_CBOOK_C24_SHA "48101c9f65179632"   /* 27 statements */
#define AUD_CBOOK_BD0_SHA "5c975beff6e5b4e0"   /* 22 statements */
#define AUD_CBOOK_DF8_SHA "7d12823909bc12ea"   /* 12 statements */
#define AUD_CBOOK_DD4_SHA "c904da1234498e5f"   /* 10 statements */
/* the digest of the whole lifted module (patch_lifted.py module_digest: every function, hooks ignored): the lane proof (test/run_proof_cbook.sh) read all of it
 * (everything reachable from the loops' exits), so a lift that differs anywhere stops the lift step until the proof has been run on it again */
#define AUD_CBOOK_MODULE_SHA "67762e18ef4feabf"

/* ---- the two loops on words (no context, no mode: the replay test and the micro-benchmark call these) -------------------------------------------- */
static inline uint32_t cb_ld(const uint8_t* ls, uint32_t a) { return aud_ld32(ls, a & (SPU_LS_MASK & ~3u)); }
static inline void cb_st(uint8_t* ls, uint32_t a, uint32_t v) { aud_st32(ls, a & (SPU_LS_MASK & ~3u), v); }

/* WALK. In: node r5, bits left count = r12 - r10, tree base r80, node count r85, codeword r86, the word r13 (0 in the module: the second word of a new node).
 * Out: r5, r10 and r85 as the lifted chunks leave them. Returns the number of passes. Statement by statement what chunks 0xC24 / 0xBD0 do, per pass:
 *   r32 = r10 - r12; r31 = rotm(r86, r32) (a logical right shift by (r12 - r10) & 63, 0 from 32 up); r7 = r31 & 1;
 *   r30 = cgt(r85, r5) (signed): yes -> 0xC24's body: r46 = (r7 + 2 * r5) << 2; r10 += 1; r54 = word at r80 + r46; a zero word is replaced by r85
 *   (quadword read-modify-write); r5 = the word at r80 + r46 again;
 *   no -> 0xBD0: r85 += 1; the word at r80 + 8 * r5 = r85; the word after it = r13; r10 += 1; r5 = the word at r80 + r46. */
static inline unsigned cb_walk(uint8_t* ls, uint32_t* p5, uint32_t* p10, uint32_t* p85, uint32_t r12, uint32_t r80, uint32_t r86, uint32_t r13)
{
    uint32_t r5 = *p5, r10 = *p10, r85 = *p85;
    unsigned passes = 0;
    for (;;) {
        const uint32_t sh = (r12 - r10) & 63u;
        const uint32_t bit = sh < 32u ? (r86 >> sh) & 1u : 0u;
        const uint32_t off = (bit + r5 + r5) << 2;
        passes++;
        r10++;
        if ((int32_t)r85 > (int32_t)r5) {
            const uint32_t a = r80 + off;
            uint32_t w = cb_ld(ls, a);
            if (w == 0) { w = r85; cb_st(ls, a, w); }
            r5 = w;
        } else {
            r85++;
            const uint32_t a = r80 + (r5 << 3);
            cb_st(ls, a, r85);
            cb_st(ls, a + 4u, r13);
            r5 = cb_ld(ls, r80 + off);
        }
        if (r10 == r12) break;
    }
    *p5 = r5; *p10 = r10; *p85 = r85;
    return passes;
}

/* MARK. In: counter r5 (<= 32), pointer r6, marker r7, previous marker r8. Chunk 0xDF8: r7 = r7 + r7; the word at r6 = r7; r5 += 1; leave at 33.
 * Chunk 0xDD4: r6 += 4; r3 = the word at r6; r13 = r3 >> 1; leave when r13 != r8; r8 = r3; back to 0xDF8. Out: r5, r6 (word 0 of each). */
static inline unsigned cb_mark(uint8_t* ls, uint32_t* p5, uint32_t* p6, uint32_t r7, uint32_t r8)
{
    uint32_t r5 = *p5, r6 = *p6;
    unsigned passes = 0;
    for (;;) {
        r7 += r7;
        cb_st(ls, r6, r7);
        r5++;
        passes++;
        if (r5 == 33u) break;
        r6 += 4u;
        const uint32_t r3 = cb_ld(ls, r6);
        if ((r3 >> 1) != r8) break;
        r8 = r3;
    }
    *p5 = r5; *p6 = r6;
    return passes;
}

/* ---- the hooks ---------------------------------------------------------------------------------------------------------------------------------- */
enum { K_WALK = 0, K_MARK = 1, K_N = 2 };
enum { DECL_ALIGN = 0, DECL_COUNT, DECL_N };
typedef struct { unsigned long long calls, native, passes, declined[DECL_N], cmp, bad; } CbStat;
static CbStat s_st[K_N];
static int s_mode = -1;
static AudLog s_log[K_N];
int g_aud_cbook_check;                       /* 1 in the check run: the exit hooks are only called then (patch_lifted.py guards the call) */
#define ADD(f, n) __atomic_fetch_add(&(f), (n), __ATOMIC_RELAXED)
static inline unsigned long long bump(unsigned long long* p)
{
    const unsigned long long v = __atomic_load_n(p, __ATOMIC_RELAXED) + 1;       /* the audio thread only; a lost increment would only move a diagnostic line */
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
    return v;
}

static void stats(int k, unsigned long long n)
{
    fprintf(stderr, "[aud-cbook] 10s stats, %s: %llu calls: native %llu (%llu passes), declined %llu (alignment %llu, pass count %llu)", k ? "marker loop" : "tree walk", n,
            s_st[k].native, s_st[k].passes, s_st[k].calls - s_st[k].native, s_st[k].declined[DECL_ALIGN], s_st[k].declined[DECL_COUNT]);
    if (s_mode == 2) fprintf(stderr, ", check: compared %llu, differ %llu", s_st[k].cmp, s_st[k].bad);
    fputc('\n', stderr);
}

static int cb_mode(void)
{
    int m = __atomic_load_n(&s_mode, __ATOMIC_ACQUIRE);
    if (__builtin_expect(m < 0, 0)) {
        const char* e = getenv("PS3_NATIVE_AUD_CBOOK");
        m = (e && e[0]) ? (e[0] == '2' ? 2 : e[0] != '0') : 0;             /* default OFF */
        int unset = -1;
        __atomic_store_n(&g_aud_cbook_check, m == 2, __ATOMIC_RELEASE);
        if (__atomic_compare_exchange_n(&s_mode, &unset, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            fprintf(stderr, "[aud-cbook] native codebook builder loops (image %u at 0x%X tree walk, 0x%X marker loop; lifted text %s %s %s %s): %s\n", CB_IMAGE, CB_WALK, CB_MARK,
                    AUD_CBOOK_C24_SHA, AUD_CBOOK_BD0_SHA, AUD_CBOOK_DF8_SHA, AUD_CBOOK_DD4_SHA,
                    m == 2 ? "check run against the lifted chunks" : m ? "on" : "off (PS3_NATIVE_AUD_CBOOK=1 turns it on, =2 is a check run)");
    }
    return m;
}

typedef struct { int valid; spu_context* ctx; } Shadow;
static _Thread_local Shadow t_sh[K_N];

/* the state to run the native on in a check run: a copy of the whole context (and, where the store is not inside the context, of the store) */
static spu_context* shadow_of(int k, const spu_context* ctx)
{
    spu_context* s = t_sh[k].ctx;
    if (!s && !(s = t_sh[k].ctx = (spu_context*)aligned_alloc(64, (sizeof(spu_context) + 63) & ~(size_t)63))) return NULL;
    memcpy(s, ctx, sizeof(spu_context));
#if !(defined(SPU_LS_FASTPATH) && SPU_LS_FASTPATH)
    s->ls = s->ls_store;                                            /* the store is the shadow's own */
    memcpy(SPU_LS_BASE(s), SPU_LS_BASE(ctx), SPU_LS_SIZE);
#endif
    return s;
}

/* WALK. Decline: r80 or r13's use needs word alignment (r80 low bits); the pass count r12 - r10 must be 1..CB_MAX_WALK */
static int walk_try(spu_context* ctx, spu_context* on)
{
    const uint32_t r80 = ctx->gpr[80]._u32[0], r12 = ctx->gpr[12]._u32[0], r10 = ctx->gpr[10]._u32[0];
    if (r80 & 3u) { ADD(s_st[K_WALK].declined[DECL_ALIGN], 1); return 0; }
    const uint32_t n = r12 - r10;
    if (n == 0 || n > CB_MAX_WALK) { ADD(s_st[K_WALK].declined[DECL_COUNT], 1); return 0; }
    uint32_t r5 = on->gpr[5]._u32[0], r10o = on->gpr[10]._u32[0], r85 = on->gpr[85]._u32[0];
    const unsigned passes = cb_walk(SPU_LS_BASE(on), &r5, &r10o, &r85, r12, r80, on->gpr[86]._u32[0], on->gpr[13]._u32[0]);
    on->gpr[5]._u32[0] = r5; on->gpr[10]._u32[0] = r10o; on->gpr[85]._u32[0] = r85;
    ADD(s_st[K_WALK].passes, passes);
    return 1;
}

static int mark_try(spu_context* ctx, spu_context* on)
{
    const uint32_t r5 = ctx->gpr[5]._u32[0], r6 = ctx->gpr[6]._u32[0];
    if (r6 & 3u) { ADD(s_st[K_MARK].declined[DECL_ALIGN], 1); return 0; }
    if (r5 > 32u) { ADD(s_st[K_MARK].declined[DECL_COUNT], 1); return 0; }
    uint32_t n5 = r5, n6 = r6;
    const unsigned passes = cb_mark(SPU_LS_BASE(on), &n5, &n6, on->gpr[7]._u32[0], on->gpr[8]._u32[0]);
    on->gpr[5]._u32[0] = n5; on->gpr[6]._u32[0] = n6;
    ADD(s_st[K_MARK].passes, passes);
    return 1;
}

static int hook(spu_context* ctx, int k)
{
    const int m = cb_mode();
    if (!m) return 0;
    const unsigned long long call = bump(&s_st[k].calls);
    if (aud_stats_due(&s_log[k], call)) stats(k, call);
    if (m == 2) {                                   /* run on a copy; the lifted chunks run on the real context; the exit hook compares */
        t_sh[k].valid = 0;
        spu_context* sh = shadow_of(k, ctx);
        if (!sh) return 0;
        if (!(k == K_WALK ? walk_try(ctx, sh) : mark_try(ctx, sh))) return 0;
        t_sh[k].valid = 1;
        return 0;
    }
    if (!(k == K_WALK ? walk_try(ctx, ctx) : mark_try(ctx, ctx))) return 0;
    bump(&s_st[k].native);
    if (aud_first_run(&s_log[k])) fprintf(stderr, "[aud-cbook] first native run: %s (r5 0x%X)\n", k ? "marker loop" : "tree walk", ctx->gpr[5]._u32[0]);
    return 1;
}
int aud_cbook_walk_hook(spu_context* ctx) { return hook(ctx, K_WALK); }
int aud_cbook_mark_hook(spu_context* ctx) { return hook(ctx, K_MARK); }

/* after the loop (the lifted chunks' exit chunk): only the check run has anything to do */
static int exit_hook(spu_context* ctx, int k)
{
    if (cb_mode() != 2 || !t_sh[k].valid) return 0;
    t_sh[k].valid = 0;
    const spu_context* sh = t_sh[k].ctx;
    static const unsigned char regs[K_N][3] = { { 5, 10, 85 }, { 5, 6, 5 } };
    int bad_reg = -1;
    for (int i = 0; i < 3; i++)
        if (ctx->gpr[regs[k][i]]._u32[0] != sh->gpr[regs[k][i]]._u32[0]) { bad_reg = regs[k][i]; break; }
    const int ls_bad = memcmp(SPU_LS_BASE(ctx), SPU_LS_BASE(sh), SPU_LS_SIZE) != 0;
    ADD(s_st[k].cmp, 1);
    if (aud_first_run(&s_log[k])) fprintf(stderr, "[aud-cbook] first check run: %s, native and lifted chunks compared (registers + whole local store)\n", k ? "marker loop" : "tree walk");
    if (bad_reg >= 0 || ls_bad) {
        const unsigned long long nb = __atomic_add_fetch(&s_st[k].bad, 1, __ATOMIC_RELAXED);
        if (nb <= 12)
            fprintf(stderr, "[aud-cbook] check DIFFER #%llu (%s): register %d %s, local store %s\n", nb, k ? "marker loop" : "tree walk", bad_reg,
                    bad_reg >= 0 ? "differs" : "same", ls_bad ? "differs" : "same");
    }
    return 0;
}
int aud_cbook_walk_exit(spu_context* ctx) { return exit_hook(ctx, K_WALK); }
int aud_cbook_mark_exit(spu_context* ctx) { return exit_hook(ctx, K_MARK); }

__attribute__((constructor)) static void aud_cbook_register(void)
{
    spu_native_register((int)CB_IMAGE, CB_WALK, aud_cbook_walk_hook);
    spu_native_register((int)CB_IMAGE, CB_WALK_EXIT, aud_cbook_walk_exit);
    spu_native_register((int)CB_IMAGE, CB_MARK, aud_cbook_mark_hook);
    spu_native_register((int)CB_IMAGE, CB_MARK_EXIT, aud_cbook_mark_exit);
}
