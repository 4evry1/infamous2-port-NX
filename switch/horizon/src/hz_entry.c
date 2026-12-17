/* Horizon layer: the Switch entry of the inFAMOUS 2 port (linked with --wrap=main).
 *
 * The port's own main() expects a desktop: an EBOOT path on the command line, its settings in
 * environment variables, a terminal for its output and a main thread with a deep stack. Here:
 *   - the folder is fixed: sdmc:/switch/infamous2-port (EBOOT.elf, game/, logs/, env.txt);
 *   - the environment play.sh would set is set here, then env.txt (KEY=VALUE lines) overrides it;
 *   - stdout and stderr go to logs/stdout.log and logs/stderr.log on the card;
 *   - the screen shows a status console the whole time (never a silent black screen): elapsed
 *     time, a spinner, log sizes, guest memory, and the result or the fault when the run ends;
 *   - the game's main() runs on its own thread with a large stack; this thread keeps the screen.
 * Nothing here draws the game: the Vulkan surface is a later step. */
#include <hz_layer.h>
#include <hz_input_probe.h>
#include <hz_mission.h>
#include <hz_pose_trace.h>
#include "hz_pose_pad.h"
#include <hz_bertrand.h>
#include <hz_anim_detail.h>
#include <hz_jump_trace.h>
#include <hz_menu_trace.h>
#include <hz_target.h>
#include "hz_log_batch.h"
#include "hz_wsi_diag.h"
#include "../../../engine/include/ps3emu/rsx_ref_wake.h"
#include "../../../engine/include/ps3emu/hz_light_wake.h"
#include <switch.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define HZ_APP "sdmc:/switch/infamous2-port"
#include <hz_build.h>
#include <hz_fps_hud.h>
#ifdef HZ_RENDERER_PGO
int hz_renderer_pgo_checkpoint(const char *path);
static void checkpoint_renderer(unsigned seconds)
{
    static unsigned slot;
    static const char *paths[] = {HZ_APP "/logs/renderer-a.profraw", HZ_APP "/logs/renderer-b.profraw"};
    int saved = hz_renderer_pgo_checkpoint(paths[slot]);
    fprintf(stderr, "[renderer-pgo] t=%us %s %s\n", seconds, saved ? "saved" : "failed", paths[slot]);
    if (saved) slot ^= 1;
}
#endif

#ifdef HZ_PGO2   /* fp3e pgo2: checkpoint writer of the non-renderer profile groups (switch/pgo/hz_pgo2.c) */
int hz_pgo2_checkpoint(unsigned seconds);
unsigned hz_pgo2_interval(void);
void hz_pgo2_report(void);
#endif

int __real_main(int argc, char **argv);
int __real_pthread_attr_setstacksize(pthread_attr_t *attr, size_t size);

/* ---- the game's own output, live: every line it prints goes to its log file AND into a ring of
 *      the most recent lines, which the status screen shows under the status line -------------- */
#include <reent.h>

/* CPU residency of this thread across all cores, for sampled draw diagnostics. */
uint64_t hz_draw_thread_cpu_ns(void)
{
    u64 ticks;
    const u32 info = hosversionAtLeast(13, 0, 0) ? InfoType_ThreadTickCount : InfoType_ThreadTickCountDeprecated;
    if (R_FAILED(svcGetInfo(&ticks, info, CUR_THREAD_HANDLE, TickCountInfo_Total)))
        return UINT64_MAX;
    return armTicksToNs(ticks);
}

enum { HZ_RING_LINES = 64, HZ_RING_WIDTH = 100, HZ_SCREEN_COLUMNS = 79, HZ_SCREEN_LOG_ROWS = 31 };
static char s_ring[HZ_RING_LINES][HZ_RING_WIDTH];
static volatile uint32_t s_ring_count;       /* lines ever stored; the newest is (count - 1) % LINES */
static char s_ring_pending[HZ_RING_WIDTH];
static uint32_t s_ring_pending_length;
static Mutex s_ring_lock;
static volatile uint64_t s_log_bytes;
static void ring_add(const char *text, size_t length)
{
    mutexLock(&s_ring_lock);
    for (size_t i = 0; i < length; ++i) {
        const char c = text[i];
        if (c == '\n' || c == '\r') {
            if (s_ring_pending_length) {
                char *slot = s_ring[s_ring_count % HZ_RING_LINES];
                memcpy(slot, s_ring_pending, s_ring_pending_length);
                slot[s_ring_pending_length] = 0;
                s_ring_pending_length = 0;
                __atomic_store_n(&s_ring_count, s_ring_count + 1, __ATOMIC_RELEASE);
            }
        } else if (s_ring_pending_length < HZ_RING_WIDTH - 1) {
            s_ring_pending[s_ring_pending_length++] = (c >= 32 && c < 127) ? c : ' ';
        }
    }
    mutexUnlock(&s_ring_lock);
}
/* The no-logs variant (the same program started from a file with "quiet" in its name, or
 * HZ_QUIET=1 in env.txt): no log files, no play log, no periodic status lines, no fsync. For
 * comparing speed with and without logging. A fault is still written to logs/fault.log. */
static int s_quiet;
/* PS3_GAME_MAX_DT_MS=<ms> (hz-0.29; the old tree had it in work/port-switch/game_clock.c, v0.5.2 does not):
 * the longest step the game's clock hands the simulation. func_00089610 clamps each step to 1/15 s
 * (the float at 0x009A0AD4, used while the byte at 0xA7F556 is set: every gameplay frame measured)
 * or 1/30 s (0x009A0ADC), so below 15 fps the game runs slower than real time. At 9 fps that leaves
 * gameplay-time animation behind the cutscene clock (run 28: the "yo-yo" in live cutscenes, a guess
 * to test). Both floats are replaced, once, only while they still hold the original values; the
 * main loop calls this every 100 ms until then. 34..1000 ms; unset or out of range = the game's
 * own clamps. Run 18 used 250 ms: the camera went wild. */
extern uint8_t *vm_base;
static void hz_game_step_patch(void)
{
    static int state;                       /* 0 = not read yet, 1 = waiting for the values, 2 = done or off */
    static uint32_t bits;
    if (state == 2) return;
    if (state == 0) {
        const char *e = getenv("PS3_GAME_MAX_DT_MS");
        const double ms = e ? atof(e) : 0.0;
        state = 2;
        if (ms >= 34.0 && ms <= 1000.0) { const float s = (float)(ms / 1000.0); memcpy(&bits, &s, 4); state = 1; }
        if (state == 2) return;
    }
    if (!vm_base) return;
    {
        static const uint32_t at[2] = {0x009A0AD4u, 0x009A0ADCu};
        static const uint32_t orig[2] = {0x3D888889u, 0x3D088889u};   /* 1/15 and 1/30, big-endian floats */
        for (int i = 0; i < 2; ++i) {
            const uint8_t *p = vm_base + at[i];
            if (((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]) != orig[i]) return;
        }
        for (int i = 0; i < 2; ++i) {
            uint8_t *p = vm_base + at[i];
            p[0] = (uint8_t)(bits >> 24); p[1] = (uint8_t)(bits >> 16); p[2] = (uint8_t)(bits >> 8); p[3] = (uint8_t)bits;
        }
    }
    {
        float shown; memcpy(&shown, &bits, 4);
        fprintf(stderr, "[hz] longest game step raised from 1/15 s (1/30 s) to %.0f ms (PS3_GAME_MAX_DT_MS)\n", shown * 1000.0f);
    }
    state = 2;
}
/* HZ_DETAIL_STEP=<1..20> (hz-0.44): the game's own detail ladder, used as a floor. inFAMOUS 2 keeps a
 * table of 21 detail steps at 0x009D7224 (20 bytes each: LOD radius scale 1.0..0.1, a count 3..0 (most
 * likely shadow splits - 1), a far distance 1e6..500, a screen-size cull 0..0.2, feature-off bits). The u32
 * at 0x00A6E8C0 picks the step; the game raises it itself when a frame's RSX commands pass 5 MiB, and
 * starts at 0 (full detail). Steps 0..N-1 are overwritten with step N, so the game never draws more than
 * step N allows and can still go lower. Static analysis (draw-distance agent, 2026-11-16): f0 scales the
 * job 210 LOD radii (400..15000 cm), f3 is job 210's screen-size cull. Written once, only while the
 * table still holds the disc's bytes; the game never writes it. The step in use is logged when it changes.
 * Unset or 0: the game's table.
 * HZ_SHADOW_COUNT=<0..2> (hz-0.135): caps only each step's count field (bytes 4..7, 3 at step 0). Run102 (city):
 * shadow passes were about two thirds of all draws. LOD radius, far distance and size cull keep the table's values,
 * so this avoids the pop-in and floor problems of HZ_DETAIL_STEP. The field's meaning (shadow splits - 1) is the
 * reading above, not yet proven; the shadow-time log shows the effect. Unset or out of range: the table's own.
 * HZ_FAR_DIST=<500..999999> (fp3b, 2026-12-06): caps only each step's far distance field (bytes 8..11; 1e6 at steps
 * 0..3, 10000 at step 4, 500 from step 11). HZ_SIZE_CULL=<0.001..0.2> (fp3b): raises only each step's screen-size cull
 * field (bytes 12..15; 0 up to step 11, 0.05 at step 12, 0.2 from step 14) to at least the value. LOD radius and shadow
 * count keep the table's values, so neither has HZ_DETAIL_STEP's low-LOD ground. The far field's unit and its exact
 * use are not proven (the table's ladder reads as a draw distance); f3 is job 210's size cull (static analysis above).
 * Both apply after HZ_DETAIL_STEP and HZ_SHADOW_COUNT. Unset or out of range: the table's own.
 * HZ_SHADOW_SIZE_CULL=<0.001..0.5> (fp3 round 6, shadow worktree): a size cull for the shadow views only. It is not applied here:
 * natives/job210_native.c and natives/job208_native.c each read it once and, in the jobs whose header flag word marks a shadow view,
 * raise the job's own size-to-distance ratio to at least the value squared, so the main view keeps HZ_SIZE_CULL / the table's f3.
 * Unset, 0 or out of range: off, the jobs behave as before. */
