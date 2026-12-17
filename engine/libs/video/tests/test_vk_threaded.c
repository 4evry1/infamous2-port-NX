/*
 * ps3recomp - (fp3) host test of the threaded Vulkan recorder: vk_threaded_rec.h (PS3RECOMP_VK_THREADED) and
 * vk_threaded_be.h (PS3RECOMP_VK_BT), the real headers, on Linux, against a recording backend.
 *
 * Two parts, picked by the first argument:
 *
 *   test_vk_threaded <log> [seed]       The delta test's stream (test_rsx_draw_delta.c, included below) through the
 *                                       engine and the real recorder: the draw engine's backend is wrapped by
 *                                       vk_tq_install + vk_bt_install exactly as rsx_vulkan_backend.c does it, and the
 *                                       end-of-drain hook runs at random points. With PS3RECOMP_VK_THREADED and
 *                                       PS3RECOMP_VK_BT unset it is the delta test itself. The recording backend's log
 *                                       must be byte-identical either way.
 *                                       vbuf_create and image_save are entry points the thunks run on the calling
 *                                       thread without a drain (be.h: "the engine's thread, no drain"), so their lines
 *                                       are not ordered against the queued ones: with the layer on they go to a second
 *                                       log, <log>.side, and the compare is of the main logs and of the side lines.
 *   test_vk_threaded --filter           The bind filter's rules one by one against a counting backend: a bind sent twice is
 *                                       run once, every call that makes the filter forget (and the drain-end hook)
 *                                       makes it run again, releases of textures and targets do not, a new value is
 *                                       always run. With PS3RECOMP_VK_BT_DEDUP=0 every bind is run.
 *   test_vk_threaded --ring <iters> [seed]
 *                                       A random program of vkCmd* calls, descriptor updates, destroys, submits and
 *                                       present records through the recorder's real thunks against a fake driver; the
 *                                       fake driver's call log must equal the log of the same program run directly,
 *                                       and every call that must see an empty ring (destroy, reset, submit) checks it.
 *                                       A second thread drains at random (the texture-pack preload's image_load case).
 *   test_vk_threaded --edge <iters> [seed]
 *                                       (fp3, run 138) Edge GPU skinning through the recorder. The real vk_edge_gpu.inc
 *                                       (vk_eng_edge_jobs, vk_eg_append, vk_eg_pre, vk_eg_arena_gone, vk_eg_frame, vk_eg_init) runs
 *                                       on the real thunks against the fake driver, with a model of the backend code around it
 *                                       (the draw body, the mid-frame flush, the arena's growth, the async and the synchronous
 *                                       present, the frame slot's advance: tests/vk_edge_glue_check.py ties that model to
 *                                       rsx_vulkan_backend.c). The fake driver also runs a GPU model: it keeps every command
 *                                       buffer's commands and, at a submit, executes them -- the dispatch fills the rows its jobs
 *                                       name in the arena its descriptor set binds, a draw reads its rows and compares them with
 *                                       what the program says they must hold. A dispatch that is missing, late, in the wrong
 *                                       submit, aimed at a stale arena or fed by jobs overwritten in the meantime is a counted
 *                                       violation, and the call log (every call, every submit's command buffers, every row the
 *                                       GPU read) must equal the log of the same program run without the recorder.
 *
 * Environment (harness only; the recorder's own PS3RECOMP_VK_* variables are read by the real code):
 *   BTH_DRAIN_EVERY=n   a drain-end hook call every 1..2n engine calls (default 29; 0 = none)
 *   BTH_DELAY_NS=n      the recording backend's draw calls take n ns, so the producer runs ahead of the worker
 *   BTH_STRICT=1        a submit_and_wait clears the recording backend's bound state (a backend that loses it)
 *   BTH_TAG=1           the backend has tag_depth_offset (logged)
 *   BTH_SPANS=1         (-D__SWITCH__) bind_vs_constants_sparse hashes only the rows its plan names, and the
 *                       batching stubs say the span-only copy may be used
 *   BTH_IDLE_US=n       (--ring) the producer sleeps up to n us now and then, so the worker goes to sleep
 *   BTH_NOSYNC=1        (--ring) no destroys, submits or drains in the program, so a small ring fills
 *   BTH_DRAINER=1       (--ring) another thread calls vk_tq_sync at random while the producer records
 *   BTH_ALARM_S=n       a run that is still going after n seconds is killed with "[FAIL] timeout" (default 600)
 *   BTH_EDGE_ASYNC=0    (--edge) the frame ends in the synchronous present (a drain, then direct recording), not the async
 *                       one (a ring record the worker submits); default 1
 *   BTH_EDGE_FULL=1     (--edge) no flush, present or arena growth until the end: the frame slot's job buffer fills up and
 *                       vk_eng_edge_jobs refuses (the engine materializes those items)
 *   -DBTH_GM=n          (--edge) a deliberate fault in the model of the backend's glue (the mutation test: see BTH_GM below)
 *   -DBTH_EG_INC=path   another copy of vk_edge_gpu.inc (the mutants)
 *
 * Build and run the whole matrix: tests/vk_threaded_host.sh (it calls vk_threaded_run.py for the delta stream and
 * vk_threaded_ring.py for --ring). -DBTH_REC_HDR / -DBTH_BE_HDR name another copy of the headers (the mutants).
 * -D__SWITCH__ -DVKT_HOST_TEST builds the Switch-only parts of the recorder and the engine on Linux.
 */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>

#include "ps3emu/ps3_ftrace.h"
#include "rsx_draw_engine.h"
#include "rsx_primitives.h"
#include "rsx_test_programs.h"
#include "rsx_split.h"

#ifndef BTH_REC_HDR
#define BTH_REC_HDR "../vk_threaded_rec.h"
#endif
#ifndef BTH_BE_HDR
#define BTH_BE_HDR "../vk_threaded_be.h"
#endif
#ifndef BTH_EG_INC
#define BTH_EG_INC "../vk_edge_gpu.inc"
#endif
/* BTH_GM: a fault in the --edge model of the backend's glue, one per ordering point (0 = none):
 *   1 the present's submit leaves the Edge command buffer out       2 ... puts it after the frame's command buffer
 *   3 vk_eg_pre runs after the present record is queued             4 ... on the worker, when the present runs
 *   5 ... after the frame slot advanced                             6 no wait for the previous present before the advance
 *   7 the arena's destruction does not tell vk_edge_gpu.inc         8 a mid-frame flush leaves the Edge command buffer out
 *   9 the synchronous present submits before vk_eg_pre              10 the arena is destroyed before the batch that names it is flushed */
#ifndef BTH_GM
#define BTH_GM 0
#endif

/* ---- what rsx_vulkan_backend.c gives the recorder ------------------------------------------------------------ */
#define VK_LOG(...)  fprintf(stderr, "[RSX vulkan] " __VA_ARGS__)
#define VK_ENG_MAX_OBJ 8192
static u32 s_eobj_sg[VK_ENG_MAX_OBJ];
static int s_bth_spans_only;
static int s_edge_mode;                   /* --edge: the batching shadow exists, the fake driver runs the GPU model */
static u64 s_bth_flushes;
static int vk_batch_on(void) { return 1; }
static u8* vk_batch_shadow(void) { return (s_bth_spans_only || s_edge_mode) ? (u8*)&s_bth_spans_only : NULL; }
static void vk_shadow_flush(void) { s_bth_flushes++; }
#ifdef __SWITCH__
void ps3_host_place_self(int role) { (void)role; }
#endif

#define BTH_PFNS(X) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdBeginRenderPass) \
    X(vkCmdEndRenderPass) X(vkCmdBindPipeline) X(vkCmdBindVertexBuffers) \
    X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdSetViewport) X(vkCmdSetScissor) \
    X(vkCmdDraw) X(vkCmdSetStencilReference) X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) \
    X(vkCmdSetDepthBias) X(vkCmdBlitImage) X(vkCmdCopyImage) X(vkCmdResetQueryPool) X(vkCmdDispatch) \
    X(vkCmdWriteTimestamp) X(vkCmdCopyQueryPoolResults) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
    X(vkResetCommandBuffer) X(vkQueueSubmit) X(vkUpdateDescriptorSets) X(vkDestroyImage) X(vkDestroyImageView) \
    X(vkDestroyBuffer) X(vkFreeMemory) X(vkDestroyFramebuffer) X(vkDestroySampler) X(vkDestroyPipeline) \
    X(vkDestroyRenderPass) X(vkDestroyDescriptorPool) X(vkResetDescriptorPool) X(vkDestroyQueryPool)
#define BTH_DECL(name) static PFN_##name p##name;
BTH_PFNS(BTH_DECL)
#undef BTH_DECL
/* what vk_eg_init calls besides: not recorder entry points, so never thunked */
static PFN_vkGetPhysicalDeviceProperties pvkGetPhysicalDeviceProperties;
static PFN_vkCreateDescriptorSetLayout pvkCreateDescriptorSetLayout;
static PFN_vkCreatePipelineLayout pvkCreatePipelineLayout;
static PFN_vkCreateShaderModule pvkCreateShaderModule;
static PFN_vkDestroyShaderModule pvkDestroyShaderModule;
static PFN_vkCreateComputePipelines pvkCreateComputePipelines;
static PFN_vkCreateDescriptorPool pvkCreateDescriptorPool;
static PFN_vkAllocateCommandBuffers pvkAllocateCommandBuffers;
static PFN_vkAllocateDescriptorSets pvkAllocateDescriptorSets;
static PFN_vkDestroyPipelineLayout pvkDestroyPipelineLayout;
static PFN_vkDestroyDescriptorSetLayout pvkDestroyDescriptorSetLayout;

#include BTH_REC_HDR
static u64 s_bth_presents_exec;
static u64 s_bth_present_on_worker;
static void fk_add(u32 op, u64 h);
static void edge_present_exec(const tq_present_rec* r);
static void vk_present_exec(const tq_present_rec* r)
{
    if (r->h.cb) { edge_present_exec(r); return; }          /* --edge: a real frame (the record carries its command buffer) */
    s_bth_presents_exec++; s_bth_present_on_worker += (u64)t_tq_worker; fk_add(18u /* FK_PRESENT */, r->seq);
}
#include BTH_BE_HDR

/* ---- what vk_edge_gpu.inc takes from rsx_vulkan_backend.c ------------------------------------------------------- */
typedef struct vk_buffer { VkBuffer buf; VkDeviceMemory mem; void* ptr; VkDeviceSize size; int coherent; } vk_buffer;
static struct { VkDevice device; VkPhysicalDevice phys; VkCommandPool pool; } s_vk;
static struct { vk_buffer varena; } s_batch;
#define VK_FIF_MAX 2u
static u32 s_fif_cur;
static int vk_create_host_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage);
static void vk_destroy_idle_buffer(vk_buffer* b);
#include BTH_EG_INC

/* ---- the delta test, with the engine's entry points taken over ----------------------------------------------- */
static void bth_set_backend(const rsx_draw_backend* real);
static void bth_shutdown(void);
static void bth_method(u32 method, u32 arg);
static void bth_burst(u32 method, int incr, const u32* be_words, u32 count);
static void bth_present(void);
#define rsx_draw_engine_set_backend bth_set_backend
#define rsx_draw_engine_shutdown    bth_shutdown
#define rsx_draw_engine_method      bth_method
#define rsx_draw_engine_burst       bth_burst
#define rsx_draw_engine_present     bth_present
#define main                        delta_main
/* the stream's last check reads what the backend counted (s_sparse_binds) right after queueing draws, with no
 * frame boundary: it asks for PS3RECOMP_VK_SPARSE_CONSTANTS there, so that lookup is where the test drains */
static char* bth_getenv(const char* name);
#define getenv bth_getenv
#include "test_rsx_draw_delta.c"
#undef getenv
#undef main
#undef rsx_draw_engine_set_backend
#undef rsx_draw_engine_shutdown
#undef rsx_draw_engine_method
#undef rsx_draw_engine_burst
#undef rsx_draw_engine_present

static rsx_draw_backend s_bth_orig, s_bth_front;
static char* s_side; static size_t s_side_len, s_side_cap;
static u32 s_bth_rng = 1;
static u32 s_bth_every = 29, s_bth_countdown = 1;
static u64 s_bth_hooks, s_bth_delay_ns;
static int s_bth_strict, s_bth_spans;

static u32 bth_rnd(void) { s_bth_rng ^= s_bth_rng << 13; s_bth_rng ^= s_bth_rng >> 17; s_bth_rng ^= s_bth_rng << 5; return s_bth_rng; }
static u64 bth_clock(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec; }
static void bth_spin(void) { if (!s_bth_delay_ns) return; const u64 t = bth_clock(); while (bth_clock() - t < s_bth_delay_ns) {} }

static void side_logf(const char* fmt, ...)
{
    if (s_side_cap - s_side_len < 512) {
        s_side_cap = s_side_cap ? s_side_cap * 2 : (1u << 16);
        s_side = (char*)realloc(s_side, s_side_cap);
        if (!s_side) { printf("[FAIL] out of memory\n"); exit(2); }
    }
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(s_side + s_side_len, s_side_cap - s_side_len, fmt, ap);
    va_end(ap);
    if (k > 0) s_side_len += (size_t)k;
}

/* the two entry points that run on the engine's thread without a drain: logged apart when the layer is on */
static u32 bth_vbuf_create(void* u, const void* d, u32 n)
{
    (void)u;
    if (getenv("DELTA_VBUF_FAIL")) { side_logf("vbuf_create_failed %u %016llX\n", n, (unsigned long long)h64(d, n)); return 0; }
    const u32 hd = s_next++;
    side_logf("vbuf_create h%u %u %016llX\n", hd, n, (unsigned long long)h64(d, n));
    return hd;
}
static int bth_image_save(void* user, const char* path, const u8* rgba, u32 w, u32 h, u32 row_bytes)
{
    (void)user;
    const char* name = strrchr(path, '/');
    name = name ? name + 1 : path;
    side_logf("image_save %s %u %u %016llX\n", name, w, h, (unsigned long long)h64(rgba, (size_t)row_bytes * h));
    return 1;
}

