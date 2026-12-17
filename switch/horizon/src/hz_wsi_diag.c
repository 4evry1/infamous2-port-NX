/* fps3 lsfg: window-system diagnostics, and an optional retry of failed libnx window calls. See hz_wsi_diag.h.
 *
 * Why this exists (round 2 of the lsfg task, 2026-12-09). The Vulkan driver of the build is the prebuilt libvulkan.a of the
 * build image (mesa-switch d4a00ea0, src/vulkan/wsi/wsi_common_switch.c). Whenever one of the libnx calls nwindowQueueBuffer,
 * nwindowConfigureBuffer, nwindowCancelBuffer, nwindowReleaseBuffers, or bqRequestBuffer + bqCancelBuffer fails, it "poisons" the
 * NWindow for the rest of the process and returns VK_ERROR_SURFACE_LOST_KHR from then on (acquire, present, vkCreateSwapchainKHR). A
 * failed bqDequeueBuffer (anything but WouldBlock) comes back as VK_ERROR_OUT_OF_DATE_KHR, which makes the renderer re-create the
 * swapchain, which calls the Release/Configure pair again. The driver drops the libnx Result, so the only place where it can be seen is
 * the libnx call itself: link.sh / build.py wrap those calls (-Wl,--wrap=<name>) and these wrappers log the first failures.
 *
 * Retry (PS3RECOMP_WSI_RETRY=<1..6>, default off): a failed call is repeated up to that many times, 1, 2, 4, ... ms apart, before the
 * driver sees it. This only helps if the failure is transient (a binder hiccup); the log line of every attempt says which Result it was.
 *
 * Everything here runs only on a failure (or once per WSI call for the thread-local reset), so the cost on the present path is a
 * function call and one counter read per libnx call. No EL0 system register other than the one armGetSystemTick reads is used. */
#include "hz_wsi_diag.h"
#include <switch.h>
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

extern void hz_hb_event(const char *line) __attribute__((weak));
extern uint64_t hz_output_frame_count(void);

static __thread const char *s_native_call;
static __thread uint32_t s_native_result;
static __thread int s_session_closed;
static const char *s_phase = "idle";
static int s_focus_state;
static int s_surface_lost;
static __thread int s_ctx_slot = -1;                 /* the slot and fence of the nwindowQueueBuffer in progress on this thread, for the log line */
static __thread const NvMultiFence *s_ctx_fence;
static uint64_t s_ok_tick[2];   /* [0] last nwindowQueueBuffer success, [1] last bqDequeueBuffer success (any thread) */

/* The toggles are read once, by the first hz_wsi_begin(): the Vulkan backend calls it, long after env.txt is applied. The libnx wrappers also run
 * much earlier (the text console at boot configures and queues its own buffers before env.txt is read), and getenv would return nothing
 * then and latch "off" for good (found in the first Eglantine smoke run), so until that first call every toggle reads as off. */
static unsigned s_retry;          /* PS3RECOMP_WSI_RETRY, 0..6 */
static unsigned s_fault_first;    /* PS3RECOMP_WSI_FAULT_QUEUE=<first>:<count> (test hook) */
static unsigned s_fault_count;
static unsigned s_fault_calls;
static int s_init_state;          /* 0 = not read, 1 = being read, 2 = read */

