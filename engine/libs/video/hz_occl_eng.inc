/* Included once by rsx_draw_engine.c above eng_present, which calls eng_occl_flip (HZ_OCCL design v2, 5.3 steps 5-6). */

#include "ps3emu/hz_occl.h"

extern unsigned long long ps3_ms_now(void);

enum {
    ENG_OCCL_REG_CLIP_MIN = 0x0394,
    ENG_OCCL_REG_CLIP_MAX = 0x0398,
    ENG_OCCL_REG_MARKER = 0x0100,
    ENG_OCCL_CALL_TARGET_BYTES = 16,
    ENG_OCCL_VIEWPORT_AXES = 3,
    ENG_OCCL_COUNTER_LINE_PERIOD_MS = 10000
};

_Static_assert(sizeof(float) == sizeof(u32), "viewport floats cross to the core as 32-bit patterns");

static struct {
    u32 cached_zdepth_slot;
    int main_snapshot_open;
    int hook_announced;
    int counter_clock_started;
    unsigned long long counter_line_due_ms;
    unsigned long long calls;
    unsigned long long zeta_unknown;
    unsigned long long cache_misses;
} s_eng_occl;

static void eng_occl_count(unsigned long long* counter)
{
    __atomic_fetch_add(counter, 1ull, __ATOMIC_RELAXED);
}

static const u8* eng_occl_call_target_bytes(u32 target_ea)
{
    if (!vm_base || !target_ea) return NULL;
    if (ppu_vm_size && (u64)target_ea + ENG_OCCL_CALL_TARGET_BYTES > ppu_vm_size) return NULL;
    return vm_base + target_ea;
}

static int eng_occl_zdepth_slot_is(u32 slot, u32 location, u32 offset)
{
    if (slot >= g.n_zdepths) return 0;
    const eng_zdepth* z = &g.zdepths[slot];
    return z->handle != 0 && z->location == location && z->offset == offset;
}

/* Same key as eng_zdepth_get; read only, a missing entry is 0 (no target), never created. */
static u32 eng_occl_zeta_handle(u32 location, u32 offset)
{
    const u32 cached_slot = s_eng_occl.cached_zdepth_slot;
    if (eng_occl_zdepth_slot_is(cached_slot, location, offset)) return g.zdepths[cached_slot].handle;
    eng_occl_count(&s_eng_occl.cache_misses);
    for (u32 slot = 0; slot < g.n_zdepths; slot++) {
        if (!eng_occl_zdepth_slot_is(slot, location, offset)) continue;
        s_eng_occl.cached_zdepth_slot = slot;
        return g.zdepths[slot].handle;
    }
    eng_occl_count(&s_eng_occl.zeta_unknown);
    return 0;
}

static void eng_occl_read_call_state(hz_occl_call_state* state)
{
    rsx_dsp_surface surface;
    rsx_dsp_viewport viewport;
    rsx_dsp_get_surface(&g.rsx, &surface);
    rsx_dsp_get_viewport(&g.rsx, &viewport);
    state->zeta = eng_occl_zeta_handle(surface.zeta_location, surface.zeta_offset);
    state->zeta_w = surface.clip_w;
    state->zeta_h = surface.clip_h;
    state->depth_test = rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE);
    state->depth_func = rsx_dsp_reg(&g.rsx, M_DEPTH_FUNC);
    state->stencil_test = rsx_dsp_reg(&g.rsx, M_STENCIL_TEST_ENABLE);
    state->two_sided = rsx_dsp_reg(&g.rsx, M_TWO_SIDED_STENCIL);
    state->s_fail = rsx_dsp_reg(&g.rsx, M_STENCIL_OP_FAIL);
    state->s_zfail = rsx_dsp_reg(&g.rsx, M_STENCIL_OP_ZFAIL);
    state->bs_fail = rsx_dsp_reg(&g.rsx, M_BACK_STENCIL_OP_FAIL);
    state->bs_zfail = rsx_dsp_reg(&g.rsx, M_BACK_STENCIL_OP_ZFAIL);
    for (u32 axis = 0; axis < ENG_OCCL_VIEWPORT_AXES; axis++) {
        memcpy(&state->vp_scale_bits[axis], &viewport.scale[axis], sizeof(u32));
        memcpy(&state->vp_offset_bits[axis], &viewport.translate[axis], sizeof(u32));
    }
    state->clip_min_bits = rsx_dsp_reg(&g.rsx, ENG_OCCL_REG_CLIP_MIN);
    state->clip_max_bits = rsx_dsp_reg(&g.rsx, ENG_OCCL_REG_CLIP_MAX);
}