static float hz_be_f32_get(const uint8_t *p)
{
    const uint32_t b = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    float f; memcpy(&f, &b, 4); return f;
}
static void hz_be_f32_put(uint8_t *p, float f)
{
    uint32_t b; memcpy(&b, &f, 4);
    p[0] = (uint8_t)(b >> 24); p[1] = (uint8_t)(b >> 16); p[2] = (uint8_t)(b >> 8); p[3] = (uint8_t)b;
}
/* PS3_AUD_VOLTHRESH_DB=<-96..-1> (fp3d audio, default off): fewer voices through Wwise's own volume threshold. This SDK's bank loader (func_00592xxx,
 * the STMG chunk: func_0058B5C4) reads a float and calls func_0057208C, which range-checks it to [-96.3 dB, 0], and stores it as a global pair at 0x009DD1A8:
 * the dB value (+0) and its linear form (+4, 10^(dB/20)). The voice code (func_005CAxxx, func_005D2xxx, func_005D9xxx, ppu_recomp_012.cpp) compares each voice's
 * volume with that pair; a voice at or under it is not rendered (Wwise "virtual voice" / kill, set per object by the game's banks). The game's own value is
 * whatever Init.bnk says; this raises it, never lowers it, and writes both words (big-endian floats) as func_0057208C would, once the game has set them (a pair
 * that is not a valid threshold yet, like the zeroed one before Init.bnk, is left alone). Voices quieter than the value are dropped: -60 only the faintest,
 * -40 distant ambience, -30 clearly audible sounds. There is no max-voice-count word in this SDK's settings chunk (it reads a float, then state / switch
 * groups), so a count limit is not offered. Checked by the main loop every 100 ms; when the game rewrites a lower value the patch writes again (first 4 lines logged). */
static void hz_audio_volthresh_patch(void)
{
    enum { THR = 0x009DD1A8u };
    static int state;                         /* 0 = not read yet, 1 = on, 2 = off */
    static float want_db, want_lin;
    static unsigned writes;
    if (state == 2 || !vm_base) return;
    if (state == 0) {
        const char *e = getenv("PS3_AUD_VOLTHRESH_DB");
        const double v = e && *e ? atof(e) : 0.0;
        if (!(v >= -96.0 && v <= -1.0)) { state = 2; return; }
        want_db = (float)v;
        want_lin = powf(10.0f, want_db * 0.05f);
        state = 1;
    }
    uint8_t *p = vm_base + THR;
    const float cur_db = hz_be_f32_get(p), cur_lin = hz_be_f32_get(p + 4);
    if (!(cur_db >= -96.5f && cur_db <= -0.5f && cur_lin > 0.0f && cur_lin < 1.0f)) return;   /* not set by the game yet */
    if (cur_db >= want_db) return;                                                          /* already at or above the wanted level */
    hz_be_f32_put(p, want_db);
    hz_be_f32_put(p + 4, want_lin);
    if (++writes <= 4)
        fprintf(stderr, "[hz] Wwise volume threshold raised from %.1f dB (linear %.6f) to %.1f dB (linear %.6f) (PS3_AUD_VOLTHRESH_DB), write %u\n",
                (double)cur_db, (double)cur_lin, (double)want_db, (double)want_lin, writes);
}
enum { HZ_DETAIL_LAST_STEP = 20, HZ_DETAIL_ENTRY_SIZE = 20 };

static unsigned hz_detail_half_steps(const char *value)
{
    if (!value) return 0;
    while (isspace((unsigned char)*value)) ++value;
    if (*value == '-') return 0;

    char *end;
    const long step = strtol(value, &end, 10);
    if (end == value || step < 0 || step > HZ_DETAIL_LAST_STEP) return 0;
    unsigned halves = (unsigned)step * 2;
    if (*end == '.') {
        ++end;
        if (*end == '5') {
            ++halves;
            ++end;
        } else if (*end != '0') {
            return 0;
        }
        while (*end == '0') ++end;
    }

    /* Existing env files can carry a whitespace-separated run annotation. */
    return halves <= 2 * HZ_DETAIL_LAST_STEP && (!*end || isspace((unsigned char)*end))
        ? halves : 0;
}

static void hz_apply_detail_floor(uint8_t *table, unsigned halves)
{
    const unsigned lower = halves / 2;
    uint8_t *row = table + lower * HZ_DETAIL_ENTRY_SIZE;
    if (halves % 2) {
        /* Blend the LOD radius, keeping the higher-detail row's other settings. */
        const float radius = 0.5f * (hz_be_f32_get(row) +
                                     hz_be_f32_get(row + HZ_DETAIL_ENTRY_SIZE));
        hz_be_f32_put(row, radius);
    }
    for (unsigned i = 0; i < lower; ++i)
        memcpy(table + i * HZ_DETAIL_ENTRY_SIZE, row, HZ_DETAIL_ENTRY_SIZE);
}

static void hz_detail_patch(void)
{
    static int state, shadow_cap = -1;
    static unsigned step_halves;
    static float far_cap, size_floor;   /* 0 = off */
    static uint32_t last_idx = 0xFFFFFFFFu;
    enum { TAB = 0x009D7224u, IDX = 0x00A6E8C0u, ENT = HZ_DETAIL_ENTRY_SIZE };
    static const uint8_t orig0[ENT] = { 0x3F, 0x80, 0, 0, 0, 0, 0, 3, 0x49, 0x74, 0x24, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    static const uint8_t orig20[ENT] = { 0x3D, 0xCC, 0xCC, 0xCD, 0, 0, 0, 0, 0x43, 0xFA, 0, 0, 0x3E, 0x4C, 0xCC, 0xCD, 0, 0, 0x03, 0xE0 };
    if (!vm_base) return;
    if (state == 0) {
        const char *e = getenv("HZ_DETAIL_STEP");
        const char *c = getenv("HZ_SHADOW_COUNT");
        step_halves = hz_detail_half_steps(e);
        if (c && *c) {
            shadow_cap = atoi(c);
            if (shadow_cap < 0 || shadow_cap > 2) shadow_cap = -1;
        }
        const char *fd = getenv("HZ_FAR_DIST");
        const char *sc = getenv("HZ_SIZE_CULL");
        if (fd && *fd) {
            const double v = strtod(fd, NULL);
            far_cap = v >= 500.0 && v < 1000000.0 ? (float)v : 0.0f;
        }
        if (sc && *sc) {
            const double v = strtod(sc, NULL);
            size_floor = v >= 0.001 && v <= 0.2 ? (float)v : 0.0f;
        }
        state = step_halves || shadow_cap >= 0 || far_cap > 0.0f || size_floor > 0.0f ? 1 : 2;
    }
    if (state == 1) {
        uint8_t *t = vm_base + TAB;
        if (memcmp(t, orig0, ENT) || memcmp(t + HZ_DETAIL_LAST_STEP * ENT, orig20, ENT)) return;   /* not loaded yet, or another EBOOT */
        if (step_halves) {
            hz_apply_detail_floor(t, step_halves);
            const uint8_t *s = t + (step_halves / 2) * ENT;
            const uint32_t count = (uint32_t)s[4] << 24 | (uint32_t)s[5] << 16 | (uint32_t)s[6] << 8 | s[7];
            fprintf(stderr, "[hz] detail floor: steps 0..%u now step %g (LOD radius x%.2f, count %u, far %.0f, size cull %.2f) (HZ_DETAIL_STEP)\n",
                    (step_halves - 1) / 2, step_halves * 0.5, hz_be_f32_get(s), count,
                    hz_be_f32_get(s + 8), hz_be_f32_get(s + 12));
        }
        if (shadow_cap >= 0) {
            unsigned changed = 0;
            for (int i = 0; i <= 20; ++i) {
                uint8_t *w = t + i * ENT + 4;
                const uint32_t v = (uint32_t)w[0] << 24 | (uint32_t)w[1] << 16 | (uint32_t)w[2] << 8 | w[3];
                if (v > (uint32_t)shadow_cap) {
                    w[0] = 0; w[1] = 0; w[2] = 0; w[3] = (uint8_t)shadow_cap;
                    changed++;
                }
            }
            fprintf(stderr, "[hz] shadow count capped at %d in %u of 21 detail steps; LOD, far and size cull unchanged (HZ_SHADOW_COUNT)\n",
                    shadow_cap, changed);
        }
        if (far_cap > 0.0f) {
            unsigned changed = 0;
            for (int i = 0; i <= 20; ++i) {
                uint8_t *w = t + i * ENT + 8;
                if (hz_be_f32_get(w) > far_cap) { hz_be_f32_put(w, far_cap); changed++; }
            }
            fprintf(stderr, "[hz] far distance capped at %.0f in %u of 21 detail steps; LOD, shadow count and size cull unchanged (HZ_FAR_DIST)\n",
                    far_cap, changed);
        }
        if (size_floor > 0.0f) {
            unsigned changed = 0;
            for (int i = 0; i <= 20; ++i) {
                uint8_t *w = t + i * ENT + 12;
                if (hz_be_f32_get(w) < size_floor) { hz_be_f32_put(w, size_floor); changed++; }
            }
            fprintf(stderr, "[hz] size cull raised to %.3f in %u of 21 detail steps; LOD, shadow count and far unchanged (HZ_SIZE_CULL)\n",
                    size_floor, changed);
        }
        state = 2;
    }
    {
        const uint8_t *p = vm_base + IDX;
        const uint32_t idx = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
        if (idx != last_idx && idx <= 20) {
            static int shown;
            if (shown < 40) { shown++; fprintf(stderr, "[hz] detail step in use: %u\n", (unsigned)idx); }
            last_idx = idx;
        }
    }
}
/* Pictures handed to the screen: counted by the wrap of libnx's nwindowQueueBuffer, which the
 * Vulkan driver's swapchain calls once per present (linked with --wrap=nwindowQueueBuffer). */
static uint64_t hz_presents;
/* fps3 lsfg: the real call lives in hz_wsi_diag.c, which logs a failure (Result decoded, fsync'd into hb.log) and, with PS3RECOMP_WSI_RETRY=<n>, repeats it. */
Result hz_wsi_queue_buffer(NWindow *nw, s32 slot, const NvMultiFence *fence);
Result __wrap_nwindowQueueBuffer(NWindow *nw, s32 slot, const NvMultiFence *fence)
{
    Result rc = hz_wsi_queue_buffer(nw, slot, fence);
    if (R_SUCCEEDED(rc) && nw == nwindowGetDefault())
        __atomic_fetch_add(&hz_presents, 1, __ATOMIC_RELAXED);
    return rc;
}

uint64_t hz_output_frame_count(void)
{
    return __atomic_load_n(&hz_presents, __ATOMIC_RELAXED);
}
static unsigned s_profile_at[8];
static int s_profile_at_count;
static volatile int s_screen_owned;
enum { LOG_OUT, LOG_ERR, LOG_PLAY, LOG_CLOCK, LOG_COUNT };
static hz_log_sink *s_logs[LOG_COUNT];
static FILE *s_log_stdout;
static Thread s_writer;
static UEvent s_stop_writer;
static int s_writer_started;

/* Renderer bridge. The launcher opens the configured path before the guest starts. */
int hz_playlog_available(void) { return s_logs[LOG_PLAY] != NULL; }
void hz_playlog_append(const char *text, size_t length)
{
    hz_log_append(s_logs[LOG_PLAY], text, length);
}

/* The clock opens on the game thread after the writer starts. As for
 * the other traces, its queue and descriptor live until process exit. */
static hz_log_sink *log_channel(int channel)
{
    return __atomic_load_n(&s_logs[channel], __ATOMIC_ACQUIRE);
}

static int clock_write(void *cookie, const char *text, _READ_WRITE_BUFSIZE_TYPE length)
{
    if ((size_t)length > INT_MAX || !hz_log_append_ordered(cookie, text, length)) {
        errno = EIO;
        return -1;
    }
    return (int)length;
}

FILE *hz_clock_log_open(const char *path)
{
    const char *enabled = getenv("PS3_HZ_CLOCK_BATCH");
    if (s_quiet || !enabled || strcmp(enabled, "1") || !path || !*path) return NULL;
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0666);
    if (fd < 0) return NULL;
    hz_log_sink *sink = hz_log_create(fd);
    if (!sink) { close(fd); return NULL; }
    FILE *stream = funopen(sink, NULL, clock_write, NULL, NULL);
    if (!stream || setvbuf(stream, NULL, _IOLBF, 0) != 0) {
        if (stream) fclose(stream);
        hz_log_destroy(sink);
        close(fd);
        return NULL;
    }
    __atomic_store_n(&s_logs[LOG_CLOCK], sink, __ATOMIC_RELEASE);
    fprintf(stderr, "[hz-log] clock queued capacity=%u\n", HZ_LOG_CAPACITY);
    return stream;
}

