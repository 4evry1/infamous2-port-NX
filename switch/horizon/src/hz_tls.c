/* Horizon layer: thread-local storage for the clang-compiled objects, and host stack sizes.
 *
 * devkitA64's GCC reads the thread pointer through __aarch64_read_tp() (-mtp=soft), which libnx
 * answers from its per-thread block behind TPIDRRO_EL0. clang has no such mode: its code reads
 * TPIDR_EL0 directly. Horizon leaves TPIDR_EL0 to the program and keeps it per thread, so every
 * thread sets it once, before any clang-compiled code runs, to the value libnx would have given.
 * The TLS layout itself (16-byte TCB, then the module's block) is the linker's and is the same
 * for both compilers.
 *
 * Every thread is caught at libnx's threadCreate (linked with --wrap=threadCreate): newlib's
 * pthread_create and SDL both come through it. The main thread is set in a constructor that
 * runs before the other static constructors. */
#include <switch.h>
#include <errno.h>
#include <fcntl.h>
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "hz_place_table.h"
#include "hz_prof_chain.h"
#include "hz_wsi_diag.h"
#include "hz_mission.inc"

void *__aarch64_read_tp(void);

static inline void hz_tls_adopt(void)
{
    const uintptr_t tp = (uintptr_t)__aarch64_read_tp();
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(tp));
}
__attribute__((constructor(101))) static void hz_tls_main_thread(void) { hz_tls_adopt(); }

typedef struct hz_thread_start { ThreadFunc entry; void *arg; } hz_thread_start;
static void hz_thread_entry(void *raw)
{
    const hz_thread_start start = *(hz_thread_start *)raw;
    free(raw);
    hz_tls_adopt();
    start.entry(start.arg);
}
Result __real_threadCreate(Thread *t, ThreadFunc entry, void *arg, void *stack_mem, size_t stack_sz, int prio, int cpuid);
/* Cores. A thread created with "the default core" (-2, what newlib's pthread_create passes) runs
 * on the process's one default core and stays there: every guest thread, SPU thread and the RSX
 * thread would share a single A57. Such threads are handed out round-robin over the cores this
 * process is allowed (3 from the homebrew menu, 4 through a forwarder that unlocks core 3).
 * hz_core_mode: 1 = round-robin (default), 0 = leave libnx's default. */
int hz_core_mode = 2;
uint64_t hz_core_mask;          /* the allowed cores, for the status screen */
uint64_t hz_core_threads[4];    /* threads started per core */
static int hz_next_core(void)
{
    static uint32_t counter;
    u64 mask = 0;
    int cores[4], count = 0;
    if (R_FAILED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || !mask) return -2;
    hz_core_mask = mask;
    for (int core = 0; core < 4; ++core) if (mask & (1ull << core)) cores[count++] = core;
    if (!count) return -2;
    return cores[__atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED) % (uint32_t)count];
}
/* Scheduling, as measured on this console by the inFAMOUS 1 runtime (its Decisions 80-89):
 *   - Horizon time-slices threads only at priority 59, and only on cores 0-2. At any other
 *     priority a thread keeps its core until it blocks, so the engine's spin waits (written for
 *     "some other core will run the thread I wait for") stall whole cores when there are more
 *     runnable threads than cores. The game has about 30.
 *   - a thread pinned to one core cannot use another that is idle.
 * hz_core_mode 2 (default): every default-core thread gets priority hz_thread_priority (59), a
 * preferred core dealt round-robin over the time-sliced cores, and leave to run on any allowed
 * core (hz_affinity_mask, 0 = all the process may use; core 3 comes with a forwarder).
 * hz_core_mode 1: pinned round-robin over the allowed cores, priority untouched (hz-0.3..0.7).
 * hz_core_mode 0: libnx's default. */
enum { HZ_THREAD_SLOTS = 160 };
static Handle hz_thread_handles[HZ_THREAD_SLOTS];
static uintptr_t hz_thread_entries[HZ_THREAD_SLOTS];
static uint32_t hz_thread_count;
/* A short label per remembered thread (guest thread or SPU group name, else its role), so a
 * profile's per-thread CPU report can say whose time it was. Set by the thread itself. */
enum { HZ_THREAD_LABEL = 32 };
static char hz_thread_labels[HZ_THREAD_SLOTS][HZ_THREAD_LABEL];
/* The stack range of every remembered thread (libnx's mirror of its stack memory, the addresses its sp runs in), so the profile's
 * frame-record walk only reads inside the sampled thread's own stack. 0 = not known. Written once, by __wrap_threadCreate. */
static uintptr_t hz_thread_stack_low[HZ_THREAD_SLOTS], hz_thread_stack_high[HZ_THREAD_SLOTS];
static void hz_thread_label_self(const char *label, int replace)
{
    const Handle self = threadGetCurHandle();
    const uint32_t count = hz_thread_count < HZ_THREAD_SLOTS ? hz_thread_count : HZ_THREAD_SLOTS;
    if (!label || !*label) return;
    for (uint32_t i = 0; i < count; ++i)
        if (hz_thread_handles[i] == self) {
            if (replace || !hz_thread_labels[i][0])
                snprintf(hz_thread_labels[i], HZ_THREAD_LABEL, "%s", label);
            return;
        }
}
/* The class of each remembered thread for the 10 s CPU line (hz_cpu_log.c, PS3_HZ_CPU_LOG): MAIN, RSX, SPU workers, the audio SPU
 * group, AK ... Set by the thread itself, from its placement role and from the name the engine gives it. Reading it changes nothing. */
static uint8_t hz_thread_cls[HZ_THREAD_SLOTS];
static int hz_thread_slot_self(void)
{
    const Handle self = threadGetCurHandle();
    const uint32_t count = hz_thread_count < HZ_THREAD_SLOTS ? hz_thread_count : HZ_THREAD_SLOTS;
    for (uint32_t i = 0; i < count; ++i)
        if (hz_thread_handles[i] == self) return (int)i;
    return -1;
}
static void hz_thread_class_self(int cls, int replace)
{
    const int slot = cls >= 0 ? hz_thread_slot_self() : -1;
    if (slot >= 0 && (replace || hz_thread_cls[slot] == HZ_CLS_OTHER)) hz_thread_cls[slot] = (uint8_t)cls;
}
static uint64_t hz_thread_cpu_ticks(Handle handle)
{
    u64 ticks;
    const u32 info = hosversionAtLeast(13, 0, 0) ? InfoType_ThreadTickCount : InfoType_ThreadTickCountDeprecated;
    return R_SUCCEEDED(svcGetInfo(&ticks, info, handle, TickCountInfo_Total)) ? ticks : UINT64_MAX;
}
/* CPU time (kernel ticks) and class of every remembered thread, for hz_cpu_log.c. A thread that has ended (its handle no longer
 * answers) reads UINT64_MAX. Returns how many slots are filled (at most max). */
uint32_t hz_thread_cpu_snapshot(uint64_t *ticks, uint8_t *cls, uint32_t max)
{
    const uint32_t count = hz_thread_count < HZ_THREAD_SLOTS ? hz_thread_count : HZ_THREAD_SLOTS;
    const uint32_t n = count < max ? count : max;
    for (uint32_t i = 0; i < n; ++i) {
        ticks[i] = hz_thread_cpu_ticks(hz_thread_handles[i]);
        cls[i] = hz_thread_cls[i];
    }
    return n;
}
/* Where every thread this process started is right now: pc, lr and sp of each (the thread is
 * paused for the read and resumed). Called by the status loop when the game has printed nothing
 * for a while: a hang shows as the same few addresses, which the saved ELF turns into function
 * names. Threads that have ended are skipped (their handle no longer answers). */
/* hz-0.131 (review 2026-11-20): one thread at a time pauses others. Two pausers could otherwise pause
 * each other between their own pause and resume calls and both stay suspended for good. Held only around
 * the pause/read/resume calls, never while logging (a paused thread may hold the log lock). */
static Mutex s_pause_lock;
void hz_thread_report(void (*line)(const char *format, ...))
{
    const uint32_t count = hz_thread_count < HZ_THREAD_SLOTS ? hz_thread_count : HZ_THREAD_SLOTS;
    for (uint32_t i = 0; i < count; ++i) {
        ThreadContext ctx;
        const Handle handle = hz_thread_handles[i];
        int got = 0;
        mutexLock(&s_pause_lock);
        if (R_SUCCEEDED(svcSetThreadActivity(handle, ThreadActivity_Paused))) {
            got = R_SUCCEEDED(svcGetThreadContext3(&ctx, handle));
            svcSetThreadActivity(handle, ThreadActivity_Runnable);
        }
        mutexUnlock(&s_pause_lock);
        if (got)
            line("[hz] thread %3u pc %016lx lr %016lx sp %016lx x0 %016lx x1 %016lx\n", (unsigned)i,
                 (unsigned long)ctx.pc.x, (unsigned long)ctx.lr, (unsigned long)ctx.sp,
                 (unsigned long)ctx.cpu_gprs[0].x, (unsigned long)ctx.cpu_gprs[1].x);
    }
}
/* hz-0.131: a process-wide memory barrier (spu_coherency.c spu_process_barrier, once per SPU line's first
 * reservation). Pausing a thread takes its core through the kernel, which drains that core's stores;
 * the caller itself is skipped. Count and total time are logged at log-spaced counts, so its cost shows. */
void hz_process_barrier(void)
{
    static uint64_t s_calls, s_ticks;
    const Handle self = threadGetCurHandle();
    const uint64_t t0 = armGetSystemTick();
    const uint32_t count = hz_thread_count < HZ_THREAD_SLOTS ? hz_thread_count : HZ_THREAD_SLOTS;
    mutexLock(&s_pause_lock);
    for (uint32_t i = 0; i < count; ++i) {
        const Handle h = hz_thread_handles[i];
        if (h == self) continue;
        if (R_SUCCEEDED(svcSetThreadActivity(h, ThreadActivity_Paused)))
            svcSetThreadActivity(h, ThreadActivity_Runnable);
    }
    mutexUnlock(&s_pause_lock);
    {
        const uint64_t n = __atomic_add_fetch(&s_calls, 1, __ATOMIC_RELAXED);
        const uint64_t t = __atomic_add_fetch(&s_ticks, armGetSystemTick() - t0, __ATOMIC_RELAXED);
        if ((n & (n - 1)) == 0 && n >= 16)
            fprintf(stderr, "[spu-coh] %llu process barrier(s), %.1f ms in total\n", (unsigned long long)n,
                    (double)armTicksToNs(t) / 1e6);
    }
}
/* hz-0.169 probe (run142: a MINUS+PLUS profile with PS3_WWS_NATIVE=hot froze the console ~6 s into the sampling, with no PROFILE
 * line and an empty fault.log). A heartbeat thread watches the profile from outside the pausing: it is started with
 * __real_threadCreate, so it is not in hz_thread_handles and no pass ever pauses it. Every 100 ms it looks at where the pass loop
 * is (pass number, thread slot being paused); once a second it logs one line, and a line that says STUCK when the pass has not
 * moved. The line names the thread slot being paused and the owner of s_pause_lock (a libnx Mutex word is the owner's handle,
 * with bit 30 set while others wait), so the next freeze shows which thread the pass is stuck on and who holds the lock.
 * It only reads two counters and the lock word; it takes no lock and pauses nothing, except that after 3 s without progress it
 * resumes every thread (see below).
 * The heartbeat and the finer pause lock (hz_profile_run) are on when the native WWS runner is (PS3_WWS_NATIVE set and not 0) or
 * with PS3_HZ_PROFILE_WATCH=1, and off with PS3_HZ_PROFILE_WATCH=0. With neither a profile runs exactly as in hz-0.168. */
