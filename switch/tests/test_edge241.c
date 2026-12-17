/* Standalone sampling and worker isolation test for edge223_trace.h. */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#define NOINL __attribute__((noinline))
#define unlikely(x) __builtin_expect(!!(x), 0)

static uint64_t em_clock_ns(void)
{
    struct timespec t;
    assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}
#include "edge223_trace.h"

static void *sample_worker(void *arg)
{
    unsigned *id = arg;
    assert(g_edge241_enabled && !edge241_timer());
    *id = edge241_id();

    /* A displaced segment must never leak elapsed or copy counters. */
    do {
        edge241_begin();
        if (t_edge241.sampling) break;
        edge241_end();
    } while (1);
    t_edge241.window.stage = 123456;
    unsigned sampled = 0;
    for (unsigned i = 0; i < EDGE241_WINDOW; i++) {
        edge241_begin();
        assert(*id == edge241_id());
        assert(t_edge241.window.segments == i);
        assert(t_edge241.window.stage == sampled);
        if (edge241_timer()) {
            t_edge241.window.stage++;
            sampled++;
        }
        edge241_end();
        assert(!edge241_timer());
        if (!((i+1) % EDGE241_GROUP)) assert(sampled == (i+1)/EDGE241_GROUP);
    }
    assert(sampled == 64);
    assert(t_edge241.window.start == 0);
    assert(t_edge241.window.stage == 0);
    return NULL;
}
int main(void)
{
    enum { THREADS = 4 };
    unsigned ids[THREADS] = {0};
    pthread_t workers[THREADS];
    assert(!g_edge241_enabled);
    g_edge241_enabled = 1;
    for (unsigned i = 0; i < THREADS; i++)
        assert(!pthread_create(&workers[i], NULL, sample_worker, &ids[i]));
    for (unsigned i = 0; i < THREADS; i++) {
        assert(!pthread_join(workers[i], NULL));
        assert(ids[i]);
        for (unsigned j = 0; j < i; j++) assert(ids[i] != ids[j]);
    }
    assert(!t_edge241.id);
    return 0;
}