static void flush_logs(void)
{
    for (int i = 0; i < LOG_COUNT; ++i) hz_log_flush(log_channel(i));
}

static void log_writer(void *unused)
{
    (void)unused;
    enum { CLOCK_DRAINS_PER_BATCH = 4 };
    const uint64_t batch_ns = 2000000000ull;
    unsigned slices = 0;
    for (;;) {
        hz_log_sink *clock_log = log_channel(LOG_CLOCK);
        uint64_t wait_ns = clock_log ? batch_ns / CLOCK_DRAINS_PER_BATCH : batch_ns;
        Result rc = waitSingle(waiterForUEvent(&s_stop_writer), wait_ns);
        if (R_SUCCEEDED(rc)) break;
        if (clock_log && ++slices < CLOCK_DRAINS_PER_BATCH) {
            hz_log_flush(clock_log);
            continue;
        }
        slices = 0;
        flush_logs();
    }
}

static void finish_logs(void)
{
    if (s_writer_started) {
        ueventSignal(&s_stop_writer);
        threadWaitForExit(&s_writer);
        threadClose(&s_writer);
        s_writer_started = 0;
    }
    fflush(stdout);
    fflush(stderr);
    flush_logs();
    /* Other game threads may still unwind. Sinks and descriptors live until process exit. */
}

static void start_log_writer(void)
{
    /* Avoid counting the diagnostic writer as a guest thread or changing guest core assignment. */
    extern Result __real_threadCreate(Thread *, ThreadFunc, void *, void *, size_t, int, int);
    ueventCreate(&s_stop_writer, false);
    if (R_SUCCEEDED(__real_threadCreate(&s_writer, log_writer, NULL, NULL, 0x8000, 59, -2))) {
        if (R_SUCCEEDED(threadStart(&s_writer))) s_writer_started = 1;
        else threadClose(&s_writer);
    }
    atexit(finish_logs);
}

static int open_log_sink(int channel, const char *path)
{
    if (s_quiet || !path || !*path) return -1;
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0666);
    if (fd >= 0) {
        s_logs[channel] = hz_log_create(fd);
        if (!s_logs[channel]) { close(fd); return -1; }
    }
    return fd;
}

static _ssize_t stream_write(struct _reent *reent, void *cookie, const char *text, _READ_WRITE_BUFSIZE_TYPE length)
{
    (void)reent;
    if (s_quiet) {
        /* the no-logs build: nothing goes to the card; the text screen still shows the boot */
        if (length > 0 && s_screen_owned) ring_add(text, (size_t)length);
        return length;
    }
    if (length > 0) {
        ring_add(text, (size_t)length);
        hz_log_append(s_logs[cookie == s_log_stdout ? LOG_OUT : LOG_ERR], text, (size_t)length);
        __atomic_fetch_add(&s_log_bytes, (uint64_t)length, __ATOMIC_RELAXED);
    }
    return length;
}
/* Point a standard stream at a log file on its own descriptor, with the ring in front of it.
 * Not freopen(): it closes descriptor 1 and the file then gets that number back, so everything
 * written "to the screen" landed in stdout.log and the screen stayed black (hz-0.1, hz-0.2). */
static void stream_to_log(FILE *stream, int fd)
{
    fflush(stream);
    if (fd > 2) stream->_file = (short)fd;
    stream->_cookie = stream;
    stream->_write = stream_write;
    setvbuf(stream, NULL, _IOLBF, 0);
}

/* ---- the screen: fd 1 stays libnx's console after stdout itself is reopened on a file -------- */
static int s_text_console_enabled = 1;
static volatile int s_screen_owned;   /* see hz_screen_handover */

static void text_console_start(void)
{
    if (!s_text_console_enabled || s_screen_owned) return;
    consoleInit(NULL);
    s_screen_owned = 1;
}

static void text_console_refresh(void)
{
    if (s_screen_owned) consoleUpdate(NULL);
}

static void text_console_stop(void)
{
    if (!s_screen_owned) return;
    consoleExit(NULL);
    s_screen_owned = 0;
}
volatile int hz_screen_request;           /* 1 = the renderer wants the screen, 2 = it gave it back */
/* Called by the renderer's window shim (any thread): ask the main thread and wait until it did it. */
void hz_screen_handover(int request)
{
    __atomic_store_n(&hz_screen_request, request, __ATOMIC_RELEASE);
    for (int i = 0; i < 400 && __atomic_load_n(&hz_screen_request, __ATOMIC_ACQUIRE); ++i)
        svcSleepThread(5000000ull);   /* at most 2 s: the main thread polls every 100 ms */
}
static void screen(const char *format, ...)
{
    char line[256];
    va_list args;
    int len;
    if (!s_screen_owned) return;
    va_start(args, format);
    len = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (len > 0) write(STDOUT_FILENO, line, (size_t)(len < (int)sizeof line ? len : (int)sizeof line - 1));
}

