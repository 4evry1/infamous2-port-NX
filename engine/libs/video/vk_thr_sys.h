/*
 * ps3recomp - the platform layer of the threaded Vulkan recorder (vk_threaded_rec.h, vk_threaded_be.h).
 *
 * The recorder was written for Windows (WaitOnAddress, Interlocked*, __rdtsc, CreateThread). This header keeps
 * everything it needs from the operating system in one place, so the recorder itself is plain C with __atomic
 * builtins:
 *
 *   vkt_wait32 / vkt_wake32   sleep on a 32-bit word while it holds an expected value / wake sleepers.
 *                             Horizon: svcWaitForAddress (ArbitrationType_WaitIfEqual) / svcSignalToAddress.
 *                             Linux: FUTEX_WAIT / FUTEX_WAKE. Windows: WaitOnAddress / WakeByAddress*.
 *                             Elsewhere: a bounded poll (correct, not efficient).
 *   vkt_now_ns                a monotonic clock in nanoseconds. Horizon: cntpct_el0 and cntfrq_el0 (the only
 *                             counter registers EL0 may read there; cntvct_el0 hangs the console and is never
 *                             used). Elsewhere clock_gettime / QueryPerformanceCounter.
 *   vkt_relax                 the spin-loop hint (yield on AArch64, pause on x86).
 *   vkt_thread_*              one thread, started with a stack size, joined at shutdown.
 *   VKT_TLS                   thread-local storage class.
 *
 * Every wait takes a timeout and may return early or late: callers re-check their condition (the recorder also
 * uses the timeout as its safety net against a lost wake-up). Nothing here spins for long: the recorder's spins are
 * bounded by vkt_now_ns deadlines of a few microseconds, after which a thread sleeps on a word.
 */
#ifndef PS3RECOMP_VK_THR_SYS_H
#define PS3RECOMP_VK_THR_SYS_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <limits.h>