static int hz_profile_fine(void)
{
    const char *w = getenv("PS3_HZ_PROFILE_WATCH"), *r = getenv("PS3_WWS_NATIVE");
    if (w && *w) return strcmp(w, "0") != 0;
    return r && *r && strcmp(r, "0") != 0;
}
static uint32_t s_prof_pass, s_prof_slot, s_prof_total, s_prof_stop;
static void hz_profile_watch(void *arg)
{
    uint32_t last = UINT32_MAX, stuck = 0, ticks = 0;
    (void)arg;
    hz_tls_adopt();                             /* created with __real_threadCreate: no hz_thread_entry, so TPIDR_EL0 is set here */
    while (!__atomic_load_n(&s_prof_stop, __ATOMIC_ACQUIRE)) {
        svcSleepThread(100000000ll);
        if (++ticks % 10 || __atomic_load_n(&s_prof_stop, __ATOMIC_ACQUIRE)) continue;
        {
            const uint32_t pass = __atomic_load_n(&s_prof_pass, __ATOMIC_RELAXED);
            const uint32_t slot = __atomic_load_n(&s_prof_slot, __ATOMIC_RELAXED);
            const uint32_t owner = __atomic_load_n(&s_pause_lock, __ATOMIC_RELAXED) & ~0x40000000u;
            int owner_slot = -1;
            for (uint32_t i = 0; owner && i < HZ_THREAD_SLOTS && i < __atomic_load_n(&hz_thread_count, __ATOMIC_RELAXED); ++i)
                if (hz_thread_handles[i] == owner) { owner_slot = (int)i; break; }
            uint32_t freed = 0, first[8];
            stuck = pass == last ? stuck + 1 : 0;
            last = pass;
            /* The pass has not moved for 3 s: if a thread is still paused, nothing but a resume can free it. Resume every
             * thread (Runnable on a thread that is not paused fails and changes nothing) and say which ones were paused.
             * Review M2 (hz-0.169-fp3d): resume FIRST, with no stdio, and log afterwards: a paused thread may hold the stderr
             * FILE lock or the log ring lock, and logging before the resume would block this thread on it for good. */
            if (stuck >= 3 && stuck <= 8) {
                const uint32_t n = __atomic_load_n(&hz_thread_count, __ATOMIC_RELAXED) < HZ_THREAD_SLOTS ? __atomic_load_n(&hz_thread_count, __ATOMIC_RELAXED) : HZ_THREAD_SLOTS;
                for (uint32_t i = 0; i < n; ++i)
                    if (R_SUCCEEDED(svcSetThreadActivity(hz_thread_handles[i], ThreadActivity_Runnable))) {
                        if (freed < 8) first[freed] = i;
                        ++freed;
                    }
            }
            /* While the pass looks stuck, log only if the stderr lock is free right now (a paused owner would block us). */
            if (stuck && ftrylockfile(stderr) != 0) continue;
            if (!stuck) flockfile(stderr);
            fprintf(stderr, "[hz-watch] profile pass %u of %u, on thread slot %u (%s)%s; pause lock %s, owner handle %08x (slot %d%s)\n",
                    pass, __atomic_load_n(&s_prof_total, __ATOMIC_RELAXED), slot,
                    slot < HZ_THREAD_SLOTS && hz_thread_labels[slot][0] ? hz_thread_labels[slot] : "-",
                    stuck ? " STUCK" : "", owner ? "held" : "free", (unsigned)owner, owner_slot,
                    __atomic_load_n(&s_pause_lock, __ATOMIC_RELAXED) & 0x40000000u ? ", others waiting" : "");
            if (stuck >= 3 && stuck <= 8) {
                fprintf(stderr, "[hz-watch] profile stuck %u s: %u thread(s) were paused and are resumed; slots", stuck, freed);
                for (uint32_t i = 0; i < freed && i < 8; ++i) fprintf(stderr, " %u", first[i]);
                fputc('\n', stderr);
            }
            funlockfile(stderr);
        }
    }
}
/* Call chains in the profile (fps3 round 6; hz_prof_chain.h has the file layout and the walk rules). pc and lr alone cannot name
 * the caller of a sample in a non-leaf function (lr is then the return address of the last callee), so each sample also carries
 * up to 6 host return addresses from the frame records and up to 16 guest return addresses from the PPC64 back chain of the guest
 * stack. Both are read while the thread is paused, with no lock and no call but svcQueryMemory (the guest window is a reservation
 * with 2 MiB slabs committed on demand, so every guest word is first checked to be mapped; the walk stops at one that is not).
 * HZ_PROFILE_CHAINS (env.txt, default off): 1 (any value but empty or 0) writes HZPROF2 with the chains; unset or 0 writes the
 * HZPROF1 file of hz-0.192 unchanged (24-byte samples, same buffer). Read once, at the first profile. */
extern uint8_t *vm_base;                /* guest memory base, as hz_density.c and hz_entry.c use it */
extern uint32_t ppu_vm_size;            /* 0 = the whole guest space is backed, else the end of the backed range */
extern __thread void *g_active_ctx;     /* the ppu_context this thread runs (engine/runtime/ppu/ppu_loader.cpp); NULL on threads that run no guest code */
static int hz_profile_chains_wanted(void)
{
    static int wanted = -1;
    if (wanted < 0) {
        const char *value = getenv("HZ_PROFILE_CHAINS");
        wanted = value && *value ? strcmp(value, "0") != 0 : 0;
    }
    return wanted;
}
/* Asks the kernel whether `address` is mapped readable and, if so, how far that block reaches: [*block_low, *block_high). A wrong
 * pointer then costs a failed query, not a data abort. Also the query hz_prof_guest_reader uses (hz_prof_chain.h). */
static int hz_prof_query_readable_block(void *unused_context, uintptr_t address, uintptr_t *block_low, uintptr_t *block_high)
{
    MemoryInfo info;
    u32 page_info;
    (void)unused_context;
    if (R_FAILED(svcQueryMemory(&info, &page_info, address))) return 0;
    if (info.type == MemType_Unmapped || !(info.perm & Perm_R)) return 0;
    *block_low = (uintptr_t)info.addr;
    *block_high = (uintptr_t)info.addr + info.size;
    return 1;
}
static int hz_prof_is_readable(uintptr_t address, size_t bytes)
{
    uintptr_t block_low, block_high;
    return hz_prof_query_readable_block(NULL, address, &block_low, &block_high) && address + bytes <= block_high;
}
/* The ppu_context a paused thread runs, or NULL. Its g_active_ctx lives in its TLS block: TPIDR_EL0 of every thread is its
 * __aarch64_read_tp() (hz_tls_adopt), and the variable sits at the same offset from it in every thread, so the other thread's
 * slot is its tpidr plus this thread's own offset of &g_active_ctx. Both the slot and the context are checked with the kernel. */
static const uint8_t *hz_prof_thread_guest_context(const ThreadContext *thread, uintptr_t active_context_tls_offset)
{
    const uintptr_t slot = (uintptr_t)thread->tpidr + active_context_tls_offset;
    uintptr_t context;
    if (!thread->tpidr || (slot & (sizeof context - 1)) || !hz_prof_is_readable(slot, sizeof context)) return NULL;
    memcpy(&context, (const void *)slot, sizeof context);
    if (!context || (context & (sizeof context - 1)) || !hz_prof_is_readable(context, HZ_PROF_PPU_CTX_READ_BYTES)) return NULL;
    return (const uint8_t *)context;
}
/* The chains of the thread in `slot`, which the caller has paused and whose context is `thread`. `sample` is zeroed except
 * thread, pc and lr. */
static void hz_prof_capture_chains(hz_prof_sample *sample, const ThreadContext *thread, uint32_t slot, uintptr_t active_context_tls_offset,
                                   unsigned guest_frames)
{
    unsigned host_depth = 0, guest_depth = 0;
    uint32_t meta = 0;
    const uint8_t *context;
    if (hz_thread_stack_low[slot] < hz_thread_stack_high[slot] && thread->sp >= hz_thread_stack_low[slot] && thread->sp < hz_thread_stack_high[slot]) {
        meta |= HZ_PROF_META_HAS_STACK_BOUNDS;
        host_depth = hz_prof_walk_host_chain(thread->fp, thread->sp, hz_thread_stack_high[slot], sample->host, HZ_PROF_HOST_FRAMES);
    }
    context = hz_prof_thread_guest_context(thread, active_context_tls_offset);
    if (context) {
        uint64_t gpr1, lr;
        meta |= HZ_PROF_META_HAS_GUEST_CONTEXT;
        hz_prof_guest_reader guest_memory;
        hz_prof_read_ppu_context(context, &gpr1, &lr);
        hz_prof_guest_reader_init(&guest_memory, vm_base, hz_prof_guest_limit(ppu_vm_size), hz_prof_query_readable_block, NULL);
        guest_depth = hz_prof_fill_guest(sample, &guest_memory, gpr1, lr, guest_frames);
    }
    sample->meta = meta | hz_prof_pack_depths(host_depth, guest_depth);
}
static void hz_prof_log_chain_coverage(const char *path, const uint8_t *records, size_t record_bytes, uint64_t used)
{
    const hz_prof_coverage c = hz_prof_measure_coverage(records, record_bytes, used);
    fprintf(stderr, "[hz] %s: call chains: sp inside the thread's stack on %llu of %llu samples, host chain on %llu (%.1f frames each), "
                    "guest context read on %llu, guest chain on %llu (%.1f frames each)\n", path, (unsigned long long)c.stack_bounds,
            (unsigned long long)used, (unsigned long long)c.host, c.host ? (double)c.host_frames / (double)c.host : 0.0,
            (unsigned long long)c.guest_context, (unsigned long long)c.guest, c.guest ? (double)c.guest_frames / (double)c.guest : 0.0);
}
/* A sampling profile of the whole process: every 1/rate s each thread is paused, its pc and lr
 * read, and resumed. Samples go to a file as 24-byte records {u32 thread, u32 0, u64 pc, u64 lr}
 * after a 32-byte header {"HZPROF1\0", u64 code_ref, u64 rate, u64 threads}; code_ref is the
 * run-time address of a known function, so switch/tools/hz_profile.py can turn addresses into names
 * with the saved ELF. With HZ_PROFILE_CHAINS=1 (default off) the file is HZPROF2 instead: each record keeps those 24 bytes
 * (the second word is a bit set) and adds the two chains, see hz_prof_chain.h; tools: FR/round6/prof/prof2.py.
 * Runs on the calling thread for `seconds`. Returns the sample count. */