/* ---- environment ----------------------------------------------------------------------------- */
static void default_environment(void)
{
    static const char *const defaults[][2] = {
        {"PS3_VFS_ROOT", HZ_APP "/game/disc"},
        {"PS3_HDD0_ROOT", HZ_APP "/game/dev_hdd0"},
        {"PS3_DEV_FLASH", HZ_APP "/game/dev_flash"},
        {"PS3_GAMEDATA_ROOT", HZ_APP "/game/gamedata"},
        {"PS3_TITLE", "inFAMOUS 2"},
        {"GCM_SEMA_ACQUIRE", "1"}, {"GCM_SEMA_ACQUIRE_MS", "200"},
        /* 5000 (2026-11-15): with 1000 the title's park patches (900-940 ms, runs 41-43) were within
         * 100 ms of the resync, and the no-logs build lost the picture at the game */
        {"GCM_PARK_GRACE_MS", "5000"},
        {"PS3RECOMP_ENG_GPU_LIGHT", "07000B80:07384B80"}, {"PS3RECOMP_ENG_GPU_SSAO", "0F800000"},
        {"PS3_VERBOSE", "0"}, {"PS3_OVERLAY", "0"}, {"HEADLESS", "1"},
        {"PS3RECOMP_RENDER_SCALE", "1.0"}, {"PS3RECOMP_AA", "off"}, {"PS3RECOMP_SHARPEN", "0"},
        {"PS3RECOMP_SOFT_SHADOWS", "0"}, {"PS3RECOMP_SSAO", "0"}, {"PS3RECOMP_VK_FIF", "1"},
        /* texture cache: 512 entries evicted live textures thousands of times (console run 4) */
        {"PS3RECOMP_VK_ARENA_GROW", "0"}, {"PS3RECOMP_ENG_TEXCACHE", "2048"},
        /* the picture: the backend's "window" is the Switch screen (hz_window.c) */
        /* present "immediate": with "fifo" vkQueuePresentKHR took 20-110 ms a frame on the console
         * (run 5); on Horizon an immediate present does not tear, it only stops the queue blocking */
        {"PS3RECOMP_VK_WINDOW", "1"}, {"PS3RECOMP_VK_PRESENT", "immediate"},
        {"PS3RECOMP_PLAYLOG", HZ_APP "/logs/playlog.tsv"},
        /* no sound on the console (run 5): log every 2 s whether the game's audio ring holds data,
         * to tell "the game writes silence" from "the output device plays nothing" */
        {"AUDIO_PEAK", "1"},
        /* the renderer: NVK linked in, offscreen (no PS3RECOMP_VK_WINDOW: no surface yet), the
         * game's own shader programs through glslang, translated shaders kept on the card */
        {"PS3RECOMP_VK_GUEST_PROGRAMS", "1"},
        {"PS3RECOMP_VK_SHADER_CACHE", HZ_APP "/shader_cache"},
        {"PS3RECOMP_FPS_CAP", "30"},
        /* upstream v0.5.2's new switches (ps3recomp u052 build), for a 3-4 core ARM console:
         * PS3_JOB_WORKERS=5: the game's own five SPU job workers. "auto" would pick 5 too (6 wants
         * 10 physical cores), pinned so a wrong core count can never start a sixth worker here.
         * PS3RECOMP_LOWEND=0: the automatic small-card settings. NVK reports an integrated GPU, which
         * v0.5.2 treats as "low-end" and would then switch FBFETCH, FX_RES, the texture-cache cap
         * and the VRAM reaction on, unmeasured on the console; hz-0.22's render settings are kept.
         * Left at their defaults (not compiled here, or the same as the console already does):
         * PS3_USLEEP_WAIT, PS3_SEM_WAIT_LONG (Windows branches of sys_timer.c / sys_semaphore.c),
         * PS3_SPU_GROUP_MAX (6 = lv2's limit), PS3_CORE_SCARCE* (ps3_host_cores() is the real count
         * on the Switch, so "scarce" is true below 8 cores: right for 3-4). env.txt overrides all. */
        {"PS3_JOB_WORKERS", "5"}, {"PS3RECOMP_LOWEND", "0"},
    };
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; ++i) setenv(defaults[i][0], defaults[i][1], 1);
}
/* hz-0.131 (audit 2026-11-20): settings in env.txt that nothing reads. run92-94 had PS3_EDGE_MEMO,
 * PS3_EDGE_SKIN and PS3_EDGE_MEMO_STAT, which no code asks for, so the feature they describe was not
 * there and nobody knew. Every getenv name is recorded (linked with --wrap=getenv) until the report
 * at t=60 s, which names each env.txt key never asked for. After the report getenv is plain again. */
enum { HZ_ENV_KEYS = 208, HZ_ENV_SEEN = 1024, HZ_ENV_NAME = 48 };
static char s_env_keys[HZ_ENV_KEYS][HZ_ENV_NAME];
static int s_env_key_n;
static struct { uint32_t tag; char name[HZ_ENV_NAME]; } s_env_seen[HZ_ENV_SEEN];
static volatile int s_env_report_done;
char *__real_getenv(const char *name);
static uint32_t hz_env_hash(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h | 1u;   /* 0 = empty slot */
}
static int hz_env_seen(const char *name)
{
    const uint32_t h = hz_env_hash(name);
    for (uint32_t i = 0, k = h; i < HZ_ENV_SEEN; ++i, ++k) {
        const uint32_t t = __atomic_load_n(&s_env_seen[k % HZ_ENV_SEEN].tag, __ATOMIC_ACQUIRE);
        if (!t) return 0;
        if (t == h && !strncmp(s_env_seen[k % HZ_ENV_SEEN].name, name, HZ_ENV_NAME - 1)) return 1;
    }
    return 0;
}
static Mutex s_env_seen_lock;
char *__wrap_getenv(const char *name)
{
    if (!s_env_report_done && name && *name && !hz_env_seen(name)) {
        const uint32_t h = hz_env_hash(name);
        mutexLock(&s_env_seen_lock);   /* inserts only (a name's first lookup); lookups stay lock-free */
        if (!hz_env_seen(name))
            for (uint32_t i = 0, k = h; i < HZ_ENV_SEEN; ++i, ++k)
                if (!s_env_seen[k % HZ_ENV_SEEN].tag) {
                    snprintf(s_env_seen[k % HZ_ENV_SEEN].name, HZ_ENV_NAME, "%s", name);
                    __atomic_store_n(&s_env_seen[k % HZ_ENV_SEEN].tag, h, __ATOMIC_RELEASE);
                    break;
                }
        mutexUnlock(&s_env_seen_lock);
    }
    return __real_getenv(name);
}
static void hz_env_report_unread(unsigned seconds)
{
    int unread = 0;
    for (int i = 0; i < s_env_key_n; ++i)
        if (!hz_env_seen(s_env_keys[i])) {
            ++unread;
            fprintf(stderr, "[hz-env] env.txt sets %s but nothing has read it by t=%us: a typo, a feature not in "
                    "this build, or read later\n", s_env_keys[i], seconds);
        }
    fprintf(stderr, "[hz-env] %d of %d env.txt setting(s) unread at t=%us\n", unread, s_env_key_n, seconds);
    s_env_report_done = 1;
}
static int file_environment(void)   /* env.txt: KEY=VALUE per line, # comments; returns how many were set */
{
    char line[512];
    int count = 0;
    FILE *f = fopen(HZ_APP "/env.txt", "r");
    if (!f) return 0;
    s_env_key_n = 0;
    while (fgets(line, sizeof line, f)) {
        char *eq, *end = line + strlen(line);
        while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
        if (!line[0] || line[0] == '#' || !(eq = strchr(line, '='))) continue;
        *eq = 0;
        if (s_env_key_n < HZ_ENV_KEYS) snprintf(s_env_keys[s_env_key_n++], HZ_ENV_NAME, "%s", line);
        if (setenv(line, eq + 1, 1) == 0) ++count;
    }
    fclose(f);
    return count;
}
/* hz-0.162: the no-logs launcher also reads env-quiet.txt on top of env.txt (same KEY=VALUE format; KEY=#unset removes a key), so it can switch
 * off diagnostics the logged launcher keeps (batch stats, the VRAM log, check modes). Applied in main() once the launcher name is known, so a
 * setting that a static constructor reads before main() (PS3_JOBSTAT and the like) keeps its env.txt value. Returns how many lines were applied. */
static int s_quiet_env_n;
static int quiet_environment(void)
{
    char line[512];
    int count = 0;
    FILE *f = fopen(HZ_APP "/env-quiet.txt", "r");
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) {
        char *eq, *end = line + strlen(line);
        while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
        if (!line[0] || line[0] == '#' || !(eq = strchr(line, '='))) continue;
        *eq = 0;
        if (!strcmp(eq + 1, "#unset") ? unsetenv(line) == 0 : setenv(line, eq + 1, 1) == 0) ++count;
    }
    fclose(f);
    return count;
}
/* Settings are in place before any other static constructor runs. Parts of the engine read
 * theirs from a constructor (the SPU job recorder's PS3_JOBSTAT, the speculative float cap, the
 * Edge stage hooks): console run 12 had PS3_JOBSTAT=1 in env.txt and printed no statistics,
 * because main() loaded the file after those had already looked. libnx mounts the card before
 * it runs constructors, and priority 102 comes right after the thread pointer set-up (101). */
static int s_env_from_file = -1;
__attribute__((constructor(102))) static void hz_environment_early(void)
{
    default_environment();
    s_env_from_file = file_environment();
#if defined(HZ_RENDERER_PGO) || defined(HZ_RENDERER_PROFILE_USE)
    /* 3 is only the default: an env.txt line for this key wins (console run 188 asked for 2 and got 3 when this overwrote it) */
    setenv("PS3RECOMP_LSFG_MULTIPLIER", "3", 0);
#endif
}
static unsigned long long env_number(const char *name, unsigned long long fallback)
{
    const char *value = getenv(name);
    return value && *value ? strtoull(value, NULL, 0) : fallback;
}
/* HZ_REPORT_COMBO picks the buttons of the REPORT trigger (MINUS+PLUS also reaches the game as Select+Start): unset or "minusplus" =
 * MINUS+PLUS, "l3r3" = both stick clicks, "both" = either. Read once, before the main loop. */