/* a backend that is slow at draws, so the engine's thread runs ahead of the worker */
static void bth_draw(void* u, rsx_topology t, const void* v, u32 nv, u32 stride, const u32* idx, u32 ni)
{ bth_spin(); s_bth_orig.draw(u, t, v, nv, stride, idx, ni); }
static void bth_draw_vbuf(void* u, rsx_topology t, u32 vb, u32 nv, u32 stride, const u32* idx, u32 ni)
{ bth_spin(); s_bth_orig.draw_vbuf(u, t, vb, nv, stride, idx, ni); }
static void bth_draw_vbuf_ib(void* u, rsx_topology t, u32 vb, u32 nv, u32 stride, u32 ib, u32 ni)
{ bth_spin(); s_bth_orig.draw_vbuf_ib(u, t, vb, nv, stride, ib, ni); }
/* a backend that loses what is bound when a command buffer ends */
static void bth_submit(void* u, u32 reason) { s_bth_orig.submit_and_wait(u, reason); memset(&s_st, 0, sizeof s_st); }
static u64 s_bth_tags;
static void bth_tag(void* u, u32 h, u32 loc, u32 off) { (void)u; s_bth_tags++; LOGF("tag_depth_offset h%u %u %u\n", h, loc, off); }
#ifdef __SWITCH__
/* only the rows the plan names are looked at: a row outside them is whatever the worker's buffer held */
static void bth_sparse(void* u, const void* rows, u32 first, u32 count, const void* tail, u32 tb, u32 total, const rsx_constant_plan* plan)
{
    (void)u;
    assert(rsx_constant_plan_valid(plan, first, count));
    s_st.ranged = 1; s_st.vs_first = first; s_st.vs_count = count; s_st.vs_total = total;
    u64 h = 1469598103934665603ull;
    for (u32 i = 0; i < plan->count; i++) h = (h ^ h64((const u8*)rows + (size_t)plan->spans[i].first * 16u, (size_t)plan->spans[i].count * 16u)) * 1099511628211ull;
    s_st.vs_h = h; s_st.vs_tail = h64(tail, tb);
    s_sparse_binds++;
}
#endif

static char* bth_getenv(const char* name)
{
    if (name && !strcmp(name, "PS3RECOMP_VK_SPARSE_CONSTANTS")) vk_tq_sync();
    return getenv(name);
}
static void bth_tick(void)
{
    if (!s_bth_every || !s_bt_on || !g_rsx_drain_end_hook) return;
    if (--s_bth_countdown) return;
    s_bth_countdown = 1u + bth_rnd() % (2u * s_bth_every);
    s_bth_hooks++;
    g_rsx_drain_end_hook();
}

static void bth_set_backend(const rsx_draw_backend* real)
{
    { const char* e = getenv("BTH_DRAIN_EVERY"); if (e) s_bth_every = (u32)atoi(e); }
    { const char* e = getenv("BTH_DELAY_NS"); s_bth_delay_ns = e ? (u64)atoll(e) : 0u; }
    s_bth_strict = getenv("BTH_STRICT") && getenv("BTH_STRICT")[0] == '1';
    s_bth_spans = getenv("BTH_SPANS") && getenv("BTH_SPANS")[0] == '1';
    s_bth_spans_only = s_bth_spans;
    s_bth_orig = *real;
    s_bth_front = *real;
    if (s_bth_delay_ns) { s_bth_front.draw = bth_draw; s_bth_front.draw_vbuf = bth_draw_vbuf; s_bth_front.draw_vbuf_ib = bth_draw_vbuf_ib; }
    if (s_bth_strict) s_bth_front.submit_and_wait = bth_submit;
    if (getenv("BTH_TAG") && getenv("BTH_TAG")[0] == '1') s_bth_front.tag_depth_offset = bth_tag;
#ifdef __SWITCH__
    if (s_bth_spans) s_bth_front.bind_vs_constants_sparse = bth_sparse;
#endif
    vk_tq_install();                                        /* PS3RECOMP_VK_THREADED */
    const int bt_wanted = vk_bt_env() && s_tq.running;
    if (bt_wanted) { s_bth_front.vbuf_create = bth_vbuf_create; s_bth_front.image_save = bth_image_save; }
    const rsx_draw_backend* bt = vk_bt_install(&s_bth_front);   /* PS3RECOMP_VK_BT */
    rsx_draw_engine_set_backend(bt ? bt : &s_bth_front);
}
static void bth_shutdown(void)
{
    vk_tq_sync();
    rsx_draw_engine_shutdown();
    vk_tq_stop();
}
static void bth_method(u32 method, u32 arg) { rsx_draw_engine_method(method, arg); bth_tick(); }
static void bth_burst(u32 method, int incr, const u32* be_words, u32 count) { rsx_draw_engine_burst(method, incr, be_words, count); bth_tick(); }
static void bth_present(void)
{
    rsx_draw_engine_present();
    if (s_bt_on) vk_tq_sync();                              /* rsx_vulkan_backend_present does the same */
    bth_tick();
}

/* ====================================================================================================================
 * --ring: the recorder's own thunks against a fake driver
 * ================================================================================================================== */
typedef struct { u32 op, thr; u64 h; } fk_ent;
static fk_ent* s_fk; static u64 s_fk_n, s_fk_cap;
static int s_fk_threaded;                 /* the recorder is on: the drain checks apply */
static u64 s_fk_on_worker, s_fk_delay_ns;
static u64 s_fk_bad;                      /* a call that needed an empty ring and did not find one */
enum { FK_DRAW = 1, FK_DRAWIDX, FK_BINDPIPE, FK_VIEWPORT, FK_SCISSOR, FK_PUSHC, FK_BINDDS, FK_BINDVB, FK_BARRIER, FK_UPDDS,
       FK_BEGINCB, FK_ENDCB, FK_RESETCB, FK_DESTROY_IMG, FK_DESTROY_BUF, FK_RESET_POOL, FK_SUBMIT, FK_PRESENT, FK_SREF,
       FK_BINDIB, FK_DBIAS, FK_CLEARC, FK_BEGINRP, FK_ENDRP, FK_DISPATCH, FK_GPUDISP, FK_GPUDRAW };