#if defined(_WIN32)
#  include <windows.h>
#  include <intrin.h>
#  pragma comment(lib, "synchronization.lib")   /* WaitOnAddress / WakeByAddressSingle */
#  define VKT_WIN 1
#  define VKT_TLS __declspec(thread)
#else
#  include <pthread.h>
#  include <sched.h>
#  include <unistd.h>
#  define VKT_TLS __thread
#  if defined(__SWITCH__) && !defined(VKT_HOST_TEST)   /* VKT_HOST_TEST: a Linux test build that defines __SWITCH__ to compile the Switch-only paths */
#    define VKT_HORIZON 1
/* libnx's prototypes (the same declarations as engine/libs/spurs/wws_sync.h) */
extern uint32_t svcWaitForAddress(void* address, uint32_t arb_type, int32_t value, int64_t timeout);
extern uint32_t svcSignalToAddress(void* address, uint32_t signal_type, int32_t value, int32_t count);
#  elif defined(__linux__)
#    include <linux/futex.h>
#    include <sys/syscall.h>
#    define VKT_LINUX 1
#  endif
#endif

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#  error "the recorder waits on the low 32-bit half of a 64-bit position: little-endian only"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- clock, relax ------------------------------------------------------------------------------------------- */
static inline uint64_t vkt_now_ns(void)
{
#if defined(VKT_WIN)
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
#elif defined(VKT_HORIZON) && defined(__aarch64__)
    uint64_t c, f;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(c));      /* EL0-readable; never cntvct_el0 */
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (!f) f = 19200000u;
    return (c / f) * 1000000000ull + ((c % f) * 1000000000ull) / f;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static inline void vkt_relax(void)
{
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static inline void vkt_yield(void)
{
#if defined(VKT_WIN)
    SwitchToThread();
#else
    sched_yield();
#endif
}

/* ---- the kernel word wait ----------------------------------------------------------------------------------
 * vkt_wait32: sleep while *a == expect, for at most timeout_ns (< 0: no limit). It may return early or late.
 * vkt_wake32: wake up to n sleepers on *a (n >= INT_MAX: all). The word must be 4-byte aligned. */
static inline void vkt_wait32(uint32_t* a, uint32_t expect, int64_t timeout_ns)
{
#if defined(VKT_WIN)
    DWORD ms = INFINITE;
    if (timeout_ns >= 0) { const int64_t m = (timeout_ns + 999999) / 1000000; ms = (DWORD)(m > 0x7FFFFFFF ? 0x7FFFFFFF : m); }
    WaitOnAddress((volatile VOID*)a, &expect, sizeof expect, ms);
#elif defined(VKT_HORIZON)
    svcWaitForAddress((void*)a, 2 /* ArbitrationType_WaitIfEqual */, (int32_t)expect, timeout_ns < 0 ? -1 : timeout_ns);
#elif defined(VKT_LINUX)
    struct timespec ts;
    if (timeout_ns >= 0) { ts.tv_sec = (time_t)(timeout_ns / 1000000000ll); ts.tv_nsec = (long)(timeout_ns % 1000000000ll); }
    syscall(SYS_futex, a, FUTEX_WAIT_PRIVATE, expect, timeout_ns >= 0 ? &ts : NULL, NULL, 0);
#else
    const uint64_t t0 = vkt_now_ns();
    while (__atomic_load_n(a, __ATOMIC_ACQUIRE) == expect) {
        if (timeout_ns >= 0 && (int64_t)(vkt_now_ns() - t0) >= timeout_ns) return;
        usleep(50);
    }
#endif
}

static inline void vkt_wake32(uint32_t* a, int n)
{
#if defined(VKT_WIN)
    if (n == 1) WakeByAddressSingle((PVOID)a); else WakeByAddressAll((PVOID)a);
#elif defined(VKT_HORIZON)
    svcSignalToAddress((void*)a, 0 /* SignalType_Signal */, 0, n >= INT_MAX ? -1 : n);
#elif defined(VKT_LINUX)
    syscall(SYS_futex, a, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0);
#else
    (void)a; (void)n;
#endif
}

/* ---- one worker thread -------------------------------------------------------------------------------------- */
typedef struct vkt_start { void (*fn)(void*); void* arg; } vkt_start;
#if defined(VKT_WIN)
typedef struct vkt_thread { HANDLE h; DWORD tid; } vkt_thread;
static DWORD WINAPI vkt_tramp(LPVOID p)
{
    const vkt_start s = *(vkt_start*)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
/* 0 on success */
static inline int vkt_thread_start(vkt_thread* t, void (*fn)(void*), void* arg, size_t stack_bytes)
{
    vkt_start* s = (vkt_start*)malloc(sizeof *s);
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    t->h = CreateThread(NULL, stack_bytes, vkt_tramp, s, 0, &t->tid);
    if (!t->h) { free(s); return -1; }
    return 0;
}
static inline void vkt_thread_join(vkt_thread* t, unsigned timeout_ms)
{
    if (!t->h) return;
    WaitForSingleObject(t->h, timeout_ms);
    CloseHandle(t->h);
    t->h = NULL;
}
static inline void vkt_thread_detach(vkt_thread* t)
{
    if (t->h) { CloseHandle(t->h); t->h = NULL; }
}
static inline unsigned long vkt_thread_id(const vkt_thread* t) { return (unsigned long)t->tid; }
static inline unsigned long vkt_self_id(void) { return (unsigned long)GetCurrentThreadId(); }
#else
typedef struct vkt_thread { pthread_t th; int started; } vkt_thread;
static void* vkt_tramp(void* p)
{
    const vkt_start s = *(vkt_start*)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}
static inline int vkt_thread_start(vkt_thread* t, void (*fn)(void*), void* arg, size_t stack_bytes)
{
    vkt_start* s = (vkt_start*)malloc(sizeof *s);
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (stack_bytes) pthread_attr_setstacksize(&attr, stack_bytes);   /* Horizon clamps it to hz_stack_cap_bytes */
    const int rc = pthread_create(&t->th, &attr, vkt_tramp, s);
    pthread_attr_destroy(&attr);
    if (rc != 0) { free(s); t->started = 0; return -1; }
    t->started = 1;
    return 0;
}
static inline void vkt_thread_join(vkt_thread* t, unsigned timeout_ms)
{
    (void)timeout_ms;                       /* pthread_join has no timeout: the caller has told the thread to quit */
    if (!t->started) return;
    pthread_join(t->th, NULL);
    t->started = 0;
}
static inline void vkt_thread_detach(vkt_thread* t)
{
    if (t->started) { pthread_detach(t->th); t->started = 0; }
}
static inline unsigned long vkt_thread_id(const vkt_thread* t) { return (unsigned long)(uintptr_t)t->th; }
static inline unsigned long vkt_self_id(void) { return (unsigned long)(uintptr_t)pthread_self(); }
#endif

/* ---- the ring's memory (page aligned) ----------------------------------------------------------------------- */
static inline void* vkt_alloc_ring(size_t bytes)
{
#if defined(VKT_WIN)
    return VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void* p = NULL;
    if (posix_memalign(&p, 4096, bytes) != 0) return NULL;
    return p;
#endif
}
static inline void vkt_free_ring(void* p)
{
#if defined(VKT_WIN)
    if (p) VirtualFree(p, 0, MEM_RELEASE);
#else
    free(p);
#endif
}

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_VK_THR_SYS_H */
