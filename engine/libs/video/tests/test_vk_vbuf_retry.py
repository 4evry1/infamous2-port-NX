"""Exercise the renderer's persistent geometry allocator with a failing Vulkan driver."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile


BACKEND = Path(__file__).resolve().parents[1] / "rsx_vulkan_backend.c"


def extract_allocator(path):
    source = path.read_text()
    pool_start = source.index("#define VK_VB_CHUNK ")
    pool = source[pool_start:source.index("static void vk_reuse_stats(", pool_start)]
    start = source.index("static u32 vk_eng_vbuf_create_body(void* user")
    methods = source[start:source.index("static void vk_eng_vbuf_release_body", start)]
    cleanup = re.findall(r"static void vk_destroy_(?:idle_)?buffer\(vk_buffer\* b\)\n\{.*?\n\}", source, re.S)
    assert len(cleanup) == 2
    return "\n".join([*cleanup, pool, methods])


DRIVER = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef u64 VkDeviceSize;
typedef struct { unsigned buf, mem, coherent; void *ptr; } vk_buffer;
static struct { int recording; } s_batch = {1};
static struct { int device; } s_vk = {1};
static struct { unsigned warned; } s_e2;
enum { RSX_LIM_VK_VB, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT = 1, VK_BUFFER_USAGE_INDEX_BUFFER_BIT = 2 };
static struct { unsigned peak; } g_rsx_lim[1];
#define VK_LOG(...) ((void)0)
#define rsx_lim_cap(...) ((void)0)
#define rsx_lim_use(id, live) (g_rsx_lim[id].peak = (live))
#define rsx_lim_event(...) ((void)0)

enum allocation_result { COHERENT, OUT_OF_DEVICE_MEMORY, NON_COHERENT };
static enum allocation_result driver_result;
static unsigned attempts, destroyed, unmapped, freed, flushes, waits, syncs;
static int locked;
static void (*during_sync)(void);
static u64 now = 10000000000ull;
static u8 mappings[8][512];

static u64 ps3_ft_now(void) { return now; }
static void vk_vb_lock(void) { assert(!locked); locked = 1; }
static void vk_vb_unlock(void) { assert(locked); locked = 0; }
static void vk_tq_sync(void)
{
    assert(!locked);
    ++syncs;
    if (during_sync) {
        void (*callback)(void) = during_sync;
        during_sync = NULL;
        callback();
    }
}
static void vk_batch_flush(void) { ++flushes; }
static void vk_fif_wait_other(void) { ++waits; }
static void pvkDestroyBuffer(int device, unsigned buf, void *allocator)
{
    assert(device && buf && !allocator);
    ++destroyed;
}
static void pvkUnmapMemory(int device, unsigned mem)
{
    assert(device && mem);
    ++unmapped;
}
static void pvkFreeMemory(int device, unsigned mem, void *allocator)
{
    assert(device && mem && !allocator);
    ++freed;
}
static int vk_create_host_buffer(vk_buffer *b, VkDeviceSize bytes, int usage)
{
    assert(locked);
    assert(bytes == (64ull << 20));
    assert(usage == (VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT));
    assert(!b->buf && !b->mem && !b->ptr);
    b->buf = ++attempts;
    if (driver_result == OUT_OF_DEVICE_MEMORY) return -1;
    b->mem = b->buf;
    assert(attempts < sizeof mappings / sizeof mappings[0]);
    b->ptr = mappings[attempts];
    b->coherent = driver_result == COHERENT;
    return 0;
}
"""

SCENARIO = r"""
static const u32 geometry[] = {7, 42};

static void competing_create(void)
{
    assert(vk_eng_vbuf_create(NULL, geometry, sizeof geometry) == 0);
}

int main(void)
{
    u32 first = vk_eng_vbuf_create(NULL, geometry, sizeof geometry);
    assert(first && s_vb.nchunks == 1 && attempts == 1);
    assert(!memcmp(s_vb.chunk[0].ptr, geometry, sizeof geometry));

    driver_result = OUT_OF_DEVICE_MEMORY;
    s_vb.bump = VK_VB_CHUNK;
    for (unsigned miss = 0; miss < 360; ++miss)
        assert(vk_eng_vbuf_create(NULL, geometry, sizeof geometry) == 0);
    printf("360 misses: %u growth attempts, %u worker syncs, %u flushes, %u waits\n",
           attempts - 1, syncs - 1, flushes, waits);
    fflush(stdout);
    assert(attempts == 2 && syncs == 2);
    assert(!flushes && !waits && destroyed == 1 && !unmapped && !freed);
    assert(s_vb.nchunks == 1 && s_vb.live == 1 && s_vb.ent[first].live);

    s_vb.bump = vk_vb_class_size(0);
    u32 tail = vk_eng_vbuf_create(NULL, geometry, sizeof geometry);
    assert(tail && s_vb.ent[tail].off == vk_vb_class_size(0));
    vk_vb_free_now(tail);
    s_vb.bump = VK_VB_CHUNK;
    assert(vk_eng_vbuf_create(NULL, geometry, sizeof geometry) == tail);
    assert(attempts == 2 && syncs == 2 && !s_vb.fl_n[0]);

    driver_result = NON_COHERENT;
    now += 999999999ull;
    assert(vk_eng_vbuf_create(NULL, geometry, sizeof geometry) == 0);
    assert(attempts == 2 && syncs == 2);
    ++now;
    during_sync = competing_create;
    assert(vk_eng_vbuf_create(NULL, geometry, sizeof geometry) == 0);
    assert(attempts == 3 && syncs == 4);
    assert(!flushes && !waits && destroyed == 2 && unmapped == 1 && freed == 1);
    assert(s_vb.nchunks == 1);

    driver_result = COHERENT;
    now += 1000000000ull;
    assert(vk_eng_vbuf_create(NULL, geometry, sizeof geometry));
    assert(s_vb.nchunks == 2 && attempts == 4 && syncs == 5);
    assert(!memcmp(s_vb.chunk[1].ptr, geometry, sizeof geometry));
    s_vb.bump = VK_VB_CHUNK;
    assert(vk_eng_vbuf_create(NULL, geometry, sizeof geometry));
    assert(s_vb.nchunks == 3 && attempts == 5 && syncs == 6);
    assert(!flushes && !waits && s_vb.next_h == 5);
    free(s_vb.fl[0]);
    free(s_vb.ent);
    free(s_vb.free_h);
    puts("PASS: reuse, cleanup, competing retries and recovery");
}
"""


if __name__ == "__main__":
    backend = Path(sys.argv[1]) if len(sys.argv) > 1 else BACKEND
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "vbuf.c"
        binary = Path(work) / "vbuf"
        source.write_text(DRIVER + extract_allocator(backend) + SCENARIO)
        compiler = shlex.split(os.environ.get("CC", "cc"))
        flags = shlex.split(os.environ.get("CFLAGS", "-O2"))
        subprocess.run(
            [*compiler, "-std=c11", "-Wall", "-Wextra", "-Wno-unused-function", *flags,
             str(source), "-o", str(binary)],
            check=True,
        )
        subprocess.run([str(binary)], check=True)