enum { REPORT_COMBO_MINUS_PLUS = 1, REPORT_COMBO_L3_R3 = 2 };
static int report_combo_mask(void)
{
    const char *value = getenv("HZ_REPORT_COMBO");
    if (!value || !*value || !strcmp(value, "minusplus")) return REPORT_COMBO_MINUS_PLUS;
    if (!strcmp(value, "l3r3")) {
        fprintf(stderr, "[hz] HZ_REPORT_COMBO=l3r3: REPORT on L3+R3 (MINUS+PLUS no longer reports)\n");
        return REPORT_COMBO_L3_R3;
    }
    if (!strcmp(value, "both")) {
        fprintf(stderr, "[hz] HZ_REPORT_COMBO=both: REPORT on MINUS+PLUS or L3+R3\n");
        return REPORT_COMBO_MINUS_PLUS | REPORT_COMBO_L3_R3;
    }
    fprintf(stderr, "[hz] HZ_REPORT_COMBO=%s is not minusplus, l3r3 or both: using MINUS+PLUS\n", value);
    return REPORT_COMBO_MINUS_PLUS;
}

/* ---- faults: say where, on the screen and in the log, instead of the system's crash screen ----- */
alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof __nx_exception_stack;
static int s_fault_fd = -1;
enum { HZ_RUNNING, HZ_WRITING_FAULT, HZ_FAULT_READY };
static int s_faulted;
/* One writer, published to the owner of the text console only after the
 * primary record is complete. A second fault must not erase the first. */
