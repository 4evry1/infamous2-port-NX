"""Replay synchronous and async window acquire results with a fake driver and clock."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile


BACKEND = Path(__file__).resolve().parents[1] / "rsx_vulkan_backend.c"


def acquire_paths(path):
    source = path.read_text()
    helpers = re.findall(r"^#define VK_ACQUIRE_RECOVERY_[A-Z_]+ .+$", source, re.M)
    for name in ("vk_note_window_acquire", "vk_skip_window_acquire"):
        match = re.search(r"static[^\n]* void " + name + r"\([^\n]*\)\n\{.*?\n\}", source, re.S)
        if match:
            helpers.append(match.group())
    for name in ("vk_surface_unavailable", "vk_window_result"):
        helpers.append(re.search(
            r"static[^\n]* " + name + r"\([^\n]*\)\n\{.*?\n\}", source, re.S).group())
    start = source.index("static void vk_present_window_body(void)\n{")
    sync_guard_start = source.index("    if (vk_surface_unavailable())", start)
    sync_guard = source[sync_guard_start:source.index("\n", sync_guard_start)]
    sync = source[source.index("    u32 idx = 0;", start):source.index("    /* This submit is made", start)]
    start = source.index("static void vk_present_finish(VkCommandBuffer cmd")
    async_guard_start = source.index("    int sc = ", start)
    async_guard = source[async_guard_start:source.index("\n", async_guard_start)]
    acquire = source.index("        const u64 ta = ps3_ft_now();", start)
    paced = source[acquire:source.index("\n    }\n    if (sc) {", acquire)]
    return "\n".join(helpers) + """
static void synchronous(void)
{
""" + sync_guard + "\n" + sync + """
    ++images_used;
}

static void asynchronous(void)
{
    u32 idx = 0;
    VkSemaphore acq = 23;
""" + async_guard + """
    if (sc) {
""" + paced + """
    }
    if (sc) ++images_used;
}
"""


DRIVER = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef int VkSemaphore;
typedef int VkResult;
enum { VK_SUCCESS, VK_NOT_READY, VK_TIMEOUT, VK_SUBOPTIMAL_KHR,
       VK_ERROR_OUT_OF_DATE_KHR = -1, VK_ERROR_SURFACE_LOST_KHR = -2 };
#define VK_NULL_HANDLE 0
#define VK_LOG(...) ((void)0)
static struct {
    int device, swapchain, sem_acquire, windowed;
    u64 acquire_miss_start;
    u32 acquire_misses;
    int acquire_rebuild_attempted, surface_unavailable, present_blocked;
} s_vk = { .device = 1, .swapchain = 2, .sem_acquire = 22, .windowed = 1 };
static int s_sc_minimized;

static u64 now = 100000000ull;
static VkResult driver_result;
static unsigned rebuilds, retries, skips, images_used;
static unsigned acquires, flushed, paced;
static int closed_session;
static int hz_wsi_surface_lost(void) { return s_vk.surface_unavailable; }
static void hz_wsi_mark_surface_lost(void) { s_vk.surface_unavailable = 1; }
static int hz_wsi_session_closed(void) { return closed_session; }
static void hz_wsi_phase(const char *phase) { assert(phase && *phase); }
static void vk_batch_flush(void) { ++flushed; }
static void vk_frame_limit(void) { ++paced; }

static u64 ps3_ft_now(void) { return now; }
static u64 vk_acquire_timeout(void) { return 100000000ull; }
static void hz_wsi_begin(void) {}
static void hz_wsi_report(const char *call, VkResult result, const char *action)
{
    assert(call && result && action);
}
static void vk_pt_note(int present, u64 duration)
{
    assert(!present && !duration);
}
static void vk_pt_skip(VkResult result)
{
    assert(result == VK_TIMEOUT || result == VK_NOT_READY);
    ++skips;
}
static void vk_swapchain_lost(const char *trigger, VkResult result)
{
    ++rebuilds;
    if (result == VK_TIMEOUT || result == VK_NOT_READY) ++retries;
    assert(trigger);
}
static VkResult pvkAcquireNextImageKHR(int device, int swapchain, u64 timeout,
                                      VkSemaphore semaphore, int fence, u32 *index)
{
    assert(device == 1 && swapchain == 2 && timeout == vk_acquire_timeout());
    assert((semaphore == 22 || semaphore == 23) && !fence && index);
    ++acquires;
    return driver_result;
}
"""

