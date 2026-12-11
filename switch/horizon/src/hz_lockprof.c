/* Horizon layer: a recorder for contended libnx mutexes (HZ_LOCK_PROF).
 *
 * Why: in the run 190 profiles svcArbitrateLock and svcArbitrateUnlock took about 4.2% of all busy samples, 85% of them on the SPU pool
 * threads, all reached from libnx's mutexLock+50 / mutexUnlock+34. A profile sample holds only pc and lr, so it cannot say which mutex it
 * was or who took it. This file counts, per (mutex, call chain), how often a lock was found held and how long the caller then waited.
 *
 * Setting (read once, by a constructor that runs after env.txt is applied):
 *   HZ_LOCK_PROF=1   record contended locks and print [hz-lock] lines after each [hz-cpu10] line (every 10 s). A record is the mutex and the
 *                    return address of the lock call; no frame record and no x29 is read, so it is safe whatever the callers did with x29.
 *   HZ_LOCK_PROF=2   as 1, and also follow the frame records to name up to two callers above the lock call (the "up" addresses). Every
 *                    read stays inside the calling thread's stack (see Recording). Any other non-zero value counts as 1.
 *                    Default 0: the two wrappers below only jump to libnx's own functions (one load and one predictable branch).
 *
 * Linked with --wrap=mutexLock, --wrap=rmutexLock and --wrap=hz_cpu_log_10s (switch/scripts/link.sh). --wrap redirects references from other
 * object files, so these locks are seen: newlib's lock hooks (__syscall_lock_acquire, which pthread_mutex_lock and so
 * __wrap_pthread_mutex_lock in hz_tls.c reach through __libc_lock_acquire, and __syscall_lock_acquire_recursive for stdio, malloc and
 * recursive pthread mutexes), libnx's own files (thread, semaphore, rwlock, virtmem ...), the Vulkan driver archives and every object of
 * this port. libnx's mutex.o calls mutexLock from inside rmutexLock; that call stays in the object and is not redirected, which is why
 * rmutexLock is wrapped too. Every route ends in the real mutexLock (nothing here calls the wrapped names, so there is no recursion).
 * A lock that the pthread wrapper in hz_tls.c wins while spinning never reaches mutexLock and is not counted: what is counted is a
 * thread that gave up spinning and queued in the kernel (the same event as hz_lock_queued).
 *
 * Recording (any thread, no lock, no allocation, no logging in the wrappers): the wrapper first tries mutexTryLock; success returns at
 * once. On failure it notes the mutex address and the return address of the lock call; with HZ_LOCK_PROF=2 also up to two frames above it
 * (aarch64 frame records: [x29] = caller's x29, [x29 + 8] = return address). libnx and newlib are built by GCC, which leaves the frame
 * pointer out at -O2, so a caller's x29 may hold any value and is never trusted: a record is read only if it is 16-byte aligned, above the
 * previous one and entirely inside the stack of the calling thread, whose end is the end of the stack memory libnx recorded for the thread
 * (threadGetSelf), or, for a thread without one that holds sp (the main thread), the end of the readable mapped block svcQueryMemory
 * reports for sp, at most 256 KiB above sp; if neither is known the walk does not start. Then it times the real blocking lock with armGetSystemTick. The
 * (mutex, chain) pair is looked up in a fixed table by a hash: an empty slot is claimed with one compare-and-swap, its details are
 * written, and a release store publishes them; counts are relaxed atomic adds. A full table counts into "unslotted".
 * Printing runs on the main loop's thread, from __wrap_hz_cpu_log_10s, never in a wrapper.
 *
 * Reading a line: addresses are run-time addresses; "code offset" is the address minus the run-time address of __libnx_exception_handler,
 * the same code reference the sampling profiles store, so switch/tools/hz_profile.py-style symbolisation against the ELF works
 * (symbolise_locks.py, delivered with this change, does it for a whole log with nm). "caller" is the return address of the lock call:
 * for pthread mutexes it lies inside pthread_mutex_lock (newlib), and the first "up" is the code that called pthread_mutex_lock.
 * "waited" is wall time spent blocked, added over all threads, so it can exceed 1000 ms/s. Per window the line gives the change since the
 * previous report: "contended N/s" locks that found the mutex held, "waited X ms/s" time they then spent in the blocking lock. */
