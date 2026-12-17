"""Replay initial Switch vertex allocation and production draw reservations."""
from pathlib import Path
import subprocess
import tempfile


BACKEND = Path(__file__).resolve().parents[1] / "rsx_vulkan_backend.c"


def extract():
    source = BACKEND.read_text()
    reservation = source[source.index("static int vk_batch_reserve("):
                         source.index("/* Each lease is private")]
    start = source.find("enum { VK_VERTEX_ARENA_BASE")
    promotion = source[start:source.index("/* Room in all three arenas", start)] if start >= 0 else ""
    return promotion + reservation


DRIVER = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static int enable_large;
static const char* arena_flag(const char* name) {
    assert(!strcmp(name,"PS3_VK_ARENA_48"));
    return enable_large ? "1" : NULL;
}
#define getenv arena_flag

typedef uint64_t VkDeviceSize;
typedef uint32_t VkBufferUsageFlags;
typedef uint32_t u32;
#define MB (1ull << 20)
enum { VK_BATCH_SETS = 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT = 1,
       VK_BUFFER_USAGE_INDEX_BUFFER_BIT = 2, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT = 4,
       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT = 8, RSX_LIM_VK_DSETS, RSX_LIM_VK_ARENA_V,
       RSX_LIM_VK_ARENA_I, RSX_LIM_VK_ARENA_U };
typedef struct { unsigned buf, coherent; VkDeviceSize size; } vk_buffer;
typedef struct { vk_buffer varena, iarena, uarena; VkDeviceSize vcur, icur, ucur, ualign;
                 int recording; } Batch;
typedef struct { struct { unsigned minUniformBufferOffsetAlignment; } limits; } VkPhysicalDeviceProperties;
static Batch s_batch, slots[2];
static unsigned s_fif_cur;
static int s_fif_pending[2];
static struct { int phys; } s_vk;
static struct { int on; VkDeviceSize max_range; } s_vkeg;
static struct { unsigned used; } s_batch_sets[2];
static unsigned flushes, preferred_attempts, allocations, destroyed, next_buffer;
static VkDeviceSize preferred_limit;
static int fail_wait, shared_growth, allocation_mode;
enum { COHERENT, OUT_OF_MEMORY, NON_COHERENT };
#define VK_LOG(...) ((void)0)
static void rsx_lim_event(int type, int value, const char* text) { (void)type; (void)value; (void)text; }
static void pvkGetPhysicalDeviceProperties(int physical, VkPhysicalDeviceProperties* properties)
{
    (void)physical;
    properties->limits.minUniformBufferOffsetAlignment = 256;
}
static VkBufferUsageFlags vk_eg_arena_usage(void)
{
    return s_vkeg.on ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0;
}
static int finish_batch(void)
{
    if (!s_batch.recording) return 0;
    ++flushes;
    if (fail_wait) return -1;
    s_batch.recording = 0;
    s_batch.vcur = s_batch.icur = s_batch.ucur = 0;
    s_batch_sets[s_fif_cur].used = 0;
    return 0;
}
#define vk_submit_and_wait() finish_batch()
static int vk_arena_grow_on(void) { return shared_growth; }
static int vk_batch_arena_grow(vk_buffer* buffer, VkDeviceSize bytes, int overflowed,
                               VkDeviceSize cap, VkDeviceSize floor, VkBufferUsageFlags usage,
                               const char* name)
{
    (void)overflowed; (void)cap; (void)name;
    if (!buffer->buf) {
        assert(buffer == &s_batch.varena && floor == 32 * MB);
        assert(usage == (VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | vk_eg_arena_usage()));
        *buffer = (vk_buffer){++next_buffer, 1, floor};
        ++allocations;
    }
    assert(buffer->size >= bytes);
    return 0;
}
static int vk_create_host_buffer(vk_buffer* buffer, VkDeviceSize size, VkBufferUsageFlags usage)
{
    assert(!s_batch.recording && !buffer->buf);
    assert(usage == (VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | vk_eg_arena_usage()));
    ++preferred_attempts;
    buffer->buf = ++next_buffer;
    if (size > preferred_limit || allocation_mode == OUT_OF_MEMORY) return -1;
    ++allocations;
    buffer->size = size;
    buffer->coherent = allocation_mode == COHERENT;
    return 0;
}
static void vk_destroy_idle_buffer(vk_buffer* buffer)
{
    assert(!s_batch.recording && buffer->buf);
    ++destroyed;
    memset(buffer, 0, sizeof *buffer);
}