uint64_t hz_profile_run(const char *path, unsigned seconds, unsigned rate, uintptr_t code_ref,
                        void (*log_clock)(uint64_t pass))
{
    uint8_t *samples;
    int chains = hz_profile_chains_wanted();
    uintptr_t active_context_tls_offset = 0;
    const uint32_t count = hz_thread_count < HZ_THREAD_SLOTS ? hz_thread_count : HZ_THREAD_SLOTS;
    const uint64_t capacity = (uint64_t)seconds * rate * (count ? count : 1);
    const unsigned guest_frames = hz_prof_choose_guest_frames(capacity);
    size_t sample_bytes = chains ? hz_prof_record_bytes(guest_frames) : HZ_PROF_V1_RECORD_BYTES;
    const uint64_t period = 1000000000ull / (rate ? rate : 100);
    uint64_t used = 0, header[4];
    FILE *f;
    Thread watch;
    int watching;
    const int fine = hz_profile_fine();
    /* hz-0.126: kernel CPU time of every thread over the same window. A sample's pc cannot tell a
     * thread on a core from one that is runnable but waiting for a core; these ticks can. */
    static uint64_t cpu_start[HZ_THREAD_SLOTS];
    const uint64_t wall_start = armGetSystemTick();
    /* hz-0.159: a sample pass (pausing and reading every thread, then a 1/rate s sleep) that takes a second or more
     * means the whole process was not running (HOME menu, sleep or an overlay). The main loop's gap check (hz_entry.c)
     * cannot see that while it is in here (run123: a 13.7 s HOME menu inside profile-2 left no line), so it is counted
     * here, logged, and left out of the wall time the [hz-cpu] shares are taken of (the threads' CPU ticks stop with
     * the process). The whole pass is timed (review hz159), so a suspension inside the sampling part counts too. */
    uint64_t gap_ticks = 0;
    unsigned gaps = 0;
    if (chains)
        fprintf(stderr, "[hz] %s: call-chain buffer %llu bytes (%llu samples of %zu bytes, %u guest frames); 16 guest frames while their "
                        "extra over 6 stays within %llu bytes (here %llu), else 6\n", path, (unsigned long long)(capacity * sample_bytes),
                (unsigned long long)capacity, sample_bytes, guest_frames, HZ_PROF_DEEP_EXTRA_BYTES_LIMIT,
                (unsigned long long)(capacity * HZ_PROF_DEEP_EXTRA_BYTES_PER_SAMPLE));
    samples = malloc(capacity * sample_bytes);
    if (!samples && chains) {   /* the chain samples are several times the old size: if the heap cannot give them, take the plain profile */
        fprintf(stderr, "[hz] %s: no memory for %llu call-chain samples of %zu bytes; sampling without chains\n", path,
                (unsigned long long)capacity, sample_bytes);
        chains = 0;
        sample_bytes = HZ_PROF_V1_RECORD_BYTES;
        samples = malloc(capacity * sample_bytes);
    }
    if (!samples) return 0;
    if (chains) active_context_tls_offset = (uintptr_t)&g_active_ctx - (uintptr_t)__aarch64_read_tp();
    for (uint32_t i = 0; i < count; ++i) cpu_start[i] = hz_thread_cpu_ticks(hz_thread_handles[i]);
    __atomic_store_n(&s_prof_pass, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_prof_slot, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_prof_total, (uint32_t)((uint64_t)seconds * rate), __ATOMIC_RELAXED);
    __atomic_store_n(&s_prof_stop, 0, __ATOMIC_RELEASE);
    /* the heartbeat (above); if it cannot start, the profile runs without it */
    watching = 0;
    if (fine) {
        watching = R_SUCCEEDED(__real_threadCreate(&watch, hz_profile_watch, NULL, NULL, 0x4000, 44, -2));
        if (watching && R_FAILED(threadStart(&watch))) { threadClose(&watch); watching = 0; }
    }
    for (uint64_t tick = 0; tick < (uint64_t)seconds * rate; ++tick) {
        const uint64_t pass_start = armGetSystemTick();
        if (fine) __atomic_store_n(&s_prof_pass, (uint32_t)tick, __ATOMIC_RELAXED);
        else mutexLock(&s_pause_lock);
        for (uint32_t i = 0; i < count && used < capacity; ++i) {
            ThreadContext ctx;
            const Handle handle = hz_thread_handles[i];
            /* hz-0.169 (fine): the pause lock is held for one thread's pause/read/resume, not for the whole pass of ~65
             * threads (about 3 ms at 100 Hz): process-barrier callers (hz_process_barrier, one per SPU line's first
             * reservation, made with a lock-line stripe held) used to wait out the rest of a pass with the stripe held, and
             * every thread that needed that stripe spun meanwhile. Each pause is still paired with its resume under the
             * lock, so two pausers still cannot pause each other. */
            if (fine) { __atomic_store_n(&s_prof_slot, i, __ATOMIC_RELAXED); mutexLock(&s_pause_lock); }
            if (R_SUCCEEDED(svcSetThreadActivity(handle, ThreadActivity_Paused))) {
                if (R_SUCCEEDED(svcGetThreadContext3(&ctx, handle))) {
                    if (chains) {
                        hz_prof_sample sample = { .thread = i, .pc = ctx.pc.x, .lr = ctx.lr };
                        hz_prof_capture_chains(&sample, &ctx, i, active_context_tls_offset, guest_frames);
                        hz_prof_pack_record(samples + used * sample_bytes, &sample, guest_frames);
                    } else {
                        hz_prof_v1_sample sample = { .thread = i, .zero = 0, .pc = ctx.pc.x, .lr = ctx.lr };
                        memcpy(samples + used * sample_bytes, &sample, sizeof sample);
                    }
                    ++used;
                }
                svcSetThreadActivity(handle, ThreadActivity_Runnable);
            }
            if (fine) mutexUnlock(&s_pause_lock);
        }
        if (!fine) mutexUnlock(&s_pause_lock);
        /* Service calls and logging must run with all sampled threads resumed. */
        if (log_clock && tick % rate == 0) log_clock(tick);
        svcSleepThread(period);
        {
            const uint64_t pass = armGetSystemTick() - pass_start;
            if (armTicksToNs(pass) >= 1000000000ull) { gap_ticks += pass; ++gaps; }
        }
    }
    __atomic_store_n(&s_prof_stop, 1, __ATOMIC_RELEASE);
    if (watching) { threadWaitForExit(&watch); threadClose(&watch); }
    {
        const uint64_t wall_ms = armTicksToNs(armGetSystemTick() - wall_start - gap_ticks) / 1000000ull;
        uint64_t total_ms = 0;
        if (gaps)
            fprintf(stderr, "[hz] %s: the process did not run for %llu ms in %u gap(s) during this profile (HOME menu, "
                            "sleep or an overlay; not the game); the [hz-cpu] wall time below leaves it out\n",
                    path, (unsigned long long)(armTicksToNs(gap_ticks) / 1000000ull), gaps);
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t end = hz_thread_cpu_ticks(hz_thread_handles[i]);
            s32 prio = -1;
            uint64_t ms;
            if (cpu_start[i] == UINT64_MAX || end == UINT64_MAX || end < cpu_start[i]) continue;
            ms = armTicksToNs(end - cpu_start[i]) / 1000000ull;
            total_ms += ms;
            if (!ms) continue;
            svcGetThreadPriority(&prio, hz_thread_handles[i]);
            fprintf(stderr, "[hz-cpu] %s thread %3u prio %2d cpu %6llu ms of %llu ms (%5.1f%%) entry %016lx %s\n",
                    path, (unsigned)i, (int)prio, (unsigned long long)ms, (unsigned long long)wall_ms,
                    wall_ms ? 100.0 * (double)ms / (double)wall_ms : 0.0, (unsigned long)hz_thread_entries[i],
                    hz_thread_labels[i][0] ? hz_thread_labels[i] : "-");
        }
        fprintf(stderr, "[hz-cpu] %s total %llu ms of %llu ms = %.2f cores\n", path, (unsigned long long)total_ms,
                (unsigned long long)wall_ms, wall_ms ? (double)total_ms / (double)wall_ms : 0.0);
    }
    if (chains) hz_prof_log_chain_coverage(path, samples, sample_bytes, used);
    f = fopen(path, "wb");
    if (f) {
        if (chains) {
            hz_prof_header header_v2;
            hz_prof_fill_header(&header_v2, (uint64_t)code_ref, rate, count, guest_frames);
            fwrite(&header_v2, sizeof header_v2, 1, f);
        } else {
            memcpy(&header[0], "HZPROF1", 8);
            header[1] = (uint64_t)code_ref; header[2] = rate; header[3] = count;
            fwrite(header, sizeof header, 1, f);
        }
        fwrite(samples, sample_bytes, used, f);
        fclose(f);
    }
    free(samples);
    return f ? used : 0;
}
/* hz-0.169 flight recorder (run146: the console froze at t=187 s with the native WWS runner hot, HOME dead, no fault; run142 the same
 * inside a profile). The stderr log is batched (flushed every 2 s by a thread at priority 59) and the status loop prints every 10 s,
 * so after a hard freeze it cannot say who was alive. This writes its own file, one line per period (default 250 ms), with write()
 * and fsync() on every line, from a thread at priority 44 that is not in hz_thread_handles (never paused, no lock shared with the game):
 *   hb.log       t, how late this thread woke (a stalled system shows here first), pictures handed to the screen (and how long the
 *                count has stood still), CPU ms of every thread class and of every thread above 20 ms in the period (kernel tick counts: a
 *                spinning thread shows full, a starved or blocked one shows zero), the runner's line (wws_hb_state: jobs, queue, what each
 *                pool thread runs and since when), the fsync time of the previous line.
 *   hb-sens.log  every 2 s from a second thread: SoC and PCB temperature, battery voltage and temperature, charger, current limit.
 * Reading it after a freeze: lines stop at the same time as the game log   = the whole process or console died (kernel, power, SoC);
 *                            lines go on, pictures stand still, CPU ~0     = the game is blocked (a GPU wait or a lost wake), the system lives;
 *                            lines go on, a thread at its full period      = a spinner, and its slot says which;
 *                            late=N ms growing before the end              = the system was already stalling.
 * On when the runner is on (PS3_WWS_NATIVE set and not 0) or PS3_HZ_HEARTBEAT=1; PS3_HZ_HEARTBEAT=0 turns it off; HZ_QUIET turns it off.
 * PS3_HZ_HEARTBEAT_MS = period (50..5000), PS3_HZ_HEARTBEAT_SENS=0 = no sensor thread, PS3_HZ_HEARTBEAT_DIR = directory. */