static void eng_occl_announce_hook_once(void)
{
    if (__atomic_exchange_n(&s_eng_occl.hook_announced, 1, __ATOMIC_RELAXED)) return;
    fprintf(stderr, "[occl-cull] engine: CALL hook on (zeta by engine depth handle)\n");
}

/* With split on, the walker holds the register state and g.rsx is stale (rsx_split.h): refuse the feature. */
__attribute__((noinline)) void rsx_draw_engine_occl_call(uint32_t target_ea, int split)
{
    if (hz_occl_mode() == HZ_OCCL_OFF) return;
    if (split) { hz_occl_force_off("PS3RECOMP_RSX_SPLIT"); return; }
    if (!g.ready) return;
    const u8* target_bytes = eng_occl_call_target_bytes(target_ea);
    if (!target_bytes) return;
    hz_occl_call_state state;
    eng_occl_read_call_state(&state);
    eng_occl_announce_hook_once();
    eng_occl_count(&s_eng_occl.calls);
    hz_occl_fifo_call(target_ea, target_bytes, &state);
}

static void eng_occl_print_counters_every_period(unsigned long long now_ms)
{
    if (!s_eng_occl.counter_clock_started) {
        s_eng_occl.counter_clock_started = 1;
        s_eng_occl.counter_line_due_ms = now_ms + ENG_OCCL_COUNTER_LINE_PERIOD_MS;
        return;
    }
    if (now_ms < s_eng_occl.counter_line_due_ms) return;
    s_eng_occl.counter_line_due_ms = now_ms + ENG_OCCL_COUNTER_LINE_PERIOD_MS;
    fprintf(stderr, "[occl-cull] engine: calls %llu, zeta unknown %llu, cache misses %llu\n",
            __atomic_load_n(&s_eng_occl.calls, __ATOMIC_RELAXED),
            __atomic_load_n(&s_eng_occl.zeta_unknown, __ATOMIC_RELAXED),
            __atomic_load_n(&s_eng_occl.cache_misses, __ATOMIC_RELAXED));
}

static __attribute__((noinline)) void eng_occl_flip(void)
{
    if (hz_occl_mode() == HZ_OCCL_OFF) return;
    hz_occl_flip();
    const unsigned long long now_ms = ps3_ms_now();
    eng_occl_print_counters_every_period(now_ms);
    hz_occl_report(now_ms);
}

uint32_t rsx_draw_engine_occl_marker(void)
{
    return rsx_dsp_reg(&g.rsx, ENG_OCCL_REG_MARKER);
}

/* The cull's depth snapshot is the light blit's (DESIGN 3.1, review M1): the sun cascades, the cropped cascades and any other caller of
 * depth_snapshot must not become the frame's cull snapshot. eng_gpu_light_blit calls begin just before its depth_snapshot call and end just
 * after it; the backend (vk_hiz_snap) asks is_main for every snapshot it is handed. */
__attribute__((noinline)) void rsx_draw_engine_occl_main_snapshot_begin(void)
{
    if (hz_occl_mode() == HZ_OCCL_OFF) return;
    __atomic_store_n(&s_eng_occl.main_snapshot_open, 1, __ATOMIC_RELAXED);
}

/* No mode gate: the mode can turn off inside the call, and the flag must not stay set */
__attribute__((noinline)) void rsx_draw_engine_occl_main_snapshot_end(void)
{
    if (!__atomic_load_n(&s_eng_occl.main_snapshot_open, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&s_eng_occl.main_snapshot_open, 0, __ATOMIC_RELAXED);
}

__attribute__((noinline)) int rsx_draw_engine_occl_snapshot_is_main(void)
{
    return __atomic_load_n(&s_eng_occl.main_snapshot_open, __ATOMIC_RELAXED);
}