"""

SCENARIO = r"""
static void reset(void)
{
    memset(slots, 0, sizeof slots);
    for (unsigned i = 0; i < 2; ++i) {
        slots[i].iarena = (vk_buffer){1 + 2*i, 1, 8 * MB};
        slots[i].uarena = (vk_buffer){2 + 2*i, 1, 64 * MB};
    }
    s_fif_cur = 0;
    s_batch = slots[0];
    s_fif_pending[0] = s_fif_pending[1] = 0;
    s_vkeg.on = 1;
    s_vkeg.max_range = 128 * MB;
    flushes = preferred_attempts = allocations = destroyed = 0;
    next_buffer = 4;
    fail_wait = shared_growth = 0;
    preferred_limit = 40 * MB;
    allocation_mode = COHERENT;
}

static int draw(VkDeviceSize bytes, VkDeviceSize expected_offset)
{
    VkDeviceSize v, i, u;
    int result = vk_batch_reserve(bytes, 4096, 1024, &v, &i, &u);
    if (!result) {
        assert(v == expected_offset);
        assert(i % 4 == 0 && u % 256 == 0);
        s_batch.recording = 1;
    }
    return result;
}

static void switch_slots(void)
{
    slots[s_fif_cur] = s_batch;
    s_fif_cur ^= 1;
    s_batch = slots[s_fif_cur];
    s_batch.vcur = s_batch.icur = s_batch.ucur = 0;
    s_batch.recording = 0;
}

int main(void)
{
    reset();
    for (int frame = 0; frame < 36; ++frame) {
        assert(draw(20 * MB, 0) == 0 && draw(18 * MB, 20 * MB) == 0);
        assert(s_batch.varena.size == 40 * MB);
        assert(s_batch.iarena.size == 8 * MB && s_batch.uarena.size == 64 * MB);
        switch_slots();
    }
    assert(flushes == 0 && preferred_attempts == 2 && allocations == 2 && destroyed == 0);

    reset();
    allocation_mode = OUT_OF_MEMORY;
    for (int frame = 0; frame < 10; ++frame) {
        assert(draw(20 * MB, 0) == 0 && draw(18 * MB, 0) == 0);
        assert(s_batch.varena.size == 32 * MB);
        switch_slots();
    }
    assert(preferred_attempts == 2 && allocations == 2 && destroyed == 2 && flushes == 10);

    reset();
    allocation_mode = NON_COHERENT;
    assert(draw(20 * MB, 0) == 0 && s_batch.varena.size == 32 * MB);
    assert(preferred_attempts == 1 && allocations == 2 && destroyed == 1);

    reset();
    s_vkeg.max_range = 36 * MB;
    assert(draw(20 * MB, 0) == 0 && s_batch.varena.size == 32 * MB);
    assert(preferred_attempts == 0);

    reset();
    shared_growth = 1;
    assert(draw(20 * MB, 0) == 0 && s_batch.varena.size == 32 * MB);
    assert(preferred_attempts == 0);

    reset();
    assert(draw(30 * MB, 0) == 0);
    fail_wait = 1;
    assert(draw(12 * MB, 0) == -1);
    assert(preferred_attempts == 1 && s_batch.varena.size == 40 * MB);
    reset();
    enable_large = 1;
    preferred_limit = 48 * MB;
    for (int frame = 0; frame < 12; ++frame) {
        assert(draw(29 * MB, 0) == 0 && draw(19 * MB, 29 * MB) == 0);
        assert(s_batch.varena.size == 48 * MB);
        switch_slots();
    }
    assert(flushes == 0 && preferred_attempts == 2 && allocations == 2);

    reset();
    assert(draw(18 * MB, 0) == 0 && s_batch.varena.size == 40 * MB);
    assert(preferred_attempts == 2 && destroyed == 1);

    reset();
    s_vkeg.max_range = 40 * MB;
    assert(draw(9 * MB, 0) == 0 && s_batch.varena.size == 40 * MB);
    assert(preferred_attempts == 1 && destroyed == 0);

    reset();
    allocation_mode = NON_COHERENT;
    assert(draw(9 * MB, 0) == 0 && s_batch.varena.size == 32 * MB);
    assert(preferred_attempts == 2 && destroyed == 2);

    reset();
    s_fif_pending[0] = 1;
    assert(draw(9 * MB, 0) == 0 && preferred_attempts == 0);
    enable_large = 0;
    puts("PASS: fixed 40 MiB slots, 36 heavy frames without a flush, baseline and failure paths");
}
"""


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "vertex_arena.c"
        binary = Path(work) / "vertex_arena"
        source.write_text(DRIVER + "#define __SWITCH__ 1\n" + extract() + SCENARIO)
        subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Wno-unused-function",
                        str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
