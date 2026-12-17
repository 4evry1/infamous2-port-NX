/* edge223_gpu.h (edge-gpu, 2026-12-05; included by edge223_native.c before its hooks): the SPU side of Edge GPU skinning
 * (codex-work/2026-12-05/edge-gpu: DESIGN.md sections 3 and 7, RESULT.md). P2 proved it in the job replay; P3 adds the console
 * path: a deferred segment's inputs go to the GPU ring at its vertex PUT and are published (engine/runtime/spu/spu_edge_gpu.h),
 * the PUT carries a stamp in place of the vertexes, and the draw that reads them has its slots filled by a compute dispatch
 * (edge_slots.comp, rsx_vulkan_backend.c). Needs PS3RECOMP_MESH_TRIM=0 (the game's culling reads skinned positions: with it on
 * nothing is deferred) and a GPU with fp32 round-toward-zero and flush-to-zero (else the ring is never made: nothing deferred).
 *
 * PS3RECOMP_EDGE_GPUSKIN
 *   0  off (default).
 *   1  record: a skinned segment's skinning (0xD0A8) and its vertex output (0x99E8 X11Y11Z10, 20 bytes a vertex; 0x9950 float3,
 *      12 bytes) are recorded as a work item instead of computed; the vertex PUT binds the item to the ring address it goes to.
 *      The streams stay as the decompression left them. Code that would read them first makes the segment the CPU's again
 *      (materialize): a cull that reads positions (the game's culling, PS3RECOMP_MESH_TRIM=1: then nothing is deferred), an
 *      output kernel other than the two, the compression kernel declining, the blend shapes (0x41F8).
 *   2  check: the CPU computes everything as before and the item is recorded too; at the vertex PUT the item's output (the GPU
 *      kernel's arithmetic, in C: p1/model.c) is compared with the bytes the CPU made.
 * PS3RECOMP_EDGE_GPUSKIN_TEST=1 (job replay, mode 1): the CPU's result is computed on a side copy of the LS; the PUT gets the
 *   item's bytes (the CPU's for the padding vertexes, index >= numv, which are never drawn), so the replay oracle checks the
 *   deferral end to end. The replay's recordings ran the game's culling, which reads the skinned positions: the cull gets the
 *   CPU's streams for its call and the LS goes back to the unskinned ones after.
 *   =3 (job replay, mode 1): as 1, and every item a console PUT would publish goes into a host ring through the console path
 *   (header, inputs, table, stamp), is found again by its address and stamp and materialized from the ring as the renderer's
 *   fallback does; the bytes must equal the model's (the round trip of the ring layout edge_slots.comp reads).
 * P2_DUMP=<file>: every finished item with the CPU's output bytes (the GLSL kernel's test on a Vulkan device).
 */
#include <pthread.h>
#include "spu_edge_gpu.h"
extern void (*g_spu_put_ls_hook)(spu_context* spu, uint32_t lsa, uint32_t ea, uint32_t size);
#if defined(__SWITCH__)
#include "spu_host_put.h"
#endif
extern void spu_native_dead_ls(uint32_t lo, uint32_t hi);

enum { EG_NONE, EG_SKINNED, EG_CULLED, EG_OUT };
enum { EGM_CULL, EGM_ENC_DECLINED, EGM_KERNEL, EGM_F3_INPUT, EGM_41F8, EGM_ENC_RANGE, EGM_N };
static const char* const k_egm_name[EGM_N] = { "cull reads positions", "compression declined", "other output kernel",
                                               "float3 input", "blend shapes 0x41F8", "compression range" };
typedef struct { uint32_t w[4]; } EgV;
typedef struct {
    int state;
    uint32_t S, numv, n4, nn, n8, multi, renorm, r105, nst, maxi;
    uint32_t ls_in[5];                 /* LS address of each stream: 0 pos, 1..3 st, 4 s60 (0 none); skinned in place */
    uint32_t span[6][2]; int nspan;    /* what the skinning writes in the LS: the streams, the matrix scratch */
    uint32_t fmt, O, nout, end;        /* 1: X11Y11Z10 (0x99E8), 2: float3 (0x9950); the output [O, end) */
    uint32_t need;                     /* what the PUTs carry: [O, O + need), the quads of the numv vertexes (<= end - O) */
    int src[3];                        /* fmt 1: the stream behind U1..U3 (0..4), -1 = not skinned (a copy in the blob) */
    uint32_t scale[4], bias[4];
    uint32_t done, ea0, nput; int bound;
    int pub; uint64_t pseq; uint32_t npr, pr[4][3];   /* console: published (its stamp); the PUTs since: LS [lo, hi), EA */
    const uint8_t* ls;                 /* the LS of the job that deferred it (its PUTs bind it) */
    Skin k; uint32_t chunk, IW; int neon;   /* the skinning's call, for skin_cpu_run (blend shapes at 0x41F8) */
    uint8_t* buf; uint32_t len, cap;   /* inputs in LS byte order */
    spu_egpu_snapshot snapshot;        /* live weights and streams only, never the pose or padding */
    uint32_t o_pal, o_iw, o_in[5], o_static[3];
    uint32_t blend_count, blend_weight;
    int blend_candidate, blend_pending, active_tail;
    uint8_t *gpu, *cpu; uint32_t ocap; int have_gpu, have_cpu;
} EgItem;
static _Thread_local EgItem t_eg;
static _Thread_local uint8_t *t_eg_view, *t_eg_save, *t_eg_pre;   /* the test: the view, the cull's save, the spans as deferred */
/* g_eg_tmat (TEST=2): the test materializes as the console does; g_eg_dbg (P2_DEBUG=n): the first n items' outputs and PUTs */
static int g_eg_mode, g_eg_test, g_eg_tmat, g_eg_dbg, g_eg_ringtest;
static int g_eg_blend_direct, g_eg_blend_gpu;
static int g_eg_cpu_format;
static int g_eg_pad_blend;
static int g_eg_tail_blend;
static int g_eg_snapshot_reuse;
static int g_eg_late_plan;
enum { EDGE_BLEND_MIN_VERTICES = 32, EDGE_BLEND_COUNT_WORD = 30, EDGE_BLEND_WEIGHT_WORD = 31 };
_Static_assert(SPU_EGPU_HDR_WORDS > EDGE_BLEND_WEIGHT_WORD, "blend header layout");
static int g_eg_log_capacity;
static FILE* g_eg_dump;
static pthread_mutex_t g_eg_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned long long g_eg_rec, g_eg_nodefer_trim, g_eg_stale, g_eg_fin[3], g_eg_mat[EGM_N], g_eg_put_odd, g_eg_vtx, g_eg_vbad,
    g_eg_pad, g_eg_padbad, g_eg_tailbad, g_eg_snap_bytes, g_eg_target[4], g_eg_peek, g_eg_peek_mirror, g_eg_cull_none,
    g_eg_v_rec, g_eg_v_fin, g_eg_v_cull, g_eg_v_mat, g_eg_v_41f8,   /* vertexes (n4) of the segments recorded / output / culled whole / materialized */
    g_eg_nodefer_ring, g_eg_pub, g_eg_pub_cpu,   /* console: no ring room at the deferral; published; the model's bytes PUT instead */
    g_eg_rt_ok, g_eg_rt_bad, g_eg_rt_skip,       /* the ring test (TEST=3): round trips equal / differing / not published or raced */
    g_eg_bind_whole, g_eg_bind_head, g_eg_bind_late, g_eg_put_n, g_eg_put_incons, g_eg_put_maxn, g_eg_unpub;
    /* the binding PUT carries [O, O + need) whole / starts at or before O but ends short / starts past O; the item's PUTs; PUTs
     * whose EA is not the binding's offset by the LS distance; the most PUTs of one item */
#define EGADD(x, n) __atomic_fetch_add(&(x), (n), __ATOMIC_RELAXED)

