"""Replay the Switch WSI retry loops against terminal and transient native results."""
from pathlib import Path
import subprocess
import sys
import tempfile


DIAGNOSTICS = Path(__file__).resolve().parents[1] / "src/hz_wsi_diag.c"

STUBS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t Result, u32;
typedef int32_t s32;
typedef int NWindow, NvMultiFence, Binder;
enum { Module_LibnxBinder = 349, LibnxBinderError_DeadObject = 10,
       LibnxBinderError_FailedTransaction = 11, LibnxBinderError_WouldBlock = 14 };
#define MAKERESULT(m, d) ((uint32_t)(m) | ((uint32_t)(d) << 9))
#define R_MODULE(r) ((r) & 511u)
#define R_DESCRIPTION(r) (((r) >> 9) & 8191u)
#define R_VALUE(r) ((r) & 0x3fffffu)
#define R_SUCCEEDED(r) ((r) == 0)
#define CLOSED MAKERESULT(1, 123)
#define DEAD MAKERESULT(Module_LibnxBinder, LibnxBinderError_DeadObject)
#define AGAIN MAKERESULT(Module_LibnxBinder, LibnxBinderError_FailedTransaction)
#define WOULD_BLOCK MAKERESULT(Module_LibnxBinder, LibnxBinderError_WouldBlock)

static const Result *responses;
static unsigned calls, sleeps, failures, recovered;
static uint64_t s_ok_tick[2];
static int s_ctx_slot;
static const NvMultiFence *s_ctx_fence;
static unsigned retry_max(void) { return 3; }
static int fault_queue(void) { return 0; }
static int armGetSystemTick(void) { return 1; }
static void retry_sleep(unsigned attempt) { assert(attempt == sleeps++); }
static void libnx_failed(const char *n, Result r, unsigned attempt, unsigned max) {
    assert(n && r && attempt <= max);
    ++failures;
}
static void libnx_recovered(const char *n, unsigned attempt) {
    assert(n && attempt == sleeps);
    ++recovered;
}
Result __real_nwindowQueueBuffer(NWindow *nw, s32 slot, const NvMultiFence *fence) {
    assert(nw && slot == 1 && fence);
    return responses[calls++];
}
Result __real_bqDequeueBuffer(Binder *b, bool async, u32 width, u32 height,
                             s32 format, u32 usage, s32 *buf, NvMultiFence *fence) {
    assert(b && async && width && height && format && usage && buf && fence);
    return responses[calls++];
}
"""

SCENARIO = r"""
static void setup(const Result *results) {
    responses = results;
    calls = sleeps = failures = recovered = 0;
}
int main(void) {
    NWindow window = 0;
    NvMultiFence fence = 0;
    Binder binder = 0;
    s32 slot = 0;
    const Result closed[] = {CLOSED, CLOSED, CLOSED, CLOSED};
    const Result dead[] = {DEAD, DEAD, DEAD, DEAD};
    const Result would_block[] = {WOULD_BLOCK, WOULD_BLOCK, WOULD_BLOCK, WOULD_BLOCK};
    const Result retry[] = {AGAIN, AGAIN, 0};

    setup(closed);
    assert(hz_wsi_queue_buffer(&window, 1, &fence) == CLOSED);
    assert(calls == 1 && failures == 1 && sleeps == 0 && !s_ctx_fence);

    setup(dead);
    assert(__wrap_bqDequeueBuffer(&binder, true, 1, 1, 1, 1, &slot, &fence) == DEAD);
    assert(calls == 1 && failures == 1 && sleeps == 0);

    setup(would_block);
    assert(__wrap_bqDequeueBuffer(&binder, true, 1, 1, 1, 1, &slot, &fence) == WOULD_BLOCK);
    assert(calls == 1 && failures == 0 && sleeps == 0);

    setup(retry);
    assert(hz_wsi_queue_buffer(&window, 1, &fence) == 0);
    assert(calls == 3 && failures == 2 && sleeps == 2 && recovered == 1);

    setup(retry);
    assert(__wrap_bqDequeueBuffer(&binder, true, 1, 1, 1, 1, &slot, &fence) == 0);
    assert(calls == 3 && failures == 2 && sleeps == 2 && recovered == 1);
}
"""


def replay(path):
    source = path.read_text()
    closed_at = source.find("static int session_closed(")
    closed = "" if closed_at < 0 else source[closed_at:source.index("\n}", closed_at) + 2]
    would_block = next(line for line in source.splitlines() if line.startswith("static int pass_would_block("))
    queue = source[source.index("Result hz_wsi_queue_buffer("):source.index("/* RETRYOK")]
    wrappers = source[source.index("#define WSI_WRAP"):source.index("WSI_WRAP(nwindowConfigureBuffer")]
    dequeue = source[source.index("WSI_WRAP(bqDequeueBuffer"):]
    with tempfile.TemporaryDirectory() as work:
        unit = Path(work) / "wsi.c"
        binary = Path(work) / "wsi"
        unit.write_text("\n".join((STUBS, closed, would_block, queue, wrappers, dequeue, SCENARIO)))
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        str(unit), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
    print("PASS: terminal native failures do not retry and transient behavior is preserved")


if __name__ == "__main__":
    replay(Path(sys.argv[1]) if len(sys.argv) > 1 else DIAGNOSTICS)