static void read_toggles(void)
{
    int expected = 0;
    if (!__atomic_compare_exchange_n(&s_init_state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    {
        const char *e = getenv("PS3RECOMP_WSI_RETRY");
        const long n = (e && *e) ? atol(e) : 0;
        const unsigned c = n < 0 ? 0u : n > 6 ? 6u : (unsigned)n;
        if (c) {
            fprintf(stderr, "[wsi] PS3RECOMP_WSI_RETRY=%u: a failed libnx window call (queue, cancel, configure, release, dequeue, request) is "
                            "repeated up to %u times, 1/2/4 ms.. apart, before the driver sees it\n", c, c);
            fflush(stderr);
        }
        __atomic_store_n(&s_retry, c, __ATOMIC_RELAXED);
    }
    {
        const char *e = getenv("PS3RECOMP_WSI_FAULT_QUEUE");
        unsigned a = 0, b = 0;
        if (e && sscanf(e, "%u:%u", &a, &b) == 2 && a > 0 && b > 0) {
            fprintf(stderr, "[wsi] TEST HOOK: nwindowQueueBuffer attempts %u..%u fail (PS3RECOMP_WSI_FAULT_QUEUE)\n", a, a + b - 1u);
            fflush(stderr);
            __atomic_store_n(&s_fault_count, b, __ATOMIC_RELAXED);
            __atomic_store_n(&s_fault_first, a, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&s_init_state, 2, __ATOMIC_RELEASE);
}

static unsigned retry_max(void)
{
    return __atomic_load_n(&s_retry, __ATOMIC_RELAXED);
}

static void retry_sleep(unsigned attempt)
{
    svcSleepThread((int64_t)1000000ll << (attempt < 6 ? attempt : 6));
}

static int session_closed(Result rc)
{
    return (R_MODULE(rc) == 1 && R_DESCRIPTION(rc) == 123) ||
           R_VALUE(rc) == MAKERESULT(Module_LibnxBinder, LibnxBinderError_DeadObject);
}

void hz_wsi_phase(const char *phase)
{
    __atomic_store_n(&s_phase, phase, __ATOMIC_RELAXED);
}

const char *hz_wsi_current_phase(void)
{
    return __atomic_load_n(&s_phase, __ATOMIC_RELAXED);
}

int hz_wsi_session_closed(void)
{
    return s_session_closed;
}

int hz_wsi_focus_state(void)
{
    return __atomic_load_n(&s_focus_state, __ATOMIC_RELAXED);
}

void hz_wsi_focus_poll(void)
{
    const int focus = appletGetFocusState();
    if (focus == hz_wsi_focus_state()) return;
    __atomic_store_n(&s_focus_state, focus, __ATOMIC_RELAXED);
    fprintf(stderr, "[wsi-focus] state=%d tick=%llu\n", focus, (unsigned long long)armGetSystemTick());
}

int hz_wsi_window_hidden(void)
{
    const int focus = hz_wsi_focus_state();
    return focus == AppletFocusState_OutOfFocus || focus == AppletFocusState_Background;
}

int hz_wsi_surface_lost(void)
{
    return __atomic_load_n(&s_surface_lost, __ATOMIC_RELAXED);
}

void hz_wsi_mark_surface_lost(void)
{
    __atomic_store_n(&s_surface_lost, 1, __ATOMIC_RELAXED);
}

void hz_wsi_reset_surface(void)
{
    __atomic_store_n(&s_surface_lost, 0, __ATOMIC_RELAXED);
}

int hz_wsi_auto_profile_allowed(void)
{
    return !hz_wsi_surface_lost() && !hz_wsi_window_hidden();
}

void hz_wsi_begin(void)
{
    if (__atomic_load_n(&s_init_state, __ATOMIC_ACQUIRE) != 2) read_toggles();
    s_native_call = NULL;
    s_native_result = 0;
    s_session_closed = 0;
}

void hz_wsi_native_error(const char *call, uint32_t result)
{
    if (result && !s_native_call) { s_native_call = call; s_native_result = result; }
    if (result && session_closed(result)) s_session_closed = 1;
}

static const char *module_name(unsigned m)
{
    switch (m) {
    case 1: return "kernel";
    case 345: return "libnx";
    case 346: return "homebrew-abi";
    case 347: return "homebrew-loader";
    case 348: return "libnx-nvidia";
    case 349: return "libnx-binder";
    default: return "module";
    }
}

static const char *desc_name(unsigned m, unsigned d)
{
    static const char *const binder[] = {"0", "Unknown", "NoMemory", "InvalidOperation", "BadValue", "BadType", "NameNotFound",
        "PermissionDenied", "NoInit", "AlreadyExists", "DeadObject", "FailedTransaction", "BadIndex", "NotEnoughData", "WouldBlock",
        "TimedOut", "UnknownTransaction", "FdsNotAllowed"};
    if (m == 349 && d < sizeof binder / sizeof *binder) return binder[d];
    if (m == 1) {
        switch (d) {
        case 7: return "OutOfSessions";
        case 117: return "TimedOut";
        case 118: return "Cancelled";
        case 123: return "SessionClosed";
        default: break;
        }
    }
    return "?";
}

static void result_text(char *dst, size_t n, uint32_t rc)
{
    const unsigned m = R_MODULE(rc), d = R_DESCRIPTION(rc);
    snprintf(dst, n, "0x%08x module=%u(%s) desc=%u(%s)", rc, m, module_name(m), d, desc_name(m, d));
}

static void nw_state(char *dst, size_t n)
{
    NWindow *nw = nwindowGetDefault();
    if (!nw) { snprintf(dst, n, "nw[none]"); return; }
    /* read without the NWindow mutex on purpose: a diagnostic must not wait for the thread that is stuck inside the call */
    snprintf(dst, n, "nw[cur=%d cfg=0x%llx req=0x%llx conn=%d behind=%d %ux%u si=%u]", (int)nw->cur_slot,
             (unsigned long long)nw->slots_configured, (unsigned long long)nw->slots_requested, (int)nw->is_connected,
             (int)nw->consumer_running_behind, (unsigned)nw->width, (unsigned)nw->height, (unsigned)nw->swap_interval);
}

static void emit(const char *line)
{
    /* hb.log first (write + fsync under the recorder's lock): even a following _Exit leaves the line behind. */
    if (hz_hb_event) hz_hb_event(line);
    fputs(line, stderr);
    fflush(stderr);
}

static unsigned long long since_ok_ms(int which)
{
    const uint64_t t = __atomic_load_n(&s_ok_tick[which], __ATOMIC_RELAXED);
    return t ? (unsigned long long)(armTicksToNs(armGetSystemTick() - t) / 1000000ull) : 0ull;
}

static unsigned long long uptime_ms(void)
{
    return (unsigned long long)(armTicksToNs(armGetSystemTick()) / 1000000ull);
}

void hz_wsi_report(const char *call, int32_t result, const char *action)
{
    static uint32_t n_always, n_soft;
    const int soft = result == 1 /* VK_NOT_READY */ || result == 2 /* VK_TIMEOUT */;
    const int fatal = strncmp(action, "fatal", 5) == 0;
    const int always = result < 0 || fatal || strstr(action, "recreate") || strstr(action, "drop");
    if (!soft && !always) { hz_wsi_begin(); return; }
    {
        uint32_t k;
        if (fatal) k = 1;
        else if (always) { k = __atomic_add_fetch(&n_always, 1u, __ATOMIC_RELAXED); if (k > 256u && (k & (k - 1u))) { hz_wsi_begin(); return; } }
        else { k = __atomic_add_fetch(&n_soft, 1u, __ATOMIC_RELAXED); if (k > 16u && (k & (k - 1u))) { hz_wsi_begin(); return; } }
    }
    {
        char line[640], native[160], nw[160];
        const unsigned long long ms = uptime_ms();
        if (s_native_call) {
            char rc[96];
            result_text(rc, sizeof rc, s_native_result);
            snprintf(native, sizeof native, "%s:%s", s_native_call, rc);
        } else {
            snprintf(native, sizeof native, "none-seen-on-this-thread");
        }
        nw[0] = 0;
        if (result < 0 || s_native_call) nw_state(nw, sizeof nw);
        /* the process heap in use: a swapchain re-create rebuilds the whole LSFG connection, and the emulator showed the heap running out after a few */
        const size_t heap_mb = (size_t)mallinfo().uordblks >> 20;
        snprintf(line, sizeof line, "[wsi] up=%llu.%03llus tick=%llu thread=0x%x pres=%llu call=%s VkResult=%d libnx=%s action=%s heap_used=%zuM focus=%d %s\n",
                 ms / 1000ull, ms % 1000ull, (unsigned long long)armGetSystemTick(), (unsigned)threadGetCurHandle(),
                 (unsigned long long)hz_output_frame_count(), call, (int)result, native, action, heap_mb, hz_wsi_focus_state(), nw);
        emit(line);
    }
    hz_wsi_begin();
}

/* A libnx window call failed (attempt = 0 for the first try). Records it for the Vulkan-level report of this thread and logs it. */
static void libnx_failed(const char *call, Result rc, unsigned attempt, unsigned max)
{
    static uint32_t n;
    uint32_t k;
    hz_wsi_native_error(call, rc);
    k = __atomic_add_fetch(&n, 1u, __ATOMIC_RELAXED);
    if (k > 64u && (k & (k - 1u))) return;
    {
        char line[768], rcs[128], nw[160], fence[96];
        const unsigned long long ms = uptime_ms();
        result_text(rcs, sizeof rcs, rc);
        nw_state(nw, sizeof nw);
        fence[0] = 0;
        if (s_ctx_fence) {
            const NvMultiFence *f = s_ctx_fence;
            snprintf(fence, sizeof fence, " slot=%d fence[n=%u %d:%u %d:%u]", s_ctx_slot, (unsigned)f->num_fences,
                     (int)f->fences[0].id, (unsigned)f->fences[0].value, (int)f->fences[1].id, (unsigned)f->fences[1].value);
        }
        snprintf(line, sizeof line, "[wsi-libnx] up=%llu.%03llus tick=%llu thread=0x%x pres=%llu call=%s rc=%s attempt=%u/%u "
                 "since_queue_ok=%llums since_dequeue_ok=%llums %s%s\n", ms / 1000ull, ms % 1000ull, (unsigned long long)armGetSystemTick(),
                 (unsigned)threadGetCurHandle(), (unsigned long long)hz_output_frame_count(), call, rcs, attempt + 1u, max + 1u,
                 since_ok_ms(0), since_ok_ms(1), nw, fence);
        emit(line);
    }
}

/* A repeated call succeeded (only with PS3RECOMP_WSI_RETRY): the driver never saw the failure. */
static void libnx_recovered(const char *call, unsigned attempt)
{
    static uint32_t n;
    const uint32_t k = __atomic_add_fetch(&n, 1u, __ATOMIC_RELAXED);
    char line[192];
    const unsigned long long ms = uptime_ms();
    if (k > 64u && (k & (k - 1u))) return;
    snprintf(line, sizeof line, "[wsi-libnx] up=%llu.%03llus tick=%llu thread=0x%x pres=%llu call=%s recovered after %u failed attempt(s)\n",
             ms / 1000ull, ms % 1000ull, (unsigned long long)armGetSystemTick(), (unsigned)threadGetCurHandle(),
             (unsigned long long)hz_output_frame_count(), call, attempt);
    emit(line);
}

static int pass_none(Result rc) { (void)rc; return 0; }
static int pass_would_block(Result rc) { return R_VALUE(rc) == MAKERESULT(Module_LibnxBinder, LibnxBinderError_WouldBlock); }

/* Test hook, off by default: PS3RECOMP_WSI_FAULT_QUEUE=<first>:<count> makes the <first>-th nwindowQueueBuffer attempt (1-based, retries count)
 * and the next <count>-1 attempts fail with a made-up binder Result (FailedTransaction) without calling libnx, so the slot stays dequeued and
 * a retry can succeed. It lets an emulator run show the whole failure chain (libnx line, driver poison, SURFACE_LOST, re-create) and the retry. */
static int fault_queue(void)
{
    const unsigned first = __atomic_load_n(&s_fault_first, __ATOMIC_RELAXED);
    if (!first) return 0;
    {
        const unsigned c = __atomic_add_fetch(&s_fault_calls, 1u, __ATOMIC_RELAXED);
        return c >= first && c - first < __atomic_load_n(&s_fault_count, __ATOMIC_RELAXED);
    }
}

/* nwindowQueueBuffer, called from the wrap in hz_entry.c (which counts the pictures). */
Result __real_nwindowQueueBuffer(NWindow *nw, s32 slot, const NvMultiFence *fence);
Result hz_wsi_queue_buffer(NWindow *nw, s32 slot, const NvMultiFence *fence)
{
    unsigned attempt = 0;
    const unsigned max = retry_max();
    s_ctx_slot = slot;
    s_ctx_fence = fence;
    for (;;) {
        const Result rc = fault_queue() ? MAKERESULT(Module_LibnxBinder, LibnxBinderError_FailedTransaction)
                                        : __real_nwindowQueueBuffer(nw, slot, fence);
        if (R_SUCCEEDED(rc)) {
            __atomic_store_n(&s_ok_tick[0], armGetSystemTick(), __ATOMIC_RELAXED);
            s_ctx_fence = NULL;
            if (attempt) libnx_recovered("nwindowQueueBuffer", attempt);
            return rc;
        }
        const int stop = session_closed(rc);
        libnx_failed("nwindowQueueBuffer", rc, attempt, stop ? attempt : max);
        if (stop || attempt >= max) { s_ctx_fence = NULL; return rc; }
        retry_sleep(attempt++);
    }
}

/* RETRYOK = 0: only log (the call sits inside another wrapped call: nwindowCancelBuffer calls bqCancelBuffer, which retries itself). */
#define WSI_WRAP(NAME, PARAMS, ARGS, OKSLOT, PASS, RETRYOK)                           \
    Result __real_##NAME PARAMS;                                                      \
    Result __wrap_##NAME PARAMS                                                       \
    {                                                                                 \
        unsigned attempt = 0;                                                         \
        const unsigned max = (RETRYOK) ? retry_max() : 0u;                            \
        for (;;) {                                                                    \
            const Result rc = __real_##NAME ARGS;                                     \
            if (R_SUCCEEDED(rc)) {                                                    \
                if ((OKSLOT) >= 0) __atomic_store_n(&s_ok_tick[(OKSLOT) < 0 ? 0 : (OKSLOT)], armGetSystemTick(), __ATOMIC_RELAXED); \
                if (attempt) libnx_recovered(#NAME, attempt);                         \
                return rc;                                                            \
            }                                                                         \
            if (PASS(rc)) return rc;                                                  \
            const int stop = session_closed(rc);                                     \
            libnx_failed(#NAME, rc, attempt, stop ? attempt : max);                   \
            if (stop || attempt >= max) return rc;                                    \
            retry_sleep(attempt++);                                                   \
        }                                                                             \
    }

WSI_WRAP(nwindowConfigureBuffer, (NWindow *nw, s32 slot, NvGraphicBuffer *buf), (nw, slot, buf), -1, pass_none, 1)
WSI_WRAP(nwindowCancelBuffer, (NWindow *nw, s32 slot, const NvMultiFence *fence), (nw, slot, fence), -1, pass_none, 0)
WSI_WRAP(nwindowReleaseBuffers, (NWindow *nw), (nw), -1, pass_none, 1)
WSI_WRAP(nwindowSetDimensions, (NWindow *nw, u32 width, u32 height), (nw, width, height), -1, pass_none, 1)
WSI_WRAP(nwindowSetSwapInterval, (NWindow *nw, u32 swap_interval), (nw, swap_interval), -1, pass_none, 1)
WSI_WRAP(bqRequestBuffer, (Binder *b, s32 bufferIdx, BqGraphicBuffer *buf), (b, bufferIdx, buf), -1, pass_none, 1)
WSI_WRAP(bqCancelBuffer, (Binder *b, s32 buf, const NvMultiFence *fence), (b, buf, fence), -1, pass_none, 1)
WSI_WRAP(bqDequeueBuffer, (Binder *b, bool async, u32 width, u32 height, s32 format, u32 usage, s32 *buf, NvMultiFence *fence),
         (b, async, width, height, format, usage, buf, fence), 1, pass_would_block, 1)