extern uint64_t hz_output_frame_count(void);
extern void wws_hb_state(char *buf, size_t n) __attribute__((weak));
static uint32_t s_hb_started;
static int s_hb_period_ms = 250;
static char s_hb_dir[128];
static Mutex s_hb_write_mutex;
static int s_hb_fd = -1;
/* One descriptor and one lock for the recorder and synchronous WSI errors. */
static int hz_hb_write_locked(const char *line, size_t len)
{
    size_t off = 0;
    if (s_hb_fd < 0) return -1;
    while (off < len) {
        ssize_t n = write(s_hb_fd, line + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return fsync(s_hb_fd);
}
void hz_hb_event(const char *line)
{
    mutexLock(&s_hb_write_mutex);
    int rc = hz_hb_write_locked(line, strlen(line));
    mutexUnlock(&s_hb_write_mutex);
    if (rc < 0) fprintf(stderr, "[wsi] hb.log persistence unavailable\n");
}
static void hz_hb_close(void)
{
    mutexLock(&s_hb_write_mutex);
    if (s_hb_fd >= 0) close(s_hb_fd);
    s_hb_fd = -1;
    mutexUnlock(&s_hb_write_mutex);
}
static int hz_hb_wanted(void)
{
    const char *h = getenv("PS3_HZ_HEARTBEAT"), *r = getenv("PS3_WWS_NATIVE"), *q = getenv("HZ_QUIET");
    if (q && *q && atoi(q) != 0) return 0;
    if (h && *h) return strcmp(h, "0") != 0;
    return r && *r && strcmp(r, "0") != 0;
}
static int hz_hb_open(const char *name)
{
    char path[200];
    snprintf(path, sizeof path, "%s/%s", s_hb_dir, name);
    return open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
}
static void hz_hb_main(void *arg)
{
    static uint64_t prev[HZ_THREAD_SLOTS];
    static char line[2112], run[512], hot[320], mission[320];
    const char *cname[HZ_CLS_COUNT] = {"other", "main", "rsx", "vkrec", "spuw", "audio", "ak", "mixer", "kick"};
    uint64_t last = armGetSystemTick(), n = 0, bytes = 0, fs_ms = 0, last_pres = hz_output_frame_count(), still_since = last;
    const uint64_t t0 = last;
    int fd;
    (void)arg;
    hz_tls_adopt();
    mutexLock(&s_hb_write_mutex);
    fd = s_hb_fd = hz_hb_open("hb.log");
    mutexUnlock(&s_hb_write_mutex);
    if (fd < 0) { fprintf(stderr, "[hz-hb] cannot open %s/hb.log: heartbeat off\n", s_hb_dir); return; }
    for (;;) {
        uint64_t cls_ms[HZ_CLS_COUNT] = {0}, total = 0, now, dt_ms, pres, t_ms, fs0;
        uint32_t i, count, hotlen = 0;
        int len, k;
        svcSleepThread((int64_t)s_hb_period_ms * 1000000ll);
        now = armGetSystemTick();
        dt_ms = armTicksToNs(now - last) / 1000000ull;
        last = now;
        ++n;
        count = __atomic_load_n(&hz_thread_count, __ATOMIC_RELAXED);
        if (count > HZ_THREAD_SLOTS) count = HZ_THREAD_SLOTS;
        hot[0] = 0;
        for (i = 0; i < count; ++i) {
            const uint64_t tk = hz_thread_cpu_ticks(hz_thread_handles[i]);
            uint64_t ms = 0;
            if (tk == UINT64_MAX) { prev[i] = 0; continue; }
            if (prev[i] && tk + 1 >= prev[i]) ms = armTicksToNs(tk + 1 - prev[i]) / 1000000ull;
            prev[i] = tk + 1;
            total += ms;
            cls_ms[hz_thread_cls[i] < HZ_CLS_COUNT ? hz_thread_cls[i] : 0] += ms;
            if (ms >= 20 && hotlen + 14 < sizeof hot) {
                const int w = snprintf(hot + hotlen, sizeof hot - hotlen, " %u=%llu", (unsigned)i, (unsigned long long)ms);
                if (w > 0) hotlen += (uint32_t)w;
            }
        }
        pres = hz_output_frame_count();
        if (pres != last_pres) { last_pres = pres; still_since = now; }
        run[0] = 0;
        if (wws_hb_state) wws_hb_state(run, sizeof run);
        t_ms = armTicksToNs(now - t0) / 1000000ull;
        len = snprintf(line, sizeof line, "t=%llu.%03llu late=%lld pres=%llu still=%llu cpu=%llu/%llu cls", (unsigned long long)(t_ms / 1000),
                       (unsigned long long)(t_ms % 1000), (long long)dt_ms - s_hb_period_ms, (unsigned long long)pres,
                       (unsigned long long)(armTicksToNs(now - still_since) / 1000000ull), (unsigned long long)total, (unsigned long long)dt_ms);
        for (k = 0; k < HZ_CLS_COUNT && len > 0 && (size_t)len + 24 < sizeof line; ++k)
            len += snprintf(line + len, sizeof line - (size_t)len, " %s=%llu", cname[k], (unsigned long long)cls_ms[k]);
        hz_mission_format(mission, sizeof mission);
        if (len > 0 && (size_t)len + 8 < sizeof line)
            len += snprintf(line + len, sizeof line - (size_t)len, " | hot%s | %s%s | fs=%llu wsi=%s focus=%d surface_lost=%d\n",
                            hot, run, mission, (unsigned long long)fs_ms, hz_wsi_current_phase(),
                            hz_wsi_focus_state(), hz_wsi_surface_lost());
        if (len <= 0) continue;
        if ((size_t)len >= sizeof line) { len = (int)sizeof line - 1; line[len - 1] = '\n'; }
        fs0 = armGetSystemTick();
        mutexLock(&s_hb_write_mutex);
        int written = hz_hb_write_locked(line, (size_t)len);
        mutexUnlock(&s_hb_write_mutex);
        if (written < 0) { fprintf(stderr, "[hz-hb] write/flush failed: heartbeat off\n"); hz_hb_close(); return; }
        fs_ms = armTicksToNs(armGetSystemTick() - fs0) / 1000000ull;
        bytes += (uint64_t)len;
        if (n % (10000 / (uint64_t)s_hb_period_ms + 1) == 0) fputs(line, stderr);   /* about every 10 s into the normal log as well */
        if (bytes > (24u << 20)) { hz_hb_close(); fprintf(stderr, "[hz-hb] hb.log reached 24 MiB: heartbeat off\n"); return; }
    }
}
static void hz_hb_sens(void *arg)
{
    char line[256];
    int fd, psm_ok, ts_ok;
    const uint64_t t0 = armGetSystemTick();
    (void)arg;
    hz_tls_adopt();
    psm_ok = R_SUCCEEDED(psmInitialize());
    ts_ok = R_SUCCEEDED(tsInitialize());
    fd = hz_hb_open("hb-sens.log");
    fprintf(stderr, "[hz-hb] sensors: psm %s, ts %s, file %s\n", psm_ok ? "ok" : "unavailable", ts_ok ? "ok" : "unavailable", fd >= 0 ? "ok" : "not opened");
    if (fd < 0 || (!psm_ok && !ts_ok)) return;
    for (;;) {
        s32 soc = -1, pcb = -1;
        PsmBatteryChargeInfoFields f;
        int got, len;
        const uint64_t t_ms = armTicksToNs(armGetSystemTick() - t0) / 1000000ull;
        memset(&f, 0, sizeof f);
        if (ts_ok) { if (R_FAILED(tsGetTemperatureMilliC(TsLocation_External, &soc))) soc = -1; if (R_FAILED(tsGetTemperatureMilliC(TsLocation_Internal, &pcb))) pcb = -1; }
        got = psm_ok && R_SUCCEEDED(psmGetBatteryChargeInfoFields(&f));
        len = snprintf(line, sizeof line, "t=%llu.%03llu soc_mC=%d pcb_mC=%d batt_mC=%u batt_mV=%u batt_cm=%u charger=%d in_limit_mA=%u fast_mA=%u%s\n",
                       (unsigned long long)(t_ms / 1000), (unsigned long long)(t_ms % 1000), (int)soc, (int)pcb, (unsigned)f.temperature_celcius,
                       (unsigned)f.battery_charge_milli_voltage, (unsigned)f.battery_charge_percentage, got ? (int)f.charger_type : -1,
                       (unsigned)f.charger_input_current_limit, (unsigned)f.fast_charge_current_limit, got ? "" : " (psm unavailable)");
        if (len > 0 && write(fd, line, (size_t)(len < (int)sizeof line ? len : (int)sizeof line - 1)) < 0) return;
        fsync(fd);
        svcSleepThread(2000000000ll);
    }
}

/* hz-0.189 file-system watchdog (fs-watch). Runs 180 and 182 stopped mid-game the same way: the picture stood still, the
 * game went on (sound, pause menu), and every file the process writes stopped at the same moment, the heartbeat and the
 * sensor log included, although those two threads share no lock with the game. The card read back intact (run 182
 * read test), so a request to the file service did not come back. libnx sends every file call of the process through
 * __nx_fs_num_sessions (3) shared sessions, so a few stuck requests hold up all the others; the renderer's shader cache
 * reads and writes on the RSX thread, which is how the picture stops with them.
 *   Tracking: libnx's file calls (fsFileRead/Write/Flush/GetSize/SetSize/Close, fsFsOpenFile/CreateFile/DeleteFile/
 *   RenameFile/GetEntryType/OpenDirectory, fsDirRead/Close; linked with --wrap) record, per thread, the call, its file,
 *   offset, size and start tick before the call and clear it after. Counts, maxima and the last 64 calls are kept.
 *   Watchdog: a thread at priority 44 that never makes a file call through those sessions looks every 250 ms. When a
 *   call has been in flight for PS3_HZ_FS_WATCH_MS (default 3000), it writes logs/fs-hang-<stall>-<part>.txt through its own
 *   fsp-srv session, opened at start (fs-watch.txt proves that path works): every call in flight, the last calls, the
 *   totals, and the pc/lr of every remembered thread and of every thread in a file call (with fsw_main's run-time
 *   address, to find the load base). Two more
 *   reports follow at 10 s intervals while the stall lasts, and a short one if it ends. No report while the game
 *   stands still means that session hung as well: the file service itself is stuck, not only this process's sessions.
 *   Every 10 s, when nothing is stuck, one [fs-watch] totals line goes to stderr (the in-memory log, never waits on
 *   the card).
 *   HZ_FS_SERIAL=1: one file call at a time for the whole process (a mutex around each tracked call; the watchdog's
 *   own session is outside it). If the stalls stop with it, concurrent calls on this exFAT card trigger them.
 *   A call's age counts from when it got past that mutex, so time queued behind it is not taken for a stuck call.
 * PS3_HZ_FS_WATCH=0 turns the watchdog off (tracking stays: a mutex and a scan of the open-file table per call, about
 * 1-3 us against an IPC round trip of tens of us); HZ_QUIET and the quiet launcher also turn it off (hz_entry.c). */
enum { FSW_READ, FSW_WRITE, FSW_FLUSH, FSW_GETSIZE, FSW_SETSIZE, FSW_CLOSE, FSW_OPEN, FSW_CREATE, FSW_DELETE, FSW_RENAME,
       FSW_ENTRY, FSW_OPENDIR, FSW_DIRREAD, FSW_DIRCLOSE, FSW_STAMP, FSW_MKDIR, FSW_OPS };
static const char *const fsw_op_name[FSW_OPS] = {"read", "write", "flush", "getsize", "setsize", "close", "open", "create",
                                                 "delete", "rename", "entrytype", "opendir", "dirread", "dirclose",
                                                 "timestamp", "mkdir"};
enum { FSW_SLOTS = 128, FSW_PATH = 96, FSW_MAP = 192, FSW_RING = 64, FSW_RING_PATH = 56 };
typedef struct {
    uint64_t start;             /* tick at entry, 0 = not in a call: stored last on entry (release), cleared first on exit */
    uint64_t ipc;               /* tick when past the HZ_FS_SERIAL mutex (= start without it), 0 = not yet / not in a call */
    Handle thread;              /* owner, claimed once */
    uint32_t op;
    int64_t off;
    uint64_t size;
    char path[FSW_PATH];
} fsw_slot;
typedef struct { uint64_t end; uint32_t dur_us, op; Result rc; Handle thread; char path[FSW_RING_PATH]; } fsw_done;
static fsw_slot fsw_slots[FSW_SLOTS];
static uint32_t fsw_slot_count;
static fsw_done fsw_ring[FSW_RING];
static uint32_t fsw_ring_next;
static uint64_t fsw_count[FSW_OPS], fsw_max_us[FSW_OPS], fsw_slow[FSW_OPS], fsw_stuck[FSW_OPS];   /* slow >= 100 ms, stuck >= 1 s */
static struct { uint64_t key; char path[FSW_PATH]; } fsw_map[FSW_MAP];   /* open file or directory -> its path */
static Mutex fsw_map_lock, fsw_serial_lock;
static int fsw_serial;
extern u32 __nx_fs_num_sessions;

static uint64_t fsw_key(const Service *s) { return (uint64_t)s->session << 32 | s->object_id; }
static void fsw_copy_path(char *dst, size_t n, const char *path)
{
    const char *src = path ? path : "?";
    size_t len = strlen(src);
    if (len >= n) { src += len - (n - 1); len = n - 1; }   /* the tail when too long: the name */
    memmove(dst, src, len);
    dst[len] = 0;
}
static void fsw_map_put(const Service *s, const char *path)
{
    const uint64_t key = fsw_key(s);
    mutexLock(&fsw_map_lock);
    for (int i = 0; i < FSW_MAP; ++i)
        if (!fsw_map[i].key) { fsw_map[i].key = key; fsw_copy_path(fsw_map[i].path, FSW_PATH, path); break; }
    mutexUnlock(&fsw_map_lock);
}
static void fsw_map_get(const Service *s, char *out)
{
    const uint64_t key = fsw_key(s);
    out[0] = '?'; out[1] = 0;
    mutexLock(&fsw_map_lock);
    for (int i = 0; i < FSW_MAP; ++i)
        if (fsw_map[i].key == key) { memcpy(out, fsw_map[i].path, FSW_PATH); break; }
    mutexUnlock(&fsw_map_lock);
}
static void fsw_map_drop(const Service *s)
{
    const uint64_t key = fsw_key(s);
    mutexLock(&fsw_map_lock);
    for (int i = 0; i < FSW_MAP; ++i)
        if (fsw_map[i].key == key) { fsw_map[i].key = 0; break; }
    mutexUnlock(&fsw_map_lock);
}
static fsw_slot *fsw_self(void)
{
    const Handle self = threadGetCurHandle();
    uint32_t n = __atomic_load_n(&fsw_slot_count, __ATOMIC_ACQUIRE), i;
    if (n > FSW_SLOTS) n = FSW_SLOTS;
    for (i = 0; i < n; ++i)
        if (__atomic_load_n(&fsw_slots[i].thread, __ATOMIC_ACQUIRE) == self) return &fsw_slots[i];
    if (n >= FSW_SLOTS) return NULL;   /* full: untracked, and the counter is left alone */
    i = __atomic_fetch_add(&fsw_slot_count, 1, __ATOMIC_ACQ_REL);
    if (i >= FSW_SLOTS) return NULL;   /* more threads than slots: this one goes untracked */
    __atomic_store_n(&fsw_slots[i].thread, self, __ATOMIC_RELEASE);
    return &fsw_slots[i];
}
/* Before a call: the slot, filled. The path is either given or looked up from the open file (svc != NULL). */
static fsw_slot *fsw_begin(uint32_t op, const char *path, const Service *svc, int64_t off, uint64_t size)
{
    fsw_slot *s = fsw_self();
    if (!s) return NULL;
    s->op = op; s->off = off; s->size = size;
    if (svc) fsw_map_get(svc, s->path); else fsw_copy_path(s->path, FSW_PATH, path);
    __atomic_store_n(&s->start, armGetSystemTick() | 1, __ATOMIC_RELEASE);
    return s;
}
static void fsw_end(fsw_slot *s, Result rc)
{
    if (!s) return;
    const uint64_t t0 = __atomic_load_n(&s->start, __ATOMIC_RELAXED), t1 = armGetSystemTick();
    __atomic_store_n(&s->ipc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s->start, 0, __ATOMIC_RELEASE);
    const uint64_t us = armTicksToNs(t1 - t0) / 1000u;
    const uint32_t op = s->op;
    __atomic_fetch_add(&fsw_count[op], 1, __ATOMIC_RELAXED);
    if (us >= 100000) __atomic_fetch_add(&fsw_slow[op], 1, __ATOMIC_RELAXED);
    if (us >= 1000000) __atomic_fetch_add(&fsw_stuck[op], 1, __ATOMIC_RELAXED);
    for (uint64_t m = __atomic_load_n(&fsw_max_us[op], __ATOMIC_RELAXED);
         us > m && !__atomic_compare_exchange_n(&fsw_max_us[op], &m, us, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);) {}
    fsw_done *d = &fsw_ring[__atomic_fetch_add(&fsw_ring_next, 1, __ATOMIC_RELAXED) % FSW_RING];   /* torn entries possible: diagnostics */
    d->end = t1; d->dur_us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us; d->op = op; d->rc = rc; d->thread = s->thread;
    fsw_copy_path(d->path, FSW_RING_PATH, s->path);
}
static int fsw_lock(fsw_slot *s)
{
    int locked = 0;
    if (__atomic_load_n(&fsw_serial, __ATOMIC_RELAXED)) { mutexLock(&fsw_serial_lock); locked = 1; }
    if (s) __atomic_store_n(&s->ipc, armGetSystemTick() | 1, __ATOMIC_RELEASE);
    return locked;
}
static void fsw_unlock(int locked) { if (locked) mutexUnlock(&fsw_serial_lock); }

#define FSW_WRAP(ret, name, params, args, op, path, svc, off, size, after)                     \
    ret __real_##name params;                                                                  \
    ret __wrap_##name params                                                                   \
    {                                                                                          \
        fsw_slot *const fsw_s_ = fsw_begin((op), (path), (svc), (int64_t)(off), (uint64_t)(size)); \
        const int fsw_l_ = fsw_lock(fsw_s_);                                                   \
        const ret rc = __real_##name args;                                                     \
        fsw_unlock(fsw_l_);                                                                    \
        fsw_end(fsw_s_, rc);                                                                   \
        after;                                                                                 \
        return rc;                                                                             \
    }
FSW_WRAP(Result, fsFileRead, (FsFile *f, s64 off, void *buf, u64 n, u32 option, u64 *got), (f, off, buf, n, option, got),
         FSW_READ, NULL, &f->s, off, n, (void)0)
FSW_WRAP(Result, fsFileWrite, (FsFile *f, s64 off, const void *buf, u64 n, u32 option), (f, off, buf, n, option),
         FSW_WRITE, NULL, &f->s, off, n, (void)0)
FSW_WRAP(Result, fsFileFlush, (FsFile *f), (f), FSW_FLUSH, NULL, &f->s, 0, 0, (void)0)
FSW_WRAP(Result, fsFileGetSize, (FsFile *f, s64 *out), (f, out), FSW_GETSIZE, NULL, &f->s, 0, 0, (void)0)
FSW_WRAP(Result, fsFileSetSize, (FsFile *f, s64 sz), (f, sz), FSW_SETSIZE, NULL, &f->s, 0, sz, (void)0)
FSW_WRAP(Result, fsFsOpenFile, (FsFileSystem *fs, const char *path, u32 mode, FsFile *out), (fs, path, mode, out),
         FSW_OPEN, path, NULL, 0, mode, if (R_SUCCEEDED(rc)) fsw_map_put(&out->s, path))
FSW_WRAP(Result, fsFsCreateFile, (FsFileSystem *fs, const char *path, s64 size, u32 option), (fs, path, size, option),
         FSW_CREATE, path, NULL, 0, size, (void)0)
FSW_WRAP(Result, fsFsDeleteFile, (FsFileSystem *fs, const char *path), (fs, path), FSW_DELETE, path, NULL, 0, 0, (void)0)
FSW_WRAP(Result, fsFsRenameFile, (FsFileSystem *fs, const char *from, const char *to), (fs, from, to),
         FSW_RENAME, from, NULL, 0, 0, (void)0)
FSW_WRAP(Result, fsFsGetEntryType, (FsFileSystem *fs, const char *path, FsDirEntryType *out), (fs, path, out),
         FSW_ENTRY, path, NULL, 0, 0, (void)0)
FSW_WRAP(Result, fsFsOpenDirectory, (FsFileSystem *fs, const char *path, u32 mode, FsDir *out), (fs, path, mode, out),
         FSW_OPENDIR, path, NULL, 0, mode, if (R_SUCCEEDED(rc)) fsw_map_put(&out->s, path))
FSW_WRAP(Result, fsDirRead, (FsDir *d, s64 *total, size_t max, FsDirectoryEntry *buf), (d, total, max, buf),
         FSW_DIRREAD, NULL, &d->s, 0, max, (void)0)
FSW_WRAP(Result, fsFsGetFileTimeStampRaw, (FsFileSystem *fs, const char *path, FsTimeStampRaw *out), (fs, path, out),
         FSW_STAMP, path, NULL, 0, 0, (void)0)
FSW_WRAP(Result, fsFsCreateDirectory, (FsFileSystem *fs, const char *path), (fs, path), FSW_MKDIR, path, NULL, 0, 0, (void)0)
#undef FSW_WRAP
void __real_fsFileClose(FsFile *f);
void __wrap_fsFileClose(FsFile *f)
{
    fsw_slot *const s = fsw_begin(FSW_CLOSE, NULL, &f->s, 0, 0);
    fsw_map_drop(&f->s);   /* before the close: the server may hand the object id to another open at once */
    const int l = fsw_lock(s);
    __real_fsFileClose(f);
    fsw_unlock(l);
    fsw_end(s, 0);
}
void __real_fsDirClose(FsDir *d);
void __wrap_fsDirClose(FsDir *d)
{
    fsw_slot *const s = fsw_begin(FSW_DIRCLOSE, NULL, &d->s, 0, 0);
    fsw_map_drop(&d->s);
    const int l = fsw_lock(s);
    __real_fsDirClose(d);
    fsw_unlock(l);
    fsw_end(s, 0);
}

/* The watchdog's own session to the file service: opened once at start, never shared, never through the wraps. */
Result __real_fsFsCreateFile(FsFileSystem *fs, const char *path, s64 size, u32 option);
Result __real_fsFsDeleteFile(FsFileSystem *fs, const char *path);
Result __real_fsFsOpenFile(FsFileSystem *fs, const char *path, u32 mode, FsFile *out);
Result __real_fsFileWrite(FsFile *f, s64 off, const void *buf, u64 n, u32 option);
static Service fsw_srv;
static FsFileSystem fsw_sd;
static int fsw_sd_ok;
static Result fsw_open_own_session(void)
{
    u64 pid_placeholder = 0;
    Result rc = smGetService(&fsw_srv, "fsp-srv");
    if (R_SUCCEEDED(rc)) rc = serviceDispatchIn(&fsw_srv, 1, pid_placeholder, .in_send_pid = true);   /* SetCurrentProcess */
    if (R_SUCCEEDED(rc)) rc = serviceDispatch(&fsw_srv, 18, .out_num_objects = 1, .out_objects = &fsw_sd.s);   /* OpenSdCardFileSystem */
    if (R_SUCCEEDED(rc)) fsw_sd_ok = 1;
    else if (serviceIsActive(&fsw_srv)) serviceClose(&fsw_srv);
    return rc;
}
static Result fsw_write_file(const char *path, const char *text, size_t len)
{
    FsFile f;
    Result rc;
    if (!fsw_sd_ok) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    __real_fsFsDeleteFile(&fsw_sd, path);
    rc = __real_fsFsCreateFile(&fsw_sd, path, 0, 0);
    if (R_SUCCEEDED(rc)) rc = __real_fsFsOpenFile(&fsw_sd, path, FsOpenMode_Write | FsOpenMode_Append, &f);
    if (R_SUCCEEDED(rc)) {
        rc = __real_fsFileWrite(&f, 0, text, len, FsWriteOption_Flush);
        __real_fsFileClose(&f);
    }
    return rc;
}

static char fsw_buf[48 * 1024];
static size_t fsw_len;
static void fsw_put(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void fsw_put(const char *format, ...)
{
    va_list ap;
    if (fsw_len >= sizeof fsw_buf - 1) return;
    va_start(ap, format);
    const int n = vsnprintf(fsw_buf + fsw_len, sizeof fsw_buf - fsw_len, format, ap);
    va_end(ap);
    if (n > 0) fsw_len += (size_t)n < sizeof fsw_buf - fsw_len ? (size_t)n : sizeof fsw_buf - fsw_len - 1;
}
static const char *fsw_label(Handle h)
{
    const uint32_t count = hz_thread_count < HZ_THREAD_SLOTS ? hz_thread_count : HZ_THREAD_SLOTS;
    for (uint32_t i = 0; i < count; ++i)
        if (hz_thread_handles[i] == h) return hz_thread_labels[i][0] ? hz_thread_labels[i] : "(no label)";
    return "(not a remembered thread)";
}
static int fsw_thread_index(Handle h)
{
    const uint32_t count = hz_thread_count < HZ_THREAD_SLOTS ? hz_thread_count : HZ_THREAD_SLOTS;
    for (uint32_t i = 0; i < count; ++i) if (hz_thread_handles[i] == h) return (int)i;
    return -1;
}
static void fsw_main(void *arg);
static void fsw_report(unsigned stall, unsigned part, uint64_t now, uint64_t t0, uint64_t stall_since)
{
    const uint32_t n = __atomic_load_n(&fsw_slot_count, __ATOMIC_ACQUIRE) < FSW_SLOTS ? __atomic_load_n(&fsw_slot_count, __ATOMIC_ACQUIRE) : FSW_SLOTS;
    const Handle self = threadGetCurHandle();
    uint32_t order[FSW_SLOTS], k = 0;
    uint64_t age[FSW_SLOTS];
    fsw_len = 0;
    fsw_put("fs-watch stall %u report %u at t=%.3f s (watchdog clock), stuck for %.1f s; sessions %u, serial %d; "
            "fsw_main at %p (run-time address, for the load base)\n", stall, part, armTicksToNs(now - t0) / 1e9,
            armTicksToNs(now - stall_since) / 1e9, (unsigned)__nx_fs_num_sessions, fsw_serial, (void *)fsw_main);
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t st = __atomic_load_n(&fsw_slots[i].start, __ATOMIC_ACQUIRE);
        if (st) { age[i] = now > st ? now - st : 0; order[k++] = i; }
    }
    /* age = since entry; the line also says how much of it was spent in the call itself (past the serial mutex) */
    for (uint32_t a = 1; a < k; ++a)   /* oldest first */
        for (uint32_t b = a; b > 0 && age[order[b]] > age[order[b - 1]]; --b) { const uint32_t t = order[b]; order[b] = order[b - 1]; order[b - 1] = t; }
    fsw_put("in flight: %u call(s), oldest first\n", (unsigned)k);
    for (uint32_t j = 0; j < k; ++j) {
        const fsw_slot *s = &fsw_slots[order[j]];
        const uint64_t ipc = __atomic_load_n(&s->ipc, __ATOMIC_ACQUIRE);
        fsw_put("  %8.1f ms (in the call %8.1f ms)  %-9s off=%lld size=%llu '%s'  thread %d %s\n", armTicksToNs(age[order[j]]) / 1e6,
                ipc ? armTicksToNs(now > ipc ? now - ipc : 0) / 1e6 : 0.0,
                s->op < FSW_OPS ? fsw_op_name[s->op] : "?", (long long)s->off, (unsigned long long)s->size, s->path,
                fsw_thread_index(s->thread), fsw_label(s->thread));
    }
    fsw_put("last calls, newest first: ms op rc thread path\n");
    const uint32_t next = __atomic_load_n(&fsw_ring_next, __ATOMIC_ACQUIRE);
    for (uint32_t j = 1; j <= FSW_RING && j <= next; ++j) {
        const fsw_done *d = &fsw_ring[(next - j) % FSW_RING];
        fsw_put("  %8.1f ago %8.1f ms %-9s %08x %3d '%s'\n", armTicksToNs(now > d->end ? now - d->end : 0) / 1e6, d->dur_us / 1000.0,
                d->op < FSW_OPS ? fsw_op_name[d->op] : "?", (unsigned)d->rc, fsw_thread_index(d->thread), d->path);
    }
    fsw_put("totals: op calls max_ms >=100ms >=1s\n");
    for (int op = 0; op < FSW_OPS; ++op)
        if (fsw_count[op])
            fsw_put("  %-9s %llu %.1f %llu %llu\n", fsw_op_name[op], (unsigned long long)fsw_count[op], fsw_max_us[op] / 1000.0,
                    (unsigned long long)fsw_slow[op], (unsigned long long)fsw_stuck[op]);
    if (part == 1) {   /* where every thread is: pc/lr turn into functions with the saved ELF */
        const uint32_t count = hz_thread_count < HZ_THREAD_SLOTS ? hz_thread_count : HZ_THREAD_SLOTS;
        fsw_put("threads: index label pc lr sp\n");
        for (uint32_t i = 0; i < count; ++i) {
            ThreadContext ctx;
            const Handle h = hz_thread_handles[i];
            int got = 0;
            if (h == self) continue;
            mutexLock(&s_pause_lock);
            if (R_SUCCEEDED(svcSetThreadActivity(h, ThreadActivity_Paused))) {
                got = R_SUCCEEDED(svcGetThreadContext3(&ctx, h));
                svcSetThreadActivity(h, ThreadActivity_Runnable);
            }
            mutexUnlock(&s_pause_lock);
            if (got)
                fsw_put("  %3u %-24s pc %016lx lr %016lx sp %016lx\n", (unsigned)i, hz_thread_labels[i][0] ? hz_thread_labels[i] : "-",
                        (unsigned long)ctx.pc.x, (unsigned long)ctx.lr, (unsigned long)ctx.sp);
        }
        /* threads in a file call that the table does not hold (log writer, heartbeat, sensors, libnx's own) */
        for (uint32_t j = 0; j < k; ++j) {
            ThreadContext ctx;
            const Handle h = fsw_slots[order[j]].thread;
            int got = 0, seen = 0;
            if (h == self || fsw_thread_index(h) >= 0) continue;
            for (uint32_t m = 0; m < j; ++m) if (fsw_slots[order[m]].thread == h) seen = 1;
            if (seen) continue;
            mutexLock(&s_pause_lock);
            if (R_SUCCEEDED(svcSetThreadActivity(h, ThreadActivity_Paused))) {
                got = R_SUCCEEDED(svcGetThreadContext3(&ctx, h));
                svcSetThreadActivity(h, ThreadActivity_Runnable);
            }
            mutexUnlock(&s_pause_lock);
            if (got)
                fsw_put("  handle %08x (not in the table) pc %016lx lr %016lx sp %016lx\n", (unsigned)h,
                        (unsigned long)ctx.pc.x, (unsigned long)ctx.lr, (unsigned long)ctx.sp);
        }
    }
    char path[96];
    snprintf(path, sizeof path, "/switch/infamous2-port/logs/fs-hang-%u-%u.txt", stall, part);
    const Result rc = fsw_write_file(path, fsw_buf, fsw_len);
    fprintf(stderr, "[fs-watch] stall %u report %u: %s written, rc %08x\n", stall, part, path, (unsigned)rc);
}
static void fsw_main(void *arg)
{
    const char *e = getenv("PS3_HZ_FS_WATCH_MS");
    const int limit_ms = e && *e && atoi(e) >= 500 && atoi(e) <= 60000 ? atoi(e) : 3000;
    const uint64_t t0 = armGetSystemTick();
    uint64_t stall_since = 0, last_report = 0, last_line = t0;
    unsigned stalls = 0, part = 0;
    (void)arg;
    hz_tls_adopt();
    {
        char text[256];
        const Result rc = fsw_open_own_session();
        const int len = snprintf(text, sizeof text, "fs-watch on: limit %d ms, sessions %u, serial %d, own session rc %08x\n",
                                 limit_ms, (unsigned)__nx_fs_num_sessions, fsw_serial, (unsigned)rc);
        const Result wrc = fsw_write_file("/switch/infamous2-port/logs/fs-watch.txt", text, (size_t)len);
        fprintf(stderr, "[fs-watch] on: limit %d ms, %u libnx fs sessions, serial %d (HZ_FS_SERIAL), own session %08x, test write %08x\n",
                limit_ms, (unsigned)__nx_fs_num_sessions, fsw_serial, (unsigned)rc, (unsigned)wrc);
    }
    for (;;) {
        uint64_t oldest = 0;
        svcSleepThread(250000000ll);
        const uint64_t now = armGetSystemTick();
        const uint32_t n = __atomic_load_n(&fsw_slot_count, __ATOMIC_ACQUIRE) < FSW_SLOTS ? __atomic_load_n(&fsw_slot_count, __ATOMIC_ACQUIRE) : FSW_SLOTS;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t st = __atomic_load_n(&fsw_slots[i].ipc, __ATOMIC_ACQUIRE);   /* in the call, past the serial mutex */
            if (st && now > st && now - st > oldest) oldest = now - st;
        }
        const uint64_t oldest_ms = armTicksToNs(oldest) / 1000000u;
        if (oldest_ms >= (uint64_t)limit_ms) {
            if (!stall_since) { stall_since = now - oldest; ++stalls; part = 0; }
            if (stalls <= 8 && part < 3 && (!part || armTicksToNs(now - last_report) >= 10000000000ull)) {
                fsw_report(stalls, ++part, now, t0, stall_since);
                last_report = armGetSystemTick();
            }
        } else if (stall_since && oldest_ms < 1000) {
            if (stalls <= 8) {
                char text[160];
                const int len = snprintf(text, sizeof text, "fs-watch stall %u ended at t=%.3f s after %.1f s\n", stalls,
                                         armTicksToNs(now - t0) / 1e9, armTicksToNs(now - stall_since) / 1e9);
                char path[96];
                snprintf(path, sizeof path, "/switch/infamous2-port/logs/fs-hang-%u-end.txt", stalls);
                fsw_write_file(path, text, (size_t)len);
            }
            stall_since = 0;
        }
        if (!stall_since && oldest_ms < 500 && armTicksToNs(now - last_line) >= 10000000000ull) {
            char line[640];
            int len = snprintf(line, sizeof line, "[fs-watch] t=%llus calls (max ms, >=100ms, >=1s):",
                               (unsigned long long)(armTicksToNs(now - t0) / 1000000000ull));
            for (int op = 0; op < FSW_OPS && len > 0 && (size_t)len + 48 < sizeof line; ++op)
                if (fsw_count[op])
                    len += snprintf(line + len, sizeof line - (size_t)len, " %s %llu (%.0f, %llu, %llu)", fsw_op_name[op],
                                    (unsigned long long)fsw_count[op], fsw_max_us[op] / 1000.0,
                                    (unsigned long long)fsw_slow[op], (unsigned long long)fsw_stuck[op]);
            fprintf(stderr, "%s\n", line);
            last_line = now;
        }
    }
}
static void hz_fsw_start(void)
{
    static Thread watch;
    const char *e = getenv("HZ_FS_SERIAL"), *w = getenv("PS3_HZ_FS_WATCH"), *q = getenv("HZ_QUIET");
    if (e && *e && atoi(e) != 0) __atomic_store_n(&fsw_serial, 1, __ATOMIC_RELEASE);
    if ((q && *q && atoi(q) != 0) || (w && *w && !strcmp(w, "0"))) {
        fprintf(stderr, "[fs-watch] off; serial %d (HZ_FS_SERIAL)\n", fsw_serial);
        return;
    }
    if (R_SUCCEEDED(__real_threadCreate(&watch, fsw_main, NULL, NULL, 0x10000, 44, -2)) && R_FAILED(threadStart(&watch)))
        threadClose(&watch);
}

static void hz_hb_start_once(void)
{
    static Thread beat, sens;
    const char *e;
    if (__atomic_load_n(&s_hb_started, __ATOMIC_RELAXED)) return;
    if (__atomic_exchange_n(&s_hb_started, 1, __ATOMIC_ACQ_REL)) return;
    hz_fsw_start();                             /* hz-0.189 file-system watchdog (its own switches; independent of the heartbeat) */
    if (!hz_hb_wanted()) return;
    e = getenv("PS3_HZ_HEARTBEAT_MS");
    if (e && *e) { const int ms = atoi(e); if (ms >= 50 && ms <= 5000) s_hb_period_ms = ms; }
    e = getenv("PS3_HZ_HEARTBEAT_DIR");
    snprintf(s_hb_dir, sizeof s_hb_dir, "%s", e && *e ? e : "sdmc:/switch/infamous2-port/logs");
    fprintf(stderr, "[hz-hb] flight recorder on: %s/hb.log every %d ms (write + fsync per line), sensors in hb-sens.log every 2 s "
                    "(PS3_HZ_HEARTBEAT=0 turns it off)\n", s_hb_dir, s_hb_period_ms);
    if (R_SUCCEEDED(__real_threadCreate(&beat, hz_hb_main, NULL, NULL, 0x8000, 44, -2)) && R_FAILED(threadStart(&beat))) threadClose(&beat);
    e = getenv("PS3_HZ_HEARTBEAT_SENS");
    if (!(e && *e && !strcmp(e, "0")) && R_SUCCEEDED(__real_threadCreate(&sens, hz_hb_sens, NULL, NULL, 0x8000, 44, -2)) && R_FAILED(threadStart(&sens)))
        threadClose(&sens);
}
int hz_thread_priority = 59;
uint64_t hz_affinity_mask;
/* Priority by thread role, called by the engine on each thread as it starts (host_place.c,
 * ps3_host_place_self). Every thread starts at hz_thread_priority (59), where Horizon time-slices
 * every 10 ms; a thread at 58 takes a core as soon as it wakes. The main PPU thread polls its SPU
 * jobs with usleep(3) and the RSX thread waits on the GPU, so both used to lose up to 10 ms per
 * wake to busy SPU workers (run 24, hz-0.25: the main thread 44-58% asleep, the frame 200+ ms).
 * HZ_PRIO_MAIN / HZ_PRIO_RSX / HZ_PRIO_SPU / HZ_PRIO_PPU / HZ_PRIO_OTHER = 0..63 (lower runs
 * first); unset = main and RSX 58, the rest unchanged. Roles: host_place.h (0 main .. 4 other). */
static void hz_cores_apply_role(int role);
static void hz_cores_apply_name(const char *name);
static void hz_cores_apply_alias(int alias);
/* The engine's audio mixer thread (cellAudio.c audio_mix_thread_func, hz-0.34) asks for this at its start:
 * priority HZ_PRIO_AUDIO (default 57), ahead of the main / RSX threads (58) and everything else (59), so the
 * mixer runs when its block is due. It sleeps between blocks, so it takes little CPU. */
void hz_audio_thread_boost(void)
{
    const char *e = getenv("HZ_PRIO_AUDIO");
    const int prio = e && *e ? atoi(e) : 57;
    fprintf(stderr, "[hz] audio mixer thread: priority %d\n", prio);
    if (prio >= 0 && prio <= 63) svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
    hz_thread_class_self(HZ_CLS_MIXER, 1);
    hz_cores_apply_alias(HZ_ALIAS_MIXER);       /* PS3_HZ_CORES "mixer:<core>" */
}
/* Priority by guest thread name, called by the engine on each guest PPU thread as it starts
 * (sys_ppu_thread.c ppu_host_thread_proc, hz-0.37). HZ_PRIO_NAMES = "name:prio,name:prio" (exact
 * names, prio 0..63); unset = "AK::EventManager:57": the Wwise audio thread, which renders the next
 * blocks into the cellAudio ring. Run 36: the ring averaged 2.2 of 16 blocks filled and was empty in
 * 33% of samples while that thread waited at 59 behind busy SPU workers, so the sound chopped. */
void hz_ppu_thread_named(const char *name)
{
    if (name && !strcmp(name, "Game State Thread")) hz_mission_state_start();
    const char *e = getenv("HZ_PRIO_NAMES");
    /* hz-0.41: also called for each SPU thread with its group's name (lv2_register.c spu_exec_thread_proc).
     * "RADG5" is the game's sound mixer: a dedicated SPU group whose one thread runs only the relocatable
     * audio modules (relocmod_0090ce80, 008f7300, 00905b00; console run 41: busy in about 80% of its
     * samples, at 59 behind the SPU workers). 58 puts it with the main and RSX threads, ahead of the
     * workers; not 57, as it is busy enough to keep the main thread off a core. */
    /* hz-0.43: RADG5 is Bink, not audio (run 42: worse with it at 58). The relocmod audio jobs run in the
     * one-SPU SPURS instance, named "CellSpursKernelGroup/1" by lv2_register.c (the title's SPU count after
     * the slash). 58 as for RADG5: busy ~78%, so not ahead of the main thread. */
    const char *p = e && *e ? e : "AK::EventManager:57,CellSpursKernelGroup/1:58";
    const size_t n = name ? strlen(name) : 0;
    hz_thread_label_self(name, 1);
    hz_thread_class_self(hz_class_of_name(name), 1);
    hz_cores_apply_name(name);                  /* PS3_HZ_CORES "audio:<core>", "ak:<core>", "<thread name>:<core>" */
    if (!n || hz_core_mode != 2) return;
    while (*p) {
        const char *comma = strchr(p, ',');
        const char *colon;
        if (!comma) comma = p + strlen(p);
        /* The priority follows the LAST colon of the entry: names such as "AK::EventManager" hold colons. */
        for (colon = comma; colon > p && colon[-1] != ':'; --colon) {}
        --colon;
        if (colon >= p && *colon == ':' && (size_t)(colon - p) == n && !memcmp(p, name, n)) {
            const int prio = atoi(colon + 1);
            fprintf(stderr, "[hz] guest thread \"%s\": priority %d\n", name, prio);
            if (prio >= 0 && prio <= 63) svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
            return;
        }
        p = *comma ? comma + 1 : comma;
    }
}
/* Role 5 = vkrec (host_place.h PS3_PLACE_VKREC): the renderer's recording worker, a frame-critical thread like RSX (58). */
uint64_t hz_place_counts[HZ_ROLE_COUNT];
void hz_place_self(int role)
{
    static const char *const names[HZ_ROLE_COUNT] = {"HZ_PRIO_MAIN", "HZ_PRIO_RSX", "HZ_PRIO_SPU", "HZ_PRIO_PPU", "HZ_PRIO_OTHER", "HZ_PRIO_VKREC"};
    static const int defaults[HZ_ROLE_COUNT] = {58, 58, -1, -1, -1, 58};
    const char *e;
    int prio;
    hz_hb_start_once();                         /* hz-0.169 flight recorder: first thread of the process to be placed starts it, if wanted */
    if (role >= 0 && role < HZ_ROLE_COUNT) { hz_thread_label_self(names[role] + 8, 0); hz_thread_class_self(hz_class_of_role(role), 0); }
    if (role < 0 || role >= HZ_ROLE_COUNT || hz_core_mode != 2) return;
    e = getenv(names[role]);
    prio = e && *e ? atoi(e) : defaults[role];
    if (__atomic_fetch_add(&hz_place_counts[role], 1, __ATOMIC_RELAXED) == 0)
        fprintf(stderr, "[hz] thread role %s: priority %d%s\n", names[role] + 8, prio, prio < 0 ? " (unchanged, 59)" : "");
    if (prio >= 0 && prio <= 63) svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
    hz_cores_apply_role(role);                  /* PS3_HZ_CORES "<role>:<core>" */
}
uint64_t hz_sched_failures;     /* svcSetThreadCoreMask refusals */

/* PS3_HZ_CORES: preferred cores by role, alias or thread name (hz_place_table.h). Read once, by the first thread that asks; unset
 * leaves every path above and below exactly as it was (one atomic load per thread start). hz_core_mode 2 only: the other modes do not
 * give threads a preferred core. The thread keeps the wide affinity mask of __wrap_threadCreate (hz_affinity_mask, else every allowed
 * core), so an idle core still runs it; only the core it queues on changes. Horizon time-slices priority 59 on cores 0-2 only: a
 * priority 59 thread on core 3 runs until it blocks (inFAMOUS 1 runtime, Decisions 80-89), so core 3 suits one or two 58 threads. */
static hz_place_table hz_cores_table;
static int hz_cores_ready;
static Mutex hz_cores_lock;
static void hz_cores_init(void)
{
    mutexLock(&hz_cores_lock);
    if (!__atomic_load_n(&hz_cores_ready, __ATOMIC_ACQUIRE)) {
        const char *spec = getenv("PS3_HZ_CORES");
        char err[128];
        if (spec && *spec) {
            if (hz_place_parse(spec, &hz_cores_table, err, sizeof err) != 0) {
                fprintf(stderr, "[hz-cores] PS3_HZ_CORES=\"%s\" rejected: %s; thread placement stays as before\n", spec, err);
            } else if (hz_cores_table.count && hz_core_mode != 2) {
                fprintf(stderr, "[hz-cores] PS3_HZ_CORES=\"%s\" ignored: HZ_CORE_MODE is %d (the table needs 2)\n", spec, hz_core_mode);
                memset(&hz_cores_table, 0, sizeof hz_cores_table);
            } else if (hz_cores_table.count) {
                u64 allowed = 0;
                svcGetInfo(&allowed, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
                fprintf(stderr, "[hz-cores] PS3_HZ_CORES=\"%s\": %d entr%s, cores this process may use 0x%llx\n", spec, hz_cores_table.count,
                        hz_cores_table.count == 1 ? "y" : "ies", (unsigned long long)allowed);
                for (int i = 0; i < hz_cores_table.count; ++i) {
                    char line[128];
                    hz_place_describe(&hz_cores_table.e[i], line, sizeof line);
                    fprintf(stderr, "[hz-cores]   %s\n", line);
                }
            }
        }
        __atomic_store_n(&hz_cores_ready, 1, __ATOMIC_RELEASE);
    }
    mutexUnlock(&hz_cores_lock);
}
static int hz_cores_active(void)
{
    if (!__atomic_load_n(&hz_cores_ready, __ATOMIC_ACQUIRE)) hz_cores_init();
    return hz_cores_table.count > 0;
}
/* Applied by the thread itself (CUR_THREAD_HANDLE). */
static void hz_cores_apply(const hz_place_entry *entry, const char *what)
{
    static uint32_t logged, skipped;
    u64 allowed = hz_core_mask;
    u32 mask;
    Result rc;
    if (!entry || entry->core < 0) return;       /* "*": where the round-robin put it */
    if (!allowed) svcGetInfo(&allowed, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    if (!(allowed & (1ull << entry->core))) {
        if (__atomic_fetch_add(&skipped, 1, __ATOMIC_RELAXED) < 8)
            fprintf(stderr, "[hz-cores] %s -> core %d skipped: this process may use cores 0x%llx only\n", what, entry->core, (unsigned long long)allowed);
        return;
    }
    mask = entry->mask ? (u32)(entry->mask & allowed) : (u32)(hz_affinity_mask & allowed ? hz_affinity_mask & allowed : allowed);
    mask |= 1u << entry->core;
    rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, entry->core, mask);
    if (R_FAILED(rc)) {
        __atomic_fetch_add(&hz_sched_failures, 1, __ATOMIC_RELAXED);
        fprintf(stderr, "[hz-cores] %s: svcSetThreadCoreMask(core %d, mask 0x%x) failed 0x%x\n", what, entry->core, (unsigned)mask, (unsigned)rc);
        return;
    }
    if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 32)
        fprintf(stderr, "[hz-cores] %s (thread %d): preferred core %d, affinity 0x%x\n", what, hz_thread_slot_self(), entry->core, (unsigned)mask);
}
static void hz_cores_apply_role(int role)
{
    static const char *const roles[HZ_ROLE_COUNT] = {"role MAIN", "role RSX", "role SPU", "role PPU", "role OTHER", "role VKREC"};
    if (hz_cores_active() && role >= 0 && role < HZ_ROLE_COUNT) hz_cores_apply(hz_place_find_role(&hz_cores_table, role), roles[role]);
}
static void hz_cores_apply_name(const char *name)
{
    if (name && *name && hz_cores_active()) hz_cores_apply(hz_place_find_name(&hz_cores_table, name), name);
}
static void hz_cores_apply_alias(int alias)
{
    if (hz_cores_active()) hz_cores_apply(hz_place_find_alias(&hz_cores_table, alias), "mixer");
}
Result __wrap_threadCreate(Thread *t, ThreadFunc entry, void *arg, void *stack_mem, size_t stack_sz, int prio, int cpuid)
{
    Result rc;
    const int was_default = cpuid == -2;
    u64 allowed = 0;
    hz_thread_start *start = malloc(sizeof *start);
    if (!start) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    svcGetInfo(&allowed, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    hz_core_mask = allowed;
    if (was_default && hz_core_mode == 1) cpuid = hz_next_core();
    if (was_default && hz_core_mode == 2 && allowed) {
        static uint32_t counter;
        const u64 sliced = allowed & 7 ? allowed & 7 : allowed;
        int cores[4], count = 0;
        for (int core = 0; core < 4; ++core) if (sliced & (1ull << core)) cores[count++] = core;
        cpuid = cores[__atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED) % (uint32_t)count];
        if (hz_thread_priority >= 0 && hz_thread_priority <= 63) prio = hz_thread_priority;
    }
    if (cpuid >= 0 && cpuid < 4) __atomic_fetch_add(&hz_core_threads[cpuid], 1, __ATOMIC_RELAXED);
    start->entry = entry;
    start->arg = arg;
    rc = __real_threadCreate(t, hz_thread_entry, start, stack_mem, stack_sz, prio, cpuid);
    if (R_FAILED(rc)) { free(start); return rc; }
    {   /* remembered for the stall report (hz_thread_report) */
        const uint32_t slot = __atomic_fetch_add(&hz_thread_count, 1, __ATOMIC_RELAXED);
        if (slot < HZ_THREAD_SLOTS) {
            const uintptr_t stack_base = (uintptr_t)(t->stack_mirror ? t->stack_mirror : t->stack_mem);
            hz_thread_handles[slot] = t->handle; hz_thread_entries[slot] = (uintptr_t)entry;
            if (stack_base) { hz_thread_stack_high[slot] = stack_base + t->stack_sz; hz_thread_stack_low[slot] = stack_base; }
        }
    }
    if (was_default && hz_core_mode == 2 && allowed) {
        const u64 mask = hz_affinity_mask & allowed ? hz_affinity_mask & allowed : allowed;
        if (R_FAILED(svcSetThreadCoreMask(t->handle, cpuid, (u32)mask))) ++hz_sched_failures;
    }
    return rc;
}

/* Locks. newlib's pthread mutex is libnx's Mutex: when it is contended, unlock hands it to the
 * first waiter in the kernel, and that waiter may not run for a while. With many threads on few
 * cores every hot lock then turns into a queue ("lock convoy": 882 s of queueing in a 1200 s run
 * of the inFAMOUS 1 runtime; a barging lock took its loading screen from 3 fps to 25-30). Here a
 * thread first tries to take the lock itself for a short while (spinning, then yielding its
 * core), and only then queues in the kernel. Condition variables keep working: the lock word is
 * still libnx's. Linked with --wrap=pthread_mutex_lock. hz_lock_spins = 0 turns it off. */
int hz_lock_spins = 96;
int hz_lock_yields = 6;
uint64_t hz_lock_queued;        /* how often a lock still had to queue in the kernel */
int __real_pthread_mutex_lock(pthread_mutex_t *mutex);
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex)
{
    int rc = pthread_mutex_trylock(mutex);
    if (rc != EBUSY) return rc;
    for (int i = 0; i < hz_lock_spins; ++i) {
        __asm__ volatile("yield");
        rc = pthread_mutex_trylock(mutex);
        if (rc != EBUSY) return rc;
    }
    for (int i = 0; i < hz_lock_yields; ++i) {
        svcSleepThread(0);   /* give the core to another runnable thread of this priority */
        rc = pthread_mutex_trylock(mutex);
        if (rc != EBUSY) return rc;
    }
    __atomic_fetch_add(&hz_lock_queued, 1, __ATOMIC_RELAXED);
    return __real_pthread_mutex_lock(mutex);
}