SCENARIO = r"""
static void step(VkResult result, u64 delta_ns, void (*present)(void))
{
    unsigned before = images_used;
    now += delta_ns;
    driver_result = result;
    present();
    assert(images_used == before + (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR));
}

int main(void)
{
    const u64 second = 1000000000ull;
    s_vk.present_blocked = 1;
    synchronous();
    asynchronous();
    assert(!acquires && !images_used && !rebuilds);
    assert(flushed == 1 && paced == 1);
    flushed = paced = 0;
    s_vk.present_blocked = 0;
    step(VK_TIMEOUT, 0, synchronous);
    step(VK_SUCCESS, 100000000ull, synchronous);
    step(VK_TIMEOUT, second, synchronous);
    step(VK_TIMEOUT, second, synchronous);
    assert(rebuilds == 0);
    step(VK_NOT_READY, 0, asynchronous);
    assert(retries == 1 && rebuilds == 1);
    for (unsigned miss = 0; miss < 4096; ++miss)
        step(VK_TIMEOUT, 100000000ull, asynchronous);
    assert(retries == 1 && rebuilds == 1);

    step(VK_SUBOPTIMAL_KHR, 0, asynchronous);
    step(VK_TIMEOUT, 0, asynchronous);
    step(VK_NOT_READY, 0, asynchronous);
    step(VK_TIMEOUT, second - 1, asynchronous);
    assert(retries == 1);
    step(VK_TIMEOUT, 1, synchronous);
    assert(retries == 2 && rebuilds == 2);

    step(VK_SUCCESS, 0, synchronous);
    step(VK_TIMEOUT, second, synchronous);
    step(VK_ERROR_OUT_OF_DATE_KHR, second, synchronous);
    step(VK_TIMEOUT, second, synchronous);
    step(VK_TIMEOUT, second, synchronous);
    assert(retries == 2);
    step(VK_ERROR_OUT_OF_DATE_KHR, 0, asynchronous);
    assert(retries == 2 && rebuilds == 4);
    assert(images_used == 3 && skips == 4107);
    step(VK_ERROR_SURFACE_LOST_KHR, 0, asynchronous);
    const unsigned before = acquires;
    driver_result = VK_SUCCESS;
    synchronous();
    asynchronous();
    assert(acquires == before && images_used == 3 && rebuilds == 4);
    assert(flushed == 1 && paced == 1);

    // Reinitializing the device clears the quarantine. The driver also maps a
    // closed session to OUT_OF_DATE when the native dequeue fails.
    s_vk.surface_unavailable = 0;
    closed_session = 1;
    step(VK_ERROR_OUT_OF_DATE_KHR, 0, synchronous);
    assert(acquires == before + 1 && rebuilds == 4 && flushed == 2 && paced == 2);
    driver_result = VK_SUCCESS;
    asynchronous();
    assert(acquires == before + 1 && images_used == 3);
    puts("PASS: transient recovery and no more acquisitions after terminal loss");
}
"""


if __name__ == "__main__":
    backend = Path(sys.argv[1]) if len(sys.argv) > 1 else BACKEND
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "acquire.c"
        binary = Path(work) / "acquire"
        source.write_text(DRIVER + acquire_paths(backend) + SCENARIO)
        cc = shlex.split(os.environ.get("CC", "cc"))
        flags = shlex.split(os.environ.get("CFLAGS", "-O2"))
        subprocess.run(
            [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-D__SWITCH__",
             *flags, str(source), "-o", str(binary)], check=True,
        )
        subprocess.run([str(binary)], check=True)
