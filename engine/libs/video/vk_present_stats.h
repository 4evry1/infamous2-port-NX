/*
 * ps3recomp - (fp3) PS3RECOMP_PRESENT_STATS: where the frame's present time goes.
 *
 * Included once by rsx_vulkan_backend.c, after vk_threaded_rec.h. PS3RECOMP_PRESENT_STATS (default 1; 0 = off) prints
 * one stderr line every 10 s. It only reads clocks and adds to counters: nothing it does changes what is drawn,
 * submitted or presented (with =0 every hook below is a branch on one flag).
 *
 * The line has three parts:
 *  - the RSX thread's time inside vk_present_window, per frame: the frame cap's wait, recording the present for the
 *    worker (async present), waiting for the previous present to be submitted, waiting for the other frame slot's
 *    fence (vk_fif_advance), and the rest;
 *  - the swapchain work, per frame, on the thread that made it ("rsx": the synchronous present, "worker": the async
 *    present on the recording thread): the acquire, the queue submit, the real present, and the generated presents of
 *    the LSFG output sequence (their own acquire, copy, submit and present: rsx_present_processor_gen_stats);
 *  - with the recording worker on: the ring's fill (sampled at drains and presents), the time the RSX thread waited
 *    for room (ring full) and for drains, how many drains a frame made, and the worker's busy share of the window.
 *
 * Reading it: with the async present on, "prev-present-wait" is the RSX thread waiting for the worker to get through
 * the acquire, submit and present of the frame before; if it is large the swapchain work is the limit and the worker
 * is its own bottleneck. With it off the same work shows under "rsx".
 */
#ifndef PS3RECOMP_VK_PRESENT_STATS_H
#define PS3RECOMP_VK_PRESENT_STATS_H

/* defined by switch/lsfg/lsfg_processor.cpp (Switch builds); nothing to ask elsewhere */
#ifdef __SWITCH__
extern void rsx_present_processor_gen_stats(uint64_t out[2]) __attribute__((weak));
static inline int vk_ps_gen(uint64_t g[2])
{
    if (!rsx_present_processor_gen_stats) return 0;
    rsx_present_processor_gen_stats(g);
    return 1;
}
#else
static inline int vk_ps_gen(uint64_t g[2]) { (void)g; return 0; }
#endif

enum {
    PS_N_PRESENT, PS_IN_PRESENT, PS_LIMIT, PS_RECORD, PS_FIF,
    PS_ACQ0, PS_SUB0, PS_PRES0, PS_GEN0, PS_NP0,          /* made on the RSX thread */
    PS_ACQ1, PS_SUB1, PS_PRES1, PS_GEN1, PS_NP1,          /* made on the recording worker */
    PS_GEN_N,
    PS_PWAIT, PS_NPWAIT, PS_SYNC, PS_NSYNC, PS_FULL, PS_NFULL, PS_BUSY, PS_FILLSUM, PS_FILLN, PS_NCMD,
    PS_NF
};
static u64 s_ps_v[PS_NF];          /* cumulative, written with relaxed atomics (two threads) */
static u64 s_ps_prev[PS_NF];       /* the values at the last line */
static u64 s_ps_t_last, s_ps_gen_seen;
static int s_ps_on = -1;

