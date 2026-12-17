/* The game's lighting coordinator in func_00350864 uses stages 0..4.
 * Waking a poll only brings forward its next visit to the original state machine. */
#include "../../../engine/include/ps3emu/hz_light_wake.h"
#include <switch.h>
#include <stdatomic.h>
#include <stdio.h>

enum {
    LIGHT_THREAD = 9, MAIN_THREAD = 1, MAIN_POLL = 0x001EF2A0,
    LIGHT_FIRST_POLL = 0x00350C54, LIGHT_REPEAT_POLL = 0x00350C88,
    BUFFER_INDEX = 0x110, LABEL_POINTERS = 0x184, BUFFER_TARGETS = 0x190,
    LIGHT_STAGE = 0x318, FINISHED = 4,
    FIRST_LABEL = 0x850, SECOND_LABEL = 0x860,
    MAIN_WATCHDOG_US = 4000, MAX_STAGE_SLEEP_US = 1000
};

static bool enabled; /* Configured at startup before either guest thread runs. */
enum Outcome { READY, SIGNALED, CHANGED, WATCHDOG, CANCELED, FAILED, OUTCOMES };
static _Atomic unsigned outcomes[2][OUTCOMES];
static _Atomic unsigned signal_errors;

void hz_light_configure(bool on)
{
    enabled = on;
    if (on) fprintf(stderr, "[light-wake] lighting stage and label wakes enabled\n");
}

static uint32_t read_guest_word(const uint8_t *address)
{
    return __builtin_bswap32(__atomic_load_n((const uint32_t *)address, __ATOMIC_ACQUIRE));
}

static bool wait_for_word(unsigned worker, uint8_t *word, uint32_t target, unsigned timeout_us)
{
    const uint32_t seen = read_guest_word(word);
    enum Outcome outcome = READY;
    if (worker ? seen < target : seen != target) {
        const Result rc = svcWaitForAddress(word, ArbitrationType_WaitIfEqual,
                                            (int32_t)__builtin_bswap32(seen), (int64_t)timeout_us * 1000);
        if (!rc) outcome = SIGNALED;
        else if (rc == KERNELRESULT(InvalidState)) outcome = CHANGED;
        else if (rc == KERNELRESULT(TimedOut)) outcome = WATCHDOG;
        else if (rc == KERNELRESULT(Cancelled)) outcome = CANCELED;
        else outcome = FAILED;
    }
    atomic_fetch_add_explicit(&outcomes[worker][outcome], 1, memory_order_relaxed);
    return outcome != FAILED;
}

bool hz_light_wait(uint64_t tid, uint64_t return_pc, uint64_t sleep_us,
                   uint8_t *object, uint8_t *label_window, uint32_t guest_label_base)
{
    if (!enabled) return false;
    if (tid == MAIN_THREAD && return_pc == MAIN_POLL && sleep_us == 10)
        return wait_for_word(0, object + LIGHT_STAGE, FINISHED, MAIN_WATCHDOG_US);
    if (tid != LIGHT_THREAD || (return_pc != LIGHT_FIRST_POLL && return_pc != LIGHT_REPEAT_POLL) ||
        sleep_us == 0 || sleep_us > MAX_STAGE_SLEEP_US) return false;

    const uint32_t stage = read_guest_word(object + LIGHT_STAGE);
    if (stage > 1) return false;
    const uint32_t label_offset = stage == 0 ? FIRST_LABEL : SECOND_LABEL;
    if (read_guest_word(object + LABEL_POINTERS + stage * 4) != guest_label_base + label_offset)
        return false;
    const uint32_t buffer = read_guest_word(object + BUFFER_INDEX);
    if (buffer > 1) return false;
    const uint32_t target = read_guest_word(object + BUFFER_TARGETS + (1 - buffer) * 4);
    return wait_for_word(1, label_window + label_offset, target, (unsigned)sleep_us);
}

static void wake_after_store(void *word)
{
    atomic_thread_fence(memory_order_release);
    if (svcSignalToAddress(word, SignalType_Signal, 0, 1))
        atomic_fetch_add_explicit(&signal_errors, 1, memory_order_relaxed);
}

void hz_light_label_published(void *word, uint32_t offset)
{
    if (enabled && (offset == FIRST_LABEL || offset == SECOND_LABEL)) wake_after_store(word);
}

void hz_light_stage_published(void *word)
{
    if (enabled) wake_after_store(word);
}

void hz_light_report(void)
{
    if (!enabled) return;
    unsigned errors = atomic_exchange_explicit(&signal_errors, 0, memory_order_relaxed);
    if (errors) fprintf(stderr, "[light-wake] signal errors %u\n", errors);
    for (unsigned w = 0; w < 2; ++w) {
        unsigned n[OUTCOMES], total = 0;
        for (unsigned i = 0; i < OUTCOMES; ++i) {
            n[i] = atomic_exchange_explicit(&outcomes[w][i], 0, memory_order_relaxed);
            total += n[i];
        }
        if (total)
            fprintf(stderr, "[light-wake] %s ready %u woke %u changed %u timeout %u cancel %u fallback %u\n",
                    w ? "kicker" : "main", n[READY], n[SIGNALED], n[CHANGED], n[WATCHDOG], n[CANCELED], n[FAILED]);
    }
}