/* The engine asks for 256 MiB host stacks for guest PPU threads and 16 MiB for SPU threads: on a
 * desktop that is address space, here every byte of a stack is real memory from the heap. Requests
 * above the cap are cut to it (linked with --wrap=pthread_attr_setstacksize). The cap is a guess
 * until the real depth of the lifted call chains is measured: an overflow is NOT detected. */
size_t hz_stack_cap_bytes = 4u << 20;
uint64_t hz_stack_clamped_count;
int __real_pthread_attr_setstacksize(pthread_attr_t *attr, size_t size);
int __wrap_pthread_attr_setstacksize(pthread_attr_t *attr, size_t size)
{
    if (size > hz_stack_cap_bytes) { size = hz_stack_cap_bytes; ++hz_stack_clamped_count; }
    return __real_pthread_attr_setstacksize(attr, size);
}

/* Detached threads. newlib's pthread_detach on libnx does not release anything when the thread
 * ends: its kernel thread object and its stack (heap memory here) stay for good. The engine
 * detaches every guest thread nobody joins, and the game starts a short-lived one for each save
 * or load ("Game State Thread") and for each movie (Bink). Console run 8: after 45 minutes every
 * pthread_create answered ENOMEM, the save thread never ran, and the game showed "There was an
 * error while saving." about three times a second.
 * So detaching is done here instead (linked with --wrap=pthread_create, pthread_detach and
 * pthread_exit): a detached thread stays joinable underneath, says when its function has
 * returned, and is joined -- which closes it and frees its stack -- at the next pthread_create. */
