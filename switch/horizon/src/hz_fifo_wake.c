#include "hz_fifo_wake.h"
#include <switch.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

extern int cellGcm_fifo_prepare_wait(unsigned *wait_us);
extern void cellGcm_route_sleep(unsigned us, int ready);
extern void cellGcm_route_put_written(void);

enum wait_state { IDLE, ARMED_FOR_PUT, PUT_PUBLISHED };
static _Atomic int wake_enabled;
static _Atomic int wait_word;
_Static_assert(sizeof(wait_word) == 4 && _Alignof(_Atomic int) >= 4,
               "Horizon address arbitration requires an aligned 32-bit word");

void hz_fifo_configure_wake(int enabled)
{
    atomic_store_explicit(&wake_enabled, enabled, memory_order_release);
    fprintf(stderr, "[fifo-wake] publication wake %s\n", enabled ? "enabled" : "disabled");
}

void hz_fifo_guest_put(void)
{
    /* Timestamp the completed guest store before the consumer can wake. */
    cellGcm_route_put_written();
    if (!atomic_load_explicit(&wake_enabled, memory_order_acquire)) return;
    if (atomic_exchange_explicit(&wait_word, PUT_PUBLISHED, memory_order_release) == ARMED_FOR_PUT)
        svcSignalToAddress(&wait_word, SignalType_Signal, 0, 1);
}

void hz_fifo_idle_wait(unsigned us)
{
    if (!atomic_load_explicit(&wake_enabled, memory_order_acquire)) {
        usleep(us);
        return;
    }
    /* The kernel rechecks the word as it parks. A PUT after the readiness check
     * but before the syscall changes the word, so the thread cannot miss it. */
    Result result = svcWaitForAddress(&wait_word, ArbitrationType_WaitIfEqual, ARMED_FOR_PUT,
                                      (int64_t)us * 1000);
    if (result && result != KERNELRESULT(InvalidState) && result != KERNELRESULT(TimedOut) &&
        result != KERNELRESULT(Cancelled)) {
        fprintf(stderr, "[fifo-wake] address wait failed (%x), reverting to timed polling\n",
                (unsigned)result);
        atomic_store_explicit(&wake_enabled, 0, memory_order_release);
        usleep(us);
    }
}

void hz_fifo_frame_wait(unsigned us, int check_ready, int route_timing)
{
    /* Only the frame clock waits. The exchange pairs with guest stores made
     * before arming; stores after this point change the kernel's predicate. */
    int armed = atomic_load_explicit(&wake_enabled, memory_order_acquire);
    if (armed) atomic_exchange_explicit(&wait_word, ARMED_FOR_PUT, memory_order_acq_rel);
    int ready = check_ready && cellGcm_fifo_prepare_wait(&us);
    if (route_timing) cellGcm_route_sleep(us, ready);
    else if (!ready) hz_fifo_idle_wait(us);
    if (armed) atomic_exchange_explicit(&wait_word, IDLE, memory_order_acq_rel);
}
