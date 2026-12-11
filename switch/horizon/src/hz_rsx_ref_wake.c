#include "../../../engine/include/ps3emu/rsx_ref_wake.h"
#include <switch.h>
#include <stdatomic.h>
#include <stdio.h>

enum WaitState { REF_IDLE, REF_ARMED, REF_QUEUED, REF_PUBLISHED };
enum WaitOutcome {
    READY, SIGNALED, CHANGED_BEFORE_PARK, TIMED_OUT, IDLE_TIMED_OUT, CANCELED, UNEXPECTED, OUTCOME_COUNT
};
enum { REF_WATCHDOG_NS = 200000, IDLE_WATCHDOG_NS = 1000000 };

static _Atomic bool enabled;
static bool count_diagnostics;
static bool extend_idle_wait;
static _Atomic int wait_word;
static _Atomic unsigned outcomes[OUTCOME_COUNT];
_Static_assert(sizeof(wait_word) == 4 && _Alignof(_Atomic int) >= 4,
               "Horizon address arbitration requires an aligned 32-bit word");

void hz_rsx_ref_configure(bool on, bool diagnostics, bool idle_wait)
{
    count_diagnostics = diagnostics;
    extend_idle_wait = idle_wait;
    atomic_store_explicit(&enabled, on, memory_order_release);
    if (on) fprintf(stderr, "[rsx-ref-wake] MAIN fence wake enabled, watchdog %u us, idle %u us\n",
                    REF_WATCHDOG_NS / 1000u, (idle_wait ? IDLE_WATCHDOG_NS : REF_WATCHDOG_NS) / 1000u);
}

bool hz_rsx_ref_enabled(void)
{
    return atomic_load_explicit(&enabled, memory_order_acquire);
}

static void record_outcome(enum WaitOutcome outcome)
{
    if (count_diagnostics) atomic_fetch_add_explicit(&outcomes[outcome], 1, memory_order_relaxed);
}

static void disable_on_error(const char *operation, Result rc)
{
    record_outcome(UNEXPECTED);
    if (atomic_exchange_explicit(&enabled, false, memory_order_acq_rel))
        fprintf(stderr, "[rsx-ref-wake] address %s failed (%x), restoring timed sleep\n",
                operation, (unsigned)rc);
}

static void notify_reference_progress(enum WaitState progress)
{
    if (atomic_exchange_explicit(&wait_word, progress, memory_order_release) == REF_ARMED) {
        const Result rc = svcSignalToAddress(&wait_word, SignalType_Signal, 0, 1);
        if (rc) disable_on_error("signal", rc);
    }
}

void hz_rsx_ref_queued(void)
{
    if (hz_rsx_ref_enabled() && extend_idle_wait) notify_reference_progress(REF_QUEUED);
}

void hz_rsx_ref_published(void)
{
    if (hz_rsx_ref_enabled()) notify_reference_progress(REF_PUBLISHED);
}

bool hz_rsx_ref_wait(const uint32_t *be_ref, uint32_t target, bool (*queue_pending)(void))
{
    if (!hz_rsx_ref_enabled()) return false;
    /* Earlier publications synchronize through this exchange. A later one
     * changes the kernel's expected value, even before MAIN is parked. */
    atomic_exchange_explicit(&wait_word, REF_ARMED, memory_order_acq_rel);
    const uint32_t current = __builtin_bswap32(__atomic_load_n(be_ref, __ATOMIC_RELAXED));
    if ((current - target) < UINT32_C(0x80000000)) {
        atomic_exchange_explicit(&wait_word, REF_IDLE, memory_order_acq_rel);
        record_outcome(READY);
        return true;
    }

    /* Arming precedes the queue check. A new entry undoes the arm even when
     * the empty-queue snapshot wins the race against the producer. */
    const bool idle = extend_idle_wait && !queue_pending();
    const Result rc = svcWaitForAddress(&wait_word, ArbitrationType_WaitIfEqual, REF_ARMED,
                                        idle ? IDLE_WATCHDOG_NS : REF_WATCHDOG_NS);
    atomic_exchange_explicit(&wait_word, REF_IDLE, memory_order_acq_rel);
    if (!rc) record_outcome(SIGNALED);
    else if (rc == KERNELRESULT(InvalidState)) record_outcome(CHANGED_BEFORE_PARK);
    else if (rc == KERNELRESULT(TimedOut)) record_outcome(idle ? IDLE_TIMED_OUT : TIMED_OUT);
    else if (rc == KERNELRESULT(Cancelled)) record_outcome(CANCELED);
    else {
        disable_on_error("wait", rc);
        return false;
    }
    return true;
}

void hz_rsx_ref_report(unsigned seconds)
{
    if (!count_diagnostics) return;
    unsigned delta[OUTCOME_COUNT];
    unsigned count = 0;
    for (unsigned i = 0; i < OUTCOME_COUNT; ++i) {
        delta[i] = atomic_exchange_explicit(&outcomes[i], 0, memory_order_relaxed);
        count += delta[i];
    }
    if (count)
        fprintf(stderr, "[rsx-ref-wake] t=%us ready=%u signaled=%u before_park=%u timeout=%u idle_timeout=%u cancelled=%u errors=%u\n",
                seconds, delta[READY], delta[SIGNALED], delta[CHANGED_BEFORE_PARK],
                delta[TIMED_OUT], delta[IDLE_TIMED_OUT], delta[CANCELED], delta[UNEXPECTED]);
}