static inline int vk_ps_on(void)
{
    if (__builtin_expect(s_ps_on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_PRESENT_STATS");
        s_ps_on = !(e && e[0] == '0');
        if (s_ps_on) fprintf(stderr, "[RSX vulkan] present stats: a line every 10 s (PS3RECOMP_PRESENT_STATS=0 = off)\n");
    }
    return s_ps_on;
}
static inline void vk_ps_add(int field, u64 ns)
{
    if (vk_ps_on()) __atomic_fetch_add(&s_ps_v[field], ns, __ATOMIC_RELAXED);
}
/* an acquire (present = 0) or a present (1) made by the calling thread, `ns` long; a present includes the LSFG
 * generated ones, which the processor times itself: they are split off here */
static void vk_ps_swapchain(int present, u64 ns)
{
    if (!vk_ps_on()) return;
    const int w = t_tq_worker ? 1 : 0;
    if (!present) { __atomic_fetch_add(&s_ps_v[w ? PS_ACQ1 : PS_ACQ0], ns, __ATOMIC_RELAXED); return; }
    u64 gen = 0;
    uint64_t g[2] = { 0, 0 };
    if (vk_ps_gen(g)) {
        gen = g[0] > s_ps_gen_seen ? g[0] - s_ps_gen_seen : 0;   /* only the presenting thread runs here */
        s_ps_gen_seen = g[0];
        __atomic_store_n(&s_ps_v[PS_GEN_N], g[1], __ATOMIC_RELAXED);
    }
    if (gen > ns) gen = ns;
    __atomic_fetch_add(&s_ps_v[w ? PS_PRES1 : PS_PRES0], ns - gen, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_ps_v[w ? PS_GEN1 : PS_GEN0], gen, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_ps_v[w ? PS_NP1 : PS_NP0], 1u, __ATOMIC_RELAXED);
}
static inline void vk_ps_submit(u64 ns) { vk_ps_add(t_tq_worker ? PS_SUB1 : PS_SUB0, ns); }

/* The RSX thread, after each vk_present_window: count it, and print the line when 10 s have passed. */
static void vk_ps_report(u64 now)
{
    u64 c[PS_NF];
    for (int i = 0; i < PS_NF; i++) c[i] = __atomic_load_n(&s_ps_v[i], __ATOMIC_RELAXED);
    c[PS_PWAIT] = s_tq.pwait_ns; c[PS_NPWAIT] = s_tq.n_pwait; c[PS_SYNC] = s_tq.sync_ns; c[PS_NSYNC] = s_tq.n_syncs;
    c[PS_FULL] = s_tq.full_ns; c[PS_NFULL] = s_tq.n_full; c[PS_BUSY] = s_tq.busy_ns;
    c[PS_FILLSUM] = s_tq.fill_sum; c[PS_FILLN] = s_tq.fill_n; c[PS_NCMD] = s_tq.n_cmds;
    const u64 dt = now - s_ps_t_last;
    #define D(i) ((double)(c[i] - s_ps_prev[i]))
    const double n = D(PS_N_PRESENT) > 0.0 ? D(PS_N_PRESENT) : 1.0;
    const double ms = 1e-6;
    const double in_p = D(PS_IN_PRESENT) / n * ms, lim = D(PS_LIMIT) / n * ms, rec = D(PS_RECORD) / n * ms,
                 wait = D(PS_PWAIT) / n * ms, fif = D(PS_FIF) / n * ms;
    double rest = in_p - lim - rec - wait - fif;
    if (rest < 0.0) rest = 0.0;
    fprintf(stderr, "[present-stats] %.1f s, %.0f frames (%.2f fps), async present %s: rsx thread in present %.2f ms/frame"
            " = cap-wait %.2f + record %.2f + prev-present-wait %.2f + slot-wait %.2f + rest %.2f;",
            (double)dt * 1e-9, D(PS_N_PRESENT), D(PS_N_PRESENT) * 1e9 / (double)(dt ? dt : 1u),
            (s_tq.running && s_tq_pres_sent) ? "on" : "off", in_p, lim, rec, wait, fif, rest);
    for (int t = 0; t < 2; t++) {
        const int a = t ? PS_ACQ1 : PS_ACQ0;       /* ACQ, SUB, PRES, GEN, NP follow each other */
        const double np = D(a + 4) > 0.0 ? D(a + 4) : 1.0;
        if (D(a) == 0.0 && D(a + 1) == 0.0 && D(a + 2) == 0.0 && D(a + 4) == 0.0) continue;
        fprintf(stderr, " on %s per present: acquire %.2f + submit %.2f + present %.2f + generated %.2f ms;",
                t ? "worker" : "rsx", D(a) / np * ms, D(a + 1) / np * ms, D(a + 2) / np * ms, D(a + 3) / np * ms);
    }
    if (c[PS_GEN_N]) fprintf(stderr, " generated presents so far %llu;", (unsigned long long)c[PS_GEN_N]);
    if (s_tq.running) {
        const double nf = D(PS_FILLN) > 0.0 ? D(PS_FILLN) : 1.0;
        fprintf(stderr, " ring %u MB: fill avg %.0f KB max %.0f KB, full-stalls %.0f (%.2f ms/frame), drains %.1f/frame (%.2f ms/frame),"
                " worker busy %.0f%%, %.0f records/frame",
                s_tq.bytes >> 20, D(PS_FILLSUM) / nf / 1024.0, (double)s_tq.fill_max / 1024.0, D(PS_NFULL),
                D(PS_FULL) / n * ms, D(PS_NSYNC) / n, D(PS_SYNC) / n * ms,
                100.0 * D(PS_BUSY) / (double)(dt ? dt : 1u), D(PS_NCMD) / n);
        s_tq.fill_max = 0;
    }
    fprintf(stderr, "\n");
    #undef D
    for (int i = 0; i < PS_NF; i++) s_ps_prev[i] = c[i];
    s_ps_t_last = now;
}
/* one vk_present_window call took `ns` (it ended at `now`) */
static void vk_ps_present_done(u64 ns, u64 now)
{
    if (!vk_ps_on()) return;
    __atomic_fetch_add(&s_ps_v[PS_N_PRESENT], 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_ps_v[PS_IN_PRESENT], ns, __ATOMIC_RELAXED);
    if (s_tq.running) tq_note_fill();
    if (!s_ps_t_last) { s_ps_t_last = now; return; }
    if (now - s_ps_t_last >= 10000000000ull) vk_ps_report(now);
}

#endif /* PS3RECOMP_VK_PRESENT_STATS_H */