static u64 fk_hash(u64 h, const void* p, size_t n)
{
    const u8* b = (const u8*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
#define FK_H0 1469598103934665603ull
static void fk_add(u32 op, u64 h)
{
    if (s_fk_n == s_fk_cap) { s_fk_cap = s_fk_cap ? s_fk_cap * 2 : (1u << 16); s_fk = (fk_ent*)realloc(s_fk, s_fk_cap * sizeof *s_fk); if (!s_fk) exit(2); }
    s_fk[s_fk_n].op = op; s_fk[s_fk_n].thr = (u32)t_tq_worker; s_fk[s_fk_n].h = h; s_fk_n++;
    s_fk_on_worker += (u64)t_tq_worker;
}
static void fk_slow(void) { if (!s_fk_delay_ns) return; const u64 t = bth_clock(); while (bth_clock() - t < s_fk_delay_ns) {} }
static void fk_need_empty(void)
{
    if (s_fk_threaded && !t_tq_worker && __atomic_load_n(&s_tq_r, __ATOMIC_ACQUIRE) < __atomic_load_n(&s_tq_w, __ATOMIC_ACQUIRE)) s_fk_bad++;
}

/* ---- the GPU model of --edge --------------------------------------------------------------------------------------
 * The fake driver keeps the commands of every command buffer (from Begin to End; Reset empties it) and runs them when a submit
 * comes, on the thread that runs the submit (the worker's, or the producer's in the reference run), in submission order:
 *  - a dispatch: for each workgroup it names, read the job and the workgroup's first vertex out of the jobs and groups buffers the
 *    command buffer's descriptor set binds, and write the job's rows into the arena the set's binding 3 names -- four words,
 *    a function of the job's words (the producer's `want` rows use the same function);
 *  - a draw: read its rows out of the vertex buffer last bound in that command buffer and compare them with what the program
 *    wrote down for the draw (s_want[tag], tag = the draw's first instance).
 * A descriptor that names a buffer destroyed (or made again under the same handle) since it was written, a command buffer that
 * is not recorded when it is used or submitted, a draw that reads rows the dispatch did not fill: counted in s_gb. The model
 * executes at the submit: what the producer writes into the jobs and the arena (host memory) between the call that queued the
 * submit and the submit's execution is what the GPU would read, so a producer that reuses a frame slot early is a violation. */
enum { K_BINDDS = 1, K_PUSHC, K_DISPATCH, K_BINDVB, K_DRAW };
typedef struct { u32 kind; u32 x[4]; u64 a, b; } fk_cmd;
enum { CB_INIT = 0, CB_REC, CB_EXEC, CB_USED };
typedef struct { VkCommandBuffer h; int st; u32 n, cap; fk_cmd* c; } fk_cbrec;
#define FK_NCB 4u
static fk_cbrec s_cbr[FK_NCB];            /* made by fk_world_reset: no entry is added while threads run */
enum { GB_CBSTATE, GB_DESC, GB_RANGE, GB_ROWS, GB_N };
static u64 s_gb[GB_N];                    /* violations (each category), by whichever thread found them: atomic adds */
#define GB_ADD(k) __atomic_add_fetch(&s_gb[k], 1u, __ATOMIC_RELAXED)
#define FKB_MAX 512u
#define FKB_BASE 0x10000u
typedef struct { void* mem; u64 size; u32 gen; int alive; } fk_buf;
static fk_buf s_fkb[FKB_MAX];
static u32 s_fkb_free[FKB_MAX], s_fkb_nfree, s_fkb_next, s_fkb_gen;
typedef struct { VkBuffer b[5]; u32 gen[5]; } fk_dsb;
static fk_dsb s_fkd[8];                   /* the Edge descriptor sets 0x1301.. (vk_eg_init's) */
#define FK_DS0 0x1301u
typedef struct { u64 h, off; VkBuffer buf; u32 gen; } edge_want;
static edge_want* s_want;                 /* by tag: what a draw must read (written by the producer before it records the draw) */
static u32* s_seen;                       /* by tag: times the GPU model ran the draw */
static u32 s_ntags;
static u64 s_gpu_disp, s_gpu_rows, s_gpu_draws, s_gpu_submits;

static fk_cbrec* fk_cb(VkCommandBuffer h)
{
    for (u32 i = 0; i < FK_NCB; i++) if (s_cbr[i].h == h) return &s_cbr[i];
    return NULL;
}
static void fk_cbpush(VkCommandBuffer cb, u32 kind, u32 x0, u32 x1, u32 x2, u32 x3, u64 a, u64 b)
{
    fk_cbrec* c = fk_cb(cb);
    if (!c || c->st != CB_REC) { GB_ADD(GB_CBSTATE); return; }
    if (c->n == c->cap) { c->cap = c->cap ? c->cap * 2 : 256u; c->c = (fk_cmd*)realloc(c->c, c->cap * sizeof *c->c); if (!c->c) exit(2); }
    fk_cmd* m = &c->c[c->n++];
    m->kind = kind; m->x[0] = x0; m->x[1] = x1; m->x[2] = x2; m->x[3] = x3; m->a = a; m->b = b;
}
static fk_buf* fk_bufof(VkBuffer h)
{
    const u64 i = (u64)(uintptr_t)h - FKB_BASE;
    return (i < FKB_MAX && s_fkb[i].alive) ? &s_fkb[i] : NULL;
}
static fk_buf* fk_bound(const fk_dsb* d, u32 binding)        /* the descriptor's buffer, if it is still the one that was written */
{
    fk_buf* b = fk_bufof(d->b[binding]);
    if (!b || b->gen != d->gen[binding]) { GB_ADD(GB_DESC); return NULL; }
    return b;
}
static void gpu_dispatch(u64 set, u32 first, u32 ng, u32 groups)
{
    const u64 si = set - FK_DS0;
    u64 h = FK_H0; u32 rows = 0;
    s_gpu_disp++;
    if (si >= 8u) { GB_ADD(GB_DESC); fk_add(FK_GPUDISP, 0); return; }
    const fk_dsb* d = &s_fkd[si];
    fk_buf* jb = fk_bound(d, 1); fk_buf* gb = fk_bound(d, 2); fk_buf* ab = fk_bound(d, 3);
    if (!jb || !gb || !ab) { fk_add(FK_GPUDISP, 0); return; }
    const u32* J = (const u32*)jb->mem; const u32* G = (const u32*)gb->mem;
    const int compact = (ng >> 31u) != 0;
    ng &= 0x7fffffffu;
    for (u32 gi = first; gi < first + groups && gi < ng; gi++) {
        if (gi >= VK_EG_GROUPS || gi >= gb->size / (compact ? 4u : 8u)) { GB_ADD(GB_RANGE); break; }
        const u32 token = G[compact ? gi : 2u * gi];
        if (compact && (token >> 16u) > gi) { GB_ADD(GB_RANGE); break; }
        const u32 j = compact ? token & 65535u : token;
        const u32 f = compact ? (gi - (token >> 16u)) * 64u : G[2u * gi + 1u];
        if (j >= VK_EG_JOBS) { GB_ADD(GB_RANGE); continue; }
        const u32* w = J + 8u * j;
        const u32 hdr = w[0], v0 = w[1], count = w[2], stride = w[4], spec0 = w[5];
        const u64 row0 = w[3];
        for (u32 v = f; v < f + 64u && v < count; v++) {
            const u64 off = row0 + (u64)v * stride;
            if (stride != 16u || off + 16u > ab->size) { GB_ADD(GB_RANGE); continue; }
            u32* o = (u32*)((u8*)ab->mem + off);
            o[0] = hdr; o[1] = v0 + v; o[2] = v; o[3] = spec0 ^ 0x5A5A5A5Au;
            h = fk_hash(h, o, 16); rows++;
        }
    }
    s_gpu_rows += rows;
    fk_add(FK_GPUDISP, h ^ rows);
}
static void gpu_draw(VkBuffer vb, u64 vbo, u32 vc, u32 tag)
{
    fk_buf* b = fk_bufof(vb);
    s_gpu_draws++;
    if (tag >= s_ntags) { GB_ADD(GB_ROWS); fk_add(FK_GPUDRAW, 0); return; }
    __atomic_add_fetch(&s_seen[tag], 1u, __ATOMIC_RELAXED);
    if (!b || vbo + (u64)vc * 16u > b->size) { GB_ADD(GB_ROWS); fk_add(FK_GPUDRAW, tag); return; }
    const u64 h = fk_hash(FK_H0, (const u8*)b->mem + vbo, (size_t)vc * 16u);
    const edge_want* w = &s_want[tag];
    if (w->h != h || w->off != vbo || w->buf != vb || w->gen != b->gen) GB_ADD(GB_ROWS);
    fk_add(FK_GPUDRAW, h ^ tag);
}
static void gpu_run_cb(const fk_cbrec* c)
{
    u64 set = 0, vbo = 0; u32 pc0 = 0, pc1 = 0; VkBuffer vb = VK_NULL_HANDLE;
    for (u32 i = 0; i < c->n; i++) {
        const fk_cmd* m = &c->c[i];
        switch (m->kind) {
        case K_BINDDS: set = m->a; break;
        case K_PUSHC: pc0 = m->x[0]; pc1 = m->x[1]; break;
        case K_DISPATCH: gpu_dispatch(set, pc0, pc1, m->x[0]); break;
        case K_BINDVB: vb = (VkBuffer)(uintptr_t)m->a; vbo = m->b; break;
        case K_DRAW: gpu_draw(vb, vbo, m->x[0], m->x[3]); break;
        }
    }
}
static void gpu_submit(const VkSubmitInfo* si)
{
    s_gpu_submits++;
    for (u32 i = 0; i < si->commandBufferCount; i++) {
        fk_cbrec* c = fk_cb(si->pCommandBuffers[i]);
        if (!c || c->st != CB_EXEC) { GB_ADD(GB_CBSTATE); continue; }   /* not recorded (or not ended) when the queue takes it */
        gpu_run_cb(c);
        c->st = CB_USED;
    }
}

static void VKAPI_CALL fk_draw(VkCommandBuffer cb, u32 vc, u32 ic, u32 fv, u32 fi)
{ fk_slow(); const u32 a[5] = { (u32)(uintptr_t)cb, vc, ic, fv, fi }; fk_add(FK_DRAW, fk_hash(FK_H0, a, sizeof a)); if (s_edge_mode) fk_cbpush(cb, K_DRAW, vc, ic, fv, fi, 0, 0); }
static void VKAPI_CALL fk_draw_idx(VkCommandBuffer cb, u32 n, u32 inst, u32 first, int32_t vo, u32 fi)
{ fk_slow(); const u32 a[6] = { (u32)(uintptr_t)cb, n, inst, first, (u32)vo, fi }; fk_add(FK_DRAWIDX, fk_hash(FK_H0, a, sizeof a)); }
static void VKAPI_CALL fk_bind_pipe(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{ const u64 a[3] = { (u64)(uintptr_t)cb, (u64)bp, (u64)p }; fk_add(FK_BINDPIPE, fk_hash(FK_H0, a, sizeof a)); }
static void VKAPI_CALL fk_viewport(VkCommandBuffer cb, u32 first, u32 n, const VkViewport* v)
{ u64 h = fk_hash(FK_H0, &cb, sizeof cb); h = fk_hash(h, &first, 4); h = fk_hash(h, &n, 4); fk_add(FK_VIEWPORT, fk_hash(h, v, sizeof *v * n)); }
static void VKAPI_CALL fk_scissor(VkCommandBuffer cb, u32 first, u32 n, const VkRect2D* v)
{ u64 h = fk_hash(FK_H0, &cb, sizeof cb); h = fk_hash(h, &first, 4); h = fk_hash(h, &n, 4); fk_add(FK_SCISSOR, fk_hash(h, v, sizeof *v * n)); }
static void VKAPI_CALL fk_pushc(VkCommandBuffer cb, VkPipelineLayout lay, VkShaderStageFlags st, u32 off, u32 size, const void* data)
{
    u64 h = fk_hash(FK_H0, &cb, sizeof cb); h = fk_hash(h, &lay, sizeof lay);
    h = fk_hash(h, &st, 4); h = fk_hash(h, &off, 4); h = fk_hash(h, &size, 4);
    fk_add(FK_PUSHC, fk_hash(h, data, size));
    if (s_edge_mode && size == 8u) { const u32* p = (const u32*)data; fk_cbpush(cb, K_PUSHC, p[0], p[1], 0, 0, 0, 0); }
}
static void VKAPI_CALL fk_bind_ds(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout lay, u32 first, u32 n, const VkDescriptorSet* s, u32 ndyn, const u32* dyn)
{
    u64 h = fk_hash(FK_H0, &cb, sizeof cb); h = fk_hash(h, &bp, sizeof bp); h = fk_hash(h, &lay, sizeof lay);
    h = fk_hash(h, &first, 4); h = fk_hash(h, &n, 4); h = fk_hash(h, s, sizeof *s * n); h = fk_hash(h, &ndyn, 4);
    fk_add(FK_BINDDS, fk_hash(h, dyn, ndyn * 4u));
    if (s_edge_mode && n) fk_cbpush(cb, K_BINDDS, 0, 0, 0, 0, (u64)(uintptr_t)s[0], 0);
}
static void VKAPI_CALL fk_bind_vb(VkCommandBuffer cb, u32 first, u32 n, const VkBuffer* b, const VkDeviceSize* o)
{
    u64 h = fk_hash(FK_H0, &cb, sizeof cb); h = fk_hash(h, &first, 4); h = fk_hash(h, &n, 4); h = fk_hash(h, b, sizeof *b * n); fk_add(FK_BINDVB, fk_hash(h, o, sizeof *o * n));
    if (s_edge_mode && n) fk_cbpush(cb, K_BINDVB, 0, 0, 0, 0, (u64)(uintptr_t)b[0], o[0]);
}
static void VKAPI_CALL fk_dispatch(VkCommandBuffer cb, u32 x, u32 y, u32 z)
{
    const u32 a[4] = { (u32)(uintptr_t)cb, x, y, z };
    fk_add(FK_DISPATCH, fk_hash(FK_H0, a, sizeof a));
    if (s_edge_mode) fk_cbpush(cb, K_DISPATCH, x, y, z, 0, 0, 0);
}
static void VKAPI_CALL fk_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dep,
                                  u32 nm, const VkMemoryBarrier* m, u32 nb, const VkBufferMemoryBarrier* b, u32 ni, const VkImageMemoryBarrier* i)
{
    u64 h = fk_hash(FK_H0, &cb, sizeof cb); h = fk_hash(h, &src, 4); h = fk_hash(h, &dst, 4); h = fk_hash(h, &dep, 4);
    h = fk_hash(h, &nm, 4); h = fk_hash(h, m, sizeof *m * nm); h = fk_hash(h, &nb, 4); h = fk_hash(h, b, sizeof *b * nb);
    h = fk_hash(h, &ni, 4);
    fk_add(FK_BARRIER, fk_hash(h, i, sizeof *i * ni));
}
static void VKAPI_CALL fk_sref(VkCommandBuffer cb, VkStencilFaceFlags f, u32 ref)
{ const u32 a[3] = { (u32)(uintptr_t)cb, (u32)f, ref }; fk_add(FK_SREF, fk_hash(FK_H0, a, sizeof a)); }
static void VKAPI_CALL fk_bind_ib(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkIndexType t)
{ u64 h = fk_hash(FK_H0, &cb, sizeof cb); h = fk_hash(h, &buf, sizeof buf); h = fk_hash(h, &off, sizeof off); fk_add(FK_BINDIB, fk_hash(h, &t, sizeof t)); }
static void VKAPI_CALL fk_dbias(VkCommandBuffer cb, float c, float cl, float s)
{ u64 h = fk_hash(FK_H0, &cb, sizeof cb); h = fk_hash(h, &c, 4); h = fk_hash(h, &cl, 4); fk_add(FK_DBIAS, fk_hash(h, &s, 4)); }
static void VKAPI_CALL fk_clearc(VkCommandBuffer cb, VkImage img, VkImageLayout lay, const VkClearColorValue* c, u32 n, const VkImageSubresourceRange* rg)
{ u64 h = fk_hash(FK_H0, &cb, sizeof cb); h = fk_hash(h, &img, sizeof img); h = fk_hash(h, &lay, sizeof lay); h = fk_hash(h, c, sizeof *c); fk_add(FK_CLEARC, fk_hash(h, rg, sizeof *rg * n)); }
static void VKAPI_CALL fk_beginrp(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents c)
{
    u64 h = fk_hash(FK_H0, &cb, sizeof cb); h = fk_hash(h, &bi->renderPass, sizeof bi->renderPass); h = fk_hash(h, &bi->framebuffer, sizeof bi->framebuffer);
    h = fk_hash(h, &bi->clearValueCount, 4); h = fk_hash(h, &c, sizeof c);
    fk_add(FK_BEGINRP, fk_hash(h, bi->pClearValues, sizeof *bi->pClearValues * bi->clearValueCount));
}
static void VKAPI_CALL fk_endrp(VkCommandBuffer cb) { fk_add(FK_ENDRP, fk_hash(FK_H0, &cb, sizeof cb)); }
static VkResult VKAPI_CALL fk_begin(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi)
{
    u64 h = fk_hash(FK_H0, &cb, sizeof cb); fk_add(FK_BEGINCB, fk_hash(h, &bi->flags, sizeof bi->flags));
    if (s_edge_mode) { fk_cbrec* c = fk_cb(cb); if (!c || c->st != CB_INIT) GB_ADD(GB_CBSTATE); else { c->st = CB_REC; c->n = 0; } }
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL fk_end(VkCommandBuffer cb)
{
    fk_add(FK_ENDCB, fk_hash(FK_H0, &cb, sizeof cb));
    if (s_edge_mode) { fk_cbrec* c = fk_cb(cb); if (!c || c->st != CB_REC) GB_ADD(GB_CBSTATE); else c->st = CB_EXEC; }
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL fk_reset(VkCommandBuffer cb, VkCommandBufferResetFlags f)
{
    u64 h = fk_hash(FK_H0, &cb, sizeof cb); fk_add(FK_RESETCB, fk_hash(h, &f, sizeof f));
    if (s_edge_mode) { fk_cbrec* c = fk_cb(cb); if (!c) GB_ADD(GB_CBSTATE); else { c->st = CB_INIT; c->n = 0; } }
    return VK_SUCCESS;
}
static void VKAPI_CALL fk_upd(VkDevice dev, u32 nw, const VkWriteDescriptorSet* w, u32 nc, const VkCopyDescriptorSet* c)
{
    (void)c;
    u64 h = fk_hash(FK_H0, &dev, sizeof dev); h = fk_hash(h, &nw, 4); h = fk_hash(h, &nc, 4);
    for (u32 k = 0; k < nw; k++) {
        h = fk_hash(h, &w[k].dstSet, sizeof w[k].dstSet); h = fk_hash(h, &w[k].dstBinding, 4); h = fk_hash(h, &w[k].dstArrayElement, 4);
        h = fk_hash(h, &w[k].descriptorCount, 4); h = fk_hash(h, &w[k].descriptorType, 4);
        if (w[k].pImageInfo && (w[k].descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || w[k].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE))
            h = fk_hash(h, w[k].pImageInfo, sizeof(VkDescriptorImageInfo) * w[k].descriptorCount);
        if (w[k].pBufferInfo && (w[k].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || w[k].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER))
            h = fk_hash(h, w[k].pBufferInfo, sizeof(VkDescriptorBufferInfo) * w[k].descriptorCount);
        if (w[k].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER && w[k].pTexelBufferView)
            h = fk_hash(h, w[k].pTexelBufferView, sizeof(VkBufferView) * w[k].descriptorCount);
        if (s_edge_mode && w[k].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && w[k].pBufferInfo && w[k].dstBinding < 5u &&
            (u64)(uintptr_t)w[k].dstSet >= FK_DS0 && (u64)(uintptr_t)w[k].dstSet < FK_DS0 + 8u) {
            fk_dsb* d = &s_fkd[(u64)(uintptr_t)w[k].dstSet - FK_DS0];       /* the buffer, and which one it is (a handle may come back) */
            const fk_buf* b = fk_bufof(w[k].pBufferInfo[0].buffer);
            d->b[w[k].dstBinding] = w[k].pBufferInfo[0].buffer; d->gen[w[k].dstBinding] = b ? b->gen : 0u;
        }
    }
    fk_add(FK_UPDDS, h);
}
static void VKAPI_CALL fk_destroy_img(VkDevice d, VkImage o, const VkAllocationCallbacks* a)
{ (void)a; fk_need_empty(); u64 h = fk_hash(FK_H0, &d, sizeof d); fk_add(FK_DESTROY_IMG, fk_hash(h, &o, sizeof o)); }
static void VKAPI_CALL fk_destroy_buf(VkDevice d, VkBuffer o, const VkAllocationCallbacks* a)
{
    (void)a; fk_need_empty(); u64 h = fk_hash(FK_H0, &d, sizeof d); fk_add(FK_DESTROY_BUF, fk_hash(h, &o, sizeof o));
    if (s_edge_mode) { const u64 i = (u64)(uintptr_t)o - FKB_BASE; if (i < FKB_MAX) s_fkb[i].alive = 0; }
}
/* the memory of a --edge buffer goes (and its handle comes back, the way a driver reuses a handle) after the destroy */
static void VKAPI_CALL fk_free_mem(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks* a)
{
    (void)d; (void)a;
    const u64 i = (u64)(uintptr_t)m - FKB_BASE;
    if (!s_edge_mode || i >= FKB_MAX) return;
    free(s_fkb[i].mem); s_fkb[i].mem = NULL; s_fkb[i].alive = 0;
    s_fkb_free[s_fkb_nfree++] = (u32)i;
}
static VkResult VKAPI_CALL fk_reset_pool(VkDevice d, VkDescriptorPool o, VkDescriptorPoolResetFlags f)
{ fk_need_empty(); u64 h = fk_hash(FK_H0, &d, sizeof d); h = fk_hash(h, &o, sizeof o); fk_add(FK_RESET_POOL, fk_hash(h, &f, sizeof f)); return VK_SUCCESS; }
static VkResult VKAPI_CALL fk_submit(VkQueue q, u32 n, const VkSubmitInfo* si, VkFence f)
{
    fk_need_empty();
    u64 h = fk_hash(FK_H0, &q, sizeof q); h = fk_hash(h, &n, 4);
    for (u32 k = 0; k < n; k++) {                           /* which command buffers, in which order: part of the log */
        h = fk_hash(h, &si[k].commandBufferCount, 4);
        h = fk_hash(h, si[k].pCommandBuffers, sizeof(VkCommandBuffer) * si[k].commandBufferCount);
    }
    fk_add(FK_SUBMIT, fk_hash(h, &f, sizeof f));
    if (s_edge_mode) { fk_slow(); for (u32 k = 0; k < n; k++) gpu_submit(&si[k]); }
    return VK_SUCCESS;
}
/* the present record's work, on whichever thread runs it */
static u64 s_ring_present_hash;

typedef struct { u32 ops_total; u32 n_present, n_drain, n_big, n_destroy, n_submit, n_upd, n_direct_upd; } ring_stats;
static ring_stats s_rs;
static u64 s_rp_seq;
static u32 s_rp_rng;
static u32 rp_rnd(void) { s_rp_rng ^= s_rp_rng << 13; s_rp_rng ^= s_rp_rng >> 17; s_rp_rng ^= s_rp_rng << 5; return s_rp_rng; }
static void rp_fill(u8* b, u32 n) { for (u32 i = 0; i < n; i++) b[i] = (u8)(rp_rnd() >> 11); }

/* a present record, queued the way vk_present_async queues it */
static void ring_present(VkCommandBuffer cb)
{
    (void)cb;
    tq_present_rec* r = s_tq.running ? (tq_present_rec*)(void*)tq_alloc(TQ_PRESENT, (u32)sizeof *r, VK_NULL_HANDLE) : NULL;
    if (!r) { fk_add(FK_PRESENT, ++s_rp_seq); return; }          /* direct: the reference run's present */
    r->fence = VK_NULL_HANDLE; r->acq = VK_NULL_HANDLE; r->img = VK_NULL_HANDLE; r->view = VK_NULL_HANDLE;
    r->w = 0; r->ht = 0; r->hold = 0; r->eg = VK_NULL_HANDLE;
    r->seq = ++s_rp_seq;
    s_tq_pres_sent = r->seq;
    tq_commit((const u8*)r);
    tq_wake_force();
}

static int s_drainer_stop;
static void* ring_drainer(void* a)
{
    (void)a;
    u32 x = 12345u;
    while (!__atomic_load_n(&s_drainer_stop, __ATOMIC_ACQUIRE)) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        vk_tq_sync();                                   /* a thread that is not the producer: waits, adds nothing */
        usleep(20 + (x % 300u));
    }
    return NULL;
}

/* one program: `iters` random calls from `seed`; `threaded`: through the recorder's thunks */
static void ring_program(u32 iters, u32 seed, int idle_us)
{
    s_rp_rng = seed ? seed : 1u;
    const VkCommandBuffer cb1 = (VkCommandBuffer)(uintptr_t)0x1001, cb2 = (VkCommandBuffer)(uintptr_t)0x1002;
    const VkDevice dev = (VkDevice)(uintptr_t)0x2001;
    const VkQueue q = (VkQueue)(uintptr_t)0x3001;
    static u8 blob[1u << 20];
    const int nosync = getenv("BTH_NOSYNC") && getenv("BTH_NOSYNC")[0] == '1';   /* no destroys, submits or drains: the ring fills */
    for (u32 it = 0; it < iters; it++) {
        const VkCommandBuffer cb = (rp_rnd() & 1u) ? cb1 : cb2;
        u32 pick = rp_rnd() % 100u;
        s_rs.ops_total++;
        if (nosync && pick >= 93u && pick < 98u) pick = 0;
        if (pick < 22) pvkCmdDraw(cb, rp_rnd() % 9000u, 1u + rp_rnd() % 4u, rp_rnd() % 64u, rp_rnd() % 8u);
        else if (pick < 34) pvkCmdDrawIndexed(cb, rp_rnd() % 9000u, 1u + rp_rnd() % 3u, rp_rnd() % 50u, (int32_t)(rp_rnd() % 100u) - 50, rp_rnd() % 4u);
        else if (pick < 40) pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)(uintptr_t)(0x4000u + rp_rnd() % 400u));
        else if (pick < 46) {
            VkViewport v[3]; const u32 n = 1u + rp_rnd() % 3u;
            for (u32 k = 0; k < n; k++) { v[k].x = (float)(rp_rnd() % 640u); v[k].y = (float)(rp_rnd() % 360u); v[k].width = 1280.f; v[k].height = 720.f; v[k].minDepth = 0.f; v[k].maxDepth = 1.f; }
            pvkCmdSetViewport(cb, 0, n, v);
        } else if (pick < 51) {
            VkRect2D r[2]; const u32 n = 1u + rp_rnd() % 2u;
            for (u32 k = 0; k < n; k++) { r[k].offset.x = (int32_t)(rp_rnd() % 100u); r[k].offset.y = 0; r[k].extent.width = rp_rnd() % 1280u; r[k].extent.height = rp_rnd() % 720u; }
            pvkCmdSetScissor(cb, 0, n, r);
        } else if (pick < 58) {
            const u32 big = (rp_rnd() % 40u == 0u) && !nosync;
            const u32 size = big ? 150000u + rp_rnd() % 60000u : 4u * (1u + rp_rnd() % 32u);   /* big: over ring/8 of a 1 MB ring */
            rp_fill(blob, size);
            if (big) s_rs.n_big++;
            pvkCmdPushConstants(cb, (VkPipelineLayout)(uintptr_t)0x5001, VK_SHADER_STAGE_ALL_GRAPHICS, 0, size, blob);
        } else if (pick < 64) {
            VkDescriptorSet s[4]; u32 dyn[3]; const u32 n = 1u + rp_rnd() % 4u, nd = rp_rnd() % 4u;
            for (u32 k = 0; k < n; k++) s[k] = (VkDescriptorSet)(uintptr_t)(0x6000u + rp_rnd() % 900u);
            for (u32 k = 0; k < nd; k++) dyn[k] = rp_rnd() % 4096u;
            pvkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipelineLayout)(uintptr_t)0x5001, 0, n, s, nd, nd ? dyn : NULL);
        } else if (pick < 68) {
            VkBuffer b[3]; VkDeviceSize o[3]; const u32 n = 1u + rp_rnd() % 3u;
            for (u32 k = 0; k < n; k++) { b[k] = (VkBuffer)(uintptr_t)(0x7000u + rp_rnd() % 200u); o[k] = rp_rnd() % 65536u; }
            pvkCmdBindVertexBuffers(cb, 0, n, b, o);
        } else if (pick < 72) {
            VkImageMemoryBarrier ib[3]; const u32 n = rp_rnd() % 4u;
            memset(ib, 0, sizeof ib);
            for (u32 k = 0; k < n; k++) { ib[k].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER; ib[k].image = (VkImage)(uintptr_t)(0x8000u + rp_rnd() % 300u); ib[k].oldLayout = (VkImageLayout)(rp_rnd() % 4u); ib[k].newLayout = (VkImageLayout)(rp_rnd() % 4u); }
            pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, n, n ? ib : NULL);
        } else if (pick < 75) pvkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, rp_rnd() % 256u);
        else if (pick < 77) pvkCmdBindIndexBuffer(cb, (VkBuffer)(uintptr_t)(0x9000u + rp_rnd() % 50u), rp_rnd() % 1024u, VK_INDEX_TYPE_UINT16);
        else if (pick < 79) pvkCmdSetDepthBias(cb, (float)(rp_rnd() % 7u), 0.f, (float)(rp_rnd() % 5u));
        else if (pick < 81) {
            VkClearColorValue c; VkImageSubresourceRange rg;
            memset(&c, 0, sizeof c); memset(&rg, 0, sizeof rg);
            c.float32[0] = (float)(rp_rnd() % 10u); rg.levelCount = 1; rg.layerCount = 1;
            pvkCmdClearColorImage(cb, (VkImage)(uintptr_t)(0x8000u + rp_rnd() % 300u), VK_IMAGE_LAYOUT_GENERAL, &c, 1, &rg);
        } else if (pick < 83) {
            VkRenderPassBeginInfo bi; VkClearValue cv[3]; const u32 n = rp_rnd() % 4u;
            memset(&bi, 0, sizeof bi); memset(cv, 0, sizeof cv);
            bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; bi.renderPass = (VkRenderPass)(uintptr_t)(0xA000u + rp_rnd() % 20u);
            bi.framebuffer = (VkFramebuffer)(uintptr_t)(0xB000u + rp_rnd() % 20u); bi.clearValueCount = n; bi.pClearValues = n ? cv : NULL;
            for (u32 k = 0; k < n; k++) cv[k].color.float32[0] = (float)(rp_rnd() % 100u);
            pvkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        } else if (pick < 85) pvkCmdEndRenderPass(cb);
        else if (pick < 87) {
            VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof bi);
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO; bi.flags = rp_rnd() % 2u;
            pvkBeginCommandBuffer(cb, &bi);
        } else if (pick < 88) pvkEndCommandBuffer(cb);
        else if (pick < 89) pvkResetCommandBuffer(cb, rp_rnd() % 2u);
        else if (pick < 93) {                       /* descriptor writes: the queued form, and the forms that go direct */
            VkWriteDescriptorSet w[3]; VkDescriptorImageInfo ii[3]; VkDescriptorBufferInfo bi[3]; VkBufferView tv[3];
            const u32 n = 1u + rp_rnd() % 3u, direct = (rp_rnd() % 7u == 0u) && !nosync;
            memset(w, 0, sizeof w); memset(ii, 0, sizeof ii); memset(bi, 0, sizeof bi); memset(tv, 0, sizeof tv);
            for (u32 k = 0; k < n; k++) {
                w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[k].dstSet = (VkDescriptorSet)(uintptr_t)(0x6000u + rp_rnd() % 900u);
                w[k].dstBinding = k; w[k].descriptorCount = 1;
                if (direct && k == 0) { w[k].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER; tv[k] = (VkBufferView)(uintptr_t)(0xC000u + rp_rnd() % 10u); w[k].pTexelBufferView = &tv[k]; }
                else if (rp_rnd() & 1u) { w[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; ii[k].sampler = (VkSampler)(uintptr_t)(0xD000u + rp_rnd() % 20u); ii[k].imageView = (VkImageView)(uintptr_t)(0xE000u + rp_rnd() % 300u); ii[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL; w[k].pImageInfo = &ii[k]; }
                else { w[k].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; bi[k].buffer = (VkBuffer)(uintptr_t)(0x7000u + rp_rnd() % 200u); bi[k].offset = rp_rnd() % 4096u; bi[k].range = 256; w[k].pBufferInfo = &bi[k]; }
            }
            s_rs.n_upd++; if (direct) s_rs.n_direct_upd++;
            pvkUpdateDescriptorSets(dev, n, w, 0, NULL);
        } else if (pick < 94) { s_rs.n_destroy++; pvkDestroyImage(dev, (VkImage)(uintptr_t)(0x8000u + rp_rnd() % 300u), NULL); }
        else if (pick < 95) { s_rs.n_destroy++; pvkDestroyBuffer(dev, (VkBuffer)(uintptr_t)(0x7000u + rp_rnd() % 200u), NULL); }
        else if (pick < 96) { s_rs.n_destroy++; pvkResetDescriptorPool(dev, (VkDescriptorPool)(uintptr_t)0xF001, 0); }
        else if (pick < 98) { s_rs.n_submit++; VkSubmitInfo si; memset(&si, 0, sizeof si); pvkQueueSubmit(q, 1, &si, (VkFence)(uintptr_t)(0xF100u + rp_rnd() % 4u)); }
        else {
            const u32 a = rp_rnd(), b = rp_rnd();                /* drawn in every run: the program is the same */
            if (a % 3u == 0u || nosync) { s_rs.n_present++; ring_present(cb); if ((b & 1u) && s_tq.running && !nosync) vk_tq_present_wait(s_rp_seq); }
            else { s_rs.n_drain++; vk_tq_sync(); }
        }
        { const u32 i1 = rp_rnd(), i2 = rp_rnd();
          if (idle_us && i1 % 400u == 0u) usleep(i2 % (u32)idle_us); }   /* the worker goes to sleep */
    }
    if (s_tq.running) { vk_tq_present_wait(s_rp_seq); vk_tq_sync(); }
}