#include <switch.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum {
    HZ_LOCKPROF_SLOTS = 64,
    HZ_LOCKPROF_FRAMES = 3,
    HZ_LOCKPROF_CHAIN_LINES = 12,
    HZ_LOCKPROF_MUTEX_LINES = 6,
    HZ_LOCKPROF_FRAME_ALIGNMENT = 16,
    HZ_LOCKPROF_FRAME_RECORD_BYTES = 16,
    HZ_LOCKPROF_FALLBACK_STACK_BYTES = 0x40000,
    HZ_LOCKPROF_RECORD_CALLER = 1,
    HZ_LOCKPROF_RECORD_FRAMES = 2,
    HZ_LOCKPROF_OFFSET_TEXT_SIZE = 24,
    HZ_LOCKPROF_LINE_SIZE = 512
};

typedef struct {
    uint64_t key;                           /* 0 = free, else a hash of mutex and frames; claimed by compare-and-swap */
    uint32_t published;                     /* 1 once mutex and frame are written (release store); the reporter skips a slot until then */
    uintptr_t mutex;
    uintptr_t frame[HZ_LOCKPROF_FRAMES];    /* frame[0] = return address of the lock call, then the frames above it; 0 = not available */
    uint64_t contended;
    uint64_t waited_ticks;
} hz_lockprof_slot;

static int s_enabled;                       /* 0 off, else HZ_LOCKPROF_RECORD_CALLER or HZ_LOCKPROF_RECORD_FRAMES; written once, before main */
static uint64_t s_start_tick;
static hz_lockprof_slot s_slots[HZ_LOCKPROF_SLOTS];
static uint64_t s_unslotted_contended, s_unslotted_waited_ticks;

void __real_mutexLock(Mutex *mutex);
void __real_rmutexLock(RMutex *mutex);
void __real_hz_cpu_log_10s(unsigned seconds, const int busy[4]);
void __libnx_exception_handler(ThreadExceptionDump *ctx);

__attribute__((constructor(104))) static void hz_lockprof_configure(void)
{
    const char *value = getenv("HZ_LOCK_PROF");
    const int setting = value && *value ? atoi(value) : 0;
    s_start_tick = armGetSystemTick();
    if (setting != 0)
        __atomic_store_n(&s_enabled, setting == HZ_LOCKPROF_RECORD_FRAMES ? HZ_LOCKPROF_RECORD_FRAMES : HZ_LOCKPROF_RECORD_CALLER, __ATOMIC_RELAXED);
}

static uint64_t hz_lockprof_mix(uint64_t hash, uint64_t word)
{
    hash ^= word + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
    hash *= 0xbf58476d1ce4e5b9ull;
    return hash ^ (hash >> 31);
}

static uint64_t hz_lockprof_key(uintptr_t mutex, const uintptr_t *frames)
{
    uint64_t key = hz_lockprof_mix(0, mutex);
    for (int i = 0; i < HZ_LOCKPROF_FRAMES; ++i) key = hz_lockprof_mix(key, frames[i]);
    return key | 1u;
}

