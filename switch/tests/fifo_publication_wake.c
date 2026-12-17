#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <switch.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "hz_fifo_wake.h"

static _Atomic int in_park, wait_calls, signal_calls, publications;
static int ready, publish_in_check, publish_before_park, route_calls, kernel_wait_failure;

void cellGcm_route_sleep(unsigned us, int is_ready) {
    ++route_calls;
    if (!is_ready) hz_fifo_idle_wait(us);
}
void cellGcm_route_put_written(void) { ++publications; }
int cellGcm_fifo_prepare_wait(unsigned *us) { (void)us;
    if (publish_in_check) { publish_in_check = 0; hz_fifo_guest_put(); }
    return ready;
}
int svcWaitForAddress(void *word, int type, int64_t expected, int64_t ns) {
    assert(type == 2);
    ++wait_calls;
    if (kernel_wait_failure) return 999;
    if (publish_before_park) { publish_before_park = 0; hz_fifo_guest_put(); }
    atomic_store(&in_park, 1);
    struct timespec timeout = {ns / 1000000000, ns % 1000000000};
    int result = syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, (int)expected, &timeout, NULL, 0);
    if (!result) return 0;
    if (errno == EAGAIN) return KERNELRESULT(InvalidState);
    if (errno == ETIMEDOUT) return KERNELRESULT(TimedOut);
    return 999;
}
int svcSignalToAddress(void *word, int type, int unused, int count) {
    assert(type == 0 && unused == 0 && count == 1);
    ++signal_calls;
    return syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0);
}
static int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
static void *producer(void *unused) {
    (void)unused;
    while (!atomic_load(&in_park)) sched_yield();
    usleep(2000);
    hz_fifo_guest_put();
    return NULL;
}
int main(void) {
    hz_fifo_configure_wake(1);
    for (int trace = 0; trace <= 1; ++trace) {
        ready = 1;
        hz_fifo_guest_put();
        int waits = wait_calls;
        hz_fifo_frame_wait(250000, 1, trace);
        assert(wait_calls == waits);
        ready = 0;
        int signals = signal_calls;
        int64_t start = now_us();
        publish_in_check = 1;
        hz_fifo_frame_wait(250000, 1, trace);
        assert(signal_calls == signals + 1 && now_us() - start < 180000);
        start = now_us();
        publish_before_park = 1;
        hz_fifo_frame_wait(250000, 1, trace);
        assert(!publish_before_park && now_us() - start < 180000);
        in_park = 0;
        pthread_t thread;
        assert(!pthread_create(&thread, NULL, producer, NULL));
        start = now_us();
        hz_fifo_frame_wait(250000, 1, trace);
        assert(!pthread_join(thread, NULL) && now_us() - start < 180000);
        start = now_us();
        hz_fifo_frame_wait(3000, 1, trace);
        assert(now_us() - start >= 2500);
        assert(publications == (trace + 1)*4);
    }
    assert(route_calls == 5);
    hz_fifo_configure_wake(0);
    int waits = wait_calls, signals = signal_calls;
    hz_fifo_guest_put();
    int64_t start = now_us();
    hz_fifo_frame_wait(3000, 1, 0);
    assert(now_us() - start >= 2500 && signal_calls == signals && wait_calls == waits);
    assert(publications == 9);
    hz_fifo_configure_wake(1);
    kernel_wait_failure = 1;
    start = now_us();
    hz_fifo_frame_wait(3000, 1, 0);
    assert(now_us() - start >= 2500 && wait_calls == waits + 1);
    hz_fifo_frame_wait(500, 1, 0);
    assert(wait_calls == waits + 1);
}