/* what vk_eg_init and its shutdown call (not part of the recorder), and the buffers vk_edge_gpu.inc takes from the backend */
static u32 s_fk_ncb_alloc, s_fk_nds_alloc;
static void VKAPI_CALL fk_get_phys_props(VkPhysicalDevice d, VkPhysicalDeviceProperties* p)
{ (void)d; memset(p, 0, sizeof *p); p->limits.maxStorageBufferRange = 128u << 20; }
static VkResult VKAPI_CALL fk_create_dsl(VkDevice d, const VkDescriptorSetLayoutCreateInfo* ci, const VkAllocationCallbacks* a, VkDescriptorSetLayout* o)
{ (void)d; (void)ci; (void)a; *o = (VkDescriptorSetLayout)(uintptr_t)0x1401; return VK_SUCCESS; }
static VkResult VKAPI_CALL fk_create_pl(VkDevice d, const VkPipelineLayoutCreateInfo* ci, const VkAllocationCallbacks* a, VkPipelineLayout* o)
{ (void)d; (void)ci; (void)a; *o = (VkPipelineLayout)(uintptr_t)0x1402; return VK_SUCCESS; }
static VkResult VKAPI_CALL fk_create_shader(VkDevice d, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks* a, VkShaderModule* o)
{ (void)d; (void)ci; (void)a; *o = (VkShaderModule)(uintptr_t)0x1403; return VK_SUCCESS; }
static void VKAPI_CALL fk_destroy_shader(VkDevice d, VkShaderModule m, const VkAllocationCallbacks* a) { (void)d; (void)m; (void)a; }
static VkResult VKAPI_CALL fk_create_compute(VkDevice d, VkPipelineCache c, u32 n, const VkComputePipelineCreateInfo* ci, const VkAllocationCallbacks* a, VkPipeline* o)
{ (void)d; (void)c; (void)ci; (void)a; for (u32 i = 0; i < n; i++) o[i] = (VkPipeline)(uintptr_t)(0x1404u + i); return VK_SUCCESS; }
static VkResult VKAPI_CALL fk_create_dpool(VkDevice d, const VkDescriptorPoolCreateInfo* ci, const VkAllocationCallbacks* a, VkDescriptorPool* o)
{ (void)d; (void)ci; (void)a; *o = (VkDescriptorPool)(uintptr_t)0x1405; return VK_SUCCESS; }
static VkResult VKAPI_CALL fk_alloc_cb(VkDevice d, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* o)
{ (void)d; (void)ai; if (s_fk_ncb_alloc >= 2u) return VK_ERROR_OUT_OF_HOST_MEMORY; *o = (VkCommandBuffer)(uintptr_t)(0x1201u + s_fk_ncb_alloc++); return VK_SUCCESS; }
static VkResult VKAPI_CALL fk_alloc_ds(VkDevice d, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* o)
{ (void)d; (void)ai; if (s_fk_nds_alloc >= 2u) return VK_ERROR_OUT_OF_HOST_MEMORY; *o = (VkDescriptorSet)(uintptr_t)(FK_DS0 + s_fk_nds_alloc++); return VK_SUCCESS; }
static void VKAPI_CALL fk_destroy_pipe(VkDevice d, VkPipeline o, const VkAllocationCallbacks* a) { (void)d; (void)o; (void)a; }
static void VKAPI_CALL fk_destroy_dpool(VkDevice d, VkDescriptorPool o, const VkAllocationCallbacks* a) { (void)d; (void)o; (void)a; }
static void VKAPI_CALL fk_destroy_pl(VkDevice d, VkPipelineLayout o, const VkAllocationCallbacks* a) { (void)d; (void)o; (void)a; }
static void VKAPI_CALL fk_destroy_dsl(VkDevice d, VkDescriptorSetLayout o, const VkAllocationCallbacks* a) { (void)d; (void)o; (void)a; }
static void fk_install_setup_fakes(void)
{
    pvkGetPhysicalDeviceProperties = fk_get_phys_props; pvkCreateDescriptorSetLayout = fk_create_dsl; pvkCreatePipelineLayout = fk_create_pl;
    pvkCreateShaderModule = fk_create_shader; pvkDestroyShaderModule = fk_destroy_shader; pvkCreateComputePipelines = fk_create_compute;
    pvkCreateDescriptorPool = fk_create_dpool; pvkAllocateCommandBuffers = fk_alloc_cb; pvkAllocateDescriptorSets = fk_alloc_ds;
    pvkDestroyPipeline = fk_destroy_pipe; pvkDestroyDescriptorPool = fk_destroy_dpool;
    pvkDestroyPipelineLayout = fk_destroy_pl; pvkDestroyDescriptorSetLayout = fk_destroy_dsl;
}
static int vk_create_host_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    (void)usage;
    const u32 idx = s_fkb_nfree ? s_fkb_free[--s_fkb_nfree] : s_fkb_next++;     /* a freed handle is reused first */
    if (idx >= FKB_MAX) return -1;
    void* m = calloc(1, (size_t)size);
    if (!m) return -1;
    s_fkb[idx].mem = m; s_fkb[idx].size = size; s_fkb[idx].gen = ++s_fkb_gen; s_fkb[idx].alive = 1;
    b->buf = (VkBuffer)(uintptr_t)(FKB_BASE + idx); b->mem = (VkDeviceMemory)(uintptr_t)(FKB_BASE + idx);
    b->ptr = m; b->size = size; b->coherent = 1;
    return 0;
}
static void vk_destroy_idle_buffer(vk_buffer* b)
{
    if (b->buf) pvkDestroyBuffer(s_vk.device, b->buf, NULL);
    if (b->mem) pvkFreeMemory(s_vk.device, b->mem, NULL);
    memset(b, 0, sizeof *b);
}
/* all of --edge's fake state, between two runs (no thread is running then) */
static void fk_world_reset(void)
{
    for (u32 i = 0; i < FKB_MAX; i++) { free(s_fkb[i].mem); }
    memset(s_fkb, 0, sizeof s_fkb); memset(s_fkb_free, 0, sizeof s_fkb_free);
    s_fkb_nfree = s_fkb_next = 0;
    memset(s_fkd, 0, sizeof s_fkd);
    static const u64 cbh[FK_NCB] = { 0x1101, 0x1102, 0x1201, 0x1202 };
    for (u32 i = 0; i < FK_NCB; i++) { free(s_cbr[i].c); memset(&s_cbr[i], 0, sizeof s_cbr[i]); s_cbr[i].h = (VkCommandBuffer)(uintptr_t)cbh[i]; }
    memset(s_gb, 0, sizeof s_gb);
    s_gpu_disp = s_gpu_rows = s_gpu_draws = s_gpu_submits = 0;
    s_fk_ncb_alloc = s_fk_nds_alloc = 0;
    memset(&s_vkeg, 0, sizeof s_vkeg);
    memset(&s_batch, 0, sizeof s_batch);
    s_fif_cur = 0;
    s_vk.device = (VkDevice)(uintptr_t)0x2001; s_vk.phys = (VkPhysicalDevice)(uintptr_t)0x2002; s_vk.pool = (VkCommandPool)(uintptr_t)0x2003;
}