static hz_lockprof_slot *hz_lockprof_slot_for(uintptr_t mutex, const uintptr_t *frames)
{
    const uint64_t key = hz_lockprof_key(mutex, frames);
    uint32_t index = (uint32_t)(key >> 32);
    for (int probe = 0; probe < HZ_LOCKPROF_SLOTS; ++probe, ++index) {
        hz_lockprof_slot *slot = &s_slots[index % HZ_LOCKPROF_SLOTS];
        uint64_t seen = __atomic_load_n(&slot->key, __ATOMIC_ACQUIRE);
        if (seen == 0 && __atomic_compare_exchange_n(&slot->key, &seen, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            slot->mutex = mutex;
            for (int i = 0; i < HZ_LOCKPROF_FRAMES; ++i) slot->frame[i] = frames[i];
            __atomic_store_n(&slot->published, 1, __ATOMIC_RELEASE);
            return slot;
        }
        if (seen == key) return slot;   /* also the case when the compare-and-swap lost to a thread that claimed this very key */
    }
    return NULL;
}

static void hz_lockprof_add_wait(uintptr_t mutex, const uintptr_t *frames, uint64_t waited_ticks)
{
    hz_lockprof_slot *slot = hz_lockprof_slot_for(mutex, frames);
    uint64_t *contended = slot ? &slot->contended : &s_unslotted_contended;
    uint64_t *waited = slot ? &slot->waited_ticks : &s_unslotted_waited_ticks;
    __atomic_fetch_add(contended, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(waited, waited_ticks, __ATOMIC_RELAXED);
}

/* A frame record that may be read: 16-byte aligned, above the previous one, and all 16 bytes of it below stack_end. */
static int hz_lockprof_is_frame_record(uintptr_t record, uintptr_t previous, uintptr_t stack_end)
{
    return record % HZ_LOCKPROF_FRAME_ALIGNMENT == 0 && record > previous && stack_end >= HZ_LOCKPROF_FRAME_RECORD_BYTES &&
           record <= stack_end - HZ_LOCKPROF_FRAME_RECORD_BYTES;
}

/* The end (exclusive) of the stack that sp, an address on the calling thread's stack, lies in; 0 if that is not known. libnx keeps the
 * stack range of every thread made by threadCreate, which sp runs in through the mirror. A thread without a range that holds sp (the main
 * thread) gets the end of the readable mapped block the kernel reports for sp, at most HZ_LOCKPROF_FALLBACK_STACK_BYTES above it. */
static uintptr_t hz_lockprof_stack_end(uintptr_t sp)
{
    const Thread *self = threadGetSelf();
    const uintptr_t base = self ? (uintptr_t)(self->stack_mirror ? self->stack_mirror : self->stack_mem) : 0;
    MemoryInfo block;
    u32 page_info;
    uintptr_t block_end;
    if (base && sp >= base && sp - base < self->stack_sz) return base + self->stack_sz;
    if (R_FAILED(svcQueryMemory(&block, &page_info, sp)) || !(block.perm & Perm_R) || sp < block.addr || sp - block.addr >= block.size) return 0;
    block_end = (uintptr_t)(block.addr + block.size);
    return block_end - sp < HZ_LOCKPROF_FALLBACK_STACK_BYTES ? block_end : sp + HZ_LOCKPROF_FALLBACK_STACK_BYTES;
}

/* own_record is the frame record of the recording function that calls this (its own x29, so it is on the stack; checked anyway); the
 * records above it are those of the lock call's callers, whose saved x29 may be any value. Nothing at or above stack_end is read.
 * frames[0] is already set; frames[1..] get the return addresses found, and stay 0 where the chain stops. */
static void hz_lockprof_walk_frames(uintptr_t own_record, uintptr_t stack_end, uintptr_t *frames)
{
    uintptr_t previous = own_record, record;
    if (!hz_lockprof_is_frame_record(own_record, 0, stack_end)) return;
    record = ((const uintptr_t *)own_record)[0];
    for (int i = 1; i < HZ_LOCKPROF_FRAMES && hz_lockprof_is_frame_record(record, previous, stack_end); ++i) {
        frames[i] = ((const uintptr_t *)record)[1];
        previous = record;
        record = ((const uintptr_t *)record)[0];
    }
}

static void hz_lockprof_note_callers(uintptr_t own_record, uintptr_t *frames)
{
    if (__atomic_load_n(&s_enabled, __ATOMIC_RELAXED) == HZ_LOCKPROF_RECORD_FRAMES)
        hz_lockprof_walk_frames(own_record, hz_lockprof_stack_end(own_record), frames);
}

/* The wrappers reach these two by a plain jump (a tail call), so the return address and x29 here are those of the original caller. */
__attribute__((noinline)) static void hz_lockprof_mutex_lock(Mutex *mutex)
{
    uintptr_t frames[HZ_LOCKPROF_FRAMES] = { (uintptr_t)__builtin_return_address(0) };
    uint64_t start;
    if (mutexTryLock(mutex)) return;
    hz_lockprof_note_callers((uintptr_t)__builtin_frame_address(0), frames);
    start = armGetSystemTick();
    __real_mutexLock(mutex);
    hz_lockprof_add_wait((uintptr_t)mutex, frames, armGetSystemTick() - start);
}

__attribute__((noinline)) static void hz_lockprof_rmutex_lock(RMutex *mutex)
{
    uintptr_t frames[HZ_LOCKPROF_FRAMES] = { (uintptr_t)__builtin_return_address(0) };
    uint64_t start;
    if (mutexIsLockedByCurrentThread(&mutex->lock) || mutexTryLock(&mutex->lock)) {
        __real_rmutexLock(mutex);   /* the lock is already ours: libnx only counts the nesting */
        return;
    }
    hz_lockprof_note_callers((uintptr_t)__builtin_frame_address(0), frames);
    start = armGetSystemTick();
    __real_rmutexLock(mutex);
    hz_lockprof_add_wait((uintptr_t)mutex, frames, armGetSystemTick() - start);
}

void __wrap_mutexLock(Mutex *mutex)
{
    if (__builtin_expect(!__atomic_load_n(&s_enabled, __ATOMIC_RELAXED), 1)) { __real_mutexLock(mutex); return; }
    hz_lockprof_mutex_lock(mutex);
}

void __wrap_rmutexLock(RMutex *mutex)
{
    if (__builtin_expect(!__atomic_load_n(&s_enabled, __ATOMIC_RELAXED), 1)) { __real_rmutexLock(mutex); return; }
    hz_lockprof_rmutex_lock(mutex);
}

static void hz_lockprof_offset_text(char *out, uintptr_t address, uintptr_t code_ref)
{
    const int below = address < code_ref;
    snprintf(out, HZ_LOCKPROF_OFFSET_TEXT_SIZE, "%c0x%lx", below ? '-' : '+', (unsigned long)(below ? code_ref - address : address - code_ref));
}

/* order[] gets the indexes 0..count-1, the entry with the most waited ticks first */
static void hz_lockprof_sort_by_wait(uint32_t *order, const uint64_t *waited_ticks, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t at = i;
        while (at > 0 && waited_ticks[order[at - 1]] < waited_ticks[i]) { order[at] = order[at - 1]; --at; }
        order[at] = i;
    }
}

typedef struct { uintptr_t mutex; uint64_t contended, waited_ticks; unsigned chains; } hz_lockprof_mutex_total;

static void hz_lockprof_print_chain(unsigned seconds, const hz_lockprof_slot *slot, uint64_t contended, uint64_t waited_ticks,
                                    uintptr_t code_ref, double per_second, double ticks_to_ms)
{
    char offset[HZ_LOCKPROF_OFFSET_TEXT_SIZE], line[HZ_LOCKPROF_LINE_SIZE];
    int length;
    hz_lockprof_offset_text(offset, slot->mutex, code_ref);
    length = snprintf(line, sizeof line, "[hz-lock] t=%us mutex 0x%lx (code offset %s)", seconds, (unsigned long)slot->mutex, offset);
    for (int i = 0; i < HZ_LOCKPROF_FRAMES && slot->frame[i]; ++i) {
        hz_lockprof_offset_text(offset, slot->frame[i], code_ref);
        length += snprintf(line + length, sizeof line - (size_t)length, " %s 0x%lx (code offset %s)", i == 0 ? "caller" : "up",
                           (unsigned long)slot->frame[i], offset);
    }
    snprintf(line + length, sizeof line - (size_t)length, " contended %.1f/s, waited %.1f ms/s\n", (double)contended * per_second,
             (double)waited_ticks * ticks_to_ms * per_second);
    fputs(line, stderr);
}

static void hz_lockprof_print_mutex(unsigned seconds, const hz_lockprof_mutex_total *total, uintptr_t code_ref, double per_second,
                                    double ticks_to_ms)
{
    char offset[HZ_LOCKPROF_OFFSET_TEXT_SIZE];
    hz_lockprof_offset_text(offset, total->mutex, code_ref);
    fprintf(stderr, "[hz-lock] t=%us mutex 0x%lx (code offset %s) in total: contended %.1f/s, waited %.1f ms/s, %u call chain(s)\n", seconds,
            (unsigned long)total->mutex, offset, (double)total->contended * per_second,
            (double)total->waited_ticks * ticks_to_ms * per_second, total->chains);
}

/* One header line, the busiest call chains, then the busiest mutexes. Counts are the change since the previous report. */
static void hz_lockprof_report(unsigned seconds)
{
    static uint64_t last_contended[HZ_LOCKPROF_SLOTS], last_waited_ticks[HZ_LOCKPROF_SLOTS];
    static uint64_t last_unslotted_contended, last_unslotted_waited_ticks, last_report_tick;
    uint64_t delta_contended[HZ_LOCKPROF_SLOTS] = {0}, delta_waited_ticks[HZ_LOCKPROF_SLOTS] = {0};
    uint32_t order[HZ_LOCKPROF_SLOTS] = {0}, mutex_order[HZ_LOCKPROF_SLOTS] = {0}, chains = 0, mutexes = 0;
    hz_lockprof_mutex_total totals[HZ_LOCKPROF_SLOTS];
    const uint64_t now = armGetSystemTick();
    const uint64_t window_ticks = now - (last_report_tick ? last_report_tick : s_start_tick);
    const uintptr_t code_ref = (uintptr_t)&__libnx_exception_handler;
    uint64_t all_contended, all_waited_ticks, mutex_waited_ticks[HZ_LOCKPROF_SLOTS] = {0};
    uint64_t unslotted_contended, unslotted_waited_ticks;
    double per_second, ticks_to_ms;
    if (!window_ticks) return;
    per_second = (double)armGetSystemTickFreq() / (double)window_ticks;
    ticks_to_ms = 1000.0 / (double)armGetSystemTickFreq();
    unslotted_contended = __atomic_load_n(&s_unslotted_contended, __ATOMIC_RELAXED);
    unslotted_waited_ticks = __atomic_load_n(&s_unslotted_waited_ticks, __ATOMIC_RELAXED);
    all_contended = unslotted_contended - last_unslotted_contended;
    all_waited_ticks = unslotted_waited_ticks - last_unslotted_waited_ticks;
    for (uint32_t i = 0; i < HZ_LOCKPROF_SLOTS; ++i) {
        const uint64_t contended = __atomic_load_n(&s_slots[i].contended, __ATOMIC_RELAXED);
        const uint64_t waited_ticks = __atomic_load_n(&s_slots[i].waited_ticks, __ATOMIC_RELAXED);
        if (!__atomic_load_n(&s_slots[i].published, __ATOMIC_ACQUIRE)) continue;
        if (contended > last_contended[i]) {
            delta_contended[chains] = contended - last_contended[i];
            delta_waited_ticks[chains] = waited_ticks - last_waited_ticks[i];
            order[chains] = i;
            all_contended += delta_contended[chains];
            all_waited_ticks += delta_waited_ticks[chains];
            ++chains;
        }
        last_contended[i] = contended;
        last_waited_ticks[i] = waited_ticks;
    }
    fprintf(stderr, "[hz-lock] t=%us window %.1f s, code ref 0x%lx, %u call chain(s) contended: %.1f/s, waited %.1f ms/s in total, "
            "%.1f/s in no table slot\n", seconds, (double)window_ticks / (double)armGetSystemTickFreq(), (unsigned long)code_ref, chains,
            (double)all_contended * per_second, (double)all_waited_ticks * ticks_to_ms * per_second,
            (double)(unslotted_contended - last_unslotted_contended) * per_second);
    {
        uint32_t by_wait[HZ_LOCKPROF_SLOTS] = {0};
        hz_lockprof_sort_by_wait(by_wait, delta_waited_ticks, chains);
        for (uint32_t n = 0; n < chains; ++n) {
            const uint32_t entry = by_wait[n];
            const hz_lockprof_slot *slot = &s_slots[order[entry]];
            uint32_t at = 0;
            if (n < HZ_LOCKPROF_CHAIN_LINES)
                hz_lockprof_print_chain(seconds, slot, delta_contended[entry], delta_waited_ticks[entry], code_ref, per_second, ticks_to_ms);
            while (at < mutexes && totals[at].mutex != slot->mutex) ++at;
            if (at == mutexes) {
                totals[mutexes] = (hz_lockprof_mutex_total){ .mutex = slot->mutex };
                ++mutexes;
            }
            totals[at].contended += delta_contended[entry];
            totals[at].waited_ticks += delta_waited_ticks[entry];
            ++totals[at].chains;
        }
    }
    for (uint32_t i = 0; i < mutexes; ++i) mutex_waited_ticks[i] = totals[i].waited_ticks;
    hz_lockprof_sort_by_wait(mutex_order, mutex_waited_ticks, mutexes);
    for (uint32_t n = 0; n < mutexes && n < HZ_LOCKPROF_MUTEX_LINES; ++n)
        hz_lockprof_print_mutex(seconds, &totals[mutex_order[n]], code_ref, per_second, ticks_to_ms);
    last_unslotted_contended = unslotted_contended;
    last_unslotted_waited_ticks = unslotted_waited_ticks;
    last_report_tick = now;
}

void __wrap_hz_cpu_log_10s(unsigned seconds, const int busy[4])
{
    __real_hz_cpu_log_10s(seconds, busy);
    if (__atomic_load_n(&s_enabled, __ATOMIC_RELAXED)) hz_lockprof_report(seconds);
}
