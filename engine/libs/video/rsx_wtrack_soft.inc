/* rsx_wtrack_soft.inc -- (rhash) software write stamps, the non-Windows form of rsx_wtrack.
 * Included by rsx_wtrack.c where the page-protection tracker (VirtualProtect + VEH) does not exist.
 *
 * A page-protection tracker faults on every first write to a protected page: too dear on Horizon. Here the
 * writers say what they wrote instead (rsx_wt_note_write): the SPU PUT hook, the kernel-side file reads
 * (g_vm_host_io_hook), the RSX's own transfers and write-backs. Per 4 KB guest page:
 *   armed  1 = an engine cache entry watches the page and nothing has written it since;
 *   ver    bumped by the first write after the page was armed.
 * The protocol is the page-protection one with the fault replaced by the writer's note:
 *   arm   (RSX thread): set armed, full fence, read the versions, THEN hash the bytes;
 *   note  (any writer): bytes stored, full fence, then for each page: if armed, clear it and bump the version;
 *   query (RSX thread): clean = every page still armed and the version sum equal to the one stored at arm time.
 * The two fences make arm and note a Dekker pair: either the writer sees the page armed (and bumps), or the
 * arming thread's hash reads the writer's bytes. A note racing an arm can only make a query say "not clean".
 *
 * NOT seen: stores by the PPU (lifted code) and by natives that write guest memory without a note. PS3RECOMP_WTRACK=2
 * (shadow) measures them: it tracks AND hashes, and every entry the stamps called clean whose bytes had changed is
 * a missed write (printed, counted by kind). Only =1 trusts the stamps.
 *
 * PS3RECOMP_WTRACK: 0 = off (default here), 1 = on, 2 = shadow.
 *
 * (texstamps) PS3RECOMP_ENG_TEX_STAMPS: 0 = off (default), 1 = on, 2 = shadow. Keeps the same stamps for the texture
 * cache alone: g_rsx_wt_mode stays the PS3RECOMP_WTRACK value, so the vertex, index, pair and delta consumers stay off.
 * Threads: the writers (SPU pool threads through the PUT hook, file reads on the PPU/IO threads, the RSX thread's own
 * transfers) only note; the RSX thread alone arms, queries, distrusts and counts. A page the engine found written by a
 * writer the stamps do not see is "distrusted": it is never armed again, so every entry over it is hashed as before. */

#include <sched.h>
#include <time.h>

#define WTS_SHIFT 12u
#define WTS_PAGES (1u << (32u - WTS_SHIFT))     /* the 4 GB guest space */

int g_rsx_wt_mode = -1;
int g_rsx_wt_on;
int g_rsx_wt_tex_mode;
int g_rsx_wt_vtx_mode;
uint64_t g_rsx_wt_tc[RSX_WT_TC_N];

static uint8_t*  s_armed;
static uint32_t* s_ver;
static uint8_t*  s_distrust;                    /* one bit a page */
/* Geometry pages use one atomic word so a noted write cannot expose a
 * temporarily clean page between clearing an armed bit and bumping a stamp. */
static uint64_t* s_geometry_version;
#define WTS_GEOMETRY_DISTRUSTED UINT64_MAX
static uint64_t  s_distrusted_pages;
static rsx_wt_tc_mark s_wtrack_mark;
static void (*s_prev_io_hook)(uint32_t, uint32_t, int);
static uint64_t s_arms, s_arm_pages, s_queries, s_clean, s_ios, s_misses, s_verified, s_declined;
static uint64_t s_miss_kind[3];                 /* texture, vertices, indices */
static uint64_t s_bumps, s_notes;                /* writer side: atomics */
static __thread uint32_t t_notes;

static void wts_io_hook(uint32_t ea, uint32_t len, int end)
{
    if (end) { rsx_wt_note_write_slow(ea, len); __atomic_fetch_add(&s_ios, 1u, __ATOMIC_RELAXED); }
    if (s_prev_io_hook) s_prev_io_hook(ea, len, end);
}

static int s_wt_init_owner;                      /* fp2 (review finding 4): 1 once a thread has taken the initialisation */