static void ring_install_fakes(void)
{
    pvkCmdDraw = fk_draw; pvkCmdDrawIndexed = fk_draw_idx; pvkCmdBindPipeline = fk_bind_pipe; pvkCmdSetViewport = fk_viewport;
    pvkCmdSetScissor = fk_scissor; pvkCmdPushConstants = fk_pushc; pvkCmdBindDescriptorSets = fk_bind_ds;
    pvkCmdBindVertexBuffers = fk_bind_vb; pvkCmdPipelineBarrier = fk_barrier; pvkCmdSetStencilReference = fk_sref;
    pvkCmdBindIndexBuffer = fk_bind_ib; pvkCmdSetDepthBias = fk_dbias; pvkCmdClearColorImage = fk_clearc;
    pvkCmdBeginRenderPass = fk_beginrp; pvkCmdEndRenderPass = fk_endrp; pvkBeginCommandBuffer = fk_begin;
    pvkEndCommandBuffer = fk_end; pvkResetCommandBuffer = fk_reset; pvkUpdateDescriptorSets = fk_upd;
    pvkDestroyImage = fk_destroy_img; pvkDestroyBuffer = fk_destroy_buf; pvkResetDescriptorPool = fk_reset_pool;
    pvkQueueSubmit = fk_submit;
    pvkCmdDispatch = fk_dispatch; pvkFreeMemory = fk_free_mem;
    fk_install_setup_fakes();
}

static u64 fk_total(const fk_ent* e, u64 n)
{
    u64 h = FK_H0;
    for (u64 i = 0; i < n; i++) { h = fk_hash(h, &e[i].op, 4); h = fk_hash(h, &e[i].h, 8); }
    return h;
}

static int ring_main(u32 iters, u32 seed)
{
    const char* ie = getenv("BTH_IDLE_US"); const int idle_us = ie ? atoi(ie) : 0;
    { const char* de = getenv("BTH_DELAY_NS"); s_fk_delay_ns = de ? (u64)atoll(de) : 0u; }
    /* 1. the program run directly: the reference */
    ring_install_fakes();
    s_fk_threaded = 0;
    ring_program(iters, seed, 0);
    const u64 n0 = s_fk_n, h0 = fk_total(s_fk, s_fk_n);
    const ring_stats rs0 = s_rs;
    /* 2. the same program through the recorder, install and stop three times (a restart works) */
    int rc = 0;
    for (int cycle = 0; cycle < 3; cycle++) {
        s_fk_n = 0; s_fk_on_worker = 0; s_fk_bad = 0; memset(&s_rs, 0, sizeof s_rs); s_rp_seq = 0;
        s_bth_presents_exec = 0; s_bth_present_on_worker = 0;
        ring_install_fakes();
        vk_tq_install();
        if (!s_tq.running) { printf("[FAIL] the recorder did not start (set PS3RECOMP_VK_THREADED=1)\n"); return 2; }
        s_fk_threaded = 1;
        pthread_t th; int dr = 0;
        if (getenv("BTH_DRAINER") && getenv("BTH_DRAINER")[0] == '1') { __atomic_store_n(&s_drainer_stop, 0, __ATOMIC_RELEASE); dr = pthread_create(&th, NULL, ring_drainer, NULL) == 0; }
        ring_program(iters, seed, idle_us);
        if (dr) { __atomic_store_n(&s_drainer_stop, 1, __ATOMIC_RELEASE); pthread_join(th, NULL); }
        vk_tq_sync();
        s_fk_threaded = 0;
        const u64 on_worker = s_fk_on_worker, pres = s_bth_presents_exec, pres_w = s_bth_present_on_worker;
        const u64 n_cmds = s_tq.n_cmds, n_syncs = s_tq.n_syncs, n_full = s_tq.n_full, n_wakes = s_tq.n_wakes;
        vk_tq_stop();
        const u64 n1 = s_fk_n, h1 = fk_total(s_fk, s_fk_n);
        const int same = n1 == n0 && h1 == h0 && s_fk_bad == 0 && pres == s_rs.n_present && pres == s_rp_seq;
        printf("ring cycle %d: %llu calls (%llu on the worker), log %016llX vs %016llX direct, empty-ring violations %llu, presents %llu/%llu on worker %llu,"
               " records %llu drains %llu ring-full %llu wakes %llu -> %s\n", cycle, (unsigned long long)n1, (unsigned long long)on_worker,
               (unsigned long long)h1, (unsigned long long)h0, (unsigned long long)s_fk_bad, (unsigned long long)pres, (unsigned long long)s_rp_seq,
               (unsigned long long)pres_w, (unsigned long long)n_cmds, (unsigned long long)n_syncs, (unsigned long long)n_full, (unsigned long long)n_wakes,
               same ? "SAME" : "DIFFERENT");
        if (!same) rc = 1;
        if (cycle == 0 && on_worker == 0) { printf("[FAIL] nothing ran on the worker\n"); rc = 1; }
    }
    printf("ring program: %u iterations, seed %u, %u big records, %u destroys, %u submits, %u descriptor writes (%u direct)\n",
           iters, seed, rs0.n_big, rs0.n_destroy, rs0.n_submit, rs0.n_upd, rs0.n_direct_upd);
    printf(rc ? "RING_FAIL\n" : "RING_OK\n");
    return rc;
}


/* ====================================================================================================================
 * --edge: Edge GPU skinning (vk_edge_gpu.inc, the real file) on the recorder's thunks, against the fake driver's GPU model.
 *
 * The program is the backend's own sequence, modelled by the edge_* functions below (tests/vk_edge_glue_check.py checks the
 * model's anchors against rsx_vulkan_backend.c): per draw, the engine's two edge_jobs calls (vk_eng_edge_jobs), vk_eng_draw's
 * hand-over (take = npend), the draw body's room check (a full arena: flush, destroy, make again), the vertex copy, vk_eg_append,
 * and the draw's own commands; a mid-frame flush (vk_submit_and_wait_at: End, vk_eg_pre, submit); the frame's end, either the
 * async present (vk_present_async: vk_eg_pre, one TQ_PRESENT record that carries the Edge command buffer, the wait for the
 * previous present, vk_fif_advance) or the synchronous one (a drain, direct recording, the same submit). The reference run is the
 * same program with the recorder off: its fake driver calls are the calls the backend made before, in the order they were made.
 * ================================================================================================================== */
static struct {
    VkCommandBuffer cmd[2];                 /* s_vk.cmd of each frame slot */
    VkFence fence[2];
    vk_buffer arena[2];                     /* a slot's vertex arena while the slot is not the current one (vk_fif_advance's FIF_SW) */
    int recording;                          /* s_batch.recording */
    u64 rows_cap, rows_used;                /* the current arena, in rows of 16 bytes */
    u64 pseq, n_present_finish, n_fallback;
    u32 tag;
    u64 n_edge, n_taken, n_refused, n_plain, n_flush, n_grow, n_regrow, n_present, n_sync;
} E;
static int s_edge_async = 1, s_edge_full;
static u32 s_edge_rows_max;

static void edge_begin(void)                /* vk_begin: the frame's command buffer, when none is open */
{
    if (E.recording) return;
    const VkCommandBuffer cb = E.cmd[s_fif_cur];
    VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pvkResetCommandBuffer(cb, 0);
    pvkBeginCommandBuffer(cb, &bi);
    E.recording = 1;
}
/* the submit: the Edge command buffer first (rsx_vulkan_backend.c: eg_cbs[2] = { vk_eg_pre(), s_vk.cmd }) */
static void edge_submit(VkCommandBuffer cmd, VkCommandBuffer eg, VkFence f, int present)
{
    VkSubmitInfo si; memset(&si, 0, sizeof si);
    VkCommandBuffer cbs[2] = { eg, cmd };
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    if (eg) { si.commandBufferCount = 2; si.pCommandBuffers = cbs; }
    if (present && BTH_GM == 1) { si.commandBufferCount = 1; si.pCommandBuffers = &cmd; }                      /* the async present before run 138 */
    if (present && BTH_GM == 2 && eg) { cbs[0] = cmd; cbs[1] = eg; }
    pvkQueueSubmit((VkQueue)(uintptr_t)0x3001, 1, &si, f);
}
/* vk_submit_and_wait_at, as far as the Edge slots see it */
static void edge_flush(void)
{
    if (!E.recording) return;
    E.recording = 0;
    const VkCommandBuffer cmd = E.cmd[s_fif_cur];
    pvkEndCommandBuffer(cmd);
    VkCommandBuffer eg = vk_eg_pre();
    if (BTH_GM == 8) eg = VK_NULL_HANDLE;
    edge_submit(cmd, eg, E.fence[s_fif_cur], 0);
    E.n_flush++;
}
/* vk_destroy_buffer + the arena's make: the batch goes first, the other slot's frame is waited for, the buffer is destroyed,
 * vk_edge_gpu.inc is told, a new one is made (a freed handle comes back first) */
static void edge_arena_make(u64 rows)
{
    vk_buffer* b = &s_batch.varena;
    if (E.recording && b->buf && BTH_GM != 10) edge_flush();
    if (b->buf && s_tq.running) vk_tq_present_wait(s_tq_pres_sent);        /* vk_fif_wait_other */
    vk_destroy_idle_buffer(b);
    if (BTH_GM != 7) vk_eg_arena_gone();
    if (vk_create_host_buffer(b, rows * 16u, 0)) { printf("[FAIL] the fake arena could not be made\n"); exit(2); }
    E.rows_cap = rows; E.rows_used = 0;
}
/* vk_fif_advance: the slot's arena goes aside, the other slot's comes back, the table gets its new frame */
static void edge_fif_advance(void)
{
    const u32 cur = s_fif_cur;
    E.arena[cur] = s_batch.varena;
    s_fif_cur = cur ^ 1u;
    s_batch.varena = E.arena[s_fif_cur];
    E.rows_cap = s_batch.varena.size / 16u; E.rows_used = 0;
    vk_eg_frame();
}
/* vk_present_finish: the present's own recording into the frame's command buffer, End, the submit with the Edge command buffer.
 * pre_here: vk_eg_pre runs here (the synchronous present, where it sits between the End and the submit) */