static char s_fault_summary[192];
static void fault_write(const char *p, size_t len)
{
    unsigned retries = 0;
    if (s_fault_fd < 0) return;
    while (len) {
        ssize_t n = write(s_fault_fd, p, len);
        if (n < 0 && errno == EINTR && retries++ < 3) continue;
        if (n <= 0) return;
        p += n;
        len -= (size_t)n;
    }
}
static char *fault_field(char *p, const char *label, uint64_t value, unsigned digits)
{
    while (*label) *p++ = *label++;
    while (digits) *p++ = "0123456789abcdef"[(value >> (4 * --digits)) & 15u];
    return p;
}
static void fault_line(const char *format, ...)
{
    char line[200];
    va_list args;
    int len;
    va_start(args, format);
    len = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (len <= 0) return;
    if (len >= (int)sizeof line) len = (int)sizeof line - 1;
    fault_write(line, (size_t)len);
}
void __libnx_exception_handler(ThreadExceptionDump *ctx)
{
    int running = HZ_RUNNING;
    if (!__atomic_compare_exchange_n(&s_faulted, &running, HZ_WRITING_FAULT, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        for (;;) svcSleepThread(1000000000ull);
    /* No stdio, window mutex or rendering until the file has the original
     * context. In run 248 fd 1 was already detached from the display. */
    char *p = fault_field(s_fault_summary, "*** FAULT type 0x", ctx->error_desc, 8);
    p = fault_field(p, "  pc ", ctx->pc.x, 16);
    p = fault_field(p, "  lr ", ctx->lr.x, 16);
    p = fault_field(p, "  far ", ctx->far.x, 16);
    p = fault_field(p, "\n    sp ", ctx->sp.x, 16);
    p = fault_field(p, "  code base ref ", (uintptr_t)&__libnx_exception_handler, 16);
    *p++ = '\n';
    *p = 0;
    fault_write(s_fault_summary, (size_t)(p - s_fault_summary));
    if (s_fault_fd >= 0) fsync(s_fault_fd);
    __atomic_store_n(&s_faulted, HZ_FAULT_READY, __ATOMIC_RELEASE);
    int committed = 0;
    const int in_window = hz_mman_query((const void *)ctx->far.x, &committed);
    if (in_window)
        fault_line("    the address is in the guest window: %s\n",
                   committed ? "memory is behind it (a real protection fault)" : "NO memory behind it (range not committed)");
    for (int i = 0; i < 28; i += 4)
        fault_line("    x%-2d %016lx %016lx %016lx %016lx\n", i, (unsigned long)ctx->cpu_gprs[i].x,
                   (unsigned long)ctx->cpu_gprs[i + 1].x, (unsigned long)ctx->cpu_gprs[i + 2].x,
                   (unsigned long)ctx->cpu_gprs[i + 3].x);
    fault_line("    x28 %016lx  fp %016lx\n", (unsigned long)ctx->cpu_gprs[28].x, (unsigned long)ctx->fp.x);
    fault_line("    guest memory %llu MiB, failed slab commits %llu (kernel result 0x%llx)\n",
               (unsigned long long)(hz_mman_stats[0] >> 20), (unsigned long long)hz_mman_stats[1],
               (unsigned long long)hz_mman_stats[2]);
    fault_line("*** stopped. Logs are in " HZ_APP "/logs. Press HOME to leave.\n");
    if (s_fault_fd >= 0) fsync(s_fault_fd);
    for (;;) svcSleepThread(1000000000ull);
}

void hz_thread_report(void (*line)(const char *format, ...));
long hz_spu_float_selftest(long vectors, long *checked);
extern long hz_spu_spec_ok;
uint64_t hz_profile_run(const char *path, unsigned seconds, unsigned rate, uintptr_t code_ref,
                        void (*log_clock)(uint64_t pass));
void hz_cpu_log_10s(unsigned seconds, const int busy[4]);   /* hz_cpu_log.c: PS3_HZ_CPU_LOG */
static void log_line(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
}

/* ---- the game thread --------------------------------------------------------------------------- */
static volatile int s_game_done;
static int s_game_result;
static void *game_thread(void *unused)
{
    static char name[] = "Infamous2Recomp", elf[] = HZ_APP "/EBOOT.elf";
    char *argv[] = {name, elf, NULL};
    (void)unused;
    s_game_result = __real_main(2, argv);
    __atomic_store_n(&s_game_done, 1, __ATOMIC_RELEASE);
    return NULL;
}
static long long file_bytes(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (long long)st.st_size : -1;
}


/* Where the limit is, measured instead of assumed (asked for after run 10):
 *  - the CPU clock the console really runs this program at (sys-clk works per title, so "the
 *    overclock is on" may not hold for a forwarder's title id);
 *  - how busy each core really is. The sampling profiler counts a thread as busy when it is
 *    runnable, which says nothing about cores; the kernel's idle tick counters do. Horizon only
 *    answers for the core the caller is on, so this thread visits each allowed core in turn. */
static unsigned module_clock_mhz(PcvModuleId module_id, PcvModule legacy_module)
{
    u32 hz = 0;
    if (R_SUCCEEDED(clkrstInitialize())) {
        ClkrstSession session;
        if (R_SUCCEEDED(clkrstOpenSession(&session, module_id, 3))) {
            const int read_ok = R_SUCCEEDED(clkrstGetClockRate(&session, &hz));
            clkrstCloseSession(&session);
            clkrstExit();
            if (read_ok) return (unsigned)(hz / 1000000u);
        } else {
            clkrstExit();
        }
    }
    hz = 0;
    if (R_SUCCEEDED(pcvInitialize())) {
        if (R_FAILED(pcvGetClockRate(legacy_module, &hz))) hz = 0;
        pcvExit();
    }
    return (unsigned)(hz / 1000000u);
}

static unsigned cpu_mhz(void)
{
    static int state;               /* 0 = not tried, 1 = clkrst, 2 = pcv, -1 = neither */
    static ClkrstSession session;
    u32 hz = 0;
    if (state == 0) {
        if (R_SUCCEEDED(clkrstInitialize()) && R_SUCCEEDED(clkrstOpenSession(&session, PcvModuleId_CpuBus, 3))) state = 1;
        else if (R_SUCCEEDED(pcvInitialize())) state = 2;
        else state = -1;
    }
    if (state == 1 && R_FAILED(clkrstGetClockRate(&session, &hz))) hz = 0;
    if (state == 2 && R_FAILED(pcvGetClockRate(PcvModule_CpuBus, &hz))) hz = 0;
    return (unsigned)(hz / 1000000u);
}
/* The usual 10-second clock report stops while this thread samples L3+R3. */
static void profile_clock(uint64_t pass)
{
    const unsigned begin = (unsigned)(hz_input_stamp() >> 32);
    const uint64_t start = armGetSystemTick();
    const unsigned gpu = module_clock_mhz(PcvModuleId_GPU, PcvModule_GPU);
    const uint64_t elapsed = armTicksToNs(armGetSystemTick() - start);
    const unsigned end = (unsigned)(hz_input_stamp() >> 32);
    fprintf(stderr, "[hz-profile-clock] pass=%llu begin_f=%u end_f=%u gpu_mhz=%u read_us=%llu\n",
            (unsigned long long)pass, begin, end, gpu, (unsigned long long)(elapsed / 1000));
}

static u64 s_idle_ticks[4], s_idle_at[4];
static int s_core_busy[4] = { -1, -1, -1, -1 };     /* percent since the previous call, -1 = unknown */
static void core_usage_sample(void)
{
    for (int core = 0; core < 4; ++core) {
        u64 idle = 0, now;
        s_core_busy[core] = -1;
        if (!(hz_core_mask & (1ull << core))) continue;
        if (R_FAILED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core))) continue;
        now = armGetSystemTick();
        if (R_SUCCEEDED(svcGetInfo(&idle, InfoType_IdleTickCount, INVALID_HANDLE, (u64)-1)) && s_idle_at[core]) {
            const u64 span = now - s_idle_at[core], rested = idle - s_idle_ticks[core];
            s_core_busy[core] = span ? (int)(100 - (rested > span ? span : rested) * 100 / span) : -1;
        }
        s_idle_ticks[core] = idle;
        s_idle_at[core] = now;
    }
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, -2, (u32)hz_core_mask);
}
int __wrap_main(int argc, char **argv)
{
    static const char spinner[] = "|/-\\";
    pthread_attr_t attr;
    pthread_t game;
    PadState pad, pose_pad;
    hz_pad_edges pose_keys={0};
    u64 start, total_memory = 0, used_memory = 0;
    int spu_selftest_failed = 0;
    int from_file, tick = 0, fast_tick = 0, keep_tick = 0, stall_reports = 0;
    int combo_was = 0, report_combos;

    mkdir(HZ_APP, 0777);
    mkdir(HZ_APP "/logs", 0777);
    mkdir(HZ_APP "/shader_cache", 0777);
    /* settings first: whether this is the no-logs variant decides how the streams are set up */
    if (s_env_from_file <= 0) hz_environment_early();   /* again, in case the card was not readable that early */
    from_file = s_env_from_file;
    {
        const char *self = argc > 0 && argv && argv[0] ? argv[0] : "";
        const char *name = strrchr(self, '/');
        name = name ? name + 1 : self;
        s_quiet = strstr(name, "quiet") != NULL || strstr(name, "nolog") != NULL;
        if (getenv("HZ_QUIET")) s_quiet = (int)env_number("HZ_QUIET", 0) != 0;
        if (s_quiet) {
            unsetenv("PS3RECOMP_PLAYLOG"); unsetenv("AUDIO_PEAK");
            /* Both launchers share env.txt; the route probes have no consumer in quiet mode. */
            unsetenv("PS3RECOMP_SHADOW_TIMING");
            unsetenv("PS3RECOMP_ROUTE_TIMING");
            setenv("PS3RECOMP_ENG_TEX_TIMING", "0", 0);
            /* hz-0.169-fp3d review M1: the freeze recorder (hz_tls.c hz_hb_wanted) writes and fsyncs log files whenever
             * PS3_WWS_NATIVE is set; the quiet launcher shares env.txt, so turn it off here (env-quiet.txt may set it back). */
            setenv("PS3_HZ_HEARTBEAT", "0", 1);
            setenv("PS3_HZ_FS_WATCH", "0", 1);   /* hz-0.189 fs watchdog: it writes logs/fs-watch.txt and stall reports */
            s_quiet_env_n = quiet_environment();
        }
    }
    /* The console keeps descriptors 1 and 2; the stdout and stderr STREAMS are pointed at log files
     * on descriptors of their own. Not freopen(): it closes descriptor 1 and the file then gets
     * that number back, so everything written "to the screen" landed in stdout.log and the screen
     * stayed black (console runs 1 and 2, hz-0.1 / hz-0.2). */
    s_text_console_enabled = env_number("HZ_TEXT_CONSOLE", 1) != 0;
    text_console_start();
    s_log_stdout = stdout;
    stream_to_log(stdout, open_log_sink(LOG_OUT, HZ_APP "/logs/stdout.log"));
    stream_to_log(stderr, open_log_sink(LOG_ERR, HZ_APP "/logs/stderr.log"));
    s_fault_fd = open(HZ_APP "/logs/fault.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (!s_quiet) {
        const char *playlog = getenv("PS3RECOMP_PLAYLOG");
        open_log_sink(LOG_PLAY, playlog);
        start_log_writer();
        screen("diagnostic writer %s, stdout %s, stderr %s, playlog %s\n",
               s_writer_started ? "background" : "status fallback",
               s_logs[LOG_OUT] ? "open" : "unavailable", s_logs[LOG_ERR] ? "open" : "unavailable",
               s_logs[LOG_PLAY] ? "open" : "off/unavailable");
        fprintf(stderr, "[hz-log] writer=%s stdout=%d stderr=%d playlog=%d capacity=%u per stream\n",
                s_writer_started ? "background" : "status", !!s_logs[LOG_OUT], !!s_logs[LOG_ERR],
                !!s_logs[LOG_PLAY], HZ_LOG_CAPACITY);
    }
    hz_light_configure(env_number("HZ_LIGHT_WAKE", 0) == 1);
    hz_rsx_ref_configure(env_number("PS3RECOMP_RSX_REF_WAKE", 0) == 1,
                          !s_quiet && env_number("PS3RECOMP_RSX_REF_WAKE_STATS", 0) == 1,
                          env_number("PS3RECOMP_RSX_REF_IDLE", 0) == 1);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    /* any controller id: no REPORT fired in runs 14-23 (hz-0.18 .. hz-0.24) with only player 1 +
     * handheld read here, while the game's SDL input layer sets the controllers up its own way */
    padInitializeAny(&pad);
    padInitializeAny(&pose_pad);
    {   /* HZ_PROFILE_AT=120,300: a REPORT and a 20 s profile at those seconds, no buttons needed */
        const char *at = getenv("HZ_PROFILE_AT");
        while (at && *at && s_profile_at_count < 8) {
            char *end;
            const unsigned long v = strtoul(at, &end, 10);
            if (end == at) break;
            s_profile_at[s_profile_at_count++] = (unsigned)v;
            at = *end ? end + 1 : end;
        }
    }
    report_combos = report_combo_mask();

    hz_mman_commit_cap = env_number("HZ_GUEST_CAP_MB", 1792) << 20;
    /* 8 MiB: the deepest guest thread used 2.4 MiB of host stack in console run 7 (cap was 4) */
    hz_stack_cap_bytes = (size_t)(env_number("HZ_STACK_CAP_MB", 8) << 20);
    hz_core_mode = (int)env_number("HZ_CORE_MODE", 2);
    hz_thread_priority = (int)env_number("HZ_THREAD_PRIORITY", 59);
    hz_affinity_mask = env_number("HZ_AFFINITY_MASK", 0);
    hz_lock_spins = (int)env_number("HZ_LOCK_SPINS", 96);
    hz_lock_yields = (int)env_number("HZ_LOCK_YIELDS", 6);
    svcGetInfo(&hz_core_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    /* Guest ranges that get memory at once (no commit on first touch yet): the executable and its
     * data, the main stack and guest TLS, the lifted firmware, RSX local memory, thread stacks.
     * vm_commit will reuse any slabs already backed at 0x40000000. */
    hz_mman_precommit[0] = (struct hz_precommit_range){0x00000000u, 0x11000000u};
    hz_mman_precommit[1] = (struct hz_precommit_range){0x30000000u, 0x00400000u};
    hz_mman_precommit[2] = (struct hz_precommit_range){0xC0000000u, 0x10000000u};
    hz_mman_precommit[3] = (struct hz_precommit_range){0xD0000000u, 0x02000000u};
    /* the engine's HLE-visible GCM window (cellGcmSys.c ppu_hle_inject_base: labels, control block,
     * offset tables). Console run 1 (hz-0.1) faulted on its first write, at guest 0x20002000. */
    hz_mman_precommit[4] = (struct hz_precommit_range){0x20000000u, 0x00200000u};
    /* Two complete Bertrand routes reached 175 MiB. Keep the rest demand-backed. */
    const char *prime_heap = getenv("HZ_PRIME_GUEST_HEAP");
    if (prime_heap && !strcmp(prime_heap, "1"))
        hz_mman_precommit[5] = (struct hz_precommit_range){0x40000000u, 176u << 20};

    svcGetInfo(&total_memory, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used_memory, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    screen("inFAMOUS 2 port, Switch boot probe " HZ_VERSION "%s\n", s_quiet ? "  [quiet; crash reporting active]" : "  [logging]");
    screen("folder  " HZ_APP "\n");
    screen("memory  %llu MiB for this process, %llu MiB used at start%s\n", (unsigned long long)(total_memory >> 20),
           (unsigned long long)(used_memory >> 20),
           total_memory < 0x60000000ull ? "  <-- APPLET MODE: too little, start through a game title" : "");
    screen("config  %d setting(s) from env.txt, guest cap %llu MiB, stack cap %llu MiB\n", from_file,
           (unsigned long long)(hz_mman_commit_cap >> 20), (unsigned long long)(hz_stack_cap_bytes >> 20));
    if (s_quiet) screen("config  %d setting(s) from env-quiet.txt (no-logs launcher)\n", s_quiet_env_n);
    screen("cores   allowed mask 0x%llx (%d core(s))%s\n", (unsigned long long)hz_core_mask,
           __builtin_popcountll(hz_core_mask), (hz_core_mask & 8) ? ", core 3 unlocked" : ", core 3 not available (no forwarder)");
    fprintf(stderr, "[hz] core mask 0x%llx, core mode %d\n", (unsigned long long)hz_core_mask, hz_core_mode);
    {
        u64 program_id = 0;
        const Result result = svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
        if (R_SUCCEEDED(result))
            fprintf(stderr, "[hz] program id %016llX (sys-clk profile key)\n", (unsigned long long)program_id);
        else
            fprintf(stderr, "[hz] program id unavailable (result=0x%X)\n", (unsigned)result);
    }
    screen("clock   CPU %u MHz at start (1020 = stock, 1785 = sys-clk maximum; read again every 10 s in the log)\n", cpu_mhz());
    screen("EBOOT   %s\n", file_bytes(HZ_APP "/EBOOT.elf") > 0 ? "found" : "MISSING: " HZ_APP "/EBOOT.elf");
    screen("disc    %s\n", file_bytes(HZ_APP "/game/disc/PS3_GAME/PARAM.SFO") > 0 ? "found" : "not on the card (boot stops at the first disc file)");
    text_console_refresh();
    fprintf(stderr, "[hz] " HZ_VERSION " process memory %llu MiB, env.txt settings %d\n",
            (unsigned long long)(total_memory >> 20), from_file);
    /* The SPU float forms of this build against the exact ones, on this CPU (hz_spu_selftest.c).
     * A difference means wrong game arithmetic, so the game is not started on one. */
    {
        long checked = 0;
        const u64 t0 = armGetSystemTick();
        const long bad = hz_spu_float_selftest(env_number("HZ_SPU_SELFTEST_VECTORS", 200000), &checked);
        const unsigned ms = (unsigned)(armTicksToNs(armGetSystemTick() - t0) / 1000000ull);
        screen("spu     float self-test: %ld results checked in %u ms, %ld differ%s\n", checked, ms, bad,
               bad ? "  <-- BUILD IS WRONG, game not started" : " (good)");
        fprintf(stderr, "[hz] spu float self-test: %ld results checked in %u ms, %ld differ, %ld speculative vectors passed their verdict\n", checked, ms, bad, hz_spu_spec_ok);
        text_console_refresh();
        spu_selftest_failed = bad != 0;
    }
    {   /* fp2: spu_shufb's NEON forms against the byte loop (spu_shufb_selftest.h, through hz_spu_selftest.c). A difference
         * in the forms the lifted code runs stops the game; one in a spare form only is reported and the game runs. */
        extern long hz_spu_shufb_check(long* checked, long* spare);
        long checked = 0, spare = 0;
        const u64 t0 = armGetSystemTick();
        const long bad = hz_spu_shufb_check(&checked, &spare);
        const unsigned ms = (unsigned)(armTicksToNs(armGetSystemTick() - t0) / 1000000ull);
        screen("spu     shufb self-test: %ld cases checked in %u ms, %ld differ%s%s\n", checked, ms, bad,
               bad ? "  <-- BUILD IS WRONG, game not started" : " (good)",
               spare ? " (a spare form differs: see the log)" : "");
        text_console_refresh();
        if (bad) spu_selftest_failed = 1;
    }
    {   /* hz-0.32: the NEON vmaddfp / vnmsubfp of ppu_vmx.h against their scalar forms (hz_vmx_selftest.c) */
        extern long hz_vmx_selftest(long vectors, long* checked);
        long checked = 0;
        const u64 t0 = armGetSystemTick();
        const long bad = hz_vmx_selftest(env_number("HZ_VMX_SELFTEST_VECTORS", 250000), &checked);
        const unsigned ms = (unsigned)(armTicksToNs(armGetSystemTick() - t0) / 1000000ull);
        screen("vmx     self-test: %ld lanes checked in %u ms, %ld differ%s\n", checked, ms, bad,
               bad ? "  <-- BUILD IS WRONG, game not started" : " (good)");
        fprintf(stderr, "[hz] vmx self-test: %ld lanes checked in %u ms, %ld differ\n", checked, ms, bad);
        text_console_refresh();
        if (bad) spu_selftest_failed = 1;
    }

    {   /* HZ_PED_DENSITY / HZ_TRAFFIC (fps3 density, hz_density.c): read once, before the guest runs; unset = the game's own limits */
        extern void hz_density_configure(void);
        hz_density_configure();
    }
    /* Both optical fields belong to the same synchronous guest presentation. */
    const int input_async = env_number("PS3RECOMP_VK_PRESENT_ASYNC", 0) ||
                            env_number("PS3RECOMP_VK_THREADED", 0);
    hz_bertrand_configure(s_quiet ? NULL : getenv("HZ_BERTRAND_TIMING"));
    if (hz_bertrand_enabled) fprintf(stderr, "[bertrand] cpu_tick_hz=%llu\n", (unsigned long long)armGetSystemTickFreq());
    hz_action_configure(input_async ? NULL : getenv("HZ_ACTION_REAL"));
    hz_direct_configure(input_async ? NULL : getenv("HZ_ACTION_DIRECT"));
    hz_input_configure(s_quiet || input_async ? NULL : getenv("HZ_INPUT_PROBE"));
    hz_mission_configure(s_quiet || input_async || !hz_input_enabled() ? NULL : getenv("HZ_MISSION_TRACE"));
    hz_anim_configure(s_quiet ? NULL : getenv("HZ_ANIM_CALLS"));
    hz_jump_configure(s_quiet || input_async ? NULL : getenv("HZ_JUMP_TRACE"));
    hz_flow_configure(s_quiet || input_async ? NULL : getenv("HZ_JUMP_FLOW"));
    hz_pose_configure(s_quiet || input_async ? NULL : getenv("HZ_POSE_TRACE"));
    hz_menu_configure(s_quiet || input_async ? NULL : getenv("HZ_MENU_TRACE"));
    hz_pause_configure(s_quiet || input_async ? NULL : getenv("HZ_PAUSE_SCENE"));
    if (hz_anim_detail_enabled || hz_jump_enabled)
        fprintf(stderr, "[hz] animation call timing=%d jump trace=%d\n", hz_anim_detail_enabled, hz_jump_enabled);
    if (!s_quiet) hz_target_configure(getenv("HZ_TARGET_DRAWS"));
    pthread_attr_init(&attr);
    __real_pthread_attr_setstacksize(&attr, (size_t)(env_number("HZ_MAIN_STACK_MB", 16) << 20));
    if (spu_selftest_failed) {
        __atomic_store_n(&s_game_done, 1, __ATOMIC_RELEASE);
        s_game_result = -2;
    } else if (pthread_create(&game, &attr, game_thread, NULL) != 0) {
        screen("could not start the game thread (errno %d)\n", errno);
        __atomic_store_n(&s_game_done, 1, __ATOMIC_RELEASE);
        s_game_result = -1;
    }
    pthread_attr_destroy(&attr);

#ifdef HZ_RENDERER_PGO
    unsigned next_checkpoint = 30;
#endif
#ifdef HZ_PGO2
    hz_pgo2_report();
    const unsigned pgo2_interval = hz_pgo2_interval();
    unsigned pgo2_next = pgo2_interval;
#endif
    start = armGetSystemTick();
    uint64_t loop_slept_tick = 0;
    while (appletMainLoop()) {
        hz_wsi_focus_poll();
        const unsigned seconds = (unsigned)(armTicksToNs(armGetSystemTick() - start) / 1000000000ull);
        int gap_logged = 0;
        {   /* hz-0.136: this loop sleeps 100 ms a pass, so a sleep that ends a second or more late means the whole
             * process was not running: the HOME menu, sleep or an overlay (run105: 8.8 s while Wi-Fi was switched on in
             * Settings looked like a game stall in the log). Say so, so the next one explains itself.
             * hz-0.137 (review): measured from the tick taken just before the sleep, so work inside the loop (a MINUS+PLUS
             * profile, an HZ_TARGET_DRAWS capture, a PGO checkpoint) is never counted as a gap. */
            if (loop_slept_tick && !s_quiet) {
                const unsigned long long gap_ms = (unsigned long long)(armTicksToNs(armGetSystemTick() - loop_slept_tick) / 1000000ull);
                if (gap_ms >= 1000) {
                    fprintf(stderr, "[hz] t=%us the process did not run for %llu ms (HOME menu, sleep or an overlay; not the game)\n",
                            seconds, gap_ms);
                    gap_logged = 1;
                }
            }
        }
#ifdef HZ_RENDERER_PGO
        if (seconds >= next_checkpoint) {
            checkpoint_renderer(seconds);
            next_checkpoint = seconds + 30;
        }
#endif
#ifdef HZ_PGO2
        if (seconds >= pgo2_next) {   /* same cadence and thread as the renderer checkpoint above */
            hz_pgo2_checkpoint(seconds);
            pgo2_next = seconds + pgo2_interval;
        }
#endif
        const int done = __atomic_load_n(&s_game_done, __ATOMIC_ACQUIRE);
        const int request = __atomic_load_n(&hz_screen_request, __ATOMIC_ACQUIRE);
        padUpdate(&pad);
        /* The screen is one window: the text console has it until the renderer opens its surface
         * (hz_window.c asks, this thread lets go), and gets it back when that surface is dropped
         * or the game ends. All console calls stay on this thread. */
        if (request == 1) text_console_stop();
        if ((request == 2 || done) && !s_screen_owned) { text_console_start(); fast_tick = 0; }
        if (request) __atomic_store_n(&hz_screen_request, 0, __ATOMIC_RELEASE);
        if (done && !s_text_console_enabled) break;
        const int fault_status = __atomic_load_n(&s_faulted, __ATOMIC_ACQUIRE);
        if (s_screen_owned && fault_status == HZ_FAULT_READY && (fast_tick++ % 5) == 0) {
            screen("\x1b[11;1H\x1b[J%s\nPress HOME to leave.", s_fault_summary);
            text_console_refresh();
        }
        if (s_screen_owned && fault_status == HZ_RUNNING && (fast_tick++ % 5) == 0) {
            const uint32_t count = __atomic_load_n(&s_ring_count, __ATOMIC_ACQUIRE);
            fflush(stdout); fflush(stderr);
            /* row 11: the status line; rows 13..: the newest lines the game printed */
            screen("\x1b[11;1H%c %02u:%02u  log %llu KiB, %u lines  guest %llu MiB  threads/core %llu %llu %llu %llu  %s\x1b[K",
                   spinner[tick++ & 3], seconds / 60, seconds % 60,
                   (unsigned long long)(__atomic_load_n(&s_log_bytes, __ATOMIC_RELAXED) / 1024), (unsigned)count,
                   (unsigned long long)(hz_mman_stats[0] >> 20), (unsigned long long)hz_core_threads[0],
                   (unsigned long long)hz_core_threads[1], (unsigned long long)hz_core_threads[2],
                   (unsigned long long)hz_core_threads[3], done ? "ENDED" : "running");
            for (uint32_t row = 0; row < HZ_SCREEN_LOG_ROWS; ++row) {
                const uint32_t shown = count < HZ_SCREEN_LOG_ROWS ? count : HZ_SCREEN_LOG_ROWS;
                char line[HZ_RING_WIDTH];
                line[0] = 0;
                if (row < shown) {
                    mutexLock(&s_ring_lock);
                    memcpy(line, s_ring[(count - shown + row) % HZ_RING_LINES], sizeof line);
                    mutexUnlock(&s_ring_lock);
                    line[HZ_SCREEN_COLUMNS] = 0;
                }
                screen("\x1b[%u;1H%s\x1b[K", 13u + row, line);
            }
            if (done) {
                screen("\x1b[45;1Hmain() returned %d (precommit failures %llu, failed slabs %llu). Press + to exit.\x1b[K",
                       s_game_result, (unsigned long long)hz_mman_precommit_failed, (unsigned long long)hz_mman_stats[1]);
                text_console_refresh();
                while (appletMainLoop()) {
                    padUpdate(&pad);
                    if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
                    text_console_refresh();
                    svcSleepThread(50000000ull);
                }
                break;
            }
        }
        if (s_screen_owned) text_console_refresh();
        hz_pose_poll(HZ_APP "/logs");
        hz_target_poll(HZ_APP "/logs", (uintptr_t)&__libnx_exception_handler);
        hz_game_step_patch();
        hz_detail_patch();
        hz_audio_volthresh_patch();
        if (!s_quiet && ++keep_tick % 20 == 0) {
            fflush(stdout); fflush(stderr);
            if (!s_writer_started) flush_logs();
            if (keep_tick % 100 == 0) {
                unsigned long long dropped = 0, errors = 0;
                for (int i = 0; i < LOG_COUNT; ++i) {
                    dropped += hz_log_dropped(log_channel(i));
                    errors += hz_log_errors(log_channel(i));
                }
                fprintf(stderr, "[hz-log] dropped_bytes=%llu io_errors=%llu\n", dropped, errors);
                core_usage_sample();
                fprintf(stderr, "[hz] t=%us CPU %u MHz, cores busy %d%% %d%% %d%% %d%% over the last 10 s\n", seconds, cpu_mhz(),
                        s_core_busy[0], s_core_busy[1], s_core_busy[2], s_core_busy[3]);
                hz_cpu_log_10s(seconds, s_core_busy);
                hz_rsx_ref_report(seconds);
                hz_light_report();
                fprintf(stderr, "[hz-clocks] t=%us GPU %u MHz, memory %u MHz (0=unavailable; read-only)\n", seconds,
                        module_clock_mhz(PcvModuleId_GPU, PcvModule_GPU),
                        module_clock_mhz(PcvModuleId_EMC, PcvModule_EMC));
            }
            if (keep_tick % 100 == 0)
                fprintf(stderr, "[hz] t=%us guest %llu MiB, locks queued %llu, stack clamps %llu, audio: %llu buffers played, %llu frames dropped, %llu append failures; threads %llu made, %llu reaped, %llu failed\n",
                        seconds, (unsigned long long)(hz_mman_stats[0] >> 20), (unsigned long long)hz_lock_queued,
                        (unsigned long long)hz_stack_clamped_count, (unsigned long long)hz_audio_stats[0],
                        (unsigned long long)hz_audio_stats[1], (unsigned long long)hz_audio_stats[2],
                        (unsigned long long)hz_pthread_stats[0], (unsigned long long)hz_pthread_stats[1], (unsigned long long)hz_pthread_stats[2]);
        }
        if (seconds >= 60 && !s_env_report_done) hz_env_report_unread(seconds);
        /* MINUS and PLUS held together (HZ_REPORT_COMBO: or L3 and R3): write where every thread is right now (the "it looks
         * stuck" button; at most 8 reports a run). The quiet-log trigger of hz-0.8 never fired:
         * something always prints. */
        {
            const u64 held = padGetButtons(&pad);
            const int minus_plus_pressed = (report_combos & REPORT_COMBO_MINUS_PLUS) && (held & HidNpadButton_Minus) && (held & HidNpadButton_Plus);
            const int l3_r3_pressed = (report_combos & REPORT_COMBO_L3_R3) && (held & HidNpadButton_StickL) && (held & HidNpadButton_StickR);
            const int combo = minus_plus_pressed || l3_r3_pressed;
            const char *combo_name = minus_plus_pressed ? "MINUS+PLUS" : "L3+R3";
            int timed = 0;
            static u64 seen_logged;
            if (held && !(seen_logged & 1)) {   /* once: proof this loop sees the controller at all */
                seen_logged |= 1;
                fprintf(stderr, "[hz] pad: main loop sees buttons 0x%llx at t=%us\n", (unsigned long long)held, seconds);
            }
            if ((held & HidNpadButton_Minus) && !(seen_logged & 2)) {
                seen_logged |= 2;
                fprintf(stderr, "[hz] pad: MINUS seen at t=%us (held 0x%llx)\n", seconds, (unsigned long long)held);
            }
            for (int k = 0; k < s_profile_at_count; ++k)
                if (s_profile_at[k] && seconds >= s_profile_at[k]) { s_profile_at[k] = 0; timed = 1; }
            /* hz-0.31: a frame stall (no picture presented for HZ_STALL_MS, default 3000; 0 = off) takes
             * a REPORT and a 10 s profile by itself, at most 3 a run: the multi-second freezes of runs 24,
             * 26, 29 and 33 (GCM semaphore given up, SPUs idle) had never been caught with thread stacks. */
            int stalled = 0;
            {
                static uint64_t last_presents, last_change_tick;
                static int stall_reports_taken, stall_ms = -1, armed = 1;
                const uint64_t p = __atomic_load_n(&hz_presents, __ATOMIC_RELAXED);
                const uint64_t now = armGetSystemTick();
                if (stall_ms < 0) stall_ms = (int)env_number("HZ_STALL_MS", 3000);
                if (gap_logged) last_change_tick = now;   /* hz-0.137: a suspended process presented nothing, but that is no stall */
                if (p != last_presents) { last_presents = p; last_change_tick = now; armed = 1; }
                else if (stall_ms > 0 && p > 100 && armed && !done && !s_screen_owned && stall_reports_taken < 3 && hz_wsi_auto_profile_allowed() &&
                         armTicksToNs(now - last_change_tick) >= (uint64_t)stall_ms * 1000000ull) {
                    stalled = 1; armed = 0; ++stall_reports_taken;   /* one report per stall */
                }
            }
            /* A terminal loss is already captured by the WSI report. Keep
             * servicing applet messages instead of sampling a known stall. */
            stalled = stalled && hz_wsi_auto_profile_allowed();
            if (((combo && !combo_was) || timed || stalled) && stall_reports < 8 && !s_quiet) {
                ++stall_reports;
                fprintf(stderr, "[hz] REPORT %d at t=%us (%s): where the threads are (code ref %016lx)\n",
                        stall_reports, seconds, stalled ? "FRAME STALL: no picture for HZ_STALL_MS" : timed ? "HZ_PROFILE_AT" : combo_name,
                        (unsigned long)(uintptr_t)&__libnx_exception_handler);
                hz_thread_report(log_line);
                fflush(stderr); hz_log_flush(s_logs[LOG_ERR]);
                {   /* then 20 s of sampling at 100 Hz (10 s for a stall): where the time goes (tools: hz_profile.py) */
                    char path[96];
                    uint64_t taken;
                    snprintf(path, sizeof path, HZ_APP "/logs/profile-%d.bin", stall_reports);
                    taken = hz_profile_run(path, stalled ? 10 : 20, 100, (uintptr_t)&__libnx_exception_handler,
                                           profile_clock);
                    fprintf(stderr, "[hz] PROFILE %d: %llu samples in %s\n", stall_reports, (unsigned long long)taken, path);
                    fflush(stderr); hz_log_flush(s_logs[LOG_ERR]);
                }
            }
            combo_was = combo;
        }
        loop_slept_tick = armGetSystemTick();
        if (hz_pose_enabled() && !hz_input_paused() && (hz_input_stamp()>>32)) {
            /* Independent libnx observer. The status/REPORT pad keeps its own
             * edge history. Log actual intervals, including scheduler slips. */
            enum { PAD_SAMPLES=10, STATUS_NS=100000000 };
            const u64 faces=HidNpadButton_A|HidNpadButton_B|HidNpadButton_X|HidNpadButton_Y;
            for (unsigned sample=0;sample<PAD_SAMPLES;sample++) {
                uint64_t previous;
                padUpdate(&pose_pad);
                const uint64_t now=hz_input_now_ns();
                const uint64_t rise=hz_pad_rise(&pose_keys,padGetButtons(&pose_pad)&faces,now,&previous);
                if (rise) fprintf(stderr,"[pose-pad] prev=%llu mono=%llu rise=%llx\n",
                        (unsigned long long)previous,(unsigned long long)now,(unsigned long long)rise);
                svcSleepThread(STATUS_NS/PAD_SAMPLES);
            }
        } else {
            pose_keys=(hz_pad_edges){0};
            svcSleepThread(100000000ull);
        }
    }
    fflush(stdout); fflush(stderr);
#ifdef HZ_RENDERER_PGO
    checkpoint_renderer((unsigned)(armTicksToNs(armGetSystemTick() - start) / 1000000000ull));
#endif
#ifdef HZ_PGO2
    hz_pgo2_checkpoint((unsigned)(armTicksToNs(armGetSystemTick() - start) / 1000000000ull));
#endif
    if (!s_quiet) flush_logs();
    text_console_stop();
    return s_game_result;
}