int rsx_wt_mode_init(void)
{
    int m = __atomic_load_n(&g_rsx_wt_mode, __ATOMIC_ACQUIRE);
    if (m >= 0) return m;
    /* One thread initialises (allocates, installs the file-read hook, prints); any other arriving meanwhile waits for
     * the mode it sets. Without this two threads could allocate twice and chain wts_io_hook to itself. */
    int expect = 0;
    if (!__atomic_compare_exchange_n(&s_wt_init_owner, &expect, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        /* sched_yield only yields to threads of the same priority on this core: after a few hundred, sleep 50 us, so an
         * owner of a lower priority on this core still runs (fp2 review MINOR-6) */
        for (unsigned spins = 0; (m = __atomic_load_n(&g_rsx_wt_mode, __ATOMIC_ACQUIRE)) < 0; spins++) {
            if (spins < 256) sched_yield();
            else { const struct timespec ts = { 0, 50000 }; nanosleep(&ts, NULL); }
        }
        return m;
    }
    const char* e = getenv("PS3RECOMP_WTRACK");
    m = e && *e ? atoi(e) : 0;
    if (m < 0 || m > 2) m = 0;
    const char* te = getenv("PS3RECOMP_ENG_TEX_STAMPS");   /* (texstamps) */
    int t = te && *te ? atoi(te) : 0;
    if (t < 0 || t > 2) t = 0;
    const char* ve = getenv("PS3RECOMP_ENG_VTX_STAMPS");
    /* Whole-renderer tracking owns these decisions when it is configured. */
    int v = !m && ve && (ve[0] == '1' || ve[0] == '2') && !ve[1] ? ve[0] - '0' : 0;
    const char* edge = getenv("PS3_EDGE_PROBE");
    const char* edge_memo = getenv("PS3_EDGE_DEC_MEMO");
    if (vm_base && (v || (edge && edge[0] == '1' && !edge[1]) ||
                    (edge_memo && edge_memo[0] == '4' && !edge_memo[1])))
        s_geometry_version = (uint64_t*)calloc(WTS_PAGES, sizeof *s_geometry_version);
    if (!s_geometry_version) v = 0;
    if ((m || t) && vm_base) {
        s_armed = (uint8_t*)calloc(WTS_PAGES, 1);
        s_ver = (uint32_t*)calloc(WTS_PAGES, 4);
        s_distrust = (uint8_t*)calloc(WTS_PAGES / 8u, 1);
        if (!s_armed || !s_ver || !s_distrust) { free(s_armed); free(s_ver); free(s_distrust); s_armed = NULL; s_ver = NULL; s_distrust = NULL; m = t = 0; }
    } else m = t = 0;
    fprintf(stderr, "[wtrack] software write stamps (PS3RECOMP_WTRACK): %s%s\n",
            m == 2 ? "SHADOW (stamp AND hash, report every missed write)" : m ? "on" : "off",
            m ? " -- writers noted: SPU PUT, kernel file reads, RSX transfers; not seen: PPU stores, natives" : "");
    if (t)
        fprintf(stderr, "[wtrack] texture stamps (PS3RECOMP_ENG_TEX_STAMPS): %s%s\n",
                t == 2 ? "SHADOW (decide from the stamps and the sentinel, act on the hash, count every disagreement)" : "on",
                m ? " -- ignored: PS3RECOMP_WTRACK is set" : "");
    if (v)
        fprintf(stderr, "[vtx-stamps] PS3RECOMP_ENG_VTX_STAMPS=%d: %s\n", v,
                v == 2 ? "shadow, full hashes decide" : "stamp hits may skip hashing");
    if (m || t || s_geometry_version) {
        void (*const prev)(uint32_t, uint32_t, int) = __atomic_load_n(&g_vm_host_io_hook, __ATOMIC_ACQUIRE);
        s_prev_io_hook = prev == wts_io_hook ? NULL : prev;   /* never chain to itself */
        __atomic_store_n(&g_vm_host_io_hook, wts_io_hook, __ATOMIC_RELEASE);
        __atomic_store_n(&g_rsx_wt_on, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_rsx_wt_tex_mode, t, __ATOMIC_RELAXED);   /* before the release store that ends the initialisation */
    __atomic_store_n(&g_rsx_wt_vtx_mode, v, __ATOMIC_RELAXED);
    __atomic_store_n(&g_rsx_wt_mode, m, __ATOMIC_RELEASE);
    return m;
}

int rsx_wt_tracking_active(void)
{
    if (__atomic_load_n(&g_rsx_wt_mode, __ATOMIC_ACQUIRE) < 0) rsx_wt_mode_init();
    return __atomic_load_n(&g_rsx_wt_on, __ATOMIC_ACQUIRE);
}

static void wts_geometry_note(uint32_t first, uint32_t last)
{
    for (uint32_t page = first; page <= last; ++page) {
        uint64_t version = __atomic_load_n(&s_geometry_version[page], __ATOMIC_RELAXED);
        while (version && version != WTS_GEOMETRY_DISTRUSTED &&
               !__atomic_compare_exchange_n(&s_geometry_version[page], &version, version + 1,
                                            1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    }
}

/* (any thread) bytes [ea, ea+len) of guest memory were just written. */
void rsx_wt_note_write_slow(uint32_t ea, uint32_t len)
{
    if (!len || !__atomic_load_n(&g_rsx_wt_on, __ATOMIC_ACQUIRE)) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);        /* the stores first, then the armed flags */
    const uint64_t last = (uint64_t)ea + len - 1u;
    const uint32_t p0 = ea >> WTS_SHIFT, p1 = last >> 32 ? WTS_PAGES - 1u : (uint32_t)(last >> WTS_SHIFT);
    if (s_geometry_version) wts_geometry_note(p0, p1);
    if (!s_armed) return;
    uint32_t hit = 0;
    for (uint32_t P = p0; P <= p1; P++) {
        if (__atomic_load_n(&s_armed[P], __ATOMIC_RELAXED) &&
            __atomic_exchange_n(&s_armed[P], 0, __ATOMIC_ACQ_REL)) {
            __atomic_add_fetch(&s_ver[P], 1u, __ATOMIC_RELEASE);
            hit++;
        }
    }
    if (hit) __atomic_fetch_add(&s_bumps, hit, __ATOMIC_RELAXED);
    if ((++t_notes & 4095u) == 0) __atomic_fetch_add(&s_notes, 4096u, __ATOMIC_RELAXED);
}

static inline int wts_range(const void* p, size_t n, uint32_t* p0, uint32_t* p1)
{
    if (!n || !vm_base) return 0;
    const uintptr_t a = (uintptr_t)p, base = (uintptr_t)vm_base;
    if (a < base) return 0;
    const uint64_t offset = a - base, limit = (uint64_t)WTS_PAGES << WTS_SHIFT;
    if (offset >= limit || n > limit - offset) return 0;
    *p0 = (uint32_t)(offset >> WTS_SHIFT);
    *p1 = (uint32_t)((offset + n - 1u) >> WTS_SHIFT);
    return 1;
}

static int wts_geometry_range(const void* p, size_t n, uint32_t* first, uint32_t* last)
{
    return __atomic_load_n(&g_rsx_wt_on, __ATOMIC_ACQUIRE) && s_geometry_version &&
           wts_range(p, n, first, last);
}

int rsx_wt_geometry_query(const void* p, size_t n, uint64_t* stamp)
{
    uint32_t first, last;
    if (!wts_geometry_range(p, n, &first, &last)) return 0;
    uint64_t total = 0;
    for (uint32_t page = first; page <= last; ++page) {
        const uint64_t version = __atomic_load_n(&s_geometry_version[page], __ATOMIC_ACQUIRE);
        if (!version || version == WTS_GEOMETRY_DISTRUSTED) return 0;
        total += version;
    }
    *stamp += total;
    return 1;
}

int rsx_wt_geometry_arm(const void* p, size_t n, uint64_t* stamp)
{
    uint32_t first, last;
    if (!wts_geometry_range(p, n, &first, &last)) return 0;
    for (uint32_t page = first; page <= last; ++page) {
        uint64_t version = __atomic_load_n(&s_geometry_version[page], __ATOMIC_RELAXED);
        if (version == WTS_GEOMETRY_DISTRUSTED) return 0;
        if (!version)
            __atomic_compare_exchange_n(&s_geometry_version[page], &version, 1, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return rsx_wt_geometry_query(p, n, stamp);
}

void rsx_wt_geometry_distrust(const void* p, size_t n)
{
    uint32_t first, last;
    if (!wts_geometry_range(p, n, &first, &last)) return;
    for (uint32_t page = first; page <= last; ++page)
        __atomic_store_n(&s_geometry_version[page], WTS_GEOMETRY_DISTRUSTED, __ATOMIC_RELEASE);
}

int rsx_wt_geometry_arm_guest(uint32_t ea, size_t n, uint64_t* stamp)
{
    if (!ea || !vm_base) return 0;
    return rsx_wt_geometry_arm((const void*)((uintptr_t)vm_base + ea), n, stamp);
}

int rsx_wt_geometry_query_guest(uint32_t ea, size_t n, uint64_t* stamp)
{
    if (!ea || !vm_base) return 0;
    return rsx_wt_geometry_query((const void*)((uintptr_t)vm_base + ea), n, stamp);
}

int rsx_wt_query(const void* p, size_t n, uint64_t* stamp)
{
    uint32_t p0, p1;
    s_queries++;
    if (!__atomic_load_n(&g_rsx_wt_on, __ATOMIC_ACQUIRE) || !s_armed || !wts_range(p, n, &p0, &p1)) return 0;   /* acquire: s_armed / s_ver */
    uint64_t s = 0;
    for (uint32_t P = p0; P <= p1; P++) {
        if (!__atomic_load_n(&s_armed[P], __ATOMIC_ACQUIRE)) return 0;
        s += __atomic_load_n(&s_ver[P], __ATOMIC_ACQUIRE);
    }
    *stamp += s;
    s_clean++;
    return 1;
}

int rsx_wt_arm(const void* p, size_t n, uint64_t* stamp)
{
    uint32_t p0, p1;
    if (!__atomic_load_n(&g_rsx_wt_on, __ATOMIC_ACQUIRE) || !s_armed || !wts_range(p, n, &p0, &p1)) { s_declined++; return 0; }
    for (uint32_t P = p0; P <= p1; P++)             /* (texstamps) a page a writer we do not see wrote: never armed again */
        if ((__atomic_load_n(&s_distrust[P >> 3], __ATOMIC_RELAXED) >> (P & 7u)) & 1u) { s_declined++; return 0; }
    s_arms++;
    for (uint32_t P = p0; P <= p1; P++)
        if (!__atomic_load_n(&s_armed[P], __ATOMIC_RELAXED)) { __atomic_store_n(&s_armed[P], 1, __ATOMIC_RELAXED); s_arm_pages++; }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);        /* the flags first, then the versions, then the caller hashes */
    uint64_t s = 0;
    for (uint32_t P = p0; P <= p1; P++) s += __atomic_load_n(&s_ver[P], __ATOMIC_ACQUIRE);
    *stamp += s;
    return 1;
}

/* (RSX thread) [p, p+n) was found rewritten by a writer that never noted it: refuse to arm those pages again, and
 * make every entry that watches them unclean now (the armed flag goes, as a note does it). */
void rsx_wt_distrust(const void* p, size_t n)
{
    uint32_t p0, p1;
    if (!__atomic_load_n(&g_rsx_wt_on, __ATOMIC_ACQUIRE) || !s_armed || !wts_range(p, n, &p0, &p1)) return;
    for (uint32_t P = p0; P <= p1; P++) {
        const uint8_t bit = (uint8_t)(1u << (P & 7u));
        if (!(__atomic_fetch_or(&s_distrust[P >> 3], bit, __ATOMIC_RELAXED) & bit)) s_distrusted_pages++;
        if (__atomic_exchange_n(&s_armed[P], 0, __ATOMIC_ACQ_REL)) __atomic_add_fetch(&s_ver[P], 1u, __ATOMIC_RELEASE);
    }
}

/* Kernel-side writes: the page-protection tracker pins pages around them; stamps need only the note after. */
void rsx_wt_host_io_begin(uint32_t ea, uint32_t len) { (void)ea; (void)len; }
void rsx_wt_host_io_end(uint32_t ea, uint32_t len) { rsx_wt_note_write_slow(ea, len); }

static uint64_t wts_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* The presented frame; every 10 s the stats line. */
void rsx_wt_frame(uint32_t frame)
{
    if (!__atomic_load_n(&g_rsx_wt_on, __ATOMIC_ACQUIRE) || !s_armed) return;
    static uint64_t t0, a0, ap0, q0, c0, b0, n0, i0, v0, d0; static uint32_t f0; static uint64_t m0;
    const uint64_t now = wts_ms();
    if (!t0) { t0 = now; f0 = frame; return; }
    if (now - t0 < 10000u) return;
    const uint64_t bumps = __atomic_load_n(&s_bumps, __ATOMIC_RELAXED), notes = __atomic_load_n(&s_notes, __ATOMIC_RELAXED),
                   ios = __atomic_load_n(&s_ios, __ATOMIC_RELAXED);
    const uint32_t df = frame - f0 ? frame - f0 : 1u;
    char tex[512];
    rsx_wt_tex_stats_text(tex, sizeof tex, frame, &s_wtrack_mark);
    const int tex_only = g_rsx_wt_mode <= 0;
    fprintf(stderr, "[wtrack] %s%s: %u frames in %llu ms; arms %llu (%llu pages), declined %llu, queries %llu clean %llu (%.1f%%); "
            "writer notes ~%llu, of which %llu hit an armed page, file reads %llu; shadow: %llu verified, %llu MISSED "
            "(texture %llu, vertices %llu, indices %llu)%s\n",
            (tex_only ? g_rsx_wt_tex_mode : g_rsx_wt_mode) == 2 ? "SHADOW" : "on", tex_only ? " (texture stamps only)" : "",
            (unsigned)df, (unsigned long long)(now - t0),
            (unsigned long long)(s_arms - a0), (unsigned long long)(s_arm_pages - ap0), (unsigned long long)(s_declined - d0),
            (unsigned long long)(s_queries - q0), (unsigned long long)(s_clean - c0),
            s_queries - q0 ? 100.0 * (double)(s_clean - c0) / (double)(s_queries - q0) : 0.0,
            (unsigned long long)(notes - n0), (unsigned long long)(bumps - b0), (unsigned long long)(ios - i0),
            (unsigned long long)(s_verified - v0), (unsigned long long)(s_misses - m0),
            (unsigned long long)s_miss_kind[0], (unsigned long long)s_miss_kind[1], (unsigned long long)s_miss_kind[2], tex);
    t0 = now; f0 = frame; a0 = s_arms; ap0 = s_arm_pages; q0 = s_queries; c0 = s_clean; b0 = bumps; n0 = notes; i0 = ios;
    v0 = s_verified; d0 = s_declined; m0 = s_misses;
}

void rsx_wt_note_verified(void) { s_verified++; }

/* (texstamps) the texture counters since *mark, per frame, for the [vram] and [wtrack] lines. Empty unless the texture
 * stamps are the ones in use (PS3RECOMP_ENG_TEX_STAMPS non-zero and PS3RECOMP_WTRACK off). RSX thread only. */
void rsx_wt_tex_stats_text(char* buf, size_t cap, uint32_t frame, rsx_wt_tc_mark* mark)
{
    if (!cap) return;
    buf[0] = 0;
    const int tm = __atomic_load_n(&g_rsx_wt_tex_mode, __ATOMIC_RELAXED);
    if (tm <= 0 || __atomic_load_n(&g_rsx_wt_mode, __ATOMIC_ACQUIRE) > 0) return;
    uint64_t d[RSX_WT_TC_N];
    for (int i = 0; i < RSX_WT_TC_N; i++) { d[i] = g_rsx_wt_tc[i] - mark->c[i]; mark->c[i] = g_rsx_wt_tc[i]; }
    const double f = frame - mark->frame ? (double)(frame - mark->frame) : 1.0;
    mark->frame = frame;
    snprintf(buf, cap, "; texture stamps %s: clean %.0f/frame, sentinel %.1f KB/frame (sparse hash skipped %.1f KB/frame), "
             "audits %.1f/frame (%.2f MB/frame), dirty %.1f/frame, resting %.1f/frame (%llu entered), unseen %llu, "
             "stale if skipped %llu, distrusted pages %llu",
             tm == 2 ? "SHADOW" : "on", (double)d[RSX_WT_TC_CLEAN] / f, (double)d[RSX_WT_TC_SENTINEL] / 1024.0 / f,
             (double)d[RSX_WT_TC_SPARSE_SKIPPED] / 1024.0 / f, (double)d[RSX_WT_TC_AUDITS] / f,
             (double)d[RSX_WT_TC_AUDIT_BYTES] / 1048576.0 / f, (double)d[RSX_WT_TC_DIRTY] / f, (double)d[RSX_WT_TC_RESTING] / f,
             (unsigned long long)d[RSX_WT_TC_REST_ENTERED], (unsigned long long)d[RSX_WT_TC_UNSEEN],
             (unsigned long long)d[RSX_WT_TC_STALE_IF_SKIPPED], (unsigned long long)s_distrusted_pages);
}

void rsx_wt_report_miss(const char* what, const void* p, size_t n)
{
    const uint64_t k = ++s_misses;
    s_miss_kind[what && what[0] == 't' ? 0 : what && what[0] == 'v' ? 1 : 2]++;
    if (k <= 64u)
        fprintf(stderr, "[wtrack] MISSED WRITE #%llu: %s at guest 0x%08X (+%zu bytes) called clean but its bytes changed "
                "(a writer the stamps do not see)\n", (unsigned long long)k, what, (unsigned)((const uint8_t*)p - vm_base), n);
}

/* Totals for tests. */
void rsx_wt_report(const char* tag)
{
    if (!__atomic_load_n(&g_rsx_wt_on, __ATOMIC_ACQUIRE)) return;
    fprintf(stderr, "[wtrack] totals (%s): mode %d, arms %llu (%llu pages), declined %llu, queries %llu, clean %llu, writer notes ~%llu, "
            "armed pages hit %llu, file reads %llu, verified %llu, MISSED %llu (texture %llu, vertices %llu, indices %llu)\n",
            tag ? tag : "", g_rsx_wt_mode, (unsigned long long)s_arms, (unsigned long long)s_arm_pages, (unsigned long long)s_declined,
            (unsigned long long)s_queries, (unsigned long long)s_clean, (unsigned long long)s_notes, (unsigned long long)s_bumps,
            (unsigned long long)s_ios, (unsigned long long)s_verified, (unsigned long long)s_misses,
            (unsigned long long)s_miss_kind[0], (unsigned long long)s_miss_kind[1], (unsigned long long)s_miss_kind[2]);
    if (g_rsx_wt_tex_mode > 0) {
        const uint64_t* c = g_rsx_wt_tc;
        fprintf(stderr, "[wtrack] texture stamps totals (%s): mode %d, clean %llu, sparse skipped %llu B, sentinel %llu B, audits %llu "
                "(%llu B), dirty %llu, resting %llu, rest entered %llu, unseen %llu, stale if skipped %llu, distrusted pages %llu\n",
                tag ? tag : "", g_rsx_wt_tex_mode, (unsigned long long)c[RSX_WT_TC_CLEAN], (unsigned long long)c[RSX_WT_TC_SPARSE_SKIPPED],
                (unsigned long long)c[RSX_WT_TC_SENTINEL], (unsigned long long)c[RSX_WT_TC_AUDITS], (unsigned long long)c[RSX_WT_TC_AUDIT_BYTES],
                (unsigned long long)c[RSX_WT_TC_DIRTY], (unsigned long long)c[RSX_WT_TC_RESTING], (unsigned long long)c[RSX_WT_TC_REST_ENTERED],
                (unsigned long long)c[RSX_WT_TC_UNSEEN], (unsigned long long)c[RSX_WT_TC_STALE_IF_SKIPPED], (unsigned long long)s_distrusted_pages);
    }
}