static void edge_present_finish(VkCommandBuffer cmd, VkFence fence, u64 seq, VkCommandBuffer eg, int pre_here)
{
    VkImageMemoryBarrier ib; memset(&ib, 0, sizeof ib);
    ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER; ib.image = (VkImage)(uintptr_t)(0x8000u + (u32)(seq % 7u)); ib.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
    pvkEndCommandBuffer(cmd);
    if (pre_here && BTH_GM != 9) eg = vk_eg_pre();
    if (!pre_here && BTH_GM == 4) eg = vk_eg_pre();                         /* wrong: on the worker, after the slot moved on */
    edge_submit(cmd, eg, fence, 1);
    if (pre_here && BTH_GM == 9) (void)vk_eg_pre();                        /* wrong: after the submit */
    s_bth_presents_exec++; s_bth_present_on_worker += (u64)t_tq_worker; E.n_present_finish++;
    fk_add(FK_PRESENT, seq);
}
static void edge_present_exec(const tq_present_rec* r) { edge_present_finish(r->h.cb, r->fence, r->seq, r->eg, 0); }
/* vk_present_async */
static void edge_present_async(void)
{
    edge_begin();
    E.recording = 0;
    const VkCommandBuffer cmd = E.cmd[s_fif_cur];
    const VkFence fence = E.fence[s_fif_cur];
    VkCommandBuffer eg = VK_NULL_HANDLE;
    if (BTH_GM == 3) eg = s_vkeg.s[s_fif_cur].nj ? s_vkeg.s[s_fif_cur].cb : VK_NULL_HANDLE;   /* the handle is known before the records are */
    else if (BTH_GM != 4 && BTH_GM != 5) eg = vk_eg_pre();
    const u64 seq = ++E.pseq;
    tq_present_rec* p = (tq_present_rec*)(void*)tq_alloc(TQ_PRESENT, (u32)sizeof *p, cmd);
    if (p) {
        p->hold = 0; p->eg = eg;
        p->fence = fence; p->acq = VK_NULL_HANDLE; p->img = VK_NULL_HANDLE; p->view = VK_NULL_HANDLE; p->w = 1280; p->ht = 720;
        p->seq = ++s_tq_pres_sent;
        if (p->seq != seq) { printf("[FAIL] present numbers differ (%llu, %llu)\n", (unsigned long long)p->seq, (unsigned long long)seq); exit(2); }
        tq_commit((const u8*)p);
        tq_wake_force();
    } else {
        E.n_fallback++;
        vk_tq_sync();
        const int was = s_tq.direct;
        s_tq.direct = 1;
        edge_present_finish(cmd, fence, seq, eg, 0);
        s_tq.direct = was;
    }
    if (BTH_GM == 3) (void)vk_eg_pre();                                     /* wrong: behind the present record in the ring */
    if (BTH_GM != 6) vk_tq_present_wait(s_tq_pres_sent - (p ? 1u : 0u));
    __atomic_store_n(&s_tq_nodrain, 1, __ATOMIC_RELAXED);
    edge_fif_advance();
    __atomic_store_n(&s_tq_nodrain, 0, __ATOMIC_RELAXED);
    if (BTH_GM == 5) (void)vk_eg_pre();                                     /* wrong: the other slot's jobs */
    E.n_present++;
}
/* vk_present_window_run's synchronous branch: a drain, then direct recording until the body returns */
static void edge_present_sync(void)
{
    vk_tq_sync();
    const int was = s_tq.direct;
    s_tq.direct = 1;
    edge_begin();
    E.recording = 0;
    edge_present_finish(E.cmd[s_fif_cur], E.fence[s_fif_cur], ++E.pseq, VK_NULL_HANDLE, 1);
    edge_fif_advance();
    s_tq.direct = was;
    E.n_present++; E.n_sync++;
}
static void edge_present(void) { if (s_edge_async) edge_present_async(); else edge_present_sync(); }

/* one draw: `allow_edge` = the engine has Edge items for it */
static void edge_draw_item(int allow_edge)
{
    static u8 blob[1u << 18];
    rsx_be_edge_job jobs[VK_EG_PEND] = {0};
    u32 nj = 0, rows_edge = 0, rows_of[VK_EG_PEND];
    if (allow_edge) {
        nj = 1u + rp_rnd() % (s_edge_full ? 6u : 3u);
        const u32 maxc = s_edge_full ? 40u : 200u;
        for (u32 k = 0; k < nj; k++) {
            const u32 count = 1u + rp_rnd() % maxc;
            jobs[k].hdr = rp_rnd(); jobs[k].v0 = rp_rnd() % 4096u; jobs[k].count = count; jobs[k].row0 = rows_edge * 16u;
            for (unsigned s = 0; s < 3; s++) jobs[k].spec[s] = rp_rnd() & 4095u;
            rows_of[k] = rows_edge; rows_edge += count;
        }
    }
    const u32 extra = rp_rnd() % 24u + (nj ? 0u : 1u);
    const u32 N = rows_edge + extra;
    int taken = 0;
    if (nj) {                                                               /* the engine, right before draw() */
        if (rp_rnd() % 5u == 0u) (void)vk_eng_edge_jobs(NULL, NULL, 0);
        taken = vk_eng_edge_jobs(NULL, jobs, nj);
        E.n_edge++; if (taken) E.n_taken++; else E.n_refused++;
    } else E.n_plain++;
    s_vkeg.take = s_vkeg.npend; s_vkeg.npend = 0;                           /* vk_eng_draw */
    edge_begin();
    if (E.rows_used + N > E.rows_cap) {                                     /* the arena is full: the batch goes, the arena grows */
        edge_flush();
        u64 rows = E.rows_cap;
        if (rows < s_edge_rows_max && (rp_rnd() & 1u)) rows *= 2u;
        while (rows < N) rows *= 2u;
        edge_arena_make(rows);
        E.n_grow++;
        edge_begin();
    }
    const VkCommandBuffer cmd = E.cmd[s_fif_cur];
    const u32 tag = E.tag++;
    const u64 voff = E.rows_used * 16u;
    u32* rows = (u32*)((u8*)s_batch.varena.ptr + voff);
    u64 wh = FK_H0;
    for (u32 r = 0; r < N; r++) {                                           /* the vertex copy; wh = what the draw must read once the dispatch ran */
        u32 want[4], have[4];
        int in_job = -1;
        if (taken) for (u32 k = 0; k < nj; k++) if (r >= rows_of[k] && r < rows_of[k] + jobs[k].count) in_job = (int)k;
        if (in_job >= 0) {
            const rsx_be_edge_job* j = &jobs[in_job]; const u32 v = r - rows_of[in_job];
            want[0] = j->hdr; want[1] = j->v0 + v; want[2] = v; want[3] = j->spec[0] ^ 0x5A5A5A5Au;
            have[0] = 0xBAD0BAD0u; have[1] = tag; have[2] = r; have[3] = 0xBADu;     /* what the copy leaves in a slot the dispatch fills */
        } else {
            want[0] = have[0] = 0xC0DE0000u | (tag & 0xFFFFu); want[1] = have[1] = r; want[2] = have[2] = tag; want[3] = have[3] = 0x1111u;
        }
        memcpy(rows + 4u * r, have, 16u);
        wh = fk_hash(wh, want, 16u);
    }
    { const fk_buf* ab = fk_bufof(s_batch.varena.buf);
      s_want[tag].h = wh; s_want[tag].off = voff; s_want[tag].buf = s_batch.varena.buf; s_want[tag].gen = ab ? ab->gen : 0u; }
    if (__builtin_expect(s_vkeg.take != 0, 0)) vk_eg_append(voff, 16u, N);     /* the batched body: `if (take && vertices)` */
    /* the draw's own commands: some state, the vertex buffer, the draw (a push that is bigger than a small ring's 1/8 now and then) */
    if (rp_rnd() & 1u) { VkViewport v; memset(&v, 0, sizeof v); v.width = 1280.f; v.height = 720.f; v.maxDepth = 1.f; v.x = (float)(rp_rnd() % 64u); pvkCmdSetViewport(cmd, 0, 1, &v); }
    if (rp_rnd() % 3u == 0u) { u32 pc[4] = { rp_rnd(), rp_rnd(), rp_rnd(), rp_rnd() }; pvkCmdPushConstants(cmd, (VkPipelineLayout)(uintptr_t)0x5001, VK_SHADER_STAGE_ALL_GRAPHICS, 0, sizeof pc, pc); }
    /* (the long-frame configurations leave these out: each one drains, and the ring would never fill) */
    if (rp_rnd() % (s_edge_full ? 1000000u : 250u) == 0u) pvkCmdPushConstants(cmd, (VkPipelineLayout)(uintptr_t)0x5001, VK_SHADER_STAGE_ALL_GRAPHICS, 0, 150000u + rp_rnd() % 60000u, blob);
    { const VkBuffer vb = s_batch.varena.buf; const VkDeviceSize vo = voff; pvkCmdBindVertexBuffers(cmd, 0, 1, &vb, &vo); }
    pvkCmdDraw(cmd, N, 1, 0, tag);
    E.rows_used += N;
}

static void edge_program(u32 iters, u32 seed, int idle_us)
{
    s_rp_rng = seed ? seed : 1u;
    for (u32 it = 0; it < iters; it++) {
        const u32 pick = rp_rnd() % 100u;
        const u32 on = s_edge_full ? 0u : 1u;                               /* BTH_EDGE_FULL: nothing ends the frame's batch */
        if (pick < 42 || (!on && pick >= 72 && pick < 82)) edge_draw_item(1);
        else if (pick < 66) edge_draw_item(0);
        else if (pick < 72) { edge_begin(); VkRect2D r; memset(&r, 0, sizeof r); r.extent.width = 1 + rp_rnd() % 1280u; r.extent.height = 720; pvkCmdSetScissor(E.cmd[s_fif_cur], 0, 1, &r); }
        else if (pick < 75 && on) edge_flush();
        else if (pick < 79 && on) edge_present();
        else if (pick < 80 && on) { edge_arena_make(E.rows_cap); E.n_regrow++; }      /* the arena made again, at the same size: its handle comes back (the batch goes first) */
        else if (pick < 82 && on) vk_tq_sync();
        else if (pick < 92) edge_draw_item(1);
        else edge_draw_item(0);
        { const u32 i1 = rp_rnd(), i2 = rp_rnd();
          if (idle_us && i1 % 400u == 0u) usleep(i2 % (u32)idle_us); }
    }
    edge_flush();
    edge_present();
    if (s_tq.running) { vk_tq_present_wait(s_tq_pres_sent); vk_tq_sync(); }
}