/* ------------------------------------------------------------------ the kernel's arithmetic (p1/model.c, proven on the GPU) */
static inline float eg_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t eg_u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline uint32_t eg_fm(uint32_t a, uint32_t b) { return eg_u(eg_f(a) * eg_f(b)); }
static inline uint32_t eg_fma(uint32_t a, uint32_t b, uint32_t c) { return eg_u(__builtin_fmaf(eg_f(a), eg_f(b), eg_f(c))); }
static inline uint32_t eg_fms(uint32_t a, uint32_t b, uint32_t c) { return eg_u(__builtin_fmaf(eg_f(a), eg_f(b), -eg_f(c))); }
static inline uint32_t eg_canon(uint32_t r) { return (r & 0x7F800000u) ? r : 0; }
static inline uint32_t eg_be(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline void eg_wbe(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static inline EgV eg_ld(const uint8_t* p) { EgV v; for (int i = 0; i < 4; i++) v.w[i] = eg_be(p + 4 * i); return v; }
static inline EgV eg_yzx(EgV v) { return (EgV){ { v.w[1], v.w[2], v.w[0], v.w[3] } }; }
static inline EgV eg_zxy(EgV v) { return (EgV){ { v.w[2], v.w[0], v.w[1], v.w[3] } }; }
static const uint32_t k_eg_rsq_lut[64] = {
    0x350160, 0x34E954, 0x2F993D, 0x2F993D, 0x2AA523, 0x2AA523, 0x26190D, 0x26190D,
    0x21E4F9, 0x21E4F9, 0x1E00E9, 0x1E00E9, 0x1A5CD9, 0x1A5CD9, 0x16F8CB, 0x16F8CB,
    0x13CCC0, 0x13CCC0, 0x10CCB3, 0x10CCB3, 0x0E00AA, 0x0E00AA, 0x0B58A1, 0x0B58A1,
    0x08D498, 0x08D498, 0x067491, 0x067491, 0x043089, 0x043089, 0x020C83, 0x020C83,
    0x7FFDF4, 0x7FD1DE, 0x7859C8, 0x783DBA, 0x71559C, 0x71559C, 0x6AE57C, 0x6AE57C,
    0x64F561, 0x64F561, 0x5F7149, 0x5F7149, 0x5A4D33, 0x5A4D33, 0x55811F, 0x55811F,
    0x51050F, 0x51050F, 0x4CC8FE, 0x4CC8FE, 0x48D0F0, 0x48D0F0, 0x4510E4, 0x4510E4,
    0x4180D7, 0x4180D7, 0x3E24CC, 0x3E24CC, 0x3AF4C3, 0x3AF4C3, 0x37E8BA, 0x37E8BA
};
static uint32_t eg_rsq(uint32_t s)   /* fi(s, frsqest(s)) in integers, as rsq16 */
{
    const uint32_t i = (s >> 18) & 63, e = (s >> 23) & 0xFF;
    const int32_t A = (int32_t)((((k_eg_rsq_lut[i] >> 10) & 0x1FFF) | 0x2000) << 11), St = (int32_t)(k_eg_rsq_lut[i] & 0x3FF);
    const int32_t y = (int32_t)(s & 0x7FFFF);
    const int32_t mh = A - (int32_t)(((uint32_t)(St * y) + 255u) >> 8);
    const int below1 = 0x1000000 > mh;
    const uint32_t frac = (uint32_t)(below1 ? mh : (int32_t)((uint32_t)mh >> 1)) & 0x7FFFFF;
    uint32_t rexp = 190u - ((e + 1) >> 1);
    if (e == 0) rexp = 0xFF;
    if (below1) rexp -= 1;
    return rexp << 23 | frac;
}
static uint32_t g_eg_wt[256];   /* cuflt(b, 155) * 1/255 under the SPU rules: filled under CSR_FAST */
/* Filled once by eg_register; here again only if that did not run. [255] (non-zero) goes last with release, read with acquire:
 * a thread that sees it sees the whole table (SPU threads and the renderer's materializer all read it). */
static void eg_wt_init(void)
{
    if (__atomic_load_n(&g_eg_wt[255], __ATOMIC_ACQUIRE)) return;
    for (int b = 0; b < 255; b++) __atomic_store_n(&g_eg_wt[b], eg_fm(eg_u((float)b), INV255), __ATOMIC_RELAXED);
    __atomic_store_n(&g_eg_wt[255], eg_fm(eg_u(255.0f), INV255), __ATOMIC_RELEASE);
}
static EgV eg_renorm(EgV x)
{
    const uint32_t ss = eg_fma(x.w[2], x.w[2], eg_fma(x.w[1], x.w[1], eg_fm(x.w[0], x.w[0])));
    const uint32_t rr = eg_rsq(ss);
    const uint32_t f = (rr & 0x7FFFFFFFu) >= B_RSQ ? 0 : rr;
    EgV o;
    for (int l = 0; l < 3; l++) o.w[l] = eg_canon(eg_fm(x.w[l], f));
    o.w[3] = eg_canon(eg_fm(x.w[3], F1));
    return o;
}
enum { EG_POSITION = 1u, EG_NORMAL = 1u << 4, EG_ALL_STREAMS = (1u << 5) - 1u };

/* A padded lane may name a matrix beyond the converted palette. The
 * snapshot includes every matrix with nonzero weight, but its bits may
 * encode non-finite floats. Guest registers and the PUT suffix observe
 * the SPU results even when no draw consumes this lane. */
static inline Q eg_snapshot_quad(const uint8_t* src)
{
    return V4(eg_be(src), eg_be(src+4), eg_be(src+8), eg_be(src+12));
}

static inline int eg_active_weights(const uint8_t* pair)
{
    return (pair[0] | pair[2] | pair[4] | pair[6]) != 0;
}

static NOINL void eg_blend_padding(const EgItem* it, uint32_t v, EgV s[5])
{
    const uint8_t* pair = it->buf + it->o_iw + 8u*v;
    Q weights = spu_fm(spu_cuflt(V4(pair[0],pair[2],pair[4],pair[6]),155),
                       V4(INV255,INV255,INV255,INV255));
    Q row[3];
    for (unsigned j=0; j<3; ++j) {
        const uint8_t* pal = it->buf + it->o_pal + 16*j;
        Q terms[4];
        for (unsigned i=0; i<4; ++i)
            terms[i] = pair[2*i] ? eg_snapshot_quad(pal + 48u*pair[2*i+1]) : V4(0,0,0,0);
        Q acc = spu_fm(spl(weights,0),terms[0]);
        acc = spu_fma(spl(weights,1),terms[1],acc);
        acc = spu_fma(spl(weights,2),terms[2],acc);
        row[j] = spu_fma(spl(weights,3),terms[3],acc);
    }
    const Q translation = V4(row[0]._u32[3],row[1]._u32[3],row[2]._u32[3],0);
    row[0]._u32[3] = F1;
    row[1]._u32[3] = row[2]._u32[3] = 0;
    const Q p = eg_snapshot_quad(it->buf + it->o_in[0] + 16*v);
    const Q d = eg_snapshot_quad(it->buf + it->o_in[4] + 16*v);
    Q position = spu_fma(zxy(p),row[2],spu_fma(yzx(p),row[1],spu_fma(p,row[0],translation)));
    const Q delta = norm_q(cofactor_q(d,row[0],row[1],row[2]));
    if (v < it->blend_count) {
        const uint32_t w = it->blend_weight;
        position = spu_fma_lean(delta,V4(w,w,w,w),position);
    }
    memcpy(&s[0],&position,16);
    memcpy(&s[4],&delta,16);
}

static inline const uint8_t* eg_stream(const EgItem* it, uint32_t off, uint32_t v)
{
    if (it->snapshot.data && v < it->numv) return it->snapshot.data + (off - it->o_iw);
    return it->buf + off;
}

/* The selected streams of vertex v, as the CPU kernel leaves them under CSR_FAST. */
static void eg_vertex(const EgItem* it, uint32_t v, uint32_t streams, EgV s[5])
{
    if (!streams) return;
    const uint8_t* b = it->buf;
    memset(s, 0, 5 * sizeof(EgV));
    if (g_eg_tail_blend && v >= it->numv && v < it->n4 && it->multi &&
        (it->blend_count || it->blend_candidate) && it->r105 && it->renorm && !it->nst &&
        eg_active_weights(b + it->o_iw + 8u*v)) {
        eg_blend_padding(it,v,s);
        return;
    }
    if ((streams & EG_POSITION) && v < it->n4) s[0] = eg_ld(eg_stream(it,it->o_in[0],v) + 16 * v);
    const uint32_t directions = streams & (((1u << it->nst) - 1u) << 1);
    const int normal = it->r105 && ((streams & EG_NORMAL) || (it->blend_count && (streams & EG_POSITION)));
    if (v < it->nn) {
        for (uint32_t active = directions; active; active &= active - 1u) {
            const uint32_t i = (uint32_t)__builtin_ctz(active);
            s[i] = eg_ld(eg_stream(it,it->o_in[i],v) + 16 * v);
        }
        if (normal) s[4] = eg_ld(eg_stream(it,it->o_in[4],v) + 16 * v);
    }
    if (v < it->n4) {
        EgV q[3];
        if (it->multi) {
            const uint8_t* bw = eg_stream(it,it->o_iw,v) + 8 * v;
            static const uint8_t zero_matrix[48];
            const uint8_t* matrix[4];
            uint32_t weight[4];
            for (int j = 0; j < 4; j++) {
                weight[j] = g_eg_wt[bw[2 * j]];
                matrix[j] = bw[2 * j] ? b + it->o_pal + 48 * bw[2 * j + 1] : zero_matrix;
            }
            for (int x = 0; x < 3; x++)
                for (int l = 0; l < 4; l++) {
                    const unsigned offset = 16 * x + 4 * l;
                    uint32_t acc = eg_fm(weight[0], eg_be(matrix[0] + offset));
                    acc = eg_fma(weight[1], eg_be(matrix[1] + offset), acc);
                    acc = eg_fma(weight[2], eg_be(matrix[2] + offset), acc);
                    q[x].w[l] = eg_canon(eg_fma(weight[3], eg_be(matrix[3] + offset), acc));
                }
        } else {
            const uint32_t ix = b[it->o_iw + v];
            for (int x = 0; x < 3; x++) q[x] = eg_ld(b + it->o_pal + 48 * ix + 16 * x);
        }
        EgV A = q[0], B = q[1], C = q[2];
        const EgV T = { { A.w[3], B.w[3], C.w[3], 0 } };
        A.w[3] = F1; B.w[3] = 0; C.w[3] = 0;
        if (streams & EG_POSITION) {
            const EgV p = s[0];
            for (int l = 0; l < 4; l++)
                s[0].w[l] = eg_canon(eg_fma(eg_zxy(p).w[l], C.w[l], eg_fma(eg_yzx(p).w[l], B.w[l], eg_fma(p.w[l], A.w[l], T.w[l]))));
        }
        for (uint32_t active = directions; active; active &= active - 1u) {
            const uint32_t i = (uint32_t)__builtin_ctz(active);
            const EgV x = s[i];
            for (int l = 0; l < 4; l++)
                s[i].w[l] = eg_canon(eg_fma(eg_zxy(x).w[l], C.w[l], eg_fma(eg_yzx(x).w[l], B.w[l], eg_fm(x.w[l], A.w[l]))));
        }
        if (normal) {
            EgV d1, d2, d3;
            for (int l = 0; l < 4; l++) {
                d1.w[l] = eg_fms(eg_yzx(A).w[l], eg_zxy(A).w[l], eg_fm(eg_zxy(C).w[l], eg_yzx(B).w[l]));
                d2.w[l] = eg_fms(eg_zxy(B).w[l], eg_yzx(B).w[l], eg_fm(eg_yzx(C).w[l], eg_zxy(A).w[l]));
                d3.w[l] = eg_fms(eg_yzx(C).w[l], eg_zxy(C).w[l], eg_fm(eg_zxy(B).w[l], eg_yzx(A).w[l]));
            }
            const EgV x = s[4];
            for (int l = 0; l < 4; l++)
                s[4].w[l] = eg_canon(eg_fma(d3.w[l], eg_zxy(x).w[l], eg_fma(d2.w[l], eg_yzx(x).w[l], eg_fm(d1.w[l], x.w[l]))));
        }
    }
    if (it->renorm && v < it->n8) {
        for (uint32_t active = directions; active; active &= active - 1u) {
            const uint32_t i = (uint32_t)__builtin_ctz(active);
            s[i] = eg_renorm(s[i]);
        }
        if (normal) s[4] = eg_renorm(s[4]);
    }
    if ((streams & EG_POSITION) && v < it->blend_count)
        for (int l = 0; l < 4; ++l)
            s[0].w[l] = eg_canon(eg_fma(s[4].w[l], it->blend_weight, s[0].w[l]));
}
static inline uint32_t eg_pack(EgV v, const uint32_t* scale, const uint32_t* bias)
{
    uint32_t c[3];
    for (int l = 0; l < 3; l++) {
        const float f = eg_f(eg_fma(scale[l], v.w[l], bias[l]));
        c[l] = f >= 1.0f ? 0x7FFFFFFFu : f <= -1.0f ? 0x80000000u : (uint32_t)(int32_t)(f * 2147483648.0f);
    }
    return (c[2] & 0xFFC00000u) | (c[1] >> 21) << 11 | c[0] >> 21;
}
/* a stream of vertex v for the output: skinned, or the copy of an unskinned one */
static inline EgV eg_src(const EgItem* it, int i, uint32_t v, const EgV s[5])
{
    return it->src[i] >= 0 ? s[it->src[i]] : eg_ld(it->buf + it->o_static[i] + 16 * v);
}
/* the vertex an output byte belongs to (the 0x99E8 tail: the last vertex) */
static inline uint32_t eg_vert_of(const EgItem* it, uint32_t a)
{
    if (it->fmt == 1) { const uint32_t v = (a - it->O) / 20; return v < it->nout ? v : it->nout - 1; }
    return (a - it->O) / 12;
}
/* the item's output bytes [O + lo, O + hi) into it->gpu at the same offsets, as the GPU kernel writes them (the 0x99E8 tail
 * pattern included): only the vertexes that cover the range */
static void eg_model_range(EgItem* it, uint32_t lo, uint32_t hi)
{
    const uint32_t csr = _mm_getcsr();
    _mm_setcsr(CSR_FAST);
    eg_wt_init();
    uint8_t* d = it->gpu;
    EgV s[5];
    if (it->fmt == 1) {
        uint32_t streams = 0;
        for (int i = 0; i < 3; i++)
            if (it->src[i] >= 0) streams |= 1u << it->src[i];
        const uint32_t vt = 20 * it->nout;   /* the tail's start */
        uint32_t v0 = lo / 20, v1 = (hi + 19) / 20;
        if (v1 > it->nout) v1 = it->nout;
        if (hi > vt && it->nout && v0 > it->nout - 1) v0 = it->nout - 1;   /* the tail needs the last vertex's n, t */
        uint32_t n = 0, t = 0;
        for (uint32_t v = v0; v < v1 || (hi > vt && v < it->nout); v++) {
            eg_vertex(it, v, streams, s);
            const EgV p = eg_src(it, 0, v, s);
            n = eg_pack(eg_src(it, 1, v, s), it->scale, it->bias); t = eg_pack(eg_src(it, 2, v, s), it->scale, it->bias);
            uint8_t* o = d + 20 * v;
            eg_wbe(o, p.w[0]); eg_wbe(o + 4, p.w[1]); eg_wbe(o + 8, p.w[2]); eg_wbe(o + 12, n); eg_wbe(o + 16, t);
        }
        /* past the last vertex: (n, t, 0, 0) of the last one, repeated from 32 bytes after the last step's start */
        const uint8_t pat[16] = { n >> 24, n >> 16, n >> 8, n, t >> 24, t >> 16, t >> 8, t };
        const uint32_t g = vt - 8;
        for (uint32_t a = vt > lo ? vt : lo; a < hi; a++) d[a] = pat[(a - g) & 15];
    } else {
        for (uint32_t v = lo / 12; 12 * v < hi; v++) {
            eg_vertex(it, v, EG_POSITION, s);
            for (int l = 0; l < 3; l++) eg_wbe(d + 12 * v + 4 * l, s[0].w[l]);
        }
    }
    _mm_setcsr(csr);
}
/* the item's output bytes [O, end) into it->gpu */
static void eg_model_out(EgItem* it)
{
    eg_model_range(it, 0, it->end - it->O);
    it->have_gpu = 1;
}
/* at the deferral: what the kernel writes past the PUT's quads [O + need, end), into the LS now. The PUTs never carry it, but a
 * later PUT's unwritten bytes can (a 0xF0 record placed over the end of an earlier, longer output); a few padding vertexes and
 * the 0x99E8 tail. The test: the model's below numv, the CPU's padding (as at the PUT). */
static void eg_write_past(uint8_t* ls, EgItem* it)
{
    const uint32_t n = it->end - it->O;
    if (it->need >= n) return;
    if (g_eg_test) {
        if (!it->have_gpu) eg_model_out(it);
        for (uint32_t a = it->O + it->need; a < it->end; a++) ls[a] = (eg_vert_of(it, a) < it->numv ? it->gpu : it->cpu)[a - it->O];
    } else {
        eg_model_range(it, it->need, n);
        memcpy(ls + it->O + it->need, it->gpu + it->need, n - it->need);
    }
}

/* the bytes the segment's PUTs carry: its numv vertexes to the end of their last quad (the padding vertexes past that never
 * leave the LS; the job replay shows the vertex PUTs end there, not at the kernel's last quad) */
static inline uint32_t eg_need(const EgItem* it)
{
    const uint32_t vs = it->fmt == 1 ? 20 : 12, e = ((it->O + vs * it->numv + 15) & ~15u);
    return (e < it->end ? e : it->end) - it->O;
}
/* ------------------------------------------------------------------ the item */
static void eg_reserve(EgItem* it, uint32_t n)
{
    if (it->len + n > it->cap) {
        it->cap = (it->len + n) * 2 + 4096;
        if (!(it->buf = (uint8_t*)realloc(it->buf, it->cap))) abort();
    }
}
static void eg_append(EgItem* it, const uint8_t* p, uint32_t n)
{
    eg_reserve(it,n);
    memcpy(it->buf + it->len, p, n);
    if (unlikely(t_edge241.sampling)) t_edge241.window.stage += n;
    it->len += n;
}
static void eg_drop(EgItem* it)
{
    if (it->snapshot.data) spu_egpu_snapshot_release(&it->snapshot);
    it->snapshot.binding = 0;
    it->state = EG_NONE; it->bound = 0; it->pub = 0; it->have_gpu = it->have_cpu = 0;
}

/* Borrow only after matching every live byte. Static attributes may still
 * be appended at encode time, so publication checks the final layout again. */
static int eg_take_snapshot(EgItem* it, const uint8_t* ls)
{
    if (!it->multi || !it->ls_in[0] || !it->numv || it->numv > it->n4 ||
        !spu_egpu_resident_enabled()) return 0;
    const uint32_t pal=4*SPU_EGPU_HDR_WORDS+it->len;
    uint32_t h[SPU_EGPU_HDR_WORDS]={[1]=1,[2]=it->n4,[3]=it->nn,[5]=it->numv,[7]=pal};
    const uint8_t *parts[20]={[7]=ls+(it->IW&LSQ)};
    uint32_t end=pal+8*it->n4;
    for (unsigned j=0;j<5;j++) if (it->ls_in[j]) {
        h[8+j]=end/4;
        parts[8+j]=ls+it->ls_in[j];
        end+=16*(j ? it->nn : it->n4);
    }
    h[28]=end;
    return spu_egpu_snapshot_take(&it->snapshot,h,it->numv,parts);
}

/* Keep the same offsets and capacity as the contiguous representation.
 * The skipped prefix is never read until restored or supplied by the
 * resident mirror. A suffix includes the final group's active tail lanes. */
static void eg_append_stream(EgItem* it,const uint8_t* src,uint32_t n,uint32_t width)
{
    const uint32_t skip=it->snapshot.data ? width*it->numv : 0;
    eg_reserve(it,n);
    if (n>skip) memcpy(it->buf+it->len+skip,src+skip,n-skip);
    if (unlikely(t_edge241.sampling) && n>skip) t_edge241.window.stage += n-skip;
    it->len+=n;
}

static void eg_restore_snapshot(EgItem* it)
{
    if (!it->snapshot.data) return;
    memcpy(it->buf+it->o_iw,it->snapshot.data,8*it->numv);
    if (unlikely(t_edge241.sampling)) t_edge241.window.restore += 8*it->numv;
    for (unsigned j=0;j<5;j++) if (it->ls_in[j]) {
        memcpy(it->buf+it->o_in[j],it->snapshot.data+(it->o_in[j]-it->o_iw),16*it->numv);
        if (unlikely(t_edge241.sampling)) t_edge241.window.restore += 16*it->numv;
    }
    spu_egpu_snapshot_release(&it->snapshot);
}
static uint8_t* eg_tls_ls(uint8_t** slot)
{
    if (!*slot && !(*slot = (uint8_t*)_aligned_malloc(SPU_LS_SIZE, 64))) abort();
    return *slot;
}
/* the test: a span byte as the CPU would have it: the skinning's (the side LS's) unless code after the skinning wrote the byte
 * (it differs from what it was when the segment was deferred) */
static inline uint8_t eg_merged(const uint8_t* ls, uint32_t a) { return ls[a] == t_eg_pre[a] ? t_eg_side[a] : ls[a]; }
static void eg_merge_spans(uint8_t* dst, const uint8_t* ls, const EgItem* it)
{
    for (int i = 0; i < it->nspan; i++)
        for (uint32_t a = it->span[i][0]; a < it->span[i][1]; a++) dst[a] = eg_merged(ls, a);
}
/* debug (P2_DEBUG): where the side LS differs from the LS outside the item's spans (what the skinning wrote that the test loses) */
static void eg_dbg_outside(const uint8_t* ls, const EgItem* it, const char* where)
{
    if (g_eg_dbg <= 0 || !g_eg_test || !t_eg_side) return;
    int shown = 0;
    for (uint32_t a = 0; a < SPU_LS_SIZE && shown < 8;) {
        int in = 0;
        for (int i = 0; i < it->nspan; i++) if (a >= it->span[i][0] && a < it->span[i][1]) { in = 1; a = it->span[i][1]; break; }
        if (in) continue;
        if (ls[a] == t_eg_side[a]) { a++; continue; }
        uint32_t z = a;
        while (z < SPU_LS_SIZE && ls[z] != t_eg_side[z]) z++;
        fprintf(stderr, "[edge-gpu dbg] %s: side differs outside the spans at [0x%05X, 0x%05X)\n", where, a, z);
        shown++; a = z;
    }
    for (int i = 0; i < it->nspan; i++) fprintf(stderr, "[edge-gpu dbg]   span [0x%05X, 0x%05X)\n", it->span[i][0], it->span[i][1]);
}
/* an item the job never output, found at the next segment (the culled-whole ones end at the cull: eg_cull_post) */
static void eg_stale(uint8_t* ls, EgItem* it)
{
    (void)ls;
    EGADD(g_eg_stale, 1);
    eg_drop(it);
}
/* the segment is the CPU's again: the streams the skinning would have left go into the LS (the test: the side LS's, exact, the
 * scratch too; else the model's streams, every vertex), and the item is dropped */
static void eg_materialize(uint8_t* ls, EgItem* it, int why)
{
    EGADD(g_eg_mat[why], 1); EGADD(g_eg_v_mat, it->n4); if (why == EGM_41F8) EGADD(g_eg_v_41f8, it->n4);
    if (it->blend_candidate) SPU_EGPU_ADD(blend_materialized, 1);
    if (g_eg_dbg > 0) fprintf(stderr, "[edge-gpu dbg] materialize S 0x%05X numv %u: %s\n", it->S, it->numv, k_egm_name[why]);
    if (g_eg_mode == 1) {
        if (g_eg_test && !g_eg_tmat) {
            eg_merge_spans(ls, ls, it);
        } else if (why == EGM_41F8 && !it->blend_count) {
            /* right after the skinning (0x41F8 is its next call): the LS still holds the skinning's inputs, the CPU run is exact */
            skin_cpu_run(ls, it->k, it->S, it->n4, it->chunk, it->IW, it->neon);
        } else {
            const uint32_t csr = _mm_getcsr();
            _mm_setcsr(CSR_FAST);
            eg_wt_init();
            EgV s[5];
            for (uint32_t v = 0; v < it->nn; v++) {
                eg_vertex(it, v, EG_ALL_STREAMS, s);
                for (int i = 0; i < 5; i++) {
                    if (!it->ls_in[i] || (i == 0 && v >= it->n4)) continue;
                    for (int l = 0; l < 4; l++) eg_wbe(ls + ((it->ls_in[i] + 16 * v + 4 * l) & LSM), s[i].w[l]);
                }
            }
            _mm_setcsr(csr);
        }
    }
    eg_drop(it);
}
static int eg_next_uses_cpu_blend(const uint8_t* ls, const u128* gpr, const EgItem* it, uint32_t sp2)
{
    /* Image 223 returns to 0x5980, decodes the half at descriptor+24 via
     * 0xE200 and calls 0x41F8 for a positive weight. Only predict normal,
     * finite positives with the title's conversion constants in place. */
    const uint32_t descriptor = gpr[85]._u32[0];
    if (gpr[0]._u32[0] != 0x5980 || gpr[84]._u32[0] != it->S ||
        (descriptor & 15u) || descriptor < 0xF550 || descriptor > SPU_LS_SIZE - 32u)
        return 0;
    /* Eager skin writes and the epilogue must leave the subsequent guest
     * predicate intact. Accept only the layout with code/constants and the
     * blend descriptor below all those writes. */
    const uint32_t descriptor_end = descriptor + 32u;
    if (it->S < descriptor_end || sp2 < descriptor_end) return 0;
    const uint32_t half = (uint32_t)ls[descriptor + 24] << 8 | ls[descriptor + 25];
    if (half < 0x0400 || half >= 0x7C00) return 0;
    for (int i = 0; i < it->nspan; ++i)
        if (it->span[i][0] < descriptor_end) return 0;
    return be32(ls + 0xF500) == 0x80000000u && be32(ls + 0xF520) == 0x70000000u &&
           be32(ls + 0xF540) == 0x38000000u;
}

/* 0xD0A8, after palette conversion and stack setup. Return 0 to skin on
 * the CPU, 1 for deferred GPU work, or 2 for the replay's side store. */
/* Image 223. Never expose padding as live position data. */
static int eg_blend_layout(EgItem* it, const uint8_t* ls)
{
    it->active_tail = 0;
    const uint32_t p = it->ls_in[0], d = it->ls_in[4];
    if (it->numv != it->n4) {
        /* Even unused lanes feed the last skin group. Active weights need
         * exact SPU arithmetic for those lanes in the shadow and fallback. */
        const uint32_t start = it->IW & LSQ;
        if (!g_eg_pad_blend || !it->multi || !it->numv || it->numv > it->n4 ||
            it->n4 > SPU_LS_SIZE / 16 || it->n4 != ((it->numv + 3u) & ~3u) ||
            start > SPU_LS_SIZE - 8u * it->n4) return 0;
        for (uint32_t v = it->numv; v < it->n4; v++)
            it->active_tail |= eg_active_weights(ls + start + 8u*v);
        if (it->active_tail && !g_eg_tail_blend) return 0;
    }
    return it->n4 >= EDGE_BLEND_MIN_VERTICES &&
           it->n4 <= SPU_LS_SIZE / 16 && !(it->n4 & 3u) &&
           it->r105 && it->renorm && !it->nst && p && d && !((p | d) & 15u) &&
           (p + 16 * it->n4 <= d || d + 16 * it->nn <= p);
}

static int eg_blend_matches(const EgItem* it, uint32_t count, uint32_t delta,
                            uint32_t pos, u128 weight)
{
    const uint32_t w = weight._u32[0], mag = w & 0x7fffffffu;
    return count == it->n4 && pos == it->ls_in[0] && delta == it->ls_in[4] &&
           mag >= 0x00800000u && mag < 0x7f800000u &&
           w == weight._u32[1] && w == weight._u32[2] && w == weight._u32[3];
}

static int eg_skin_defer(uint8_t* ls, const u128* gpr, const Skin* k, uint32_t S, uint32_t numv, uint32_t n4, uint32_t IW, uint32_t chunk, uint32_t sp2, int neon)
{
    EgItem* it = &t_eg;
    if (!g_eg_mode) return 0;
    if (it->state != EG_NONE) eg_stale(ls, it);   /* a segment that was never output (culled whole) */
    if (g_eg_mode == 1 && !g_eg_test && !edge_cull_trim_off()) { EGADD(g_eg_nodefer_trim, 1); return 0; }
    if (!k->multi && n4 > 0x2000) return 0;
    const uint32_t n8 = (numv + 7) & ~7u, nn = k->renorm ? n8 : n4;
    it->ls = ls; it->k = *k; it->chunk = chunk; it->IW = IW; it->neon = neon; it->S = S; it->numv = numv; it->n4 = n4; it->nn = nn; it->n8 = n8;
    it->multi = k->multi; it->renorm = k->renorm; it->r105 = k->r105; it->nst = (uint32_t)k->nst; it->maxi = k->maxi;
    memset(it->ls_in, 0, sizeof it->ls_in);
    it->ls_in[0] = k->pos;
    for (int i = 0; i < k->nst; i++) it->ls_in[1 + i] = k->st[i];
    if (k->r105) it->ls_in[4] = k->s60;
    it->nspan = 0;
    it->span[it->nspan][0] = k->pos; it->span[it->nspan++][1] = k->pos + 16 * n4;
    for (int i = 0; i < k->nst; i++) { it->span[it->nspan][0] = k->st[i]; it->span[it->nspan++][1] = k->st[i] + 16 * nn; }
    if (k->r105) { it->span[it->nspan][0] = k->s60; it->span[it->nspan++][1] = k->s60 + 16 * nn; }
    it->span[it->nspan][0] = k->scr; it->span[it->nspan++][1] = k->scr + 48 * chunk + (k->scr != sp2 + 176 ? 16 : 0);
    for (int i = 0; i < it->nspan; i++) if (it->span[i][1] > SPU_LS_SIZE) return 0;
    it->blend_count = it->blend_weight = 0;
    it->blend_pending = 0;
    const int predicted = g_eg_blend_direct && g_eg_mode == 1 && eg_next_uses_cpu_blend(ls, gpr, it, sp2);
    it->blend_candidate = predicted && g_eg_blend_gpu && eg_blend_layout(it, ls);
    /* Format 255 is provisional. The output dispatcher may turn it into a
     * supported target. Only decline deferral for the observed unblended
     * 0x82 shape with no custom kernel. A misprediction just skins eagerly.
     * Keep eg_hook_9780 authoritative for every deferred segment. */
    if (g_eg_cpu_format && g_eg_mode == 1 && !predicted && k->r105 && !k->nst &&
        S <= SPU_LS_SIZE - 0xA8u && ls[S] == 0x82 && ls[S + 4] == 0xff &&
        !eg_be(ls + S + 0xA4)) {
        static _Thread_local uint32_t early;
        if (!(++early & 63u))
            fprintf(stderr, "[edge-format] worker early=%u\n", early);
        return 0;
    }
    if (predicted && !it->blend_candidate) {
        static _Thread_local uint64_t saved_bytes;
        static _Thread_local uint32_t direct_calls;
        saved_bytes += 48u * (k->maxi + 1u) + (k->multi ? 8u : 1u) * n4 +
                       16u * ((k->pos ? n4 : 0u) + nn * (uint32_t)(k->nst + k->r105));
        if ((++direct_calls & 0x3fffu) == 0)
            fprintf(stderr, "[edge-blend-direct] this worker: %u snapshots, %llu bytes avoided\n",
                    direct_calls, (unsigned long long)saved_bytes);
        return 0;
    }
    /* A direct CPU blend never needs ring space. Count only candidates that
     * reached the capacity hint. The actual PUT still checks the allocation. */
    if (g_eg_mode == 1 && !g_eg_test) {
        if (!spu_egpu_ready()) return 0;
        /* eg_ring_pieces: blended float3 has position and S60, no packed
         * static attributes. The final PUT is authoritative if the prediction
         * changes or another worker wins the remaining bytes. */
        const uint32_t shared = 4 * SPU_EGPU_HDR_WORDS + 48 * (k->maxi + 1) + 16 * n4;
        const uint32_t est = shared + (it->blend_candidate
            ? (((k->multi ? 8u : 1u) * n4 + 15u) & ~15u) + 16 * nn
            : 8 * n4 + 16 * nn * (uint32_t)(k->nst + k->r105) + 48 * n4 + 16 * 12);
        if (!spu_egpu_room(est)) {
            if (it->blend_candidate) SPU_EGPU_ADD(blend_no_room, 1);
            const unsigned long long rejected = EGADD(g_eg_nodefer_ring, 1) + 1;
            enum { EG_ROOM_LOG_INTERVAL = 4096 };
            if (g_eg_log_capacity && (rejected == 1 || !(rejected % EG_ROOM_LOG_INTERVAL)))
                fprintf(stderr, "[edge-room] generation=%u early_rejects=%llu estimate_bytes=%u\n",
                        spu_egpu_gen(), rejected, est);
            return 0;
        }
    }
    it->len = 0;
    it->o_pal = it->len; eg_append(it, ls + k->M, 48 * (k->maxi + 1));
    it->o_iw = it->len;
    if (g_eg_snapshot_reuse && g_eg_mode == 1) {
        const Edge241U64 start = edge241_timer();
        eg_take_snapshot(it,ls);
        if (unlikely(start)) t_edge241.window.snapshot += em_clock_ns() - start;
    }
    if (k->multi) eg_append_stream(it, ls + (IW & LSQ), 8 * n4,8);
    else {
        uint8_t b[0x2000];
        for (uint32_t v = 0; v < n4; v++) {
            const uint32_t a = IW + (v & ~1u);
            b[v] = ls[(v & 1) ? ((a & ~15u) + ((a + 1) & 15)) & LSM : a & LSM];
        }
        eg_append(it, b, n4);
    }
    for (int i = 0; i < 5; i++) {
        it->o_in[i] = it->len;
        if (it->ls_in[i]) eg_append_stream(it, ls + it->ls_in[i], 16 * (i == 0 ? n4 : nn),16);
    }
    it->state = EG_SKINNED;
    if (g_eg_dbg > 0) fprintf(stderr, "[edge-gpu dbg] defer S 0x%05X numv %u n4 %u nn %u multi %u renorm %u r105 %u nst %u pos 0x%05X\n", S, numv, n4, nn,
                              it->multi, it->renorm, it->r105, it->nst, it->ls_in[0]);
    it->bound = 0; it->done = 0; it->have_gpu = it->have_cpu = 0;
    EGADD(g_eg_rec, 1); EGADD(g_eg_snap_bytes, it->len); EGADD(g_eg_v_rec, n4);
    if (g_eg_mode == 2) return 0;
    if (g_eg_test) {
        memcpy(eg_tls_ls(&t_eg_side), ls, SPU_LS_SIZE);
        uint8_t* pre = eg_tls_ls(&t_eg_pre);
        for (int i = 0; i < it->nspan; i++) memcpy(pre + it->span[i][0], ls + it->span[i][0], it->span[i][1] - it->span[i][0]);
        for (int i = 0; i < it->nspan; i++) spu_native_dead_ls(it->span[i][0], it->span[i][1]);
        return 2;
    }
    return 1;
}
/* the test's view of the LS the CPU would have: the LS now with the skinning's spans merged in */
static uint8_t* eg_view(const uint8_t* ls, const EgItem* it)
{
    uint8_t* v = eg_tls_ls(&t_eg_view);
    memcpy(v, ls, SPU_LS_SIZE);
    eg_merge_spans(v, ls, it);
    return v;
}
static void eg_out_alloc(EgItem* it)
{
    const uint32_t n = it->end - it->O;
    if (n > it->ocap) {
        it->ocap = n + 256;
        if (!(it->gpu = (uint8_t*)realloc(it->gpu, it->ocap)) || !(it->cpu = (uint8_t*)realloc(it->cpu, it->ocap))) abort();
    }
}
/* 0xA798 (the cull), before and after its call; pre = 1: the LS holds the CPU's streams for the call (the test) */
static int eg_cull_pre(spu_context* ctx)
{
    EgItem* it = &t_eg;
    t_eg_cull_none = 0;
    if (it->state == EG_NONE) return 0;
    if (it->state != EG_SKINNED) { eg_stale(ctx->ls, it); return 0; }   /* left over from a segment never output */
    if (it->blend_pending) {
        eg_materialize(ctx->ls, it, EGM_41F8);
        return 0;
    }
    it->state = EG_CULLED;
    if (g_eg_mode != 1) return 0;
    const uint32_t R4 = edge_cull_trim_off() ? 0u : ctx->gpr[4]._u32[0];
    if (!R4) return 0;
    if (!g_eg_test) { eg_materialize(ctx->ls, it, EGM_CULL); return 0; }
    uint8_t* sv = eg_tls_ls(&t_eg_save);
    for (int i = 0; i < it->nspan; i++) {
        const uint32_t lo = it->span[i][0], n = it->span[i][1] - lo;
        memcpy(sv + lo, ctx->ls + lo, n);
        for (uint32_t a = lo; a < lo + n; a++) ctx->ls[a] = eg_merged(sv, a);
    }
    EGADD(g_eg_peek, 1);
    return 1;
}
static void eg_cull_post(spu_context* ctx, int peek, int ok)
{
    EgItem* it = &t_eg;
    /* culled whole: never output. The CPU would have left its streams skinned in the LS, and a later segment's padding vertexes
     * read what is left there: the test keeps the CPU's streams it gave the cull (on the console the padding is never drawn) */
    if (ok && t_eg_cull_none && it->state == EG_CULLED) { EGADD(g_eg_cull_none, 1); EGADD(g_eg_v_cull, it->n4); eg_drop(it); return; }
    if (!peek) return;
    if (!ok) { EGADD(g_eg_mat[EGM_CULL], 1); eg_drop(it); return; }   /* the lifted cull runs on the CPU's streams: the CPU's segment */
    /* back to the unskinned streams; a quad the cull wrote stays (and the side LS takes it) */
    for (int i = 0; i < it->nspan; i++)
        for (uint32_t a = it->span[i][0] & ~15u; a < it->span[i][1]; a += 16) {
            uint8_t m[16];
            for (int b = 0; b < 16; b++) m[b] = eg_merged(t_eg_save, a + b);
            if (!memcmp(ctx->ls + a, m, 16)) memcpy(ctx->ls + a, t_eg_save + a, 16);
            else { memcpy(t_eg_side + a, ctx->ls + a, 16); memcpy(t_eg_pre + a, t_eg_save + a, 16); EGADD(g_eg_peek_mirror, 1); }
        }
}
/* 0x9780 (vertex output, the jump on the format), before it: the kernel it will take must be one of the two */
static int eg_hook_9780(spu_context* ctx)
{
    EgItem* it = &t_eg;
    if (it->state != EG_CULLED) return 0;
    const uint8_t* ls = ctx->ls;
    const uint32_t S = ctx->gpr[3]._u32[0] & LSQ;
    const uint32_t fmt = ls[S + 4];
    const uint32_t target = fmt <= 4 ? eg_be(ls + 0x991C + 4 * fmt) : eg_be(ls + S + 0xA4);
    const int t = target == 0x99E8 ? 0 : target == 0x9950 ? 1 : (ls[S] & 0x10) ? 2 : 3;
    EGADD(g_eg_target[t], 1);
    if (t == 3 || (it->blend_count && t != 1)) { eg_materialize(ctx->ls, it, EGM_KERNEL);   /* (mode 2: counted, dropped) */ }
    return 0;
}
/* 0x9950 (float3 output, 12 bytes a vertex: x, y, z of each position), a chunk of 0x9780 going on at 0x98B0 */
static int eg_hook_9950(spu_context* ctx)
{
    EgItem* it = &t_eg;
    if (it->state != EG_CULLED) return 0;
    uint8_t* ls = ctx->ls;
    const uint32_t S = ctx->gpr[81]._u32[0] & LSQ, O = ctx->gpr[82]._u32[0] & LSM;
    const uint32_t in = eg_be(ls + S + 0x5C), numv = eg_be(ls + S + 8) >> 16;
    if (in != it->ls_in[0] || numv != it->numv || (O & 15)) {
        eg_materialize(ls, it, EGM_F3_INPUT);   /* (mode 2: counted, dropped) */
        return 0;
    }
    it->fmt = 2; it->O = O; it->nout = numv; it->end = O + 48 * ((numv + 3) >> 2); it->need = eg_need(it);
    if (it->end > SPU_LS_SIZE) { eg_materialize(ls, it, EGM_F3_INPUT);   /* (mode 2: counted, dropped) */ return 0; }
    it->state = EG_OUT;
    eg_out_alloc(it);
    if (g_eg_mode == 2) return 0;   /* the lifted loop writes them; the PUT compares */
    if (g_eg_test) {
        const uint8_t* v = eg_view(ls, it);
        for (uint32_t x = 0; 12 * x < it->end - O; x++) memcpy(it->cpu + 12 * x, v + in + 16 * x, 12);
        it->have_cpu = 1;
    }
    eg_write_past(ls, it);
    return 1;
}
/* 0x99E8 (X11Y11Z10), its kernel accepted the call: 1 = deferred (nothing written) */
static int eg_enc(uint8_t* ls, const Enc* k)
{
    EgItem* it = &t_eg;
    if (it->state != EG_CULLED) return 0;
    if (it->blend_count) { eg_materialize(ls, it, EGM_KERNEL); return 0; }
    const uint32_t U[3] = { k->U1, k->U2, k->U3 };
    if (k->n2 > it->n4) { eg_materialize(ls, it, EGM_ENC_RANGE);   /* (mode 2: counted, dropped) */ return 0; }
    for (int i = 0; i < 3; i++) {
        it->src[i] = -1;
        for (int s = 0; s < 5; s++) if (it->ls_in[s] && it->ls_in[s] == U[i]) it->src[i] = s;
        it->o_static[i] = it->len;
        if (it->src[i] < 0) eg_append(it, ls + U[i], 16 * k->n2);
    }
    it->fmt = 1; it->O = k->O & LSM; it->nout = k->n2; it->end = ENC_OUT_QUADS(k->O, k->n2); it->need = eg_need(it);
    if (g_eg_dbg > 0 && __atomic_fetch_sub(&g_eg_dbg, 1, __ATOMIC_RELAXED) > 0)
        fprintf(stderr, "[edge-gpu dbg] enc S 0x%05X numv %u n2 %u O 0x%05X (k.O 0x%X) end 0x%05X U 0x%X 0x%X 0x%X\n", it->S, it->numv, k->n2, it->O, k->O, it->end, k->U1, k->U2, k->U3);
    for (int i = 0; i < 4; i++) { it->scale[i] = k->scale._u32[i]; it->bias[i] = k->bias._u32[i]; }
    it->state = EG_OUT;
    eg_out_alloc(it);
    if (g_eg_mode == 2) return 0;
    if (g_eg_test) {
        uint8_t* v = eg_view(ls, it);
        enc_run(v, k);
        enc_tail(v, k);
        memcpy(it->cpu, v + it->O, it->end - it->O);
        it->have_cpu = 1;
    }
    eg_write_past(ls, it);
    return 1;
}
/* 0x99E8 declined (or off): the lifted chunk reads the streams */
static void eg_enc_declined(uint8_t* ls)
{
    EgItem* it = &t_eg;
    if (it->state != EG_CULLED) return;
    eg_materialize(ls, it, EGM_ENC_DECLINED);   /* (mode 2: counted, dropped) */
}
/* 0x41F8 (blend shapes, after the skinning): they read the positions */
static int eg_hook_41F8(spu_context* ctx)
{
    EgItem* it = &t_eg;
    if (it->state == EG_SKINNED) eg_dbg_outside(ctx->ls, it, "0x41F8");
    /* Leave the prologue in charge of the actual addresses and signed weight.
     * Refuse a second pass or a changed descriptor before its first read. */
    if (it->state == EG_SKINNED && it->blend_candidate && !it->blend_pending && !it->blend_count &&
        it->ls == ctx->ls && ctx->gpr[3]._u32[0] == it->S && it->S <= SPU_LS_SIZE - 0x70 &&
        eg_be(ctx->ls + it->S + 0x5C) == it->ls_in[0] &&
        eg_be(ctx->ls + it->S + 0x60) == it->ls_in[4]) {
        it->blend_pending = 1;
        return 0;
    }
    if (it->state == EG_SKINNED || it->state == EG_CULLED) { eg_materialize(ctx->ls, it, EGM_41F8);   /* (mode 2: counted, dropped) */ }
    return 0;
}
/* a finished item: compare the model with the CPU's bytes (every vertex below numv; the padding counted apart), dump it */
static void eg_finish(EgItem* it)
{
    const uint32_t n = it->end - it->O, vs = it->fmt == 1 ? 20 : 12, need = it->need;
    if (g_eg_dbg > 0 && __atomic_fetch_sub(&g_eg_dbg, 1, __ATOMIC_RELAXED) > 0)
        fprintf(stderr, "[edge-gpu dbg] finish fmt %u numv %u nout %u O 0x%05X need 0x%X end 0x%05X ea0 0x%08X\n", it->fmt, it->numv,
                it->nout, it->O, need, it->end, it->ea0);
    if (it->have_cpu && it->have_gpu) {
        /* what was PUT, a vertex at a time: below numv the drawn vertexes; past it the padding and the 0x99E8 tail (fmt 1,
         * past nout) up to the quad's end */
        for (uint32_t v = 0; vs * v < need; v++) {
            const uint32_t a = vs * v, z = a + vs < need ? a + vs : need;
            const int bad = memcmp(it->gpu + a, it->cpu + a, z - a) != 0;
            if (v < it->numv) { EGADD(g_eg_vtx, 1); if (bad) EGADD(g_eg_vbad, 1); }
            else if (it->fmt == 1 && v >= it->nout) { if (bad) EGADD(g_eg_tailbad, 1); }
            else { EGADD(g_eg_pad, 1); if (bad) EGADD(g_eg_padbad, 1); }
            if (bad && v < it->numv && __atomic_load_n(&g_eg_vbad, __ATOMIC_RELAXED) <= 8) {
                fprintf(stderr, "[edge-gpu] model differs: fmt %u numv %u vertex %u: cpu", it->fmt, it->numv, v);
                for (uint32_t w = a; w < z; w += 4) fprintf(stderr, " %08X", eg_be(it->cpu + w));
                fprintf(stderr, " model");
                for (uint32_t w = a; w < z; w += 4) fprintf(stderr, " %08X", eg_be(it->gpu + w));
                fprintf(stderr, "\n");
            }
        }
    }
    EGADD(g_eg_fin[it->fmt], 1); EGADD(g_eg_v_fin, it->n4);
    if (g_eg_dump && it->have_cpu) {
        eg_restore_snapshot(it);
        uint32_t h[48];
        memset(h, 0, sizeof h);
        h[0] = 0x31574745u;   /* 'EGW1' */
        h[1] = (uint32_t)sizeof h + it->len + n;
        h[2] = it->fmt; h[3] = it->numv; h[4] = it->n4; h[5] = it->nn; h[6] = it->n8; h[7] = it->multi; h[8] = it->renorm;
        h[9] = it->r105; h[10] = it->nst; h[11] = it->maxi; h[12] = it->nout; h[13] = n;
        for (int i = 0; i < 3; i++) h[14 + i] = (uint32_t)it->src[i];
        for (int i = 0; i < 4; i++) { h[17 + i] = it->scale[i]; h[21 + i] = it->bias[i]; }
        h[25] = it->o_pal; h[26] = it->o_iw;
        for (int i = 0; i < 5; i++) h[27 + i] = it->o_in[i];
        for (int i = 0; i < 3; i++) h[32 + i] = it->o_static[i];
        h[35] = it->len; h[36] = it->ea0; h[37] = it->O; h[38] = need;
        pthread_mutex_lock(&g_eg_mu);
        fwrite(h, sizeof h, 1, g_eg_dump); fwrite(it->buf, it->len, 1, g_eg_dump); fwrite(it->cpu, n, 1, g_eg_dump);
        pthread_mutex_unlock(&g_eg_mu);
    }
    eg_drop(it);
}
/* ------------------------------------------------------------------ the console (P3): the ring, the stamp, the materializer */
/* the item into the GPU ring (edge_slots.comp's header, then its inputs, each at 16 bytes) and the table; the stamp into the LS
 * at its first vertex, which the PUT now carries. 0 = no room or no table entry (the caller PUTs the model's bytes). */
#include "edge_upload.h"
#ifdef __SWITCH__
#include <hz_pose_link.h>
#endif
static uint32_t eg_put_piece(eg_upload_plan* plan, uint8_t* p, uint32_t base, uint32_t* at, const uint8_t* src, uint32_t n)
{
    const uint32_t a = (*at + 15u) & ~15u;
    if (plan) eg_upload_append(plan, a, src, n);
    if (p) memcpy(p + a, src, n);
    *at = a + n;
    return base + a;   /* the byte offset in the ring */
}
static uint32_t eg_ring_pieces(const EgItem* it, uint8_t* p, uint32_t base, uint32_t h[SPU_EGPU_HDR_WORDS], eg_upload_plan* plan)
{
    uint32_t at = 4 * SPU_EGPU_HDR_WORDS;
    const uint8_t* b = it->buf;
    memset(h, 0, 4 * SPU_EGPU_HDR_WORDS);
    const int packed = it->fmt == 1;
    /* Only a blended float3 consumes a normal. Ordinary float3 stays compact. */
    h[0] = it->fmt;
    h[1] = it->multi | (packed ? it->renorm << 1 | it->r105 << 2 | it->nst << 4 : 0u);
    h[2] = it->n4; h[3] = it->nn; h[4] = it->n8;
    h[5] = packed ? it->nout : (it->end - it->O) / 12;
    h[6] = eg_put_piece(plan, p, base, &at, b + it->o_pal, 48 * (it->maxi + 1)) / 4;
    h[7] = eg_put_piece(plan, p, base, &at, b + it->o_iw, it->multi ? 8 * it->n4 : it->n4);
    h[8] = eg_put_piece(plan, p, base, &at, b + it->o_in[0], 16 * it->n4) / 4;
    if (packed) {
        for (uint32_t i = 0; i < it->nst; i++) h[9 + i] = eg_put_piece(plan, p, base, &at, b + it->o_in[1 + i], 16 * it->nn) / 4;
        if (it->r105) h[12] = eg_put_piece(plan, p, base, &at, b + it->o_in[4], 16 * it->nn) / 4;
        for (int i = 0; i < 3; i++) {
            h[14 + i] = (uint32_t)it->src[i];
            if (it->src[i] < 0) h[17 + i] = eg_put_piece(plan, p, base, &at, b + it->o_static[i], 16 * it->nout) / 4;
        }
    }
    for (int i = 0; i < 4; i++) { h[20 + i] = it->scale[i]; h[24 + i] = it->bias[i]; }
    if (!packed && it->blend_count) {
        h[1] |= (it->renorm << 1) | (it->r105 << 2);
        h[12] = eg_put_piece(plan, p, base, &at, b + it->o_in[4], 16 * it->nn) / 4;
        h[EDGE_BLEND_COUNT_WORD] = it->blend_count;
        h[EDGE_BLEND_WEIGHT_WORD] = it->blend_weight;
    }
    h[28] = (at + 15u) & ~15u;   /* the item's bytes from its header on (eg_ring_materialize's copy; the shader reads 0..27 and 30..31) */
    return h[28];
}
static int eg_publish_body(uint8_t* ls, EgItem* it, spu_egpu_item* out, uint32_t lo, uint32_t hi)
{
    uint32_t h[SPU_EGPU_HDR_WORDS], woff = 0, gen = 0;
    const int batch = hi > lo;
    eg_upload_plan plan;
    plan.pieces = plan.count = 0;
    /* A resident snapshot normally needs only the logical header. Delay
     * collecting copy spans until ordinary ring upload is actually required. */
    const int lazy = g_eg_late_plan && batch && it->snapshot.data;
    const uint32_t bytes = eg_ring_pieces(it, NULL, 0, h, batch && !lazy ? &plan : NULL);
    if (unlikely(t_edge241.sampling)) {
        t_edge241.window.wire += bytes;
        t_edge241.window.lazy += lazy;
        t_edge241.window.published++;
    }
    int stored = 0;
    if (spu_egpu_resident_enabled()) {
        const uint8_t* parts[20] = { [6] = it->buf + it->o_pal, [7] = it->buf + it->o_iw };
        for (unsigned j = 0; j < 5; j++) if (h[8+j]) parts[8+j] = it->buf + it->o_in[j];
        for (unsigned j = 0; j < 3; j++) if (h[17+j]) parts[17+j] = it->buf + it->o_static[j];
        if (it->snapshot.data)
            stored = spu_egpu_snapshot_store(&it->snapshot,h,it->numv,parts,&woff,&gen);
        if (!stored) {
            eg_restore_snapshot(it);
            stored = spu_egpu_store_after_probe(h, it->numv, parts, &woff, &gen, &it->snapshot);
        }
    }
    if (!stored) {
        eg_restore_snapshot(it);
        uint8_t* p = spu_egpu_alloc(bytes, &woff, &gen);
        if (!p) {
            if (batch) spu_egpu_revoke_range(lo, hi, 0);
            return 0;
        }
        if (lazy) {
            eg_ring_pieces(it, NULL, 0, h, &plan);
            if (unlikely(t_edge241.sampling)) t_edge241.window.retry++;
        }
        if (batch && plan.pieces <= EG_UPLOAD_MAX) {
            eg_upload_copy(&plan, p, 4 * woff, h);
            spu_egpu_upload_stats(plan.pieces, plan.count);
        } else {
            eg_ring_pieces(it, p, 4 * woff, h, NULL);
        }
        memcpy(p, h, sizeof h);
    }
    spu_egpu_item gi = { .ea0 = it->ea0, .need = it->need, .fmt = it->fmt, .numv = it->numv, .hdr = woff, .gen = gen };
    if (!(batch ? spu_egpu_publish_put(&gi, lo, hi) : spu_egpu_publish(&gi))) return 0;
#ifdef __SWITCH__
    if (hz_link_enabled) hz_link_palette(gi.seq,it->buf+it->o_pal,it->maxi+1);
#endif
    if (it->blend_count) {
        SPU_EGPU_ADD(blend_published, 1);
        SPU_EGPU_ADD(blend_vertices, it->blend_count);
        SPU_EGPU_ADD(blend_bytes, bytes);
    }
    uint8_t st[16];
    spu_egpu_stamp(gi.seq, st);
    memcpy(ls + it->O, st, 16);
    if (out) *out = gi;
    return 1;
}
static int eg_publish(uint8_t* ls, EgItem* it, spu_egpu_item* out, uint32_t lo, uint32_t hi)
{
    const Edge241U64 start = edge241_timer();
    const int ok = eg_publish_body(ls, it, out, lo, hi);
    if (unlikely(start)) t_edge241.window.publication += em_clock_ns() - start;
    return ok;
}
/* the renderer's fallback (a draw that cannot take the item's slots): the model's output bytes [0, need) into guest memory, from
 * the item in the ring (the renderer's thread: the model's own FPCR, restored) */
static void eg_ring_materialize(const spu_egpu_item* gi, const uint8_t* ring, uint8_t* host)
{
    static _Thread_local EgItem m;
    /* The ring is host-coherent memory the CPU reads uncached (write-combined): the model's byte loads would each go to memory.
     * The item (header + inputs, h[28] bytes) is copied once into a cached buffer and the model reads that. */
    static _Thread_local uint8_t* copy;
    static _Thread_local uint32_t ccap;
    const uint32_t base = 4u * gi->hdr;
    uint32_t h[SPU_EGPU_HDR_WORDS];
    memcpy(h, ring + base, sizeof h);
    const uint32_t bytes = h[28];
    uint32_t rb = 0;   /* what the header's ring offsets are relative to in m.buf */
    if (bytes >= sizeof h && bytes <= (64u << 20)) {
        if (ccap < bytes) { ccap = bytes + 4096; if (!(copy = (uint8_t*)realloc(copy, ccap))) abort(); }
        if (h[29]) spu_egpu_unpack_resident(h, ring, base, copy, gi->numv);
        else memcpy(copy, ring + base, bytes);
        m.buf = copy;
        rb = base;
    } else m.buf = (uint8_t*)ring;   /* (an item without its size: read in place) */
#define EG_RB(off) ((off) ? (off) - rb : 0u)
    m.fmt = h[0]; m.multi = h[1] & 1; m.renorm = (h[1] >> 1) & 1; m.r105 = (h[1] >> 2) & 1; m.nst = (h[1] >> 4) & 3;
    m.n4 = h[2]; m.nn = h[3]; m.n8 = h[4]; m.numv = gi->numv;
    m.o_pal = EG_RB(4 * h[6]); m.o_iw = EG_RB(h[7]);
    for (int i = 0; i < 5; i++) m.o_in[i] = EG_RB(4 * h[8 + i]);
    for (int i = 0; i < 3; i++) { m.src[i] = (int)h[14 + i]; m.o_static[i] = EG_RB(4 * h[17 + i]); }
    m.blend_count = h[EDGE_BLEND_COUNT_WORD];
    m.blend_weight = h[EDGE_BLEND_WEIGHT_WORD];
#undef EG_RB
    for (int i = 0; i < 4; i++) { m.scale[i] = h[20 + i]; m.bias[i] = h[24 + i]; }
    m.O = 0; m.need = gi->need;
    if (m.fmt == 1) { m.nout = h[5]; m.end = ENC_OUT_QUADS(0, m.nout); }
    else { m.nout = gi->numv; m.end = 12 * h[5]; }
    if (m.end < gi->need) m.end = gi->need;
    eg_out_alloc(&m);
    eg_model_range(&m, 0, gi->need);
    memcpy(host, m.gpu, gi->need);
}
/* the ring test (TEST=3), at the binding PUT of an item the console would publish: publish, look up, check the stamp,
 * materialize from the ring, compare with the model's bytes; the LS gets its bytes back */
static void eg_ring_test(uint8_t* ls, EgItem* it)
{
    static _Thread_local uint8_t* tmp;
    static _Thread_local uint32_t tcap;
    if (!it->have_gpu) eg_model_out(it);
    uint8_t keep[16];
    memcpy(keep, ls + it->O, 16);
    spu_egpu_item pub, got;
    int ok = eg_publish(ls, it, &pub, 0, 0);
    if (!ok) { spu_egpu_frame(); ok = eg_publish(ls, it, &pub, 0, 0); }   /* the replay has no renderer frames: a full region turns over */
    if (!ok || !spu_egpu_find(it->ea0, &got) || got.seq != pub.seq) { EGADD(g_eg_rt_skip, 1); memcpy(ls + it->O, keep, 16); return; }
    eg_restore_snapshot(it); /* the replay compares a fully contiguous wire image */
    if (!spu_egpu_stamp_ok(&got, ls + it->O)) EGADD(g_eg_rt_bad, 1);
    if (tcap < it->need + 64) { tcap = it->need + 4096; if (!(tmp = (uint8_t*)realloc(tmp, tcap))) abort(); }
    memset(tmp, 0xA5, it->need);
    if (!spu_egpu_materialize(&got, tmp)) { EGADD(g_eg_rt_skip, 1); memcpy(ls + it->O, keep, 16); return; }
    if (memcmp(tmp, it->gpu, it->need)) {
        if (__atomic_fetch_add(&g_eg_rt_bad, 1, __ATOMIC_RELAXED) < 4) {
            uint32_t a = 0;
            while (a < it->need && tmp[a] == it->gpu[a]) a++;
            fprintf(stderr, "[edge-gpu] ring test differs: fmt %u numv %u need 0x%X at 0x%X: ring %08X model %08X\n", it->fmt, it->numv,
                    it->need, a, eg_be(tmp + (a & ~3u)), eg_be(it->gpu + (a & ~3u)));
        }
    } else EGADD(g_eg_rt_ok, 1);
    memcpy(ls + it->O, keep, 16);
}

/* console: a published item whose later PUT does not go where the first one said (never in the recordings: an item's PUTs are
 * one, or two in a row). The table forgets it; the model's bytes go into the LS for this PUT and the rest, and straight into guest
 * memory where the earlier PUTs carried the stamp and LS garbage. */
extern uint8_t* vm_base;
static void eg_unpublish(uint8_t* ls, EgItem* it)
{
    spu_egpu_revoke(it->ea0, it->pseq);
    EGADD(g_eg_unpub, 1);
    eg_model_range(it, 0, it->need);
    memcpy(ls + it->O, it->gpu, it->need);
    for (uint32_t i = 0; i < it->npr; i++)
        memcpy(vm_base + it->pr[i][2], it->gpu + (it->pr[i][0] - it->O), it->pr[i][1] - it->pr[i][0]);
    it->pub = 0;
}

/* every PUT, before its data moves: the vertex PUT of the item binds it (the test: it gets the item's bytes) */
static void eg_revoke_put_range(uint32_t ea, uint32_t size, uint64_t retain)
{
    if (g_eg_mode == 1 && !g_eg_test && size) spu_egpu_revoke_range(ea, ea + size, retain);
}

static void eg_put(spu_context* spu, uint32_t lsa, uint32_t ea, uint32_t size)
{
    EgItem* it = &t_eg;
    if (g_eg_dbg > 0) fprintf(stderr, "[edge-gpu dbg] PUT* lsa 0x%05X ea 0x%08X size 0x%X (state %d)\n", lsa, ea, size, it->state);
    if (g_eg_dbg > 0 && it->state == EG_OUT && it->fmt == 1 && spu->ls == it->ls && __atomic_fetch_sub(&g_eg_dbg, 1, __ATOMIC_RELAXED) > 0)
        fprintf(stderr, "[edge-gpu dbg]   PUT lsa 0x%05X ea 0x%08X size 0x%X (item O 0x%05X end 0x%05X done 0x%X)\n", lsa, ea, size, it->O, it->end, it->done);
    /* the console: an older item this PUT overwrites is found no more (a later output may leave its stamp alone) */
    const int output = it->state == EG_OUT && spu->ls == it->ls;
    const uint32_t lo = lsa & LSM, hi = lo + size;
    const int vertex = output && hi > it->O && lo < it->end;
    const int stamp = vertex && lo <= it->O && hi >= it->O + 16 && it->need >= 16;
    const int batch = stamp && !it->bound && g_eg_mode == 1 && !g_eg_test &&
                      ea + size > ea && spu_egpu_put_batch();
    if (!batch) eg_revoke_put_range(ea, size, output && it->bound && it->pub ? it->pseq : 0);
    if (!vertex) return;
    if (lo < (it->O & ~15u) || hi > it->O + it->need) EGADD(g_eg_put_odd, 1);
    const uint32_t a0 = lo > it->O ? lo : it->O, a1 = hi < it->end ? hi : it->end;
    EGADD(g_eg_put_n, 1);
    if (it->bound && ea + (it->O - lo) != it->ea0) EGADD(g_eg_put_incons, 1);
    if (!it->bound) {
        it->ea0 = ea + (it->O - lo); it->bound = 1; it->nput = 0;
        if (lo > it->O) EGADD(g_eg_bind_late, 1);
        else if (hi >= it->O + it->need) EGADD(g_eg_bind_whole, 1);
        else EGADD(g_eg_bind_head, 1);
        if (g_eg_mode == 1 && !g_eg_test) {
            /* the console: the item goes to the GPU when its first PUT carries the stamp quad (the rest of its PUTs follow on at
             * the same distance: checked below); anything else gets the model's bytes */
            spu_egpu_item gi;
            if (stamp && eg_publish(spu->ls, it, &gi, batch ? ea : 0, batch ? ea + size : 0)) {
                EGADD(g_eg_pub, 1);
                it->pub = 1; it->pseq = gi.seq; it->npr = 0;
            } else {
                EGADD(g_eg_pub_cpu, 1);
                if (it->blend_count) SPU_EGPU_ADD(blend_put_cpu, 1);
                eg_model_range(it, 0, it->need);
                memcpy(spu->ls + it->O, it->gpu, it->need);
            }
        } else if (g_eg_ringtest && lo <= it->O && hi >= it->O + 16 && it->need >= 16)
            eg_ring_test(spu->ls, it);
    } else if (it->pub && (ea + (it->O - lo) != it->ea0 || it->npr == 4))
        eg_unpublish(spu->ls, it);
    if (it->pub) { it->pr[it->npr][0] = a0; it->pr[it->npr][1] = a1; it->pr[it->npr][2] = ea + (a0 - lo); it->npr++; }
    if (g_eg_mode == 2 || g_eg_test) {
        if (!it->have_gpu) eg_model_out(it);
        if (g_eg_mode == 2) { memcpy(it->cpu + (a0 - it->O), spu->ls + a0, a1 - a0); it->have_cpu = 1; }
        else
            for (uint32_t a = a0; a < a1; a++)
                spu->ls[a] = (eg_vert_of(it, a) < it->numv ? it->gpu : it->cpu)[a - it->O];
    }
    it->done += a1 - a0;
    if (++it->nput > g_eg_put_maxn) g_eg_put_maxn = it->nput;
    if (it->done >= it->need) {
        /* the test: the CPU's streams go back in, as the CPU would have left them (a later segment's padding vertexes read
         * them; on the console the padding is never drawn). Code after the vertex PUT that reads them is not tested. */
        if (g_eg_test) eg_merge_spans(spu->ls, spu->ls, it);
        eg_finish(it);
    }
}
#if defined(__SWITCH__)
static bool eg_can_publish_host(const spu_context* worker)
{
    return g_eg_dbg <= 0 && (t_eg.state != EG_OUT || worker->ls != t_eg.ls);
}

static void eg_before_publish_host(uint32_t ea, uint32_t size)
{
    eg_revoke_put_range(ea, size, 0);
}

static const spu_host_put_hooks eg_host_put_hooks = {eg_put, eg_can_publish_host, eg_before_publish_host};
#endif

static void eg_report(void)
{
    if (!g_eg_mode) return;
    fprintf(stderr, "[edge-gpu] mode %d%s: %llu segments recorded (%llu MB of inputs), %llu not deferred (the cull reads positions); "
                    "finished: %llu X11Y11Z10, %llu float3; %llu culled whole; %llu never output; %llu PUTs past the vertexes' quads\n",
            g_eg_mode, g_eg_test ? " test" : "", g_eg_rec, g_eg_snap_bytes >> 20, g_eg_nodefer_trim, g_eg_fin[1], g_eg_fin[2], g_eg_cull_none, g_eg_stale,
            g_eg_put_odd);
    fprintf(stderr, "[edge-gpu] made the CPU's again:");
    for (int i = 0; i < EGM_N; i++) fprintf(stderr, " %s %llu;", k_egm_name[i], g_eg_mat[i]);
    fprintf(stderr, " output kernels at 0x9780: 0x99E8 %llu, 0x9950 %llu, none %llu, other %llu\n", g_eg_target[0], g_eg_target[1],
            g_eg_target[2], g_eg_target[3]);
    fprintf(stderr, "[edge-gpu] model vs CPU: %llu vertexes, %llu differ; padding %llu, %llu differ; tails differing %llu; "
                    "cull calls given the CPU's streams %llu (quads it wrote there %llu)\n",
            g_eg_vtx, g_eg_vbad, g_eg_pad, g_eg_padbad, g_eg_tailbad, g_eg_peek, g_eg_peek_mirror);
    fprintf(stderr, "[edge-gpu] skinned vertexes (n4): %llu recorded; %llu output from the model (%.1f%%), %llu culled whole (%.1f%%), %llu made the "
                    "CPU's (%.1f%%; blend shapes %llu)\n", g_eg_v_rec, g_eg_v_fin, g_eg_v_rec ? 100.0 * g_eg_v_fin / g_eg_v_rec : 0.0, g_eg_v_cull,
            g_eg_v_rec ? 100.0 * g_eg_v_cull / g_eg_v_rec : 0.0, g_eg_v_mat, g_eg_v_rec ? 100.0 * g_eg_v_mat / g_eg_v_rec : 0.0, g_eg_v_41f8);
    fprintf(stderr, "[edge-gpu] vertex PUTs: binding PUT whole %llu, head only %llu, starting past O %llu; %llu PUTs, %llu off the "
                    "binding's EA, at most %llu for one item; published items taken back %llu\n", g_eg_bind_whole, g_eg_bind_head,
            g_eg_bind_late, g_eg_put_n, g_eg_put_incons, g_eg_put_maxn, g_eg_unpub);
    if (g_eg_ringtest)
        fprintf(stderr, "[edge-gpu] ring test: %llu round trips equal the model, %llu differ, %llu not published or raced\n",
                g_eg_rt_ok, g_eg_rt_bad, g_eg_rt_skip);
    if (g_eg_ringtest || (g_eg_mode == 1 && !g_eg_test)) spu_egpu_report();
    if (g_eg_mode == 1 && !g_eg_test) {
        fprintf(stderr, "[edge-gpu] console: not deferred (no ring room) %llu; published %llu; the model's bytes PUT instead %llu\n",
                g_eg_nodefer_ring, g_eg_pub, g_eg_pub_cpu);
    }
    if (g_eg_blend_gpu && g_eg_test) spu_egpu_report();
    if (g_eg_dump) fflush(g_eg_dump);
}
/* the edge_entry wrapper around a kernel's call */
static void eg_after(spu_context* ctx, EdgeCore core, int peek, int ok)
{
    if (!g_eg_mode) return;
    if (core == edge_cull_core) eg_cull_post(ctx, peek, ok);
    else if (core == edge_enc_core && !ok) eg_enc_declined(ctx->ls);
}
int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));   /* the toolkit's (declared again later in the file) */
static void eg_register(void)
{
    const char* e = getenv("PS3RECOMP_EDGE_GPUSKIN");
    g_eg_mode = e ? atoi(e) : 0;
    if (g_eg_mode < 0 || g_eg_mode > 2) g_eg_mode = 0;
    if (!g_eg_mode) return;
    const char* direct = getenv("PS3_EDGE_BLEND_DIRECT");
    const char* log_capacity = getenv("PS3RECOMP_EDGE_GPUSKIN_LOG");
    g_eg_log_capacity = log_capacity && strcmp(log_capacity, "1") == 0;
    g_eg_blend_direct = direct && strcmp(direct, "1") == 0;
    const char* cpu_format = getenv("PS3_EDGE_CPU_FORMAT");
    g_eg_cpu_format = cpu_format && !strcmp(cpu_format, "1");
    const char* pad_blend = getenv("PS3_EDGE_PAD_BLEND");
    g_eg_pad_blend = pad_blend && !strcmp(pad_blend, "1");
    const char* tail_blend = getenv("PS3_EDGE_TAIL_BLEND");
    g_eg_tail_blend = g_eg_pad_blend && tail_blend && !strcmp(tail_blend, "1");
    const char* snapshot = getenv("PS3_EDGE_SNAPSHOT_REUSE");
    g_eg_snapshot_reuse = snapshot && !strcmp(snapshot,"1");
    const char* plan = getenv("PS3_EDGE_LATE_PLAN");
    g_eg_late_plan = plan && !strcmp(plan,"1");
    if (g_eg_late_plan) fprintf(stderr, "[edge-plan] delayed batch upload on resident snapshots\n");
    if (g_eg_snapshot_reuse) fprintf(stderr, "[edge-snapshot] PS3_EDGE_SNAPSHOT_REUSE=1 exact live streams\n");
    if (g_eg_tail_blend) fprintf(stderr, "[edge-blend] exact tail enabled\n");
    if (g_eg_pad_blend) fprintf(stderr, "[edge-blend] zero-weight padding enabled\n");
    if (g_eg_blend_direct)
        fprintf(stderr, "[edge-blend-direct] CPU fallback enabled for blend inputs\n");
    const char* t = getenv("PS3RECOMP_EDGE_GPUSKIN_TEST");
    g_eg_test = g_eg_mode == 1 && t && (t[0] == '1' || t[0] == '2' || t[0] == '3');
    g_eg_tmat = g_eg_test && t[0] == '2';
    g_eg_ringtest = g_eg_test && t[0] == '3';
    const char* dbg = getenv("P2_DEBUG");
    g_eg_dbg = dbg ? atoi(dbg) : 0;
    const char* d = getenv("P2_DUMP");
    if (d && d[0]) g_eg_dump = fopen(d, "wb");
    {   /* the weight table, before any SPU thread runs (under the model's FPCR, as its lazy fill) */
        const uint32_t csr = _mm_getcsr();
        _mm_setcsr(CSR_FAST);
        eg_wt_init();
        _mm_setcsr(csr);
    }
    spu_native_register(EDGE_IMAGE, 0x9780, eg_hook_9780);
    spu_native_register(EDGE_IMAGE, 0x9950, eg_hook_9950);
    spu_native_register(EDGE_IMAGE, 0x41F8, eg_hook_41F8);
    g_spu_put_ls_hook = eg_put;
#if defined(__SWITCH__)
    g_spu_host_put_hooks = &eg_host_put_hooks;
#endif
    if ((g_eg_mode == 1 && !g_eg_test) || g_eg_ringtest) spu_egpu_set_materializer(eg_ring_materialize);
    if (g_eg_ringtest) {   /* a host ring in place of the renderer's */
        static uint8_t* ring;
        if (!ring && !(ring = (uint8_t*)_aligned_malloc(64u << 20, 64))) abort();
        spu_egpu_set_ring(ring, 64u << 20);
    }
    fprintf(stderr, "[edge-gpu] PS3RECOMP_EDGE_GPUSKIN=%d%s%s\n", g_eg_mode, g_eg_ringtest ? " (replay test, ring round trip)" : g_eg_tmat ? " (replay test, console materialize)" : g_eg_test ? " (replay test)" : "", g_eg_dump ? " (dump)" : "");
}