typedef struct hz_pthread {
    void *(*fn)(void *);
    void *arg;
    pthread_t thread;
    int detached, done;
    struct hz_pthread *next;
} hz_pthread;
static Mutex hz_pthread_lock;
static hz_pthread *hz_pthreads;
static __thread hz_pthread *hz_pthread_self;
uint64_t hz_pthread_stats[3];   /* created, reaped after detach, creations that failed */
int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg);
int __real_pthread_detach(pthread_t thread);
void __real_pthread_exit(void *value) __attribute__((noreturn));
static void *hz_pthread_main(void *raw)
{
    hz_pthread *record = raw;
    void *value;
    hz_pthread_self = record;
    value = record->fn(record->arg);
    __atomic_store_n(&record->done, 1, __ATOMIC_RELEASE);
    return value;
}
void __wrap_pthread_exit(void *value)
{
    if (hz_pthread_self) __atomic_store_n(&hz_pthread_self->done, 1, __ATOMIC_RELEASE);
    __real_pthread_exit(value);
}
int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
    hz_pthread *record = calloc(1, sizeof *record), *finished = NULL, **link;
    int rc;
    if (!record) return ENOMEM;
    record->fn = fn;
    record->arg = arg;
    mutexLock(&hz_pthread_lock);
    for (link = &hz_pthreads; *link;) {
        hz_pthread *r = *link;
        if (r->detached && __atomic_load_n(&r->done, __ATOMIC_ACQUIRE)) {
            *link = r->next; r->next = finished; finished = r;
        } else link = &r->next;
    }
    mutexUnlock(&hz_pthread_lock);
    while (finished) {      /* before the new thread is made: its stack may be the one freed here */
        hz_pthread *r = finished;
        finished = r->next;
        pthread_join(r->thread, NULL);
        free(r);
        __atomic_fetch_add(&hz_pthread_stats[1], 1, __ATOMIC_RELAXED);
    }
    mutexLock(&hz_pthread_lock);
    rc = __real_pthread_create(&record->thread, attr, hz_pthread_main, record);
    if (rc == 0) {
        *thread = record->thread;
        record->next = hz_pthreads; hz_pthreads = record;
        __atomic_fetch_add(&hz_pthread_stats[0], 1, __ATOMIC_RELAXED);
    }
    mutexUnlock(&hz_pthread_lock);
    if (rc != 0) {
        free(record);
        __atomic_fetch_add(&hz_pthread_stats[2], 1, __ATOMIC_RELAXED);
        fprintf(stderr, "[hz] pthread_create failed (%d): %llu created, %llu reaped, %u libnx threads so far\n", rc,
                (unsigned long long)hz_pthread_stats[0], (unsigned long long)hz_pthread_stats[1], (unsigned)hz_thread_count);
    }
    return rc;
}
int __wrap_pthread_detach(pthread_t thread)
{
    int found = 0;
    mutexLock(&hz_pthread_lock);
    for (hz_pthread *r = hz_pthreads; r; r = r->next)
        if (pthread_equal(r->thread, thread)) { r->detached = 1; found = 1; break; }
    mutexUnlock(&hz_pthread_lock);
    return found ? 0 : __real_pthread_detach(thread);
}

/* Reuse the profiler's kernel thread tick query. Both clock reads are on the caller. */
static uint64_t site_cpu_ticks(void) { return hz_thread_cpu_ticks(threadGetCurHandle()); }
static uint64_t site_wall_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
#include "hz_bertrand.inc"
#include "hz_anim_detail.inc"