static void edge_world_start(int threaded)
{
    fk_world_reset();
    memset(&E, 0, sizeof E);
    memset(s_want, 0, (size_t)s_ntags * sizeof *s_want); memset(s_seen, 0, (size_t)s_ntags * sizeof *s_seen);
    s_fk_n = 0; s_fk_on_worker = 0; s_fk_bad = 0;
    s_bth_presents_exec = 0; s_bth_present_on_worker = 0;
    ring_install_fakes();
    if (threaded) {
        vk_tq_install();
        if (!s_tq.running) { printf("[FAIL] the recorder did not start (set PS3RECOMP_VK_THREADED=1)\n"); exit(2); }
    }
    s_vkeg.fc = 1;
    vk_eg_init();                                                           /* after the recorder, as in the backend */
    if (!s_vkeg.on) { printf("[FAIL] vk_eg_init left Edge GPU skinning off\n"); exit(2); }
    E.cmd[0] = (VkCommandBuffer)(uintptr_t)0x1101; E.cmd[1] = (VkCommandBuffer)(uintptr_t)0x1102;
    E.fence[0] = (VkFence)(uintptr_t)0xF101; E.fence[1] = (VkFence)(uintptr_t)0xF102;
    const u64 rows0 = s_edge_full ? (1u << 21) : (1u << 11);          /* small: the arenas fill up, grow, and are made again */
    if (vk_create_host_buffer(&s_batch.varena, rows0 * 16u, 0) || vk_create_host_buffer(&E.arena[1], rows0 * 16u, 0)) { printf("[FAIL] arenas\n"); exit(2); }
    E.rows_cap = rows0;
    s_fk_threaded = threaded;
}
static void edge_world_stop(int threaded)
{
    if (s_tq.running) vk_tq_sync();
    vk_eg_shutdown();
    vk_destroy_idle_buffer(&s_batch.varena);
    vk_destroy_idle_buffer(&E.arena[s_fif_cur ^ 1u]);
    s_fk_threaded = 0;
    if (threaded) vk_tq_stop();
}
typedef struct {
    u64 calls, logh, gpu_submits, gpu_disp, gpu_rows, gpu_draws, gb[GB_N], lost;
    u64 jobs, groups, dispatches, full, dropped, pre_failed, eg_draws;
    u64 edge, taken, refused, plain, flush, grow, regrow, present, sync, fallback, finishes, pseq, tags;
} edge_res;
static edge_res edge_collect(void)
{
    edge_res r; memset(&r, 0, sizeof r);
    r.calls = s_fk_n; r.logh = fk_total(s_fk, s_fk_n);
    r.gpu_submits = s_gpu_submits; r.gpu_disp = s_gpu_disp; r.gpu_rows = s_gpu_rows; r.gpu_draws = s_gpu_draws;
    for (u32 k = 0; k < GB_N; k++) r.gb[k] = s_gb[k];
    for (u32 t = 0; t < E.tag; t++) if (s_seen[t] != 1u) r.lost++;           /* a draw the GPU never ran, or ran twice */
    r.jobs = s_vkeg.jobs; r.groups = s_vkeg.groups; r.dispatches = s_vkeg.dispatches; r.full = s_vkeg.full; r.dropped = s_vkeg.dropped;
    r.pre_failed = s_vkeg.pre_failed; r.eg_draws = s_vkeg.draws;
    r.edge = E.n_edge; r.taken = E.n_taken; r.refused = E.n_refused; r.plain = E.n_plain; r.flush = E.n_flush; r.grow = E.n_grow;
    r.regrow = E.n_regrow; r.present = E.n_present; r.sync = E.n_sync; r.fallback = E.n_fallback; r.finishes = E.n_present_finish;
    r.pseq = E.pseq; r.tags = E.tag;
    return r;
}
static u64 edge_violations(const edge_res* r)
{
    u64 v = r->lost;
    for (u32 k = 0; k < GB_N; k++) v += r->gb[k];
    return v;
}
static int edge_main(u32 iters, u32 seed)
{
    setenv("PS3RECOMP_EDGE_GPUSKIN", "1", 1); setenv("PS3RECOMP_EDGE_GPUSKIN_RING_MB", "16", 1);
    s_edge_mode = 1;
    { const char* e = getenv("BTH_EDGE_ASYNC"); s_edge_async = !(e && e[0] == '0'); }
    { const char* e = getenv("BTH_EDGE_FULL"); s_edge_full = e && e[0] == '1'; }
    s_edge_rows_max = s_edge_full ? (1u << 21) : (1u << 13);
    const char* ie = getenv("BTH_IDLE_US"); const int idle_us = ie ? atoi(ie) : 0;
    { const char* de = getenv("BTH_DELAY_NS"); s_fk_delay_ns = de ? (u64)atoll(de) : 0u; }
    s_ntags = iters + 64u;
    s_want = (edge_want*)calloc(s_ntags, sizeof *s_want); s_seen = (u32*)calloc(s_ntags, sizeof *s_seen);
    if (!s_want || !s_seen) { printf("[FAIL] out of memory\n"); return 2; }
    int rc = 0;
    /* 1. the reference: the recorder is off, every call goes straight to the fake driver, which runs each submit as it comes */
    edge_world_start(0);
    edge_program(iters, seed, 0);
    edge_world_stop(0);
    const edge_res r0 = edge_collect();
    printf("edge reference: %llu calls, log %016llX, GPU model %llu submits %llu dispatches %llu rows filled %llu draws, violations %llu, "
           "edge draws %llu (taken %llu, refused %llu), plain %llu, jobs %llu groups %llu dispatches %llu, flushes %llu grows %llu regrows %llu presents %llu (sync %llu)\n",
           (unsigned long long)r0.calls, (unsigned long long)r0.logh, (unsigned long long)r0.gpu_submits, (unsigned long long)r0.gpu_disp,
           (unsigned long long)r0.gpu_rows, (unsigned long long)r0.gpu_draws, (unsigned long long)edge_violations(&r0), (unsigned long long)r0.edge,
           (unsigned long long)r0.taken, (unsigned long long)r0.refused, (unsigned long long)r0.plain, (unsigned long long)r0.jobs,
           (unsigned long long)r0.groups, (unsigned long long)r0.dispatches, (unsigned long long)r0.flush, (unsigned long long)r0.grow,
           (unsigned long long)r0.regrow, (unsigned long long)r0.present, (unsigned long long)r0.sync);
    if (edge_violations(&r0) || !r0.jobs || !r0.dispatches || r0.dropped || r0.pre_failed || r0.finishes != r0.pseq || !r0.taken ||
        (s_edge_full ? r0.full == 0 : r0.full != 0)) {
        printf("[FAIL] the reference run itself is not clean (violations %llu, jobs %llu, dispatches %llu, dropped %llu, refused-for-room %llu, presents %llu/%llu)\n",
               (unsigned long long)edge_violations(&r0), (unsigned long long)r0.jobs, (unsigned long long)r0.dispatches, (unsigned long long)r0.dropped,
               (unsigned long long)r0.full, (unsigned long long)r0.finishes, (unsigned long long)r0.pseq);
        rc = 1;
    }
    /* 2. the same program through the recorder, three times (install, run, stop) */
    for (int cycle = 0; cycle < 3; cycle++) {
        edge_world_start(1);
        pthread_t th; int dr = 0;
        if (getenv("BTH_DRAINER") && getenv("BTH_DRAINER")[0] == '1') { __atomic_store_n(&s_drainer_stop, 0, __ATOMIC_RELEASE); dr = pthread_create(&th, NULL, ring_drainer, NULL) == 0; }
        edge_program(iters, seed, idle_us);
        if (dr) { __atomic_store_n(&s_drainer_stop, 1, __ATOMIC_RELEASE); pthread_join(th, NULL); }
        vk_tq_sync();
        const u64 on_worker = s_fk_on_worker, n_cmds = s_tq.n_cmds, n_syncs = s_tq.n_syncs, n_full = s_tq.n_full;
        edge_world_stop(1);
        const edge_res r1 = edge_collect();                                   /* after the shutdown, as the reference's was */
        const u64 viol = edge_violations(&r1);
        const int same = r1.calls == r0.calls && r1.logh == r0.logh && viol == 0 && s_fk_bad == 0 && r1.jobs == r0.jobs && r1.groups == r0.groups &&
                         r1.dispatches == r0.dispatches && r1.full == r0.full && r1.dropped == 0 && r1.pre_failed == 0 && r1.finishes == r1.pseq &&
                         r1.fallback == 0 && r1.gpu_rows == r0.gpu_rows && r1.gpu_draws == r0.gpu_draws && r1.jobs > 0 && r1.dispatches > 0 &&
                         r1.present == r0.present && on_worker > 0;
        printf("edge cycle %d: %llu calls (%llu on the worker), log %016llX vs %016llX direct, GPU model %llu submits %llu dispatches %llu rows %llu draws,"
               " violations %llu (cb state %llu, descriptors %llu, ranges %llu, rows %llu, draws not run once %llu), jobs %llu dispatches %llu refused-for-room %llu,"
               " presents %llu/%llu, records %llu drains %llu ring-full %llu, empty-ring violations %llu -> %s\n", cycle, (unsigned long long)r1.calls,
               (unsigned long long)on_worker, (unsigned long long)r1.logh, (unsigned long long)r0.logh, (unsigned long long)r1.gpu_submits,
               (unsigned long long)r1.gpu_disp, (unsigned long long)r1.gpu_rows, (unsigned long long)r1.gpu_draws, (unsigned long long)viol,
               (unsigned long long)r1.gb[GB_CBSTATE], (unsigned long long)r1.gb[GB_DESC], (unsigned long long)r1.gb[GB_RANGE], (unsigned long long)r1.gb[GB_ROWS],
               (unsigned long long)r1.lost, (unsigned long long)r1.jobs, (unsigned long long)r1.dispatches, (unsigned long long)r1.full,
               (unsigned long long)r1.finishes, (unsigned long long)r1.pseq, (unsigned long long)n_cmds, (unsigned long long)n_syncs, (unsigned long long)n_full,
               (unsigned long long)s_fk_bad, same ? "SAME" : "DIFFERENT");
        if (!same) rc = 1;
    }
    printf("edge program: %u iterations, seed %u, %s present, %s\n", iters, seed, s_edge_async ? "async" : "synchronous", s_edge_full ? "slot-filling" : "normal");
    printf(rc ? "EDGE_FAIL\n" : "EDGE_OK\n");
    return rc;
}


/* ====================================================================================================================
 * --filter: the bind filter's rules, one by one (what is not resent, and what makes it forget)
 * ================================================================================================================== */
enum { FB_PIPE, FB_SREF, FB_CLAMP, FB_TARGETS, FB_VIEWPORT, FB_SCISSOR, FB_BIAS, FB_PS, FB_TEX, FB_VTEX, FB_N };
static u64 s_fb[FB_N];
/* order and content checks: the backend's calls are numbered as they run; a slow bind_pipeline lets the producer get ahead */
static u64 s_fb_seq, s_fb_pipe_seq, s_fb_tag_seq;
static int s_fb_slow;
static u32 s_fb_vsr_first, s_fb_vsr_count, s_fb_vsr_total, s_fb_vsr_tb;
static u64 s_fb_vsr_rows, s_fb_vsr_tail;
static u64 fb_hash(const void* d, size_t n)
{
    u64 h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ ((const u8*)d)[i]) * 1099511628211ull;
    return h;
}
static void fb_spin(long ns)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    do { clock_gettime(CLOCK_MONOTONIC, &b); } while ((b.tv_sec - a.tv_sec) * 1000000000L + (b.tv_nsec - a.tv_nsec) < ns);
}
static void fb_pipe(void* u, u32 p)
{
    (void)u; (void)p; s_fb[FB_PIPE]++;
    if (s_fb_slow) fb_spin(100000);
    s_fb_pipe_seq = __atomic_add_fetch(&s_fb_seq, 1u, __ATOMIC_SEQ_CST);
}
static void fb_tag(void* u, u32 h, u32 l, u32 o) { (void)u; (void)h; (void)l; (void)o; s_fb_tag_seq = __atomic_add_fetch(&s_fb_seq, 1u, __ATOMIC_SEQ_CST); }
static void fb_vsr(void* u, const void* rows, u32 first, u32 count, const void* tail, u32 tb, u32 total)
{
    (void)u;
    s_fb_vsr_first = first; s_fb_vsr_count = count; s_fb_vsr_total = total; s_fb_vsr_tb = tb;
    s_fb_vsr_rows = rows ? fb_hash((const u8*)rows + (size_t)first * 16u, (size_t)count * 16u) : 0;
    s_fb_vsr_tail = tail ? fb_hash(tail, tb) : 0;
}
static void fb_sref(void* u, u32 p) { (void)u; (void)p; s_fb[FB_SREF]++; }
static void fb_clamp(void* u, int p) { (void)u; (void)p; s_fb[FB_CLAMP]++; }
static void fb_targets(void* u, const u32* s, u32 n, u32 d) { (void)u; (void)s; (void)n; (void)d; s_fb[FB_TARGETS]++; }
static void fb_viewport(void* u, float x, float y, float w, float h) { (void)u; (void)x; (void)y; (void)w; (void)h; s_fb[FB_VIEWPORT]++; }
static void fb_scissor(void* u, u32 x, u32 y, u32 w, u32 h) { (void)u; (void)x; (void)y; (void)w; (void)h; s_fb[FB_SCISSOR]++; }
static void fb_bias(void* u, float c, float s2) { (void)u; (void)c; (void)s2; s_fb[FB_BIAS]++; }
static void fb_ps(void* u, const void* d, u32 n) { (void)u; (void)d; (void)n; s_fb[FB_PS]++; }
static void fb_tex(void* u, const u32* t, const rsx_be_sampler_desc* s2, u32 m) { (void)u; (void)t; (void)s2; (void)m; s_fb[FB_TEX]++; }
static void fb_vtex(void* u, const u32* t, const rsx_be_sampler_desc* s2, u32 m) { (void)u; (void)t; (void)s2; (void)m; s_fb[FB_VTEX]++; }
/* the events */
static u32 fb_tex_create(void* u, rsx_be_format f, u32 w, u32 h, u32 mi, u32 fa, u32 re, u32 rf) { (void)u; (void)f; (void)w; (void)h; (void)mi; (void)fa; (void)re; (void)rf; return 1; }
static void fb_tex_upload(void* u, u32 t, u32 fa, u32 mi, u32 w, u32 h, const void* src, u32 rb, u32 rows) { (void)u; (void)t; (void)fa; (void)mi; (void)w; (void)h; (void)src; (void)rb; (void)rows; }
static void fb_release(void* u, u32 h) { (void)u; (void)h; }
static u32 fb_color_create(void* u, rsx_be_format f, u32 w, u32 h, const void* seed, u32 rb) { (void)u; (void)f; (void)w; (void)h; (void)seed; (void)rb; return 2; }
static u32 fb_depth_create(void* u, u32 w, u32 h) { (void)u; (void)w; (void)h; return 3; }
static u32 fb_snap(void* u, u32 s2) { (void)u; (void)s2; return 4; }
static u32 fb_dsnap(void* u, u32 d, u32 w, u32 h) { (void)u; (void)d; (void)w; (void)h; return 5; }
static u32 fb_view(void* u, u32 s2, u32 r, u32 f) { (void)u; (void)s2; (void)r; (void)f; return 6; }
static u32 fb_pipe_create(void* u, const char* vs, const char* ps, const rsx_be_render_state* rs, const rsx_vertex_layout_plan* l, u32 st, rsx_be_format f, u32 c)
{ (void)u; (void)vs; (void)ps; (void)rs; (void)l; (void)st; (void)f; (void)c; return 7; }
static void fb_present(void* u, u32 s2) { (void)u; (void)s2; }
static void fb_readback(void* u, u32 s2, u32 x, u32 y, u32 w, u32 h, void* o, u32 p) { (void)u; (void)s2; (void)x; (void)y; (void)w; (void)h; (void)o; (void)p; }
static void fb_clear_c(void* u, u32 s2, const float c[4]) { (void)u; (void)s2; (void)c; }
static void fb_clear_z(void* u, u32 d, u32 fl, float z, u8 st) { (void)u; (void)d; (void)fl; (void)z; (void)st; }
static void fb_submit(void* u, u32 r) { (void)u; (void)r; }

static const rsx_draw_backend* s_fb_be;
static void fb_send(int k)
{
    static const u32 tg[2] = { 11, 12 }, tx[RSX_BE_MAX_TEXTURES] = { 21, 22 };
    static rsx_be_sampler_desc sd[RSX_BE_MAX_TEXTURES];
    static const u32 vt[RSX_BE_MAX_VERTEX_TEXTURES] = { 31 };
    static rsx_be_sampler_desc vsd[RSX_BE_MAX_VERTEX_TEXTURES];
    static const u8 psc[32] = { 1, 2, 3 };
    switch (k) {
    case FB_PIPE: s_fb_be->bind_pipeline(NULL, 5); break;
    case FB_SREF: s_fb_be->set_stencil_ref(NULL, 7); break;
    case FB_CLAMP: s_fb_be->set_depth_clamp(NULL, 1); break;
    case FB_TARGETS: s_fb_be->bind_targets(NULL, tg, 2, 9); break;
    case FB_VIEWPORT: s_fb_be->set_viewport(NULL, 0.f, 0.f, 1280.f, 720.f); break;
    case FB_SCISSOR: s_fb_be->set_scissor(NULL, 0, 0, 1280, 720); break;
    case FB_BIAS: s_fb_be->set_depth_bias(NULL, 1.f, 2.f); break;
    case FB_PS: s_fb_be->bind_ps_constants(NULL, psc, sizeof psc); break;
    case FB_TEX: s_fb_be->bind_textures(NULL, tx, sd, 3); break;
    case FB_VTEX: s_fb_be->bind_vertex_textures(NULL, vt, vsd, 1); break;
    }
}
typedef struct { const char* name; int forgets; void (*fire)(void); } fb_event;
static void ev_clear_c(void) { const float c[4] = { 0, 0, 0, 1 }; s_fb_be->clear_color(NULL, 1, c); }
static void ev_clear_z(void) { s_fb_be->clear_depth_stencil(NULL, 1, 3, 1.f, 0); }
static void ev_submit(void) { s_fb_be->submit_and_wait(NULL, 0); }
static void ev_tex_create(void) { (void)s_fb_be->texture_create(NULL, (rsx_be_format)0, 4, 4, 1, 1, 0, 0); }
static void ev_tex_upload(void) { s_fb_be->texture_upload(NULL, 1, 0, 0, 4, 4, NULL, 0, 0); }
static void ev_color_create(void) { (void)s_fb_be->color_target_create(NULL, (rsx_be_format)0, 4, 4, NULL, 0); }
static void ev_depth_create(void) { (void)s_fb_be->depth_target_create(NULL, 4, 4); }
static void ev_snap(void) { (void)s_fb_be->color_snapshot(NULL, 1); }
static void ev_dsnap(void) { (void)s_fb_be->depth_snapshot(NULL, 1, 4, 4); }
static void ev_dsnap8(void) { (void)s_fb_be->depth_snapshot_rgba8(NULL, 1, 4, 4); }
static void ev_pipe_create(void) { rsx_be_render_state rs; rsx_vertex_layout_plan lp; memset(&rs, 0, sizeof rs); memset(&lp, 0, sizeof lp); (void)s_fb_be->pipeline_create(NULL, "", "", &rs, &lp, 16, (rsx_be_format)0, 1); }
static void ev_present(void) { s_fb_be->present(NULL, 1); }
static void ev_readback(void) { u8 o[16]; s_fb_be->readback(NULL, 1, 0, 0, 1, 1, o, 4); }
static void ev_view(void) { static u32 n = 100; (void)s_fb_be->surface_view(NULL, ++n, 0, 0); }   /* a miss of the memo */
static void ev_pipe_release(void) { s_fb_be->pipeline_release(NULL, 5); }
static void ev_tex_release(void) { s_fb_be->texture_release(NULL, 1); }
static void ev_color_release(void) { s_fb_be->color_target_release(NULL, 2); }
static void ev_depth_release(void) { s_fb_be->depth_target_release(NULL, 3); }
static void ev_vbuf_release(void) { s_fb_be->vbuf_release(NULL, 8); }

static int filter_main(void)
{
    setenv("PS3RECOMP_VK_THREADED", "1", 1); setenv("PS3RECOMP_VK_BT", "1", 1);
    const int dedup = !(getenv("PS3RECOMP_VK_BT_DEDUP") && getenv("PS3RECOMP_VK_BT_DEDUP")[0] == '0');
    rsx_draw_backend real;
    memset(&real, 0, sizeof real);
    real.bind_pipeline = fb_pipe; real.set_stencil_ref = fb_sref; real.set_depth_clamp = fb_clamp; real.bind_targets = fb_targets;
    real.set_viewport = fb_viewport; real.set_scissor = fb_scissor; real.set_depth_bias = fb_bias; real.bind_ps_constants = fb_ps;
    real.bind_textures = fb_tex; real.bind_vertex_textures = fb_vtex;
    real.texture_create = fb_tex_create; real.texture_upload = fb_tex_upload; real.texture_release = fb_release;
    real.color_target_create = fb_color_create; real.color_target_release = fb_release; real.depth_target_create = fb_depth_create;
    real.depth_target_release = fb_release; real.color_snapshot = fb_snap; real.depth_snapshot = fb_dsnap; real.depth_snapshot_rgba8 = fb_dsnap;
    real.surface_view = fb_view; real.pipeline_create = fb_pipe_create; real.pipeline_release = fb_release; real.present = fb_present;
    real.readback = fb_readback; real.clear_color = fb_clear_c; real.clear_depth_stencil = fb_clear_z; real.submit_and_wait = fb_submit;
    real.vbuf_release = fb_release; real.tag_depth_offset = fb_tag; real.bind_vs_constants_range = fb_vsr;
    vk_tq_install();
    if (!s_tq.running) { printf("[FAIL] the recorder did not start\n"); return 2; }
    s_fb_be = vk_bt_install(&real);
    if (!s_fb_be) { printf("[FAIL] the thunks are not installed\n"); return 2; }
    static const char* const kname[FB_N] = { "bind_pipeline", "set_stencil_ref", "set_depth_clamp", "bind_targets", "set_viewport", "set_scissor",
                                             "set_depth_bias", "bind_ps_constants", "bind_textures", "bind_vertex_textures" };
    static const fb_event ev[] = {
        { "clear_color", 1, ev_clear_c }, { "clear_depth_stencil", 1, ev_clear_z }, { "submit_and_wait", 1, ev_submit },
        { "texture_create", 1, ev_tex_create }, { "texture_upload", 1, ev_tex_upload }, { "color_target_create", 1, ev_color_create },
        { "depth_target_create", 1, ev_depth_create }, { "color_snapshot", 1, ev_snap }, { "depth_snapshot", 1, ev_dsnap },
        { "depth_snapshot_rgba8", 1, ev_dsnap8 }, { "pipeline_create", 1, ev_pipe_create }, { "present", 1, ev_present },
        { "readback", 1, ev_readback }, { "surface_view (memo miss)", 1, ev_view }, { "pipeline_release", 1, ev_pipe_release },
        { "texture_release", 0, ev_tex_release }, { "color_target_release", 0, ev_color_release },
        { "depth_target_release", 0, ev_depth_release }, { "vbuf_release", 0, ev_vbuf_release },
    };
    int bad = 0, checks = 0;
    for (int k = 0; k < FB_N; k++) {
        /* the same call twice: sent once (dedup on) or twice (PS3RECOMP_VK_BT_DEDUP=0) */
        g_rsx_drain_end_hook();
        memset(s_fb, 0, sizeof s_fb);
        fb_send(k); fb_send(k); vk_tq_sync();
        checks++;
        if (s_fb[k] != (dedup ? 1u : 2u)) { bad++; printf("[FAIL] %s twice: run %llu times (want %u)\n", kname[k], (unsigned long long)s_fb[k], dedup ? 1u : 2u); }
        for (size_t e = 0; e < sizeof ev / sizeof ev[0]; e++) {
            g_rsx_drain_end_hook();
            memset(s_fb, 0, sizeof s_fb);
            fb_send(k); ev[e].fire(); fb_send(k); vk_tq_sync();
            const u64 want = (dedup && !ev[e].forgets) ? 1u : 2u;
            checks++;
            if (s_fb[k] != want) { bad++; printf("[FAIL] %s, %s, %s: run %llu times (want %llu)\n", kname[k], ev[e].name, ev[e].forgets ? "must be sent again" : "must stay filtered", (unsigned long long)s_fb[k], (unsigned long long)want); }
        }
        /* the drain-end hook forgets too */
        g_rsx_drain_end_hook();
        memset(s_fb, 0, sizeof s_fb);
        fb_send(k); g_rsx_drain_end_hook(); fb_send(k); vk_tq_sync();
        checks++;
        if (s_fb[k] != 2u) { bad++; printf("[FAIL] %s across the drain-end hook: run %llu times (want 2)\n", kname[k], (unsigned long long)s_fb[k]); }
        /* a different value is always sent */
        memset(s_fb, 0, sizeof s_fb);
        g_rsx_drain_end_hook();
        fb_send(k);
        if (k == FB_PIPE) s_fb_be->bind_pipeline(NULL, 6);
        else if (k == FB_SREF) s_fb_be->set_stencil_ref(NULL, 8);
        else if (k == FB_CLAMP) s_fb_be->set_depth_clamp(NULL, 0);
        else if (k == FB_VIEWPORT) s_fb_be->set_viewport(NULL, 1.f, 0.f, 1280.f, 720.f);
        else if (k == FB_SCISSOR) s_fb_be->set_scissor(NULL, 1, 0, 1280, 720);
        else if (k == FB_BIAS) s_fb_be->set_depth_bias(NULL, 1.f, 3.f);
        else if (k == FB_TARGETS) { static const u32 tg2[2] = { 11, 13 }; s_fb_be->bind_targets(NULL, tg2, 2, 9); }
        else if (k == FB_PS) { static const u8 p2[32] = { 1, 2, 4 }; s_fb_be->bind_ps_constants(NULL, p2, sizeof p2); }
        else if (k == FB_TEX) { static const u32 t2[RSX_BE_MAX_TEXTURES] = { 21, 23 }; static rsx_be_sampler_desc sd2[RSX_BE_MAX_TEXTURES]; s_fb_be->bind_textures(NULL, t2, sd2, 3); }
        else { static const u32 v2[RSX_BE_MAX_VERTEX_TEXTURES] = { 32 }; static rsx_be_sampler_desc vsd2[RSX_BE_MAX_VERTEX_TEXTURES]; s_fb_be->bind_vertex_textures(NULL, v2, vsd2, 1); }
        vk_tq_sync();
        checks++;
        if (s_fb[k] != 2u) { bad++; printf("[FAIL] %s with another value: run %llu times (want 2)\n", kname[k], (unsigned long long)s_fb[k]); }
    }
    /* tag_depth_offset keeps ring order: it runs after the binds queued before it, though the producer is ahead */
    for (int n = 0; n < 12; n++) {
        g_rsx_drain_end_hook();
        s_fb_slow = 1;
        for (u32 i = 0; i < 4; i++) s_fb_be->bind_pipeline(NULL, 1000u + (u32)n * 8u + i);
        s_fb_be->tag_depth_offset(NULL, 1, 2, 3);
        vk_tq_sync();
        s_fb_slow = 0;
        checks++;
        if (!(s_fb_tag_seq > s_fb_pipe_seq)) { bad++; printf("[FAIL] tag_depth_offset ran at %llu, before the last queued bind (%llu)\n", (unsigned long long)s_fb_tag_seq, (unsigned long long)s_fb_pipe_seq); }
    }
    /* the rows and the tail a range bind carries reach the backend as given (the backend reads them at the draw) */
    {
        static u8 rows[256 * 16], tail[64];
        for (size_t i = 0; i < sizeof rows; i++) rows[i] = (u8)(i * 7u + 3u);
        for (size_t i = 0; i < sizeof tail; i++) tail[i] = (u8)(0xA0u + i);
        for (u32 n = 0; n < 8; n++) {
            const u32 first = 4u + n, count = 5u + 3u * n, tb = 16u + n, total = 300u + n;
            s_fb_vsr_rows = s_fb_vsr_tail = 0;
            s_fb_be->bind_vs_constants_range(NULL, rows, first, count, tail, tb, total);
            vk_tq_sync();
            checks++;
            if (s_fb_vsr_first != first || s_fb_vsr_count != count || s_fb_vsr_total != total || s_fb_vsr_tb != tb ||
                s_fb_vsr_rows != fb_hash(rows + (size_t)first * 16u, (size_t)count * 16u) || s_fb_vsr_tail != fb_hash(tail, tb)) {
                bad++; printf("[FAIL] bind_vs_constants_range %u+%u: the backend saw other rows or another tail\n", first, count);
            }
        }
    }
    vk_tq_stop();
    printf("filter checks: %d, failed %d, dedup %s -> %s\n", checks, bad, dedup ? "on" : "off", bad ? "FILTER_FAIL" : "FILTER_OK");
    return bad ? 1 : 0;
}

static void bth_alarm(int sig) { (void)sig; static const char m[] = "[FAIL] timeout: the recorder hung\n"; (void)!write(1, m, sizeof m - 1); _exit(3); }

int main(int argc, char** argv)
{
    signal(SIGALRM, bth_alarm);
    { const char* t = getenv("BTH_ALARM_S"); alarm(t ? (unsigned)atoi(t) : 600u); }   /* a hung recorder ends the run */
    if (argc > 1 && !strcmp(argv[1], "--filter")) return filter_main();
    if (argc > 1 && !strcmp(argv[1], "--ring")) {
        const u32 iters = argc > 2 ? (u32)strtoul(argv[2], NULL, 0) : 20000u;
        const u32 seed = argc > 3 ? (u32)strtoul(argv[3], NULL, 0) : 1u;
        return ring_main(iters, seed);
    }
    if (argc > 1 && !strcmp(argv[1], "--edge")) {
        const u32 iters = argc > 2 ? (u32)strtoul(argv[2], NULL, 0) : 20000u;
        const u32 seed = argc > 3 ? (u32)strtoul(argv[3], NULL, 0) : 1u;
        return edge_main(iters, seed);
    }
    if (argc > 2) s_bth_rng = (u32)strtoul(argv[2], NULL, 0) * 2654435761u | 1u;
    const int rc = delta_main(argc, argv);
    if (s_bt_on || s_side_len) {
        char path[1024];
        snprintf(path, sizeof path, "%s.side", argv[1]);
        FILE* f = fopen(path, "wb");
        if (f) { fwrite(s_side, 1, s_side_len, f); fclose(f); }
    }
#ifdef __SWITCH__
    const unsigned long long sparse = s_sparse_binds;
#else
    const unsigned long long sparse = 0;
#endif
    fprintf(stderr, "[bth] layer %s, %llu drain-end hooks, %llu records queued, %llu binds not resent, surface views %llu memo / %llu asked,"
            " %llu shadow flushes, %llu present records, %llu sparse binds, %llu depth tags\n", s_bt_on ? "on" : "off", (unsigned long long)s_bth_hooks,
            (unsigned long long)s_tq.n_cmds, (unsigned long long)s_bt_dedup_n, (unsigned long long)s_bt_sv_hit,
            (unsigned long long)s_bt_sv_miss, (unsigned long long)s_bth_flushes, (unsigned long long)s_bth_presents_exec,
            sparse, (unsigned long long)s_bth_tags);
    return rc;
}
