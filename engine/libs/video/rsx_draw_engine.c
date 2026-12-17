#include <sys/stat.h>   /* mkdir: PS3RECOMP_ENG_OCCDUMP_TRIGGER */
#if !defined(_WIN32)
#include <dirent.h>     /* PS3_MODS: the packs' folders */
#include <unistd.h>     /* usleep: the texture-pack preload's waits */
#endif
#include "../../include/ps3emu/log_first.h"   /* PS3_LOG_FIRST */
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#include <time.h>
/*
 * ps3recomp - platform-neutral RSX draw engine (see rsx_draw_engine.h)
 *
 * The orchestration carried across from libs/video/rsx_live_draw.c, the
 * NV4097 -> D3D12 engine a title has shipped on. Line numbers in the comments
 * below are that file's, so the two can be read side by side; the file itself
 * is vendored and stays exactly as it is.
 *
 * What is deliberately left out, because it is not renderer behaviour a title
 * needs: the shader disk cache, movie mode and its compositor, the a010
 * probe, and every YZ_PERF_PROFILE block.
 */
#include "rsx_draw_engine.h"
#include "rsx_replay_tail.h"
#include "rsx_replay_dynamic.h"
#include "rsx_replay_output.h"
#include "rsx_replay.h"
static rsx_replay_output s_replay_output;
static int s_replay_capture_enabled = -1;
static int s_rr_on = -1;   /* (rsx-replay) PS3RECOMP_RSX_REPLAY=2: 1 on, 0 off, -1 not read yet */
#include "rsx_split.h"          /* (rsx-par2) rsx_diag_wait: PS3_STALL_MS */

#include "rsx_button_icons.h"   /* prompt glyphs that follow the controller */
#include "rsx_draw_direct_remap.h"
#include "rsx_direct_reuse.h"
#include "rsx_vertex_implicit.h"
#include "rsx_fp_decompiler.h"
#include "rsx_primitives.h"
#include "rsx_restart_cuts.h"
#include "rsx_vertex_formats.h"
#include "rsx_vp_decompiler.h"
#define XXH_INLINE_ALL
#define XXH_NAMESPACE ps3recomp_
#include "../../third_party/xxhash/xxhash.h"
#include "rsx_hash_seeds.h"
#include "rsx_hash_pair.h"
#include "rsx_vertex_spans.h"
#include "rsx_wtrack.h"         /* page-protection write tracking of cached guest bytes */
#include "rsx_hash_epoch.h"    /* (rhash) one hash per guest span per RSX sync epoch */
#include "spu_edge_gpu.h"       /* (edge-gpu) PS3RECOMP_EDGE_GPUSKIN: the Edge items the SPUs deferred */

#include <math.h>
#include <pthread.h>
#include <stdarg.h>   /* (minimap) rsx_logf */
#include <stddef.h>   /* offsetof: the fast pipeline key */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../include/ps3emu/ps3_toggles.h"   /* PS3_TOGGLE_FILE: live knobs */
#include "../../include/ps3emu/ps3_ftrace.h"    /* PS3_FTRACE: compile / texture spans */
#include "../../include/ps3emu/ps3_settings.h"  /* the PC menu's live settings (PS3RECOMP_DOF, ...) */
#include "../../include/ps3emu/ps3_lightfx.h"   /* the menu's Lighting page (PS3RECOMP_SOFT_SHADOWS, ...) */
#include "../../include/ps3emu/ps3_title_view.h" /* (dofov) PS3RECOMP_DOF=play: the title says gameplay or cutscene */

/* Knobs PS3_TOGGLE_FILE can change while the game runs (their watchers only
 * store; the RSX thread reads). */
static int s_texhash_full = -1;   /* PS3RECOMP_ENG_TEXHASH_FULL */
static void eng_texhash_full_set(int id, int on) { (void)id; __atomic_store_n(&s_texhash_full, on != 0, __ATOMIC_RELAXED); }
static int s_skip_fp_dirty;       /* PS3RECOMP_ENG_SKIP_FP changed: re-read the list */
static void eng_skip_fp_set(int id, int v) { (void)id; (void)v; __atomic_store_n(&s_skip_fp_dirty, 1, __ATOMIC_RELAXED); }
static int s_dbounds_on = -1;     /* PS3RECOMP_ENG_DEPTH_BOUNDS (live); -1 not read yet */
static void eng_dbounds_set(int id, int v) { (void)id; __atomic_store_n(&s_dbounds_on, v != 0, __ATOMIC_RELAXED); }
/* PS3RECOMP_ENG_SHADOW_CMP (live): the depth compare's operand order
 * (rsx_fp_set_shadow_rsx_order); the shadow descriptors are part of the
 * program key, so a change recompiles the comparing programs. */
static int s_shadow_epoch;   /* (rsx3) PS3RECOMP_ENG_TEXGEN: the shadow switches changed */
static void eng_shadow_cmp_set(int id, int v) { (void)id; rsx_fp_set_shadow_rsx_order(v != 0); __atomic_fetch_add(&s_shadow_epoch, 1, __ATOMIC_RELAXED); }
/* PS3RECOMP_ENG_SHADOW_D24 (live, diagnostic): the depth compare's precision
 * and filter order (rsx_fp_set_shadow_d24); part of the shadow descriptor,
 * so a change recompiles the comparing programs too. */
static void eng_shadow_d24_set(int id, int v) { (void)id; rsx_fp_set_shadow_d24(v); __atomic_fetch_add(&s_shadow_epoch, 1, __ATOMIC_RELAXED); }
/* PS3RECOMP_SOFT_SHADOWS (live, the menu's Lighting page; ps3_lightfx.h): the
 * filter of the game's filtered shadow lookups (rsx_fp_shadow_desc.soft), so
 * like the two above a change re-keys the programs that read a shadow map. */
static void eng_soft_shadows_set(int level)
{
    rsx_fp_set_shadow_soft(level);
    __atomic_fetch_add(&s_shadow_epoch, 1, __ATOMIC_RELAXED);
}
static int eng_soft_shadows_apply(const char* v)
{
    ps3_lightfx_set(PS3_LFX_SOFT_SHADOWS, v);
    eng_soft_shadows_set(ps3_lightfx_get(PS3_LFX_SOFT_SHADOWS));
    return 1;
}
/* PS3RECOMP_ENG_POLY_OFFSET (live): the polygon offset
 * (SET_POLY_OFFSET_FILL_ENABLE 0x0A68, SET_POLYGON_OFFSET_SCALE_FACTOR /
 * _BIAS 0x0A78 / 0x0A7C), which this engine used to ignore. inFAMOUS 2 draws
 * its sun-shadow casters (the 1024x1024 cascades at zeta 0x0F2F0000) with it
 * on, slope 1 and 2000 depth units. Without it a caster that is also a
 * receiver meets its own depth in the map, and since v0.2.12 compares in the
 * RSX's order (strict "stored > reference" = lit) it fails on every other
 * texel: acne, the sawtooth dark bands and dot lattices on walls, trims and
 * foliage under grazing light. 0 = no offset, as before; N > 1 multiplies the
 * constant term (diagnostic). PS3RECOMP_ENG_POLY_OFFSET_UNITS=<k> (read once)
 * scales it too; PS3RECOMP_ENG_POLY_OFFSET_LOG=1 prints, once each, the depth
 * targets written with which cull and offset, and the programs that compare
 * against a depth map (unit, operator, map size). */
static int s_poly_offset = -1;
static void eng_poly_offset_set(int id, int v) { (void)id; __atomic_store_n(&s_poly_offset, v > 0 ? v : 0, __ATOMIC_RELAXED); }
/* PS3RECOMP_ENG_SOFT_BIAS (live, default 1; 0 = as before): with the Lighting
 * page's soft shadows (PS3RECOMP_SOFT_SHADOWS = s > 0) a caster's polygon
 * offset slope factor is multiplied by R = s + 1. The game sizes its casters'
 * slope-scaled offset (inFAMOUS 2: factor 1) for the RSX's 2x2 filtered
 * compare, whose taps lie within one map texel of the receiver; the soft
 * filter's tent reads taps up to R texels away (fp_shadow_helper), and on a
 * surface sloped to the light such a tap's stored depth is up to R texels'
 * worth of slope nearer the light than the receiver -- faint contour bands on
 * the lit side of faces and clothes (the Kuo cutscene at Softer). Only a
 * positive offset (a caster pushed away from the light) is scaled; off at
 * s = 0, the game's own filter. */
static int s_soft_bias = -1;
static void eng_soft_bias_set(int id, int v) { (void)id; __atomic_store_n(&s_soft_bias, v != 0, __ATOMIC_RELAXED); }
/* PS3RECOMP_ENG_SHADE_BACKFACE (live, after PS3T_ENG_SHADOW_D24; default 1):
 * inFAMOUS 2 draws its world sun-shadow casters "second-depth" (cull FRONT,
 * no polygon offset: the map holds the casters' back faces; game code
 * 0x002F05D0-0x002F0720, mode counter at guest 0x00A8EF50), and its sun mask
 * (FP 55295a0f6cc1985b) biases the reference only for stencil bit 7
 * (characters and some props). A world surface turned away from the sun
 * therefore compares against its own depth: the 2x2 PCF gives a 0..1 ramp
 * per shadow texel, and the deferred composite (FP f384f111ad5956ba) adds
 * mask x sun x N.L unclamped, so the ramp prints as a lattice of dark and
 * ambient-blue dots and stair-steps on every shaded wall at dusk. 1: the
 * composite treats a stencil-bit-7-clear receiver whose N.L < 0 as shadowed
 * (sun mask 0, i.e. ambient only), the look a second-depth map is meant to
 * give; bit-7 receivers keep the game's designed negative N.L. 0 = v0.2.14.
 * PS3RECOMP_ENG_BACKFACE_CASTER_BIAS=<N> (read once, diagnostic): those
 * cull-FRONT depth-only casters get a depth bias of -N x the slope and
 * -1000 x N units (pulled towards the light; < 0 pushes them away). */
static int s_shade_backface = -1;
static void eng_shade_backface_set(int id, int v) { (void)id; __atomic_store_n(&s_shade_backface, v != 0, __ATOMIC_RELAXED); }
#define ENG_SHADE_BACKFACE_FP 0xf384f111ad5956baull
/* PS3RECOMP_ENG_CUBE_GUEST (live, after PS3T_ENG_CUBE_GUEST; default on since
 * v0.5.5, =0 = the old lookup order) and PS3RECOMP_ENG_CUBELOG=1 (read once, diagnostic):
 * see eng_cube_unit, before sink_bind_textures. */
static int s_cube_guest = -1;
static void eng_cube_guest_set(int id, int v) { (void)id; __atomic_store_n(&s_cube_guest, v != 0, __ATOMIC_RELAXED); }
/* PS3RECOMP_DOF=0 / PS3RECOMP_EDGE_BLUR=0 (live, the PC menu's Graphics
 * page): inFAMOUS 2's depth of field and its screen-edge blur turned off.
 * Unset or 1 = the game's own picture.
 *
 * Both are ONE full-screen pass of the game, FX_DOF_BLEND (the post object
 * built by func_002FD1E4 keeps it at +0xA0), FP 59313a119f622eb5 with
 * VP dd2553b92143f18f, drawn into the scene target after the deferred
 * composite (RenderDoc, rd-scout1 frame 47024, event 12578):
 *   unit 0  the depth buffer as RGBA8 -> d; w = c1.x + c1.y * d
 *   unit 1  the sharp scene (a copy)                              = S
 *   unit 2  the scene at 1/4 x 1/4 (320x180), alpha a weight      = Q
 *   unit 3  Q blurred again (320x180), alpha a weight             = B
 *   n = saturate(c2.y / w + c3.x), f = saturate(c2.w / w + c3.z)
 *   a = n * Q.a * c4.x                       (depth of field, first band)
 *   b = max(f * B.a * c5.x, tc0.z)           (second band, or the edge blur)
 *   out = lerp(lerp(S, Q, a), B, b)
 * tc0.z is vertex attribute 8 of the pass's 12-index screen mesh (centre +
 * 4 corners): 0 in the middle, an edge weight at the corners (the TOD
 * EDGE_BLUR_LIMITS). c4.x/c5.x are the depth-of-field strength.
 * Measured (PS3RECOMP_FX_LOG, tw-fxlog1: boot to the docks tutorial and its
 * camera turns): edge weight 0 throughout; DOF strength 0.3-1.0 in the
 * cutscenes, 0.55 in play -- the "motion blur" on distant things when the
 * camera turns is this depth of field (the game has no motion blur pass).
 * Off = those terms replaced by 0 in that program's generated shader: a = 0
 * and b = 0 exactly, so the pass returns S, the sharp scene, bit for bit
 * (every input is a finite UNORM sample). Nothing else in the frame
 * changes (the game still makes the two quarter-size images; they are
 * small). A change builds the other variant of this one pipeline (part of
 * its key).
 * (dofov, 2026-11-13) PS3RECOMP_DOF=play: off in gameplay only. The game's
 * gameplay depth of field is one steady far blur (0.55 in the docks
 * tutorial); its cutscenes set their own strength and focus per shot (0.3 to
 * 1.0: the focus pulls on faces). Which one a frame is, only the title knows
 * (include/ps3emu/ps3_title_view.h: the port's camera-mode hooks): at each
 * frame's end the setting in effect for the next frame (s_fx_dof) is 0 while
 * the title says "the player's camera", 1 otherwise. Both variants of the
 * pipeline stay built, so a cut costs nothing; the frame of a cut may still
 * have the other one (the title's mark comes from the guest's camera update
 * of that frame, the draws are recorded after it). A title that says nothing
 * (-1): off, as "Off" (the player asked for no blur in gameplay). */
#define ENG_DOF_BLEND_FP 0x59313a119f622eb5ull
static int s_fx_dof = -1, s_fx_edge = -1;   /* 1 on (the game's), 0 off, -1 not read yet */
static int s_fx_dof_mode = 1;                /* (dofov) the setting: 0 off, 1 on, 2 off in gameplay */
static int eng_fx_on(const char* v) { return !(v && v[0] == '0' && v[1] == 0); }
static int eng_fx_dof_mode_of(const char* v)
{
    if (v && (!strcmp(v, "play") || !strcmp(v, "gameplay") || !strcmp(v, "2"))) return 2;
    return eng_fx_on(v);
}
/* The value in effect for the next frame (the pipeline key and the delta engine's knobs read s_fx_dof). */
static void eng_fx_dof_frame(void)
{
    const int mode = __atomic_load_n(&s_fx_dof_mode, __ATOMIC_RELAXED);
    int on = mode != 0;
    if (mode == 2) {
        extern unsigned long long ps3_ms_now(void);
        on = ps3_title_view_gameplay(ps3_ms_now()) == 0;   /* off in gameplay and when the title says nothing */
    }
    if (__atomic_load_n(&s_fx_dof, __ATOMIC_RELAXED) != on) __atomic_store_n(&s_fx_dof, on, __ATOMIC_RELAXED);
}
static int eng_fx_dof_apply(const char* v)
{
    __atomic_store_n(&s_fx_dof_mode, eng_fx_dof_mode_of(v), __ATOMIC_RELAXED);
    eng_fx_dof_frame();
    return 1;
}
static int eng_fx_edge_apply(const char* v) { __atomic_store_n(&s_fx_edge, eng_fx_on(v), __ATOMIC_RELAXED); return 1; }
/* Replace every `from` in `buf` with `to`; the count, or -1 when it would not fit. */
static int eng_hlsl_replace(char* buf, size_t cap, const char* from, const char* to)
{
    const size_t fl = strlen(from), tl = strlen(to);
    int hits = 0;
    for (char* q = strstr(buf, from); q; q = strstr(q + tl, from)) {
        const size_t len = strlen(buf);
        if (len - fl + tl + 1 > cap) return -1;
        memmove(q + tl, q + fl, len + 1 - (size_t)(q - buf) - fl);
        memcpy(q, to, tl);
        hits++;
    }
    return hits;
}
/* PS3RECOMP_ENG_DEPTH_CLAMP (live): NV4097_SET_ZMIN_MAX_CONTROL (0x1D78,
 * cellGcmSetZMinMaxControl: bits 0-3 cull at the near/far planes, 4-7 depth
 * clamp, 8-11 cull ignores W), which this engine used to ignore (always
 * clip). inFAMOUS 2 draws its sun-shadow casters with (0, 1, 0): no near/far
 * clipping, depth clamped ("pancaking": a caster between the sun and the
 * cascade's near plane lands on depth 0 instead of being cut away). The near
 * cascade's light-space depth range is tight, so with clipping the tall
 * casters (building tops, roofs) fell in front of its near plane and were
 * cut: a building's shadow on the street showed from afar (far cascades,
 * wide range) and vanished up close. As RPCS3: clamp when the clamp bit is
 * set or near/far clipping is off. 0 = always clip, as before. */
static int s_depth_clamp = -1;
static int s_clamp_cull_flip = -1;
static void eng_clamp_cull_flip_set(int id, int v) { (void)id; __atomic_store_n(&s_clamp_cull_flip, v > 0, __ATOMIC_RELAXED); }
static void eng_depth_clamp_set(int id, int v) { (void)id; __atomic_store_n(&s_depth_clamp, v != 0, __ATOMIC_RELAXED); }
/* The current draw's depth-bounds test as the fragment program emulates it
 * (eng_depth_bounds_prepare): unit + 1 of the depth copy it reads, 0 = none. */
static struct { u32 unit; float mn, mx; } s_dbz;

/* Guest memory and the RSX offset resolvers, declared the way every backend
 * that reads guest data declares them (rsx_vertex_fetch.h). */
extern u8* vm_base;
u32 cellGcmResolveLocated(int local, u32 offset);
/* (rsx-vtx) bumped by cellGcmSys whenever an RSX offset may translate to
 * another address (IO map / unmap, a local page recorded, init) */
extern volatile u32 g_gcm_xlate_gen;
/* Non-zero only when the offset's page is in the IO table, so a caller can
 * tell IO-mapped main memory from "assume VRAM". */
u32 cellGcmResolveIO(u32 offset);
/* The guest VM's OOB guard: the size a host backed, or 0 for "the whole 32-bit
 * space is backed and no check is needed" (runtime/memory/vm.h). */
extern u32 ppu_vm_size;

/* ------------------------------------------------------------------------- */

#define ENG_MAX_SURFACES   64
#define ENG_MAX_ZDEPTHS    64
#define ENG_MAX_TEXTURES   RSX_DRAW_ENGINE_TEXTURE_CACHE
#define ENG_MAX_VTEXTURES  64
#define ENG_MAX_PIPELINES  32768   /* (rsx5) was 8192: the opening fight alone builds ~1200; pipelines are never evicted */
#define ENG_MAX_BATCHES    256
#define ENG_VERT_STRIDE    (RSX_DSP_NUM_VERTEX_ATTR * 16u)
#define ENG_INVALID        0xFFFFFFFFu
/* Guest textures larger than this are a misdecoded register, not an image;
 * rsx_live_draw.c rejects the same 4096 bound (2033). */
#define ENG_MAX_TEX_DIM    4096u
/* A surface declaration beyond this is a guest pointer read as clip
 * dimensions. rsx_live_draw.c's surface-guard (2625) preserves the existing
 * target rather than destroying a live one. */
#define ENG_MAX_SURFACE_DIM 8192u

#define ENG_VP_CB_BYTES    ((RSX_DSP_NUM_CONSTANTS + 2) * 16u)
#define ENG_FP_MAX_BYTES   0x10000u

#define M_ALPHA_TEST_ENABLE   0x0304
#define M_ALPHA_FUNC          0x0308
#define M_ALPHA_REF           0x030C
#define M_BLEND_ENABLE        0x0310
#define M_BLEND_SFACTOR       0x0314
#define M_BLEND_DFACTOR       0x0318
#define M_BLEND_EQUATION      0x0320
#define M_COLOR_MASK          0x0324
#define M_STENCIL_TEST_ENABLE 0x0328
#define M_STENCIL_MASK        0x032C
#define M_STENCIL_FUNC        0x0330
#define M_STENCIL_FUNC_REF    0x0334
#define M_STENCIL_FUNC_MASK   0x0338
#define M_STENCIL_OP_FAIL     0x033C
#define M_STENCIL_OP_ZFAIL    0x0340
#define M_STENCIL_OP_ZPASS    0x0344
#define M_TWO_SIDED_STENCIL   0x0348
#define M_BACK_STENCIL_FUNC   0x0350
#define M_BACK_STENCIL_OP_FAIL  0x035C
#define M_BACK_STENCIL_OP_ZFAIL 0x0360
#define M_BACK_STENCIL_OP_ZPASS 0x0364
#define M_DEPTH_BOUNDS_ENABLE 0x0380
#define M_DEPTH_BOUNDS_MIN    0x0384
#define M_DEPTH_BOUNDS_MAX    0x0388
#define M_SCISSOR_HORIZONTAL  0x08C0
#define M_SCISSOR_VERTICAL    0x08C4
#define M_DEPTH_FUNC          0x0A6C
#define M_DEPTH_WRITE         0x0A70
#define M_DEPTH_TEST_ENABLE   0x0A74
#define M_POLY_OFFSET_FILL    0x0A68
#define M_POLY_OFFSET_SCALE   0x0A78
#define M_POLY_OFFSET_BIAS    0x0A7C
#define M_ZSTENCIL_CLEAR      0x1D8C

/* ---- module state -------------------------------------------------------- */

typedef struct {
    u32 location, offset;
    u32 w, h;
    rsx_be_format fmt;
    u32 handle;
    u32 stamp;           /* last time it was bound as a target (LRU, newest-wins) */
    u32 wb_stamp;        /* stamp at the last write-back into guest memory */
    u8  kq;              /* PS3RECOMP_FX_RES: the backend image is w*kq/4 x h*kq/4 (0 or 4: w x h) */
    u8  keep;            /* (fx12) PS3RECOMP_FX_GLOW: made at w x h whatever the internal resolution */
} eng_surface;
static u32 s_surf_clock;

/* Framebuffer fetch for read-modify-write passes (rsx_fp_apply_fbfetch).
 * inFAMOUS 2's G-buffer decals blend by hand: each one samples the albedo,
 * normals and material targets it is drawing into, at its own pixel, and
 * the engine copied all three whole targets before EVERY such draw (161
 * full-screen copies a frame on the New Marais walk, ~half the GPU frame at
 * PS3_RES_SCALE=1.5). With PS3_RES_SCALE they also read the wrong pixel:
 * the game's screen texcoord is built for its own 1280x720 grid and does not
 * land on the scaled fragment's own texel, so a decal carried a neighbour's
 * albedo/normal across every edge -- the specks and short vertical streaks
 * on faces (eyelids, nostrils, lips, the face's outline). Reading the
 * attachment itself (Metal [[color(k)]]) needs no copy and is exactly the
 * fragment's own pixel. PS3RECOMP_ENG_FBFETCH (live):
 * unset = on when the targets are scaled (PS3_RES_SCALE or PS3_ASPECT not 1),
 * 1 = always, 0 = never (the copies). */
static volatile int s_fbf_mode = -1;
static void eng_fbf_set(int id, int v) { (void)id; __atomic_store_n(&s_fbf_mode, v, __ATOMIC_RELAXED); }
/* (lowend) Also a menu setting (ps3_settings.h): the low-end defaults turn it
 * on at 720p, where the copies cost ~2 ms of GPU a frame on the city walk
 * (vk_overlay_lowend.inc). The toggle watch is taken at the engine's init and
 * the environment read again after it: the toggles may have been seeded before
 * the low-end defaults set the variable. "" = unset (on when scaled). */
static int eng_fbf_apply(const char* v)
{
    eng_fbf_set(0, (v && *v) ? atoi(v) : -1);
    return 1;
}
static void eng_fbf_init(void)
{
    ps3_toggle_watch(PS3T_ENG_FBFETCH, eng_fbf_set);
    const char* e = getenv("PS3RECOMP_ENG_FBFETCH");
    if (e && *e) eng_fbf_apply(e);
    ps3_setting_register("PS3RECOMP_ENG_FBFETCH", eng_fbf_apply);
}
static struct {
    u32 cand;                    /* units that sample one of the draw's own targets */
    u8  att[16];                 /* ... which colour attachment */
    u8  sel[16][4];              /* ... through which channel crossbar */
    u32 slot[16], remap[16], fmt[16];
    u32 applied;                 /* the pipeline read them from the attachment */
} s_fbf;

typedef struct {
    u32 location, offset;
    u32 w, h;
    u32 handle;
    u32 snapshot;          /* sampleable copy, or 0                        */
    int cleared;
    int had_write;
    int snapshot_valid;
    u32 snapshot_rgba;     /* colour-format (depth bytes) copy, or 0      */
    int snapshot_rgba_valid;
    u32 crop_rgba;         /* top-left crop of the colour-format copy, or 0 */
    u32 crop_w, crop_h;    /* its size (a texture smaller than the buffer)  */
    int crop_valid;
    u32 crop_z;            /* top-left crop of the sampleable copy, or 0    */
    u32 crop_z_w, crop_z_h;
    int crop_z_valid;
    u32 stamp;             /* last depth write (s_surf_clock)             */
    u32 wb_stamp;          /* stamp at the last write-back into guest memory */
    u64 writer_fp;         /* structural hash of the last depth-writing FP (RESOLVE_LOG) */
    u8  kq;                /* PS3RECOMP_FX_RES: scale of the last depth write (0 or 4: none) */
} eng_zdepth;

typedef struct {
    u32 location, offset, format, width, height, pitch, remap, cubemap;
    u32 handle;
    u64 content_hash;
    u64 pack_content_hash;      /* legacy identity, computed only for packs/dumps */
    u64 sparse_hash;            /* eng_texture_sparse_hash, the per-frame check */
    u32 last_hash_frame;
    u32 last_full_frame;        /* the last full content hash (eng_texture_get) */
    u64 last_use_serial;
    u32 levels, span;           /* eng_texture_span for these levels */
    u32 depth;                  /* slices of a 3D texture, else 1 */
    u8 icon_atlas;              /* the button-prompt atlas (rsx_button_icons.c) */
    u32 icon_gen;               /* the glyph set it was drawn with */
    u8 wt_ok;                   /* rsx_wtrack: the span was armed and the upload matches it */
    u64 wt_stamp;               /* ... the page versions it was armed with */
    u64 coarse_hash;            /* (texstamps) eng_texture_coarse_hash of the bytes it was checked against */
    u32 wt_rest_until;          /* (texstamps) no stamps for it before this frame (~0u: for the session) */
    u32 wt_audit_frame;         /* (texstamps) the frame of its last full-hash audit */
    u8 wt_dirty_run;            /* (texstamps) checks in a row that found it written */
    u8 modded;                  /* PS3_MODS: the upload was a pack's replacement */
    u32 ws_frame;               /* (rsx5) PS3RECOMP_LIMITS: the last frame that bound it */
    u32 acct;                   /* (lowend) the bytes it adds to s_tex_bytes (span with a texture, else 0) */
} eng_texture;
/* (rsx5) PS3RECOMP_LIMITS: textures bound this frame (the working set the
 * cache must hold), and PS3RECOMP_ENG_TEX_RETRY (default 1; 0 = never, as
 * before): an entry whose texture could not be made (handle 0 -- the backend's
 * object table or memory was full at the time) is retried after 60 frames
 * instead of sampling black for the rest of the session. */
static u32 s_tex_ws;
static int s_tex_retry = -1;

/* rsx_button_icons: the glyph set of this frame, and whether the upload
 * that just ran was the prompt atlas. */
static u32 s_icon_gen;
static int s_upload_atlas;
/* PS3_MODS: the upload that just ran was a pack's replacement; the content
 * hash of the texture the last eng_texture_slot returned (its pack key is
 * eng_texmod_key of it: the effects-texture list of the dump). */
static int s_upload_modded;
static u64 s_slot_hash;
/* (perf) The legacy pack hash of the bytes the next eng_texture_upload decodes, when
 * its caller has just computed it over the same span (s_upload_hash_ok): the
 * pack lookup took a second full hash of every texture uploaded otherwise. */
static u64 s_upload_hash;
static int s_upload_hash_ok;
rsx_hattr g_rsx_hattr;
rsx_tex_stats g_rsx_tstat;   /* (stutter) */
static void eng_tstat(unsigned long long ns)
{
    g_rsx_tstat.n++;
    g_rsx_tstat.ns += ns;
    if (ns > g_rsx_tstat.worst_ns) g_rsx_tstat.worst_ns = ns;
}

#include "ps3emu/ps3_limits.h"   /* (limits) the runtime's gauges in the same lines */
/* ---- PS3RECOMP_LIMITS (rsx_draw_engine.h) ---------------------------------- */
rsx_lim g_rsx_lim[RSX_LIM_COUNT] = {
    [RSX_LIM_TEXCACHE] = { "texcache" },           [RSX_LIM_TEXEVICT_RECENT] = { "tex_evict_recent" },
    [RSX_LIM_SURFACES] = { "targets" },            [RSX_LIM_ZDEPTHS] = { "depths" },
    [RSX_LIM_PIPELINES] = { "eng_pipelines" },     [RSX_LIM_VCACHE] = { "vcache" },
    [RSX_LIM_VCACHE_MB] = { "vcache_mb" },         [RSX_LIM_ICACHE] = { "icache" },
    [RSX_LIM_ICACHE_MB] = { "icache_mb" },         [RSX_LIM_DRAW_REFS] = { "draw_refs" },
    [RSX_LIM_DRAW_BATCHES] = { "draw_batches" },   [RSX_LIM_INLINE] = { "inline_bytes" },
    [RSX_LIM_IMM] = { "imm_verts" },               [RSX_LIM_GPU_LIGHTS] = { "gpu_lights" },
    [RSX_LIM_DROPS] = { "draws_dropped" },         [RSX_LIM_VK_OBJ] = { "vk_objects" },
    [RSX_LIM_VK_PIPE] = { "vk_pipelines" },        [RSX_LIM_VK_FB] = { "vk_framebuffers" },
    [RSX_LIM_VK_SAMP] = { "vk_samplers" },         [RSX_LIM_VK_DSETS] = { "vk_dsets_batch" },
    [RSX_LIM_VK_DEAD_IMG] = { "vk_dead_img" },     [RSX_LIM_VK_DEAD_FB] = { "vk_dead_fb" },
    [RSX_LIM_VK_DEAD_BUF] = { "vk_dead_buf" },     [RSX_LIM_VK_VB] = { "vk_vbufs" },
    [RSX_LIM_VK_ARENA_V] = { "arena_v_mb" },       [RSX_LIM_VK_ARENA_I] = { "arena_i_mb" },
    [RSX_LIM_VK_ARENA_U] = { "arena_u_mb" },       [RSX_LIM_VK_ARENA_S] = { "arena_s_mb" },
    [RSX_LIM_VK_ARENA_G] = { "arena_g_mb" },       [RSX_LIM_VK_CSNAP] = { "vk_csnap_batch" },
    [RSX_LIM_VK_ZRGBA] = { "vk_zrgba_batch" },     [RSX_LIM_VK_FBFIN] = { "vk_fbfin_sets" },
    [RSX_LIM_VK_TQ_RING] = { "tq_ring_kb" },       [RSX_LIM_VK_MIDFLUSH] = { "midframe_waits" },
    [RSX_LIM_VK_IMGPOOL] = { "vk_imgpool" },
    [RSX_LIM_GCM_IOMAP] = { "gcm_io_maps" },       [RSX_LIM_GCM_REFQ] = { "gcm_ref_queue" },
    [RSX_LIM_GCM_UPLOADS] = { "gcm_uploads" },     [RSX_LIM_GCM_TABLES] = { "gcm_tables" },
};
static volatile long s_lim_any;
void (*g_rsx_log_hook)(const char* line, unsigned n);
volatile long g_rsx_hudlog_key;   /* (minimap) PS3RECOMP_ENG_HUDLOG_KEY, rsx_draw_engine.h */
/* (rsx5, round 3) one whole line to the log hook, or to stderr as before */
static void rsx_log_line(char* line, int len, int cap)
{
    if (len < 0) return;
    if (len >= cap - 1) { len = cap - 2; line[len++] = '\n'; line[len] = 0; }   /* cut: keep the newline */
    if (g_rsx_log_hook) g_rsx_log_hook(line, (unsigned)len);
    else                fputs(line, stderr);
}
/* (minimap) one formatted line the same way (the HUDLOG lines: a key-asked
 * window prints ~100 draws at once, which must not hold the RSX thread on a
 * slow disk the way direct stderr writes would) */
static void rsx_logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void rsx_logf(const char* fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    rsx_log_line(line, k, (int)sizeof line);
}
void rsx_lim_event(int id, int kind, const char* what)
{
    if (id < 0 || id >= RSX_LIM_COUNT) return;
    rsx_lim* l = &g_rsx_lim[id];
    const unsigned long long n = kind ? ++l->evict : ++l->full;
    l->frame_ev++;
    s_lim_any = 1;
    /* nothing silent, nothing flooding: the 1st, 2nd, 3rd, then every power of two */
    if (n <= 3u || (n & (n - 1u)) == 0u) {
        char line[640];
        const int k = snprintf(line, sizeof line, "[limits] %s %s #%llu%s%s (use %llu, peak %llu, cap %llu)\n",
                               l->name, kind ? "evicted a live entry" : "FULL", n, what ? ": " : "",
                               what ? what : "", l->cur, l->peak, l->cap);
        rsx_log_line(line, k, (int)sizeof line);
    }
}
const char* rsx_lim_take_frame(char* buf, unsigned n)
{
    if (!n) return "";
    buf[0] = 0;
    /* (limits) the runtime's gauges (ps3_limits.h) hit since the last call come first */
    unsigned p = ps3_limits_pending() ? (unsigned)ps3_limits_take_frame(buf, 0, (int)n) : 0u;
    if (!s_lim_any) return buf;
    s_lim_any = 0;
    for (int i = 0; i < RSX_LIM_COUNT; i++) {
        if (!g_rsx_lim[i].frame_ev) continue;
        const int w = snprintf(buf + p, n - p, "%s%s:%llu", p ? "," : "", g_rsx_lim[i].name, g_rsx_lim[i].frame_ev);
        g_rsx_lim[i].frame_ev = 0;
        if (w < 0 || (unsigned)w >= n - p) { buf[p] = 0; break; }
        p += (unsigned)w;
    }
    return buf;
}
int rsx_lim_format(char* line, int size, const char* why)
{
    if (!line || size < 128) return 0;
    int p = 0;
#define LIM_APPEND(...) do { if (p < size) { const int w_ = snprintf(line + p, (size_t)(size - p), __VA_ARGS__); \
                                             if (w_ > 0) p += w_; } } while (0)
    LIM_APPEND("[limits] %s:", why ? why : "summary");
    for (int i = 0; i < RSX_LIM_COUNT && p < size - 64; i++) {
        const rsx_lim* l = &g_rsx_lim[i];
        if (!l->peak && !l->full && !l->evict) continue;
        LIM_APPEND(" %s=%llu/", l->name, l->peak);
        if (l->cap) LIM_APPEND("%llu", l->cap); else LIM_APPEND("-");
        if (l->full)  LIM_APPEND("!%llu", l->full);
        if (l->evict) LIM_APPEND("~%llu", l->evict);
    }
#undef LIM_APPEND
    if (p > 0 && p < size)   /* (limits) the runtime's half: process + ps3_lim gauges */
        p = ps3_limits_format(line, p, size);
    if (p < 0) p = 0;
    if (p >= size) p = size - 1;
    line[p] = 0;
    return p;
}
void rsx_lim_summary(FILE* f, const char* why)
{
    if (!f) return;
    char line[3072];
    int p = rsx_lim_format(line, (int)sizeof line - 1, why);
    line[p++] = '\n'; line[p] = 0;
    if (f == stderr && g_rsx_log_hook) { g_rsx_log_hook(line, (unsigned)p); return; }   /* (rsx5) */
    fputs(line, f);
    fflush(f);
}
static void eng_dsp_limit(int what, u32 n)
{
    if (what == 2) { if (n > g_rsx_lim[RSX_LIM_IMM].peak) rsx_lim_use(RSX_LIM_IMM, n); return; }
    if (what == 1) rsx_lim_event(RSX_LIM_IMM, 0, "an immediate-mode draw had more vertices than the cap: the rest are not drawn");
    else           rsx_lim_event(RSX_LIM_INLINE, 0, "an inline vertex stream past the cap: the draw is dropped");
}
static void rsx_lim_atexit(void) { rsx_lim_summary(stderr, "at exit (peak/cap, !full ~live evictions)"); }
void rsx_lim_frame(void)
{
    static int on = -1;
    static unsigned long long last;
    extern unsigned long long ps3_ms_now(void);
    if (__builtin_expect(on < 0, 0)) { const char* e = getenv("PS3RECOMP_LIMITS"); on = e && *e && *e != '0'; }
    if (!on) return;
    const unsigned long long now = ps3_ms_now();
    if (!last) { last = now; return; }
    static unsigned long long period = 0;   /* (limits) PS3RECOMP_LIMITS_S=<s>, default 5 */
    if (!period) { const char* e = getenv("PS3RECOMP_LIMITS_S"); const double v = e ? atof(e) : 0.0;
                   period = v >= 1.0 ? (unsigned long long)(v * 1000.0) : 5000u; }
    if (now - last < period) return;
    last = now;
    rsx_lim_summary(stderr, period == 5000u ? "5s (peak/cap, !full ~live evictions)"
                                            : "periodic (peak/cap, !full ~live evictions)");
}
/* Non-zero: eng_texture_upload refills this 2D texture in place instead of
 * creating one (the atlas redraw when the backend has no object to spare). */
static u32 s_upload_into;

typedef struct { u64 key; u32 handle; u8 fixed; u32 fbf; } eng_pipeline;   /* fbf: s_fbf.applied */

/* base: VERTEX_DATA_BASE_INDEX when an index packet arrived (sink_draw_index;
 * 0 for an array packet, which the base index does not apply to). */
typedef struct { u32 first, count, base; } eng_batch;

typedef struct {
    u32 location, offset, pitch, width, height;
    int valid;
} eng_display_buffer;

static struct {
    const rsx_draw_backend* be;
    int ready;
    int default_on;
    struct {
        int enabled, sample_frame, active;
        u32 attempts, draws;
        u64 start, draw_start, waits, waits_before_draw;
        u64 prep_ns, draw_ns, wait_ns, cpu_start, prep_cpu_ns;
        u32 cpu_samples;
    } shadow;
    int texture_timing_enabled;
    int direct_triangle_indices_enabled;
    int index_bounds_enabled;
    u32 width, height;

    rsx_dispatch rsx;

    eng_surface surfaces[ENG_MAX_SURFACES];
    u32 n_surfaces;
    eng_zdepth zdepths[ENG_MAX_ZDEPTHS];
    u32 n_zdepths;
    eng_texture textures[ENG_MAX_TEXTURES];
    u32 n_textures;
    eng_pipeline pipelines[ENG_MAX_PIPELINES];
    u32 n_pipelines;
    eng_display_buffer display_buffers[8];

    u32 frames;
    u64 texture_use_serial;
    u32 guest_draws;
    u32 last_guest_draws;
    u32 last_present_surface;
    u32 last_flip_buffer;

    /* staging: decoded texture levels, the constant blocks, the index list */
    u8* tex_staging;
    u32 tex_staging_cap;
    u8* vp_cb;
    /* The vp_c[] rows the current vertex program can read (eng_vertex_layout):
     * vpc_full when it reads any row (relative addressing, no end flag, or no
     * guest program), else [vpc_lo, vpc_lo + vpc_n). */
    int vpc_full;
    u32 vpc_lo, vpc_n;
#ifdef __SWITCH__
    rsx_constant_plan vpc_sparse;
#endif
    u8* fp_cb;
    u32 fp_cb_cap;
    u32* indices;
    u32 index_cap;

    /* The draw's fragment-program constants: the program memo's block (see
     * eng_fp_current), valid until the next draw's lookup. */
    const rsx_fp_constant_block* fp_constants;
    int animated_index_reuse;
    int animated_index_cache_used;
    u64 animated_index_draws, animated_index_bytes;
    int direct_remap_enabled;
    int implicit_range_enabled;
    rsx_direct_cache *direct_reuse;
    u64 implicit_draws, implicit_indices, implicit_ref_bytes, implicit_fallbacks;
    int hash_pair_enabled;
    u64 direct_remap_draws, direct_remap_indices, direct_remap_zero_based, direct_remap_sparse;
} g;

/* (rnd1) PS3RECOMP_ENG_DELTA (rsx_draw_delta.inc, included before sink_end):
 * what the stages below report to it. s_dl_bump_rec: eng_surface_get_kq notes
 * the target slots whose stamp it moved (the draw's target lookup replays them
 * when it is reused); s_dl_zgen: a depth target was made or replaced;
 * s_tex_volatile: the draw's textures came from a path whose result depends on
 * what was drawn before (depth / colour copies, framebuffer fetch, the GPU light
 * passes), so the next draw binds them again; s_dl_ev: an engine event that
 * ends every reuse (clear, write-back, present). */
static int s_dl_bump_rec;
static u32 s_dl_bumps[8], s_dl_nbumps;
static u32 s_dl_zgen;
static int s_dl_surf_fail;   /* a target or depth lookup could not make its object (retried next draw) */
static int s_tex_volatile;
static u32 s_dl_ev;
static inline void dl_note_bump(u32 slot)
{
    if (!s_dl_bump_rec) return;
    if (s_dl_nbumps < 8u) s_dl_bumps[s_dl_nbumps++] = slot;
    else s_dl_nbumps = 9u;   /* more than a replay holds: not reusable */
}

static void eng_apply_depth_bias(u32 zeta_offset, const rsx_be_render_state* rs)
{
    if (!g.be->set_depth_bias) return;
    if (__builtin_expect(__atomic_load_n(&s_poly_offset, __ATOMIC_RELAXED) < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_POLY_OFFSET");
        const int v = e ? atoi(e) : 1;
        __atomic_store_n(&s_poly_offset, v > 0 ? v : 0, __ATOMIC_RELAXED);
        ps3_toggle_watch(PS3T_ENG_POLY_OFFSET, eng_poly_offset_set);
    }
    static float units_k = -1.0f; static int log_on = -1;
    if (units_k < 0.0f) { const char* e = getenv("PS3RECOMP_ENG_POLY_OFFSET_UNITS");
        units_k = e ? (float)atof(e) : 1.0f; if (units_k < 0.0f) units_k = 0.0f;
        e = getenv("PS3RECOMP_ENG_POLY_OFFSET_LOG"); log_on = e && *e == '1'; }
    const u32 en = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FILL) & 1u;
    const u32 sr = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_SCALE), br = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_BIAS);
    float slope = 0.0f, constant = 0.0f;
    const int mode = __atomic_load_n(&s_poly_offset, __ATOMIC_RELAXED);
    if (en && mode) {
        memcpy(&slope, &sr, 4); memcpy(&constant, &br, 4);
        if (slope != slope) slope = 0.0f;
        if (constant != constant) constant = 0.0f;
        constant *= units_k * (float)mode;   /* mode > 1: diagnostic multiple */
        if (slope > 0.0f && constant >= 0.0f) {   /* PS3RECOMP_ENG_SOFT_BIAS */
            int sbv = __atomic_load_n(&s_soft_bias, __ATOMIC_RELAXED);
            if (__builtin_expect(sbv < 0, 0)) sbv = ps3_toggle_watch(PS3T_ENG_SOFT_BIAS, eng_soft_bias_set) != 0;
            const int soft = sbv ? ps3_lightfx_get(PS3_LFX_SOFT_SHADOWS) : 0;
            if (soft > 0) slope *= (float)(soft + 1);
        }
    }
    /* PS3RECOMP_ENG_BACKFACE_CASTER_BIAS (diagnostic, see SHADE_BACKFACE). */
    static int sb = -1000;
    if (sb == -1000) { const char* e = getenv("PS3RECOMP_ENG_BACKFACE_CASTER_BIAS"); sb = e ? atoi(e) : 0; }
    if (sb && !(en && mode) && rs->depth_write && rs->depth_test && rs->color_mask == 0 &&
        rs->cull_enable && rs->cull_face == 0x0404u) {
        slope = -(float)sb;
        constant = -1000.0f * (float)sb;
    }
    if (log_on && rs->depth_write) {
        /* Which depth targets the offset draws write, how they cull. */
        static u32 seen[64][4]; static int nseen;
        const u32 cull = rs->cull_enable ? rs->cull_face : 0;
        int k = 0; for (; k < nseen; k++)
            if (seen[k][0] == zeta_offset && seen[k][1] == (en ? sr : 0xFFFFFFFFu) && seen[k][2] == (en ? br : 0) && seen[k][3] == cull) break;
        if (k == nseen && nseen < 64) { seen[nseen][0] = zeta_offset; seen[nseen][1] = en ? sr : 0xFFFFFFFFu;
            seen[nseen][2] = en ? br : 0; seen[nseen][3] = cull; nseen++;
            float fs, fb; memcpy(&fs, &sr, 4); memcpy(&fb, &br, 4);
            fprintf(stderr, "[rsx engine] zwrite zeta 0x%08X cull 0x%X poly offset %s scale %g bias %g\n",
                    zeta_offset, cull, en ? "ON" : "off", (double)fs, (double)fb); }
    }
    rsx_replay_output_depth_bias(s_replay_capture_enabled == 1 ? &s_replay_output : NULL,
        g.be, constant, slope);
}

static void eng_apply_depth_clip(u32 zeta_offset, const rsx_be_render_state* rs, float vp_sy)
{
    if (!g.be->set_depth_clamp) return;
    if (__builtin_expect(__atomic_load_n(&s_depth_clamp, __ATOMIC_RELAXED) < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_DEPTH_CLAMP");
        __atomic_store_n(&s_depth_clamp, !(e && *e == '0'), __ATOMIC_RELAXED);
        ps3_toggle_watch(PS3T_ENG_DEPTH_CLAMP, eng_depth_clamp_set);
        e = getenv("PS3RECOMP_ENG_CLAMP_CULL_FLIP");
        __atomic_store_n(&s_clamp_cull_flip, e && atoi(e) > 0, __ATOMIC_RELAXED);
        ps3_toggle_watch(PS3T_ENG_CLAMP_CULL_FLIP, eng_clamp_cull_flip_set);
    }
    const u32 v = rsx_dsp_reg(&g.rsx, 0x1D78);
    const int clamp = __atomic_load_n(&s_depth_clamp, __ATOMIC_RELAXED)
                   && ((v & 0xF0u) != 0 || (v & 0xFu) == 0);
    static int log_on = -1;
    if (log_on < 0) { const char* e = getenv("PS3RECOMP_ENG_POLY_OFFSET_LOG"); log_on = e && *e == '1'; }
    if (log_on) {
        static u32 seen[64][3]; static int nseen;
        const u32 cf = (rs->cull_enable ? rs->cull_face : 0) | (rs->front_face << 16) | (vp_sy < 0.0f ? 0x80000000u : 0);
        int k = 0; for (; k < nseen; k++) if (seen[k][0] == zeta_offset && seen[k][1] == v && seen[k][2] == cf) break;
        if (k == nseen && nseen < 64) { seen[nseen][0] = zeta_offset; seen[nseen][1] = v; seen[nseen][2] = cf; nseen++;
            fprintf(stderr, "[rsx engine] zeta 0x%08X ZMIN_MAX_CONTROL 0x%X -> depth %s; cull 0x%X front 0x%X viewport y %s\n",
                    zeta_offset, v, clamp ? "clamp" : "clip", rs->cull_enable ? rs->cull_face : 0, rs->front_face,
                    vp_sy < 0.0f ? "-" : "+"); }
    }
    rsx_replay_output_depth_clamp(s_replay_capture_enabled == 1 ? &s_replay_output : NULL,
        g.be, clamp);
}

/* The decompilers' HLSL. The VP decompiler builds bodies up to 192 KB. */
static char s_vs_hlsl[256 * 1024];
static char s_ps_hlsl[256 * 1024];

/* The draw accumulator: one BEGIN_END group's batches, references and cuts. */
static struct {
    eng_batch arr[ENG_MAX_BATCHES];
    u32 n_arr;
    eng_batch idx[ENG_MAX_BATCHES];
    u32 n_idx;
    u32 n_packets;
    /* (minimap2) The index packets' VERTEX_DATA_BASE_INDEX: idx_base is the
     * first packet's; idx_mixed = some packet had another one (an instanced
     * draw: a title sets BASE_INDEX before each instance's packet inside one
     * BEGIN/END -- inFAMOUS 2's 0x0018358C -- and often resets it before END,
     * so the register at END is no packet's). eng_idx_base(). */
    u32 idx_base;
    int idx_mixed;

    rsx_vertex_ref* refs;
    u32 n_refs, cap_refs, n_source_refs;
    int refs_remapped;
    /* A cache hit or a dense direct run can leave refs[1..n_refs)
     * unwritten. Materialize before a general fetch or CPU refetch. */
    u32 refs_lazy, lazy_base;
    int implicit_range;
    const u32 *borrowed_indices;
    rsx_vertex_remap ref_remap;

    u32* cuts;
    u32 n_cuts, cap_cuts;

    u8* verts;
    u64 verts_cap;
    u32 n_verts;
    u32 vbuf;          /* a cached persistent vertex buffer this draw uses, else 0 */
    int vbuf_hit;      /* dc.verts was NOT filled: the cache supplied the vertices */
    const void* vce;   /* (dofov) that cache entry (eng_vc_entry): its position box, PS3RECOMP_WIDE_FILL */

    rsx_vertex_layout_plan layout;
    rsx_vertex_fetch_plan fetch_plan;
    int fetch_ok;
    /* (rsx-vtx) refs are one run of vertex ids from refs[0] (one base): the
     * fetch's fast path may read straight down the spans */
    int consecutive;
    /* (rsx-vtx) PS3RECOMP_ENG_PAIR_MEMO hit: fetch_plan was not prepared for
     * this draw (the non-indexed refetch in sink_end prepares it) */
    int plan_stale;

    /* INLINE_ARRAY stream for this group, when the vertices came down the
     * FIFO rather than from a vertex array. */
    const u8* inl;
    u32 inl_bytes;
    int animated_index_eligible;
} dc;

/* ---- guest memory -------------------------------------------------------- */

/* rsx_dsp_* locations are RSX_LOCATION_LOCAL = 0 / _MAIN = 1;
 * cellGcmResolveLocated's argument is the opposite sense (1 = local), and
 * getting that backwards resolves every VRAM object through the IO table. */
static rsx_vertex_guest_ptr_fn s_guest_reader;
static void* s_guest_user;

void rsx_draw_engine_set_guest_memory(rsx_vertex_guest_ptr_fn reader, void* user)
{
    s_dl_ev++;   /* (rnd1) PS3RECOMP_ENG_DELTA */
    s_guest_reader = reader;
    s_guest_user = user;
}

static inline const u8* eng_guest_ptr_raw(u32 location, u32 offset, u32 min_bytes)
{
    if (!min_bytes || min_bytes > (256u << 20)) return NULL;
    if (s_guest_reader) return s_guest_reader(s_guest_user, location, offset, min_bytes);
    if (!vm_base) return NULL;
    const u32 ea = cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset);
    if (!ea) return NULL;
    if (ppu_vm_size && (u64)ea + min_bytes > ppu_vm_size) return NULL;
    return vm_base + ea;
}
static const u8* eng_guest_ptr(void* user, u32 location, u32 offset,
                               u32 min_bytes)
{
    (void)user;
    const u8* p = eng_guest_ptr_raw(location, offset, min_bytes);
    if (__builtin_expect(s_rr_on > 0, 0) && p) rsx_replay_span(RSX_REPLAY_SPAN_MAP, p, min_bytes);   /* (rsx-replay) check mode */
    return p;
}

static u64 eng_fnv1a(const void* data, u32 n, u64 hash)
{
    const u8* p = (const u8*)data;
    for (u32 i = 0; i < n; i++) { hash ^= p[i]; hash *= 1099511628211ull; }
    return hash;
}
/* (rsx5) PS3RECOMP_ENG_FASTKEY: the pipeline key's hash, eight bytes a step.
 * Each step is a bijection of the running hash for a given word and of the
 * word for a given hash (xor, odd multiply, xor-shift), as FNV-1a's is per
 * byte; the segment length goes in first so conditional segments cannot run
 * together. */
static int s_fastkey = -1;
static inline int eng_fastkey_on(void)
{
    if (__builtin_expect(s_fastkey < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_FASTKEY");
        s_fastkey = !(e && *e == '0');
    }
    return s_fastkey;
}
static inline u64 eng_kmix(u64 h, u64 v)
{
    h = (h ^ v) * 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 31);
}
static u64 eng_khash(const void* data, u32 n, u64 h)
{
    const u8* p = (const u8*)data;
    h = eng_kmix(h, 0x9E3779B97F4A7C15ull ^ n);
    for (; n >= 8u; n -= 8u, p += 8) { u64 v; memcpy(&v, p, 8); h = eng_kmix(h, v); }
    if (n) { u64 v = 0; memcpy(&v, p, n); h = eng_kmix(h, v); }
    return h;
}
_Static_assert(sizeof(rsx_be_render_state) % 4u == 0u &&
               offsetof(rsx_be_render_state, alpha_ref_raw) == 8u &&
               offsetof(rsx_be_render_state, blend_enable) == 16u,
               "rsx_be_render_state: the fast key hashes it as two runs of u32 fields");

/* ---- render state -------------------------------------------------------- */

void rsx_draw_engine_decode_render_state(const rsx_dispatch* rsx,
                                         rsx_be_render_state* rs)
{
    memset(rs, 0, sizeof(*rs));
    rs->alpha_test_enable = rsx_dsp_reg(rsx, M_ALPHA_TEST_ENABLE) & 1;
    rs->alpha_func   = rsx_dsp_reg(rsx, M_ALPHA_FUNC);
    rs->alpha_ref_raw = rsx_dsp_reg(rsx, M_ALPHA_REF);
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(rsx, &sf);
    rs->alpha_ref_format = sf.color_format;
    rs->rt_fp16 = sf.color_format == RSX_SURFACE_FMT_F_W16Z16Y16X16;
    rs->blend_enable = rsx_dsp_reg(rsx, M_BLEND_ENABLE) & 1;
    const u32 sfac = rsx_dsp_reg(rsx, M_BLEND_SFACTOR);
    const u32 dfac = rsx_dsp_reg(rsx, M_BLEND_DFACTOR);
    const u32 eq   = rsx_dsp_reg(rsx, M_BLEND_EQUATION);
    rs->sf_rgb = sfac & 0xFFFF; rs->sf_a = sfac >> 16;
    rs->df_rgb = dfac & 0xFFFF; rs->df_a = dfac >> 16;
    rs->eq_rgb = eq & 0xFFFF;   rs->eq_a = eq >> 16;
    rs->depth_test  = rsx_dsp_reg(rsx, M_DEPTH_TEST_ENABLE) & 1;
    rs->depth_write = rsx_dsp_reg(rsx, M_DEPTH_WRITE) & 1;
    rs->depth_func  = rsx_dsp_reg(rsx, M_DEPTH_FUNC);
    rs->cull_enable = rsx_dsp_reg(rsx, 0x183C) & 1;
    rs->cull_face   = rsx_dsp_reg(rsx, 0x1830);
    rs->front_face  = rsx_dsp_reg(rsx, 0x1834);
    /* PS3RECOMP_ENG_CLAMP_CULL_FLIP=1 (live, DIAGNOSTIC): the opposite
     * winding for draws with the depth clamp set (inFAMOUS 2: the sun-shadow
     * casters), to tell which faces of an object land in the shadow map. */
    if (__atomic_load_n(&s_clamp_cull_flip, __ATOMIC_RELAXED) > 0 && (rsx_dsp_reg(rsx, 0x1D78) & 0xF0u))
        rs->front_face = rs->front_face == 0x0901u ? 0x0900u : 0x0901u;
    /* The RAW register: a game-written 0 is a real "write no colour channel"
     * (a depth-prime pass), and rsx_dispatch_init seeds the nv40 reset value
     * so never-written reads as all-on. */
    rs->color_mask  = rsx_dsp_reg(rsx, M_COLOR_MASK);
    rs->color_mask_mrt = rsx_dsp_reg(rsx, 0x0370) & 0xFFF0u;
    rs->blend_mrt      = rsx_dsp_reg(rsx, 0x036C) & 0xEu;
    rs->stencil_enable    = rsx_dsp_reg(rsx, M_STENCIL_TEST_ENABLE) & 1;
    rs->stencil_two_sided = rsx_dsp_reg(rsx, M_TWO_SIDED_STENCIL) & 1;
    rs->s_func       = rsx_dsp_reg(rsx, M_STENCIL_FUNC);
    rs->s_func_mask  = rsx_dsp_reg(rsx, M_STENCIL_FUNC_MASK) & 0xFF;
    rs->s_write_mask = rsx_dsp_reg(rsx, M_STENCIL_MASK) & 0xFF;
    rs->s_fail       = rsx_dsp_reg(rsx, M_STENCIL_OP_FAIL);
    rs->s_zfail      = rsx_dsp_reg(rsx, M_STENCIL_OP_ZFAIL);
    rs->s_zpass      = rsx_dsp_reg(rsx, M_STENCIL_OP_ZPASS);
    rs->bs_func      = rsx_dsp_reg(rsx, M_BACK_STENCIL_FUNC);
    rs->bs_fail      = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_FAIL);
    rs->bs_zfail     = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_ZFAIL);
    rs->bs_zpass     = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_ZPASS);
}

u64 rsx_draw_engine_hash_render_state(const rsx_be_render_state* rs, u64 hash)
{
#define ENG_HASH_FIELD(name) hash = eng_fnv1a(&rs->name, sizeof(rs->name), hash)
    /* The alpha REFERENCE is deliberately absent: it lives in the fragment
     * constant block, so a title animating a fade must not compile a new
     * pipeline per frame. Enable and compare mode still select a variant.
     * Every field is listed by name so struct padding can never be identity
     * (rsx_live_draw.c:3151-3185). */
    ENG_HASH_FIELD(alpha_test_enable);
    ENG_HASH_FIELD(alpha_func);
    ENG_HASH_FIELD(blend_enable);
    ENG_HASH_FIELD(sf_rgb);
    ENG_HASH_FIELD(df_rgb);
    ENG_HASH_FIELD(sf_a);
    ENG_HASH_FIELD(df_a);
    ENG_HASH_FIELD(eq_rgb);
    ENG_HASH_FIELD(eq_a);
    ENG_HASH_FIELD(depth_test);
    ENG_HASH_FIELD(depth_write);
    ENG_HASH_FIELD(depth_func);
    ENG_HASH_FIELD(cull_enable);
    ENG_HASH_FIELD(cull_face);
    ENG_HASH_FIELD(front_face);
    ENG_HASH_FIELD(color_mask);
    ENG_HASH_FIELD(color_mask_mrt);
    ENG_HASH_FIELD(blend_mrt);
    ENG_HASH_FIELD(rt_fp16);
    ENG_HASH_FIELD(stencil_enable);
    ENG_HASH_FIELD(stencil_two_sided);
    ENG_HASH_FIELD(s_func);
    ENG_HASH_FIELD(s_func_mask);
    ENG_HASH_FIELD(s_write_mask);
    ENG_HASH_FIELD(s_fail);
    ENG_HASH_FIELD(s_zfail);
    ENG_HASH_FIELD(s_zpass);
    ENG_HASH_FIELD(bs_func);
    ENG_HASH_FIELD(bs_fail);
    ENG_HASH_FIELD(bs_zfail);
    ENG_HASH_FIELD(bs_zpass);
#undef ENG_HASH_FIELD
    return hash;
}

/* ---- topology expansion -------------------------------------------------- */

/* Every expansion is bounded by the restart cuts, so a strip that the guest
 * broke with the sentinel index gets no connecting triangle across the break.
 * Missing that decode is what upstream's aa7fb63 records as "the exploded
 * spiky mesh that occluded the scene". */
u32 rsx_draw_engine_topology_index_count(u32 primitive, u32 source_refs,
                                         const u32* cuts, u32 cut_count)
{
    const u32 segments = cut_count + 1;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES:
        return source_refs - source_refs % 3u;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON: {
        u32 total = 0;
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            (void)begin;
            if (count >= 3) total += (count - 2) * 3;
        }
        return total;
    }
    case RSX_PRIMITIVE_QUAD_STRIP: {
        /* Two vertices per quad after the first pair, so a segment of n
         * carries (n - 2) / 2 quads and an odd trailing vertex is dropped. */
        u32 total = 0;
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            (void)begin;
            if (count >= 4) total += ((count - 2u) / 2u) * 6u;
        }
        return total;
    }
    case RSX_PRIMITIVE_QUADS:
        return (source_refs / 4u) * 6u;
    default:
        return 0;
    }
}

static u32 eng_topology_vertex(const u32* occurrence_to_unique, u32 occurrence)
{
    return occurrence_to_unique ? occurrence_to_unique[occurrence] : occurrence;
}

void rsx_draw_engine_write_topology_indices(u32 primitive, u32 source_refs,
                                            const u32* cuts, u32 cut_count,
                                            const u32* occurrence_to_unique,
                                            u32* indices)
{
    u32 write = 0;
    const u32 segments = cut_count + 1;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES: {
        const u32 count = source_refs - source_refs % 3u;
        if (occurrence_to_unique) {
            for (u32 o = 0; o < count; o++) indices[o] = occurrence_to_unique[o];
        } else {
            for (u32 o = 0; o < count; o++) indices[o] = o;
        }
        break;
    }
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 3) continue;
            /* Odd triangles swap their first two vertices, so the whole strip
             * keeps one winding. */
            for (u32 i = 0; i + 2 < count; i++) {
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + (i & 1u));
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + 1u - (i & 1u));
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + 2u);
            }
        }
        break;
    /* A polygon is a convex fan around its own first vertex, which is what
     * both of this tree's other renderers make of one. */
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 3) continue;
            for (u32 i = 1; i + 1 < count; i++) {
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + i);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + i + 1u);
            }
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 4) continue;
            /* Every quad is split along the diagonal between the two pairs,
             * so each one keeps the strip's winding without alternating the
             * way a triangle strip has to; a cut simply starts the pairing
             * again from the segment's own first vertex. This is the
             * expansion the vtable path's emit_vertices performs. */
            for (u32 q = 0; q + 3 < count; q += 2) {
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 1u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 2u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 1u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 3u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 2u);
            }
        }
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 q = 0; q < source_refs / 4u; q++) {
            const u32 base = q * 4u;
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 1u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 2u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 2u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 3u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base);
        }
        break;
    default:
        break;
    }
}

/* Does this primitive become an indexed triangle list, and is the index buffer
 * needed at all? rsx_vertex_topology_plan answers that for the reference
 * engine, whose own expansion stops at quads. Quad strips and polygons are
 * this engine's, so their two cases are decided here rather than in the
 * shared helper, which the vendored rsx_live_draw.c also calls. */
static int eng_topology_rebuild(u32 primitive, int refs_remapped, int* indexed)
{
    if (primitive == RSX_PRIMITIVE_QUAD_STRIP ||
        primitive == RSX_PRIMITIVE_POLYGON) {
        (void)refs_remapped;
        *indexed = 1;
        return 1;
    }
    return rsx_vertex_topology_plan(primitive, refs_remapped, indexed);
}

/* ---- surfaces ------------------------------------------------------------ */

static rsx_be_format eng_surface_format(u32 color_format)
{
    switch (color_format & 0x1Fu) {
    case RSX_SURFACE_FMT_F_W16Z16Y16X16: return RSX_BE_FMT_R16G16B16A16F;
    case 0x0C: return RSX_BE_FMT_R32G32B32A32F;
    case 0x0D: return RSX_BE_FMT_R32F;
    default:   return RSX_BE_FMT_R8G8B8A8;
    }
}

/* Decode the guest's own bytes behind a colour surface into host R,G,B,A rows
 * so a freshly created target starts with what the title CPU-initialised it
 * to. Returns the staging pointer, or NULL when the bytes are unreadable or
 * the format is not one the decoder handles. */
static const void* eng_surface_seed(u32 location, u32 offset, u32 w, u32 h,
                                    rsx_be_format fmt, u32* out_row_bytes)
{
    *out_row_bytes = 0;
    if (fmt != RSX_BE_FMT_R8G8B8A8) return NULL;
    /* Only a surface in IO-mapped MAIN memory is seeded. RSX local memory is
     * reserved and not backed by this tree's guest VM -- runtime/memory/vm.h
     * maps the whole space PROT_NONE and commits main memory and the stacks,
     * leaving a runner to commit what its own title needs -- so reading a VRAM
     * surface's backing would fault long before it could help. Both halves are
     * checked: the DMA context says which space the offset is in, and the IO
     * table says the page is really mapped. */
    if (location != RSX_LOCATION_MAIN ||
        (!s_guest_reader && !cellGcmResolveIO(offset))) return NULL;
    rsx_tex_layout tl;
    /* A8R8G8B8 with the LN bit: a surface is linear, never swizzled. */
    rsx_texture_layout(0x85u | 0x20u, w, h, &tl);
    if (!tl.face_bytes || !tl.dst_row_bytes) return NULL;
    const u8* src = eng_guest_ptr(NULL, location, offset, tl.face_bytes);
    if (!src) return NULL;
    const u32 bytes = tl.dst_row_bytes * tl.rows;
    if (g.tex_staging_cap < bytes) {
        u8* n = (u8*)realloc(g.tex_staging, bytes);
        if (!n) return NULL;
        g.tex_staging = n;
        g.tex_staging_cap = bytes;
    }
    rsx_texture_decode(g.tex_staging, tl.dst_row_bytes, src, w, h, &tl,
                       rsx_texture_argb_is_rgba());
    *out_row_bytes = tl.dst_row_bytes;
    return g.tex_staging;
}

/* A 1024-bit filter over the colour targets' (location, offset), rebuilt
 * when a slot is (re)assigned (eng_surface_get is the only writer): 0 means no
 * target is at that address, so a texture unit's search over every target can
 * be skipped. A stale filter only errs towards 1. PS3RECOMP_ENG_SURF_FILTER=1 to
 * use it (default off: no measured gain). rsx3 2026-11-08: default ON (=0 off) -- with
 * LAZY_REFS, PLAN_LAYOUT and the E-core worker (and FP_MEMO=64, since reverted), city heavy view +4.7%. */
static u32 s_surf_gen, s_surf_filter_gen = ~0u;
static u64 s_surf_filter[16];
static u32 eng_surf_hash(u32 location, u32 offset) { return ((offset ^ (location << 30)) * 0x9E3779B1u) >> 22; }
static int eng_surface_maybe(u32 location, u32 offset)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_SURF_FILTER"); on = !(e && e[0] == '0'); }   /* rsx3: default on */
    if (!on) return 1;
    if (s_surf_filter_gen != s_surf_gen) {
        memset(s_surf_filter, 0, sizeof s_surf_filter);
        for (u32 i = 0; i < g.n_surfaces; i++) {
            const u32 h = eng_surf_hash(g.surfaces[i].location, g.surfaces[i].offset);
            s_surf_filter[h >> 6] |= 1ull << (h & 63u);
        }
        s_surf_filter_gen = s_surf_gen;
    }
    const u32 h = eng_surf_hash(location, offset);
    return (int)((s_surf_filter[h >> 6] >> (h & 63u)) & 1u);
}

/* ---- effects resolution (PS3RECOMP_FX_RES) -------------------------------
 * Many PS3 titles draw their particles into a small offscreen target and
 * blend it over the frame afterwards. inFAMOUS 2 draws fire, smoke, sparks,
 * debris and the Beast's burning body into 512x288 (0.4 of the 1280x720
 * frame, colour target 0x00B9E000), tested against a 512x288 depth it makes
 * by depth export with a dummy colour target at 0x0F770000; the composite
 * stretches that 2.5x, which is where the blocky edges round fire and smoke
 * and the stair-stepped Beast silhouette come from.
 *
 *   PS3RECOMP_FX_RES=<k> (live)  render the listed targets k times larger:
 *                                1 = as the game (default), 2, 2.5, ...
 *                                (quarter steps, at most 4), "full" = the
 *                                display's size (2.5 for 512x288 at 720p).
 *   PS3RECOMP_FX_RES_TARGETS=<list>  which colour targets: "WxH" (any
 *                                target that size) or "0xOFFSET:WxH"; comma
 *                                separated. Default "512x288" (both of the
 *                                game's particle targets, nothing else).
 *
 * Only the backend image grows: the engine keeps the guest's size for every
 * decision, scales the viewport and scissor of draws into such a target,
 * makes their depth attachment large enough, and scales the top-left crop a
 * later reader of that depth takes (z->kq records the scale of the last
 * depth write, so a zeta shared with an unscaled pass, the water
 * reflection's 256x256, still crops right). Textures that sample the target
 * use normalised coordinates and see the larger image as is. A target the
 * guest reads back through memory (a write-back) is put back to its own
 * size for good, and one the engine would seed from guest memory starts
 * cleared instead. Fragment programs that read WPOS as a screen position
 * would see scaled pixels: in the 1499 programs of the Beast-fight shader
 * dump none does except through the depth-bounds emulation (its own pixel of
 * a depth copy at the same scale, so it stays right); the particle programs
 * reach the soft-particle depth through projective texcoords.
 * Off (1) costs one load per target lookup. */
#define ENG_FXRES_MAX 8
static volatile int s_fxres_q = -1;   /* quarter steps; 4 = off, -2 = "full", -1 not read yet */
static struct { u32 off, w, h; } s_fxres_t[ENG_FXRES_MAX];
static u32 s_fxres_n;
static u32 s_fxres_block[ENG_FXRES_MAX];   /* (offset ^ location << 31) + 1 of targets put back for good */
static u32 s_fxres_nblock;

static int eng_fxres_parse(const char* v)
{
    if (!v || !*v) return 4;
    if (!strcmp(v, "full") || !strcmp(v, "FULL")) return -2;
    const double k = atof(v);
    if (!(k > 1.0)) return 4;
    int q = (int)(k * 4.0 + 0.5);
    return q > 16 ? 16 : q < 4 ? 4 : q;
}
static int eng_fxres_apply(const char* v)
{
    const int q = eng_fxres_parse(v);
    const int was = __atomic_load_n(&s_fxres_q, __ATOMIC_RELAXED);
    if (q != was && !(was == -1 && q == 4))
        fprintf(stderr, "[fxres] effects resolution %s (targets:%s%s)\n", q == 4 ? "as the game" : v,
                s_fxres_n ? "" : " none", s_fxres_n ? (getenv("PS3RECOMP_FX_RES_TARGETS") ? getenv("PS3RECOMP_FX_RES_TARGETS") : " 512x288") : "");
    __atomic_store_n(&s_fxres_q, q, __ATOMIC_RELAXED);
    return 1;
}
static void eng_fxres_init(void)
{
    const char* t = getenv("PS3RECOMP_FX_RES_TARGETS");
    if (!t) t = "512x288";
    s_fxres_n = 0;
    while (*t && s_fxres_n < ENG_FXRES_MAX) {
        while (*t == ',' || *t == ' ') t++;
        if (!*t) break;
        char* e;
        u32 off = ~0u, w, h;
        const unsigned long a = strtoul(t, &e, 0);
        if (*e == ':') { off = (u32)a; t = e + 1; w = (u32)strtoul(t, &e, 10); }
        else w = (u32)a;
        if (*e != 'x' && *e != 'X') break;
        h = (u32)strtoul(e + 1, &e, 10);
        if (w && h) { s_fxres_t[s_fxres_n].off = off; s_fxres_t[s_fxres_n].w = w; s_fxres_t[s_fxres_n].h = h; s_fxres_n++; }
        t = e;
    }
    eng_fxres_apply(getenv("PS3RECOMP_FX_RES"));
}

/* The scale (quarter steps, 4 = none) the target at this address and guest
 * size gets now. */
static u32 eng_fxres_kq(u32 location, u32 offset, u32 w, u32 h)
{
    int q = __atomic_load_n(&s_fxres_q, __ATOMIC_RELAXED);
    if (__builtin_expect(q == 4, 1)) return 4u;
    if (q == -1) { eng_fxres_init(); q = __atomic_load_n(&s_fxres_q, __ATOMIC_RELAXED); if (q == 4) return 4u; }
    u32 i = 0;
    for (; i < s_fxres_n; i++)
        if (s_fxres_t[i].w == w && s_fxres_t[i].h == h && (s_fxres_t[i].off == ~0u || s_fxres_t[i].off == offset)) break;
    if (i == s_fxres_n) return 4u;
    const u32 id = (offset ^ (location << 31)) + 1u;
    for (u32 b = 0; b < s_fxres_nblock; b++) if (s_fxres_block[b] == id) return 4u;
    if (q == -2) q = (int)((4u * g.width + w / 2u) / w);   /* "full": the display's width */
    if (q > 16) q = 16;
    if (q < 4) q = 4;
    while (q > 4 && ((u32)q * w / 4u > ENG_MAX_SURFACE_DIM || (u32)q * h / 4u > ENG_MAX_SURFACE_DIM)) q--;
    return (u32)q;
}
static inline u32 eng_fxres_px(u32 v, u32 kq) { return kq > 4u ? (v * kq + 3u) / 4u : v; }
/* Whether a target is on the list, whatever the scale (the dump's
 * effects-texture list, PS3_MODS_DUMP). */
static int eng_fxres_listed(u32 offset, u32 w, u32 h)
{
    for (u32 i = 0; i < s_fxres_n; i++)
        if (s_fxres_t[i].w == w && s_fxres_t[i].h == h && (s_fxres_t[i].off == ~0u || s_fxres_t[i].off == offset)) return 1;
    return 0;
}

/* A scaled target the guest reads back through memory: back to its own size
 * for good (the backend cannot hand back the guest's pixels of a larger
 * image). The next lookup recreates it. */
static void eng_fxres_block(eng_surface* s)
{
    const u32 id = (s->offset ^ (s->location << 31)) + 1u;
    if (s_fxres_nblock < ENG_FXRES_MAX) s_fxres_block[s_fxres_nblock++] = id;
    fprintf(stderr, "[fxres] target %u:0x%08X %ux%u is read back by the guest: kept at its own size from now on\n",
            s->location, s->offset, s->w, s->h);
}

/* ---- (fx12) the glow and blur chain at the PS3's size (PS3RECOMP_FX_GLOW) --
 * GitHub issue #12: above 720p the glow round lightning, Cole's charged arms
 * and lamps looked blocky and doubled ("ghosting"). That glow is the game's
 * bloom. Each frame it takes the lit picture (a display buffer, 1280x720)
 * down to 320x180 with four POINT taps one texel either side of every 4x4
 * block (FP e6ffee402389db0a, offsets +-1/1280, +-1/720), adds what is bright
 * (76c22dbce2a0342e, which also reads the particles' 512x288), blurs it with a
 * separable 5-tap filter (53b52e72a54d8e27: taps at +4.0, +2.4, +0.5, -1.4,
 * -3.3 texels in c[462..466], e.g. 0.0125 = 4/320), halves it four times
 * (67de822cd6878355, one bilinear tap: 160x90 .. 20x11), blurs every level
 * the same way and sums the levels (e365d8be3295ae95) into the 320x180 the
 * final pass (136d0d1989147bd8) adds to the frame. The depth of field makes
 * its quarter pictures the same way (1280x720 -> 1280x180 -> 320x180, 67de
 * then e6ff). Every offset is a constant in the guest's texels (RenderDoc
 * rd-scout1 frame 47024 events 22617..23150; HUDLOG runs cut3, kuo8-soft).
 *
 * The internal resolution ([res], PS3RECOMP_RENDER_SCALE) drew these targets
 * s times larger like every other screen target while the offsets stayed the
 * same fractions of the picture: at 1440p neighbouring taps of the blur are 2
 * texels apart, so it leaves gaps and a thin bright line comes out as five
 * copies a few pixels apart (the doubled look); the 4:1 downsample reads one
 * texel in 16 of the lit picture instead of the PS3's one in 4, so a
 * lightning bolt's glow breaks into blocks that change as it moves. (At 1080p
 * the gaps are half a texel: hardly visible.) RPCS3 hides the same thing with
 * its resolution scale threshold (targets under 320x320 are not scaled).
 *
 *   PS3RECOMP_FX_GLOW (live) 1 = the targets on the list stay at the guest's
 *       size (the game's filters are exact again), and a draw into one of
 *       them that samples a larger target reads a copy averaged down to that
 *       target's guest size (the backend's color_reduce): the PS3's sampling
 *       of an anti-aliased picture, so a thin bolt glows steadily (default);
 *       2 = the targets at the guest's size, inputs read as they are (what
 *       RPCS3's threshold gives); 0 = as before (scaled like the rest).
 *   PS3RECOMP_FX_GLOW_TARGETS=<list> (read once) "WxH" (any target that size)
 *       or "0xOFFSET:WxH", comma separated. Default: the chain's sizes.
 * The other 2D blurs of that filter (the water reflection's 256x256, the
 * 128x128 character maps) are depth-tested passes or not screen pictures:
 * left scaled. At 720p (nothing scaled) 1 changes only what PS3RECOMP_FX_RES
 * above 1 changed: the bright pass reads the particles averaged down to the
 * 512x288 the PS3's bloom saw. PS3_TOGGLE_FILE: PS3RECOMP_FX_GLOW_MODE=0|1|2. */
#define ENG_GLOW_MAX 16
static volatile int s_glow_mode = -1;   /* 0 scaled, 1 guest size + averaged inputs, 2 guest size; -1 not read yet */
static struct { u32 off, w, h; } s_glow_t[ENG_GLOW_MAX];
static u32 s_glow_n;

static int eng_glow_apply(const char* v)
{
    const int m = (v && v[0] == '0' && !v[1]) ? 0 : (v && v[0] == '2' && !v[1]) ? 2 : 1;
    const int was = __atomic_exchange_n(&s_glow_mode, m, __ATOMIC_RELAXED);
    if (m != was && !(was == -1 && m == 1))
        fprintf(stderr, "[glow] glow and blur targets %s\n",
                m == 0 ? "at the render resolution (as before)" : m == 2 ? "at the PS3's size, inputs as they are"
                                                                 : "at the PS3's size, inputs averaged down");
    return 1;
}
static void eng_glow_init(void)
{
    const char* t = getenv("PS3RECOMP_FX_GLOW_TARGETS");
    if (!t) t = "1280x180,320x180,160x90,80x45,40x22,20x11";
    s_glow_n = 0;
    while (*t && s_glow_n < ENG_GLOW_MAX) {   /* eng_fxres_init's syntax */
        while (*t == ',' || *t == ' ') t++;
        if (!*t) break;
        char* e;
        u32 off = ~0u, w, h;
        const unsigned long a = strtoul(t, &e, 0);
        if (*e == ':') { off = (u32)a; t = e + 1; w = (u32)strtoul(t, &e, 10); }
        else w = (u32)a;
        if (*e != 'x' && *e != 'X') break;
        h = (u32)strtoul(e + 1, &e, 10);
        if (w && h) { s_glow_t[s_glow_n].off = off; s_glow_t[s_glow_n].w = w; s_glow_t[s_glow_n].h = h; s_glow_n++; }
        t = e;
    }
    eng_glow_apply(getenv("PS3RECOMP_FX_GLOW"));
}
/* 1: a colour target of this guest size is made at that size whatever the
 * internal resolution (PS3RECOMP_FX_GLOW on and the size on the list). */
static u32 eng_glow_keep(u32 offset, u32 w, u32 h)
{
    int m = __atomic_load_n(&s_glow_mode, __ATOMIC_RELAXED);
    if (__builtin_expect(m < 0, 0)) { eng_glow_init(); m = __atomic_load_n(&s_glow_mode, __ATOMIC_RELAXED); }
    if (m == 0) return 0u;
    for (u32 i = 0; i < s_glow_n; i++)
        if (s_glow_t[i].w == w && s_glow_t[i].h == h && (s_glow_t[i].off == ~0u || s_glow_t[i].off == offset)) return 1u;
    return 0u;
}

/* The colour target for this (location, offset), created or reallocated when
 * the size or format moved. Returns a slot index, or ENG_INVALID.
 * rsx_live_draw.c's surface_get (2605-2690). force_kq: the effects scale
 * (PS3RECOMP_FX_RES) to use, or 0 for this target's own. force_keep: (fx12)
 * PS3RECOMP_FX_GLOW's keep to use, or -1 for this target's own. */
static u32 eng_surface_get_kq(u32 location, u32 offset, u32 want_w, u32 want_h,
                              rsx_be_format want_fmt, u32 force_kq, int force_keep)
{
    if (!want_w) want_w = g.width;
    if (!want_h) want_h = g.height;
    const u32 want_kq = force_kq ? force_kq : eng_fxres_kq(location, offset, want_w, want_h);
    /* (fx12) a target the effects scale enlarges is never kept */
    const u32 want_keep = force_keep >= 0 ? (u32)force_keep
                        : want_kq == 4u ? eng_glow_keep(offset, want_w, want_h) : 0u;
    u32 reuse = ENG_INVALID;

    /* (rsx5) PS3RECOMP_ENG_SURF_MEMO (default 1; 0 = the scan only): the four
     * targets found last are tried first. A live (address, size, format) has
     * exactly one target (only the creation below adds one, after the scan
     * found none), so a hit is the entry the scan would return; a changed
     * effects scale goes the whole way. The scan touched every target's entry
     * per bind, ~0.8% of the RSX thread in the city. */
    static int memo_on = -1;
    static u32 memo[4], memo_i;
    if (__builtin_expect(memo_on < 0, 0)) { const char* e = getenv("PS3RECOMP_ENG_SURF_MEMO"); memo_on = !(e && *e == '0'); }
    if (memo_on)
        for (u32 k = 0; k < 4u; k++) {
            const u32 i = memo[k];
            if (i < g.n_surfaces && g.surfaces[i].handle && g.surfaces[i].location == location &&
                g.surfaces[i].offset == offset && g.surfaces[i].w == want_w &&
                g.surfaces[i].h == want_h && g.surfaces[i].fmt == want_fmt &&
                (g.surfaces[i].kq ? g.surfaces[i].kq : 4u) == want_kq && g.surfaces[i].keep == want_keep) {
                g.surfaces[i].stamp = ++s_surf_clock;
                dl_note_bump(i);
                return i;
            }
        }

    /* One target per (address, size, format). Reallocating the address's
     * target whenever a pass declared a different clip (a 1280x180 strip, a
     * 256x256 tile over a 1280x720 G-buffer) threw away contents a later pass
     * samples; inFamous lit an empty G-buffer and presented black. */
    for (u32 i = 0; i < g.n_surfaces; i++)
        if (g.surfaces[i].handle && g.surfaces[i].location == location &&
            g.surfaces[i].offset == offset && g.surfaces[i].w == want_w &&
            g.surfaces[i].h == want_h && g.surfaces[i].fmt == want_fmt) {
            if ((g.surfaces[i].kq ? g.surfaces[i].kq : 4u) != want_kq ||
                g.surfaces[i].keep != want_keep) { reuse = i; break; }   /* PS3RECOMP_FX_RES / (fx12) _FX_GLOW changed */
            g.surfaces[i].stamp = ++s_surf_clock;
            dl_note_bump(i);
            if (memo_on) memo[memo_i++ & 3u] = i;
            return i;
        }

    /* Never create a target because one malformed command decoded a guest
     * pointer as clip dimensions: fall back to the newest at this address. */
    if (want_w > ENG_MAX_SURFACE_DIM || want_h > ENG_MAX_SURFACE_DIM) {
        u32 best = ENG_INVALID;
        for (u32 i = 0; i < g.n_surfaces; i++)
            if (g.surfaces[i].handle && g.surfaces[i].location == location &&
                g.surfaces[i].offset == offset &&
                (best == ENG_INVALID || g.surfaces[i].stamp > g.surfaces[best].stamp)) best = i;
        static u32 logs = 0;
        if (__atomic_fetch_add(&logs, 1, __ATOMIC_RELAXED) < 8)
            fprintf(stderr, "[rsx engine] rejected implausible surface 0x%X %ux%u;"
                            " keeping the %s target\n", offset, want_w, want_h,
                    best != ENG_INVALID ? "existing" : "absent");
        return best;
    }
    /* A free slot, else the least recently bound target (or the one whose
     * effects scale changed: replaced in place). */
    u32 slot = reuse != ENG_INVALID ? reuse : g.n_surfaces;
    if (reuse == ENG_INVALID)
        for (u32 i = 0; i < g.n_surfaces; i++) if (!g.surfaces[i].handle) { slot = i; break; }
    if (slot >= ENG_MAX_SURFACES) {
        slot = 0;
        for (u32 i = 1; i < g.n_surfaces; i++)
            if (g.surfaces[i].stamp < g.surfaces[slot].stamp) slot = i;
        rsx_lim_event(RSX_LIM_SURFACES, 1, "render-target table full: the least recently bound target is replaced (its pixels are lost)");
    }

    u32 seed_row = 0;
    /* A scaled target (PS3RECOMP_FX_RES) starts cleared: the guest's bytes
     * are its own size. */
    const void* seed = want_kq > 4u ? NULL
                     : eng_surface_seed(location, offset, want_w, want_h, want_fmt, &seed_row);
    /* (fx12) PS3RECOMP_FX_GLOW: a kept target at its own size (want_kq is 4) */
    const u32 handle = (want_keep && g.be->color_target_create_guest)
        ? g.be->color_target_create_guest(g.be->user, want_fmt, want_w, want_h, seed, seed_row)
        : g.be->color_target_create(g.be->user, want_fmt,
                                    eng_fxres_px(want_w, want_kq), eng_fxres_px(want_h, want_kq),
                                    seed, seed_row);
    if (!handle) {
        s_dl_surf_fail = 1;   /* (rnd1) the next lookup tries again: not one to reuse */
        return reuse != ENG_INVALID ? reuse : ENG_INVALID;   /* the old size rather than nothing */
    }

    eng_surface* s = &g.surfaces[slot];
    if (s->handle) g.be->color_target_release(g.be->user, s->handle);
    s_surf_gen++;                            /* eng_surface_maybe's filter */
    s->location = location; s->offset = offset;
    s->w = want_w; s->h = want_h; s->fmt = want_fmt;
    s->kq = (u8)want_kq;
    s->keep = (u8)want_keep;
    s->handle = handle;
    s->stamp = ++s_surf_clock;
    dl_note_bump(slot);
    s->wb_stamp = 0;
    if (slot == g.n_surfaces) g.n_surfaces++;
    { static u32 logs = 0, cap = 0;
      if (!cap) cap = getenv("PS3RECOMP_ENG_TEXLOG") ? 256u : 16u;   /* TEXLOG: the whole set */
      static u32 glogs = 0;
      if (want_keep) {
          if (__atomic_fetch_add(&glogs, 1, __ATOMIC_RELAXED) < 32)
              fprintf(stderr, "[glow] target %u:0x%08X %ux%u kept at the guest's size -> h%u\n",
                      location, offset, want_w, want_h, handle);
      } else if (want_kq > 4u || reuse != ENG_INVALID)
        fprintf(stderr, "[fxres] target %u:0x%08X %ux%u drawn at %ux%u -> h%u\n", location, offset,
                want_w, want_h, eng_fxres_px(want_w, want_kq), eng_fxres_px(want_h, want_kq), handle);
      else if (__atomic_fetch_add(&logs, 1, __ATOMIC_RELAXED) < cap)
        fprintf(stderr, "[rsx engine] surface %u:0x%08X %ux%u fmt %d%s -> h%u\n",
                location, offset, want_w, want_h, (int)want_fmt,
                seed ? " (seeded from guest memory)" : "", handle); }
    if (memo_on) memo[memo_i++ & 3u] = slot;
    return slot;
}
static u32 eng_surface_get(u32 location, u32 offset, u32 want_w, u32 want_h,
                          rsx_be_format want_fmt)
{
    return eng_surface_get_kq(location, offset, want_w, want_h, want_fmt, 0, -1);
}

/* The colour targets SET_SURFACE_COLOR_TARGET names, as slots into
 * g.surfaces, with A first. One for an ordinary draw; an MRT set adds B, C
 * and D, each created at target A's size and format, which is the rule the
 * vtable path's target_for binds by. Resolution stops at the first member
 * that cannot be created, as that path stops at the first gap. Returns how
 * many were resolved, or 0. */
static u32 eng_current_target_set(u32 slots[RSX_BE_MAX_COLOR_TARGETS])
{
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    /* SET_SURFACE_COLOR_TARGET 2 selects B alone; every other value starts at
     * A, and the MRT selectors add B, C and D on top of it. */
    const u32 sel = (sf.color_target == CELL_GCM_SURFACE_TARGET_1) ? 1u : 0u;
    const rsx_be_format fmt = eng_surface_format(sf.color_format);
    const u32 first = eng_surface_get(sf.color_location[sel], sf.color_offset[sel],
                                      sf.clip_w, sf.clip_h, fmt);
    if (first == ENG_INVALID) return 0;
    slots[0] = first;
    u32 n = 1;

    static const u32 mrt_from[3] = {
        CELL_GCM_SURFACE_TARGET_MRT1, CELL_GCM_SURFACE_TARGET_MRT2,
        CELL_GCM_SURFACE_TARGET_MRT3
    };
    for (u32 i = 0; i < 3; i++) {
        if (sf.color_target < mrt_from[i]) break;
        /* Every member at A's effects scale (PS3RECOMP_FX_RES): attachments of
         * one pass share one size. */
        const u32 slot = eng_surface_get_kq(sf.color_location[i + 1],
                                            sf.color_offset[i + 1],
                                            sf.clip_w, sf.clip_h, fmt,
                                            g.surfaces[first].kq ? g.surfaces[first].kq : 4u,
                                            (int)g.surfaces[first].keep);
        if (slot == ENG_INVALID) break;
        /* A set naming one buffer twice would attach the same target twice,
         * which no host API allows. */
        int seen = 0;
        for (u32 k = 0; k < n; k++) if (slots[k] == slot) seen = 1;
        if (seen) break;
        slots[n++] = slot;
    }
    return n;
}

static u32 eng_current_surface(void)
{
    u32 slots[RSX_BE_MAX_COLOR_TARGETS];
    return eng_current_target_set(slots) ? slots[0] : ENG_INVALID;
}

/* ---- per-zeta depth ------------------------------------------------------ */

/* One depth target per guest zeta address. Sharing a single resource across a
 * title's shadow, scene and post passes cross-contaminates later depth tests;
 * upstream's ef3271b records that as "the black player-character mass". */
static u32 eng_zdepth_get(u32 location, u32 offset, u32 rt_w, u32 rt_h)
{
    /* The attachment must cover the whole canvas: an early pass declaring a
     * smaller clip than the live viewport otherwise gets a target the host
     * API rejects when a later, larger pass binds it. */
    u32 want_w = rt_w > g.width ? rt_w : g.width;
    u32 want_h = rt_h > g.height ? rt_h : g.height;
    if (want_w > ENG_MAX_SURFACE_DIM || want_h > ENG_MAX_SURFACE_DIM)
        return ENG_INVALID;

    u32 slot = ENG_MAX_ZDEPTHS;
    for (u32 i = 0; i < g.n_zdepths; i++) {
        eng_zdepth* z = &g.zdepths[i];
        if (z->location == location && z->offset == offset) {
            if (z->w >= want_w && z->h >= want_h) return i;
            slot = i;
            if (want_w < z->w) want_w = z->w;
            if (want_h < z->h) want_h = z->h;
            break;
        }
    }
    int zevict = 0;
    if (slot == ENG_MAX_ZDEPTHS) {
        if (g.n_zdepths >= ENG_MAX_ZDEPTHS) {
            /* (rsx5) PS3RECOMP_ENG_ZDEPTH_EVICT (default 1; 0 = as before): the
             * table never let a buffer go, so after 64 distinct depth addresses
             * in a session every new one drew with the shared scratch depth for
             * good. Now the least recently written one makes room. */
            static int ev = -1;
            if (ev < 0) { const char* e = getenv("PS3RECOMP_ENG_ZDEPTH_EVICT"); ev = !(e && *e == '0'); }
            if (!ev) {
                rsx_lim_event(RSX_LIM_ZDEPTHS, 0, "depth-target table full: drawn with the scratch depth");
                return ENG_INVALID;
            }
            slot = 0;
            for (u32 i = 1; i < g.n_zdepths; i++)
                if (g.zdepths[i].stamp < g.zdepths[slot].stamp) slot = i;
            zevict = 1;
            rsx_lim_event(RSX_LIM_ZDEPTHS, 1, "depth-target table full: the least recently written one is replaced");
        } else slot = g.n_zdepths;
    }

    const u32 handle = g.be->depth_target_create(g.be->user, want_w, want_h);
    if (!handle) {
        s_dl_surf_fail = 1;   /* (rnd1) the next lookup tries again: not one to reuse */
        return (!zevict && slot < g.n_zdepths && g.zdepths[slot].handle) ? slot : ENG_INVALID;
    }

#ifdef __SWITCH__
    if (g.be->tag_depth_offset)
#else
    if (g.shadow.enabled && g.be->tag_depth_offset)
#endif
        g.be->tag_depth_offset(g.be->user, handle, location, offset);
    eng_zdepth* z = &g.zdepths[slot];
    if (z->handle) g.be->depth_target_release(g.be->user, z->handle);
    if (z->snapshot && g.be->texture_release) g.be->texture_release(g.be->user, z->snapshot);
    if (z->snapshot_rgba && g.be->texture_release) g.be->texture_release(g.be->user, z->snapshot_rgba);
    z->snapshot_rgba = 0;
    if (z->crop_rgba && g.be->texture_release) g.be->texture_release(g.be->user, z->crop_rgba);
    z->crop_rgba = 0; z->crop_w = z->crop_h = 0;
    if (z->crop_z && g.be->texture_release) g.be->texture_release(g.be->user, z->crop_z);
    z->crop_z = 0; z->crop_z_w = z->crop_z_h = 0; z->crop_z_valid = 0;
    z->location = location; z->offset = offset;
    z->w = want_w; z->h = want_h;
    z->handle = handle;
    s_dl_zgen++;   /* (rnd1) PS3RECOMP_ENG_DELTA: the depth table changed */
    z->snapshot = 0;
    z->cleared = 0;
    z->had_write = 0;
    z->snapshot_valid = 0;
    z->snapshot_rgba_valid = 0; z->crop_valid = 0;
    z->stamp = ++s_surf_clock;
    z->wb_stamp = 0;
    if (slot == g.n_zdepths) g.n_zdepths++;
    return slot;
}

static u64 eng_current_fp_structural(void);   /* defined with the program memo */

/* PS3RECOMP_ENG_RESOLVE_LOG=1: which programs make the engine resolve depth
 * into a sampleable copy. Every resolve ends the render pass it lands in (the
 * attachments are stored and reloaded around a full-screen decode), so a
 * stream that alternates depth writers and depth readers pays one per reader.
 * Counts (reader FP, last writer FP) pairs and prints the top ones every 4096
 * resolves. */
static void eng_resolve_note(const eng_zdepth* z, int rgba)
{
    static int on = -1;
    if (on < 0) on = getenv("PS3RECOMP_ENG_RESOLVE_LOG") ? 1 : 0;
    if (!on) return;
    enum { N = 64 };
    static struct { u64 reader, writer; u32 n; int rgba; } t[N];
    static u32 used, total;
    const u64 reader = eng_current_fp_structural();
    u32 k = 0;
    while (k < used && !(t[k].reader == reader && t[k].writer == z->writer_fp && t[k].rgba == rgba)) k++;
    if (k == used && used < N) { t[k].reader = reader; t[k].writer = z->writer_fp; t[k].rgba = rgba; t[k].n = 0; used++; }
    if (k < used) t[k].n++;
    if (++total % 4096) return;
    fprintf(stderr, "[resolve] %u depth resolves so far; top (reader fp <- last writer fp):\n", total);
    for (int r = 0; r < 8; r++) {
        int best = -1;
        for (u32 j = 0; j < used; j++) if (t[j].n && (best < 0 || t[j].n > t[best].n)) best = (int)j;
        if (best < 0) break;
        fprintf(stderr, "[resolve]   %6u  %s reader %016llX <- writer %016llX\n", t[best].n,
                t[best].rgba ? "rgba8" : "depth", (unsigned long long)t[best].reader,
                (unsigned long long)t[best].writer);
        t[best].n = 0;
    }
    for (u32 j = 0; j < used; j++) t[j].n = 0;
}

/* A depth target read back as a texture, but only once the pass has executed
 * a depth-WRITING draw: a write-enable bit alone does not prove the pass
 * produced a usable depth map, and a clear-only zeta falls through to guest
 * memory instead (rsx_live_draw.c:6016-6018, 6265-6269). */
static u32 eng_zdepth_snapshot(u32 slot)
{
    eng_zdepth* z = &g.zdepths[slot];
    if (!z->handle || !z->had_write) return 0;
    if (z->snapshot_valid && z->snapshot) return z->snapshot;
    if (!g.be->depth_snapshot) return 0;
    eng_resolve_note(z, 0);
    const u32 tex = g.be->depth_snapshot(g.be->user, z->handle, z->w, z->h);
    if (!tex) return 0;
    /* The stale copy goes: every depth write invalidates the snapshot, and the
     * sun-shadow cascades read their map after each write, so without this
     * every frame leaked a few copies until the backend's object table filled
     * and new textures sampled black. The backend keeps a released object
     * alive until no recorded draw can still name it. */
    if (z->snapshot && z->snapshot != tex && g.be->texture_release)
        g.be->texture_release(g.be->user, z->snapshot);
    z->snapshot = tex;
    z->snapshot_valid = 1;
    return tex;
}

static u32 eng_zdepth_snapshot_rgba8(u32 slot)
{
    eng_zdepth* z = &g.zdepths[slot];
    if (!z->handle || !z->had_write) return 0;
    if (z->snapshot_rgba_valid && z->snapshot_rgba) return z->snapshot_rgba;
    if (!g.be->depth_snapshot_rgba8) return 0;
    eng_resolve_note(z, 1);
    const u32 tex = g.be->depth_snapshot_rgba8(g.be->user, z->handle, z->w, z->h);
    if (!tex) return 0;
    if (z->snapshot_rgba && z->snapshot_rgba != tex && g.be->texture_release)
        g.be->texture_release(g.be->user, z->snapshot_rgba);   /* as above */
    z->snapshot_rgba = tex;
    z->snapshot_rgba_valid = 1;
    return tex;
}

/* The colour-format copy for a texture of w x h at the depth buffer's
 * address. A smaller texture over a bigger buffer is its top-left corner at
 * the buffer's pitch, not the whole buffer scaled down: inFAMOUS 2 keeps a
 * 1280x720 depth at 0x0F770000 and uses 512x288 of it for the menu's half-
 * resolution particle depth and 256x256 for the water reflection; read whole,
 * the particle test saw a 2.5x-shrunk depth (a Cole-shaped hole in the
 * debris). PS3RECOMP_ENG_DEPTH_CROP=0: always the whole buffer (old). */
static u32 eng_zdepth_snapshot_rgba8_sized(u32 slot, u32 w, u32 h)
{
    static int on = -1; if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_DEPTH_CROP"); on = e ? atoi(e) : 1; }
    eng_zdepth* z = &g.zdepths[slot];
    if (z->kq > 4u) { w = eng_fxres_px(w, z->kq); h = eng_fxres_px(h, z->kq); }   /* PS3RECOMP_FX_RES */
    if (!on || !w || !h || (w >= z->w && h >= z->h)) return eng_zdepth_snapshot_rgba8(slot);
    if (w > z->w) w = z->w;
    if (h > z->h) h = z->h;
    if (!z->handle || !z->had_write || !g.be->depth_snapshot_rgba8) return 0;
    if (z->crop_valid && z->crop_rgba && z->crop_w == w && z->crop_h == h) return z->crop_rgba;
    eng_resolve_note(z, 1);
    const u32 tex = g.be->depth_snapshot_rgba8(g.be->user, z->handle, w, h);
    if (!tex) return 0;
    if (z->crop_rgba && z->crop_rgba != tex && g.be->texture_release)
        g.be->texture_release(g.be->user, z->crop_rgba);
    z->crop_rgba = tex; z->crop_w = w; z->crop_h = h; z->crop_valid = 1;
    return tex;
}

/* The sampleable (R32F) copy for a DEPTH-format texture of w x h over the
 * depth buffer: its top-left corner when the texture is smaller, as the
 * colour-format copy above. A depth buffer grows to the largest size any
 * surface at its address asked for, and inFAMOUS 2's sun-shadow zeta at
 * 0x0F2F0000 (1024x1024 cascades) lives in a 1280-wide buffer; sampled whole,
 * every shadow lookup landed 1.25x too far along x: the shadows of the
 * casters near the camera (Cole's own) fell outside the frame or onto the
 * wrong spot, each cascade mis-scaled differently (shadows doubled where two
 * cascades meet), and shadows of things never near the receiver showed up on
 * it. PS3RECOMP_ENG_ZTEX_CROP=0 (live) samples the whole buffer, as before. */
static int s_ztex_crop = -1;   /* PS3RECOMP_ENG_ZTEX_CROP (live); -1 not read yet */
static void eng_ztex_crop_set(int id, int v) { (void)id; __atomic_store_n(&s_ztex_crop, v != 0, __ATOMIC_RELAXED); }
static u32 eng_zdepth_snapshot_sized(u32 slot, u32 w, u32 h)
{
    if (__builtin_expect(__atomic_load_n(&s_ztex_crop, __ATOMIC_RELAXED) < 0, 0))
        ps3_toggle_watch(PS3T_ENG_ZTEX_CROP, eng_ztex_crop_set);
    eng_zdepth* z = &g.zdepths[slot];
    if (z->kq > 4u) { w = eng_fxres_px(w, z->kq); h = eng_fxres_px(h, z->kq); }   /* PS3RECOMP_FX_RES */
    if (!__atomic_load_n(&s_ztex_crop, __ATOMIC_RELAXED) || !w || !h || (w >= z->w && h >= z->h))
        return eng_zdepth_snapshot(slot);
    if (w > z->w) w = z->w;
    if (h > z->h) h = z->h;
    if (!z->handle || !z->had_write || !g.be->depth_snapshot) return 0;
    if (z->crop_z_valid && z->crop_z && z->crop_z_w == w && z->crop_z_h == h) return z->crop_z;
    eng_resolve_note(z, 0);
    const u32 tex = g.be->depth_snapshot(g.be->user, z->handle, w, h);
    if (!tex) return 0;
    if (z->crop_z && z->crop_z != tex && g.be->texture_release)
        g.be->texture_release(g.be->user, z->crop_z);   /* as eng_zdepth_snapshot */
    z->crop_z = tex; z->crop_z_w = w; z->crop_z_h = h; z->crop_z_valid = 1;
    return tex;
}

/* ---- textures ------------------------------------------------------------ */

static rsx_be_format eng_texfmt(rsx_texfmt f)
{
    switch (f) {
    case RSX_TEXFMT_R8:              return RSX_BE_FMT_R8;
    case RSX_TEXFMT_R8G8:            return RSX_BE_FMT_R8G8;
    case RSX_TEXFMT_R8G8B8A8:        return RSX_BE_FMT_R8G8B8A8;
    case RSX_TEXFMT_BC1:             return RSX_BE_FMT_BC1;
    case RSX_TEXFMT_BC2:             return RSX_BE_FMT_BC2;
    case RSX_TEXFMT_BC3:             return RSX_BE_FMT_BC3;
    case RSX_TEXFMT_R16:             return RSX_BE_FMT_R16;
    case RSX_TEXFMT_R16G16:          return RSX_BE_FMT_R16G16;
    case RSX_TEXFMT_R16G16F:         return RSX_BE_FMT_R16G16F;
    case RSX_TEXFMT_R16G16B16A16F:   return RSX_BE_FMT_R16G16B16A16F;
    case RSX_TEXFMT_R32F:            return RSX_BE_FMT_R32F;
    case RSX_TEXFMT_R32G32B32A32F:   return RSX_BE_FMT_R32G32B32A32F;
    default:                         return RSX_BE_FMT_R8;
    }
}

/* How many guest bytes a texture occupies: the whole mip chain, times six for
 * a cube map. That is what the content hash has to cover, or a title
 * animating one face or one lower level keeps its stale upload. */
static u32 eng_texture_span(u32 fmt, u32 w, u32 h, u32 levels, u32 pitch, int cube)
{
    if (cube) return rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) * 6u;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    return lv[n - 1].offset + lv[n - 1].tl.face_bytes;
}

/* A 3D texture: each level is `depth` slices (halving with the level), one
 * face_bytes each -- consecutive for a linear image, one Morton block for a
 * swizzled one. */
static u32 eng_texture_span_3d(u32 fmt, u32 w, u32 h, u32 depth, u32 levels, u32 pitch)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    u32 total = 0, d = depth ? depth : 1u;
    for (u32 m = 0; m < n; m++) { total += lv[m].tl.face_bytes * d; if (d > 1) d >>= 1; }
    return total;
}

/* Slice z of a swizzled 3D level, de-interleaved into row-major rows of
 * w * bpp bytes, so the 2D decode can convert it as a linear image. */
static void eng_deswizzle_3d_slice(u8* dst, const u8* src, u32 w, u32 h, u32 d, u32 z, u32 bpp)
{
    u32 lw = 0, lh = 0, ld = 0;
    while ((1u << lw) < w) lw++;
    while ((1u << lh) < h) lh++;
    while ((1u << ld) < d) ld++;
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            memcpy(dst + ((size_t)y * w + x) * bpp,
                   src + (size_t)rsx_swizzle_offset_3d(x, y, z, lw, lh, ld) * bpp, bpp);
}

/* Texture-pack filenames retain the historical hash, including its mixing. */
static u64 eng_texture_pack_hash(u32 location, u32 offset, u32 span,
                                    int* readable)
{
    const u8* src = span ? eng_guest_ptr(NULL, location, offset, span) : NULL;
    if (!src) { *readable = 0; return 0; }
    u64 h[8];
    for (int k = 0; k < 8; k++)
        h[k] = 1469598103934665603ull ^ (0x9E3779B97F4A7C15ull * (u64)(k + 1));
    u64 i = 0;
    for (; i + 64 <= span; i += 64) {
        u64 w[8];
        memcpy(w, src + i, sizeof w);
        for (int k = 0; k < 8; k++) h[k] = (h[k] ^ w[k]) * 1099511628211ull;
    }
    u64 hash = 0;
    for (int k = 0; k < 8; k++) hash ^= h[k] * (u64)(2 * k + 1);
    for (; i < span; i++) { hash ^= src[i]; hash *= 1099511628211ull; }
    *readable = 1;
    return hash;
}

/* These mutation hashes are compared only within this runtime. */
static u64 eng_texture_content_hash(u32 location, u32 offset, u32 span,
                                    int* readable)
{
    const u8* src = span ? eng_guest_ptr(NULL, location, offset, span) : NULL;
    if (!src) { *readable = 0; return 0; }
    *readable = 1;
    if (g.hash_pair_enabled && span > XXH3_MIDSIZE_MAX)
        return rsx_hash_pair_long(src, span, XXH3_kSecret);
    return XXH3_64bits(src, span);
}

/* A cheap per-frame change check: 64 bytes out of every 2 KB plus the last
 * 64. A rewrite of the whole texture (a video frame, a UI redraw, a streamed
 * replacement) changes it at once; a small partial write is caught by the
 * full hash, which each texture still gets every eighth frame. */
static u64 eng_texture_sparse_hash(u32 location, u32 offset, u32 span, int* readable)
{
    const u8* src = span ? eng_guest_ptr(NULL, location, offset, span) : NULL;
    if (!src) { *readable = 0; return 0; }
    *readable = 1;
    enum { SAMPLE_BYTES = 64, SAMPLE_STRIDE = 2048 };
    if (span <= SAMPLE_BYTES) return XXH3_64bits(src, span);
    u64 h = XXH3_64bits(src, SAMPLE_BYTES);
    for (u64 i = SAMPLE_STRIDE; i + SAMPLE_BYTES <= span; i += SAMPLE_STRIDE) {
#ifdef __SWITCH__
        /* The tower profile concentrates at the first load of each strided sample.
         * Request a later line while the preceding chained hashes are running. */
        const u64 ahead = i + 8u * SAMPLE_STRIDE;
        if (ahead + SAMPLE_BYTES <= span)
            __builtin_prefetch(src + ahead, 0, 3);
#endif
        h = XXH3_64bits_withSeed(src + i, SAMPLE_BYTES, h);
    }
    const u32 tail = span - SAMPLE_BYTES;
    if (tail % SAMPLE_STRIDE)
        h = XXH3_64bits_withSeed(src + tail, SAMPLE_BYTES, h);
    return h;
}

/* (texstamps) The sentinel of a texture the write stamps call clean: 64 bytes out of every 64 KB plus the first and
 * the last 64 -- 1/32 of the sparse hash's reads. It answers "did something rewrite the whole texture that the
 * stamps never saw"; a smaller unseen write waits for the full-hash audit. */
#define ENG_TEX_SENTINEL_BYTES  64u
#define ENG_TEX_SENTINEL_STRIDE 65536u
#define ENG_TEX_SENTINEL_READ(span) (ENG_TEX_SENTINEL_BYTES * (2u + (span) / ENG_TEX_SENTINEL_STRIDE))
static u64 eng_texture_coarse_hash(const u8* src, u32 span)
{
    if (span <= ENG_TEX_SENTINEL_BYTES) return XXH3_64bits(src, span);
    u64 h = XXH3_64bits(src, ENG_TEX_SENTINEL_BYTES);
    for (u64 i = ENG_TEX_SENTINEL_STRIDE; i + ENG_TEX_SENTINEL_BYTES <= span; i += ENG_TEX_SENTINEL_STRIDE)
        h = XXH3_64bits_withSeed(src + i, ENG_TEX_SENTINEL_BYTES, h);
    return XXH3_64bits_withSeed(src + span - ENG_TEX_SENTINEL_BYTES, ENG_TEX_SENTINEL_BYTES, h);
}

static int eng_staging_reserve(u32 bytes)
{
    if (g.tex_staging_cap >= bytes) return 1;
    u8* n = (u8*)realloc(g.tex_staging, bytes);
    if (!n) return 0;
    g.tex_staging = n;
    g.tex_staging_cap = bytes;
    return 1;
}

/* PS3RECOMP_ENG_TEXDUMP=<dir>: the decoded first level of every 2D texture
 * the engine uploads (re-uploads too), as it goes to the backend -- RGBA8,
 * R8, block-compressed blocks, ... -- in <dir>/tNNNNN.bin, one line per file
 * in <dir>/index.txt (guest offset, format byte, size, decoded format, row
 * bytes, and the texture-pack key of a colour texture). For finding a
 * texture by its picture offline (the font atlas with the button glyphs).
 * Stops at 3000 files or 1.5 GB. */
static int eng_texdump_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_TEXDUMP"); on = e && *e; }
    return on;
}
static void eng_texdump(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                        const rsx_tex_layout* tl, u64 key)
{
    static int init; static char dir[400]; static u32 n; static u64 bytes;
    if (!init) { init = 1; const char* e = getenv("PS3RECOMP_ENG_TEXDUMP");
                 if (e && *e) { snprintf(dir, sizeof dir, "%s", e); mkdir(dir, 0755); } }
    if (!dir[0] || n >= 3000u) return;
    const u64 sz = (u64)tl->dst_row_bytes * tl->rows;
    if (bytes + sz > 1536ull << 20) return;
    char path[512]; snprintf(path, sizeof path, "%s/t%05u.bin", dir, n);
    FILE* fo = fopen(path, "wb");
    if (!fo) return;
    fwrite(g.tex_staging, 1, (size_t)sz, fo); fclose(fo);
    snprintf(path, sizeof path, "%s/index.txt", dir);
    FILE* ix = fopen(path, "a");
    if (ix) { fprintf(ix, "t%05u loc %u off 0x%08X fmt 0x%02X %ux%u dfmt %d row %u rows %u compressed %d frame %u",
                      n, location, offset, fmt, w, h, (int)tl->fmt, tl->dst_row_bytes, tl->rows,
                      tl->compressed, g.frames);
              if (key) fprintf(ix, " key %016llx", (unsigned long long)key);
              fputc('\n', ix); fclose(ix); }
    n++; bytes += sz;
}

/* ---- texture packs (PS3_MODS) ---------------------------------------------
 * A pack is a folder of PNGs, each named by the key of the texture it
 * replaces: 16 hex digits, then optionally anything that is not a hex digit
 * (`3f09a1c2b4d5e6f7.png`, `3f09a1c2b4d5e6f7_logo.png`), anywhere below the
 * folder.
 *
 *   PS3_MODS=<pack>,<pack>,..  the packs in use, first wins when two replace
 *                              the same texture; each a folder name inside
 *                              PS3_MODS_DIR, or an absolute path. Unset or
 *                              empty: no packs (nothing below runs).
 *   PS3_MODS_DIR=<dir>         where packs live (run.sh: <data>/mods).
 *   PS3_MODS_DUMP=<dir>        writes every colour texture the game uploads,
 *                              once each, as <dir>/<key>.png, the name a pack
 *                              uses, and a line in <dir>/textures.txt (key,
 *                              size, format, guest address). Dump, edit,
 *                              drop the file into a pack.
 *
 * The key is the texture's content, not where it sits: the engine's content
 * hash (eng_texture_pack_hash, over every level of the texture as the
 * guest stored it) mixed with its SET_TEXTURE_FORMAT base and size, so a
 * texture streamed to another address keeps its key, and a texture the game
 * rewrites gets a new one. Changing that hash renames every pack file.
 *
 * Colour textures only: those decoded to RGBA8 (A8R8G8B8, D8R8G8B8, the
 * packed 16-bit formats) or block-compressed (DXT1/3/5). A replacement is
 * uploaded as RGBA8 at its own size (larger is fine: a higher-resolution
 * pack), with a box-filtered mip chain when the original has mips, and keeps
 * the original's sampler state and channel crossbar: the PNG holds the
 * channels as the texture stores them, so one the game reads through a
 * remap looks remapped in the dump too, and the replacement is read the same
 * way. A texture the game samples with unnormalised coordinates (format bit
 * 0x40) must keep its size. Cube maps and volumes are not replaced. */
typedef struct {
    u64 key; u32 path; u16 pack; u8 logged, bad;
    /* (perf) the image decoded once (eng_mod_take): st 0 not yet, 1 being
     * decoded (the preload thread or the RSX thread), 2 px/pw/ph hold it,
     * 3 it cannot be read */
    u8* px; u32 pw, ph; int st;
} eng_mod_entry;
static void eng_mods_preload_start(void);
static void eng_mods_preload_stop(void);
static struct {
    int init, on;
    eng_mod_entry* e; u32 n, cap;
    u32* idx; u32 idx_size;              /* open addressing, entry index + 1 */
    char* pool; u32 pool_used, pool_cap; /* file paths */
    char pack[16][160]; u32 npacks;
    char dump_dir[512];
    u64* dumped; u32 dumped_n, dumped_size;
    u32 applied;
} s_mods;

static u64 eng_texmod_key(u64 content, u32 fmt, u32 w, u32 h)
{
    u64 k = content ^ (((((u64)(fmt & 0x9Fu)) << 48) | ((u64)w << 24) | (u64)h) * 0x9E3779B97F4A7C15ull);
    k ^= k >> 33; k *= 0xFF51AFD7ED558CCDull; k ^= k >> 33; k *= 0xC4CEB9FE1A85EC53ull; k ^= k >> 33;
    return k ? k : 1u;
}

static int eng_hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
         : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* The key a pack file's name gives, or 0. */
static u64 eng_mod_name_key(const char* name)
{
    u64 k = 0;
    for (int i = 0; i < 16; i++) {
        const int v = eng_hexval((unsigned char)name[i]);
        if (v < 0) return 0;
        k = (k << 4) | (u64)v;
    }
    if (eng_hexval((unsigned char)name[16]) >= 0) return 0;
    const size_t n = strlen(name);
    if (n < 20 || name[n - 4] != '.') return 0;
    const int png = (name[n - 3] | 32) == 'p' && (name[n - 2] | 32) == 'n' && (name[n - 1] | 32) == 'g';
    const int dds = (name[n - 3] | 32) == 'd' && (name[n - 2] | 32) == 'd' && (name[n - 1] | 32) == 's';
    if (!png && !dds) return 0;
    return k ? k : 1u;
}

static const eng_mod_entry* eng_mod_find(u64 key)
{
    if (!s_mods.idx_size) return NULL;
    for (u32 p = (u32)(key ^ (key >> 32)) & (s_mods.idx_size - 1u); s_mods.idx[p];
         p = (p + 1) & (s_mods.idx_size - 1u))
        if (s_mods.e[s_mods.idx[p] - 1].key == key) return &s_mods.e[s_mods.idx[p] - 1];
    return NULL;
}

static void eng_mod_index_rebuild(void)
{
    u32 size = 64;
    while (size < s_mods.n * 2u + 2u) size <<= 1;
    u32* idx = (u32*)calloc(size, sizeof *idx);
    if (!idx) return;
    free(s_mods.idx);
    s_mods.idx = idx; s_mods.idx_size = size;
    for (u32 i = 0; i < s_mods.n; i++) {
        u32 p = (u32)(s_mods.e[i].key ^ (s_mods.e[i].key >> 32)) & (size - 1u);
        while (idx[p]) p = (p + 1) & (size - 1u);
        idx[p] = i + 1;
    }
}

/* One file of pack `pack`: kept unless an earlier pack (or an earlier file of
 * this one) already replaces that texture. */
static int eng_mod_add(u64 key, const char* path, u32 pack)
{
    if (eng_mod_find(key)) return 0;
    const u32 len = (u32)strlen(path) + 1u;
    if (s_mods.pool_used + len > s_mods.pool_cap) {
        u32 cap = s_mods.pool_cap ? s_mods.pool_cap * 2u : 65536u;
        while (cap < s_mods.pool_used + len) cap *= 2u;
        char* np = (char*)realloc(s_mods.pool, cap);
        if (!np) return 0;
        s_mods.pool = np; s_mods.pool_cap = cap;
    }
    if (s_mods.n == s_mods.cap) {
        const u32 cap = s_mods.cap ? s_mods.cap * 2u : 256u;
        eng_mod_entry* ne = (eng_mod_entry*)realloc(s_mods.e, cap * sizeof *ne);
        if (!ne) return 0;
        s_mods.e = ne; s_mods.cap = cap;
    }
    memcpy(s_mods.pool + s_mods.pool_used, path, len);
    eng_mod_entry* m = &s_mods.e[s_mods.n++];
    memset(m, 0, sizeof *m);
    m->key = key; m->path = s_mods.pool_used; m->pack = (u16)pack;
    s_mods.pool_used += len;
    if (s_mods.n * 2u + 2u > s_mods.idx_size) eng_mod_index_rebuild();
    else {
        u32 p = (u32)(key ^ (key >> 32)) & (s_mods.idx_size - 1u);
        while (s_mods.idx[p]) p = (p + 1) & (s_mods.idx_size - 1u);
        s_mods.idx[p] = s_mods.n;
    }
    return 1;
}

static void eng_mod_scan(const char* dir, u32 pack, int depth, u32* files, u32* shadowed)
{
#if !defined(_WIN32)
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 6) eng_mod_scan(path, pack, depth + 1, files, shadowed);
            continue;
        }
        const u64 key = eng_mod_name_key(de->d_name);
        if (!key) continue;
        if (eng_mod_add(key, path, pack)) (*files)++; else (*shadowed)++;
    }
    closedir(d);
#else
    /* The CRT's find API (io.h, already in the force-included win32 shim). */
    char pat[1040];
    snprintf(pat, sizeof pat, "%s\\*", dir);
    struct __finddata64_t fd;
    const intptr_t h = _findfirst64(pat, &fd);
    if (h == -1) return;
    do {
        if (fd.name[0] == '.') continue;
        char path[1024];
        snprintf(path, sizeof path, "%s\\%s", dir, fd.name);
        if (fd.attrib & _A_SUBDIR) {
            if (depth < 6) eng_mod_scan(path, pack, depth + 1, files, shadowed);
            continue;
        }
        const u64 key = eng_mod_name_key(fd.name);
        if (!key) continue;
        if (eng_mod_add(key, path, pack)) (*files)++; else (*shadowed)++;
    } while (_findnext64(h, &fd) == 0);
    _findclose(h);
#endif
}

static void eng_mkdirs(const char* dir)
{
    char b[512];
    snprintf(b, sizeof b, "%s", dir);
    for (char* q = b + 1; *q; q++)
        if ((*q == '/' || *q == '\\') && q[-1] != ':') { const char c = *q; *q = 0; mkdir(b, 0755); *q = c; }
    mkdir(b, 0755);
}

static int eng_path_absolute(const char* p)
{
    return p[0] == '/' || p[0] == '\\' || (p[0] && p[1] == ':');
}

/* PS3_MODS_DIR, or when it is unset the "texpacks" folder beside the
 * executable, else two folders up from it (a build folder under work\port\
 * finds work\texpacks). "" when there is none. */
static const char* eng_mods_dir(void)
{
    static char dir[600];
    const char* e = getenv("PS3_MODS_DIR");
    if (e && *e) { snprintf(dir, sizeof dir, "%s", e); return dir; }
    dir[0] = 0;
#if defined(_WIN32)
    char exe[520] = "";
    { char* p = NULL; if (_get_pgmptr(&p) == 0 && p) snprintf(exe, sizeof exe, "%s", p); }
    char* slash = strrchr(exe, '\\');
    if (!slash) return dir;
    *slash = 0;
    const char* const up[] = { "%s\\texpacks", "%s\\..\\..\\texpacks" };
    for (int i = 0; i < 2; i++) {
        char p[600]; snprintf(p, sizeof p, up[i], exe);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (!_fullpath(dir, p, sizeof dir)) snprintf(dir, sizeof dir, "%s", p);   /* without the ..\.. */
            break;
        }
    }
#endif
    return dir;
}

/* Read the knobs and index the packs, once (on the first upload, and again
 * when the PC menu changes PS3_MODS / PS3_MODS_DUMP: eng_mods_reload). */
static void eng_mods_init(void)
{
    if (s_mods.init) return;
    s_mods.init = 1;
    const char* dir = eng_mods_dir();
    const char* dump = getenv("PS3_MODS_DUMP");
    if (dump && *dump && strcmp(dump, "0")) {
        char dd[512];
        /* "1": the packs folder's _dump */
        if (!strcmp(dump, "1")) snprintf(dd, sizeof dd, "%s%s_dump", dir, *dir ? "/" : "");
        else snprintf(dd, sizeof dd, "%s", dump);
        if (!g.be->image_save) fprintf(stderr, "[mods] PS3_MODS_DUMP: this backend cannot write images; no dump\n");
        else { snprintf(s_mods.dump_dir, sizeof s_mods.dump_dir, "%s", dd); eng_mkdirs(dd);
               fprintf(stderr, "[mods] dumping colour textures to %s (<key>.png, textures.txt, fx_textures.txt)\n", dd); }
    }
    const char* list = getenv("PS3_MODS");
    if (!list || !*list) return;
    if (!g.be->image_load) { fprintf(stderr, "[mods] PS3_MODS: this backend cannot read images; no texture packs\n"); return; }
    const char* q = list;
    while (*q && s_mods.npacks < 16) {
        while (*q == ',' || *q == ' ') q++;
        const char* e = q;
        while (*e && *e != ',') e++;
        const char* t = e;
        while (t > q && t[-1] == ' ') t--;
        if (t > q) {
            char name[160];
            snprintf(name, sizeof name, "%.*s", (int)(t - q), q);
            char path[800];
            if (eng_path_absolute(name)) snprintf(path, sizeof path, "%s", name);
            else if (dir && *dir) snprintf(path, sizeof path, "%s/%s", dir, name);
            else { fprintf(stderr, "[mods] pack \"%s\": PS3_MODS_DIR is not set; skipped\n", name); q = e; continue; }
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
                fprintf(stderr, "[mods] pack \"%s\": no folder %s; skipped\n", name, path);
            } else {
                const u32 id = s_mods.npacks++;
                snprintf(s_mods.pack[id], sizeof s_mods.pack[id], "%s", name);
                u32 files = 0, shadowed = 0;
                eng_mod_scan(path, id, 0, &files, &shadowed);
                fprintf(stderr, "[mods] pack %u \"%s\": %u texture(s)%s", id + 1, name, files,
                        shadowed ? "" : "\n");
                if (shadowed) fprintf(stderr, ", %u left to an earlier pack\n", shadowed);
            }
        }
        q = e;
    }
    s_mods.on = s_mods.n > 0;
    if (s_mods.on) eng_mods_preload_start();
}

static int eng_mods_wanted(void)
{
    if (__builtin_expect(!s_mods.init, 0)) eng_mods_init();
    return s_mods.on || s_mods.dump_dir[0] || eng_texdump_on();
}

/* ---- texture packs switched while the game runs (the PC menu) -------------
 * PS3_MODS and PS3_MODS_DUMP have appliers (eng_texpack_register): they only
 * set s_mods_dirty; the RSX thread re-reads both at the next present
 * (eng_mods_poll) and makes the texture cache take the change at each
 * texture's next use: a cached texture the new packs replace (its pack key
 * is eng_texmod_key of its legacy content hash, computed on this reload),
 * every replaced one when packs go away,
 * every colour texture when a dump starts (so what is in view is written).
 * Such an entry is marked changed (hashes flipped, write-tracking dropped):
 * its next bind re-hashes it in full and uploads it again, through the
 * packs. Without the menu touching them nothing here runs. */
static volatile int s_mods_dirty;
static int eng_texpack_apply(const char* v) { (void)v; __atomic_store_n(&s_mods_dirty, 1, __ATOMIC_RELAXED); return 1; }
static void eng_texpack_register(void)
{
    ps3_setting_register("PS3_MODS", eng_texpack_apply);
    ps3_setting_register("PS3_MODS_DUMP", eng_texpack_apply);
}
static void eng_tex_mark_changed(eng_texture* e)
{
    e->content_hash ^= 0x5A5A5A5A5A5A5A5Aull;
    e->sparse_hash ^= 0xA5A5A5A5A5A5A5A5ull;
    e->wt_ok = 0;
    e->last_hash_frame = g.frames - 1u;
    e->last_full_frame = g.frames - 8u;
}
static void eng_mods_reload(void)
{
    const int was_on = s_mods.on, was_dump = s_mods.dump_dir[0] != 0;
    eng_mods_preload_stop();                 /* the entries and their images go away below */
    s_mods.init = s_mods.on = 0;
    s_mods.n = s_mods.npacks = s_mods.pool_used = 0;
    if (s_mods.idx) memset(s_mods.idx, 0, s_mods.idx_size * sizeof *s_mods.idx);
    s_mods.dump_dir[0] = 0;
    eng_mods_init();
    u32 marked = 0;
    for (u32 i = 0; i < g.n_textures; i++) {
        eng_texture* e = &g.textures[i];
        if (!e->handle || e->cubemap || e->depth > 1) continue;
        int mark = e->modded;                                   /* back to the original, or a new file */
        if (s_mods.on || s_mods.dump_dir[0]) {
            int readable = 0;
            const u64 lookup_hash = eng_texture_pack_hash(e->location, e->offset, e->span, &readable);
            if (!mark && readable && s_mods.on &&
                eng_mod_find(eng_texmod_key(lookup_hash, e->format, e->width, e->height)))
                mark = 1;
        }
        if (!mark && s_mods.dump_dir[0] && !was_dump) mark = 1;  /* a dump started: write what is in view */
        if (mark) { eng_tex_mark_changed(e); marked++; }
    }
    fprintf(stderr, "[mods] packs %s -> %s (%u texture(s) from %u pack(s)), dump %s; %u cached texture(s) re-upload at next use\n",
            was_on ? "on" : "off", s_mods.on ? "on" : "off", s_mods.n, s_mods.npacks,
            s_mods.dump_dir[0] ? "on" : "off", marked);
}
/* For the PC menu's Effects page (vk_overlay.cpp). Reads only: a value a
 * frame old is fine there. */
const char* rsx_texpack_dir(void) { return eng_mods_dir(); }
void rsx_texpack_status(unsigned* packs, unsigned* files, unsigned* applied, int* dumping)
{
    if (packs) *packs = s_mods.on ? s_mods.npacks : 0u;
    if (files) *files = s_mods.on ? s_mods.n : 0u;
    if (applied) *applied = s_mods.applied;
    if (dumping) *dumping = s_mods.dump_dir[0] != 0;
}
/* Scripted A/B in one run (tests only: nothing without PS3_TOGGLE_FILE). The
 * toggle file may name, with numbers as it takes them:
 *   PS3RECOMP_FX_RES_Q=<quarter steps>   effects resolution (4 = the game's, 10 = 2.5x)
 *   PS3_MODS_ON=0|1                      the packs PS3_MODS named at start, off / on
 *   PS3_MODS_DUMP_ON=0|1                 the dump (into PS3_MODS_DUMP_TO, else the packs folder's _dump)
 *   PS3RECOMP_FX_GLOW_MODE=0|1|2         (fx12) PS3RECOMP_FX_GLOW
 * each applied as the PC menu would, at the next present after it changes. */
static void eng_fx_toggle_poll(void)
{
    static int file = -1;
    static int last_q = -1, last_m = -1, last_d = -1, last_g = -1;
    static char mods0[256];
    if (__builtin_expect(file == 0, 1)) return;
    if (file < 0) {
        file = getenv("PS3_TOGGLE_FILE") ? 1 : 0;
        const char* m = getenv("PS3_MODS");
        snprintf(mods0, sizeof mods0, "%s", m ? m : "");
        if (!file) return;
    }
    const int q = ps3_toggle_get("PS3RECOMP_FX_RES_Q", -1);
    if (q != last_q && q >= 4) { char b[16]; snprintf(b, sizeof b, "%.2f", q / 4.0); eng_fxres_apply(b); }
    last_q = q;
    const int m = ps3_toggle_get("PS3_MODS_ON", -1);
    if (m != last_m && m >= 0) { ps3_setting_setenv("PS3_MODS", m ? mods0 : ""); __atomic_store_n(&s_mods_dirty, 1, __ATOMIC_RELAXED); }
    last_m = m;
    const int d = ps3_toggle_get("PS3_MODS_DUMP_ON", -1);
    if (d != last_d && d >= 0) {
        const char* to = getenv("PS3_MODS_DUMP_TO");
        ps3_setting_setenv("PS3_MODS_DUMP", d ? (to && *to ? to : "1") : "0");
        __atomic_store_n(&s_mods_dirty, 1, __ATOMIC_RELAXED);
    }
    last_d = d;
    const int gm = ps3_toggle_get("PS3RECOMP_FX_GLOW_MODE", -1);   /* (fx12) */
    if (gm != last_g && gm >= 0 && gm <= 2) eng_glow_apply(gm == 0 ? "0" : gm == 2 ? "2" : "1");
    last_g = gm;
}

static void eng_mods_poll(void)
{
    eng_fx_toggle_poll();
    if (__builtin_expect(!__atomic_load_n(&s_mods_dirty, __ATOMIC_RELAXED), 1)) return;
    __atomic_store_n(&s_mods_dirty, 0, __ATOMIC_RELAXED);
    eng_mods_reload();
}

/* PS3_MODS_DUMP: <dir>/fx_textures.txt names, once each, the textures the
 * draws into the effects targets (PS3RECOMP_FX_RES_TARGETS: the particles)
 * sample -- the fire, smoke, sparks and debris sheets -- so a pack for them
 * starts from the right files. */
static void eng_mods_fx_note(u64 content_hash, u32 fmt, u32 w, u32 h)
{
    static u64 seen[1024]; static u32 ns;
    const u64 key = eng_texmod_key(content_hash, fmt, w, h);
    for (u32 i = 0; i < ns; i++) if (seen[i] == key) return;
    if (ns < 1024) seen[ns++] = key;
    char path[600];
    snprintf(path, sizeof path, "%s/fx_textures.txt", s_mods.dump_dir);
    FILE* f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%016llx %ux%u fmt 0x%02X frame %u\n", (unsigned long long)key, w, h, fmt, g.frames);
    fclose(f);
}

/* Halve an RGBA8 image (box filter; an odd edge repeats its last texel). */
static void eng_rgba_half(const u8* src, u32 w, u32 h, u8* dst, u32 nw, u32 nh)
{
    for (u32 y = 0; y < nh; y++)
        for (u32 x = 0; x < nw; x++) {
            const u32 x0 = x * 2 < w ? x * 2 : w - 1, x1 = x * 2 + 1 < w ? x * 2 + 1 : x0;
            const u32 y0 = y * 2 < h ? y * 2 : h - 1, y1 = y * 2 + 1 < h ? y * 2 + 1 : y0;
            const u8* a = src + ((size_t)y0 * w + x0) * 4; const u8* b = src + ((size_t)y0 * w + x1) * 4;
            const u8* c = src + ((size_t)y1 * w + x0) * 4; const u8* d = src + ((size_t)y1 * w + x1) * 4;
            u8* o = dst + ((size_t)y * nw + x) * 4;
            for (int k = 0; k < 4; k++) o[k] = (u8)((a[k] + b[k] + c[k] + d[k] + 2) >> 2);
        }
}

static void eng_bc_decode(const u8* blocks, u32 row_bytes, u32 w, u32 h, rsx_texfmt f, u8* rgba);

/* A pack file in DDS: level 0 of an uncompressed 32-bit image (any channel
 * masks) or of DXT1/DXT3/DXT5 (legacy FourCC or the DX10 header's BC1-3 /
 * R8G8B8A8 / B8G8R8A8), as tightly packed straight R,G,B,A rows (what the
 * backend's image_load gives for a PNG). 1 = done; the caller frees *out. */
static int eng_dds_load(const char* path, u8** out, u32* ow, u32* oh)
{
    *out = NULL; *ow = *oh = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    u8 hd[148];
    const size_t got = fread(hd, 1, sizeof hd, f);
    #define RD32(o) ((u32)hd[o] | ((u32)hd[(o) + 1] << 8) | ((u32)hd[(o) + 2] << 16) | ((u32)hd[(o) + 3] << 24))
    if (got < 128 || memcmp(hd, "DDS ", 4) || RD32(4) != 124u) { fclose(f); return 0; }
    const u32 h = RD32(12), w = RD32(16), pf_flags = RD32(80), fourcc = RD32(84), bits = RD32(88);
    const u32 mask[4] = { RD32(92), RD32(96), RD32(100), RD32(104) };
    long data = 128;
    int bc = 0;                                       /* 1..3 = BC1..3 */
    int rgba32 = 0, bgra32 = 0;
    if (pf_flags & 4u) {                              /* DDPF_FOURCC */
        if (fourcc == 0x31545844u) bc = 1;            /* "DXT1" */
        else if (fourcc == 0x33545844u) bc = 2;       /* "DXT3" */
        else if (fourcc == 0x35545844u) bc = 3;       /* "DXT5" */
        else if (fourcc == 0x30315844u && got >= 148) {   /* "DX10" */
            const u32 dxgi = RD32(128);
            data = 148;
            if (dxgi == 71u || dxgi == 72u) bc = 1;
            else if (dxgi == 74u || dxgi == 75u) bc = 2;
            else if (dxgi == 77u || dxgi == 78u) bc = 3;
            else if (dxgi == 28u || dxgi == 29u) rgba32 = 1;
            else if (dxgi == 87u || dxgi == 91u) bgra32 = 1;
        }
    } else if ((pf_flags & 0x40u) && bits == 32u) {   /* DDPF_RGB, 32 bits: by the masks */
        rgba32 = 2;
    }
    #undef RD32
    if (!w || !h || w > 8192u || h > 8192u || (!bc && !rgba32 && !bgra32)) {
        fprintf(stderr, "[mods] %s: a DDS this loader does not read (uncompressed 32-bit or DXT1/3/5 only)\n", path);
        fclose(f); return 0;
    }
    const size_t bytes = bc ? (size_t)((w + 3) / 4) * ((h + 3) / 4) * (bc == 1 ? 8u : 16u) : (size_t)w * h * 4u;
    u8* src = (u8*)malloc(bytes);
    u8* px = (u8*)malloc((size_t)w * h * 4u);
    int ok = src && px && fseek(f, data, SEEK_SET) == 0 && fread(src, 1, bytes, f) == bytes;
    fclose(f);
    if (ok && bc) {
        eng_bc_decode(src, ((w + 3) / 4) * (bc == 1 ? 8u : 16u), w, h,
                      bc == 1 ? RSX_TEXFMT_BC1 : bc == 2 ? RSX_TEXFMT_BC2 : RSX_TEXFMT_BC3, px);
    } else if (ok) {
        int sh[4] = { 0, 8, 16, 24 };   /* byte position of R, G, B, A in a little-endian texel */
        if (bgra32) { sh[0] = 16; sh[2] = 0; }
        if (rgba32 == 2)
            for (int c = 0; c < 4; c++) {
                if (!mask[c]) { sh[c] = -1; continue; }
                int s = 0; while (!((mask[c] >> s) & 1u)) s++;
                sh[c] = s;
            }
        for (size_t i = 0; i < (size_t)w * h; i++) {
            const u32 v = (u32)src[i * 4] | ((u32)src[i * 4 + 1] << 8) | ((u32)src[i * 4 + 2] << 16) | ((u32)src[i * 4 + 3] << 24);
            for (int c = 0; c < 4; c++) px[i * 4 + c] = sh[c] < 0 ? 255u : (u8)(v >> sh[c]);
        }
    }
    free(src);
    if (!ok) { free(px); return 0; }
    *out = px; *ow = w; *oh = h;
    return 1;
}

/* ---- pack images decoded once, off the RSX thread (perf, 2026-11-09) --------
 * A replacement's PNG used to be decoded on the RSX thread every time its
 * texture was created: 15-65 ms each (one 65 ms frame on the first fire after
 * a load), and again after every eviction from the texture cache. Each entry
 * now keeps its decoded image (up to ENG_MOD_PX_BUDGET in all), and a
 * background thread decodes every pack file once when the packs are read, so
 * the RSX thread normally finds it ready. An entry the thread is decoding at
 * that moment is waited for; one it has not reached is decoded by the RSX
 * thread itself, as before. PS3_MODS_PRELOAD=0: no background thread (the
 * images are still kept once decoded). */
#define ENG_MOD_PX_BUDGET (512ll << 20)
static long long s_mods_px_bytes;
static int s_mods_pre_stop, s_mods_pre_running;

static int eng_mod_decode(const eng_mod_entry* m, u8** px, u32* pw, u32* ph)
{
    const char* path = s_mods.pool + m->path;
    const size_t plen = strlen(path);
    const int dds = plen > 4 && (path[plen - 1] | 32) == 's' && (path[plen - 2] | 32) == 'd';
    return (dds ? eng_dds_load(path, px, pw, ph) : g.be->image_load(g.be->user, path, px, pw, ph)) &&
           *px && *pw && *ph;
}
/* Keep a decoded image in its entry if the budget allows: 1 = kept (st 2). */
static int eng_mod_keep(eng_mod_entry* m, u8* px, u32 pw, u32 ph)
{
    const long long bytes = (long long)pw * ph * 4;
    if (__atomic_add_fetch(&s_mods_px_bytes, bytes, __ATOMIC_RELAXED) > ENG_MOD_PX_BUDGET) {
        __atomic_sub_fetch(&s_mods_px_bytes, bytes, __ATOMIC_RELAXED);
        return 0;
    }
    m->px = px; m->pw = pw; m->ph = ph;
    __atomic_store_n(&m->st, 2, __ATOMIC_RELEASE);
    return 1;
}
static void eng_mods_preload_run(void)
{
    u32 kept = 0;
    for (u32 i = 0; i < s_mods.n && !__atomic_load_n(&s_mods_pre_stop, __ATOMIC_ACQUIRE); i++) {
        eng_mod_entry* m = &s_mods.e[i];
        int zero = 0;
        if (!__atomic_compare_exchange_n(&m->st, &zero, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        u8* px = NULL; u32 pw = 0, ph = 0;
        if (!eng_mod_decode(m, &px, &pw, &ph)) { free(px); __atomic_store_n(&m->st, 3, __ATOMIC_RELEASE); continue; }
        if (eng_mod_keep(m, px, pw, ph)) { kept++; continue; }
        free(px);                                         /* over the budget: decoded when needed */
        __atomic_store_n(&m->st, 0, __ATOMIC_RELEASE);
    }
    fprintf(stderr, "[mods] %u pack image(s) decoded ahead (%.0f MB)\n", kept,
            (double)__atomic_load_n(&s_mods_px_bytes, __ATOMIC_RELAXED) / 1048576.0);
    __atomic_store_n(&s_mods_pre_running, 0, __ATOMIC_RELEASE);
}
#ifdef _WIN32
static void __cdecl eng_mods_preload_thread(void* arg) { (void)arg; eng_mods_preload_run(); }
#else
static void* eng_mods_preload_thread(void* arg) { (void)arg; eng_mods_preload_run(); return NULL; }
#endif
static void eng_mods_preload_start(void)
{
    const char* e = getenv("PS3_MODS_PRELOAD");
    if ((e && e[0] == '0') || __atomic_load_n(&s_mods_pre_running, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&s_mods_pre_stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_mods_pre_running, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    if (_beginthread(eng_mods_preload_thread, 0, NULL) == (uintptr_t)-1L)
        __atomic_store_n(&s_mods_pre_running, 0, __ATOMIC_RELEASE);
#else
    pthread_t t;
    if (pthread_create(&t, NULL, eng_mods_preload_thread, NULL) == 0) pthread_detach(t);
    else __atomic_store_n(&s_mods_pre_running, 0, __ATOMIC_RELEASE);
#endif
}
/* Before the entries change (eng_mods_reload): the thread stops after the
 * image it is on, and every kept image is freed. */
static void eng_mods_preload_stop(void)
{
    __atomic_store_n(&s_mods_pre_stop, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&s_mods_pre_running, __ATOMIC_ACQUIRE)) usleep(1000);
    for (u32 i = 0; i < s_mods.n; i++) {
        free(s_mods.e[i].px);
        s_mods.e[i].px = NULL; s_mods.e[i].st = 0;
    }
    __atomic_store_n(&s_mods_px_bytes, 0, __ATOMIC_RELAXED);
}
/* The entry's image for the RSX thread: *kept points at the entry's own copy
 * (do not free), or *own is a fresh decode the caller frees. 0 = unreadable. */
static int eng_mod_take(eng_mod_entry* m, const u8** kept, u8** own, u32* pw, u32* ph)
{
    *kept = NULL; *own = NULL;
    for (;;) {
        const int st = __atomic_load_n(&m->st, __ATOMIC_ACQUIRE);
        if (st == 2) { *kept = m->px; *pw = m->pw; *ph = m->ph; return 1; }
        if (st == 3) return 0;
        if (st == 1) {                                    /* the preload thread is on it */
            rsx_diag_wait("eng_mod_take: the texture-pack preload thread decodes this entry");
            usleep(200);
            rsx_diag_wait(NULL);
            continue;
        }
        int zero = 0;
        if (!__atomic_compare_exchange_n(&m->st, &zero, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        u8* px = NULL; u32 w = 0, h = 0;
        if (!eng_mod_decode(m, &px, &w, &h)) { free(px); __atomic_store_n(&m->st, 3, __ATOMIC_RELEASE); return 0; }
        if (eng_mod_keep(m, px, w, h)) continue;          /* st 2 now */
        __atomic_store_n(&m->st, 0, __ATOMIC_RELEASE);
        *own = px; *pw = w; *ph = h;
        return 1;
    }
}

/* The pack's replacement for `key` as a backend texture, or 0 (none, or it
 * cannot be used: then the original is uploaded as always). */
static u32 eng_texmod_apply(u64 key, u32 fmt, u32 w, u32 h, u32 nlv, u32 remap)
{
    eng_mod_entry* m = (eng_mod_entry*)eng_mod_find(key);
    if (!m || m->bad) return 0;
    const char* path = s_mods.pool + m->path;
    const u8* kept = NULL; u8* px = NULL; u32 pw = 0, ph = 0;
    if (!eng_mod_take(m, &kept, &px, &pw, &ph)) {
        fprintf(stderr, "[mods] %s: cannot read the image; the original is used\n", path);
        m->bad = 1; return 0;
    }
    const u8* src = kept ? kept : px;               /* px: ours to free; kept: the entry's */
    if (pw > 8192u || ph > 8192u) {
        fprintf(stderr, "[mods] %s is %ux%u: at most 8192x8192; the original is used\n", path, pw, ph);
        free(px); m->bad = 1; return 0;
    }
    if ((fmt & 0x40u) && (pw != w || ph != h)) {
        fprintf(stderr, "[mods] %s is %ux%u: the game reads this texture in texels, so it must stay %ux%u;"
                        " the original is used\n", path, pw, ph, w, h);
        free(px); m->bad = 1; return 0;
    }
    u32 mips = 1;
    if (nlv > 1) { u32 big = pw > ph ? pw : ph; while (big > 1) { big >>= 1; mips++; } }
    const u32 handle = g.be->texture_create(g.be->user, RSX_BE_FMT_R8G8B8A8, pw, ph, mips, 1, remap, fmt);
    if (!handle) { free(px); return 0; }
    g.be->texture_upload(g.be->user, handle, 0, 0, pw, ph, src, pw * 4u, ph);
    u32 cw = pw, chh = ph;
    for (u32 lvl = 1; lvl < mips; lvl++) {
        const u32 nw = cw > 1 ? cw / 2 : 1, nh = chh > 1 ? chh / 2 : 1;
        u8* half = (u8*)malloc((size_t)nw * nh * 4);
        if (!half) break;
        eng_rgba_half(src, cw, chh, half, nw, nh);
        free(px); px = half; src = half; cw = nw; chh = nh;
        g.be->texture_upload(g.be->user, handle, 0, lvl, cw, chh, src, cw * 4u, chh);
    }
    free(px);
    s_mods.applied++;
    if (!m->logged) {
        m->logged = 1;
        fprintf(stderr, "[mods] %016llx %ux%u fmt 0x%02X <- \"%s\" %s (%ux%u)\n", (unsigned long long)key,
                w, h, fmt, s_mods.pack[m->pack], path, pw, ph);
    }
    return handle;
}

/* DXT blocks (BC1/2/3, host byte order as rsx_texture_decode leaves them) to
 * RGBA8, for the dump. */
static void eng_bc_color(const u8* b, u8 out[16][4], int punch)
{
    u8 pal[4][4];
    const u32 c[2] = { (u32)b[0] | ((u32)b[1] << 8), (u32)b[2] | ((u32)b[3] << 8) };
    for (int k = 0; k < 2; k++) {
        pal[k][0] = (u8)(((c[k] >> 11) & 31u) * 255u / 31u);
        pal[k][1] = (u8)(((c[k] >> 5) & 63u) * 255u / 63u);
        pal[k][2] = (u8)((c[k] & 31u) * 255u / 31u);
        pal[k][3] = 255;
    }
    for (int ch = 0; ch < 3; ch++) {
        if (!punch || c[0] > c[1]) {
            pal[2][ch] = (u8)((2 * pal[0][ch] + pal[1][ch] + 1) / 3);
            pal[3][ch] = (u8)((pal[0][ch] + 2 * pal[1][ch] + 1) / 3);
        } else {
            pal[2][ch] = (u8)((pal[0][ch] + pal[1][ch] + 1) / 2);
            pal[3][ch] = 0;
        }
    }
    pal[2][3] = 255;
    pal[3][3] = (!punch || c[0] > c[1]) ? 255 : 0;
    const u32 idx = (u32)b[4] | ((u32)b[5] << 8) | ((u32)b[6] << 16) | ((u32)b[7] << 24);
    for (int i = 0; i < 16; i++) memcpy(out[i], pal[(idx >> (2 * i)) & 3u], 4);
}
static void eng_bc_decode(const u8* blocks, u32 row_bytes, u32 w, u32 h, rsx_texfmt f, u8* rgba)
{
    const u32 bb = f == RSX_TEXFMT_BC1 ? 8u : 16u;
    for (u32 by = 0; by * 4 < h; by++)
        for (u32 bx = 0; bx * 4 < w; bx++) {
            const u8* b = blocks + (size_t)by * row_bytes + (size_t)bx * bb;
            u8 t[16][4];
            eng_bc_color(f == RSX_TEXFMT_BC1 ? b : b + 8, t, f == RSX_TEXFMT_BC1);
            if (f == RSX_TEXFMT_BC2) {
                for (int i = 0; i < 16; i++) t[i][3] = (u8)(((b[i / 2] >> ((i & 1) * 4)) & 15u) * 17u);
            } else if (f == RSX_TEXFMT_BC3) {
                u8 a[8]; a[0] = b[0]; a[1] = b[1];
                if (a[0] > a[1]) for (int k = 1; k < 7; k++) a[k + 1] = (u8)(((7 - k) * a[0] + k * a[1] + 3) / 7);
                else { for (int k = 1; k < 5; k++) a[k + 1] = (u8)(((5 - k) * a[0] + k * a[1] + 2) / 5);
                       a[6] = 0; a[7] = 255; }
                u64 bits = 0;
                for (int k = 0; k < 6; k++) bits |= (u64)b[2 + k] << (8 * k);
                for (int i = 0; i < 16; i++) t[i][3] = a[(bits >> (3 * i)) & 7u];
            }
            for (u32 i = 0; i < 16; i++) {
                const u32 x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x < w && y < h) memcpy(rgba + ((size_t)y * w + x) * 4, t[i], 4);
            }
        }
}

/* PS3_MODS_DUMP: level 0 of the texture with this key, decoded (in
 * g.tex_staging, laid out as `tl` says), as <dir>/<key>.png -- once a key. */
static void eng_texmod_dump(u64 key, u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                            const rsx_tex_layout* tl)
{
    if (!s_mods.dump_dir[0] || !key) return;
    if (s_mods.dumped_n * 2u + 2u > s_mods.dumped_size) {
        if (s_mods.dumped_size >= (1u << 20)) return;          /* a million: enough */
        const u32 size = s_mods.dumped_size ? s_mods.dumped_size * 2u : 4096u;
        u64* nd = (u64*)calloc(size, sizeof *nd);
        if (!nd) return;
        for (u32 i = 0; i < s_mods.dumped_size; i++)
            if (s_mods.dumped[i]) {
                u32 p = (u32)(s_mods.dumped[i] ^ (s_mods.dumped[i] >> 32)) & (size - 1u);
                while (nd[p]) p = (p + 1) & (size - 1u);
                nd[p] = s_mods.dumped[i];
            }
        free(s_mods.dumped); s_mods.dumped = nd; s_mods.dumped_size = size;
    }
    u32 p = (u32)(key ^ (key >> 32)) & (s_mods.dumped_size - 1u);
    for (; s_mods.dumped[p]; p = (p + 1) & (s_mods.dumped_size - 1u))
        if (s_mods.dumped[p] == key) return;
    s_mods.dumped[p] = key;
    s_mods.dumped_n++;
    char path[640];
    snprintf(path, sizeof path, "%s/%016llx.png", s_mods.dump_dir, (unsigned long long)key);
    int ok = 0;
    if (tl->fmt == RSX_TEXFMT_R8G8B8A8) {
        ok = g.be->image_save(g.be->user, path, g.tex_staging, w, h, tl->dst_row_bytes);
    } else {
        u8* rgba = (u8*)calloc((size_t)w * h, 4);
        if (!rgba) return;
        eng_bc_decode(g.tex_staging, tl->dst_row_bytes, w, h, tl->fmt, rgba);
        ok = g.be->image_save(g.be->user, path, rgba, w, h, w * 4u);
        free(rgba);
    }
    if (!ok) return;
    static const char* const fname[] = { "R8", "R8G8", "RGBA8", "DXT1", "DXT3", "DXT5" };
    snprintf(path, sizeof path, "%s/textures.txt", s_mods.dump_dir);
    FILE* ix = fopen(path, "a");
    if (ix) {
        fprintf(ix, "%016llx %4ux%-4u %-5s fmt 0x%02X loc %u off 0x%08X frame %u\n", (unsigned long long)key,
                w, h, (unsigned)tl->fmt < 6u ? fname[tl->fmt] : "?", fmt, location, offset, g.frames);
        fclose(ix);
    }
}

/* One of the title's separate button pictures (rsx_button_icons.c), drawn for
 * the current glyph set: an RGBA8 texture of the picture's own size with a
 * full mip chain when the guest's has mips (as a texture pack's image is
 * made). 0 = keep the original (PlayStation, nothing bound, no memory). */
static u32 eng_button_image_upload(int img, u32 fmt, u32 nlv, u32 remap)
{
    u32 pw = 0, ph = 0;
    rsx_button_icons_image_size(img, &pw, &ph);
    if (!pw || !ph || !eng_staging_reserve(pw * ph * 4u)) return 0;
    if (!rsx_button_icons_image_draw(img, g.tex_staging)) return 0;
    u32 mips = 1;
    if (nlv > 1) { u32 big = pw > ph ? pw : ph; while (big > 1) { big >>= 1; mips++; } }
    const u32 handle = g.be->texture_create(g.be->user, RSX_BE_FMT_R8G8B8A8, pw, ph, mips, 1, remap, fmt);
    if (!handle) return 0;
    g.be->texture_upload(g.be->user, handle, 0, 0, pw, ph, g.tex_staging, pw * 4u, ph);
    u8* cur = NULL; const u8* src = g.tex_staging;
    u32 cw = pw, chh = ph;
    for (u32 lvl = 1; lvl < mips; lvl++) {
        const u32 nw = cw > 1 ? cw / 2 : 1, nh = chh > 1 ? chh / 2 : 1;
        u8* half = (u8*)malloc((size_t)nw * nh * 4);
        if (!half) break;
        eng_rgba_half(src, cw, chh, half, nw, nh);
        free(cur); cur = half; src = half; cw = nw; chh = nh;
        g.be->texture_upload(g.be->user, handle, 0, lvl, cw, chh, src, cw * 4u, chh);
    }
    free(cur);
    return handle;
}

#if defined(HZ_RENDERER_PROFILE_USE) && defined(__clang__)
/* The route profile predates this upload preparation helper. */
__attribute__((no_profile_instrument_function))
#endif
static const u8* eng_texture_upload_pixels(const rsx_tex_level* level, const u8* face,
                                           u32 face_index, u32 mip)
{
    const rsx_tex_layout* tl = &level->tl;
    const u8* src = face + level->offset;
#ifdef __SWITCH__
    /* Vulkan copies these rows into its own transfer buffer before returning.
     * The level-zero dump consumers specifically read g.tex_staging. */
    const int native = tl->compressed ||
        (!tl->swizzled && (tl->fmt == RSX_TEXFMT_R8 || tl->fmt == RSX_TEXFMT_R8G8));
    if (native && tl->row_bytes == tl->dst_row_bytes &&
        (face_index || mip || (!eng_texdump_on() && !s_mods.dump_dir[0])))
        return src;
#endif
    if (!eng_staging_reserve(tl->dst_row_bytes * tl->rows)) return NULL;
    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes, src, level->w, level->h,
                       tl, rsx_texture_argb_is_rgba());
    return g.tex_staging;
}

/* Decode a guest texture out of guest memory and hand every face and level to
 * the backend. Returns the backend handle, or 0. */
static u32 eng_texture_upload(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                              u32 levels, u32 pitch, int cube, u32 remap, u32 depth)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    s_upload_atlas = 0;
    s_upload_modded = 0;
    if (!nlv || !lv[0].tl.face_bytes) return 0;
    /* A volume: every slice of every level decoded and uploaded on its own.
     * inFAMOUS 2's occlusion volumes read an 8x8x8 cone LUT; uploaded as its
     * first slice and sampled in 2D it darkened whole boxes round every prop. */
    if (depth > 1 && !cube && g.be->texture_create_3d && g.be->texture_upload_3d &&
        !lv[0].tl.compressed && lv[0].tl.bytes_per_texel) {
        const u32 span = eng_texture_span_3d(fmt, w, h, depth, levels, pitch);
        const u8* src = eng_guest_ptr(NULL, location, offset, span);
        if (!src) return 0;
        const u32 handle = g.be->texture_create_3d(g.be->user, eng_texfmt(lv[0].tl.fmt),
                                                   w, h, depth, nlv, remap, fmt);
        if (!handle) return 0;
        const u8* level_src = src;
        u32 d = depth;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            const u32 lin_bytes = tl->swizzled ? tl->row_bytes * tl->rows : 0u;
            if (!eng_staging_reserve(tl->dst_row_bytes * tl->rows + lin_bytes)) {
                g.be->texture_release(g.be->user, handle);
                return 0;
            }
            for (u32 z = 0; z < d; z++) {
                if (tl->swizzled) {
                    u8* lin = g.tex_staging + tl->dst_row_bytes * tl->rows;
                    eng_deswizzle_3d_slice(lin, level_src, lv[m].w, lv[m].h, d, z, tl->bytes_per_texel);
                    rsx_tex_layout ltl = *tl; ltl.swizzled = 0;
                    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes, lin, lv[m].w, lv[m].h,
                                       &ltl, rsx_texture_argb_is_rgba());
                } else {
                    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes,
                                       level_src + (size_t)z * tl->face_bytes, lv[m].w, lv[m].h,
                                       tl, rsx_texture_argb_is_rgba());
                }
                g.be->texture_upload_3d(g.be->user, handle, z, m, lv[m].w, lv[m].h,
                                        g.tex_staging, tl->dst_row_bytes);
            }
            level_src += (size_t)tl->face_bytes * d;
            if (d > 1) d >>= 1;
        }
        return handle;
    }
    const u32 faces = cube ? 6u : 1u;
    const u32 face_stride = cube
        ? rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) : 0u;
    const u32 span = eng_texture_span(fmt, w, h, levels, pitch, cube);
    const u8* src = eng_guest_ptr(NULL, location, offset, span);
    if (!src) return 0;

    /* Texture packs and their dump (PS3_MODS, PS3_MODS_DUMP), by content. */
    u64 mod_key = 0;
    if (!cube && !s_upload_into && eng_mods_wanted()) {
        const rsx_texfmt tf = lv[0].tl.fmt;
        if (tf == RSX_TEXFMT_R8G8B8A8 || tf == RSX_TEXFMT_BC1 || tf == RSX_TEXFMT_BC2 || tf == RSX_TEXFMT_BC3) {
            if (s_upload_hash_ok) {
                mod_key = eng_texmod_key(s_upload_hash, fmt, w, h);   /* the caller's hash of this span */
            } else {
                int readable = 0;
                const u64 content = eng_texture_pack_hash(location, offset, span, &readable);
                if (readable) mod_key = eng_texmod_key(content, fmt, w, h);
            }
        }
        if (mod_key && s_mods.on) {
            const u64 mt0 = g.texture_timing_enabled ? ps3_ft_now() : 0;
            const u32 hnd = eng_texmod_apply(mod_key, fmt, w, h, nlv, remap);
            if (hnd && g.texture_timing_enabled) {
                g_rsx_hattr.mod_n++; g_rsx_hattr.mod_ns += ps3_ft_now() - mt0;
            }
            if (hnd) {
                s_upload_modded = 1;
                if (s_mods.dump_dir[0] && eng_staging_reserve(lv[0].tl.dst_row_bytes * lv[0].tl.rows)) {
                    rsx_texture_decode(g.tex_staging, lv[0].tl.dst_row_bytes, src + lv[0].offset,
                                       lv[0].w, lv[0].h, &lv[0].tl, rsx_texture_argb_is_rgba());
                    eng_texmod_dump(mod_key, location, offset, fmt, w, h, &lv[0].tl);
                }
                return hnd;
            }
        }
    }

    /* The title's separate button pictures (the context-action diamond, the
     * powers menu's tabs): known by their level-0 blocks (a 32x32 / 64x64
     * DXT1/DXT5 alone pays for a hash of 512-4096 bytes) and, unless the
     * glyph set is PlayStation's, drawn again instead of uploaded. Flagged
     * like the atlas, so another controller, mode or binding re-uploads them.
     * Redrawing in place (s_upload_into: no texture to be had) is not done
     * for them: the old one may be the RGBA8 picture -- kept until the next
     * change. */
    if (!cube && depth <= 1 && w == h && (w == 32u || w == 64u) &&
        (lv[0].tl.fmt == RSX_TEXFMT_BC1 || lv[0].tl.fmt == RSX_TEXFMT_BC3)) {
        const int img = rsx_button_icons_image(fmt, w, h, src + lv[0].offset, lv[0].tl.face_bytes);
        if (img) {
            s_upload_atlas = 1;
            if (s_upload_into) return 0;
            const u32 hnd = eng_button_image_upload(img, fmt, nlv, remap);
            if (hnd) return hnd;
        }
    }

    const u32 handle = s_upload_into ? s_upload_into
                     : g.be->texture_create(g.be->user, eng_texfmt(lv[0].tl.fmt),
                                            w, h, nlv, faces, remap, fmt);
    if (!handle) return 0;

    for (u32 f = 0; f < faces; f++) {
        const u8* face = src + (size_t)f * face_stride;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            const u8* pixels = eng_texture_upload_pixels(&lv[m], face, f, m);
            if (!pixels) {
                if (!s_upload_into) g.be->texture_release(g.be->user, handle);
                return 0;
            }
            if (f == 0 && m == 0) {
                eng_texdump(location, offset, fmt, w, h, tl, mod_key);
                if (mod_key) eng_texmod_dump(mod_key, location, offset, fmt, w, h, tl);
                /* The button-prompt atlas: redrawn for the controller in use
                 * (one 512x256 ARGB compare for anything else). */
                if (!cube && tl->fmt == RSX_TEXFMT_R8G8B8A8 && w == 512u && h == 256u)
                    s_upload_atlas = rsx_button_icons_upload(fmt, w, h, nlv, g.tex_staging, tl->dst_row_bytes);
            }
            g.be->texture_upload(g.be->user, handle, f, m, lv[m].w, lv[m].h,
                                 pixels, tl->dst_row_bytes, tl->rows);
        }
    }
    return handle;
}

/* The cache slot for a texture unit's bytes, keyed on where they are and what
 * the registers say they are. An already-cached entry is re-hashed at most
 * once per presented frame and re-decoded when the guest changed it, which is
 * what makes an animated UI or a video texture update at all. A miss with the
 * cache full evicts the least recently used entry rather than returning
 * nothing: returning white "made the recovered orphanage render as flat
 * green/black geometry" (rsx_live_draw.c:2326-2334). */
/* Open-addressed index over g.textures (value = entry index + 1): a bind
 * used to scan the whole cache, per draw and per unit. Rebuilt whenever an
 * entry is added or replaced, which is rare once the cache is warm. */
#define ENG_TIDX_SIZE (ENG_MAX_TEXTURES * 4u)
static u32 s_tidx[ENG_TIDX_SIZE];
static inline u32 eng_tkey(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                           u32 pitch, u32 remap, u32 cube, u32 depth)
{
    u64 k = ((u64)offset << 3) ^ location ^ ((u64)fmt << 40) ^ ((u64)w << 20)
          ^ ((u64)h << 52) ^ ((u64)pitch << 28) ^ ((u64)remap * 0x9E3779B97F4A7C15ull) ^ cube
          ^ ((u64)depth << 44);
    k ^= k >> 33; k *= 0xFF51AFD7ED558CCDull; k ^= k >> 33;
    return (u32)k & (ENG_TIDX_SIZE - 1u);
}
static inline u32 eng_tkey_of(const eng_texture* e)
{
    return eng_tkey(e->location, e->offset, e->format, e->width, e->height,
                    e->pitch, e->remap, e->cubemap, e->depth);
}
static u32 s_tex_tgen = 1;   /* (rsx-vtx) PS3RECOMP_ENG_TEX_MEMO: moves with every index change */
/* (fastdraw, PS3RECOMP_ENG_DELTA_STATS=2) texture binds through the memo / the
 * probe, pipeline lookups / texture-mask cache hits / key memo hits, counted
 * here and charged to the draw's path by sink_end */
static u64 s_dlx_ts[2], s_dlx_pk[3];
/* ... and the pair memo's misses by reason (none recorded, signature, IO remap,
 * entry gone, spans written, stamp; [7]: of the signature misses, the one this
 * index entry had the draw before last) and its refusals to record (no
 * signature, entry not tracked, no spans, more than two spans, tracking mode,
 * span too long; [7]: spans of the refused, summed) */
static u64 s_dlx_pm[8], s_dlx_pn[8];
static u64 s_dlx_psig[2][16384];   /* the last two signatures noted per index entry (ENG_IC_SIZE) */
/* (fastdraw) PS3RECOMP_FASTDRAW2 (default 1; 0 = round 1 exactly): the pair
 * memo's ways in use (ENG_PAIR_WAYS, or 1) and the way eng_pair_try's hit came
 * from; s_fd_verify / the counters are rsx_draw_fast.inc's (tentative here). */
#define ENG_PAIR_WAYS 4u
static u32 s_pair_ways = 1u, s_pair_way;
static int s_fd_verify;
static struct { u64 way0, wayn, miss, vchk, vdiff; } s_fd2n;
static void fd2_pair_vfail(const char* what)
{
    s_fd2n.vdiff++;
    static u32 n;
    if (n++ >= 64u && (n & 1023u)) return;
    fprintf(stderr, "[fastdraw-verify] pair memo #%u: a way past the first was wrong (%s)\n", n, what);
}
static void eng_tidx_rebuild(void)
{
    s_tex_tgen++;
    memset(s_tidx, 0, sizeof s_tidx);
    for (u32 i = 0; i < g.n_textures; i++) {
        u32 p = eng_tkey_of(&g.textures[i]);
        while (s_tidx[p]) p = (p + 1) & (ENG_TIDX_SIZE - 1u);
        s_tidx[p] = i + 1;
    }
}
/* (perf) One entry in or out of the index, instead of a rebuild per cache
 * miss: with 4096 entries a rebuild is a 64 KB clear and 4096 inserts, paid for
 * every one of the hundreds of textures a new area brings in one frame.
 * Linear probing; removal shifts the probe run back over the hole, so no
 * tombstones. g.textures[i] must hold the key being inserted / removed. */
static void eng_tidx_insert(u32 i)
{
    s_tex_tgen++;
    u32 p = eng_tkey_of(&g.textures[i]);
    while (s_tidx[p]) p = (p + 1) & (ENG_TIDX_SIZE - 1u);
    s_tidx[p] = i + 1;
}
static void eng_tidx_remove(u32 i)
{
    s_tex_tgen++;
    const u32 mask = ENG_TIDX_SIZE - 1u;
    u32 p = eng_tkey_of(&g.textures[i]);
    while (s_tidx[p] && s_tidx[p] != i + 1) p = (p + 1) & mask;
    if (!s_tidx[p]) { eng_tidx_rebuild(); return; }     /* not indexed: cannot happen; stay exact */
    u32 hole = p;
    for (u32 q = (p + 1) & mask; s_tidx[q]; q = (q + 1) & mask) {
        const u32 home = eng_tkey_of(&g.textures[s_tidx[q] - 1]);
        /* the entry at q may fill the hole if the hole is on its probe path,
         * i.e. no further from its home slot than q is */
        if (((q - home) & mask) >= ((q - hole) & mask)) { s_tidx[hole] = s_tidx[q]; hole = q; }
    }
    s_tidx[hole] = 0;
}
/* PS3RECOMP_ENG_TEXCACHE=<n>: entries the texture cache keeps before it evicts
 * (64..RSX_DRAW_ENGINE_TEXTURE_CACHE, which is the default; 1024 = the size
 * before 2026-11-09). Read once. */
static u32 eng_tex_cap(void)
{
    static u32 cap;
    if (__builtin_expect(!cap, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_TEXCACHE");
        long v = (e && *e) ? atol(e) : (long)ENG_MAX_TEXTURES;
        if (v < 64) v = 64;
        if (v > (long)ENG_MAX_TEXTURES) v = (long)ENG_MAX_TEXTURES;
        cap = (u32)v;
        fprintf(stderr, "[rsx engine] texture cache: %u entries (PS3RECOMP_ENG_TEXCACHE)\n", cap);
    }
    return cap;
}

/* ---- (lowend) the texture cache's size in bytes ----------------------------
 * The cache above is capped by entries (4096) and keeps every texture until
 * then, also those of streets long left behind: ~120 MB of guest bytes after a
 * minute's walk in New Marais (in 16 MB blocks: ~300 MB of video memory), more
 * over a long session. A small card (2 GB, integrated graphics) wants a
 * ceiling; past the budget Windows pages video memory to system memory, which
 * shows as heavy frame drops. PS3RECOMP_ENG_TEXCACHE_MB=<n> (default 0
 * = no byte limit, as before; live): past n MB of textures (their guest
 * bytes, about what they take on the GPU) a new texture first drops the least
 * recently used ones -- only ones no draw has bound for ENG_TEX_STALE frames
 * (5 s at 60 fps), so what the scene uses is never pushed out and nothing is
 * uploaded again and again (above the limit when the scene needs more). At
 * most ENG_TEX_DROP_MAX a miss, so a lowered limit is reached over a few
 * frames. The Vulkan backend lowers it on its own when the GPU's memory is
 * near its budget (rsx_draw_engine_tex_pressure; vk_vram.inc). */
#define ENG_TEX_STALE 300u
#define ENG_TEX_DROP_MAX 64u
static u64 s_tex_bytes;                       /* the entries' acct, summed */
static volatile u64 s_tex_cap_bytes;          /* the setting, 0 = none */
static volatile u64 s_tex_pressure_bytes;     /* the backend's limit, 0 = none */
static u64 s_tex_dropped, s_tex_dropped_bytes;
static int eng_texcache_mb_apply(const char* v)
{
    const long mb = (v && *v) ? atol(v) : 0;
    __atomic_store_n(&s_tex_cap_bytes, mb > 0 ? (u64)mb << 20 : 0ull, __ATOMIC_RELAXED);
    return 1;
}
static inline void eng_tex_account(eng_texture* e)
{
    const u32 want = e->handle ? e->span : 0u;
    s_tex_bytes += (u64)want - (u64)e->acct;
    e->acct = want;
}
/* The limit in effect: the smaller of the setting and the backend's. */
static inline u64 eng_tex_limit(void)
{
    const u64 a = __atomic_load_n(&s_tex_cap_bytes, __ATOMIC_RELAXED);
    const u64 b = __atomic_load_n(&s_tex_pressure_bytes, __ATOMIC_RELAXED);
    return !a ? b : !b ? a : (a < b ? a : b);
}
static void eng_tidx_insert(u32 i);
static void eng_tidx_remove(u32 i);
/* Entry i out of the cache: its texture released (after the frames that use
 * it, as every release), the last entry moved into its place. */
static void eng_tex_drop(u32 i)
{
    eng_texture* e = &g.textures[i];
    const u32 h = e->handle;
    s_tex_dropped++; s_tex_dropped_bytes += e->acct;
    e->handle = 0;
    eng_tex_account(e);
    eng_tidx_remove(i);
    const u32 last = g.n_textures - 1u;
    if (i != last) {
        eng_tidx_remove(last);
        g.textures[i] = g.textures[last];
        eng_tidx_insert(i);
    }
    memset(&g.textures[last], 0, sizeof g.textures[last]);
    g.n_textures--;
    if (h) g.be->texture_release(g.be->user, h);
}
/* Make room for `need` more bytes under the limit (a miss, before its entry).
 * One pass over the cache picks up to ENG_TEX_DROP_MAX of the least recently
 * used stale entries; the oldest of them go until the room is there, highest
 * index first (eng_tex_drop moves the last entry down: never a pending one).
 * A pass that finds none ends the search for this frame (a miss storm in a
 * scene that needs more than the limit costs one pass, not one per miss). */
static u32 s_tex_novictim_frame = ~0u;
static void eng_tex_make_room(u32 need)
{
    const u64 lim = eng_tex_limit();
    if (!lim || s_tex_bytes + need <= lim || s_tex_novictim_frame == g.frames) return;
    u32 cand[ENG_TEX_DROP_MAX];
    u32 nc = 0;
    for (u32 i = 0; i < g.n_textures; i++) {  /* cand: sorted oldest first */
        const eng_texture* e = &g.textures[i];
        if (!e->handle || e->ws_frame + ENG_TEX_STALE > g.frames || e->icon_atlas) continue;
        if (nc == ENG_TEX_DROP_MAX && e->last_use_serial >= g.textures[cand[nc - 1u]].last_use_serial) continue;
        u32 k = nc < ENG_TEX_DROP_MAX ? nc++ : nc - 1u;
        while (k && g.textures[cand[k - 1u]].last_use_serial > e->last_use_serial) { cand[k] = cand[k - 1u]; k--; }
        cand[k] = i;
    }
    if (!nc) { s_tex_novictim_frame = g.frames; return; }   /* all in use: over the limit, as the scene needs */
    u64 freed = 0;
    u32 take = 0;
    while (take < nc && s_tex_bytes - freed + need > lim) freed += g.textures[cand[take++]].acct;
    for (u32 a = 1; a < take; a++) {          /* highest index first */
        const u32 x = cand[a];
        u32 b = a;
        while (b && cand[b - 1u] < x) { cand[b] = cand[b - 1u]; b--; }
        cand[b] = x;
    }
    for (u32 a = 0; a < take; a++) eng_tex_drop(cand[a]);
}
void rsx_draw_engine_tex_stats(unsigned* entries, unsigned long long* bytes)
{
    if (entries) *entries = g.n_textures;
    if (bytes) *bytes = s_tex_bytes;
}
unsigned long long rsx_draw_engine_tex_limit(void) { return eng_tex_limit(); }
void rsx_draw_engine_tex_pressure(unsigned long long limit_bytes)
{
    __atomic_store_n(&s_tex_pressure_bytes, (u64)limit_bytes, __ATOMIC_RELAXED);
}
void rsx_draw_engine_tex_dropped(unsigned long long* n, unsigned long long* bytes)
{
    if (n) *n = s_tex_dropped;
    if (bytes) *bytes = s_tex_dropped_bytes;
}

static u32 eng_texture_slot_impl(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                                 u32 levels, u32 pitch, int cube, u32 remap, u32 depth);

/* A unit whose bytes could not become a texture samples the null (black)
 * texture, which is what a black object usually is. The first 48 distinct
 * failures are logged with everything the registers said (PS3RECOMP_ENG_TEXFAIL=0 silences). */
static u32 eng_texture_slot(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                            u32 levels, u32 pitch, int cube, u32 remap, u32 depth)
{
    const u32 handle = eng_texture_slot_impl(location, offset, fmt, w, h, levels, pitch, cube, remap, depth);
    if (!handle) {
        static int on = -1; if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_TEXFAIL"); on = e ? atoi(e) : 1; }
        static u64 seen[48]; static u32 ns;
        const u64 k = ((u64)location << 60) ^ ((u64)offset << 24) ^ ((u64)fmt << 16) ^ ((u64)w << 8) ^ h;
        u32 i = 0; while (i < ns && seen[i] != k) i++;
        if (on && i == ns && ns < 48) { seen[ns++] = k;
            fprintf(stderr, "[rsx engine] texture bind FAILED: loc %u off 0x%08X fmt 0x%02X %ux%u mips %u pitch %u cube %d depth %u remap 0x%04X -> black\n",
                    location, offset, fmt, w, h, levels, pitch, cube, depth, remap); }
    }
    return handle;
}

/* Drawstats: the once-a-frame content re-hash of cached textures. */
static u64 ds_th_ns, ds_th_bytes, ds_th_count, ds_th_changed;
static u64 ds_th_wt_clean, ds_vc_wt_clean, ds_ic_wt_clean;   /* rsx_wtrack: checks skipped */
/* Drawstats and state of the vertex cache (defined with it, below dc_reset). */
static u64 ds_vc_hit, ds_vc_miss, ds_vc_skip, ds_vc_new, ds_vc_hashed, ds_vc_ns;
static u64 ds_vc_lazy, ds_ic_lazy, ds_pair_hit, ds_pair_miss;   /* (rsx-vtx) */
static u64 ds_spf_hint, ds_spf_pred, ds_spf_right;   /* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH: spans asked for, successors guessed, guessed right */
/* ... and of the resident index buffers (PS3RECOMP_ENG_ICACHE, below the vertex cache). */
static u32 s_ic_used;
static u64 s_ic_bytes;
static u64 ds_ic_hit, ds_ic_miss, ds_ic_new, ds_ic_hashed;
static u32 s_vc_used;
static u64 s_vc_bytes;
static int eng_ds_enabled(void);
static u64 eng_ds_now(void);

/* (rsx-vtx) PS3RECOMP_ENG_TEX_MEMO (default 1; 0 = the index probe every
 * time): a unit binds the same texture draw after draw, and every bind probed
 * the 64 KB index and compared the entry. A small direct-mapped memo keeps
 * the entry a key found this frame; a bind of the same key in the same frame,
 * with the index unchanged since (s_tex_tgen) and the entry already checked
 * this frame (so the probe path would hash and upload nothing), returns its
 * handle as the probe path would. Anything else takes the probe path. */
typedef struct {
    u32 location, offset, fmt, w, h, levels, pitch, remap, depth, cube;
    u32 index, tgen, frame;
} eng_tmemo;
#define ENG_TMEMO 64u
static eng_tmemo s_tmemo[ENG_TMEMO];
static int s_tmemo_on = -1;
static inline u32 eng_tmemo_slot(u32 location, u32 offset, u32 fmt, u32 w)
{
    return ((offset >> 7) ^ (offset >> 17) ^ (fmt * 13u) ^ w ^ (location << 5)) & (ENG_TMEMO - 1u);
}

/* (texstamps) PS3RECOMP_ENG_TEX_STAMPS (0 default = the hashing below as before; 1 on; 2 shadow) uses the write
 * stamps (rsx_wtrack.h) for the texture cache only: a texture whose pages are all still armed with the versions it
 * was hashed under has had no noted write, so its per-frame sparse hash is replaced by a sentinel
 * (eng_texture_coarse_hash) and its full hash by an audit every PS3RECOMP_ENG_TEX_STAMPS_AUDIT frames (default 8,
 * budgeted as the age-due hashes are). A change the stamps did not see (a PPU store, a native) shows in the sentinel
 * or the audit: the texture is uploaded again, counted, its pages are distrusted (never armed again) and it stays on
 * the old path for the session. Three noted-write checks in a row rest it for 240 frames on the old path.
 * Shadow (2): the old path decides and acts; the stamp decision is made beside it and every disagreement counted. Where
 * =1 would hash in full and the old path does not (a noted write, an audit due), shadow takes that hash to compare.
 * The RSX thread only (the writers note from other threads, see rsx_wtrack_soft.inc). */
#define ENG_TEX_STAMP_REST_FRAMES 240u
#define ENG_TEX_STAMP_DIRTY_RUN   3u
#define ENG_TEX_STAMP_FOR_EVER    (~0u)
static __attribute__((noinline)) u32 eng_tex_audit_frames(u32 location)
{
    static u32 frames, main_frames;
    if (__builtin_expect(!frames, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_TEX_STAMPS_AUDIT");
        const long v = e && *e ? atol(e) : 8;
        frames = v < 1 ? 1u : v > 3600 ? 3600u : (u32)v;
        const char* main_value = getenv("PS3RECOMP_ENG_TEX_STAMPS_AUDIT_MAIN");
        char* end = NULL;
        const long main_period = main_value ? strtol(main_value, &end, 10) : 0;
        if (main_period > 0 && main_period <= 3600 && end && !*end) {
            main_frames = (u32)main_period;
            fprintf(stderr, "[wtrack] texture stamp audit: main every %u frames, local every %u\n",
                    main_frames, frames);
        }
    }
    return location == RSX_LOCATION_MAIN && main_frames ? main_frames : frames;
}
/* The write-stamp mode this texture is checked under: PS3RECOMP_WTRACK's if set, else the texture stamps' (*ts = 1)
 * unless the texture rests. 0: the hashing as before. */
static inline int eng_tex_wt_mode(const eng_texture* e, int* ts)
{
    const int m = rsx_wt_mode();
    if (m) return m;
    const int t = rsx_wt_tex_mode();
    if (!t) return 0;
    if (e->wt_rest_until > g.frames) { rsx_wt_tc_add(RSX_WT_TC_RESTING, 1); return 0; }
    *ts = 1;
    return t;
}

static u32 eng_texture_slot_impl(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                                 u32 levels, u32 pitch, int cube, u32 remap, u32 depth)
{
    if (!w || !h || w > ENG_MAX_TEX_DIM || h > ENG_MAX_TEX_DIM) return 0;
    if (!depth) depth = 1;
    if (__builtin_expect(s_tmemo_on < 0, 0)) { const char* m = getenv("PS3RECOMP_ENG_TEX_MEMO"); s_tmemo_on = !(m && *m == '0'); }
    eng_tmemo* const tm = &s_tmemo[eng_tmemo_slot(location, offset, fmt, w)];
    if (s_tmemo_on && tm->frame == g.frames && tm->tgen == s_tex_tgen && tm->index < g.n_textures &&
        tm->offset == offset && tm->location == location && tm->fmt == fmt && tm->w == w && tm->h == h &&
        tm->levels == levels && tm->pitch == pitch && tm->remap == remap && tm->depth == depth &&
        tm->cube == (u32)(cube != 0)) {
        eng_texture* e = &g.textures[tm->index];
        if (e->handle && e->last_hash_frame == g.frames && e->ws_frame == g.frames && e->levels == levels &&
            !(e->icon_atlas && e->icon_gen != s_icon_gen)) {
            s_dlx_ts[0]++;   /* (fastdraw) */
            e->last_use_serial = ++g.texture_use_serial;
            s_slot_hash = e->pack_content_hash;
            return e->handle;
        }
    }

    /* The span (a mip-chain walk) is kept with the entry: the key holds
     * everything it depends on except the level count, which is checked. */
    if (__builtin_expect(s_tex_retry < 0, 0)) { const char* r = getenv("PS3RECOMP_ENG_TEX_RETRY"); s_tex_retry = !(r && *r == '0'); }
    s_dlx_ts[1]++;   /* (fastdraw) */
    u32 retry_index = ~0u;
    for (u32 p = eng_tkey(location, offset, fmt, w, h, pitch, remap, (u32)(cube != 0), depth);
         s_tidx[p]; p = (p + 1) & (ENG_TIDX_SIZE - 1u)) {
        eng_texture* e = &g.textures[s_tidx[p] - 1];
        if (e->location != location || e->offset != offset ||
            e->format != fmt || e->width != w || e->height != h ||
            e->pitch != pitch || e->remap != remap ||
            e->cubemap != (u32)(cube != 0) || e->depth != depth)
            continue;
        if (e->ws_frame != g.frames) { e->ws_frame = g.frames; s_tex_ws++; }
        if (!e->handle && s_tex_retry && g.frames - e->last_hash_frame >= 60u) {
            retry_index = s_tidx[p] - 1u;     /* made again in this slot, below */
            break;
        }
        if (e->levels != levels) {
            e->levels = levels;
            e->wt_ok = 0;                       /* (texstamps) the stamps covered the old span */
            e->span = depth > 1 ? eng_texture_span_3d(fmt, w, h, depth, levels, pitch)
                                : eng_texture_span(fmt, w, h, levels, pitch, cube);
            eng_tex_account(e);                 /* (lowend) */
        }
        const u32 span = e->span;
        if (!span) return 0;
        /* rsx_wtrack (PS3RECOMP_WTRACK): pages still write-protected since the
         * last check left the texture as uploaded -- nothing to hash. A span
         * that is not clean is armed first and then hashed in full (exact);
         * one that cannot be armed (pages that keep being written) takes the
         * sparse/budgeted path below as before. */
        int wt_mode = 0, wt_clean = 0, wt_armed = 0;
        int ts = 0, ts_trust = 0, ts_changed = 0, ts_due = 0;   /* (texstamps) the texture stamps check this; =1 and clean; sentinel moved; a full hash is due */
        u64 wt_st = 0, ts_sentinel = 0;
        const u8* wt_src = NULL;
        if (e->handle && e->last_hash_frame != g.frames && (wt_mode = eng_tex_wt_mode(e, &ts)) != 0 &&
            (wt_src = eng_guest_ptr(NULL, location, offset, span)) != NULL) {
            wt_clean = e->wt_ok && rsx_wt_query(wt_src, span, &wt_st) && wt_st == e->wt_stamp;
            if (wt_clean && wt_mode == 1 && !ts) { e->last_hash_frame = g.frames; ds_th_wt_clean++; }
            else if (!wt_clean) { wt_st = 0; wt_armed = rsx_wt_arm(wt_src, span, &wt_st); }
            if (ts) {
                if (wt_clean || wt_armed) ts_sentinel = eng_texture_coarse_hash(wt_src, span);   /* before the bytes are hashed */
                if (wt_clean) {
                    ts_trust = wt_mode == 1;
                    ts_changed = ts_sentinel != e->coarse_hash;
                    ts_due = ts_changed || g.frames - e->wt_audit_frame >= eng_tex_audit_frames(location);
                    e->wt_dirty_run = 0;
                    rsx_wt_tc_add(RSX_WT_TC_CLEAN, 1);
                    rsx_wt_tc_add(RSX_WT_TC_SPARSE_SKIPPED, span / 32u);
                    rsx_wt_tc_add(RSX_WT_TC_SENTINEL, ENG_TEX_SENTINEL_READ(span));
                    if (!ts_trust && ts_due) {   /* shadow: the audit that =1 takes now */
                        e->wt_audit_frame = g.frames;
                        rsx_wt_tc_add(RSX_WT_TC_AUDITS, 1);
                        rsx_wt_tc_add(RSX_WT_TC_AUDIT_BYTES, span);
                    }
                } else if (wt_armed) {   /* noted write, or the first check: hashed in full below, after arming (shadow: compared, not acted on) */
                    e->wt_audit_frame = g.frames;
                    rsx_wt_tc_add(RSX_WT_TC_DIRTY, 1);
                    if (++e->wt_dirty_run >= ENG_TEX_STAMP_DIRTY_RUN) {
                        e->wt_rest_until = g.frames + ENG_TEX_STAMP_REST_FRAMES;
                        e->wt_dirty_run = 0;
                        rsx_wt_tc_add(RSX_WT_TC_REST_ENTERED, 1);
                    }
                } else rsx_wt_tc_add(RSX_WT_TC_RESTING, 1);   /* its pages cannot be armed: the old path */
            }
        }
        if (e->handle && e->last_hash_frame != g.frames) {
            /* Every cached texture used to be hashed in full every frame:
             * ~950 textures, 88 MB, 2.5 ms of the RSX thread a frame in New
             * Marais, for 4 that changed. Now a sparse check every frame and
             * the full hash every eighth (staggered by slot), or always for
             * a small texture. PS3RECOMP_ENG_TEXHASH_FULL=1: full every frame. */
            if (__builtin_expect(s_texhash_full < 0, 0))
                ps3_toggle_watch(PS3T_ENG_TEXHASH_FULL, eng_texhash_full_set);
            const int full_always = __atomic_load_n(&s_texhash_full, __ATOMIC_RELAXED);
            /* Due by age, not by (frame + slot) & 7: a texture sampled only on
             * alternate frames could miss its turn for ever. */
            const int ts_shadow = ts && wt_mode == 2;   /* (texstamps) acts on the old path alone */
            int full = full_always || (ts_trust ? ts_changed : (span <= 16384u || (wt_armed && !ts_shadow) || (wt_clean && !ts)));
            /* The age-due full hashes are budgeted per frame: textures that
             * come into view together (a camera cut) fall due together, every
             * eighth frame -- 50-73 MB of hashing, 4-7 ms of the RSX thread,
             * in one frame of the Empire City cutscene. Past the budget a
             * texture stays due and goes next frame; the first one of a frame
             * always goes, so no size starves. A sparse-hash change is never
             * held back. PS3RECOMP_ENG_TEXHASH_BUDGET_MB (default 12, 0 = no
             * budget). */
            if (!full && (ts_trust ? g.frames - e->wt_audit_frame >= eng_tex_audit_frames(location) : g.frames - e->last_full_frame >= 8u)) {
                static long budget_mb = -1;
                static u32 budget_frame = ~0u;
                static u64 budget_left;
                if (budget_mb < 0) { const char* be = getenv("PS3RECOMP_ENG_TEXHASH_BUDGET_MB"); budget_mb = be ? atol(be) : 12; }
                const u64 budget = (u64)budget_mb << 20;
                if (budget_frame != g.frames) { budget_frame = g.frames; budget_left = budget; }
                if (!budget_mb || budget_left == budget || span <= budget_left) {
                    full = 1;
                    budget_left = span <= budget_left ? budget_left - span : 0;
                }
            }
            int readable = ts_trust;           /* (texstamps) a clean texture's sparse hash is the sentinel's job */
            const u64 th0 = eng_ds_enabled() ? eng_ds_now() : 0;
            u64 sparse = e->sparse_hash;
            if (!ts_trust) sparse = eng_texture_sparse_hash(location, offset, span, &readable);
            u64 hash = e->content_hash;
            const u64 pre_hash = e->content_hash;
            int took_full_hash = 0;
            if (readable && (full || sparse != e->sparse_hash)) {
                hash = eng_texture_content_hash(location, offset, span, &readable);
                e->last_full_frame = g.frames;
                took_full_hash = 1;
                if (ts_trust) {
                    e->wt_audit_frame = g.frames;
                    rsx_wt_tc_add(RSX_WT_TC_AUDITS, 1);
                    rsx_wt_tc_add(RSX_WT_TC_AUDIT_BYTES, span);
                }
            }
            if (ts_trust && readable && hash != e->content_hash) { int sr = 0; sparse = eng_texture_sparse_hash(location, offset, span, &sr); }
            /* Shadow: where =1 would have hashed in full (a write was noted, or an audit is due) and the old path did
             * not, the full hash is taken to compare against; it never decides an upload. */
            u64 checked_hash = hash;
            int checked_readable = readable;
            if (ts_shadow && readable && !took_full_hash && (wt_armed || (wt_clean && ts_due)))
                checked_hash = eng_texture_content_hash(location, offset, span, &checked_readable);
            if (th0) { ds_th_ns += eng_ds_now() - th0; ds_th_count++;
                       ds_th_bytes += (full || sparse != e->sparse_hash) ? span : span / 32u;
                       ds_th_changed += readable && hash != e->content_hash; }
            e->last_hash_frame = g.frames;
            if (readable) e->sparse_hash = sparse;
            if (readable && hash != e->content_hash) {
                const int trace_upload = PS3_FT_ON();
                const int time_upload = g.texture_timing_enabled || trace_upload;
                const uint64_t ft_u0 = time_upload ? ps3_ft_now() : 0;
                int pack_readable = 0;
                const u64 pack_hash = eng_mods_wanted()
                    ? eng_texture_pack_hash(location, offset, span, &pack_readable) : 0;
                s_upload_hash = pack_hash; s_upload_hash_ok = pack_readable && depth <= 1;
                const u32 fresh = eng_texture_upload(location, offset, fmt, w, h,
                                                     levels, pitch, cube, remap, depth);
                s_upload_hash_ok = 0;
                const uint64_t ft_u1 = time_upload ? ps3_ft_now() : 0;
                if (g.texture_timing_enabled) {
                    g_rsx_hattr.tex_reup++; g_rsx_hattr.tex_bytes += span; g_rsx_hattr.tex_ns += ft_u1 - ft_u0;
                    eng_tstat(ft_u1 - ft_u0);
                }
                if (trace_upload) ps3_ft_span(PS3_FT_TEXUP, 0, span >> 10, 1, ft_u0, ft_u1);
                if (fresh) {
                    g.be->texture_release(g.be->user, e->handle);
                    e->handle = fresh;
                    e->content_hash = hash;
                    e->pack_content_hash = pack_hash;
                    e->icon_atlas = (u8)s_upload_atlas;
                    e->icon_gen = s_icon_gen;
                    e->modded = (u8)s_upload_modded;
                }
            }
            if (ts && readable && (wt_clean || wt_armed)) e->coarse_hash = ts_sentinel;
            if (wt_clean) {                     /* shadow mode: was the tracker right? */
                if (checked_readable && checked_hash != pre_hash) {
                    rsx_wt_report_miss("texture", wt_src, span); e->wt_ok = 0;
                    if (ts) {   /* a writer the stamps do not see: uploaded above; its pages and this texture leave the stamps */
                        rsx_wt_tc_add(RSX_WT_TC_UNSEEN, 1);
                        if (!ts_trust && !ts_due) rsx_wt_tc_add(RSX_WT_TC_STALE_IF_SKIPPED, 1);
                        rsx_wt_distrust(wt_src, span);
                        e->wt_rest_until = ENG_TEX_STAMP_FOR_EVER;
                    }
                } else if (!ts) rsx_wt_note_verified();
            } else if (wt_src) {
                /* Clean from here on only if armed and the upload is current. */
                e->wt_ok = (u8)(wt_armed && checked_readable && checked_hash == e->content_hash);
                e->wt_stamp = wt_st;
            }
        }
        /* The prompt glyphs changed (another controller, the menu, rebound
         * controls): the atlas and the button pictures alone are decoded and
         * redrawn again. */
        if (__builtin_expect(e->icon_atlas && e->icon_gen != s_icon_gen, 0) && e->handle) {
            const u32 old = e->handle;
            u32 fresh = eng_texture_upload(location, offset, fmt, w, h, levels, pitch, cube, remap, depth);
            if (fresh) { g.be->texture_release(g.be->user, e->handle); e->handle = fresh; }
            else {
                /* No new texture to be had: in New Marais the backend's
                 * object table is full (4096) and creations fail until
                 * something is freed. Redraw the old one in place instead;
                 * at worst a frame already queued samples it half-done. */
                s_upload_into = old;
                fresh = eng_texture_upload(location, offset, fmt, w, h, levels, pitch, cube, remap, depth);
                s_upload_into = 0;
            }
            e->icon_gen = s_icon_gen;   /* (failing both ways: given up until the next change) */
            { static int on = -1; if (on < 0) on = getenv("PS3RECOMP_ENG_TEXLOG") ? 1 : 0;
              if (on) fprintf(stderr, "[rsx texlog] button atlas h%u -> h%u redrawn%s (loc %u off 0x%08X, glyph set %u, atlas %d)\n",
                              old, fresh, fresh == old ? " in place" : "", location, offset, s_icon_gen, s_upload_atlas); }
        }
        e->last_use_serial = ++g.texture_use_serial;
        s_slot_hash = e->pack_content_hash;
        if (s_tmemo_on) {   /* (rsx-vtx) PS3RECOMP_ENG_TEX_MEMO */
            tm->location = location; tm->offset = offset; tm->fmt = fmt; tm->w = w; tm->h = h;
            tm->levels = levels; tm->pitch = pitch; tm->remap = remap; tm->depth = depth;
            tm->cube = (u32)(cube != 0); tm->index = s_tidx[p] - 1u; tm->tgen = s_tex_tgen; tm->frame = g.frames;
        }
        return e->handle;
    }

    const u32 span = depth > 1 ? eng_texture_span_3d(fmt, w, h, depth, levels, pitch)
                               : eng_texture_span(fmt, w, h, levels, pitch, cube);
    if (!span) return 0;

    u32 index;
    u32 evicted = 0;
    int appended = 0;
    if (retry_index == ~0u) eng_tex_make_room(span);   /* (lowend) PS3RECOMP_ENG_TEXCACHE_MB */
    if (retry_index != ~0u) {
        index = retry_index;                  /* its own failed entry: nothing to release */
    } else if (g.n_textures < eng_tex_cap()) {
        index = g.n_textures++;
        appended = 1;
        s_tex_ws++;
    } else {
        index = 0;
        for (u32 i = 1; i < g.n_textures; i++)
            if (g.textures[i].last_use_serial < g.textures[index].last_use_serial)
                index = i;
        evicted = g.textures[index].handle;
        s_tex_ws++;
        /* (rsx5) PS3RECOMP_LIMITS: the victim was bound in the last ~2 s --
         * the cache is smaller than what the scene uses (the 1024-entry
         * slideshow): it will come back and push another out. */
        if (g.textures[index].ws_frame + 120u >= g.frames)
            rsx_lim_event(RSX_LIM_TEXEVICT_RECENT, 1, "texture cache evicted a texture bound in the last 120 frames (too small for the scene)");
    }

    eng_texture e;
    memset(&e, 0, sizeof(e));
    e.location = location; e.offset = offset; e.format = fmt;
    e.width = w; e.height = h; e.pitch = pitch;
    e.remap = remap; e.cubemap = (u32)(cube != 0); e.depth = depth;
    e.levels = levels; e.span = span;
    e.last_hash_frame = g.frames;
    e.ws_frame = g.frames;
    e.last_full_frame = g.frames - (index & 7u);   /* staggered: not all due on one frame */
    e.last_use_serial = ++g.texture_use_serial;
    const int trace_upload = PS3_FT_ON();
    const int time_upload = g.texture_timing_enabled || trace_upload;
    const uint64_t ft_u0 = time_upload ? ps3_ft_now() : 0;
    int new_readable = 0, new_armed = 0;
    u64 new_st = 0;
    const int new_ts = !rsx_wt_mode() && rsx_wt_tex_mode();   /* (texstamps) */
    if (rsx_wt_mode() || new_ts) {               /* armed before the hash (rsx_wtrack.h) */
        const u8* src = eng_guest_ptr(NULL, location, offset, span);
        if (src) {
            new_armed = rsx_wt_arm(src, span, &new_st);
            if (new_ts) e.coarse_hash = eng_texture_coarse_hash(src, span);   /* and the sentinel before the content hash */
        }
        if (new_ts) e.wt_audit_frame = g.frames - index % eng_tex_audit_frames(location);   /* staggered, as last_full_frame */
    }
    { e.content_hash = eng_texture_content_hash(location, offset, span, &new_readable);
      int readable = 0;
      e.sparse_hash = eng_texture_sparse_hash(location, offset, span, &readable); }
    const uint64_t ft_h1 = g.texture_timing_enabled ? ps3_ft_now() : 0;
    int pack_readable = 0;
    if (eng_mods_wanted())
        e.pack_content_hash = eng_texture_pack_hash(location, offset, span, &pack_readable);
    s_upload_hash = e.pack_content_hash; s_upload_hash_ok = pack_readable && depth <= 1;
    e.handle = eng_texture_upload(location, offset, fmt, w, h, levels, pitch,
                                  cube, remap, depth);
    s_upload_hash_ok = 0;
    if (!e.handle)
        rsx_lim_event(RSX_LIM_TEXCACHE, 0, "a texture could not be made: it samples black (retried after 60 frames)");
    const uint64_t ft_u1 = time_upload ? ps3_ft_now() : 0;
    if (g.texture_timing_enabled) {
        g_rsx_hattr.tex_new++; g_rsx_hattr.tex_evict += evicted != 0; g_rsx_hattr.tex_bytes += span;
        g_rsx_hattr.hash_ns += ft_h1 - ft_u0; g_rsx_hattr.tex_ns += ft_u1 - ft_h1;
        eng_tstat(ft_u1 - ft_u0);
    }
    e.wt_ok = (u8)(new_armed && new_readable && e.handle);
    e.wt_stamp = new_st;
    e.icon_atlas = (u8)s_upload_atlas;
    e.icon_gen = s_icon_gen;
    e.modded = (u8)s_upload_modded;
    s_slot_hash = e.pack_content_hash;
    if (trace_upload) ps3_ft_span(PS3_FT_TEXUP, 0, span >> 10, evicted ? 2u : 0u, ft_u0, ft_u1);
    /* PS3RECOMP_ENG_TEXLOG=1: one line per texture the engine creates (guest
     * location/offset, format byte, size, levels, pitch, cube, crossbar) and
     * the backend handle it got, so a pass log's tex= numbers can be read. */
    { static int on = -1; if (on < 0) on = getenv("PS3RECOMP_ENG_TEXLOG") ? 1 : 0;
      if (on) fprintf(stderr, "[rsx texlog] h%u <- loc %u off 0x%08X fmt 0x%02X %ux%u mips %u pitch %u cube %d remap 0x%04X span %u\n",
                      e.handle, location, offset, fmt, w, h, levels, pitch, cube, remap, span); }
    if (e.handle && evicted) g.be->texture_release(g.be->user, evicted);
    if (e.handle || !evicted) {
        if (!appended) eng_tidx_remove(index);   /* the old key, still in the slot */
        if (!appended) { g.textures[index].handle = 0; eng_tex_account(&g.textures[index]); }   /* (lowend) */
        g.textures[index] = e;
        eng_tex_account(&g.textures[index]);     /* (lowend) e.acct is 0 */
        eng_tidx_insert(index);
    }
    return e.handle;
}

/* SET_TEXTURE_FILTER's min field is [18:16] (1 NEAREST, 2 LINEAR, then 3..6,
 * the four combinations of a nearest/linear minification with a
 * nearest/linear mip filter) and mag [26:24]; SET_TEXTURE_CONTROL0 carries
 * max LOD at [18:7] and min LOD at [30:19], both 4.8 fixed point. RSX's LOD
 * bias, SET_TEXTURE_FILTER [12:0], is not applied: the reference engine
 * leaves it at zero too. */
/* SET_TEXTURE_BORDER_COLOR as rsx_be_sampler_desc.border. inFAMOUS 2's sun
 * shadow maps (DEPTH24_D8 1024x1024, wrap BORDER, compare GREATER) set
 * 0x00FFFFFF -- depth 1.0 -- so a lookup outside the map compares against
 * the far plane; read as transparent black it compared against 0 instead and
 * flipped the shadow term for everything the map does not cover. */
static u8 eng_border_class(u32 format, u32 border)
{
    static int on = -1;   /* PS3RECOMP_ENG_BORDER=0: always transparent black (the old behaviour) */
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_BORDER"); on = e ? atoi(e) : 1; }
    if (!on) return 0u;
    const u32 base = format & 0x9Fu;
    if (base >= 0x90u && base <= 0x93u) {          /* DEPTH24_D8 / _FLOAT, DEPTH16 / _FLOAT */
        const u32 d = border & 0x00FFFFFFu;
        return d == 0x00FFFFFFu ? 2u : 0u;          /* 1.0 -> white (r = 1); 0 -> black */
    }
    if (border == 0x00000000u) return 0u;
    if (border == 0xFF000000u) return 1u;
    if (border == 0xFFFFFFFFu) return 2u;
    return 3u;                                      /* not expressible: edge clamp */
}

static void eng_decode_sampler(u32 filter, u32 wrap, u32 control0,
                               rsx_be_sampler_desc* out)
{
    const u32 minf = (filter >> 16) & 7u;
    const u32 magf = (filter >> 24) & 7u;
    out->min_linear  = (u8)(minf == 2 || minf == 4 || minf == 6);
    out->mag_linear  = (u8)(magf == 2);
    out->mip_present = (u8)(minf >= 3);
    out->mip_linear  = (u8)(minf == 5 || minf == 6);
    out->wrap_s = (u8)(wrap & 0xFu);
    out->wrap_t = (u8)((wrap >> 8) & 0xFu);
    out->wrap_r = (u8)((wrap >> 16) & 0xFu);
    out->min_lod = (float)((control0 >> 19) & 0xFFFu) / 256.0f;
    out->max_lod = out->mip_present ? (float)((control0 >> 7) & 0xFFFu) / 256.0f
                                    : 0.0f;
    if (out->max_lod < out->min_lod) out->max_lod = out->min_lod;
}

/* ---- pipelines ----------------------------------------------------------- */

/* (rsx5) PS3RECOMP_ENG_MISCGEN (default 1; 0 = read the registers every time). */
static int s_miscgen_on = -1;
static inline int eng_miscgen_on(void)
{
    if (__builtin_expect(s_miscgen_on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_MISCGEN");
        s_miscgen_on = !(e && *e == '0');
    }
    return s_miscgen_on;
}
static u32 eng_vtex_mask(void)
{
    /* The three fields rsx_dsp_get_vertex_texture would decode (enable =
     * CONTROL0 bit 31, width/height = IMAGE_RECT) read directly: this runs
     * twice a draw and the full decode (a memset and eleven fields per unit)
     * showed in the RSX thread's profile. */
    /* (rsx5) PS3RECOMP_ENG_MISCGEN: no vertex texture register changed since
     * the last call (g_rsx_dsp_misc_gen) -> the same mask, without the eight
     * reads of rarely written (so rarely cached) register lines. */
    static u32 m_gen, m_val;
    const u32 now = __atomic_load_n(&g_rsx_dsp_misc_gen, __ATOMIC_RELAXED);
    if (eng_miscgen_on() && m_gen == now) return m_val;
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
        const u32 base = 0x0900u + u * 0x20u;    /* NV4097_SET_VERTEX_TEXTURE_OFFSET + unit block */
        const u32 ctl0 = rsx_dsp_reg(&g.rsx, base + 0x0Cu), rect = rsx_dsp_reg(&g.rsx, base + 0x18u);
        if ((ctl0 >> 31) && (rect >> 16) && (rect & 0xFFFFu)) mask |= 1u << u;
    }
    m_gen = now; m_val = mask;
    return mask;
}

/* Units bound to a 3D texture (SET_TEXTURE_FORMAT dimension 3 with a
 * depth), declared Texture3D and sampled with three coordinates. Only when
 * the backend can create one: otherwise the first slice stays a 2D texture
 * and the program samples it in 2D, as before. */
static u32 eng_volume_mask(const rsx_dsp_texture tex[RSX_DSP_NUM_TEXTURES])
{
    if (!g.be->texture_create_3d || !g.be->texture_upload_3d) return 0;
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        const rsx_dsp_texture* t = &tex[u];
        if (t->enabled && !t->cubemap && t->dimension == 3 && t->depth > 1 && t->width && t->height)
            mask |= 1u << u;
    }
    return mask;
}

static u32 eng_cube_mask(const rsx_dsp_texture tex[RSX_DSP_NUM_TEXTURES])
{
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        const rsx_dsp_texture* t = &tex[u];
        /* A cube face is square by construction, so a non-square image
         * cannot be one; the fragment program is compiled against this mask
         * and a texturecube slot filled with a 2D texture is a validation
         * failure, not a wrong pixel. */
        if (t->enabled && t->cubemap && t->width && t->width == t->height)
            mask |= 1u << u;
    }
    return mask;
}

/* ---- program memo ------------------------------------------------------ */

/* Everything a draw derives from its programs' bytes -- the size, the input
 * and constant analyses, the pipeline-key hashes, the FP's inline constants
 * -- is a function of those bytes alone. A draw nearly always runs a program
 * an earlier draw ran, so each memo entry keeps an exact copy of the bytes it
 * was derived from: when the program's bytes compare equal the derivation is
 * reused, and any difference at all (a patched constant, a new program at the
 * same address) recomputes it. An identical prefix up to the stored size also
 * means an identical size, since the size is found by scanning those bytes
 * for the end flag. */
#define ENG_PROG_MEMO 8
/* (rsx5) PS3RECOMP_ENG_VP_MEMO (1..32, default 32; 8 = the size before): how
 * many vertex programs are kept. The city's frame cycles through more than
 * eight, so the table missed and re-analysed (size walk, copy, hash, input and
 * constant analyses) a program it had seen a moment before. A lookup compares
 * only entries at the same start, and two different programs differ in their
 * first bytes, so a bigger table costs little. */
#define ENG_VP_MEMO_MAX 32u
static u32 s_vp_cap;

typedef struct {
    u32 start, instrs;          /* instrs == 0: unused entry */
    u32 input_mask;             /* rsx_vp_analyze_inputs, 0xFFFF when unsure */
    int vpc_full;
    u32 vpc_lo, vpc_n;
    u64 hash;                   /* of the program bytes */
#ifdef __SWITCH__
    rsx_constant_plan sparse;
#endif
    u32 used;                   /* recency */
    u8 bytes[RSX_DSP_VP_INSTR * 16u];
} eng_vp_memo;

typedef struct {
    u32 loc, off, size;         /* size == 0: unused entry */
    u64 structural;             /* rsx_fp_structural_hash; 0 = will not hash */
    int constants_ok;
    u32 tex_mask;               /* rsx_fp_texture_mask */
    /* Per-program halves of the per-draw unit masks, so a draw does not walk
     * the microcode three times: the units any fetch samples
     * (rsx_fp_texture_units), and those whose fetch could decode gamma or
     * expand signs if the bound texture asks for it (the scans with every
     * unit's mask set). */
    u32 sampled_units, gamma_cand, expand_cand;
    u32 used;
    u8* bytes;
    u32 bytes_allocated;        /* PS3RECOMP_ENG_FP_MEMO_CAP: what `bytes` holds; `size` is the program's length */
    /* (rsx5) PS3RECOMP_ENG_FP_KPATCH: the 16-byte blocks that are inline
     * constant payloads (block index = byte offset / 16, in program order =
     * constants.values order), and whether a payload-only change may be
     * refreshed in place (kp_ok: no branch instruction, so every microcode
     * walk -- size, constants, structural hash, the unit masks -- splits the
     * program into the same instruction and payload blocks). */
    int kp_ok;
    u32 kp_n;
    u16* kp_blk;
    rsx_fp_constant_block constants;
} eng_fp_memo;

static eng_vp_memo s_vp_memo[ENG_VP_MEMO_MAX];
static u64 s_vp_pfx[ENG_VP_MEMO_MAX][2];   /* (rsx5) each entry's first 16 bytes (PROG_CMEMO) */
/* PS3RECOMP_ENG_VP_GEN: the entry the last lookup found, and the dispatcher's
 * vp_gen and program start it was found under. */
static eng_vp_memo* s_vpgen_memo;
static u32 s_vpgen_gen, s_vpgen_start;
static int s_vpgen_on = -1;
static void eng_vpgen_set(int id, int v) { (void)id; __atomic_store_n(&s_vpgen_on, v != 0, __ATOMIC_RELAXED); }
/* PS3RECOMP_ENG_FP_MEMO (1..64, default 8; rsx3 profile: 64 doubled eng_guest_programs): how many
 * fragment programs are kept. A heavy frame runs far more than eight, so the
 * old table missed and re-analysed (copy, structural hash, constants, three
 * microcode walks) on many draws. The lookup scans compact key arrays, not the
 * 32 KB entries. */
/* (rsx5) PS3RECOMP_ENG_FP_KPATCH=1 (default 0 = the memo as before; MEASURED
 * NO GAIN in the city: only ~15 of its ~170 misses a frame are such patches --
 * the rest are programs uploaded anew -- and the extra lookup passes and scans
 * cost more, RSX drain 7.86 -> 8.04 ms/frame; kept for other scenes):
 * inFAMOUS 2 patches the inline constants of a fragment program in place
 * between draws (same address, same microcode, other constant values). Such a
 * draw missed the memo and re-ran the whole analysis -- a 32 KB clear in
 * rsx_fp_collect_constants, the structural hash a byte at a time, four more
 * microcode walks; the memo's misses were ~9% of the RSX thread in the city
 * dock view -- and every patched copy took another slot. Now an entry
 * whose instruction blocks are unchanged takes the new constant values in
 * place (everything else the memo derives depends on the instruction blocks
 * alone) when no entry matches exactly, so a program has one entry however
 * its constants move. (Measured and dropped: one entry per ADDRESS -- the
 * city puts several programs at one address in turn -- and a 128-entry memo,
 * whose misses each cleared a cold 32 KB block: both slower than before.) */
#define ENG_FP_MEMO_MAX 64u
static int s_fp_kpatch = -1;
static u8 s_fp_hint[256];                       /* (kpatch) key hash -> slot + 1 */
static eng_fp_memo s_fp_memo[ENG_FP_MEMO_MAX];
static u64 s_fp_key[ENG_FP_MEMO_MAX];           /* loc << 32 | off */
static u32 s_fp_sz[ENG_FP_MEMO_MAX];            /* 0: unused */
static u32 s_fp_use[ENG_FP_MEMO_MAX];           /* recency */
static u32 s_fp_cap;
static u32 s_memo_clock;
static u64 ds_memo_hit[2], ds_memo_miss[2];     /* drawstats: vp, fp */

static u64 eng_fnv1a(const void* data, u32 n, u64 hash);

/* (rsx5, PS3RECOMP_ENG_FP_KPATCH) Find the inline-constant payload blocks of
 * a freshly analysed entry (its bytes = the program). The walk is
 * rsx_fp_collect_constants' (an instruction with a CONST source -- register
 * type 2 in DWORD1..3 -- pulls the next 16 bytes in as its payload; DWORD0
 * bit 0 ends the program); the unit-mask walks also skip a payload only when
 * DWORD2 bit 31 (a branch) is clear, so a program with a branch is left to
 * the full analysis. kp_ok only when the walk ends exactly at the analysed
 * size with one payload per collected constant. */
static void eng_fp_kp_scan(eng_fp_memo* m)
{
    m->kp_ok = 0; m->kp_n = 0;
    if (!m->constants_ok || !m->structural || !m->bytes) return;
    const u8* p = m->bytes;
    const u32 size = m->size, cap = m->constants.count;
    if (cap) {
        u16* b = (u16*)realloc(m->kp_blk, cap * sizeof(u16));
        if (!b) return;
        m->kp_blk = b;
    }
    u32 n = 0;
    for (u32 off = 0; off + 16u <= size;) {
        const u32 w0 = rsx_fp_read_word(p + off), w1 = rsx_fp_read_word(p + off + 4),
                  w2 = rsx_fp_read_word(p + off + 8), w3 = rsx_fp_read_word(p + off + 12);
        if (w2 >> 31) return;
        off += 16u;
        if ((w1 & 3u) == 2u || (w2 & 3u) == 2u || (w3 & 3u) == 2u) {
            if (off + 16u > size || n >= cap || off / 16u > 0xFFFFu) return;
            m->kp_blk[n++] = (u16)(off / 16u);
            off += 16u;
        }
        if (w0 & 1u) {
            if (off == size && n == cap) { m->kp_n = n; m->kp_ok = 1; }
            return;
        }
    }
}
/* The entry's program again, at `uc` (m->size bytes): if every block that is
 * not a constant payload is unchanged, take the payloads' new values (as
 * rsx_fp_collect_constants reads them) into the entry and its bytes, and say
 * yes; else no (a different program: the full analysis). */
static int eng_fp_kp_refresh(eng_fp_memo* m, const u8* uc)
{
    if (!m->kp_ok) return 0;
    const u32 nb = m->size / 16u;
    u32 k = 0;
    for (u32 b = 0; b < nb; b++) {
        if (k < m->kp_n && m->kp_blk[k] == b) { k++; continue; }
        u64 a0, a1, b0, b1;
        memcpy(&a0, m->bytes + b * 16u, 8); memcpy(&a1, m->bytes + b * 16u + 8u, 8);
        memcpy(&b0, uc + b * 16u, 8);       memcpy(&b1, uc + b * 16u + 8u, 8);
        if ((a0 ^ b0) | (a1 ^ b1)) return 0;
    }
    for (k = 0; k < m->kp_n; k++) {
        const u32 o = (u32)m->kp_blk[k] * 16u;
        u8 t[16];
        memcpy(t, uc + o, 16);              /* one read: the values and the memo bytes agree */
        if (!memcmp(m->bytes + o, t, 16)) continue;
        rsx_fp_read_constant_vec4(t, m->constants.values[k]);
        memcpy(m->bytes + o, t, 16);
    }
    return 1;
}

/* (rsx5) PS3RECOMP_ENG_PROG_CMEMO (default 1; 0 = as before): programs
 * analysed before are remembered by CONTENT, not by where they sit. The city
 * frame re-uploads its fragment and vertex programs (drawstats: ~170 + ~110
 * memo misses a frame), so the address-keyed memos miss on bytes they have
 * analysed many times -- each fragment miss a 32 KB clear, the structural hash
 * a byte at a time and five microcode walks. A miss now hashes the program's
 * bytes (eng_khash), and a table entry with the same hash, length and bytes
 * (compared in full) hands over its analysis -- which depends on those bytes
 * alone. Also, with it: the constant collection's own walk without its 32 KB
 * clear (every reader stops at count), and the vertex memo's scan tests a
 * 16-byte prefix kept beside each entry before comparing the program.
 * PS3RECOMP_ENG_PROG_STATS=1: every 600 frames, the misses, the content hits,
 * and how many misses were bytes ever analysed before (an exact set). */
static int s_cmemo_on = -1;
static inline int eng_cmemo_on(void)
{
    if (__builtin_expect(s_cmemo_on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_PROG_CMEMO");
        s_cmemo_on = !(e && *e == '0');
    }
    return s_cmemo_on;
}
#define ENG_FPC_SIZE 256u
typedef struct {
    u64 h; u32 size;                /* size 0: empty */
    u8* bytes;
    u64 structural; int constants_ok;
    u32 tex_mask, sampled_units, gamma_cand, expand_cand;
    u32 nconst, vcap; u32 (*vals)[4];
    u32 bytes_allocated, vals_allocated;    /* PS3RECOMP_ENG_FP_MEMO_CAP: what `bytes` and `vals` hold */
} eng_fpc_entry;
static eng_fpc_entry s_fpc[ENG_FPC_SIZE];
#include "eng_fp_memo_cap.inc"      /* PS3RECOMP_ENG_FP_MEMO_CAP: the memo's program copies keep their allocation */
#define ENG_VPC_SIZE 128u
typedef struct {
    u64 h; u32 instrs, cap;         /* instrs 0: empty; cap: instructions bytes holds */
    u8* bytes;
    u32 input_mask; int vpc_full; u32 vpc_lo, vpc_n;
#ifdef __SWITCH__
    rsx_constant_plan sparse;
#endif
    u64 hash;
} eng_vpc_entry;
static eng_vpc_entry s_vpc[ENG_VPC_SIZE];
static u64 s_fpc_hits, s_fpc_misses, s_vpc_hits, s_vpc_misses;
/* PS3RECOMP_ENG_PROG_STATS: per kind (0 vp, 1 fp) an exact set of every
 * program content ever missed on, and how many misses found theirs in it. */
static int s_pstats_on = -1;
static u64* s_pstats_set[2];
static u64 s_pstats_n[2], s_pstats_dup[2], s_pstats_full[2];
#define ENG_PSTATS_SET (1u << 16)
static void eng_prog_stats_note(int kind, u64 h)
{
    if (__builtin_expect(s_pstats_on < 0, 0)) s_pstats_on = getenv("PS3RECOMP_ENG_PROG_STATS") ? 1 : 0;
    if (!s_pstats_on) return;
    if (!s_pstats_set[kind]) s_pstats_set[kind] = (u64*)calloc(ENG_PSTATS_SET, sizeof(u64));
    u64* set = s_pstats_set[kind];
    if (!set) return;
    s_pstats_n[kind]++;
    if (!h) h = 1;
    u32 p = (u32)((h * 0x9E3779B97F4A7C15ull) >> 48);
    for (u32 k = 0; k < ENG_PSTATS_SET; k++, p = (p + 1u) & (ENG_PSTATS_SET - 1u)) {
        if (set[p] == h) { s_pstats_dup[kind]++; return; }
        if (!set[p]) { set[p] = h; return; }
    }
    s_pstats_full[kind]++;
}
static void eng_prog_stats_frame(void)
{
    static u32 last = ~0u;
    if (s_pstats_on <= 0 || g.frames / 600u == last) return;
    if (last != ~0u)
        fprintf(stderr, "[progstats] frames %u..%u: fp misses %llu (%llu bytes seen before), content hits %llu of %llu; "
                        "vp misses %llu (%llu seen before), content hits %llu of %llu%s\n",
                last * 600u, g.frames, (unsigned long long)s_pstats_n[1], (unsigned long long)s_pstats_dup[1],
                (unsigned long long)s_fpc_hits, (unsigned long long)(s_fpc_hits + s_fpc_misses),
                (unsigned long long)s_pstats_n[0], (unsigned long long)s_pstats_dup[0],
                (unsigned long long)s_vpc_hits, (unsigned long long)(s_vpc_hits + s_vpc_misses),
                (s_pstats_full[0] || s_pstats_full[1]) ? " (set full)" : "");
    last = g.frames / 600u;
    s_pstats_n[0] = s_pstats_n[1] = s_pstats_dup[0] = s_pstats_dup[1] = 0;
    s_fpc_hits = s_fpc_misses = s_vpc_hits = s_vpc_misses = 0;
}
/* rsx_fp_collect_constants without its clear of the whole 32 KB block: the
 * same walk and values; past `count` the block keeps older values, which no
 * reader looks at (g.fp_cb copies count rows; the pipeline compares count). */
static int eng_fp_collect_lean(const u8* ucode, u32 max_bytes, rsx_fp_constant_block* out)
{
    out->count = 0;
    u32 off = 0;
    while (off + 16u <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off), w1 = rsx_fp_read_word(ucode + off + 4),
                  w2 = rsx_fp_read_word(ucode + off + 8), w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16u;
        if ((w1 & 3u) == 2u || (w2 & 3u) == 2u || (w3 & 3u) == 2u) {
            if (off + 16u > max_bytes || out->count >= RSX_FP_MAX_INLINE_CONSTANTS) return -1;
            rsx_fp_read_constant_vec4(ucode + off, out->values[out->count]);
            out->count++;
            off += 16u;
        }
        if (w0 & 1u) return (int)out->count;
    }
    return -1;
}

static u32 eng_memo_victim_vp(void)
{
    u32 v = 0;
    for (u32 i = 1; i < s_vp_cap; i++)
        if (s_vp_memo[i].used < s_vp_memo[v].used) v = i;
    return v;
}

/* The resident vertex program's memo entry, or NULL when there is none. */
static const eng_vp_memo* eng_vp_current(void)
{
    const u32 start = rsx_dsp_vp_start(&g.rsx);
    if (start >= RSX_DSP_VP_INSTR) return NULL;
    const u8* uc = (const u8*)(g.rsx.vp + start * 4);
    /* PS3RECOMP_ENG_VP_GEN (live): no word of the transform program has
     * changed since the last lookup (the dispatcher's vp_gen) and the start
     * is the same, so the entry that matched then still matches -- without
     * comparing up to 8 KB of microcode a draw. 0 = always compare. */
    if (__builtin_expect(s_vpgen_on < 0, 0)) ps3_toggle_watch(PS3T_ENG_VP_GEN, eng_vpgen_set);
    if (s_vpgen_on && s_vpgen_memo && s_vpgen_gen == g.rsx.vp_gen && s_vpgen_start == start &&
        s_vpgen_memo->instrs && s_vpgen_memo->start == start) {
        s_vpgen_memo->used = ++s_memo_clock;
        ds_memo_hit[0]++;
        return s_vpgen_memo;
    }
    s_vpgen_memo = NULL;
    if (__builtin_expect(!s_vp_cap, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_VP_MEMO");
        const long n = e ? strtol(e, NULL, 10) : (long)ENG_VP_MEMO_MAX;
        s_vp_cap = n < 1 ? 1u : n > (long)ENG_VP_MEMO_MAX ? ENG_VP_MEMO_MAX : (u32)n;
    }
    /* (rsx5, PS3RECOMP_ENG_PROG_CMEMO) the first 16 bytes, kept beside each
     * entry (s_vp_pfx), before the entry's own 8 KB copy is touched */
    const int cm = eng_cmemo_on();
    u64 pf0 = 0, pf1 = 0;
    if (cm) { memcpy(&pf0, uc, 8); memcpy(&pf1, uc + 8, 8); }
    for (u32 i = 0; i < s_vp_cap; i++) {
        eng_vp_memo* m = &s_vp_memo[i];
        if (cm && (s_vp_pfx[i][0] != pf0 || s_vp_pfx[i][1] != pf1)) continue;
        if (m->instrs && m->start == start && !memcmp(m->bytes, uc, m->instrs * 16u)) {
            m->used = ++s_memo_clock;
            ds_memo_hit[0]++;
            s_vpgen_memo = m; s_vpgen_gen = g.rsx.vp_gen; s_vpgen_start = start;
            return m;
        }
    }
    ds_memo_miss[0]++;
    const u32 instrs = rsx_vp_program_size_instrs(uc, (RSX_DSP_VP_INSTR - start) * 16u);
    if (!instrs) return NULL;
    const u32 vi = eng_memo_victim_vp();
    eng_vp_memo* m = &s_vp_memo[vi];
    m->start = start;
    m->instrs = instrs;
    memcpy(m->bytes, uc, instrs * 16u);
    m->used = ++s_memo_clock;
    memcpy(&s_vp_pfx[vi][0], m->bytes, 8); memcpy(&s_vp_pfx[vi][1], m->bytes + 8, 8);
    /* (rsx5) PS3RECOMP_ENG_PROG_CMEMO: these bytes analysed before (at any
     * start) -- the hash, input mask and constant range are theirs alone. */
    eng_vpc_entry* ce = NULL;
    u64 ch = 0;
    if (cm) {
        uc = m->bytes;                      /* hash, compare and analyse the one copy */
        ch = eng_khash(uc, instrs * 16u, 0xBB67AE8584CAA73Bull);
        eng_prog_stats_note(0, ch ^ instrs);
        ce = &s_vpc[(u32)(ch >> 40) & (ENG_VPC_SIZE - 1u)];
        if (ce->instrs == instrs && ce->h == ch && ce->bytes && !memcmp(ce->bytes, uc, instrs * 16u)) {
            m->hash = ce->hash;
            m->input_mask = ce->input_mask;
            m->vpc_full = ce->vpc_full; m->vpc_lo = ce->vpc_lo; m->vpc_n = ce->vpc_n;
#ifdef __SWITCH__
            m->sparse = ce->sparse;
#endif
            s_vpc_hits++;
            s_vpgen_memo = m; s_vpgen_gen = g.rsx.vp_gen; s_vpgen_start = start;
            return m;
        }
    }
    /* (rsx5, PS3RECOMP_ENG_FASTKEY) only the pipeline key reads it */
    m->hash = eng_fastkey_on() ? eng_khash(uc, instrs * 16u, 1469598103934665603ull)
                               : eng_fnv1a(uc, instrs * 16u, 1469598103934665603ull);

    m->input_mask = 0xFFFFu;
    rsx_vp_input_analysis analysis = { 0xFFFFu, 0 };
    if (rsx_vp_analyze_inputs(uc, instrs * 16u, &analysis) == (int)instrs &&
        analysis.exact && analysis.input_mask)
        m->input_mask = analysis.input_mask;
    m->vpc_full = 1;
    m->vpc_lo = m->vpc_n = 0;
#ifdef __SWITCH__
    memset(&m->sparse, 0, sizeof m->sparse);
#endif
    rsx_vp_const_usage cu;
    if (rsx_vp_analyze_constants(uc, instrs * 16u, &cu) >= 0 && cu.valid && !cu.relative) {
        m->vpc_full = 0;
        m->vpc_lo = cu.lo <= cu.hi ? cu.lo : 0;
        m->vpc_n = cu.lo <= cu.hi ? cu.hi - cu.lo + 1u : 0;
#ifdef __SWITCH__
        m->sparse = cu.sparse;
#endif
    }
    if (ce) {                               /* remembered for the next load of these bytes */
        u8* cb = ce->bytes;
        if (!cb || ce->cap < instrs) {
            cb = (u8*)realloc(ce->bytes, instrs * 16u);
            if (cb) { ce->bytes = cb; ce->cap = instrs; }
        }
        if (cb && ce->cap >= instrs) {
            memcpy(ce->bytes, uc, instrs * 16u);
            ce->h = ch; ce->instrs = instrs; ce->hash = m->hash;
            ce->input_mask = m->input_mask;
            ce->vpc_full = m->vpc_full; ce->vpc_lo = m->vpc_lo; ce->vpc_n = m->vpc_n;
#ifdef __SWITCH__
            ce->sparse = m->sparse;
#endif
        } else ce->instrs = 0;
        s_vpc_misses++;
    }
    s_vpgen_memo = m; s_vpgen_gen = g.rsx.vp_gen; s_vpgen_start = start;
    return m;
}

/* The bound fragment program's memo entry, or NULL when there is none (no
 * program, unmapped, or no end flag within ENG_FP_MAX_BYTES). */
static const eng_fp_memo* eng_fp_current(void)
{
    /* A zero SET_SHADER_PROGRAM is "none", not "the program at offset 0": the
     * register carries the location in its low two bits, so a real program can
     * never read back as zero. */
    if (!rsx_dsp_reg(&g.rsx, 0x08E4)) return NULL;
    u32 loc = 0;
    const u32 off = rsx_dsp_fragment_program(&g.rsx, &loc);
    if (__builtin_expect(!s_fp_cap, 0)) {
        const char* k = getenv("PS3RECOMP_ENG_FP_KPATCH");
        s_fp_kpatch = k && *k == '1';   /* default off: measured no gain (see above) */
        const char* e = getenv("PS3RECOMP_ENG_FP_MEMO");
        /* rsx3: 64 measured WORSE without kpatch (same-address programs with
         * patched constants piled up and were all compared). rsx5: 128 with
         * kpatch was worse too -- the misses stayed (new programs every frame)
         * and each one cleared a cold 32 KB constant block -- so 8 either way. */
        const long n = e ? strtol(e, NULL, 10) : 8L;
        s_fp_cap = n < 1 ? 1u : n > (long)ENG_FP_MEMO_MAX ? ENG_FP_MEMO_MAX : (u32)n;
        fprintf(stderr, "[rsx engine] fragment program memo: %u entries, constant refresh in place %s (PS3RECOMP_ENG_FP_KPATCH)\n",
                s_fp_cap, s_fp_kpatch ? "on" : "off");
    }
    const u64 key = ((u64)loc << 32) | off;
    if (s_fp_kpatch) {
        /* An address can hold several programs in turn (each keeps its own
         * entry, as before); a program whose constants alone changed is
         * refreshed in place instead of taking another entry. First the entry
         * the address hit last, then every entry of the address exactly, then
         * a constant refresh of one of them. */
        const u32 h = (u32)((key * 0x9E3779B97F4A7C15ull) >> 56);
        const u32 hs = s_fp_hint[h];
        const u32 first = (hs && hs <= s_fp_cap && s_fp_sz[hs - 1] && s_fp_key[hs - 1] == key) ? hs - 1u : ~0u;
        /* order: `first` exactly; the others exactly; `first` refreshed; the others refreshed */
        for (int pass = 0; pass < 4; pass++) {
            const int refresh = pass >= 2, only_first = !(pass & 1);
            if (only_first && first == ~0u) continue;
            for (u32 i = only_first ? first : 0u; i < s_fp_cap; i++) {
                if (!only_first && i == first) continue;
                if (s_fp_sz[i] && s_fp_key[i] == key) {
                    eng_fp_memo* m = &s_fp_memo[i];
                    const u8* uc = eng_guest_ptr(NULL, loc, off, m->size);
                    if (uc && (refresh ? eng_fp_kp_refresh(m, uc) : !memcmp(m->bytes, uc, m->size))) {
                        s_fp_use[i] = m->used = ++s_memo_clock;
                        s_fp_hint[h] = (u8)(i + 1);
                        ds_memo_hit[1]++;
                        return m;
                    }
                }
                if (only_first) break;
            }
        }
    } else
    for (u32 i = 0; i < s_fp_cap; i++) {
        if (!s_fp_sz[i] || s_fp_key[i] != key) continue;
        eng_fp_memo* m = &s_fp_memo[i];
        const u8* uc = eng_guest_ptr(NULL, loc, off, m->size);
        if (uc && !memcmp(m->bytes, uc, m->size)) {
            s_fp_use[i] = m->used = ++s_memo_clock;
            ds_memo_hit[1]++;
            return m;
        }
    }
    ds_memo_miss[1]++;
    const u8* uc = eng_guest_ptr(NULL, loc, off, 16);
    u32 size = uc ? rsx_fp_program_size(uc, ENG_FP_MAX_BYTES) : 0;
    if (size) uc = eng_guest_ptr(NULL, loc, off, size);
    if (!uc || !size) return NULL;

    u32 v = 0;
    for (u32 i = 1; i < s_fp_cap; i++)
        if (s_fp_use[i] < s_fp_use[v]) v = i;
    eng_fp_memo* m = &s_fp_memo[v];
    u8* copy = (m->bytes && m->size == size) ? m->bytes : (u8*)eng_fp_memo_copy_storage(m, size);
    if (!copy) return NULL;
    m->bytes = copy;
    memcpy(m->bytes, uc, size);
    m->loc = loc;
    m->off = off;
    m->size = size;
    m->used = ++s_memo_clock;
    s_fp_key[v] = key; s_fp_sz[v] = size; s_fp_use[v] = m->used;
    /* (rsx5) PS3RECOMP_ENG_PROG_CMEMO: the same program bytes analysed before
     * (at any address) -- take that analysis. Everything below is a function
     * of the `size` bytes alone; the entry's copy is compared in full. */
    eng_fpc_entry* ce = NULL;
    u64 ch = 0;
    if (eng_cmemo_on()) {
        uc = m->bytes;                      /* hash, compare and analyse the one copy */
        ch = eng_khash(uc, size, 0x6A09E667F3BCC909ull);
        eng_prog_stats_note(1, ch ^ size);
        ce = &s_fpc[(u32)(ch >> 40) & (ENG_FPC_SIZE - 1u)];
        if (ce->size == size && ce->h == ch && ce->bytes && !memcmp(ce->bytes, uc, size)) {
            m->structural = ce->structural;
            m->constants_ok = ce->constants_ok;
            m->constants.count = ce->nconst;
            if (ce->nconst) memcpy(m->constants.values, ce->vals, (size_t)ce->nconst * 16u);
            m->tex_mask = ce->tex_mask;
            m->sampled_units = ce->sampled_units;
            m->gamma_cand = ce->gamma_cand;
            m->expand_cand = ce->expand_cand;
            s_fpc_hits++;
            m->kp_ok = 0; m->kp_n = 0;
            if (s_fp_kpatch) {
                eng_fp_kp_scan(m);
                s_fp_hint[(u32)((key * 0x9E3779B97F4A7C15ull) >> 56)] = (u8)(v + 1);
            }
            return m;
        }
    }
    m->structural = rsx_fp_structural_hash(uc, size, 1469598103934665603ull);
    m->constants.count = 0;
    /* (rsx-vtx) PS3RECOMP_ENG_FPK_LEAN (default 1; 0 = clear the whole 32 KB
     * block first, as before): a memo miss (new or re-uploaded program, ~170
     * a city frame) cleared 32 KB it never reads past count. (merge) rsx-par's
     * content memo made the same cut on its own (eng_fp_collect_lean, kept for
     * FPK_LEAN=0 with a content-memo entry): the two walks give the same values. */
    static int fpk_lean = -1;
    if (fpk_lean < 0) { const char* le = getenv("PS3RECOMP_ENG_FPK_LEAN"); fpk_lean = !(le && *le == '0'); }
    m->constants_ok = (fpk_lean ? rsx_fp_collect_constants_lean(uc, size, &m->constants)
                       : ce     ? eng_fp_collect_lean(uc, size, &m->constants)
                                : rsx_fp_collect_constants(uc, size, &m->constants)) >= 0;
    m->tex_mask = rsx_fp_texture_mask(uc, size);
    static const u8 all[RSX_DSP_NUM_TEXTURES] = { 1,1,1,1, 1,1,1,1, 1,1,1,1, 1,1,1,1 };
    m->sampled_units = rsx_fp_texture_units(uc, size);
    m->gamma_cand = rsx_fp_texture_gamma_units(uc, size, all);
    m->expand_cand = rsx_fp_texture_expand_units(uc, size, all);
    if (ce) {                               /* remembered for the next upload of these bytes */
        const u32 nk = m->constants.count;
        u8* cb = (u8*)eng_fpc_bytes_storage(ce, size);
        if (cb) ce->bytes = cb;
        u32 (*cv)[4] = ce->vals;
        if (cb && nk > ce->vcap) {
            cv = (u32 (*)[4])eng_fpc_values_storage(ce, nk);
            if (cv) { ce->vals = cv; ce->vcap = nk; }
        }
        if (cb && (!nk || (cv && nk <= ce->vcap))) {
            memcpy(ce->bytes, uc, size);
            if (nk) memcpy(ce->vals, m->constants.values, (size_t)nk * 16u);
            ce->h = ch; ce->size = size; ce->nconst = nk;
            ce->structural = m->structural; ce->constants_ok = m->constants_ok;
            ce->tex_mask = m->tex_mask; ce->sampled_units = m->sampled_units;
            ce->gamma_cand = m->gamma_cand; ce->expand_cand = m->expand_cand;
        } else ce->size = 0;
        s_fpc_misses++;
    }
    m->kp_ok = 0; m->kp_n = 0;
    if (s_fp_kpatch) {
        eng_fp_kp_scan(m);
        s_fp_hint[(u32)((key * 0x9E3779B97F4A7C15ull) >> 56)] = (u8)(v + 1);
    }
    return m;
}

/* Are both of the guest's own programs resident? One answer, used by the
 * layout and by the pipeline, because they must not disagree: the built-in
 * program declares all sixteen inputs, so narrowing the layout for it would
 * leave the pipeline's vertex descriptor short of what the shader reads. */
/* sink_end bumps this per draw. The programs cannot change within one draw,
 * and a draw asks for them several times (pipeline, constants, every texture
 * unit's mask, diagnostics), each a memo scan plus a memcmp of both programs'
 * microcode: answer from the first lookup of the draw. */
static u32 s_draw_serial = 1;

static u32 s_gp_serial;
static const eng_vp_memo* s_gp_vp;
static const eng_fp_memo* s_gp_fp;
static int eng_guest_programs(const eng_vp_memo** out_vp, const eng_fp_memo** out_fp)
{
    if (s_gp_serial != s_draw_serial) {
        eng_prog_stats_frame();             /* (rsx5) PS3RECOMP_ENG_PROG_STATS */
        s_gp_vp = eng_vp_current();
        s_gp_fp = s_gp_vp ? eng_fp_current() : NULL;
        s_gp_serial = s_draw_serial;
    }
    const eng_vp_memo* vp = s_gp_vp;
    const eng_fp_memo* fp = s_gp_fp;
    if (out_vp) *out_vp = vp;
    if (out_fp) *out_fp = fp;
    return vp && fp;
}
/* (rnd1) PS3RECOMP_ENG_DELTA: this draw's programs are the last draw's (the
 * registers, the transform program and the fragment program's bytes are as
 * they were): the lookups' answer for this draw without making them. */
static void eng_guest_programs_carry(const eng_vp_memo* vp, const eng_fp_memo* fp)
{
    s_gp_vp = vp; s_gp_fp = fp;
    s_gp_serial = s_draw_serial;
}

static u64 eng_current_fp_structural(void)
{
    const eng_fp_memo* fpm = NULL;
    return eng_guest_programs(NULL, &fpm) && fpm ? fpm->structural : 0;
}

/* PS3RECOMP_ENG_TEXREG_ONCE (live): the sixteen texture units decoded from
 * the register file once per draw. sink_bind_textures and eng_pipeline_get
 * each decoded all of them, and nothing writes a register between the two.
 * 0 = each decodes its own. */
static int s_texreg_once = -1;
static int s_texgen_on = -1;   /* PS3RECOMP_ENG_TEXGEN, eng_draw_textures */
static u32 s_tex_dec_gen;      /* the texture generation the decoded units are (0: not tracked) */
static void eng_texreg_once_set(int id, int v) { (void)id; __atomic_store_n(&s_texreg_once, v != 0, __ATOMIC_RELAXED); }
/* Read-only: the decoded units themselves, not a copy (copying all sixteen
 * twice a draw was ~0.17 ms of the RSX thread a frame in the pier view). */
static const rsx_dsp_texture* eng_draw_textures(void)
{
    static u32 serial;
    static rsx_dsp_texture c[RSX_DSP_NUM_TEXTURES];
#ifdef __SWITCH__
    /* Compare the state the consumer actually sees, including bulk seeds and
     * split-walker handoffs. Guest texture contents are validated elsewhere. */
    static rsx_texture_slot_words snapshots[RSX_DSP_NUM_TEXTURES];
    static int snapshots_valid;
#endif
    if (__builtin_expect(s_texreg_once < 0, 0)) ps3_toggle_watch(PS3T_ENG_TEXREG_ONCE, eng_texreg_once_set);
    if (!__atomic_load_n(&s_texreg_once, __ATOMIC_RELAXED)) {
        for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) rsx_dsp_get_texture(&g.rsx, u, &c[u]);
#ifdef __SWITCH__
        snapshots_valid = 0;
#endif
        serial = 0;
        s_tex_dec_gen = 0;
        return c;
    }
    if (serial != s_draw_serial) {
        /* PS3RECOMP_ENG_TEXGEN (rsx3, default 1; 0 = decode every draw): only
         * when a texture register changed since the last decode. */
        static u32 gen;
        if (__builtin_expect(s_texgen_on < 0, 0)) { const char* e = getenv("PS3RECOMP_ENG_TEXGEN"); s_texgen_on = !(e && e[0] == '0'); }
        const u32 now = g_rsx_dsp_tex_gen;
        if (!s_texgen_on || !gen || gen != now) {
#ifdef __SWITCH__
            for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u)
                rsx_dsp_refresh_texture_slot(&g.rsx, u, &snapshots[u], &c[u], !(snapshots_valid & s_texgen_on));
            snapshots_valid = 1;
#else
            for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) rsx_dsp_get_texture(&g.rsx, u, &c[u]);
#endif
            gen = now;
        }
        s_tex_dec_gen = s_texgen_on ? gen : 0;
        serial = s_draw_serial;
    }
    return c;
}

/* The layout the active vertex program actually reads. An uncertain analysis
 * falls back to all sixteen registers (rsx_live_draw.c:3625-3643). */
static void eng_vertex_layout(rsx_vertex_layout_plan* layout)
{
    u32 mask = 0xFFFFu;
    const eng_vp_memo* vp = NULL;
    g.vpc_full = 1;
#ifdef __SWITCH__
    memset(&g.vpc_sparse, 0, sizeof g.vpc_sparse);
#endif
    if (eng_guest_programs(&vp, NULL)) {
        mask = vp->input_mask;
        g.vpc_full = vp->vpc_full;
        g.vpc_lo = vp->vpc_lo;
        g.vpc_n = vp->vpc_n;
#ifdef __SWITCH__
        g.vpc_sparse = vp->sparse;
#endif
    }
    rsx_vertex_layout_plan_init(layout, mask);
}

/* What a draw runs before a title has loaded programs of its own.
 *
 * The reference engine has no fallback and drops such a draw, because a title
 * always has both programs resident by the time it draws anything. A general
 * toolkit does not get to assume that: the host harness's fixed-function modes
 * are exactly this case, and so is the first frame of a title that clears and
 * flips before its first SET_TRANSFORM_PROGRAM. It is written in the same HLSL
 * shape the decompilers emit -- ATTRn inputs, the COLOR0/TEXCOORD varyings, the
 * VPConst block and the viewport epilogue -- so it goes through the one
 * pipeline_create the backend already implements rather than needing a second
 * entry point for a built-in shader.
 *
 * Vertex constant rows 0..3 are the transform when the guest programmed them
 * and identity when it did not: an all-zero matrix would collapse every vertex
 * onto the origin. */
static const char* const kEngFixedVS =
"struct VSInput {\n"
"    float4 a0:ATTR0;  float4 a1:ATTR1;  float4 a2:ATTR2;  float4 a3:ATTR3;\n"
"    float4 a4:ATTR4;  float4 a5:ATTR5;  float4 a6:ATTR6;  float4 a7:ATTR7;\n"
"    float4 a8:ATTR8;  float4 a9:ATTR9;  float4 a10:ATTR10; float4 a11:ATTR11;\n"
"    float4 a12:ATTR12; float4 a13:ATTR13; float4 a14:ATTR14; float4 a15:ATTR15;\n"
"};\n"
"struct VSOutput {\n"
"    float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1;\n"
"    float4 fog:FOG;\n"
"    float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
"    float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7;\n"
"    float4 t8:TEXCOORD8; float4 t9:TEXCOORD9;\n"
"};\n"
"cbuffer VPConst : register(b0) {\n"
"    float4 vp_c[512];\n"
"    float4 vp_posscale;\n"
"    float4 vp_posoffset;\n"
"};\n"
"VSOutput main(VSInput input) {\n"
"    float4 _p = float4(dot(vp_c[0], input.a0), dot(vp_c[1], input.a0),\n"
"                       dot(vp_c[2], input.a0), dot(vp_c[3], input.a0));\n"
"    float _m = dot(abs(vp_c[0]), 1.0) + dot(abs(vp_c[1]), 1.0)\n"
"             + dot(abs(vp_c[2]), 1.0) + dot(abs(vp_c[3]), 1.0);\n"
"    if (_m == 0.0) _p = input.a0;\n"
"    VSOutput Out;\n"
"    Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);\n"
"    Out.col0 = input.a3; Out.col1 = float4(0,0,0,1); Out.fog = (float4)0;\n"
"    Out.t0 = input.a8; Out.t1 = (float4)0; Out.t2 = (float4)0; Out.t3 = (float4)0;\n"
"    Out.t4 = (float4)0; Out.t5 = (float4)0; Out.t6 = (float4)0; Out.t7 = (float4)0;\n"
"    Out.t8 = (float4)0; Out.t9 = (float4)0;\n"
"    return Out;\n"
"}\n";

static const char* const kEngFixedPS =
"struct PSInput {\n"
"    float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
"    float4 fog : FOG;\n"
"    float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n"
"    float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7;\n"
"};\n"
"float4 main(PSInput input) : SV_TARGET { return input.col0; }\n";

/* User clip planes. NV4097_SET_USER_CLIP_PLANE_CONTROL (0x1478) holds one
 * 4-bit op per plane (bits 0..23, planes 0..5): 0 disabled, 1 ENABLE_LT, 2
 * ENABLE_GE. The vertex program writes the six distances into o[5].yzw and
 * o[6].yzw (o[5].x is fog, o[6].x the point size). As RPCS3 does
 * (fill_user_clip_data + the VP reg_table): GE keeps d >= 0 (factor +1), LT
 * keeps d <= 0 (factor -1), a disabled plane gets 0.5 so it never clips.
 * inFAMOUS 2's planar water reflection (256x256 at 0x0F6F0000) clips the
 * mirrored scene at the water plane this way; without it the riverbed and
 * everything under the surface was drawn into the reflection.
 * Returns the op per plane, two bits each (0 = no plane enabled), the form
 * rsx_vp_apply_user_clip takes. PS3RECOMP_ENG_USER_CLIP=0 ignores the
 * register (the old behaviour). */
static u32 eng_user_clip_key(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_USER_CLIP"); on = e ? atoi(e) : 1; }
    if (!on) return 0;
    static u32 m_gen, m_val;   /* (rsx5) PS3RECOMP_ENG_MISCGEN, as eng_vtex_mask */
    const u32 now = __atomic_load_n(&g_rsx_dsp_misc_gen, __ATOMIC_RELAXED);
    if (eng_miscgen_on() && m_gen == now) return m_val;
    const u32 ctl = rsx_dsp_reg(&g.rsx, 0x1478u);
    u32 key = 0;
    for (u32 p = 0; p < 6; p++) {
        const u32 op = (ctl >> (p * 4u)) & 0xFu;
        if (op == 1u || op == 2u) key |= op << (p * 2u);
    }
    m_gen = now; m_val = key;
    return key;
}

/* Drawstats split of eng_pipeline_get (defined with the rest of drawstats
 * below): programs + FP constants, key hashing, table scan. */
static u64 ds_pk_ns[3], ds_pk_scanned;
static int eng_ds_enabled(void);
static u64 eng_ds_now(void);

/* Open-addressed index over g.pipelines by key (value = entry index + 1).
 * Entries are only ever appended, so it catches up with the table when it is
 * next used; a table that shrank (shutdown, re-init) is indexed again. */
#define ENG_PIDX_SIZE (ENG_MAX_PIPELINES * 2u)
static u32 s_pidx[ENG_PIDX_SIZE];
static u32 s_pidx_n;
static int s_pidx_on = -1;
static void eng_pidx_set(int id, int v) { (void)id; __atomic_store_n(&s_pidx_on, v != 0, __ATOMIC_RELAXED); }
static inline u32 eng_pidx_slot(u64 key)
{
    key ^= key >> 33; key *= 0xFF51AFD7ED558CCDull; key ^= key >> 33;
    return (u32)key & (ENG_PIDX_SIZE - 1u);
}
static void eng_pidx_sync(void)
{
    if (s_pidx_n == g.n_pipelines) return;
    if (s_pidx_n > g.n_pipelines) { memset(s_pidx, 0, sizeof s_pidx); s_pidx_n = 0; }
    for (; s_pidx_n < g.n_pipelines; s_pidx_n++) {
        u32 p = eng_pidx_slot(g.pipelines[s_pidx_n].key);
        while (s_pidx[p]) p = (p + 1) & (ENG_PIDX_SIZE - 1u);
        s_pidx[p] = s_pidx_n + 1;
    }
}

/* The pipeline for this draw, built once per distinct key. A negative result
 * is cached too (handle 0), so a program pair that will not translate is not
 * retried on every draw of every frame. */
static u32 eng_pipeline_get(const rsx_vertex_layout_plan* layout,
                            const rsx_be_render_state* rs,
                            rsx_be_format rt_fmt, u32 rt_count, int* out_fixed)
{
    *out_fixed = 1;
    (void)eng_fastkey_on();   /* s_fastkey read below */
    const eng_vp_memo* vp = NULL;
    const eng_fp_memo* fp = NULL;
    /* No resident program pair means the built-in one; see kEngFixedVS. */
    const u64 pk0 = eng_ds_enabled() ? eng_ds_now() : 0;
    const int fixed = !eng_guest_programs(&vp, &fp);
    const u8* vp_uc = fixed ? NULL : (const u8*)(g.rsx.vp + vp->start * 4);
    const u8* fp_uc = fixed ? NULL : eng_guest_ptr(NULL, fp->loc, fp->off, fp->size);
    const u32 vp_instrs = fixed ? 0 : vp->instrs, fp_size = fixed ? 0 : fp->size;

    const u32 fp_ctrl  = rsx_dsp_shader_control(&g.rsx);
    /* Integer framebuffer sRGB output (upstream PR #304, ported): a nonzero
     * SET_SHADER_PACKER asks the ROP for linear-to-sRGB on 8-bit colour
     * targets written from the half register file. */
    const u32 srgb_output = !fixed && rsx_fp_srgb_output_enabled(
        rsx_dsp_reg(&g.rsx, 0x1FECu), fp_ctrl, rs->alpha_ref_format & 0x1Fu);
    { static int said = 0;
      if (srgb_output && !said) { said = 1;
          fprintf(stderr, "[rsx engine] sRGB framebuffer output in use (packer=0x%X, fmt=0x%X)\n",
                  rsx_dsp_reg(&g.rsx, 0x1FECu), rs->alpha_ref_format & 0x1Fu); } }
    /* Every unit decoded once for the masks below (they took five decodes
     * of all sixteen units and three microcode walks per draw). */
    const rsx_dsp_texture* tex = eng_draw_textures();
    const u32 vtex_mask = eng_vtex_mask();
    /* (rsx3) PS3RECOMP_ENG_TEXGEN: everything below is a function of the
     * decoded units, the fragment program's analyses and the shadow switches
     * alone -- reused while none of them changed (no texture register write
     * since the decode, same program memo, same switch epoch). ~3% of the RSX
     * thread a draw in the city. */
    static struct {
        int valid; u32 gen, epoch; const eng_fp_memo* fp; u64 fps; u32 gc, ec, su;
        u32 cube, vol, gamma_units, expand_units, shadow_mask;
        u8 gm[RSX_DSP_NUM_TEXTURES], em[RSX_DSP_NUM_TEXTURES];
        rsx_fp_shadow_desc sh[RSX_DSP_NUM_TEXTURES];
    } dm;
    { static int watched; if (!watched) { watched = 1; ps3_toggle_watch(PS3T_ENG_SHADOW_CMP, eng_shadow_cmp_set);
                                          ps3_toggle_watch(PS3T_ENG_SHADOW_D24, eng_shadow_d24_set); } }
    const int dm_hit = s_texgen_on > 0 && s_tex_dec_gen && dm.valid && dm.gen == s_tex_dec_gen &&
                       dm.epoch == __atomic_load_n(&s_shadow_epoch, __ATOMIC_RELAXED) && dm.fp == fp &&
                       (fixed || (dm.fps == fp->structural && dm.gc == fp->gamma_cand &&
                                  dm.ec == fp->expand_cand && dm.su == fp->sampled_units));
    s_dlx_pk[0]++; s_dlx_pk[1] += (u64)(dm_hit != 0);   /* (fastdraw) */
    u32 cube_mask, vol_mask, gamma_units = 0, expand_units = 0, shadow_mask = 0;
    u8 gamma_masks[RSX_DSP_NUM_TEXTURES] = {0};
    u8 expand_masks[RSX_DSP_NUM_TEXTURES] = {0};
    rsx_fp_shadow_desc shadow[RSX_DSP_NUM_TEXTURES] = {{0}};
    if (dm_hit) {
        cube_mask = dm.cube; vol_mask = dm.vol;
        gamma_units = dm.gamma_units; expand_units = dm.expand_units; shadow_mask = dm.shadow_mask;
        memcpy(gamma_masks, dm.gm, sizeof gamma_masks);
        memcpy(expand_masks, dm.em, sizeof expand_masks);
        memcpy(shadow, dm.sh, sizeof shadow);
    } else {
    const u32 dm_epoch = __atomic_load_n(&s_shadow_epoch, __ATOMIC_RELAXED);
    cube_mask = eng_cube_mask(tex);
    vol_mask = eng_volume_mask(tex);
    /* Texture input gamma (upstream PR #305, ported): TEXTURE_ADDRESS bits
     * 20..23 ask for sRGB-to-linear on the sampled lanes. Only units the
     * program actually fetches through count, so an idle unit's state does
     * not fork the pipeline. */
    /* Texture sign expansion: SET_TEXTURE_ADDRESS's UNSIGNED_REMAP_BIASED
     * asks that every fetch come back re-centred to -1..1 (EXP_TEX fetches
     * as x*2-1). inFAMOUS 2's deferred composite reads its normals G-buffer
     * that way. Same rule as gamma: only units the program samples count. */
    if (!fixed) for (u32 pending = (fp->gamma_cand | fp->expand_cand) &
                                  ((1u << RSX_DSP_NUM_TEXTURES) - 1u);
                    pending; pending &= pending - 1u) {
        const u32 u = (u32)__builtin_ctz(pending);
        const u32 unit_bit = 1u << u;
        const rsx_dsp_texture* t = &tex[u];
        if (!t->enabled) continue;
        if (fp->gamma_cand & unit_bit)
            gamma_masks[u] = rsx_texture_gamma_mask(t->format, t->remap, t->filter, t->wrap);
        if (gamma_masks[u]) gamma_units |= unit_bit;
        if (fp->expand_cand & unit_bit)
            expand_masks[u] = rsx_texture_expand_mask(t->format, t->remap, t->filter, t->wrap);
        if (expand_masks[u]) expand_units |= unit_bit;
    }
    /* Depth textures with comparison enabled return visibility, not raw
     * depth (upstream PR #302, adapted: this engine has no UN-unit scaling). */
    const u32 sampled_units = fixed ? 0 : fp->sampled_units;
    for (u32 pending = sampled_units & ((1u << RSX_DSP_NUM_TEXTURES) - 1u);
         pending; pending &= pending - 1u) {
        const u32 u = (u32)__builtin_ctz(pending);
        const rsx_dsp_texture* t = &tex[u];
        rsx_fp_shadow_desc_from_texture(&shadow[u], t->format, t->dimension,
            t->cubemap, t->mipmaps, t->filter, t->wrap, t->control0);
        if (shadow[u].enabled) shadow_mask |= 1u << u;
    }
    if (s_texgen_on > 0 && s_tex_dec_gen) {
        dm.valid = 1; dm.gen = s_tex_dec_gen; dm.epoch = dm_epoch; dm.fp = fp;
        dm.fps = fixed ? 0 : fp->structural; dm.gc = fixed ? 0 : fp->gamma_cand;
        dm.ec = fixed ? 0 : fp->expand_cand; dm.su = fixed ? 0 : fp->sampled_units;
        dm.cube = cube_mask; dm.vol = vol_mask; dm.gamma_units = gamma_units;
        dm.expand_units = expand_units; dm.shadow_mask = shadow_mask;
        memcpy(dm.gm, gamma_masks, sizeof dm.gm); memcpy(dm.em, expand_masks, sizeof dm.em);
        memcpy(dm.sh, shadow, sizeof dm.sh);
    }
    }
    { static int said = 0;
      if (expand_units && !said) { said = 1;
          fprintf(stderr, "[rsx engine] texture sign expansion in use (units 0x%X)\n", expand_units); } }
    { static int said = 0;
      if (gamma_units && !said) { said = 1;
          fprintf(stderr, "[rsx engine] texture gamma decode in use (units 0x%X)\n", gamma_units); } }

    static const rsx_fp_constant_block no_constants;
    g.fp_constants = fixed ? &no_constants : &fp->constants;
    if (!fixed && (!fp->constants_ok || !fp_uc)) return 0;

    /* Identity: the vertex program's own bytes, the fragment program's
     * STRUCTURE (its inline constants are hoisted into the buffered block, so
     * a constant change must not be a new pipeline), the export-width bit of
     * SHADER_CONTROL, the cube and vertex-texture masks, the input layout,
     * and the structural render state. */
    const u64 pk1 = pk0 ? eng_ds_now() : 0;
    /* Consecutive draws nearly always repeat every input of the key: reuse
     * the last key when they all compare equal. The render state is zeroed
     * before it is decoded (rsx_draw_engine_decode_render_state), so a byte
     * compare of it is a field compare. The hash over the render state was
     * 2.7% of the RSX thread per draw (T-0016). */
    static struct {
        int valid, fixed;
        u64 vp_hash, fp_struct;
        u32 fp_ctrl_key, cube_mask, vol_mask, vtex_mask, layout_mask, layout_stride, rt_count;
        u32 shadow_mask, srgb_output, gamma_units, expand_units, ucp, dbz, shade_bf, fx_off;
        u32 fbf_cand; u8 fbf_att[16]; u8 fbf_sel[16][4];
        u8 gamma_masks[RSX_DSP_NUM_TEXTURES];
        u8 expand_masks[RSX_DSP_NUM_TEXTURES];
        rsx_fp_shadow_desc shadow[RSX_DSP_NUM_TEXTURES];
        rsx_be_format rt_fmt;
        rsx_be_render_state rs;
        u64 key;
    } kmemo;
    /* SHADER_CONTROL bits 1..3: the program replaces the fragment depth with
     * r1.z (CELL_GCM_SHADER_CONTROL_DEPTH_EXPORT). inFAMOUS 2 downsamples its
     * depth buffer that way (a full-screen pass with the colour mask off,
     * title screen p104, SHADER_CONTROL 0x2500844E, into the 512x288 zeta
     * at 0x0F770000) for the soft particles to test and fade against
     * (FP 169a61d2fe6f3f76 reads it back as A8R8G8B8); without the export
     * that buffer held the full-screen triangle's own z instead of the
     * scene's depth.
     * PS3RECOMP_ENG_DEPTH_EXPORT=0 ignores the bits (the old behaviour). */
    static int depth_export_on = -1;
    if (depth_export_on < 0) { const char* e = getenv("PS3RECOMP_ENG_DEPTH_EXPORT"); depth_export_on = e ? atoi(e) : 1; }
    const u32 fp_ctrl_key = fp_ctrl & (depth_export_on ? (0x40u | RSX_FP_CTRL_DEPTH_EXPORT) : 0x40u);
    const u64 in_vp = fixed ? 0 : vp->hash, in_fp = fixed ? 0 : fp->structural;
    if (!fixed && !in_fp) return 0;
    const u32 ucp = fixed ? 0 : eng_user_clip_key();
    const u32 dbz = fixed ? 0 : s_dbz.unit;   /* depth-bounds emulation: the copy's unit + 1 */
    /* PS3RECOMP_ENG_SHADE_BACKFACE: the composite's back-face fix is part of
     * that program's identity, so a live change builds the other variant. */
    if (__builtin_expect(__atomic_load_n(&s_shade_backface, __ATOMIC_RELAXED) < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_SHADE_BACKFACE");
        __atomic_store_n(&s_shade_backface, !(e && *e == '0'), __ATOMIC_RELAXED);
        ps3_toggle_watch(PS3T_ENG_SHADE_BACKFACE, eng_shade_backface_set);
    }
    const u32 shade_bf = (!fixed && in_fp == ENG_SHADE_BACKFACE_FP)
                       ? (u32)__atomic_load_n(&s_shade_backface, __ATOMIC_RELAXED) : 0u;
    /* PS3RECOMP_DOF / PS3RECOMP_EDGE_BLUR: which terms of the game's
     * DOF/edge-blur pass are off (bit 0 depth of field, bit 1 edge blur). */
    if (__builtin_expect(__atomic_load_n(&s_fx_dof, __ATOMIC_RELAXED) < 0, 0)) {
        __atomic_store_n(&s_fx_edge, eng_fx_on(getenv("PS3RECOMP_EDGE_BLUR")), __ATOMIC_RELAXED);
        __atomic_store_n(&s_fx_dof_mode, eng_fx_dof_mode_of(getenv("PS3RECOMP_DOF")), __ATOMIC_RELAXED);
        eng_fx_dof_frame();   /* (dofov) =play: from the title's view */
    }
    const u32 fx_off = (!fixed && in_fp == ENG_DOF_BLEND_FP)
                     ? (u32)(!__atomic_load_n(&s_fx_dof, __ATOMIC_RELAXED)) |
                       (u32)(!__atomic_load_n(&s_fx_edge, __ATOMIC_RELAXED)) << 1 : 0u;
    u64 key;
    if (kmemo.valid && kmemo.fixed == fixed && kmemo.vp_hash == in_vp && kmemo.fp_struct == in_fp &&
        kmemo.fp_ctrl_key == fp_ctrl_key && kmemo.cube_mask == cube_mask && kmemo.vol_mask == vol_mask &&
        kmemo.vtex_mask == vtex_mask && kmemo.layout_mask == layout->mask &&
        kmemo.layout_stride == layout->stride && kmemo.rt_count == rt_count &&
        kmemo.rt_fmt == rt_fmt &&
        /* (rsx5, FASTKEY) the alpha reference and its format are not key
         * inputs: a fade animating the reference keeps the memo */
        (s_fastkey ? (!memcmp(&kmemo.rs, rs, offsetof(rsx_be_render_state, alpha_ref_raw)) &&
                      !memcmp(&kmemo.rs.blend_enable, &rs->blend_enable,
                              sizeof *rs - offsetof(rsx_be_render_state, blend_enable)))
                   : !memcmp(&kmemo.rs, rs, sizeof *rs)) &&
        kmemo.shadow_mask == shadow_mask && kmemo.srgb_output == srgb_output &&
        kmemo.gamma_units == gamma_units && kmemo.ucp == ucp && kmemo.dbz == dbz &&
        kmemo.shade_bf == shade_bf && kmemo.fx_off == fx_off &&
        (!gamma_units || !memcmp(kmemo.gamma_masks, gamma_masks, sizeof gamma_masks)) &&
        kmemo.expand_units == expand_units &&
        (!expand_units || !memcmp(kmemo.expand_masks, expand_masks, sizeof expand_masks)) &&
        (!shadow_mask || !memcmp(kmemo.shadow, shadow, sizeof shadow)) &&
        kmemo.fbf_cand == s_fbf.cand &&
        (!s_fbf.cand || (!memcmp(kmemo.fbf_att, s_fbf.att, sizeof s_fbf.att) &&
                         !memcmp(kmemo.fbf_sel, s_fbf.sel, sizeof s_fbf.sel)))) {
        key = kmemo.key;
        s_dlx_pk[2]++;   /* (fastdraw) */
        goto key_done;
    }
    key = 1469598103934665603ull;
    /* (rsx5) PS3RECOMP_ENG_FASTKEY (default 1; 0 = FNV-1a a byte at a time,
     * as before): the same inputs in the same order, mixed eight bytes at a
     * step (eng_khash). The key only indexes this run's pipeline table
     * (g.pipelines; the disk caches key on the shader text), so the function
     * may change. The byte-serial FNV over ~250 bytes -- the render state
     * alone is 31 fields -- was ~1000 cycles a key-memo miss. */
#define ENG_KH(ptr, n) (key = s_fastkey ? eng_khash((ptr), (u32)(n), key) : eng_fnv1a((ptr), (u32)(n), key))
    if (fixed) {
        static const u32 fixed_tag = 0x4E464958u;   /* "XIFN" */
        ENG_KH(&fixed_tag, sizeof fixed_tag);
    } else {
        ENG_KH(&vp->hash, sizeof vp->hash);
        ENG_KH(&fp->structural, sizeof fp->structural);
        ENG_KH(&fp_ctrl_key, sizeof fp_ctrl_key);
        if (srgb_output) ENG_KH(&srgb_output, sizeof srgb_output);
        if (gamma_units) ENG_KH(gamma_masks, sizeof gamma_masks);
        if (expand_units) ENG_KH(expand_masks, sizeof expand_masks);
        ENG_KH(&cube_mask, sizeof cube_mask);
        if (vol_mask) ENG_KH(&vol_mask, sizeof vol_mask);
        if (shadow_mask) {
            ENG_KH(&shadow_mask, sizeof shadow_mask);
            ENG_KH(shadow, sizeof shadow);
        }
        ENG_KH(&vtex_mask, sizeof vtex_mask);
        if (ucp) ENG_KH(&ucp, sizeof ucp);
        if (s_fbf.cand) {   /* PS3RECOMP_ENG_FBFETCH */
            ENG_KH(&s_fbf.cand, sizeof s_fbf.cand);
            ENG_KH(s_fbf.att, sizeof s_fbf.att);
            ENG_KH(s_fbf.sel, sizeof s_fbf.sel);
        }
        if (dbz) { const u32 tag = 0x5A424400u | dbz; ENG_KH(&tag, sizeof tag); }
        if (shade_bf) { const u32 tag = 0x53424631u; ENG_KH(&tag, sizeof tag); }   /* "SBF1" */
        if (fx_off) { const u32 tag = 0x46584F00u | fx_off; ENG_KH(&tag, sizeof tag); }   /* "FXO" */
    }
    ENG_KH(&layout->mask, sizeof layout->mask);
    ENG_KH(&layout->stride, sizeof layout->stride);
    ENG_KH(&rt_fmt, sizeof rt_fmt);
    /* How many colour attachments the pass will have is pipeline identity:
     * a host API matches the two against each other. */
    ENG_KH(&rt_count, sizeof rt_count);
#undef ENG_KH
    if (s_fastkey) {
        /* rsx_draw_engine_hash_render_state's fields: all but the alpha
         * reference and its format (all u32, no padding: two runs) */
        key = eng_khash(rs, (u32)offsetof(rsx_be_render_state, alpha_ref_raw), key);
        key = eng_khash(&rs->blend_enable, (u32)(sizeof *rs - offsetof(rsx_be_render_state, blend_enable)), key);
    } else
        key = rsx_draw_engine_hash_render_state(rs, key);
    kmemo.valid = 1; kmemo.fixed = fixed; kmemo.vp_hash = in_vp; kmemo.fp_struct = in_fp;
    kmemo.fp_ctrl_key = fp_ctrl_key; kmemo.cube_mask = cube_mask; kmemo.vol_mask = vol_mask; kmemo.vtex_mask = vtex_mask;
    kmemo.layout_mask = layout->mask; kmemo.layout_stride = layout->stride;
    kmemo.rt_count = rt_count; kmemo.rt_fmt = rt_fmt; memcpy(&kmemo.rs, rs, sizeof *rs);
    kmemo.shadow_mask = shadow_mask; memcpy(kmemo.shadow, shadow, sizeof shadow);
    kmemo.srgb_output = srgb_output;
    kmemo.gamma_units = gamma_units; kmemo.expand_units = expand_units; kmemo.ucp = ucp; kmemo.dbz = dbz;
    kmemo.shade_bf = shade_bf; kmemo.fx_off = fx_off;
    memcpy(kmemo.expand_masks, expand_masks, sizeof expand_masks); memcpy(kmemo.gamma_masks, gamma_masks, sizeof gamma_masks);
    kmemo.fbf_cand = s_fbf.cand; memcpy(kmemo.fbf_att, s_fbf.att, sizeof s_fbf.att); memcpy(kmemo.fbf_sel, s_fbf.sel, sizeof s_fbf.sel);
    kmemo.key = key;
key_done:;

    const u64 pk2 = pk0 ? eng_ds_now() : 0;
    /* Consecutive draws mostly share a pipeline: try the last hit first. */
    static u32 last_hit;
    /* PS3RECOMP_ENG_PIPE_INDEX (live): a miss on last_hit used to scan the
     * whole table, and New Marais builds ~1000 pipelines; the open-addressed
     * index finds the entry by key instead. 0 = the scan. */
    if (__builtin_expect(s_pidx_on < 0, 0)) ps3_toggle_watch(PS3T_ENG_PIPE_INDEX, eng_pidx_set);
    if (s_pidx_on) {
        eng_pidx_sync();
        u32 i = ENG_INVALID;
        if (last_hit < g.n_pipelines && g.pipelines[last_hit].key == key) i = last_hit;
        else for (u32 p = eng_pidx_slot(key); s_pidx[p]; p = (p + 1) & (ENG_PIDX_SIZE - 1u))
            if (g.pipelines[s_pidx[p] - 1].key == key) { i = s_pidx[p] - 1; break; }
        if (i != ENG_INVALID) {
            last_hit = i;
            *out_fixed = g.pipelines[i].fixed;
            s_fbf.applied = g.pipelines[i].fbf;
            if (pk0) {
                const u64 pk3 = eng_ds_now();
                ds_pk_ns[0] += pk1 - pk0; ds_pk_ns[1] += pk2 - pk1; ds_pk_ns[2] += pk3 - pk2;
                ds_pk_scanned += 1;
            }
            return g.pipelines[i].handle;
        }
    } else
    for (u32 n = 0; n <= g.n_pipelines; n++) {   /* n = 0 is last_hit, then 0.. */
        const u32 i = n ? n - 1u : last_hit;
        if (n && i == last_hit) continue;
        if (i < g.n_pipelines && g.pipelines[i].key == key) {
            last_hit = i;
            *out_fixed = g.pipelines[i].fixed;
            s_fbf.applied = g.pipelines[i].fbf;
            if (pk0) {
                const u64 pk3 = eng_ds_now();
                ds_pk_ns[0] += pk1 - pk0; ds_pk_ns[1] += pk2 - pk1; ds_pk_ns[2] += pk3 - pk2;
                ds_pk_scanned += n + 1;
            }
            return g.pipelines[i].handle;
        }
    }
    if (g.n_pipelines >= ENG_MAX_PIPELINES) {
        rsx_lim_event(RSX_LIM_PIPELINES, 0, "engine pipeline table full: the draw is dropped");
        return 0;
    }

    const uint64_t ft_c0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    u32 handle = 0;
    int vi = 1, fi = 1;
    u32 nconst = 0;
    if (fixed) {
        snprintf(s_vs_hlsl, sizeof s_vs_hlsl, "%s", kEngFixedVS);
        snprintf(s_ps_hlsl, sizeof s_ps_hlsl, "%s", kEngFixedPS);
    } else {
        vi = rsx_vp_decompile_compact_ex(vp_uc, vp_instrs * 16u, vtex_mask,
                                         layout->mask, s_vs_hlsl,
                                         sizeof s_vs_hlsl);
        if (vi > 0 && ucp) {
            if (rsx_vp_apply_user_clip(s_vs_hlsl, sizeof s_vs_hlsl, ucp) < 0) vi = -1;
            static u32 said;
            if (said++ < 8)
                fprintf(stderr, "[rsx engine] user clip planes 0x%06X (ops 0x%03X) in a vertex program%s\n",
                        rsx_dsp_reg(&g.rsx, 0x1478u), ucp, vi > 0 ? "" : ": NOT applied (unexpected text)");
        }
        fi = rsx_fp_decompile_buffered_shadow_color_expand_vol_ex(fp_uc, fp_size, fp_ctrl, cube_mask, vol_mask,
                shadow_mask ? shadow : NULL, gamma_units ? gamma_masks : NULL,
                expand_units ? expand_masks : NULL,
                s_ps_hlsl, sizeof s_ps_hlsl, &nconst);
        if (fi > 0 && nconst != g.fp_constants->count) fi = -1;
        if (fi > 0 && srgb_output &&
            rsx_fp_apply_srgb_output(s_ps_hlsl, sizeof s_ps_hlsl) < 0)
            fi = -1;
        if (fi > 0 && rs->alpha_test_enable &&
            rsx_fp_apply_alpha_test_buffered(s_ps_hlsl, sizeof s_ps_hlsl,
                                             rs->alpha_func) < 0)
            fi = -1;
        if (fi > 0 && (fp_ctrl_key & RSX_FP_CTRL_DEPTH_EXPORT)) {
            if (rsx_fp_apply_depth_export(s_ps_hlsl, sizeof s_ps_hlsl) < 0) fi = -1;
            static u32 said;
            if (said++ < 8)
                fprintf(stderr, "[rsx engine] depth export (shader control 0x%08X) in a fragment program%s\n",
                        fp_ctrl, fi > 0 ? "" : ": NOT applied (unexpected text)");
        }
        if (fi > 0 && dbz && rsx_fp_apply_depth_bounds(s_ps_hlsl, sizeof s_ps_hlsl, dbz - 1u) < 0) {
            static u32 said;   /* drawn unbounded rather than dropped */
            if (said++ < 8)
                fprintf(stderr, "[rsx engine] depth bounds NOT applied to fp %016llx (unexpected text)\n",
                        (unsigned long long)in_fp);
        }
    }
    /* PS3RECOMP_ENG_FP_PATCH=<fp hash>:<from>:<to>[;<fp hash>:<from>:<to>...]:
     * DIAGNOSTIC. Replace every <from> with <to> in that fragment program's
     * generated HLSL before it is compiled -- a hypothesis about one program's
     * math tested in a run, without a rebuild. */
    if (fi > 0 && !fixed) { const char* e = getenv("PS3RECOMP_ENG_FP_PATCH");
        while (e && *e) {
            char* d; const u64 h = strtoull(e, &d, 16);
            if (*d != ':') break;
            const char* from = d + 1; const char* c1 = strchr(from, ':'); if (!c1) break;
            const char* to = c1 + 1; const char* c2 = strchr(to, ';');
            const size_t fl = (size_t)(c1 - from), tl = c2 ? (size_t)(c2 - to) : strlen(to);
            if (h == in_fp && fl) {
                static char tmp[sizeof s_ps_hlsl]; size_t o = 0; u32 hits = 0;
                for (const char* q = s_ps_hlsl; *q && o + tl + 1 < sizeof tmp; ) {
                    if (!strncmp(q, from, fl)) { memcpy(tmp + o, to, tl); o += tl; q += fl; hits++; }
                    else tmp[o++] = *q++;
                }
                tmp[o] = 0; memcpy(s_ps_hlsl, tmp, o + 1);
                fprintf(stderr, "[rsx engine] FP_PATCH %016llx: %u replacement(s)\n", (unsigned long long)h, hits);
            }
            e = c2 ? c2 + 1 : NULL;
        } }
    /* PS3RECOMP_ENG_SHADE_BACKFACE: right after the composite reads the sun
     * mask (unit 2's R into h4), a receiver without stencil bit 7 (cc0.w, the
     * program's own flag) whose N.L (h5.z, normal . sun) is negative counts as
     * shadowed. Sampled after h5.z and cc0.w are set, before h4.x is used. */
    if (fi > 0 && shade_bf) {
        static const char anchor[] = "h[4].xyzw = _v.xyzw; }";
        static const char fix[] = "\n    /* PS3RECOMP_ENG_SHADE_BACKFACE */ if (cc0.w == 0.0 && h[5].z < 0.0) h[4].x = 0.0;";
        char* at = strstr(s_ps_hlsl, "rsx_tex2.Sample(");
        at = at ? strstr(at, anchor) : NULL;
        const size_t len = strlen(s_ps_hlsl);
        if (at && len + sizeof fix < sizeof s_ps_hlsl && strstr(s_ps_hlsl, "cc0.w = _v.w;") && strstr(s_ps_hlsl, "h[5].z = _v.z;")) {
            at += sizeof anchor - 1;
            memmove(at + sizeof fix - 1, at, len + 1 - (size_t)(at - s_ps_hlsl));
            memcpy(at, fix, sizeof fix - 1);
            static u32 said; if (said++ < 2) fprintf(stderr, "[rsx engine] shade-backface: composite %016llx patched\n", (unsigned long long)in_fp);
        } else { static u32 said; if (said++ < 2) fprintf(stderr, "[rsx engine] shade-backface: composite %016llx NOT patched (unexpected text)\n", (unsigned long long)in_fp); }
    }
    /* PS3RECOMP_DOF=0 / PS3RECOMP_EDGE_BLUR=0: the DOF/edge-blur pass with
     * those weights at 0 (see ENG_DOF_BLEND_FP). Each term must appear
     * exactly once in the text the decompiler made, else it is left alone. */
    if (fi > 0 && fx_off) {
        static char tmp[sizeof s_ps_hlsl];
        int ok_dof = 1, ok_edge = 1;
        memcpy(tmp, s_ps_hlsl, strlen(s_ps_hlsl) + 1);
        if (fx_off & 1u)
            ok_dof = eng_hlsl_replace(tmp, sizeof tmp, "((fp_constants[4]).xxxx)", "((float4)0)") == 1 &&
                     eng_hlsl_replace(tmp, sizeof tmp, "((fp_constants[5]).xxxx)", "((float4)0)") == 1;
        if (ok_dof && (fx_off & 2u))
            ok_edge = eng_hlsl_replace(tmp, sizeof tmp, "((input.tc0).zzzz)", "((float4)0)") == 1;
        if (ok_dof && ok_edge) memcpy(s_ps_hlsl, tmp, strlen(tmp) + 1);
        static u32 said;
        if (said++ < 8)
            fprintf(stderr, "[rsx engine] game post fx: depth of field %s, edge blur %s (fp %016llx)%s\n",
                    (fx_off & 1u) ? "OFF" : "on", (fx_off & 2u) ? "OFF" : "on", (unsigned long long)in_fp,
                    ok_dof && ok_edge ? "" : ": NOT applied (unexpected text)");
    }
    /* PS3RECOMP_ENG_FBFETCH: the units that read their own target. */
    u32 fbf_applied = 0;
    static char fbf_orig[sizeof s_ps_hlsl];
    if (fi > 0 && !fixed && s_fbf.cand) {
        memcpy(fbf_orig, s_ps_hlsl, strlen(s_ps_hlsl) + 1);
        if (rsx_fp_apply_fbfetch(s_ps_hlsl, sizeof s_ps_hlsl, s_fbf.cand, s_fbf.att, s_fbf.sel, &fbf_applied) < 0)
            fbf_applied = 0;
    }
    if (vi > 0 && fi > 0)
        handle = g.be->pipeline_create(g.be->user, s_vs_hlsl, s_ps_hlsl, rs,
                                       layout, layout->stride, rt_fmt, rt_count);
    if (!handle && fbf_applied && vi > 0 && fi > 0) {
        /* The framebuffer-fetch variant did not build: the copies instead. */
        static u32 said;
        if (said++ < 4) fprintf(stderr, "[rsx engine] framebuffer fetch pipeline failed (fp %016llx); copies instead\n",
                                (unsigned long long)in_fp);
        memcpy(s_ps_hlsl, fbf_orig, strlen(fbf_orig) + 1);
        fbf_applied = 0;
        handle = g.be->pipeline_create(g.be->user, s_vs_hlsl, s_ps_hlsl, rs,
                                       layout, layout->stride, rt_fmt, rt_count);
    }
    s_fbf.applied = fbf_applied;
    if (fbf_applied) { static u32 said;
        if (said++ < 8) fprintf(stderr, "[rsx engine] framebuffer fetch: fp %016llx units 0x%X read their own targets\n",
                                (unsigned long long)in_fp, fbf_applied); }
    if (ft_c0) ps3_ft_span(PS3_FT_COMPILE, 0, handle != 0, 0, ft_c0, ps3_ft_now());
    /* PS3RECOMP_ENG_SHADER_DUMP=<dir>: each new pipeline's shaders, named by
     * the backend handle the Metal pass log prints as p=. */
    if (handle) { static const char* dir = (const char*)-1;
        if (dir == (const char*)-1) dir = getenv("PS3RECOMP_ENG_SHADER_DUMP");
        if (dir) { char path[512];
            snprintf(path, sizeof path, "%s/p%u_vs.hlsl", dir, handle);
            FILE* f = fopen(path, "w"); if (f) { fputs(s_vs_hlsl, f); fclose(f); }
            snprintf(path, sizeof path, "%s/p%u_ps.hlsl", dir, handle);
            f = fopen(path, "w"); if (f) { fputs(s_ps_hlsl, f); fclose(f); }
            /* manifest.txt: p= to the programs' hashes, so a pass found in one
             * run can be skipped by PS3RECOMP_ENG_SKIP_FP in the next. */
            snprintf(path, sizeof path, "%s/manifest.txt", dir);
            f = fopen(path, "a");
            if (f) { fprintf(f, "p=%u fp=%016llx vp=%016llx targets=%u %s\n", handle,
                             (unsigned long long)in_fp, (unsigned long long)in_vp, rt_count,
                             fixed ? "built-in" : "guest"); fclose(f); } } }
    /* PS3RECOMP_ENG_POLY_OFFSET_LOG=1: which programs compare against a
     * depth map, through which unit, operator (helper order) and map size. */
    if (shadow_mask) { static int on = -1; static u32 n;
        if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_POLY_OFFSET_LOG"); on = e && *e == '1'; }
        if (on && n++ < 256)
            for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) if (shadow_mask & (1u << u))
                fprintf(stderr, "[rsx engine] shadow fp=%016llx p=%u unit %u func %u linear %u grid %u mode %u %ux%u\n",
                        (unsigned long long)in_fp, handle, u, shadow[u].func, shadow[u].linear,
                        shadow[u].grid, shadow[u].mode,
                        tex[u].width, tex[u].height); }
    { static u32 logs = 0; if (__atomic_fetch_add(&logs, 1, __ATOMIC_RELAXED) < 32)
        fprintf(stderr, "[rsx engine] pipeline %016llx: %s vp %d, fp %d,"
                        " %u constants -> %s\n",
                (unsigned long long)key, fixed ? "built-in" : "guest",
                vi, fi, nconst, handle ? "ok" : "FAILED (draw dropped)"); }

    rsx_lim_use(RSX_LIM_PIPELINES, (unsigned long long)g.n_pipelines + 1u);
    g.pipelines[g.n_pipelines].key = key;
    g.pipelines[g.n_pipelines].handle = handle;
    g.pipelines[g.n_pipelines].fixed = (u8)fixed;
    g.pipelines[g.n_pipelines].fbf = fbf_applied;
    g.n_pipelines++;
    *out_fixed = fixed;
    return handle;
}

/* ---- index decoding --------------------------------------------------------- */

/* A mapped run of big-endian indices into dc.refs (room already reserved),
 * restart indices becoming cuts at the reference position they fall on.
 *
 * Out of line and specialised per width and restart mode: inlined into
 * sink_end, the loop's base index, width and shift lived on the stack, the
 * width was tested per index and each index was assembled byte by byte --
 * 11.6% of the RSX thread in inFamous, for reading indices (T-0016). */
#define DC_DECODE(T, BSWAP, RESTART)                                              \
    for (u32 i = 0; i < count; i++) {                                             \
        T raw; memcpy(&raw, run + (size_t)i * sizeof(T), sizeof(T));             \
        const u32 index = (u32)BSWAP(raw);                                        \
        if (RESTART && index == restart_val) {                                    \
            if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts, n)) {   \
                dc.n_refs = n; return 0;                                          \
            }                                                                     \
            continue;                                                             \
        }                                                                         \
        out[n].vertex_id = index;                                                 \
        out[n].base_index = base_index;                                           \
        n++;                                                                      \
    }
static __attribute__((noinline)) int dc_decode_indices(const u8* run, u32 count, int is_u32,
                                                       int restart_en, u32 restart_val,
                                                       u32 base_index)
{
    rsx_vertex_ref* const out = dc.refs;
    u32 n = dc.n_refs;
    if (is_u32) {
        if (restart_en) { DC_DECODE(u32, __builtin_bswap32, 1) }
        else            { DC_DECODE(u32, __builtin_bswap32, 0) }
    } else {
        if (restart_en) { DC_DECODE(u16, __builtin_bswap16, 1) }
        else            { DC_DECODE(u16, __builtin_bswap16, 0) }
    }
    dc.n_refs = n;
    return 1;
}
#undef DC_DECODE

static u32 dc_decode_direct(const u8* run, u32 count, int wide, u32 base,
                            rsx_vertex_ref_bounds* bounds, int use_implicit, int edge)
{
    u32 span;
    if (edge && use_implicit && !wide && g.direct_reuse && g.rsx.current_primitive == RSX_PRIMITIVE_TRIANGLES &&
        s_replay_capture_enabled == 0 && s_rr_on == 0) {
        span = rsx_decode_direct_cached(g.direct_reuse, run, dc.refs, count, base,
                &dc.ref_remap, bounds, &dc.refs_lazy, &dc.borrowed_indices);
    } else {
        span = use_implicit
            ? rsx_decode_direct_remap_impl(run, dc.refs, count, wide, base, &dc.ref_remap, bounds, &dc.refs_lazy)
            : rsx_decode_direct_remap(run, dc.refs, count, wide, base, &dc.ref_remap, bounds);
    }
    if (use_implicit && dc.refs_lazy) {
        dc.implicit_range = 1;
        dc.lazy_base = base;
    }
    if (!span) {
        if (count > 1 && count <= dc.ref_remap.occurrence_capacity && bounds->high - bounds->low >= count)
            g.direct_remap_sparse += count;
        return 0;
    }
    g.direct_remap_indices += count;
    if (!bounds->low) g.direct_remap_zero_based += count;
    if (++g.direct_remap_draws == 1 || !(g.direct_remap_draws % 65536u))
        fprintf(stderr, "[direct-remap] draws=%llu indices=%llu zero_based_indices=%llu sparse_indices=%llu\n",
                (unsigned long long)g.direct_remap_draws, (unsigned long long)g.direct_remap_indices,
                (unsigned long long)g.direct_remap_zero_based, (unsigned long long)g.direct_remap_sparse);
    return span;
}

/* ---- draw accumulation --------------------------------------------------- */

static void dc_reset(void)
{
    dc.n_arr = dc.n_idx = dc.n_packets = 0;
    dc.idx_base = 0; dc.idx_mixed = 0;
    dc.animated_index_eligible = 0;
    dc.implicit_range = 0;
    dc.borrowed_indices = NULL;
    dc.n_refs = dc.n_source_refs = dc.n_verts = dc.n_cuts = 0;
    dc.refs_remapped = 0;
    dc.vbuf = 0;
    dc.vbuf_hit = 0;
    dc.vce = NULL;
    dc.fetch_ok = 1;
    dc.inl = NULL;
    dc.inl_bytes = 0;
}

static int dc_reserve_refs(u64 need)
{
    if (need <= dc.cap_refs) return 1;
    if (need > 0xFFFFFFFFull) return 0;
    u64 next = dc.cap_refs ? dc.cap_refs : 4096u;
    while (next < need) next *= 2u;
    if (next > 0xFFFFFFFFull) next = need;
    rsx_vertex_ref* r = (rsx_vertex_ref*)realloc(dc.refs,
                                                 (size_t)next * sizeof(*r));
    if (!r) { rsx_lim_event(RSX_LIM_DRAW_REFS, 0, "vertex reference list could not grow: draw dropped"); return 0; }
    dc.refs = r;
    dc.cap_refs = (u32)next;
    rsx_lim_use(RSX_LIM_DRAW_REFS, next);
    return 1;
}

static int dc_append_array_refs(u32 first, u32 count)
{
    if (!count) return 1;
    if (!dc_reserve_refs((u64)dc.n_refs + count)) return 0;
    rsx_vertex_ref* const refs = dc.refs + dc.n_refs;
    for (u32 i = 0; i < count; ++i) {
        refs[i].vertex_id = first + i;
        refs[i].base_index = 0;
    }
    dc.n_refs += count;
    return 1;
}

static int dc_push_ref(u32 vertex_id, u32 base_index)
{
    if (dc.n_refs >= dc.cap_refs && !dc_reserve_refs((u64)dc.n_refs + 1u))
        return 0;
    dc.refs[dc.n_refs].vertex_id = vertex_id;
    dc.refs[dc.n_refs].base_index = base_index;
    dc.n_refs++;
    return 1;
}

/* (minimap2) PS3RECOMP_ENG_PACKET_BASE (default 1; 0 = every packet of a draw
 * takes VERTEX_DATA_BASE_INDEX as it stands at END, as before -- for an A/B
 * only: inFAMOUS 2's instanced draws collapse onto their first instance
 * again). Read once. */
static int s_pbase_on = -1;
static inline int eng_pbase_on(void)
{
    if (__builtin_expect(s_pbase_on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_PACKET_BASE");
        s_pbase_on = !(e && e[0] == '0');
        fprintf(stderr, "[rsx engine] index packets take their own base index: %s (PS3RECOMP_ENG_PACKET_BASE=0 = the one at END)\n",
                s_pbase_on ? "on" : "OFF");
    }
    return s_pbase_on;
}

/* (minimap2) The base index of an indexed draw whose packets all had one
 * (!dc.idx_mixed): the packets' own, which is the register at END for every
 * draw that does not write BASE_INDEX inside its BEGIN/END. A draw without
 * index packets: the register. */
static inline u32 eng_idx_base(void)
{
    return (dc.n_idx && eng_pbase_on()) ? dc.idx_base : rsx_dsp_vertex_data_base_index(&g.rsx);
}

/* (minimap2) The base index batch b's references take (dc_fetch): its packet's
 * own when the draw's packets had several -- an instanced draw, each instance
 * with its own; the remap then keeps the instances apart (references with
 * different bases are different vertices) -- else the draw's one. */
static inline u32 dc_batch_base(u32 b, u32 base_index)
{
    return dc.idx_mixed ? dc.idx[b].base : base_index;
}

/* (minimap2) sink_draw_index's pieces. These live outside it (and outside
 * dc_fetch) so neither function's control flow changed: their PGO profiles
 * (inf2-r11m22) stay valid. */
static inline u32 eng_packet_base(const rsx_dispatch* r)
{
    return eng_pbase_on() ? rsx_dsp_vertex_data_base_index(r ? r : &g.rsx) : 0u;
}
/* The batches eng_batch_merge may extend the last of: none when the last index
 * packet had another base (two instances are not one run). */
static inline u32 dc_idx_merge_n(u32 base)
{
    return (dc.n_idx && dc.idx[dc.n_idx - 1].base == base) ? dc.n_idx : 0u;
}
/* A new index batch with this base: the draw's base, or the draw is mixed. */
static void dc_note_base(u32 base)
{
    if (!dc.n_idx) { dc.idx_base = base; return; }
    if (base == dc.idx_base || dc.idx_mixed) return;
    dc.idx_mixed = 1;
    static int n = 0;   /* that the title does it, and when (the first few) */
    if (PS3_LOG_FIRST(n, 4))
        fprintf(stderr, "[rsx engine] instanced draw: index packets with their own base index (%u, then %u), frame %u;"
                        " each packet is drawn with its own (PS3RECOMP_ENG_PACKET_BASE=0 = the one at END)\n",
                dc.idx_base, base, g.frames);
}

static int dc_reserve_verts(u64 bytes)
{
    if (bytes <= dc.verts_cap) return 1;
    u64 next = dc.verts_cap ? dc.verts_cap : (1u << 20);
    while (next < bytes) next *= 2u;
    u8* v = (u8*)realloc(dc.verts, (size_t)next);
    if (!v) { rsx_lim_event(RSX_LIM_DRAW_REFS, 0, "vertex staging could not grow: draw dropped"); return 0; }
    dc.verts = v;
    dc.verts_cap = next;
    return 1;
}

static int dc_reserve_indices(u32 count)
{
    if (count <= g.index_cap) return 1;
    u32 next = g.index_cap ? g.index_cap : 4096u;
    while (next < count) { if (next >= 0x80000000u) { next = count; break; } next *= 2u; }   /* (rsx5) no wrap to 0 */
    u32* p = (u32*)realloc(g.indices, (size_t)next * sizeof(u32));
    if (!p) { rsx_lim_event(RSX_LIM_DRAW_REFS, 0, "index list could not grow: draw dropped"); return 0; }
    g.indices = p;
    g.index_cap = next;
    return 1;
}

/* PS3RECOMP_ENG_DRAWSTATS=1: per world frame (every 30th), what the draw
 * path does and where its time goes -- the numbers T-0016's vertex work is
 * prioritised by. Draws and references, how much the dedup collapses, the
 * attribute formats actually fetched (weighted by unique vertices), the bytes
 * handed to the backend, how many draws reused the previous draw's vertex
 * constants unchanged, and wall time per stage of sink_end. */
typedef struct {
    u64 draws, refs, uniq, slots, vbytes, ibytes, cbytes, cb_same, cb_range;
    u64 fmt[8][5];                       /* [type][size], unique-vertex weighted */
    u64 ns_refs, ns_remap, ns_plan, ns_fetch, ns_rest;
    u64 ns_layout, ns_tex, ns_pipe, ns_bind, ns_draw;   /* parts of the above + layout */
    u64 span_draws, span_sum, span_uniq, span_refs, span_dense;   /* index-range density */
} eng_drawstats;
static eng_drawstats ds;
static int ds_on = -1;
static int eng_ds_enabled(void)
{
    if (ds_on < 0) ds_on = getenv("PS3RECOMP_ENG_DRAWSTATS") ? 1 : 0;
    return ds_on;
}
static u64 eng_ds_now(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}
static void eng_ds_frame_end(u32 frame_draws)
{
    static u32 wf;
    if (!eng_ds_enabled()) return;
    if (frame_draws <= 1000) { memset(&ds, 0, sizeof ds); memset(ds_pk_ns, 0, sizeof ds_pk_ns); ds_pk_scanned = 0; memset(ds_memo_hit, 0, sizeof ds_memo_hit); memset(ds_memo_miss, 0, sizeof ds_memo_miss); ds_th_ns = ds_th_bytes = ds_th_count = ds_th_changed = 0; ds_th_wt_clean = ds_vc_wt_clean = ds_ic_wt_clean = 0; ds_vc_hit = ds_vc_miss = ds_vc_skip = ds_vc_new = ds_vc_hashed = ds_vc_ns = 0; ds_ic_hit = ds_ic_miss = ds_ic_new = ds_ic_hashed = 0; ds_pair_hit = ds_pair_miss = ds_vc_lazy = ds_ic_lazy = 0; return; }
    if (wf++ % 30 == 0 && ds.draws) {
        const double us = 1e-3;
        fprintf(stderr,
                "[drawstats] draws=%llu refs=%llu unique=%llu (%.0f%%) attrs/vtx=%.2f"
                " staged: vtx %.1f MB idx %.1f MB vs-const %.1f MB (ranged %llu); vs-const unchanged %llu/%llu\n",
                (unsigned long long)ds.draws, (unsigned long long)ds.refs,
                (unsigned long long)ds.uniq, ds.refs ? 100.0 * ds.uniq / ds.refs : 0.0,
                ds.uniq ? (double)ds.slots / ds.uniq : 0.0,
                ds.vbytes / 1e6, ds.ibytes / 1e6, ds.cbytes / 1e6,
                (unsigned long long)ds.cb_range, (unsigned long long)ds.cb_same, (unsigned long long)ds.draws);
        fprintf(stderr,
                "[drawstats] time/frame: refs %.0f us, remap %.0f us, plan %.0f us,"
                " fetch+decode %.0f us, rest of sink_end %.0f us\n",
                ds.ns_refs * us, ds.ns_remap * us, ds.ns_plan * us,
                ds.ns_fetch * us, ds.ns_rest * us);
        fprintf(stderr,
                "[drawstats] time/frame: layout+analysis %.0f us; in rest: textures %.0f us,"
                " pipeline %.0f us, constants+binds %.0f us, backend draw %.0f us\n",
                ds.ns_layout * us, ds.ns_tex * us, ds.ns_pipe * us, ds.ns_bind * us,
                ds.ns_draw * us);
        fprintf(stderr,
                "[drawstats] pipeline hits: programs+fp-consts %.0f us, key %.0f us,"
                " scan %.0f us (%.1f entries/draw of %u); program memo vp %llu/%llu fp %llu/%llu hits\n",
                ds_pk_ns[0] * us, ds_pk_ns[1] * us, ds_pk_ns[2] * us,
                ds.draws ? (double)ds_pk_scanned / ds.draws : 0.0, g.n_pipelines,
                (unsigned long long)ds_memo_hit[0], (unsigned long long)(ds_memo_hit[0] + ds_memo_miss[0]),
                (unsigned long long)ds_memo_hit[1], (unsigned long long)(ds_memo_hit[1] + ds_memo_miss[1]));
        fprintf(stderr, "[drawstats] texture re-hash: %llu textures, %.1f MB, %.0f us, %llu changed; write-tracked clean: %llu textures, %llu vertex, %llu index\n",
                (unsigned long long)ds_th_count, ds_th_bytes / 1e6, ds_th_ns * us,
                (unsigned long long)ds_th_changed, (unsigned long long)ds_th_wt_clean,
                (unsigned long long)ds_vc_wt_clean, (unsigned long long)ds_ic_wt_clean);
        fprintf(stderr, "[drawstats] vertex cache: %llu hits, %llu misses, %llu resting, %llu new; hashed %.1f MB; probe %.0f us; %u keys, %.0f MB resident\n",
                (unsigned long long)ds_vc_hit, (unsigned long long)ds_vc_miss, (unsigned long long)ds_vc_skip,
                (unsigned long long)ds_vc_new, ds_vc_hashed / 1e6, ds_vc_ns * us, s_vc_used, s_vc_bytes / 1e6);
        fprintf(stderr, "[drawstats] index cache: %llu hits, %llu misses, %llu new; hashed %.1f MB; %u keys, %.1f MB resident\n",
                (unsigned long long)ds_ic_hit, (unsigned long long)ds_ic_miss, (unsigned long long)ds_ic_new,
                ds_ic_hashed / 1e6, s_ic_used, s_ic_bytes / 1e6);
        fprintf(stderr, "[drawstats] (rsx-vtx) pair memo: %llu hits, %llu misses; first sightings not hashed: %llu vertex, %llu index\n",
                (unsigned long long)ds_pair_hit, (unsigned long long)ds_pair_miss,
                (unsigned long long)ds_vc_lazy, (unsigned long long)ds_ic_lazy);
        if (ds.span_draws)
            fprintf(stderr, "[drawstats] index ranges: %llu draws, span %.0f vs unique %.0f vertices"
                    " (%.2fx), refs %.0f; %llu draws (%.0f%%) dense (span <= 1.25 x unique)\n",
                    (unsigned long long)ds.span_draws, (double)ds.span_sum, (double)ds.span_uniq,
                    ds.span_uniq ? (double)ds.span_sum / ds.span_uniq : 0.0, (double)ds.span_refs,
                    (unsigned long long)ds.span_dense, 100.0 * ds.span_dense / ds.span_draws);
        static const char* tn[8] = { "?", "snorm16", "float", "half", "unorm8", "sint16", "cmp32", "uint8" };
        char line[600]; int p = snprintf(line, sizeof line, "[drawstats] formats (unique vtx):");
        for (int t = 0; t < 8; t++) for (int z = 1; z <= 4; z++)
            if (ds.fmt[t][z]) p += snprintf(line + p, sizeof line - p, " %sx%d=%llu", tn[t], z,
                                            (unsigned long long)ds.fmt[t][z]);
        fprintf(stderr, "%s\n", line);
    }
    memset(&ds, 0, sizeof ds); memset(ds_pk_ns, 0, sizeof ds_pk_ns); ds_pk_scanned = 0; memset(ds_memo_hit, 0, sizeof ds_memo_hit); memset(ds_memo_miss, 0, sizeof ds_memo_miss); ds_th_ns = ds_th_bytes = ds_th_count = ds_th_changed = 0; ds_th_wt_clean = ds_vc_wt_clean = ds_ic_wt_clean = 0; ds_vc_hit = ds_vc_miss = ds_vc_skip = ds_vc_new = ds_vc_hashed = ds_vc_ns = 0; ds_ic_hit = ds_ic_miss = ds_ic_new = ds_ic_hashed = 0; ds_pair_hit = ds_pair_miss = ds_vc_lazy = ds_ic_lazy = 0;
}

/* Turn this group's batches into a reference list, recording a CUT rather
 * than fetching a phantom vertex wherever the restart sentinel appears, then
 * collapse repeated references and fetch each unique vertex once.
 * rsx_live_draw.c's fetch_batches_hoisted (4165-4292). */
/* ---- vertex cache ---------------------------------------------------------
 * Most of a New Marais frame's ~1 M fetched vertices are static geometry whose
 * source bytes do not change from one frame to the next, yet every draw
 * fetched, decoded and staged them again (fetch+decode ~5.4 ms of the RSX
 * thread a frame, plus the staging copy). A draw over one consecutive range
 * whose every attribute maps a stable guest span is keyed on its layout and
 * spans and checked by a hash of those source bytes; when the same bytes are
 * seen in two different frames the decoded vertices go into a persistent
 * backend buffer, and later draws with the same key and bytes draw from it.
 * A key whose bytes change three times running (skinned or streamed
 * geometry) is not hashed again for a while. PS3RECOMP_ENG_VCACHE=0 = off. */
typedef struct {
    u64 key, content;
    u32 vbuf, bytes, n;
    u16 stride;
    u16 next;                    /* PS3RECOMP_ENG_PREFETCH: the entry the next draw used, index + 1 (mod 64K) */
    u32 last_frame, seen_frame, skip_until;
    u8 seen, changes;
    u8 wt_ok;                    /* rsx_wtrack: spans armed, wt_content is their hash */
    u8 unhashed;                 /* (rsx-vtx) PS3RECOMP_ENG_LAZY_HASH: seen once, bytes not hashed yet */
    u8 wbox_ok;                  /* (dofov) wbox holds the position attribute's box (PS3RECOMP_WIDE_FILL) */
    u64 wt_stamp, wt_content;
    float wbox[6];               /* (dofov) x0 x1 y0 y1 z0 z1 of attribute 0 when the vbuf was made */
} eng_vc_entry;
/* (dofov) PS3RECOMP_WIDE_FILL: keep each cached vertex buffer's position box (only while a wide picture pins
 * a HUD: set with PS3_ASPECT_HUD_AFTER), so a pinned draw from the cache can still be measured. */
static int s_wide_box;
/* The box of attribute 0 over n decoded vertices (dc.verts, float4 per attribute); 0 = no positions. */
static int eng_pos_box(const u8* verts, const rsx_vertex_layout_plan* lay, u32 n, float* b)
{
    const s8 ps = lay->slot_by_attr[0];
    if (ps < 0 || !verts || !n || !lay->stride) return 0;
    b[0] = b[2] = b[4] = 1e30f; b[1] = b[3] = b[5] = -1e30f;
    for (u32 v = 0; v < n; v++) {
        const float* q = (const float*)(verts + (size_t)v * lay->stride + (size_t)ps * 16u);
        for (int c = 0; c < 3; c++) { if (q[c] < b[2 * c]) b[2 * c] = q[c]; if (q[c] > b[2 * c + 1]) b[2 * c + 1] = q[c]; }
    }
    return b[0] <= b[1];
}
#define ENG_VC_SIZE   65536u
#define ENG_VC_BUDGET (512ull << 20)
static eng_vc_entry s_vc[ENG_VC_SIZE];
static u32 s_vc_cursor;
/* PS3RECOMP_ENG_PREFETCH (rsx3, default 1; 0 = off): a frame draws the same
 * objects in the same order as the frame before, so the cache entry the next
 * draw will probe is, nearly always, the one that followed this one last time.
 * Each table keeps that successor per entry (a parallel array: the entries
 * stay 64 bytes) and prefetches it while this draw is still being processed --
 * the probes of the 4 MB vertex and 1 MB index tables were cache misses, ~4.5%
 * of the RSX thread in the city. Only a hint: a wrong or stale successor (the
 * tables are rebuilt on a prune) costs one useless prefetch. */
static int s_prefetch_on = -1;
static int eng_prefetch_on(void)
{
    if (__builtin_expect(s_prefetch_on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_PREFETCH");
        s_prefetch_on = !(e && e[0] == '0');
    }
    return s_prefetch_on;
}
/* The successor link lives in the entry itself (the first version kept it in a
 * parallel array, whose own misses cost what the prefetch saved): the previous
 * draw's entry is still in cache when this draw's is linked to it. */
/* On Switch the normal lookup uses the prefix ending at these fields. The
 * trailing write-tracker, pair memo and wide-screen box can span other lines. */
#ifdef __SWITCH__
#define ENG_VC_PREFETCH_LAST offsetof(eng_vc_entry, wbox_ok)
#define ENG_IC_PREFETCH_LAST (offsetof(eng_ic_entry, next) + sizeof(u16) - 1u)
#else
#define ENG_VC_PREFETCH_LAST (sizeof(eng_vc_entry) - 1u)
#define ENG_IC_PREFETCH_LAST (sizeof(eng_ic_entry) - 1u)
#endif
#define ENG_CACHE_PREDICT(TABLE, PREV, E, LAST) do { \
    if (eng_prefetch_on()) { \
        const u16 me_ = (u16)((u32)((E) - (TABLE)) + 1u); \
        if ((PREV) && (PREV) != (E)) (PREV)->next = me_; \
        (PREV) = (E); \
        if ((E)->next) { \
            const char* p_ = (const char*)&(TABLE)[(u16)((E)->next - 1u)]; \
            __builtin_prefetch(p_, 0, 3); \
            if ((LAST) >= 64u || __alignof__(*(E)) < 64u) __builtin_prefetch(p_ + (LAST), 0, 3); \
        } \
    } } while (0)
#define ENG_VC_PREDICT(e) ENG_CACHE_PREDICT(s_vc, s_vc_prev, e, ENG_VC_PREFETCH_LAST)
#ifdef __SWITCH__
#define ENG_IC_PREDICT(e) do { ENG_CACHE_PREDICT(s_ic, s_ic_prev, e, ENG_IC_PREFETCH_LAST); eng_ic_prefetch_pair_lines(e); } while (0)
#else
#define ENG_IC_PREDICT(e) ENG_CACHE_PREDICT(s_ic, s_ic_prev, e, ENG_IC_PREFETCH_LAST)
#endif
static eng_vc_entry* s_vc_prev;
/* PS3_TOGGLE_FILE can switch it live: the watcher only records the wish, and
 * the RSX thread (the cache's only user) acts on it at its next draw. Off
 * drops every persistent buffer (the backend retires them once the GPU is past
 * them, as the "full: start over" path does); on starts from an empty cache. */
static int s_vc_want = -1, s_vc_applied = -2;   /* -2: not used yet */
static void eng_vc_set(int id, int on) { (void)id; __atomic_store_n(&s_vc_want, on != 0, __ATOMIC_RELAXED); }
static void eng_vc_drop(eng_vc_entry* e);
static void eng_vc_clear(void)
{
    for (u32 i = 0; i < ENG_VC_SIZE; i++) eng_vc_drop(&s_vc[i]);
    memset(s_vc, 0, sizeof s_vc);
    s_vc_used = 0;
    s_vc_prev = NULL;
}

static __attribute__((noinline)) int eng_vc_switch(void)
{
    if (__atomic_load_n(&s_vc_want, __ATOMIC_RELAXED) < 0) ps3_toggle_watch(PS3T_ENG_VCACHE, eng_vc_set);
    const int want = __atomic_load_n(&s_vc_want, __ATOMIC_RELAXED);
    if (s_vc_applied >= 0) eng_vc_clear();
    s_vc_applied = want;
    return want;
}
static int eng_vc_on(void)
{
    int on = s_vc_applied;
    if (__builtin_expect(on != __atomic_load_n(&s_vc_want, __ATOMIC_RELAXED), 0)) on = eng_vc_switch();
    return on && g.be->vbuf_create && g.be->draw_vbuf && g.be->vbuf_release;
}

static u64 eng_hash_span_raw(const u8* src, u64 n, u64 seed)
{
    /* Prepared parameters preserve the exact seeded hash while avoiding the
     * library's per-span 192-byte setup for the two common initial seeds. */
    if (n > XXH3_MIDSIZE_MAX) {
        if (g.hash_pair_enabled) {
            if (seed == RSX_VERTEX_HASH_SEED) return rsx_hash_pair_long(src, (size_t)n, rsx_vertex_hash_secret);
            if (seed == RSX_INDEX_HASH_SEED) return rsx_hash_pair_long(src, (size_t)n, rsx_index_hash_secret);
        }
        if (seed == RSX_VERTEX_HASH_SEED)
            return XXH3_64bits_withSecretandSeed(src, (size_t)n,
                rsx_vertex_hash_secret, sizeof rsx_vertex_hash_secret, seed);
        if (seed == RSX_INDEX_HASH_SEED)
            return XXH3_64bits_withSecretandSeed(src, (size_t)n,
                rsx_index_hash_secret, sizeof rsx_index_hash_secret, seed);
    }
    return XXH3_64bits_withSeed(src, (size_t)n, seed);
}

/* (rhash) PS3RECOMP_ENG_HASH_EPOCH (rsx_hash_epoch.h): a (pointer, length, seed)
 * hashed once in a sync epoch has the same hash for the rest of it. 2 = check:
 * the memo's hit is re-verified by hashing and the fresh hash is used. */
#include "eng_geometry_stamps.inc"

static u64 eng_hash_span(const u8* src, u64 n, u64 seed, enum eng_stamp_kind kind)
{
    if (__builtin_expect(s_rr_on > 0, 0)) rsx_replay_span(RSX_REPLAY_SPAN_HASH, src, n);   /* (rsx-replay) check mode */
    const int hm = rsx_he_mode();
    if (hm == 0) return eng_geometry_hash_span(src, n, seed, kind);
    g_rsx_he_calls++; g_rsx_he_call_bytes += n;
    if (n < g_rsx_he_min || n > 0xFFFFFFFFull) return eng_hash_span_raw(src, n, seed);
    rsx_he_ent* he = &g_rsx_he_tab[rsx_he_slot((uintptr_t)src, n, seed)];
    const u32 hep = __atomic_load_n(&g_rsx_he_epoch, __ATOMIC_ACQUIRE);   /* before the hash: a bump during it leaves the entry stale */
    g_rsx_he_lookups++;
    if (he->epoch == hep && he->p == (uintptr_t)src && he->n == (u32)n && he->seed == seed) {
        g_rsx_he_hits++; g_rsx_he_hit_bytes += n;
        if (hm == 1) return he->h;
        const u64 fresh = eng_hash_span_raw(src, n, seed);
        if (fresh != he->h) { rsx_he_note_mismatch(src, n, seed, he->h, fresh, 0); he->h = fresh; }
        return fresh;
    }
    const u64 h = eng_hash_span_raw(src, n, seed);
    he->p = (uintptr_t)src; he->n = (u32)n; he->seed = seed; he->h = h; he->epoch = hep; g_rsx_he_stores++;
    return h;
}

/* ---- (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH ------------------------------------
 * A draw that hits the index and vertex caches still hashes the guest bytes
 * behind them (eng_ic_probe: the index run; eng_pair_try: the remembered vertex
 * spans) to learn they are unchanged. No signal says so without reading them:
 * rsx_wtrack is a constant 0 on Horizon, PPU stores are plain stores, and the
 * SPU PUT path keeps no write generation. Run 109's profile has about 60% of the
 * samples inside that hashing sitting on loads of lines not in the cache (the
 * first line of a span, and the first line of each following page, where the
 * hardware prefetcher restarts). This asks the memory system for those lines
 * earlier. It is only a PRFM (never faults, never waits for the data, whatever
 * the address): the hashes, the decisions and everything submitted are what they
 * were. Bit 0 (1): this draw's remembered vertex spans (the entry's last-used
 * way) while its index run is hashed, and the index run before the table probe:
 * the same bytes the hashes read a moment later, so no traffic the hashes would
 * not make. Bit 1 (2): the draw that followed this one last time -- its index
 * run, vertex spans and cache entries, recorded in this entry by that draw
 * (eng_ic_entry.nx), so one draw of lead; asked for only once the guess has been
 * right twice running (eng_ic_entry.nx.conf), so a wrong guess costs a few lines
 * a few times, not every draw. Mode 2 pays only if the guess is usually right,
 * which only a console run can say ("[rsx-vtx] span prefetch" line of the
 * PS3RECOMP_ENG_DELTA_STATS report, with PS3RECOMP_ENG_SPAN_PREFETCH=3).
 * Default 1; 0 = no hint and no record (the code as before). The hooks in the hot
 * functions are plain stores and unconditional calls to noinline functions (no new
 * branch): compiled with the renderer's profile flags, the functions that match the
 * run85 profile today (eng_pair_try, eng_pair_note, dl_consts_take, ...) still match;
 * sink_end_body (dc_fetch and eng_ic_probe are inlined into it), eng_vc_probe_measured and
 * dl_frame_report_ex already do not. */
#define ENG_SPF_HEAD  512u     /* bytes asked for from the start of a span (8 lines; the hash loop's own prefetch and the hardware take over) */
#define ENG_SPF_REACH 16384u   /* spans are followed this far, by their page heads */
#define ENG_SPF_NOINLINE __attribute__((noinline))
static int s_spf_mode = -1;
static inline int eng_spf_mode(void)
{
    if (__builtin_expect(s_spf_mode < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_SPAN_PREFETCH");
        const int v = e && *e ? atoi(e) : 1;
        s_spf_mode = v < 0 ? 0 : v > 3 ? 3 : v;
        fprintf(stderr, "[rsx engine] (rsx-vtx) span prefetch: mode %d (PS3RECOMP_ENG_SPAN_PREFETCH; 1 this draw, 2 the next draw)\n", s_spf_mode);
    }
    return s_spf_mode;
}
static inline void eng_spf_span(const u8* p, u64 n)
{
    if (!p || !n) return;
    /* Every loop below counts lines from a length, never compares addresses: a wild pointer (a stale record, the top of the
     * address space) only wraps, and the hint is as short as any other. */
    const uintptr_t a = (uintptr_t)p;
    const u32 off = (u32)(a & 63u);
    const u32 hn = n > ENG_SPF_HEAD ? ENG_SPF_HEAD : (u32)n;
    const u32 lines = (hn + off + 63u) >> 6;   /* the lines of the first ENG_SPF_HEAD bytes: at most 17 */
    const uintptr_t first = a - off;
    /* the first four lines have nothing ahead of them (the hash loop's own prefetch runs 320 bytes ahead): the L1; the rest the L2 */
    for (u32 i = 0; i < lines && i < 4u; i++) __builtin_prefetch((const void*)(first + 64u * i), 0, 3);
    for (u32 i = 4u; i < lines; i++) __builtin_prefetch((const void*)(first + 64u * i), 0, 2);
    if (n > ENG_SPF_HEAD) {   /* the heads of the pages after the first: where the hardware prefetcher starts over */
        const u32 rn = n > ENG_SPF_REACH ? ENG_SPF_REACH : (u32)n;
        for (u32 d = (u32)(((a + 4095u) & ~(uintptr_t)4095u) - a); d < rn; d += 4096u) {   /* at most 5 pages */
            if (d >= hn) __builtin_prefetch((const void*)(a + d), 0, 2);
            if (d + 64u < rn) __builtin_prefetch((const void*)(a + d + 64u), 0, 2);
        }
    }
    ds_spf_hint++;
}
/* The merged vertex spans (at most two kept) the draw in flight hashed: what the next
 * draw's predecessor records. Set by eng_vc_probe / eng_pair_try, taken by eng_spf_commit. */
static const u8* s_spf_cv[2];
static u32 s_spf_cvn[2];
static u32 s_spf_ncv;
static ENG_SPF_NOINLINE void eng_spf_cap(u32 k, const u8* p, u64 n)
{
    if (k < 2u) { s_spf_cv[k] = p; s_spf_cvn[k] = n > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)n; if (s_spf_ncv < k + 1u) s_spf_ncv = k + 1u; }
}

/* Word-at-a-time mix for the cache key (the byte-wise FNV of ~200 bytes of
 * attribute description per draw was most of the probe's cost). */
static inline u64 eng_vc_mix(u64 h, u64 v)
{
    h ^= v * 0x9E3779B97F4A7C15ull;
    h = (h << 27) | (h >> 37);
    return h * 0xBF58476D1CE4E5B9ull + 0x94D049BB133111EBull;
}

static void eng_vc_drop(eng_vc_entry* e)
{
    if (e->vbuf) { g.be->vbuf_release(g.be->user, e->vbuf); s_vc_bytes -= e->bytes; }
    e->vbuf = 0; e->bytes = 0;
    e->wbox_ok = 0;   /* (dofov) */
}

/* The table full: keep what was drawn recently, forget the rest. Skinned and
 * streamed geometry lands at a new address every frame, so New Marais adds
 * ~300 keys a frame that are never seen again, and the table used to fill
 * every 5-9 s of the walk and be dropped whole -- the static geometry's
 * persistent buffers with it, which the next two frames then fetched,
 * decoded and staged again. Now the entries not drawn in the last
 * ENG_VC_KEEP frames are dropped and the rest are re-inserted; only when that
 * frees too little does the cache start over as before.
 * PS3RECOMP_ENG_VCACHE_PRUNE=0 (environment or PS3_TOGGLE_FILE, read at
 * each fill) = start over every time, the old way.
 *
 * In a dense street (Erik's dusk session near the Club Bar, 2026-10-24) the
 * table filled every 60-130 frames and twice kept more than half of it
 * (36574 and 46205 keys drawn in the last 60 frames) -- so it started over,
 * dropping every persistent buffer, at 20 fps. Most of those keys were the
 * one-frame ones (skinned characters, streamed geometry: ~300-700 new keys a
 * frame there): an entry without a persistent buffer that was not drawn in
 * the last ENG_VC_KEEP_NEW frames cannot become persistent any more (that
 * takes the same bytes in two different frames in a row) and now goes too.
 * PS3RECOMP_ENG_VCACHE_PRUNE=1 = keep every key drawn in the last 60 frames
 * (v0.2.13); 2 (default) = this. */
#define ENG_VC_KEEP 60u
#define ENG_VC_KEEP_NEW 2u
/* (perf60) PS3RECOMP_ENG_VCACHE_PRUNE=3 (default; 2 = the above): no cliff.
 * With more than half the table drawn in the last 60 frames the cache still
 * "started over": every persistent buffer dropped at once, in the densest
 * scenes, where fetching and decoding everything again costs most (the 20 fps
 * moments above; the limits line of every long session showed the table at its
 * cap). Now the keep window is halved (60, 30, 15 ... 1 frames; entries
 * without a buffer: 1) until the survivors fit in half the table, so what was
 * drawn most recently always stays. Starting over is left for a scene that
 * draws more than half the table in one frame. Same rule for the index cache.
 * PS3RECOMP_ENG_CACHE_TEST_CAP=<keys> (test aid): both tables count as full at
 * that many keys (their real cap otherwise), so a short run exercises this. */
static u32 s_vc_cap = ENG_VC_SIZE / 4u * 3u, s_ic_cap_keys;
static int s_cache_cap_read;
static void eng_cache_cap_init(void);
static eng_vc_entry s_vc_tmp[ENG_VC_SIZE];
static int eng_vc_prune(void)
{
    static int env = -1;
    if (env < 0) { const char* e = getenv("PS3RECOMP_ENG_VCACHE_PRUNE"); env = e ? atoi(e) : 3; }
    const int mode = ps3_toggle_get("PS3RECOMP_ENG_VCACHE_PRUNE", env);
    if (!mode) return 0;
    const u64 pr_t0 = ps3_ft_now();
    const u32 half = s_vc_cap / 3u * 2u;           /* ENG_VC_SIZE / 2 at the real cap */
    u32 kept = 0, keep_old = ENG_VC_KEEP, keep_new = ENG_VC_KEEP_NEW, rounds = 0;
    memcpy(s_vc_tmp, s_vc, sizeof s_vc);
    for (;;) {
        memset(s_vc, 0, sizeof s_vc);
        kept = 0;
        for (u32 i = 0; i < ENG_VC_SIZE; i++) {
            eng_vc_entry* o = &s_vc_tmp[i];
            if (!o->key) continue;
            const u32 keep = (mode >= 2 && !o->vbuf) ? keep_new : keep_old;
            /* a resting key (skip_until) is kept in the first round only */
            if (o->last_frame + keep < g.frames && (rounds || o->skip_until <= g.frames)) {
                eng_vc_drop(o); o->key = 0; continue;
            }
            u32 q = (u32)(o->key ^ (o->key >> 32)) & (ENG_VC_SIZE - 1u);
            while (s_vc[q].key) q = (q + 1) & (ENG_VC_SIZE - 1u);
            s_vc[q] = *o;
            kept++;
        }
        if (kept <= half || mode < 3 || keep_old <= 1u) break;
        keep_old /= 2u; keep_new = 1u; rounds++;
    }
    s_vc_used = kept;
    { static int n = 0; if (PS3_LOG_FIRST(n, 16))
        fprintf(stderr, "[rsx engine] vertex cache full: kept %u recent keys (%.0f MB resident), frame %u, %.2f ms%s\n",
                kept, s_vc_bytes / 1e6, g.frames, (double)(ps3_ft_now() - pr_t0) / 1e6,
                rounds ? " (keep window shortened)" : ""); }
    if (rounds) { static int n = 0; if (PS3_LOG_FIRST(n, 8))
        fprintf(stderr, "[rsx engine] vertex cache: more than %u keys in the last 60 frames -> kept the last %u frames' (%u keys)\n",
                half, keep_old, kept); }
    if (kept > half) rsx_lim_event(RSX_LIM_VCACHE, 1, "vertex cache full of recent keys: starts over");
    return kept <= half;
}

/* Key, then (unless the key is resting) the content hash of the spans. NULL:
 * this draw is not cached. */
static int s_pair_on = -1;
/* PS3RECOMP_ENG_PAIR_HASH (default 1; 0 = no pair memo without a write tracker,
 * as before): where there is no tracker (Horizon: rsx_wt_mode() is 0) the memo
 * validates the spans it remembers by hashing them -- the same chained hash,
 * over the same bytes, the full search computes -- instead of asking which
 * pages were written. It then skips the plan, the key, the table probe and the
 * span merge, never the read of the guest bytes. */
static int s_pair_hash = -1;
static inline int eng_pair_hash_on(void)
{
    if (__builtin_expect(s_pair_hash < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_PAIR_HASH");
        s_pair_hash = !(e && e[0] == '0');
    }
    return s_pair_hash;
}
/* 0 = no memo; 1 = validated by write tracking (as the Windows build always
 * did); 2 = validated by hashing the remembered spans (no tracker). */
static inline int eng_pair_mode(void)
{
    if (__builtin_expect(s_pair_on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_PAIR_MEMO");
        s_pair_on = !(e && e[0] == '0');
    }
    const int wt = (!s_pair_on || s_guest_reader) ? -1 : rsx_wt_mode();
    const int mode = wt < 0 ? 0 : wt == 1 ? 1 : ((wt == 0 || wt == 2) && eng_pair_hash_on()) ? 2 : 0;   /* (rhash) the shadow tracker (2) keeps the hash-validated memo */
    {   /* hz-0.131 (audit): say once which mode the pair memo really runs in, and why if off */
        static int s_said = -1;
        if (__builtin_expect(s_said != mode, 0)) {
            s_said = mode;
            fprintf(stderr, "[rsx engine] pair memo in use: %s\n",
                    mode == 1 ? "write tracking" : mode == 2 ? "content hash (PS3RECOMP_ENG_PAIR_HASH)" :
                    !s_pair_on ? "OFF (PS3RECOMP_ENG_PAIR_MEMO=0)" : s_guest_reader ? "OFF (a guest reader is active)" :
                    wt != 0 ? "OFF (write tracking mode unsupported)" : "OFF (PS3RECOMP_ENG_PAIR_HASH=0)");
        }
    }
    return mode;
}
static inline int eng_pair_on(void) { return eng_pair_mode() != 0; }

/* (rsx5) PS3RECOMP_WTRACK_ARM_SEEN, eng_vc_probe / eng_ic_probe. */
static int eng_wt_arm_seen(void)
{
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) { const char* e = getenv("PS3RECOMP_WTRACK_ARM_SEEN"); on = !(e && *e == '0'); }
    return on;
}
/* (rsx-vtx) PS3RECOMP_ENG_LAZY_HASH (default 1; 0 = hash at every sighting,
 * as before): a key seen for the first time is not hashed. Most first
 * sightings never come back -- skinned and Edge-culled vertices and their
 * indices land at a new address every frame -- and their one hash bought
 * nothing. The second sighting hashes (and, with rsx_wtrack, arms) as the
 * first one did; a buffer becomes persistent one sighting later than before
 * (the third: same bytes in two different frames after the first hash). */
static int s_lazyhash_on = -1;
static inline int eng_lazyhash_on(void)
{
    if (__builtin_expect(s_lazyhash_on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_LAZY_HASH");
        s_lazyhash_on = !(e && e[0] == '0');
    }
    return s_lazyhash_on;
}
/* The merged spans the last eng_vc_probe hashed or queried (for the pair memo). */
static u32 s_vcp_nm;
static const u8* s_vcp_ms[RSX_DSP_NUM_VERTEX_ATTR];
static u64 s_vcp_mn[RSX_DSP_NUM_VERTEX_ATTR];
static eng_vc_entry* eng_vc_probe(const rsx_vertex_layout_plan* layout, u64* content)
{
    const rsx_vertex_fetch_plan* pl = &dc.fetch_plan;
    if (pl->inline_data || !dc.n_refs) return NULL;
    u64 key = eng_vc_mix(0x243F6A8885A308D3ull, ((u64)layout->count << 32) | layout->stride);
    key = eng_vc_mix(key, dc.n_refs);
    struct rsx_vertex_span spans[RSX_DSP_NUM_VERTEX_ATTR];
    u32 nr = 0;
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 a = layout->attrs[slot];
        const rsx_vertex_fetch_attr* f = &pl->attr[a];
        key = eng_vc_mix(key, ((u64)a << 56) ^ ((u64)f->desc.type << 48) ^ ((u64)f->desc.size << 40) ^
                              ((u64)((pl->divider_mask >> a) & 1u) << 39) ^ ((u64)f->desc.frequency << 16) ^
                              ((u64)f->stride << 8) ^ f->elem_size);
        if (f->desc.type && f->desc.size && f->elem_size) {
            if (!f->stable_base) return NULL;          /* resolver path: not a plain span */
            key = eng_vc_mix(key, (u64)(uintptr_t)f->stable_base);
            key = eng_vc_mix(key, ((u64)f->stable_first << 32) | f->stable_last);
            const u64 len = (u64)(f->stable_last - f->stable_first) * f->stride + f->elem_size;
            nr = rsx_vertex_span_add(spans, nr, f->stable_base, f->stable_base + len);
        } else {
            u64 dv[2]; memcpy(dv, f->default_value, sizeof dv);
            key = eng_vc_mix(eng_vc_mix(key, dv[0]), dv[1]);
        }
    }
    if (!key) key = 1;
    u32 p = (u32)(key ^ (key >> 32)) & (ENG_VC_SIZE - 1u);
    eng_vc_entry* e = NULL;
    for (u32 probe = 0; probe < 32; probe++, p = (p + 1) & (ENG_VC_SIZE - 1u)) {
        if (s_vc[p].key == key) { e = &s_vc[p]; break; }
        if (!s_vc[p].key) {
            if (__builtin_expect(!s_cache_cap_read, 0)) eng_cache_cap_init();
            if (s_vc_used >= s_vc_cap) {   /* full: prune, else start over */
                if (eng_vc_prune()) return NULL;
                { static int n = 0; if (PS3_LOG_FIRST(n, 64))
                    fprintf(stderr, "[rsx engine] vertex cache: %u keys, %.0f MB resident -> start over (frame %u)\n",
                            s_vc_used, s_vc_bytes / 1e6, g.frames); }
                for (u32 i = 0; i < ENG_VC_SIZE; i++) eng_vc_drop(&s_vc[i]);
                memset(s_vc, 0, sizeof s_vc); s_vc_used = 0;
                return NULL;
            }
            e = &s_vc[p]; memset(e, 0, sizeof *e); e->key = key; s_vc_used++;
            break;
        }
    }
    if (!e) return NULL;
    ENG_VC_PREDICT(e);
    if (e->skip_until > g.frames) { ds_vc_skip++; return NULL; }
    const int wt = rsx_wt_mode();
    const int rec = wt || eng_pair_mode() == 2;   /* the merged spans, for eng_pair_note */
    if (rec) s_vcp_nm = 0;
    if (!e->seen && eng_lazyhash_on()) { e->unhashed = 1; *content = 0; ds_vc_lazy++; return e; }
    if (rec) {
        s_vcp_nm = nr;
        for (u32 k = 0; k < nr; k++) {
            s_vcp_ms[k] = spans[k].begin;
            s_vcp_mn[k] = (uintptr_t)spans[k].end - (uintptr_t)spans[k].begin;
        }
    }
    /* rsx_wtrack: spans whose pages stayed write-protected hash as they did. */
    int wt_clean = 0;
    if (wt && e->wt_ok) {
        u64 st = 0; wt_clean = 1;
        for (u32 k = 0; k < nr && wt_clean; k++) wt_clean = rsx_wt_query(s_vcp_ms[k], s_vcp_mn[k], &st);
        wt_clean = wt_clean && st == e->wt_stamp;
        if (wt_clean && wt == 1) { *content = e->wt_content; ds_vc_wt_clean++; return e; }
    }
    /* (rsx5) PS3RECOMP_WTRACK_ARM_SEEN (default 1; 0 = arm at every unclean
     * probe, as before): a span is protected only once its entry has been seen
     * before. Most first sightings never come back -- vertices the SPUs (Edge)
     * write into a ring at a new address each frame -- and protecting them cost
     * a VirtualProtect each, plus a write fault on every later SPU store into
     * those pages. A span that does recur is hashed once more and armed then. */
    u64 st = 0; int armed = wt && !wt_clean && (e->seen || !eng_wt_arm_seen());
    if (armed) for (u32 k = 0; k < nr; k++) armed &= rsx_wt_arm(s_vcp_ms[k], s_vcp_mn[k], &st);
    u64 c = RSX_VERTEX_HASH_SEED;
    s_spf_ncv = 0;   /* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH: what this hash reads */
    for (u32 k = 0; k < nr; k++) {
        const u64 len = (uintptr_t)spans[k].end - (uintptr_t)spans[k].begin;
        c = eng_hash_span(spans[k].begin, len, c, ENG_STAMP_VERTEX);
        ds_vc_hashed += len;
        eng_spf_cap(k, spans[k].begin, len);
    }
    if (wt_clean) {                               /* shadow mode */
        if (c != e->wt_content) { rsx_wt_report_miss("vertices", s_vcp_ms[0], (size_t)s_vcp_mn[0]); e->wt_ok = 0; }
        else rsx_wt_note_verified();
    } else if (wt) { e->wt_ok = (u8)armed; e->wt_stamp = st; e->wt_content = c; }
    *content = c;
    return e;
}

static eng_vc_entry* eng_vc_probe_measured(const rsx_vertex_layout_plan* layout,
                                         u64* content, int measure)
{
    const u64 start = measure ? eng_ds_now() : 0;
    eng_vc_entry* entry = eng_vc_probe(layout, content);
    if (measure) ds_vc_ns += eng_ds_now() - start;
    return entry;
}

/* After a fetch: a second sighting of the same bytes in a later frame makes
 * the decoded vertices persistent; changed bytes drop them. */
static void eng_vc_after_fetch(eng_vc_entry* e, u64 content, u32 stride)
{
    const u32 bytes = dc.n_refs * stride;
    if (e->unhashed) {                 /* (rsx-vtx) PS3RECOMP_ENG_LAZY_HASH */
        /* seen once without a hash: this sighting's hash (the second
         * sighting's) is the first one recorded */
        if (e->seen) { e->unhashed = 0; e->content = content; }
        e->seen = 1; e->seen_frame = g.frames; e->last_frame = g.frames;
        return;
    }
    if (e->seen && e->content == content && e->seen_frame != g.frames) {
        if (!e->vbuf) {
            while (s_vc_bytes + bytes > ENG_VC_BUDGET) {      /* evict the stale */
                u32 tries = 0;
                for (; tries < ENG_VC_SIZE; tries++, s_vc_cursor = (s_vc_cursor + 1) & (ENG_VC_SIZE - 1u))
                    if (s_vc[s_vc_cursor].vbuf && s_vc[s_vc_cursor].last_frame + 2 < g.frames) break;
                if (tries == ENG_VC_SIZE) break;
                eng_vc_drop(&s_vc[s_vc_cursor]);
            }
            if (s_vc_bytes + bytes <= ENG_VC_BUDGET) {
                e->vbuf = g.be->vbuf_create(g.be->user, dc.verts, bytes);
                if (e->vbuf) { e->bytes = bytes; e->n = dc.n_refs; e->stride = stride; s_vc_bytes += bytes; ds_vc_new++;
                               e->wbox_ok = s_wide_box && eng_pos_box(dc.verts, &dc.layout, dc.n_refs, e->wbox); }   /* (dofov) */
            }
        }
        e->changes = 0;
    } else if (e->seen && e->content != content) {
        eng_vc_drop(e);
        if (++e->changes >= 3) { e->skip_until = g.frames + 240u; e->changes = 0; }
    }
    e->content = content; e->seen = 1; e->seen_frame = g.frames; e->last_frame = g.frames;
}

/* ---- resident index buffers -------------------------------------------------
 * A vertex-cache hit still decoded the draw's guest indices into references
 * (dc_decode_indices), found their range (rsx_vertex_remap_build_range),
 * rebuilt the triangle list (rsx_draw_engine_write_topology_indices) and
 * copied it into the frame's staging arena -- four passes over ~1.9 M
 * references a New Marais frame for index lists that do not change. An
 * indexed draw is keyed on everything its index list derives from (index
 * array offset, location and width, restart state, base index, primitive,
 * the index batches) and checked by a hash of the raw guest indices; when
 * the same bytes come back in a later frame the rebuilt list goes into a
 * persistent backend buffer (the vertex cache's vbuf_create), and later
 * draws with the same key and bytes skip all four passes. Animated triangle
 * draws can pair a freshly fetched vertex range with that resident list.
 * Only draws whose indices form one range
 * with no restart cut qualify. PS3RECOMP_ENG_ICACHE=0 (live) = off. */
typedef struct {
    u64 key, content;
    u32 ibuf, n_draw;            /* persistent rebuilt index list, its length */
    u32 lo, span, n_src;         /* first vertex id, unique vertices, source references */
    u32 last_frame, seen_frame, skip_until;
    u8 seen, changes;
    u8 wt_ok;                    /* rsx_wtrack: runs armed, wt_content is their hash */
    u8 unhashed;                 /* (rsx-vtx) PS3RECOMP_ENG_LAZY_HASH: seen once, bytes not hashed yet */
    u16 next;                    /* PS3RECOMP_ENG_PREFETCH: the entry the next draw used, index + 1 */
    u8 animated_ready;            /* resident list built with fresh index hashing in the animated path */
    u64 wt_stamp, wt_content;
    /* (rsx-vtx) PS3RECOMP_ENG_PAIR_MEMO: the vertex-cache entry an index-cache
     * hit drew from last time, and what it took to find it (eng_pair_try).
     * (fastdraw) ENG_PAIR_WAYS of them with PS3RECOMP_FASTDRAW2 (one without):
     * the same index list is drawn by more than one pass a frame -- the shadow
     * cascades' position-only layout and the main pass's -- and with one memo
     * each user found the other's entry and took the whole search (dock: ~2,100
     * a frame, 61% of them the entry before last). The ways' signatures sit
     * together, so a lookup reads one line. */
    struct {
        u64 sig[ENG_PAIR_WAYS];  /* eng_pair_sig of that draw (0: none) */
        u64 vkey[ENG_PAIR_WAYS]; /* the vertex-cache entry's key */
        const u8* host[ENG_PAIR_WAYS][2];   /* its merged guest spans (host pointers) */
        u32 len[ENG_PAIR_WAYS][2];
        u32 xgen[ENG_PAIR_WAYS]; /* g_gcm_xlate_gen then */
        u16 vidx[ENG_PAIR_WAYS]; /* its slot in s_vc */
        u8 n[ENG_PAIR_WAYS];     /* spans */
        u8 next;                 /* the way a new signature takes next */
        u8 mru;                  /* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH: the way the last hit or note used */
    } pair;
    /* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH: the guest bytes the draw that followed this
     * entry's draw last time hashed: its first index run and (up to two) vertex spans.
     * Written by that draw (eng_spf_enter / eng_spf_commit), read only to prefetch. */
    struct {
        const u8* idx;
        const u8* v[2];
        u32 idx_n, v_n[2];
        u16 vc;                  /* its vertex-cache entry's slot in s_vc, plus 1 (0: none) */
        u8 nv;                   /* vertex spans recorded (0..2) */
        u8 conf;                 /* the last guesses of idx that were right in a row (0..3) */
    } nx;
} __attribute__((aligned(64))) eng_ic_entry;
_Static_assert(sizeof(eng_ic_entry) == 320, "(rsx-vtx) the successor record fits the five lines an index-cache entry already had");
#define ENG_IC_SIZE   16384u
#define ENG_IC_BUDGET (128ull << 20)
static eng_ic_entry s_ic[ENG_IC_SIZE];
static eng_ic_entry* s_ic_prev;   /* PS3RECOMP_ENG_PREFETCH (ENG_CACHE_PREDICT) */
#ifdef __SWITCH__
/* (texstamps) PS3RECOMP_SINK_PREFETCH (default 0 = off, as before): the Switch's ENG_IC_PREDICT asks for the
 * predicted entry's first line only (ENG_IC_PREFETCH_LAST ends at `next`). A pair-memo hit then reads the pair
 * record in lines 1 (sig), 3 (xgen, vidx) and 4 (n, next, mru) of the 320-byte, 64-byte-aligned entry, which were
 * the cache misses of sink_end_body in the run 190 profile. This asks for those three lines too. Only PRFM hints:
 * nothing is read, so the draws and the cache cannot change. */
_Static_assert(offsetof(eng_ic_entry, pair.sig) / 64u == 1u && offsetof(eng_ic_entry, pair.xgen) / 64u == 3u &&
               offsetof(eng_ic_entry, pair.next) / 64u == 4u, "PS3RECOMP_SINK_PREFETCH names lines 1, 3 and 4 of an index-cache entry by their fields");
static int s_sink_prefetch = -1;
static inline void eng_ic_prefetch_pair_lines(const eng_ic_entry* e)
{
    if (__builtin_expect(s_sink_prefetch < 0, 0)) { const char* v = getenv("PS3RECOMP_SINK_PREFETCH"); s_sink_prefetch = v && *v == '1'; }
    if (!s_sink_prefetch || !e->next) return;
    const char* const p = (const char*)&s_ic[(u16)(e->next - 1u)];
    __builtin_prefetch(p + offsetof(eng_ic_entry, pair.sig), 0, 3);
    __builtin_prefetch(p + offsetof(eng_ic_entry, pair.xgen), 0, 3);
    __builtin_prefetch(p + offsetof(eng_ic_entry, pair.next), 0, 3);
}
#endif
/* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH: s_spf_prev = the previous index-cache draw's entry;
 * s_spf_link = the entry whose record this draw fills (the previous draw's, until it is
 * filled or the draw ends without a hit). */
static eng_ic_entry* s_spf_prev;
static eng_ic_entry* s_spf_link;
/* The index-cache draw is about to look its entry up (eng_ic_probe, runs mapped): its index
 * bytes are asked for before the table probe. */
static ENG_SPF_NOINLINE void eng_spf_runs(const u8* const* runs, u32 esz)
{
    if (!(eng_spf_mode() & 1)) return;
    for (u32 b = 0; b < dc.n_idx && b < 2u; b++) eng_spf_span(runs[b], (u64)dc.idx[b].count * esz);
}
/* The index-cache draw `e` begins (runs: its index runs, esz bytes an index). Asks for
 * the lines its hashes will read, then (guess right twice running) for the ones the draw
 * after it read last time, and notes this draw as that one's successor. keep_cap: the
 * vertex spans were hashed already (the delta path proves a repeat before it takes it),
 * keep them. */
static ENG_SPF_NOINLINE void eng_spf_enter(eng_ic_entry* e, const u8* const* runs, u32 esz, int keep_cap)
{
    const int m = eng_spf_mode();
    if (!m) return;
    if (!keep_cap) s_spf_ncv = 0;
#ifdef ENG_SPF_TEST_POISON
    {   /* host tests only (-DENG_SPF_TEST_POISON=1): every field the hints are made from is garbage (NULL, the top of the address
         * space, unaligned, huge lengths, a way and a slot out of range). The recordings must not change and nothing may fault. */
        static u64 x = 0x9E3779B97F4A7C15ull;
        static const u64 wild[8] = { 0, ~0ull, 0x10, 0xDEADBEEF000ull, 0x7FFFFFFFFFFFull, 1, 0xFFFFFFFFFFFFF000ull, 63 };
        for (int k = 0; k < 3; k++) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
            const u64 r = x >> 11;
            const uintptr_t a = (uintptr_t)((r & 1) ? wild[(r >> 1) & 7] : (r << 3) ^ (r >> 9));
            const u32 l = (r >> 20) & 1 ? (u32)(r >> 24) : ((r >> 21) & 1 ? 0xFFFFFFFFu : (u32)(r >> 30) & 0xFFFu);
            if (k < 2) { e->nx.v[k] = (const u8*)a; e->nx.v_n[k] = l; } else { e->nx.idx = (const u8*)a; e->nx.idx_n = l; }
            if (k == 2) { e->nx.nv = (u8)(r >> 7); e->nx.vc = (u16)(r >> 13); e->nx.conf = 3; e->pair.mru = (u8)(r >> 17); }
        }
    }
#endif
    if (m & 1) {
        const u32 w = e->pair.mru < ENG_PAIR_WAYS ? e->pair.mru : 0u;
        if (e->pair.sig[w]) {
            const u32 n = e->pair.n[w] < 2u ? e->pair.n[w] : 2u;
            for (u32 k = 0; k < n; k++) eng_spf_span(e->pair.host[w][k], e->pair.len[w][k]);
        }
    }
    if (!(m & 2) || !dc.n_idx) return;
    {
        const u8* const run0 = runs[0];
        const u64 bytes0 = (u64)dc.idx[0].count * esz;
        eng_ic_entry* const pv = s_spf_prev;
        s_spf_link = NULL;
        if (pv && pv != e) {
            const int right = pv->nx.idx == run0;
            ds_spf_pred++; ds_spf_right += (u64)right;
            pv->nx.conf = right ? (u8)(pv->nx.conf < 3u ? pv->nx.conf + 1u : 3u) : 0u;
            pv->nx.idx = run0; pv->nx.idx_n = bytes0 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)bytes0;
            pv->nx.nv = 0; pv->nx.vc = 0;   /* the vertex part is this draw's, once it has hit (eng_spf_commit) */
            s_spf_link = pv;
        }
        s_spf_prev = e;
        if (e->nx.idx && e->nx.conf >= 2u) {
            const u32 n = e->nx.nv < 2u ? e->nx.nv : 2u;
            for (u32 k = 0; k < n; k++) eng_spf_span(e->nx.v[k], e->nx.v_n[k]);
            eng_spf_span(e->nx.idx, e->nx.idx_n);
            if (e->nx.vc) {   /* its vertex-cache entry (104 bytes: two lines) */
                const char* v = (const char*)&s_vc[(u16)(e->nx.vc - 1u) & (ENG_VC_SIZE - 1u)];
                __builtin_prefetch(v, 0, 3); __builtin_prefetch(v + 64, 0, 3);
            }
        }
    }
}
/* The draw found its vertices in the cache (v: the vertex-cache entry): what it hashed is what
 * the draw after the previous one will ask for. */
static ENG_SPF_NOINLINE void eng_spf_commit(const eng_vc_entry* v)
{
    eng_ic_entry* const l = s_spf_link;
    if (l && s_spf_ncv) {
        const u32 n = s_spf_ncv < 2u ? s_spf_ncv : 2u;
        for (u32 k = 0; k < n; k++) { l->nx.v[k] = s_spf_cv[k]; l->nx.v_n[k] = s_spf_cvn[k]; }
        l->nx.nv = (u8)n;
        l->nx.vc = v ? (u16)((u32)(v - s_vc) + 1u) : 0u;
    }
    s_spf_link = NULL;
}
static int s_ic_want = -1, s_ic_applied = -2;
/* The current draw: the entry its key found (and the content it hashed to),
 * and whether the index work was skipped for it. */
static eng_ic_entry* s_ic_cur;
static u64 s_ic_cur_content;
static int s_ic_hit, s_ic_ranged;
/* (rnd1) PS3RECOMP_ENG_DELTA: the index runs the last eng_ic_probe mapped (the
 * first four) and, for a pair-memo hit, what dc_fetch found it with. */
static const u8* s_icp_runs[4];
static u32 s_icp_n;
static eng_vc_entry* s_dl_pv;
static u64 s_dl_psig;
static void eng_ic_set(int id, int on) { (void)id; __atomic_store_n(&s_ic_want, on != 0, __ATOMIC_RELAXED); }
static void eng_ic_drop(eng_ic_entry* e)
{
    if (e->ibuf) { g.be->vbuf_release(g.be->user, e->ibuf); s_ic_bytes -= (u64)e->n_draw * 4u; }
    e->ibuf = 0;
}
static void eng_ic_clear(void)
{
    for (u32 i = 0; i < ENG_IC_SIZE; i++) eng_ic_drop(&s_ic[i]);
    memset(s_ic, 0, sizeof s_ic); s_ic_used = 0;
    s_ic_prev = NULL;
    s_spf_link = NULL;
}
static __attribute__((noinline)) int eng_ic_switch(void)
{
    if (__atomic_load_n(&s_ic_want, __ATOMIC_RELAXED) < 0) ps3_toggle_watch(PS3T_ENG_ICACHE, eng_ic_set);
    const int want = __atomic_load_n(&s_ic_want, __ATOMIC_RELAXED);
    if (s_ic_applied >= 0) eng_ic_clear();
    s_ic_applied = want;
    return want;
}
static int eng_ic_on(void)
{
    int on = s_ic_applied;
    if (__builtin_expect(on != __atomic_load_n(&s_ic_want, __ATOMIC_RELAXED), 0)) on = eng_ic_switch();
    return on && g.be->vbuf_create && g.be->vbuf_release && g.be->draw_vbuf_ib;
}
/* (minimap2) The index cache for this draw: it keys and rebuilds a draw with
 * one base index, so not a draw whose packets had several (dc.idx_mixed). */
static inline int eng_ic_ok(void) { return !dc.idx_mixed && eng_ic_on(); }
/* Full: keep the entries drawn in the last ENG_VC_KEEP frames; too many of
 * those: the most recent ones (PS3RECOMP_ENG_VCACHE_PRUNE=3, see eng_vc_prune);
 * else start over. */
static void eng_cache_cap_init(void)
{
    s_ic_cap_keys = ENG_IC_SIZE / 4u * 3u;
    const char* e = getenv("PS3RECOMP_ENG_CACHE_TEST_CAP");
    const u32 v = e ? (u32)strtoul(e, NULL, 0) : 0u;
    if (v >= 64u) {
        if (v < s_vc_cap) s_vc_cap = v;
        if (v / 4u >= 64u && v / 4u < s_ic_cap_keys) s_ic_cap_keys = v / 4u;
        fprintf(stderr, "[rsx engine] PS3RECOMP_ENG_CACHE_TEST_CAP: vertex cache full at %u keys, index cache at %u (test)\n",
                s_vc_cap, s_ic_cap_keys);
    }
    s_cache_cap_read = 1;
}
static void eng_ic_prune(void)
{
    static eng_ic_entry tmp[ENG_IC_SIZE];
    static int env = -1;
    if (env < 0) { const char* e = getenv("PS3RECOMP_ENG_VCACHE_PRUNE"); env = e ? atoi(e) : 3; }
    const int mode = ps3_toggle_get("PS3RECOMP_ENG_VCACHE_PRUNE", env);
    const u32 half = s_ic_cap_keys / 3u * 2u;      /* ENG_IC_SIZE / 2 at the real cap */
    u32 kept = 0, keep_old = 60u, keep_new = 2u, rounds = 0;
    memcpy(tmp, s_ic, sizeof s_ic);
    for (;;) {
        memset(s_ic, 0, sizeof s_ic);
        kept = 0;
        for (u32 i = 0; i < ENG_IC_SIZE; i++) {
            eng_ic_entry* o = &tmp[i];
            if (!o->key) continue;
            const u32 keep = o->ibuf ? keep_old : keep_new;
            if (o->last_frame + keep < g.frames && (rounds || o->skip_until <= g.frames)) {
                eng_ic_drop(o); o->key = 0; continue;
            }
            u32 q = (u32)(o->key ^ (o->key >> 32)) & (ENG_IC_SIZE - 1u);
            while (s_ic[q].key) q = (q + 1) & (ENG_IC_SIZE - 1u);
            s_ic[q] = *o; kept++;
        }
        if (kept <= half || mode < 3 || keep_old <= 1u) break;
        keep_old /= 2u; keep_new = 1u; rounds++;
    }
    s_ic_used = kept;
    if (rounds) { static int n = 0; if (PS3_LOG_FIRST(n, 8))
        fprintf(stderr, "[rsx engine] index cache: more than %u keys in the last 60 frames -> kept the last %u frames' (%u keys)\n",
                half, keep_old, kept); }
    if (kept > half) {
        { static int n = 0; if (PS3_LOG_FIRST(n, 16))
            fprintf(stderr, "[rsx engine] index cache: %u keys -> start over (frame %u)\n", kept, g.frames); }
        rsx_lim_event(RSX_LIM_ICACHE, 1, "index cache full of recent keys: starts over");
        eng_ic_clear();
    }
}
/* The current indexed draw's entry, NULL when it does not qualify. *content
 * is the hash of its raw guest indices. */
static eng_ic_entry* eng_ic_probe(const rsx_dsp_index_array* ia, u32 ia_loc, int restart_en,
                                  u32 restart_val, u32 base_index, u64* content)
{
    const u32 esz = ia->is_u32 ? 4u : 2u;
    u64 key = eng_vc_mix(0x452821E638D01377ull, ((u64)ia->offset << 32) | ((u64)ia_loc << 4) |
                         ((u64)ia->is_u32 << 1) | (u64)(restart_en != 0));
    key = eng_vc_mix(key, ((u64)g.rsx.current_primitive << 32) | base_index);
    key = eng_vc_mix(key, restart_en ? restart_val : 0u);
    key = eng_vc_mix(key, dc.n_idx);
    /* (rsx-vtx) each run mapped once: the loops below used to map it again */
    const u8* runs[ENG_MAX_BATCHES];
    for (u32 b = 0; b < dc.n_idx; b++) {
        const u32 first = dc.idx[b].first, count = dc.idx[b].count;
        key = eng_vc_mix(key, ((u64)first << 32) | count);
        const u64 start = (u64)ia->offset + (u64)first * esz, bytes = (u64)count * esz;
        if (!count || start + bytes > 0x100000000ull) return NULL;
        if (!(runs[b] = eng_guest_ptr(NULL, ia_loc, (u32)start, (u32)bytes))) return NULL;
    }
    /* (rnd1) PS3RECOMP_ENG_DELTA: the runs, for the next draw's proof (dl_consts_ok) */
    s_icp_n = dc.n_idx;
    for (u32 b = 0; b < dc.n_idx && b < 4u; b++) s_icp_runs[b] = runs[b];
    eng_spf_runs(runs, esz);   /* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH: the index bytes are asked for before the table probe */
    if (!key) key = 1;
    u32 p = (u32)(key ^ (key >> 32)) & (ENG_IC_SIZE - 1u);
    eng_ic_entry* e = NULL;
    for (u32 probe = 0; probe < 32; probe++, p = (p + 1) & (ENG_IC_SIZE - 1u)) {
        if (s_ic[p].key == key) { e = &s_ic[p]; break; }
        if (!s_ic[p].key) {
            if (__builtin_expect(!s_cache_cap_read, 0)) eng_cache_cap_init();
            if (s_ic_used >= s_ic_cap_keys) { eng_ic_prune(); return NULL; }
            e = &s_ic[p];
            memset(e, 0, sizeof *e); e->key = key; s_ic_used++;
            break;
        }
    }
    if (!e) return NULL;
    ENG_IC_PREDICT(e);
    eng_spf_enter(e, runs, esz, 0);   /* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH */
    /* (rsx-vtx) PS3RECOMP_ENG_LAZY_HASH: not hashed at its first sighting */
    if (!e->seen && eng_lazyhash_on()) { e->unhashed = 1; *content = 0; ds_ic_lazy++; return e; }
    /* The raw indices' hash -- or, rsx_wtrack, the one they had when their
     * pages were armed, while those stay unwritten. */
    const int wt = rsx_wt_mode();
    int wt_clean = 0;
    if (wt && e->wt_ok) {
        u64 st = 0; wt_clean = 1;
        for (u32 b = 0; b < dc.n_idx && wt_clean; b++)
            wt_clean = rsx_wt_query(runs[b], (size_t)dc.idx[b].count * esz, &st);
        wt_clean = wt_clean && st == e->wt_stamp;
        if (wt_clean && wt == 1) { *content = e->wt_content; ds_ic_wt_clean++; return e; }
    }
    u64 st = 0; int armed = wt && !wt_clean && (e->seen || !eng_wt_arm_seen());   /* (rsx5) as eng_vc_probe */
    u64 c = RSX_INDEX_HASH_SEED;
    if (armed)
        for (u32 b = 0; b < dc.n_idx; b++)
            armed &= rsx_wt_arm(runs[b], (size_t)dc.idx[b].count * esz, &st);
    for (u32 b = 0; b < dc.n_idx; b++) {
        const u64 bytes = (u64)dc.idx[b].count * esz;
        c = eng_hash_span(runs[b], bytes, c, ENG_STAMP_INDEX);
        ds_ic_hashed += bytes;
    }
    if (wt_clean) {                               /* shadow mode */
        if (c != e->wt_content) { rsx_wt_report_miss("indices", eng_guest_ptr(NULL, ia_loc, ia->offset, 4), 4); e->wt_ok = 0; }
        else rsx_wt_note_verified();
    } else if (wt) { e->wt_ok = (u8)armed; e->wt_stamp = st; e->wt_content = c; }
    *content = c;
    return e;
}
/* A second sighting of the same indices in a later frame makes the list
 * resident; changed indices drop it. vbuf_create copies the borrowed list. */
static void eng_ic_after_draw(eng_ic_entry* e, u64 content, u32 n_draw,
                              const u32* indices)
{
    if (e->skip_until > g.frames) return;
    if (e->unhashed) {                 /* (rsx-vtx) PS3RECOMP_ENG_LAZY_HASH, as eng_vc_after_fetch */
        if (e->seen) { e->unhashed = 0; e->content = content; }
        e->seen = 1; e->seen_frame = g.frames; e->last_frame = g.frames;
        return;
    }
    if (e->seen && e->content == content && e->seen_frame != g.frames) {
        if (!e->ibuf && s_ic_ranged && !dc.n_cuts && dc.refs_remapped && dc.n_refs &&
            s_ic_bytes + (u64)n_draw * 4u > ENG_IC_BUDGET)
            rsx_lim_event(RSX_LIM_ICACHE_MB, 0, "index cache byte budget: a list stays uncached (rebuilt every draw)");
        if (!e->ibuf && s_ic_ranged && !dc.n_cuts && dc.refs_remapped && dc.n_refs &&
            s_ic_bytes + (u64)n_draw * 4u <= ENG_IC_BUDGET) {
            e->ibuf = g.be->vbuf_create(g.be->user, indices, n_draw * 4u);
            if (e->ibuf) {
                e->n_draw = n_draw; e->lo = dc.refs[0].vertex_id;
                e->span = dc.n_refs; e->n_src = dc.n_source_refs;
                e->animated_ready = (u8)dc.animated_index_eligible;
                if (e->animated_ready) g.animated_index_cache_used = 1;
                s_ic_bytes += (u64)n_draw * 4u; ds_ic_new++;
            }
        }
        e->changes = 0;
    } else if (e->seen && e->content != content) {
        eng_ic_drop(e);
        if (++e->changes >= 3) { e->skip_until = g.frames + 240u; e->changes = 0; }
    }
    e->content = content; e->seen = 1; e->seen_frame = g.frames; e->last_frame = g.frames;
}

/* The draw's fetch plan. PS3RECOMP_ENG_PLAN_LAYOUT=1 (default 0 = all
 * sixteen attributes decoded and the plan cleared, as before): only the
 * layout's attributes (rsx_vertex_fetch_plan_init_layout). */
static void eng_plan_init(const rsx_vertex_layout_plan* layout)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_PLAN_LAYOUT"); on = !(e && e[0] == '0'); }   /* rsx3: default on */
    if (on) rsx_vertex_fetch_plan_init_layout(&dc.fetch_plan, &g.rsx, layout, eng_guest_ptr, NULL);
    else    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, layout, eng_guest_ptr, NULL);
}
/* Write any consecutive references left out of the scratch array. */
static void dc_refs_fill(void)
{
    if (!dc.refs_lazy) return;
    const u32 lo = dc.refs[0].vertex_id;
    for (u32 i = 1; i < dc.n_refs; i++) { dc.refs[i].vertex_id = lo + i; dc.refs[i].base_index = dc.lazy_base; }
    dc.refs_lazy = 0;
}
/* ---- (rsx-vtx) PS3RECOMP_ENG_PAIR_MEMO ---------------------------------------
 * An index-cache hit whose vertices come from the vertex cache (most of a
 * city frame's draws) still decoded the attribute registers into a fetch
 * plan, mapped every attribute's span, built the vertex-cache key, probed the
 * 4 MB table and merged the spans -- all to find the same entry as last
 * time. The index entry now remembers that entry together with a hash of
 * everything the search reads: the layout, VERTEX_DATA_BASE_OFFSET, the
 * divider operation, the element base, the run (lo, span) and each slot's
 * format, offset and current-value registers. With the hash equal and no IO
 * remap since (g_gcm_xlate_gen), the search would land on the same key, so the
 * entry is taken directly; its spans' pages must still be unwritten
 * (rsx_wtrack, as the probe's clean path asks) with the same version stamp.
 * Anything else -- shadow tracking, a test reader, more than two spans, a
 * changed register, a pruned table -- goes the whole way as before, which
 * records the pair again. Default 1; 0 = the search every time. */
static u64 eng_pair_sig(const rsx_vertex_layout_plan* layout, u32 base_index, const eng_ic_entry* e)
{
    const u32* R = g.rsx.regs;
    u64 h = eng_vc_mix(0x6C62272E07BB0142ull, ((u64)layout->mask << 32) | layout->stride);
    h = eng_vc_mix(h, ((u64)R[0x1738u >> 2] << 32) | R[0x1FC0u >> 2]);   /* VERTEX_DATA_BASE_OFFSET, divider op */
    h = eng_vc_mix(h, ((u64)base_index << 32) | e->lo);
    h = eng_vc_mix(h, ((u64)layout->count << 32) | e->span);
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 a = layout->attrs[slot] & 15u;
        h = eng_vc_mix(h, ((u64)R[(0x1740u >> 2) + a] << 32) | R[(0x1680u >> 2) + a]);   /* VTXFMT, VTXBUF_OFFSET */
        const u32* d = &R[(0x1C00u >> 2) + a * 4u];                                     /* VERTEX_DATA4F_M (current value) */
        h = eng_vc_mix(h, ((u64)d[0] << 32) | d[1]);
        h = eng_vc_mix(h, ((u64)d[2] << 32) | d[3]);
    }
    return h ? h : 1u;
}
/* The remembered vertex-cache entry when it still answers this draw, else NULL. */
static eng_vc_entry* eng_pair_try(const eng_ic_entry* e, u64 sig, const rsx_vertex_layout_plan* layout)
{
    /* (fastdraw) the way holding this signature (one way: way 0, as before) */
    u32 w = 0;
    while (w < s_pair_ways && e->pair.sig[w] != sig) w++;
    if (w == s_pair_ways || !e->pair.sig[w] ||
        e->pair.xgen[w] != __atomic_load_n(&g_gcm_xlate_gen, __ATOMIC_ACQUIRE)) {
        /* (fastdraw) PS3RECOMP_ENG_DELTA_STATS=2: why */
        const int r = !e->pair.sig[0] ? 0 : w == s_pair_ways ? 1 : 2;
        s_dlx_pm[r]++;
        if (r == 1 && s_dlx_psig[1][(u32)(e - s_ic) & 16383u] == sig) s_dlx_pm[7]++;
        return NULL;
    }
    s_pair_way = w;
    eng_vc_entry* ve = &s_vc[e->pair.vidx[w]];
    if (eng_pair_mode() == 2) {
        /* No tracker: the remembered spans are hashed as eng_vc_probe hashes them
         * (the same chain over the same merged spans), and must give the content
         * the entry holds -- what the full search's hit tests too. */
        if (ve->key != e->pair.vkey[w] || !ve->vbuf || ve->unhashed || ve->skip_until > g.frames ||
            ve->n != e->span || ve->stride != layout->stride) {
            s_dlx_pm[3]++;
            return NULL;
        }
        u64 c = RSX_VERTEX_HASH_SEED;
        s_spf_ncv = 0;   /* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH: what this hash reads */
        for (u32 k = 0; k < e->pair.n[w]; k++) {
            c = eng_hash_span(e->pair.host[w][k], e->pair.len[w][k], c, ENG_STAMP_PAIR);
            ds_vc_hashed += e->pair.len[w][k];
            eng_spf_cap(k, e->pair.host[w][k], e->pair.len[w][k]);
        }
        if (c != ve->content) { s_dlx_pm[5]++; return NULL; }
        return ve;
    }
    if (ve->key != e->pair.vkey[w] || !ve->vbuf || !ve->wt_ok || ve->unhashed || ve->skip_until > g.frames ||
        ve->n != e->span || ve->stride != layout->stride || ve->content != ve->wt_content) {
        s_dlx_pm[3]++;
        return NULL;
    }
    u64 st = 0;
    for (u32 k = 0; k < e->pair.n[w]; k++)
        if (!rsx_wt_query(e->pair.host[w][k], e->pair.len[w][k], &st)) { s_dlx_pm[4]++; return NULL; }
    if (st != ve->wt_stamp) { s_dlx_pm[5]++; return NULL; }
    return ve;
}
/* After the whole way found `ve` for an index-cache hit: remember it. */
static void eng_pair_note(eng_ic_entry* e, const eng_vc_entry* ve, u64 sig, u32 xgen)
{
    /* (fastdraw) the way this signature has, else the next one round (one
     * way: way 0, as before) */
    u32 w = 0;
    if (s_pair_ways > 1u) {
        while (w < s_pair_ways && e->pair.sig[w] != sig) w++;
        if (w == s_pair_ways) { w = e->pair.next % s_pair_ways; e->pair.next = (u8)((w + 1u) % s_pair_ways); }
    }
    e->pair.mru = (u8)w;   /* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH */
    e->pair.sig[w] = 0;
    { const u32 ei = (u32)(e - s_ic) & 16383u;   /* (fastdraw) DELTA_STATS=2: the signatures this entry was noted with */
      if (s_dlx_psig[0][ei] != sig) { s_dlx_psig[1][ei] = s_dlx_psig[0][ei]; s_dlx_psig[0][ei] = sig; } }
    const int pmode = eng_pair_mode();   /* 1: tracker; 2: spans validated by hash */
    const int tracked = pmode == 2 ? (!ve->unhashed && ve->vbuf != 0) : ve->wt_ok != 0;
    if (!sig || !tracked || !s_vcp_nm || s_vcp_nm > 2u || !pmode) {
        s_dlx_pn[!sig ? 0 : !tracked ? 1 : !s_vcp_nm ? 2 : s_vcp_nm > 2u ? 3 : 4]++;
        s_dlx_pn[7] += s_vcp_nm;
        return;
    }
    for (u32 k = 0; k < s_vcp_nm; k++) {
        if (s_vcp_mn[k] > 0xFFFFFFFFull) { s_dlx_pn[5]++; return; }
        e->pair.host[w][k] = s_vcp_ms[k]; e->pair.len[w][k] = (u32)s_vcp_mn[k];
    }
    e->pair.n[w] = (u8)s_vcp_nm;
    e->pair.vkey[w] = ve->key;
    e->pair.vidx[w] = (u16)(ve - s_vc);
    e->pair.xgen[w] = xgen;
    e->pair.sig[w] = sig;
}

/* (rsx-vtx) PS3RECOMP_ENG_FETCH_FAST (default 1; 0 = rsx_vertex_fetch_all
 * always): consecutive runs through rsx_vertex_fetch_all_ex. */
static int s_fetch_fast = -1;
static inline int eng_fetch_fast_on(void)
{
    if (__builtin_expect(s_fetch_fast < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_FETCH_FAST");
        s_fetch_fast = !(e && e[0] == '0');
    }
    return s_fetch_fast;
}
/* ---- (edge-gpu) PS3RECOMP_EDGE_GPUSKIN ------------------------------------------
 * The Edge Geometry SPU job defers a skinned segment's skinning and vertex output: its vertex PUT carries a 16-byte stamp and
 * LS garbage instead of the vertexes, and the item (its inputs) is published (engine/runtime/spu/spu_edge_gpu.h). A draw whose
 * attribute reads such bytes either takes the item -- its slots are left out of the CPU fetch and a compute dispatch before the
 * draw fills them (rsx_vulkan_backend.c, edge_slots.comp: bit-identical to this fetch of the bytes the SPU would have written)
 * -- or has it materialized: the CPU model writes the real bytes into guest memory and the draw fetches them as ever. A draw
 * that touches an item skips the index / vertex caches (their hashes would see the stamp and garbage, never the vertexes). */
static int s_eg_on = -1;
#include "rsx_edge_decode.h"
#define ENG_EG_JOBS 8u
static struct {
    int touch;                    /* this draw's attributes start inside the items' bounds */
    u32 lo, hi;                   /* spu_egpu_bounds at the touch test */
    u32 skip;                     /* the slots the dispatch fills */
    u32 n;                        /* jobs */
    rsx_be_edge_job job[ENG_EG_JOBS];
    spu_egpu_item it[ENG_EG_JOBS];
    unsigned long long draws, claimed, mat_draws, fallback, span_unfit, no_be, stale;
} s_eg;
static inline int eng_egpu_on(void)
{
    if (__builtin_expect(s_eg_on < 0, 0)) { const char* e = getenv("PS3RECOMP_EDGE_GPUSKIN"); s_eg_on = e && e[0] == '1' && !e[1]; }
    return s_eg_on && spu_egpu_ready();
}
/* At dc_fetch's start: 1 = an attribute's element 0 lies inside the published items' bounds. */
static int eng_egpu_touch(const rsx_vertex_layout_plan* layout)
{
    spu_egpu_bounds(&s_eg.lo, &s_eg.hi);
    if (s_eg.hi <= s_eg.lo || !vm_base) return 0;
    const u32 base = rsx_dsp_vertex_data_base_offset(&g.rsx);
    for (u32 slot = 0; slot < layout->count; slot++) {
        rsx_dsp_vertex_attr d;
        rsx_dsp_get_vertex_attr(&g.rsx, layout->attrs[slot], &d);
        if (!d.type || !d.size) continue;
        const u8* p = eng_guest_ptr_raw(d.location, base + d.offset, 1);
        if (!p) continue;
        const u32 ea = (u32)(p - vm_base);
        if (ea >= s_eg.lo && ea < s_eg.hi) return 1;
    }
    return 0;
}
/* An item a draw cannot take: its bytes made real in guest memory -- unless its stamp is gone (something wrote its range since:
 * the bytes there are that writer's), when the item is only dropped. */
static void eng_egpu_mat(const spu_egpu_item* it)
{
    if (!spu_egpu_stamp_ok(it, vm_base + it->ea0)) { spu_egpu_revoke(it->ea0, it->seq); s_eg.stale++; return; }
    if (spu_egpu_materialize(it, vm_base + it->ea0)) s_eg.mat_draws++;
}
/* After the plan is prepared: each slot whose span starts in an item is taken (its kind and place fit the item's output, the
 * run is the item's vertexes below numv, the stamp is intact, the GPU may still read the item) or the item is materialized. */
static void eng_egpu_claim(const rsx_vertex_layout_plan* layout, int consecutive)
{
    const rsx_vertex_fetch_plan* pl = &dc.fetch_plan;
    const int can = consecutive && dc.n_refs && g.be->edge_jobs && g.be->edge_jobs(g.be->user, NULL, 0);
    if (!can && consecutive) s_eg.no_be++;
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 a = layout->attrs[slot];
        const rsx_vertex_fetch_attr* f = &pl->attr[a];
        if (!f->desc.type || !f->desc.size || !f->elem_size || !f->stable_base) continue;
        const u32 eaF = (u32)(f->stable_base - vm_base);
        const u64 bytes = (u64)(f->stable_last - f->stable_first) * f->stride + f->elem_size;
        if (eaF >= s_eg.hi || eaF + bytes <= s_eg.lo) continue;
        spu_egpu_item it;
        if (!spu_egpu_find(eaF, &it)) {
            /* starts outside every item: one that holds its end is made real (a span over several: counted) */
            if (spu_egpu_find((u32)(eaF + bytes - 1u), &it)) { eng_egpu_mat(&it); s_eg.span_unfit++; }
            continue;
        }
        const u32 vs = it.fmt == 1 ? 20u : 12u, off = eaF - it.ea0, k = off % vs, v0 = off / vs;
        const u32 cnt = f->stable_last - f->stable_first + 1u;
        u32 kind = 0;
        if (f->desc.type == RSX_VTX_TYPE_FLOAT && f->desc.size <= 4 && !(k & 3u) && k / 4u + f->desc.size <= (it.fmt == 1 ? 5u : 3u))
            kind = f->desc.size;
        else if (f->desc.type == RSX_VTX_TYPE_CMP32 && f->desc.size == 1 && it.fmt == 1 && (k == 12u || k == 16u))
            kind = 5;
        int take = can && kind && f->stride == vs && f->desc.frequency <= 1 && !((pl->divider_mask >> a) & 1u) &&
                   cnt == dc.n_refs && (u64)v0 + cnt <= it.numv && off + bytes <= it.need;
        if (take && !spu_egpu_gpu_ok(&it)) { SPU_EGPU_ADD(too_old, 1); take = 0; }
        if (take && !spu_egpu_stamp_ok(&it, vm_base + it.ea0)) take = 0;   /* (eng_egpu_mat then drops it) */
        if (!take) {
            if (off + bytes > it.need) s_eg.span_unfit++;
            SPU_EGPU_ADD(unfit, 1);
            eng_egpu_mat(&it);
            continue;
        }
        const u32 spec = slot << 8 | kind << 4 | k / 4u;
        u32 j = 0;
        while (j < s_eg.n && !(s_eg.it[j].seq == it.seq && s_eg.job[j].v0 == v0 && !s_eg.job[j].spec[2])) j++;
        if (j == s_eg.n) {
            if (s_eg.n == ENG_EG_JOBS) { eng_egpu_mat(&it); continue; }
            s_eg.n++;
            memset(&s_eg.job[j], 0, sizeof s_eg.job[j]);
            s_eg.it[j] = it;
            s_eg.job[j].hdr = it.hdr; s_eg.job[j].v0 = v0; s_eg.job[j].count = cnt; s_eg.job[j].row0 = 0;
            const u32 back = spu_egpu_gen() - it.gen;
            SPU_EGPU_ADD(lag[back < 3u ? back : 3u], 1);
        }
        u32 sp = 0;
        while (s_eg.job[j].spec[sp]) sp++;
        s_eg.job[j].spec[sp] = spec;
        s_eg.skip |= 1u << slot;
        SPU_EGPU_ADD(taken_slots, 1);
    }
    if (s_eg.skip) s_eg.claimed++;
}
/* Before the draw: the jobs to the backend, or (a draw the backend cannot fill: not indexed over the fetched rows) the items
 * made real and the slots fetched after all. */
static int eng_egpu_submit(int indexed, u32 uploaded)
{
    const u32 n = s_eg.n;
    s_eg.n = 0;
    if (indexed && uploaded == dc.n_verts && !dc.vbuf && g.be->edge_jobs && g.be->edge_jobs(g.be->user, s_eg.job, n)) {
        SPU_EGPU_ADD(jobs, n);
        return 1;
    }
    s_eg.fallback++;
    for (u32 j = 0; j < n; j++) eng_egpu_mat(&s_eg.it[j]);
    s_eg.skip = 0;
    dc_refs_fill();
    return rsx_vertex_fetch_all_ex(&dc.fetch_plan, dc.refs, dc.n_refs, dc.verts, dc.consecutive && eng_fetch_fast_on());
}
void rsx_draw_engine_egpu_report(void)
{
    fprintf(stderr, "[edge-gpu] engine: draws touching items %llu, with slots taken %llu, items made real %llu (dropped, stamp gone "
                    "%llu), draws the backend refused %llu, spans over item ends %llu, draws without a backend that can %llu\n",
            s_eg.draws, s_eg.claimed, s_eg.mat_draws, s_eg.stale, s_eg.fallback, s_eg.span_unfit, s_eg.no_be);
}

static inline void dc_fetch_vertices(const rsx_vertex_layout_plan* layout,
                                     eng_vc_entry* ve, u64 vc_content, int dso, u64 t0)
{
    if (!dc_reserve_verts((u64)dc.n_refs * layout->stride)) {
        dc.fetch_ok = 0;
        return;
    }
    /* A rejected job takes eng_egpu_submit's full CPU refetch. Only the
     * regular indexed Edge path consumes the raw rows on success. */
    if (s_eg.n == 1 && dc.consecutive && dc.refs && !dc.animated_index_eligible &&
        s_eg.job[0].count == dc.n_refs && !s_eg.job[0].row0 && s_replay_capture_enabled == 0) {
        static int decode = -1, pack_defaults, pack_aux, pack_pair;
        if (decode < 0) {
            const char* pair = getenv("PS3_EDGE_PAIR");
            pack_pair = pair && !strcmp(pair,"1");
            const char* aux = getenv("PS3_EDGE_AUX");
            pack_aux = aux && !strcmp(aux,"1");
            const char* literals = getenv("PS3_EDGE_DEFAULTS");
            pack_defaults = literals && !strcmp(literals,"1");
            const char* setting = getenv("PS3_EDGE_DECODE");
            decode = setting && !strcmp(setting,"1") &&
                !getenv("PS3RECOMP_ENG_HUDLOG") && !getenv("PS3RECOMP_ENG_HUDLOG_KEY") &&
                !getenv("PS3RECOMP_FX_LOG");
        }
        if (decode) {
            const u32 first = rsx_vertex_element_index(dc.refs[0].vertex_id, dc.refs[0].base_index, 0, 0);
            const u32 paired = pack_pair ? rsx_edge_pack_interleaved(&dc.fetch_plan, first,
                dc.n_refs, s_eg.skip, &s_eg.job[0].decode, g.be->edge_reserve,
                g.be->user, &s_eg.job[0].source, &s_eg.job[0].interleave) : 0;
            if (paired) s_eg.skip |= paired;
            else s_eg.skip |= rsx_edge_pack_slots(&dc.fetch_plan, first, dc.n_refs, s_eg.skip,
                                             dc.verts, &s_eg.job[0].decode, g.be->edge_reserve,
                                             g.be->user, &s_eg.job[0].source, pack_defaults);
            if (!paired && pack_aux && (!s_eg.job[0].decode || s_eg.job[0].source.word))
                s_eg.skip |= rsx_edge_pack_aux(&dc.fetch_plan, first, dc.n_refs, s_eg.skip,
                                               g.be->edge_reserve, g.be->user, &s_eg.job[0].aux);
        }
    }
    const int fetched = dc.implicit_range && dc.refs_lazy
        ? rsx_vertex_fetch_implicit(&dc.fetch_plan, dc.refs, dc.n_refs,
                                    dc.verts, s_eg.skip, &dc.refs_lazy)
        : rsx_vertex_fetch_all_ex2(&dc.fetch_plan, dc.refs, dc.n_refs,
                                   layout->stride ? dc.verts : NULL,
                                   dc.consecutive && eng_fetch_fast_on(), s_eg.skip);
    if (!fetched) {
        dc.fetch_ok = 0;
        return;
    }
    dc.n_verts = dc.n_refs;
    if (ve) eng_vc_after_fetch(ve, vc_content, layout->stride);
    if (dso) {
        ds.ns_fetch += eng_ds_now() - t0;
        ds.refs += dc.n_source_refs;
        ds.uniq += dc.n_refs;
        ds.slots += (u64)dc.n_refs * layout->count;
        for (u32 slot = 0; slot < layout->count; slot++) {
            const rsx_vertex_fetch_attr* f = &dc.fetch_plan.attr[layout->attrs[slot]];
            const u32 t = f->desc.type < 8 ? f->desc.type : 0, z = f->desc.size <= 4 ? f->desc.size : 0;
            ds.fmt[t][z] += dc.n_refs;
        }
    }
}

static void dc_fetch(const rsx_vertex_layout_plan* layout, int allow_remap)
{
    s_ic_cur = NULL; s_ic_hit = 0; s_ic_ranged = 0; dc.refs_lazy = 0;
    dc.borrowed_indices = NULL;
    dc.consecutive = 0; dc.plan_stale = 0;
    s_dl_pv = NULL; s_dl_psig = 0; s_icp_n = 0;   /* (rnd1) PS3RECOMP_ENG_DELTA */
    s_eg.n = 0; s_eg.skip = 0;   /* (edge-gpu) */
    s_eg.touch = eng_egpu_on() && !dc.inl && layout->stride && eng_egpu_touch(layout);
    if (s_eg.touch) s_eg.draws++;
    /* PS3RECOMP_ENG_ICACHE: an index-only draw whose rebuilt list is resident
     * and whose vertices the vertex cache holds skips the index work. */
    /* (minimap2) eng_ic_ok: not for a draw whose packets had different base
     * indices (the index cache keys and rebuilds a draw with one) */
    if (dc.n_idx && !dc.n_arr && !dc.inl && dc.fetch_ok && allow_remap && layout->stride &&
        eng_ic_ok() && eng_vc_on() && !s_eg.touch) {
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        const u32 ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;
        const u32 base_index = eng_idx_base();
        const int restart_en = rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32);
        /* A fresh index hash is required even if vertex buffers miss. Stamp
         * validation modes still hash the bytes, but their fast modes can skip it. */
        dc.animated_index_eligible = g.animated_index_reuse && s_rr_on <= 0 &&
            g.rsx.current_primitive == RSX_PRIMITIVE_TRIANGLES && dc.n_idx == 1u &&
            !restart_en && rsx_wt_mode() != 1 && rsx_wt_vtx_mode() != 1 && rsx_he_mode() != 1;
        s_ic_cur = eng_ic_probe(&ia, ia_loc, restart_en, rsx_dsp_restart_index(&g.rsx), base_index,
                                &s_ic_cur_content);
        eng_ic_entry* e = s_ic_cur;
        if (e && e->ibuf && e->content == s_ic_cur_content && e->skip_until <= g.frames &&
            dc_reserve_refs(e->span)) {
            /* The references the range remap would have left: span
             * consecutive vertex ids from lo. */
            dc.n_refs = e->span; dc.n_source_refs = e->n_src; dc.refs_remapped = 1; dc.n_cuts = 0;
            dc.layout = *layout;
            dc.consecutive = 1;
            /* (rsx-vtx) PS3RECOMP_ENG_PAIR_MEMO: the vertex entry this index
             * entry drew from last time, when nothing it was found by moved */
            u64 psig = 0; u32 pxgen = 0;
            eng_vc_entry* pv_chk = NULL;   /* (fastdraw) VERIFY: what a later way said */
            if (eng_pair_on()) {
                if (e->pair.sig[0]) __builtin_prefetch(&s_vc[e->pair.vidx[0]], 0, 3);
                pxgen = __atomic_load_n(&g_gcm_xlate_gen, __ATOMIC_ACQUIRE);
                psig = eng_pair_sig(layout, base_index, e);
                eng_vc_entry* pv = eng_pair_try(e, psig, layout);
                /* (fastdraw) PS3RECOMP_ENG_FASTDRAW_VERIFY: a hit from a way past
                 * the first (what one way would have missed) takes the search
                 * below instead, which must find the same entry */
                if (pv && s_pair_way && s_fd_verify) { pv_chk = pv; pv = NULL; s_fd2n.vchk++; }
                if (pv) {
                    if (s_pair_way) s_fd2n.wayn++; else s_fd2n.way0++;   /* (fastdraw) */
                    ENG_VC_PREDICT(pv);
                    dc.refs[0].vertex_id = e->lo; dc.refs[0].base_index = base_index;
                    dc.refs_lazy = e->span > 1u; dc.lazy_base = base_index;
                    dc.plan_stale = 1;
                    pv->last_frame = g.frames;
                    dc.vbuf = pv->vbuf; dc.vbuf_hit = 1; dc.n_verts = dc.n_refs; dc.vce = pv;
                    e->last_frame = g.frames;
                    s_ic_hit = 1; ds_ic_hit++; ds_vc_hit++; ds_pair_hit++;
                    s_dl_pv = pv; s_dl_psig = psig;   /* (rnd1) PS3RECOMP_ENG_DELTA */
                    e->pair.mru = (u8)s_pair_way; eng_spf_commit(pv);   /* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH */
                    if (eng_ds_enabled()) { ds.refs += dc.n_source_refs; ds.uniq += dc.n_refs; }
                    return;
                }
                ds_pair_miss++;
                if (!pv_chk) s_fd2n.miss++;   /* (fastdraw) */
            }
            eng_plan_init(layout);
            rsx_vertex_fetch_plan_set_inline(&dc.fetch_plan, &g.rsx, NULL, 0);
            /* Preparation needs only refs[0] for a non-wrapping consecutive
             * run, including divided attributes. A cache hit never reads the
             * omitted references; a CPU refetch materializes them first. */
            static int lazy_on = -1;
            if (lazy_on < 0) { const char* ev = getenv("PS3RECOMP_ENG_LAZY_REFS"); lazy_on = !(ev && ev[0] == '0'); }
            const int lazy = lazy_on && e->span > 1 &&
                       (u64)rsx_vertex_element_index(e->lo, base_index, 0, 0) + e->span - 1u <= 0x000FFFFFu;
            const u32 nw = lazy ? 1u : e->span;
            for (u32 i = 0; i < nw; i++) { dc.refs[i].vertex_id = e->lo + i; dc.refs[i].base_index = base_index; }
            dc.refs_lazy = lazy; dc.lazy_base = base_index;
            rsx_vertex_fetch_plan_prepare_ex(&dc.fetch_plan, dc.refs, dc.n_refs, 1);
            u64 vc_content = 0;
            eng_vc_entry* ve = eng_vc_probe_measured(layout, &vc_content, eng_ds_enabled());
            if (ve && ve->vbuf && ve->content == vc_content &&
                ve->n == dc.n_refs && ve->stride == layout->stride) {
                if (pv_chk && ve != pv_chk) fd2_pair_vfail("the search found another vertex-cache entry");   /* (fastdraw) */
                ve->last_frame = g.frames;
                dc.vbuf = ve->vbuf; dc.vbuf_hit = 1; dc.n_verts = dc.n_refs; dc.vce = ve;
                e->last_frame = g.frames;
                if (psig) eng_pair_note(e, ve, psig, pxgen);
                eng_spf_commit(ve);   /* (rsx-vtx) PS3RECOMP_ENG_SPAN_PREFETCH */
                s_ic_hit = 1; ds_ic_hit++; ds_vc_hit++;
                if (eng_ds_enabled()) { ds.refs += dc.n_source_refs; ds.uniq += dc.n_refs; }
                return;
            }
            if (pv_chk) fd2_pair_vfail("the search found the vertices changed");   /* (fastdraw) */
            memset(e->pair.sig, 0, sizeof e->pair.sig);
            if (dc.animated_index_eligible && e->animated_ready && e->n_src == dc.idx[0].count &&
                e->n_draw && e->n_draw == e->n_src - e->n_src % 3u) {
                /* The resident list was rebased to this same ascending range.
                 * Fetch the current attributes before submitting that list. */
                const int dso = eng_ds_enabled();
                const u64 fetch_start = dso ? eng_ds_now() : 0;
                dc_refs_fill();
                if (ve) ds_vc_miss++;
                dc_fetch_vertices(layout, ve, vc_content, dso, fetch_start);
                s_ic_hit = 1;
                ds_ic_hit++;
                e->last_frame = g.frames;
                return;
            }
            dc.n_refs = dc.n_source_refs = 0; dc.refs_remapped = 0; dc.refs_lazy = 0;
            dc.consecutive = 0;
        }
        if (s_ic_cur) ds_ic_miss++;
    }

    const int dso = eng_ds_enabled();
    u64 t0 = dso ? eng_ds_now() : 0, t1;
    rsx_vertex_ref_bounds decoded_bounds;
    int have_decoded_bounds = 0;
    u32 direct_span = 0;
    static int dedup = -1;
    if (dedup < 0) dedup = getenv("PS3RECOMP_ENG_DEDUP") ? 1 : 0;
    for (u32 b = 0; b < dc.n_arr && dc.fetch_ok; b++)
        if (!dc_append_array_refs(dc.arr[b].first, dc.arr[b].count))
            dc.fetch_ok = 0;

    if (dc.n_idx && dc.fetch_ok) {
        const u32 base_index = eng_idx_base();   /* (minimap2) the packets', not the register at END */
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        const u32 esz = ia.is_u32 ? 4u : 2u;
        const int restart_en = rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32);
        const u32 restart_val = rsx_dsp_restart_index(&g.rsx);
        /* The index array's location field is a DMA selector, not the
         * rsx_dsp location enum: 0 selects local memory. */
        const u32 ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;

        for (u32 b = 0; b < dc.n_idx && dc.fetch_ok; b++) {
            const u32 first = dc.idx[b].first, count = dc.idx[b].count;
            const u32 bbase = dc_batch_base(b, base_index);   /* (minimap2) */
            const u64 start = (u64)ia.offset + (u64)first * esz;
            const u64 bytes = (u64)count * esz;
            const u8* run = NULL;
            if (count && start <= 0xFFFFFFFFull && bytes <= 0xFFFFFFFFull &&
                start + bytes <= 0x100000000ull)
                run = eng_guest_ptr(NULL, ia_loc, (u32)start, (u32)bytes);
            /* The common case -- the whole run mapped -- in one tight loop
             * per index width: room for every reference reserved up front,
             * no per-index resolver or capacity check. Cuts land at the
             * same reference positions as below. */
            if (run && count) {
                if (!dc_reserve_refs((u64)dc.n_refs + count)) { dc.fetch_ok = 0; break; }
                if (g.index_bounds_enabled && !dedup && allow_remap && dc.n_idx == 1 && !dc.n_refs && !restart_en) {
                    /* Drawstats inspects every original ref before remapping. */
                    if (g.direct_remap_enabled && !dso)
                        direct_span = dc_decode_direct(run, count, ia.is_u32, bbase, &decoded_bounds,
                            g.implicit_range_enabled && layout->stride && !dc.inl && eng_fetch_fast_on(), s_eg.touch);
                    else
                        rsx_vertex_decode_index_run(run, dc.refs, count, ia.is_u32, bbase, &decoded_bounds);
                    dc.n_refs = count;
                    have_decoded_bounds = 1;
                } else if (!dc_decode_indices(run, count, ia.is_u32, restart_en, restart_val, bbase))
                    dc.fetch_ok = 0;
                continue;
            }
            for (u32 i = 0; i < count && dc.fetch_ok; i++) {
                const u8* p = run ? run + (size_t)i * esz
                    : eng_guest_ptr(NULL, ia_loc, ia.offset + (first + i) * esz, esz);
                if (!p) { dc.fetch_ok = 0; break; }
                const u32 index = ia.is_u32
                    ? (((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3])
                    : (u32)((p[0] << 8) | p[1]);
                if (restart_en && index == restart_val) {
                    if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts,
                                              dc.n_refs))
                        dc.fetch_ok = 0;
                    continue;
                }
                if (!dc_push_ref(index, bbase)) dc.fetch_ok = 0;
            }
        }
    }
    if (!dc.fetch_ok) return;

    dc.n_source_refs = dc.n_refs;
    if (dso) { t1 = eng_ds_now(); ds.ns_refs += t1 - t0; t0 = t1; }
    /* Only a topology this engine rebuilds through an index buffer may share
     * repeated references. A line strip or a point list is drawn in the order
     * it arrived, so collapsing duplicates would reorder it. */
    int consecutive = 0;   /* refs = one run of vertex ids (the ranged remap) */
    if (allow_remap && dc.n_refs > 1) {
        u32 unique = dc.n_refs;
        /* Drawstats: how dense each draw's index range is -- the span from its
         * lowest to highest vertex against the unique vertices it uses. A
         * dense range could be fetched whole without deduplicating. */
        u32 span_lo = ~0u, span_hi = 0; int span_same_base = 1;
        if (dso) {
            for (u32 i = 0; i < dc.n_refs; i++) {
                const u32 v = dc.refs[i].vertex_id;
                if (v < span_lo) span_lo = v;
                if (v > span_hi) span_hi = v;
                span_same_base &= dc.refs[i].base_index == dc.refs[0].base_index;
            }
        }
        /* The draw's whole index range first: meshes cover it (see
         * rsx_vertex_remap_build_range), and fetching it in address order
         * skips deduplication, 11.6% of the RSX thread (T-0016).
         * PS3RECOMP_ENG_DEDUP=1 deduplicates always, for an A/B. */
        u32 ranged = direct_span;
        int have_range = direct_span != 0;
        if (!have_range && !dedup)
            have_range = have_decoded_bounds
                ? rsx_vertex_remap_build_range_with_bounds(&dc.ref_remap, dc.refs, dc.n_refs, &decoded_bounds, &ranged)
                : rsx_vertex_remap_build_range(&dc.ref_remap, dc.refs, dc.n_refs, &ranged);
        if (have_range) {
            dc.refs_remapped = 1;
            dc.n_refs = ranged;
            consecutive = 1;
            s_ic_ranged = 1;
        } else if (rsx_vertex_remap_build(&dc.ref_remap, dc.refs, dc.n_refs, &unique)) {
            if (dso && span_same_base) {
                const u64 span = (u64)span_hi - span_lo + 1u;
                ds.span_draws++; ds.span_sum += span; ds.span_uniq += unique;
                ds.span_refs += dc.n_source_refs;
                if (span <= (u64)unique + unique / 4u) ds.span_dense++;
            }
            dc.refs_remapped = unique < dc.n_refs;
            dc.n_refs = unique;
        }
    }

    if (dso) { t1 = eng_ds_now(); ds.ns_remap += t1 - t0; t0 = t1; }
    dc.consecutive = consecutive;   /* (rsx-vtx) for the fetch below and the refetch in sink_end */
    dc.layout = *layout;
    eng_plan_init(layout);
    rsx_vertex_fetch_plan_set_inline(&dc.fetch_plan, &g.rsx, dc.inl, dc.inl_bytes);
    rsx_vertex_fetch_plan_prepare_ex(&dc.fetch_plan, dc.refs, dc.n_refs, consecutive);
    if (s_eg.touch) eng_egpu_claim(layout, consecutive);   /* (edge-gpu) */
    if (dso) { t1 = eng_ds_now(); ds.ns_plan += t1 - t0; t0 = t1; }
    eng_vc_entry* ve = NULL;
    u64 vc_content = 0;
    if (consecutive && layout->stride && eng_vc_on() && !s_eg.touch) {
        ve = eng_vc_probe_measured(layout, &vc_content, dso);
        if (ve && ve->vbuf && ve->content == vc_content &&
            ve->n == dc.n_refs && ve->stride == layout->stride) {
            ve->last_frame = g.frames;
            dc.layout = *layout;
            dc.vbuf = ve->vbuf;
            dc.vbuf_hit = 1;
            dc.vce = ve;   /* (dofov) */
            dc.n_verts = dc.n_refs;
            ds_vc_hit++;
            if (dso) { t1 = eng_ds_now(); ds.ns_fetch += t1 - t0;
                       ds.refs += dc.n_source_refs; ds.uniq += dc.n_refs; }
            return;
        }
        if (ve) ds_vc_miss++;
    }
    dc_fetch_vertices(layout, ve, vc_content, dso, t0);
}

/* ---- sink ---------------------------------------------------------------- */

/* PS3RECOMP_ENG_VPLOG=1: print each distinct (viewport y scale sign, y
 * offset, SHADER_WINDOW 0x1D88, color offset 0x0210, surface clip 0x0200)
 * combination the first time a draw uses it -- which way each pass maps
 * NDC +y to rows. */
static void eng_vplog(const rsx_dispatch* r)
{
    static int on = -1;
    if (on < 0) on = getenv("PS3RECOMP_ENG_VPLOG") ? 1 : 0;
    if (!on) return;
    rsx_dsp_viewport vp; rsx_dsp_get_viewport(r, &vp);
    const u32 win = rsx_dsp_reg(r, 0x1D88), coff = rsx_dsp_reg(r, 0x0210), clip = rsx_dsp_reg(r, 0x0200);
    static u32 seen[64][4]; static int n;
    const u32 key[4] = { vp.scale[1] < 0.0f, win, coff, (u32)vp.translate[1] };
    for (int i = 0; i < n; i++) if (!memcmp(seen[i], key, sizeof key)) return;
    if (n >= 64) return;
    memcpy(seen[n++], key, sizeof key);
    fprintf(stderr, "[eng-vp] scale=(%.1f,%.1f) trans=(%.1f,%.1f) vp=%ux%u@%u,%u win=0x%08X color_off=0x%08X clip=0x%08X\n",
            vp.scale[0], vp.scale[1], vp.translate[0], vp.translate[1], vp.w, vp.h, vp.x, vp.y, win, coff, clip);
}

static void sink_begin(void* user, const rsx_dispatch* r, u32 prim)
{
    (void)user; (void)prim;
    eng_vplog(r);
    dc_reset();
}

/* PS3RECOMP_ENG_BATCH_MERGE (live): a DRAW_ARRAYS / DRAW_INDEX_ARRAY word
 * covers at most 256 vertices, so a big mesh arrives as a run of packets
 * that each continue the last. One that does (first == previous first +
 * count) extends it instead of taking a batch: the reference stream is the
 * same concatenation either way, there are fewer runs to walk, and a mesh
 * of more than ENG_MAX_BATCHES packets is no longer cut short. 0 = one batch
 * per packet. */
static int s_bmerge_on = -1;
static u32 s_batch_lost;   /* packets dropped for want of a batch (logged) */
static void eng_bmerge_set(int id, int v) { (void)id; __atomic_store_n(&s_bmerge_on, v != 0, __ATOMIC_RELAXED); }
static int eng_batch_merge(eng_batch* b, u32 n, u32 first, u32 count)
{
    if (__builtin_expect(s_bmerge_on < 0, 0)) ps3_toggle_watch(PS3T_ENG_BATCH_MERGE, eng_bmerge_set);
    if (!s_bmerge_on || !n) return 0;
    eng_batch* l = &b[n - 1];
    if ((u64)l->first + l->count != first || (u64)l->count + count > 0xFFFFFFFFull) return 0;
    l->count += count;
    return 1;
}
static void eng_batch_lost(void)
{
    s_batch_lost++;
    rsx_lim_event(RSX_LIM_DRAW_BATCHES, 0, "a draw's packet past the per-draw table: dropped");
    static int n = 0;
    if (PS3_LOG_FIRST(n, 8))
        fprintf(stderr, "[rsx engine] draw has more than %u packets: packet dropped (%u so far)\n",
                ENG_MAX_BATCHES, s_batch_lost);
}

static void sink_draw_arrays(void* user, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)user; (void)r;
    dc.n_packets++;
    if (eng_batch_merge(dc.arr, dc.n_arr, first, count)) return;
    if (dc.n_arr >= ENG_MAX_BATCHES) { eng_batch_lost(); return; }
    dc.arr[dc.n_arr].first = first;
    dc.arr[dc.n_arr].count = count;
    dc.arr[dc.n_arr].base = 0u;
    dc.n_arr++;
    if (dc.n_arr > g_rsx_lim[RSX_LIM_DRAW_BATCHES].peak) rsx_lim_use(RSX_LIM_DRAW_BATCHES, dc.n_arr);
}

/* INLINE_ARRAY delivers one finished stream rather than a (first, count)
 * range; queue it as an ordinary consecutive batch and let the fetch plan
 * read the vertices out of it (rsx_vertex_fetch_plan_set_inline). */
static void sink_inline_array(void* user, const rsx_dispatch* r,
                              const u8* data, u32 bytes)
{
    (void)user;
    const u32 stride = rsx_vertex_inline_layout(r, NULL);
    if (!stride || bytes < stride) {
        static int n;
        if (getenv("PS3RECOMP_ENG_DROPLOG") && PS3_LOG_FIRST(n, 6))
            fprintf(stderr, "[rsx engine] inline array dropped: stride=%u bytes=%u\n", stride, bytes);
        return;
    }
    dc.inl = data;
    dc.inl_bytes = bytes;
    dc.n_packets++;
    if (bytes > g_rsx_lim[RSX_LIM_INLINE].peak) rsx_lim_use(RSX_LIM_INLINE, bytes);
    if (dc.n_arr >= ENG_MAX_BATCHES) { eng_batch_lost(); return; }   /* (rsx5) counted like the others */
    dc.arr[dc.n_arr].first = 0;
    dc.arr[dc.n_arr].count = bytes / stride;
    dc.arr[dc.n_arr].base = 0u;
    dc.n_arr++;
}

static void eng_constlog_draw(u32 rt, u32 cw, u32 ch, u32 n, int indexed);

/* (minimap2) Each packet keeps the VERTEX_DATA_BASE_INDEX it was issued with:
 * the hardware applies the register as it stands at each packet, and a title
 * may change it between the packets of one BEGIN/END. inFAMOUS 2's instanced
 * draws (0x0018358C) do: BASE_INDEX = instance * frequency, the template's
 * indices, for every instance, then BASE_INDEX = 0 before END -- read at END,
 * every instance was drawn with base 0 (= instance 0). */
static void sink_draw_index(void* user, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)user;
    dc.n_packets++;
    const u32 base = eng_packet_base(r);
    if (eng_batch_merge(dc.idx, dc_idx_merge_n(base), first, count)) return;
    if (dc.n_idx >= ENG_MAX_BATCHES) { eng_batch_lost(); return; }
    dc_note_base(base);
    dc.idx[dc.n_idx].first = first;
    dc.idx[dc.n_idx].count = count;
    dc.idx[dc.n_idx].base = base;
    dc.n_idx++;
    if (dc.n_idx > g_rsx_lim[RSX_LIM_DRAW_BATCHES].peak) rsx_lim_use(RSX_LIM_DRAW_BATCHES, dc.n_idx);
}

/* Which texture units this draw binds, and from where: a unit naming a
 * registered colour surface samples that live target rather than guest
 * memory (every post-process, shadow and reflection in a PS3 title is a
 * render-to-texture read back through a texture unit), a unit naming a
 * tracked zeta in DEPTH24_D8 samples its snapshot, and everything else is a
 * guest upload (rsx_live_draw.c:5986-6062). */
/* Texture units the current guest fragment program samples: a unit can stay
 * enabled with a stale binding (a shadow pass keeps its own map bound), and a
 * snapshot is only worth taking for one the program reads. */
/* PS3RECOMP_ENG_BIND_UNREAD=1 binds every enabled unit again, read or not (A/B). */
static int eng_bind_unread(void)
{
    static int on = -1;
    if (on < 0) on = getenv("PS3RECOMP_ENG_BIND_UNREAD") ? 1 : 0;
    return on;
}

/* ---- GPU light pass (PS3RECOMP_ENG_GPU_LIGHT=<diffuse off>:<specular off>) ----
 * inFAMOUS 2 lights its frame on the SPUs: the RSX blits the normals target and
 * the depth buffer into two main-memory buffers, an SPU job turns them into
 * diffuse and specular light in place, and the composite samples those two
 * buffers back. Here the blits become GPU copies, the light is computed by the
 * backend's light_pass with the job's own constants (handed over by the port
 * through rsx_draw_engine_gpu_light_data), and the composite's two texture
 * units get its outputs: no write-back flush, no readback, no SPU work. */
static struct {
    int on;                      /* -1 unknown */
    u32 diff_off, spec_off;      /* main-memory offsets of the two buffers */
    u32 n_tex, z_tex, w, h;      /* inputs captured at the blits */
    u32 have;                    /* bit 0 normals, bit 1 depth (this frame) */
    u32 in_seq, out_seq;
    u32 out_diff, out_spec;
    rsx_gpu_light_params params; /* last data from the port */
    int have_params;
} s_gl = { -1 };
static pthread_mutex_t s_gl_lock = PTHREAD_MUTEX_INITIALIZER;

static int eng_gpu_light_on(void)
{
    if (s_gl.on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_GPU_LIGHT");
        s_gl.on = 0;
        if (e && *e) {
            char* d; s_gl.diff_off = (u32)strtoul(e, &d, 16);
            if (*d == ':') { s_gl.spec_off = (u32)strtoul(d + 1, 0, 16); s_gl.on = 1; }
        }
        if (s_gl.on) fprintf(stderr, "[rsx engine] GPU light pass: diffuse 0x%08X specular 0x%08X\n",
                             s_gl.diff_off, s_gl.spec_off);
    }
    return s_gl.on && g.be && g.be->light_pass && g.be->color_snapshot && g.be->depth_snapshot;
}

static float eng_half(const u8* p)
{
    const u32 h = ((u32)p[0] << 8) | p[1];
    const u32 s = h >> 15, e = (h >> 10) & 31u, m = h & 1023u;
    float v = e == 0 ? (float)m / 1024.0f / 16384.0f
            : e == 31 ? 65504.0f
            : ldexpf(1.0f + (float)m / 1024.0f, (int)e - 15);
    return s ? -v : v;
}
static float eng_bef(const u8* p)
{
    const u32 w = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
    float f; memcpy(&f, &w, 4); return f;
}

void rsx_draw_engine_gpu_light_data(const void* frame_be, const void* lights_be, u32 count)
{
    const u8* f = (const u8*)frame_be;
    const u8* l = (const u8*)lights_be;
    if (!f || (!l && count)) return;
    rsx_lim_use(RSX_LIM_GPU_LIGHTS, count);
    if (count > RSX_GPU_LIGHT_MAX) {
        rsx_lim_event(RSX_LIM_GPU_LIGHTS, 0, "more lights than the GPU light pass holds: the rest are not lit");
        count = RSX_GPU_LIGHT_MAX;
    }
    rsx_gpu_light_params p;
    memset(&p, 0, sizeof p);
    for (int i = 0; i < 16; i++) p.m[i] = eng_bef(f + 0x10 + i * 4);
    p.scale = eng_bef(f + 0x98);
    u32 n = 0;
    for (u32 i = 0; i < count; i++) {
        const u8* r = l + i * 0x30;
        const u32 type = ((u32)r[0x14] << 24) | ((u32)r[0x15] << 16) | ((u32)r[0x16] << 8) | r[0x17];
        if (type != 1 && type != 2) continue;      /* the job ignores any other type */
        p.light[n].pos[0] = eng_bef(r + 0); p.light[n].pos[1] = eng_bef(r + 4); p.light[n].pos[2] = eng_bef(r + 8);
        p.light[n].type = (float)type;
        p.light[n].col[0] = eng_half(r + 0x0C); p.light[n].col[1] = eng_half(r + 0x0E); p.light[n].col[2] = eng_half(r + 0x10);
        p.light[n].inner  = eng_half(r + 0x20); p.light[n].outer  = eng_half(r + 0x22);
        p.light[n].cone_a = eng_half(r + 0x24); p.light[n].cone_b = eng_half(r + 0x26);
        p.light[n].dir[0] = eng_half(r + 0x28); p.light[n].dir[1] = eng_half(r + 0x2A); p.light[n].dir[2] = eng_half(r + 0x2C);
        p.light[n].near_  = eng_half(r + 0x2E);
        n++;
    }
    p.count = (float)n;
    pthread_mutex_lock(&s_gl_lock);
    s_gl.params = p;
    s_gl.have_params = 1;
    pthread_mutex_unlock(&s_gl_lock);
}

/* At an NV3089 blit: is it one of the light job's inputs? Then take a GPU copy
 * of its source; returns 1 when the guest write-back can be skipped too. */
static int eng_gpu_light_blit(u32 location, u32 offset, u32 pitch, int dst_local, u32 dst_offset)
{
    if (dst_local != 0 || !eng_gpu_light_on()) return 0;
    const int is_n = dst_offset >= s_gl.diff_off && dst_offset < s_gl.diff_off + pitch;
    const int is_z = dst_offset >= s_gl.spec_off && dst_offset < s_gl.spec_off + pitch;
    if (!is_n && !is_z) return 0;
    if (is_n && dst_offset == s_gl.diff_off) {
        u32 best = ENG_INVALID;
        for (u32 i = 0; i < g.n_surfaces; i++) {
            const eng_surface* sf = &g.surfaces[i];
            if (!sf->handle || sf->location != location || sf->fmt != RSX_BE_FMT_R8G8B8A8) continue;
            const u32 row = pitch ? pitch : sf->w * 4u;
            if (offset < sf->offset || offset >= sf->offset + row) continue;
            if (best == ENG_INVALID || sf->stamp > g.surfaces[best].stamp) best = i;
        }
        if (best == ENG_INVALID) return 0;
        const u32 snap = g.be->color_snapshot(g.be->user, g.surfaces[best].handle);
        if (!snap) return 0;
        s_gl.n_tex = snap; s_gl.w = g.surfaces[best].w; s_gl.h = g.surfaces[best].h;
        s_gl.have |= 1u;
    }
    if (is_z && dst_offset == s_gl.spec_off) {
        for (u32 i = 0; i < g.n_zdepths; i++) {
            eng_zdepth* z = &g.zdepths[i];
            if (!z->handle || z->location != location) continue;
            const u32 row = pitch ? pitch : z->w * 4u;
            if (offset < z->offset || offset >= z->offset + row) continue;
            rsx_draw_engine_occl_main_snapshot_begin();
            const u32 snap = g.be->depth_snapshot(g.be->user, z->handle, z->w, z->h);
            rsx_draw_engine_occl_main_snapshot_end();
            if (!snap) return 0;
            if (s_gl.z_tex && g.be->texture_release) g.be->texture_release(g.be->user, s_gl.z_tex);
            s_gl.z_tex = snap;
            s_gl.have |= 2u;
            break;
        }
    }
    if (s_gl.have == 3u) { s_gl.have = 0; s_gl.in_seq++; }
    /* The copies are read by more than the light job (the SSAO job reads all
     * 720 depth rows, and runs with the light pass on hung after melee hits
     * when the normals copy was left stale), so both are still written back;
     * PS3RECOMP_ENG_GPU_LIGHT_NOWB=1 skips the normals one (A/B). */
    /* With the SSAO on the GPU too (PS3RECOMP_ENG_GPU_SSAO), no SPU job reads
     * either copy any more, so neither needs the flush and the readback. */
    { static int nowb = -1, ssao = -1;
      if (nowb < 0) nowb = getenv("PS3RECOMP_ENG_GPU_LIGHT_NOWB") ? 1 : 0;
      if (ssao < 0) { const char* e = getenv("PS3RECOMP_ENG_GPU_SSAO"); ssao = (e && *e) ? 1 : 0; }
      return ssao || (nowb && is_n); }
}

/* At an NV3089 blit: may the guest-memory copy itself be skipped? With both GPU
 * passes on, eng_gpu_light_blit already skips the write-back of the source
 * target, so the blit would copy the same stale VRAM bytes into the light job's
 * two buffers every frame -- 2 x 3.6 MB of memmove on the RSX thread (~9% of it
 * in the docks walk, 2026-11-08 ETW profile) -- for buffers that no SPU job
 * reads any more and whose texture units the engine binds to the GPU outputs.
 * PS3RECOMP_ENG_GPU_LIGHT_SKIPCOPY=0 keeps the copy. */
/* set by rsx_draw_engine_write_back_to: its last call skipped the write-back for a light input */
static int s_gl_wb_skipped;
int rsx_draw_engine_gpu_light_dst_dead(int dst_local, u32 dst_offset, u32 pitch)
{
    static int on = -1, ssao = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_GPU_LIGHT_SKIPCOPY"); on = e ? atoi(e) : 1; }
    if (ssao < 0) { const char* e = getenv("PS3RECOMP_ENG_GPU_SSAO"); ssao = (e && *e) ? 1 : 0; }
    if (!on || !ssao || !s_gl_wb_skipped || dst_local != 0 || !g.ready || !eng_gpu_light_on()) return 0;
    return (dst_offset >= s_gl.diff_off && dst_offset < s_gl.diff_off + pitch) ||
           (dst_offset >= s_gl.spec_off && dst_offset < s_gl.spec_off + pitch);
}

/* ---- GPU SSAO (PS3RECOMP_ENG_GPU_SSAO=<local offset of the AO texture>) ----
 * Same idea for the title's SSAO job: the port hands over the constants of its
 * passes, the backend runs them from the light path's depth and normals
 * copies, and the texture unit that samples the AO buffer gets the result. */
static struct {
    int on;
    u32 off;
    u8 consts[512]; u32 bytes, fw, fh, hw, hh;
    int have;
    u32 out, out_seq;
    int hd_on;          /* (ripples) PS3RECOMP_ENG_GPU_SSAO_HD; -1 not read yet */
    u32 hd, hd_seq;     /* the backend's half depth and the run it was asked after */
} s_gs = { -1, .hd_on = -1 };

void rsx_draw_engine_gpu_ssao_data(const void* consts, u32 bytes, u32 full_w, u32 full_h,
                                   u32 half_w, u32 half_h)
{
    if (!consts || !bytes || bytes > sizeof s_gs.consts) return;
    pthread_mutex_lock(&s_gl_lock);
    memcpy(s_gs.consts, consts, bytes);
    s_gs.bytes = bytes; s_gs.fw = full_w; s_gs.fh = full_h; s_gs.hw = half_w; s_gs.hh = half_h;
    s_gs.have = 1;
    pthread_mutex_unlock(&s_gl_lock);
}

static int eng_gpu_ssao_on(void)
{
    if (s_gs.on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_GPU_SSAO");
        s_gs.on = (e && *e) ? 1 : 0;
        if (s_gs.on) { s_gs.off = (u32)strtoul(e, 0, 16);
                       fprintf(stderr, "[rsx engine] GPU SSAO: AO texture at local 0x%08X\n", s_gs.off); }
    }
    return s_gs.on;
}

/* The passes for this sequence of light inputs, run once per sequence (by
 * whichever reader comes first). 1 when s_gs.out is this sequence's. */
static int eng_gpu_ssao_run(void)
{
    if (!eng_gpu_light_on() || !g.be->ssao_pass || !s_gl.in_seq || !s_gl.n_tex || !s_gl.z_tex) return 0;
    if (s_gs.out_seq != s_gl.in_seq) {
        u8 c[512]; u32 bytes, fw, fh, hw, hh;
        pthread_mutex_lock(&s_gl_lock);
        const int have = s_gs.have;
        memcpy(c, s_gs.consts, sizeof c); bytes = s_gs.bytes;
        fw = s_gs.fw; fh = s_gs.fh; hw = s_gs.hw; hh = s_gs.hh;
        pthread_mutex_unlock(&s_gl_lock);
        if (!have) return 0;
        const u32 out = g.be->ssao_pass(g.be->user, s_gl.z_tex, s_gl.n_tex, c, bytes, fw, fh, hw, hh);
        if (!out) return 0;
        s_gs.out = out; s_gs.out_seq = s_gl.in_seq;
    }
    return 1;
}

static u32 eng_gpu_ssao_texture(const rsx_dsp_texture* t)
{
    if (!eng_gpu_ssao_on() || t->location != RSX_LOCATION_LOCAL || t->offset != s_gs.off) return 0;
    return eng_gpu_ssao_run() ? s_gs.out : 0;
}

/* (ripples, GitHub #18 "missing water ripples") The SSAO job's first pass
 * leaves a half-res linear depth in main memory (f32, half_w x half_h, label
 * 136: notes/ssao, ssao_gpu.h pass E), and the title samples that buffer
 * outside the SSAO too: the water-ripple particles (FX_PARTICLE_WATER_RIPPLE,
 * FP 28d0265d451f8cc9, drawn with FUNC_ADD_SIGNED into the 320x180 offset
 * map the water reads) compare it with their own depth and KIL where the
 * scene is nearer. With the SSAO on the GPU the job does no tile work, so the
 * buffer kept what it held at boot (0 under most of the screen): every ripple
 * fragment was killed and a bolt into the water left no rings. The backend's
 * passes make the same depth (ssao_half_depth); a unit that samples the
 * job's buffer -- main memory, X32_FLOAT, the passes' half size and pitch --
 * gets that instead. PS3RECOMP_ENG_GPU_SSAO_HD=0: the guest buffer (old). */
static int eng_gpu_ssao_hd_match(const rsx_dsp_texture* t)
{
    if (t->location != RSX_LOCATION_MAIN || (t->format & RSX_TEX_FMT_BASE_MASK) != RSX_TEX_FMT_X32_FLOAT) return 0;
    if (!eng_gpu_ssao_on()) return 0;
    if (s_gs.hd_on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_GPU_SSAO_HD");
        s_gs.hd_on = e ? atoi(e) != 0 : 1;
    }
    if (!s_gs.hd_on || !g.be->ssao_half_depth) return 0;
    const u32 hw = __atomic_load_n(&s_gs.hw, __ATOMIC_RELAXED), hh = __atomic_load_n(&s_gs.hh, __ATOMIC_RELAXED);
    return hw && t->width == hw && t->height == hh && (!t->pitch || t->pitch == hw * 4u);
}
static u32 eng_gpu_ssao_half_depth(const rsx_dsp_texture* t)
{
    if (!eng_gpu_ssao_hd_match(t) || !eng_gpu_ssao_run()) return 0;
    if (s_gs.hd_seq != s_gs.out_seq || !s_gs.hd) {
        s_gs.hd = g.be->ssao_half_depth(g.be->user);
        s_gs.hd_seq = s_gs.out_seq;
    }
    if (s_gs.hd) {   /* once per (program, address): which effects read it */
        static u64 seen[8]; static u32 ns;
        const u64 key = eng_current_fp_structural() ^ t->offset;
        u32 k = 0; while (k < ns && seen[k] != key) k++;
        if (k == ns && ns < 8) { seen[ns++] = key;
            fprintf(stderr, "[rsx engine] GPU SSAO: the half depth at main 0x%08X (%ux%u, fp %016llx) reads the GPU passes' (h%u)\n",
                    t->offset, t->width, t->height, (unsigned long long)eng_current_fp_structural(), s_gs.hd); }
    }
    return s_gs.hd;
}

/* The texture a composite unit gets instead of the guest buffer, or 0. */
static u32 eng_gpu_light_texture(const rsx_dsp_texture* t)
{
    if (t->location != RSX_LOCATION_MAIN || !eng_gpu_light_on()) return 0;
    const int want_spec = t->offset == s_gl.spec_off;
    if (t->offset != s_gl.diff_off && !want_spec) return 0;
    if (!s_gl.in_seq || !s_gl.n_tex || !s_gl.z_tex) return 0;
    if (s_gl.out_seq != s_gl.in_seq) {
        rsx_gpu_light_params p;
        pthread_mutex_lock(&s_gl_lock);
        const int have = s_gl.have_params;
        p = s_gl.params;
        pthread_mutex_unlock(&s_gl_lock);
        if (!have) return 0;
        p.width = (float)s_gl.w; p.height = (float)s_gl.h;
        u32 spec = 0;
        const u32 diff = g.be->light_pass(g.be->user, s_gl.n_tex, s_gl.z_tex, s_gl.w, s_gl.h,
                                          &p, (u32)sizeof p, &spec);
        if (!diff || !spec) return 0;
        s_gl.out_diff = diff; s_gl.out_spec = spec; s_gl.out_seq = s_gl.in_seq;
    }
    const u32 tex = want_spec ? s_gl.out_spec : s_gl.out_diff;
    const u32 view = g.be->surface_view ? g.be->surface_view(g.be->user, tex, t->remap & 0xFFFFu, t->format) : 0;
    return view ? view : tex;
}

static u32 eng_fp_tex_mask(void)
{
    const eng_fp_memo* fp = NULL;
    if (!eng_guest_programs(NULL, &fp)) return 0xFFFFu;
    return fp->tex_mask;
}

/* PS3RECOMP_ENG_FBFETCH: is unit u (sampling the draw's own target
 * target_slots[k] == own_slot) one the pipeline may read from attachment k?
 * Records it in s_fbf and returns 1 (the unit stays unbound for now). */
static int eng_fbf_candidate(u32 u, const rsx_dsp_texture* t, const u32* target_slots,
                             u32 n_targets, u32 own_slot)
{
    int mode = __atomic_load_n(&s_fbf_mode, __ATOMIC_RELAXED);   /* (lowend) watched from eng_fbf_init */
    /* Unset: on when the targets are scaled on either axis (PS3_RES_SCALE,
     * PS3_ASPECT) -- rsx_fp_wpos_scale() is 1 only when both axes are. */
    if (mode < 0) mode = rsx_fp_wpos_scale() != 1.0f;
    if (!mode || !g.be->surface_view || u >= 16 || t->cubemap || t->dimension != 2) return 0;
    u32 k = 0;
    while (k < n_targets && target_slots[k] != own_slot) k++;
    if (k >= n_targets || k > 3) return 0;
    s_fbf.cand |= 1u << u;
    s_fbf.att[u] = (u8)k;
    rsx_texture_component_remap(t->remap & 0xFFFFu, t->format & 0x9Fu, s_fbf.sel[u]);
    s_fbf.slot[u] = own_slot; s_fbf.remap[u] = t->remap & 0xFFFFu; s_fbf.fmt[u] = t->format;
    return 1;
}

/* After eng_pipeline_get: the candidates the program did not let read the
 * attachment get the copy, as before. */
static void eng_fbf_fallback(u32 textures[RSX_BE_MAX_TEXTURES])
{
    const u32 left = s_fbf.cand & ~s_fbf.applied;
    if (!left) return;
    for (u32 u = 0; u < 16; u++) {
        if (!((left >> u) & 1u)) continue;
        const u32 snap = g.be->color_snapshot(g.be->user, g.surfaces[s_fbf.slot[u]].handle);
        if (!snap) continue;
        const u32 view = g.be->surface_view(g.be->user, snap, s_fbf.remap[u], s_fbf.fmt[u]);
        textures[u] = view ? view : snap;
    }
}

/* The depth-bounds test (NV4097_SET_DEPTH_BOUNDS_TEST_ENABLE 0x0380, MIN
 * 0x0384, MAX 0x0388): a fragment survives only where the depth ALREADY
 * STORED at its pixel lies in [min, max] -- the fragment's own depth plays no
 * part, and the depth test need not be on (RPCS3 binds the zeta for it even
 * then). inFAMOUS 2 bounds its sun-visibility mask, one full-screen triangle
 * per shadow cascade (fp 55295a0f6cc1985b; [0, .987], [.986, .996], [.995, 1]
 * in New Marais), and every light volume and occlusion volume to the depth
 * span of its box. Ignored, those passes reached every pixel their geometry
 * covers: shadow and light shapes far from where they belong.
 *
 * Metal has no usable depth bounds (setDepthTestMinBound:maxBound: is macOS
 * 26+ and traps on Apple M4 GPUs), so the fragment program does the test:
 * the depth buffer's 24-bit copy -- the A8R8G8B8 one the light and occlusion
 * volumes already read, so no extra resolve (an R32F copy cost ~9% of the
 * dusk walk's frame rate) -- goes on a texture unit the program does not sample
 * (rsx_fp_apply_depth_bounds reads it at the pixel and discards), the bounds
 * on the float4 after fp_alpha. A bound of [0, 1] is no bound. Returns the
 * texture mask with that unit added; s_dbz says what eng_pipeline_get and the
 * constants need. PS3RECOMP_ENG_DEPTH_BOUNDS=0 (live) ignores the test, as
 * before. PS3RECOMP_ENG_DBOUNDS_LOG=1: each distinct (fp, min, max), once. */
static u32 eng_depth_bounds_prepare(u32 zslot, const rsx_be_render_state* rs, u32 target, u32 n_verts,
                                    u32 tex_mask, u32 textures[RSX_BE_MAX_TEXTURES],
                                    rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES])
{
    s_dbz.unit = 0;
    if (__builtin_expect(__atomic_load_n(&s_dbounds_on, __ATOMIC_RELAXED) < 0, 0))
        ps3_toggle_watch(PS3T_ENG_DEPTH_BOUNDS, eng_dbounds_set);
    if (!(rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_ENABLE) & 1u) || zslot == ENG_INVALID ||
        !__atomic_load_n(&s_dbounds_on, __ATOMIC_RELAXED))
        return tex_mask;
    /* (rnd1) PS3RECOMP_ENG_DELTA: from here the answer depends on the depth
     * buffer's state (a copy exists only once it was written since the clear) */
    s_tex_volatile = 1;
    float mn, mx;
    { const u32 a = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MIN), b = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MAX);
      memcpy(&mn, &a, 4); memcpy(&mx, &b, 4); }
    /* Saturated into the depth format's range, as the hardware does (RPCS3
     * clamp_depth_bounds_value); NaN reads as 0. */
    mn = mn > 0.0f ? (mn < 1.0f ? mn : 1.0f) : 0.0f;
    mx = mx > 0.0f ? (mx < 1.0f ? mx : 1.0f) : 0.0f;
    if (mn <= 0.0f && mx >= 1.0f) return tex_mask;
    const eng_fp_memo* fpm = NULL;
    if (!eng_guest_programs(NULL, &fpm) || !fpm) return tex_mask;
    { static int lg = -1; if (lg < 0) lg = getenv("PS3RECOMP_ENG_DBOUNDS_LOG") ? 1 : 0;
      if (lg) {
          static u64 seen[512]; static u32 ns;
          u32 a, b; memcpy(&a, &mn, 4); memcpy(&b, &mx, 4);
          const u64 key = fpm->structural ^ ((u64)a << 32) ^ b;
          u32 k = 0; while (k < ns && seen[k] != key) k++;
          if (k == ns && ns < 512) { seen[ns++] = key;
              fprintf(stderr, "[dbounds] frame %u fp %016llx min %.7f max %.7f ztest %u zwrite %u target 0x%08X %ux%u verts %u\n",
                      g.frames, (unsigned long long)fpm->structural, mn, mx, rs->depth_test, rs->depth_write,
                      g.surfaces[target].offset, g.surfaces[target].w, g.surfaces[target].h, n_verts); } } }
    /* A unit the program neither samples nor has declared as a cube or a
     * volume (rsx_fp_apply_depth_bounds reads it as a Texture2D). */
    rsx_dsp_texture tex[RSX_DSP_NUM_TEXTURES];
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) rsx_dsp_get_texture(&g.rsx, u, &tex[u]);
    const u32 busy = fpm->sampled_units | eng_cube_mask(tex) | eng_volume_mask(tex);
    int unit = -1;
    for (int u = RSX_BE_MAX_TEXTURES - 1; u >= 0 && unit < 0; u--) if (!((busy >> u) & 1u)) unit = u;
    /* The copy of what the passes so far stored; a depth-bounded draw that
     * also writes depth is tested against the depth before it, as one draw
     * on the hardware is. No copy (nothing drawn since the clear): unbounded. */
    const u32 snap = unit >= 0 ? eng_zdepth_snapshot_rgba8(zslot) : 0;
    if (!snap) {
        static u32 said;
        if (said++ < 4) fprintf(stderr, "[rsx engine] depth bounds %.4f..%.4f not applied (fp %016llx: %s)\n",
                                mn, mx, (unsigned long long)fpm->structural, unit < 0 ? "no free texture unit" : "no depth copy");
        return tex_mask;
    }
    textures[unit] = snap;
    memset(&samplers[unit], 0, sizeof samplers[unit]);
    s_dbz.unit = (u32)unit + 1u; s_dbz.mn = mn; s_dbz.mx = mx;
    return tex_mask | (1u << unit);
}

/* ---- cube units (2026-11-14, the New Marais dusk report) -------------------
 * inFAMOUS 2's deferred composite (FP f384f111ad5956ba) takes ALL of its
 * ambient from an 8x8 A8R8G8B8 cube on unit 8 (local 0x0F2EAF00, linear,
 * pitch 32, crossbar 0xAA93 -- bytes the title writes, not a render target),
 * sampled by the normal, times fpc[9].x (1: stencil bit 7, the characters) or
 * fpc[11].x (0.35: the world); unit 9 is the reflection cube. Without it every
 * pixel that neither the sun nor a point light reaches is RGB 0 -- a street in
 * shadow, a facade, Cole's unlit side -- while the lit ones look right.
 *
 * sink_bind_textures tries, before the guest texture, a depth buffer, a colour
 * target, a GPU light or SSAO output at the unit's address. Each of those is a
 * 2D image, and a TextureCube slot given a 2D image gets the backend's 1x1
 * black cube (vk_eng_image_infos). A colour target matches at ANY size, and a
 * target is only forgotten when the 64-slot table is full (a session peaks at
 * ~27), so a target the title once placed at a cube's address would take that
 * cube for the rest of the session.
 *
 * Each (unit, address, kind) found is reported once with PS3RECOMP_ENG_CUBELOG=1;
 * without it, only the first one and only with PS3RECOMP_ENG_CUBE_GUEST=0 (the
 * case that leaves the unit black).
 * PS3RECOMP_ENG_CUBE_GUEST (live, default on since v0.5.5; =0 = the old order):
 * a square cube unit reads the cube in guest memory whatever else is at its
 * address (a 2D image can never serve it). v0.5.4 players saw shadowed streets
 * go black after a long session: the composite's ambient cube took a target.
 * PS3RECOMP_ENG_CUBELOG=1: F9 (the playlog MARK; this takes the key from
 * PS3RECOMP_ENG_HUDLOG_KEY) reports the composite's next draw: per cube unit
 * the registers, what shares its address, the guest bytes per byte lane
 * (min/max/mean: is the title's cube itself black?), the handle bound, and the
 * ambient scales fpc[9]/fpc[11] and sun colour fpc[15] it was handed. */
static int s_cubelog = -1;     /* -1 unread */
static int s_cube_armed;       /* F9 seen: report the composite's next draw */
static int s_cube_rep;         /* this draw reports */
static const char* const k_cube_kind[] = { "nothing", "colour target", "depth buffer", "GPU light output", "GPU SSAO output" };

/* What else sits at a cube's address: 0 nothing, 1 a colour target (the
 * newest), 2 a depth buffer, 3 a GPU light output, 4 the GPU SSAO output. */
static int eng_cube_alias(const rsx_dsp_texture* t, u32* sw, u32* sh, u32* age)
{
    *sw = *sh = *age = 0;
    if (t->location == RSX_LOCATION_MAIN && s_gl.on > 0 && (t->offset == s_gl.diff_off || t->offset == s_gl.spec_off)) return 3;
    if (t->location == RSX_LOCATION_LOCAL && s_gs.on > 0 && t->offset == s_gs.off) return 4;
    for (u32 i = 0; i < g.n_zdepths; i++)
        if (g.zdepths[i].handle && g.zdepths[i].location == t->location && g.zdepths[i].offset == t->offset) {
            *sw = g.zdepths[i].w; *sh = g.zdepths[i].h; *age = s_surf_clock - g.zdepths[i].stamp;
            return 2;
        }
    if (eng_surface_maybe(t->location, t->offset)) {
        int best = -1;
        for (u32 i = 0; i < g.n_surfaces; i++)
            if (g.surfaces[i].handle && g.surfaces[i].location == t->location && g.surfaces[i].offset == t->offset &&
                (best < 0 || g.surfaces[i].stamp > g.surfaces[best].stamp)) best = (int)i;
        if (best >= 0) {
            *sw = g.surfaces[best].w; *sh = g.surfaces[best].h; *age = s_surf_clock - g.surfaces[best].stamp;
            return 1;
        }
    }
    return 0;
}

/* Once a draw, before its units: the env, the toggle, F9. */
static void eng_cube_draw_begin(void)
{
    if (__builtin_expect(s_cubelog < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_CUBE_GUEST");
        __atomic_store_n(&s_cube_guest, !(e && *e == '0'), __ATOMIC_RELAXED);   /* default on */
        ps3_toggle_watch(PS3T_ENG_CUBE_GUEST, eng_cube_guest_set);
        const char* l = getenv("PS3RECOMP_ENG_CUBELOG");
        s_cubelog = l && *l && *l != '0';
        if (s_cubelog) fprintf(stderr, "[cubelog] on: F9 reports the next lighting composite's cube units\n");
    }
    s_cube_rep = 0;
    if (!s_cubelog) return;
    if (__atomic_load_n(&g_rsx_hudlog_key, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_rsx_hudlog_key, 0, __ATOMIC_RELAXED);
        s_cube_armed = 1;
        rsx_logf("[cubelog] F9 at frame %u: the next composite draw (fp %016llx) follows\n",
                 g.frames, (unsigned long long)ENG_SHADE_BACKFACE_FP);
    }
    s_cube_rep = s_cube_armed && eng_current_fp_structural() == ENG_SHADE_BACKFACE_FP;
}

/* A cube unit's lookup: reports what shares its address; 1 = bind the guest
 * cube now (PS3RECOMP_ENG_CUBE_GUEST), 0 = the usual lookups. */
static int eng_cube_unit(u32 u, const rsx_dsp_texture* t)
{
    const int square = t->width && t->width == t->height;
    const int guest = square && __atomic_load_n(&s_cube_guest, __ATOMIC_RELAXED) > 0;
    static struct { u32 key, gen, zgen; int kind; } m[RSX_BE_MAX_TEXTURES];
    const u32 key = t->offset ^ (t->location << 31);
    u32 sw = 0, sh = 0, age = 0;
    int kind;
    if (u < RSX_BE_MAX_TEXTURES && !s_cube_rep && m[u].key == key && m[u].gen == s_surf_gen && m[u].zgen == s_dl_zgen) {
        kind = m[u].kind;
    } else {
        kind = eng_cube_alias(t, &sw, &sh, &age);
        if (u < RSX_BE_MAX_TEXTURES) { m[u].key = key; m[u].gen = s_surf_gen; m[u].zgen = s_dl_zgen; m[u].kind = kind; }
        static u64 seen[16]; static u32 ns;
        const u64 sk = ((u64)key << 8) ^ ((u64)u << 3) ^ (u64)kind;
        u32 i = 0; while (i < ns && seen[i] != sk) i++;
        /* quiet by default: every new one with PS3RECOMP_ENG_CUBELOG=1, else
         * one line a session and only when the guest cube is off */
        if (kind && i == ns && ns < 16 && (s_cubelog > 0 || (!guest && ns == 0))) { seen[ns++] = sk;
            fprintf(stderr, "[rsx engine] cube unit %u (%u:0x%08X %ux%u fmt 0x%02X, fp %016llx) shares its address with a %s"
                            " %ux%u (last bound %u target binds ago): %s\n",
                    u, t->location, t->offset, t->width, t->height, t->format,
                    (unsigned long long)eng_current_fp_structural(), k_cube_kind[kind], sw, sh, age,
                    guest ? "PS3RECOMP_ENG_CUBE_GUEST reads the guest cube"
                          : "the unit is given that 2D image and reads a 1x1 black cube (PS3RECOMP_ENG_CUBE_GUEST=0; unset = the guest cube)");
        }
    }
    if (s_cube_rep) {
        const u32 span = eng_texture_span(t->format, t->width, t->height, t->mipmaps, t->pitch, 1);
        const u8* src = span ? eng_guest_ptr(NULL, t->location, t->offset, span) : NULL;
        u32 mn[4] = { 255, 255, 255, 255 }, mx[4] = { 0, 0, 0, 0 }; double sum[4] = { 0, 0, 0, 0 };
        for (u32 i = 0; src && i < span; i++) {
            const u32 v = src[i], l = i & 3u;
            if (v < mn[l]) mn[l] = v;
            if (v > mx[l]) mx[l] = v;
            sum[l] += v;
        }
        const double n = span ? span / 4.0 : 1.0;
        rsx_logf("[cubelog] frame %u unit %u: loc %u off 0x%08X fmt 0x%02X %ux%u mips %u pitch %u remap 0x%08X ctl0 0x%08X;"
                 " at its address: %s %ux%u (%u binds ago); %s\n",
                 g.frames, u, t->location, t->offset, t->format, t->width, t->height, t->mipmaps, t->pitch, t->remap,
                 t->control0, k_cube_kind[kind], sw, sh, age,
                 guest ? "CUBE_GUEST on: guest cube bound" : (kind ? "CUBE_GUEST off: that 2D image is bound" : "guest cube bound"));
        if (src)
            rsx_logf("[cubelog]   guest bytes (%u, byte lanes 0..3 in memory order): min %u %u %u %u  max %u %u %u %u  mean %.1f %.1f %.1f %.1f\n",
                     span, mn[0], mn[1], mn[2], mn[3], mx[0], mx[1], mx[2], mx[3], sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n);
        else rsx_logf("[cubelog]   guest bytes: not readable (span %u)\n", span);
    }
    return guest;
}

static u32 sink_bind_textures(const u32* target_slots, u32 n_targets,
                              u32 current_zslot,
                              u32 textures[RSX_BE_MAX_TEXTURES],
                              rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES])
{
    u32 mask = 0;
    s_fbf.cand = 0; s_fbf.applied = 0;
    s_tex_volatile = 0;   /* (rnd1) PS3RECOMP_ENG_DELTA: set below by every state-dependent path */
    eng_cube_draw_begin();   /* PS3RECOMP_ENG_CUBE_GUEST / _CUBELOG */
    const u32 fp_reads = eng_bind_unread() ? 0xFFFFu : eng_fp_tex_mask();
    const rsx_dsp_texture* units = eng_draw_textures();
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        /* (rsx5) the skip test before the copy of the decoded unit (same
         * test, same code after it): copying all sixteen units' state per
         * draw to look at two fields of each was ~1% of the RSX thread */
        if (!units[u].enabled || !(fp_reads >> u & 1u)) continue;
        rsx_dsp_texture t = units[u];
        /* A unit left enabled by an earlier draw but not sampled by this
         * program is skipped (as upstream's sink_bind_textures does): binding
         * it costs a cache check and a hash, and a unit left on the depth
         * buffer a depth resolve. Since each depth write invalidates the
         * resolved copy, inFAMOUS 2's forward materials (FP 3e92fd7ffdfc0f5f,
         * tex0 x constant, depth writes on, a stale unit on the zeta) paid a
         * render-pass break and a full-screen decode per draw: ~1000 a frame,
         * ~45 ms of GPU. */
        if (!t.enabled || !(fp_reads >> u & 1u)) continue;
        mask |= 1u << u;
        eng_decode_sampler(t.filter, t.wrap, t.control0, &samplers[u]);
        samplers[u].border = eng_border_class(t.format, t.border_color);
        /* Wrap modes that read SET_TEXTURE_BORDER_COLOR (4 BORDER, 5 CLAMP,
         * 7 MIRROR_ONCE_BORDER, 8 MIRROR_ONCE_CLAMP) with a colour the
         * backends cannot express (they sample one of transparent black,
         * opaque black, opaque white): each distinct (program, unit, format,
         * wrap, border) is reported once. PS3RECOMP_ENG_BORDERLOG=0 silences,
         * =2 also reports the expressible ones. */
        { static int on = -1; if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_BORDERLOG"); on = e ? atoi(e) : 1; }
          const u32 ws = t.wrap & 0xFu, wt = (t.wrap >> 8) & 0xFu, wr = (t.wrap >> 16) & 0xFu;
          #define ENG_WRAP_USES_BORDER(w) ((w) == 4u || (w) == 5u || (w) == 7u || (w) == 8u)
          const u32 b = t.border_color, cls = samplers[u].border;
          const int exact = cls == 1 || cls == 2 ||
                            (cls == 0 && (b == 0 || ((t.format & 0x9Fu) >= 0x90u && (t.format & 0x9Fu) <= 0x93u && !(b & 0xFFFFFFu))));
          if (on && (!exact || on >= 2) && (ENG_WRAP_USES_BORDER(ws) || ENG_WRAP_USES_BORDER(wt) ||
                     (t.dimension == 3 && ENG_WRAP_USES_BORDER(wr)))) {
              static u64 seen[64]; static u32 ns;
              const u64 fk = eng_current_fp_structural();
              const u64 key = fk ^ ((u64)u << 59) ^ ((u64)t.format << 48) ^ ((u64)(t.wrap & 0xF0F0Fu) << 20) ^ b;
              u32 k = 0; while (k < ns && seen[k] != key) k++;
              if (k == ns && ns < 64) { seen[ns++] = key;
                  fprintf(stderr, "[rsx engine] border wrap: fp %016llx unit %u fmt 0x%02X %ux%u addr 0x%08X border 0x%08X -> %s\n",
                          (unsigned long long)fk, u, t.format, t.width, t.height, t.wrap, b,
                          cls == 2 ? "opaque white" : cls == 1 ? "opaque black" : cls == 3 ? "edge clamp (INEXACT)" : exact ? "transparent black" : "transparent black (INEXACT)"); } }
          #undef ENG_WRAP_USES_BORDER
        }
        /* PS3RECOMP_ENG_SIGNLOG=1: units bound with SET_TEXTURE_FILTER's
         * signed bits (a,r,g,b at [28..31]) or SET_TEXTURE_ADDRESS's
         * UNSIGNED_REMAP_BIASED (bit 12), once per (unit, format, address). */
        { static int on = -1; if (on < 0) on = getenv("PS3RECOMP_ENG_SIGNLOG") ? 1 : 0;
          if (on && ((t.filter >> 28) || ((t.wrap >> 12) & 1u))) {
              static u64 seen[256]; static u32 ns;
              const u64 key = ((u64)u << 56) ^ ((u64)(t.filter >> 28) << 48) ^ ((u64)((t.wrap >> 12) & 1u) << 44) ^ ((u64)t.format << 32) ^ t.offset;
              u32 k = 0; while (k < ns && seen[k] != key) k++;
              if (k == ns && ns < 256) { seen[ns++] = key;
                  fprintf(stderr, "[sign] unit %u signed=0x%X biased=%u fmt 0x%02X %ux%u loc %u off 0x%08X remap 0x%08X filter 0x%08X addr 0x%08X\n",
                          u, t.filter >> 28, (t.wrap >> 12) & 1u, t.format, t.width, t.height, t.location, t.offset, t.remap, t.filter, t.wrap); } } }

        /* A cube unit reads the guest cube straight away (eng_cube_unit;
         * default since v0.5.5). PS3RECOMP_ENG_CUBE_GUEST=0: the lookups
         * below, as before. */
        if (t.cubemap && eng_cube_unit(u, &t)) {
            textures[u] = eng_texture_slot(t.location, t.offset, t.format, t.width, t.height,
                                           t.mipmaps, t.pitch, 1, t.remap & 0x1FFFFu, 1u);
            if (!textures[u]) s_tex_volatile = 1;   /* (rnd1) a failed texture may be made at the next bind */
            continue;
        }
        /* A depth-format texture over a depth buffer reads that depth buffer,
         * even when a colour target is bound at the same address too: a
         * depth-only pass (inFAMOUS 2's sun shadow cascades) leaves a dummy
         * colour target there with its colour mask off. The colour search
         * below took that never-written target first, so the shadow maps read
         * as 0, every compare passed, the sun-visibility mask (display buffer
         * R) came out 1 everywhere, and every surface facing away from the sun
         * got the composite's unclamped sun x N.L -- negative -- on top of its
         * ambient: the black facades and dark Cole at dusk.
         * PS3RECOMP_ENG_DEPTH_TEX_FIRST=0 restores the old order. */
        { static int on = -1; if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_DEPTH_TEX_FIRST"); on = e ? atoi(e) : 1; }
          const u32 zb = t.format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
          if (on && zb >= RSX_TEX_FMT_DEPTH24_D8 && zb <= RSX_TEX_FMT_DEPTH24_D8 + 3u) {
              for (u32 i = 0; i < g.n_zdepths; i++)
                  if (g.zdepths[i].handle && g.zdepths[i].location == t.location &&
                      g.zdepths[i].offset == t.offset && current_zslot != i) {
                      s_tex_volatile = 1;
                      const u32 snap = eng_zdepth_snapshot_sized(i, t.width, t.height);
                      if (snap) textures[u] = snap;
                      break;
                  }
              if (textures[u]) continue;
          } }
        /* The same for a colour-format read (A8R8G8B8 / the 0x9E variant) of a
         * depth buffer that a colour target shares the address with: the
         * memory holds whichever was written last. inFAMOUS 2's menu builds a
         * half-resolution depth (0x0F770000) by depth export with a dummy
         * colour target there (colour mask 0), then its lit particles -- the
         * debris round Cole -- test themselves against those depth bytes by
         * hand. The colour search below took the never-written target, the
         * depth came out 0 and every debris particle discarded itself. A depth
         * buffer written after the colour target was last bound wins.
         * PS3RECOMP_ENG_DEPTH_COLOR_NEWEST=0 restores colour-first. */
        { static int on = -1; if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_DEPTH_COLOR_NEWEST"); on = e ? atoi(e) : 1; }
          const u32 cb = t.format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
          if (on && (cb == 0x85u || cb == 0x9Eu)) {
              for (u32 i = 0; i < g.n_zdepths; i++) {
                  const eng_zdepth* z = &g.zdepths[i];
                  /* (rnd1) a depth buffer at this address: had_write and the
                   * stamps move with every draw, so the answer may too */
                  if (z->handle && z->location == t.location && z->offset == t.offset) s_tex_volatile = 1;
                  if (!z->handle || !z->had_write || z->location != t.location || z->offset != t.offset) continue;
                  int newest = 1;
                  for (u32 k = 0; k < g.n_surfaces && newest; k++)
                      if (g.surfaces[k].handle && g.surfaces[k].location == t.location &&
                          g.surfaces[k].offset == t.offset && g.surfaces[k].stamp > z->stamp) newest = 0;
                  if (newest) {
                      const u32 snap = eng_zdepth_snapshot_rgba8_sized(i, t.width, t.height);
                      if (snap) {
                          const u32 view = g.be->surface_view
                              ? g.be->surface_view(g.be->user, snap, t.remap & 0xFFFFu, t.format) : 0;
                          textures[u] = view ? view : snap;
                          static u32 seen[16]; static u32 ns;
                          u32 k = 0; while (k < ns && seen[k] != (t.offset ^ u)) k++;
                          if (k == ns && ns < 16) { seen[ns++] = t.offset ^ u;
                              fprintf(stderr, "[rsx engine] unit %u (fmt 0x%02X %ux%u) at loc %u 0x%08X reads the depth buffer"
                                              " written after the colour target there (fp %016llx, depth %ux%u)\n",
                                      u, t.format, t.width, t.height, t.location, t.offset,
                                      (unsigned long long)eng_current_fp_structural(), z->w, z->h); }
                      }
                  }
                  break;
              }
              if (textures[u]) continue;
          } }
        /* Several targets can share an address (one per size/format). Take
         * the one whose size matches the texture, else the newest; never one
         * this draw writes -- reading a target a pass is writing is undefined
         * on every API, and an MRT set writes more than one of them. */
        int sampled = -1, own_hit = 0, own_slot = -1;
        /* eng_surface_maybe: no target at this address at all -> the search
         * below finds nothing (most units sample plain textures). */
        if (eng_surface_maybe(t.location, t.offset))
        for (u32 i = 0; i < g.n_surfaces; i++) {
            if (!g.surfaces[i].handle || g.surfaces[i].location != t.location ||
                g.surfaces[i].offset != t.offset)
                continue;
            int own = 0;
            for (u32 k = 0; k < n_targets; k++) if (target_slots[k] == i) own = 1;
            if (own) {
                own_hit = 1;
                if (g.surfaces[i].w == t.width && g.surfaces[i].h == t.height) own_slot = (int)i;
                continue;
            }
            const int fits = g.surfaces[i].w == t.width && g.surfaces[i].h == t.height;
            if (sampled < 0) { sampled = (int)i; continue; }
            const int best_fits = g.surfaces[sampled].w == t.width && g.surfaces[sampled].h == t.height;
            if (fits > best_fits || (fits == best_fits && g.surfaces[i].stamp > g.surfaces[sampled].stamp))
                sampled = (int)i;
        }
        if (own_hit && sampled >= 0 && !(g.surfaces[sampled].w == t.width && g.surfaces[sampled].h == t.height))
            sampled = -1;   /* only a stale alias of the target being written */
        /* A read-modify-write pass samples the very target it draws into;
         * bind a copy taken just before this draw instead of guest memory,
         * which never sees GPU-rendered pixels. */
        if (sampled < 0 && own_slot >= 0 && g.be->color_snapshot && (eng_fp_tex_mask() >> u & 1u)) {
            s_tex_volatile = 1;   /* (rnd1) a copy of the target as it is now, or the attachment */
            /* PS3RECOMP_ENG_FBFETCH: read the attachment itself if the
             * program allows (decided with the pipeline; the copy is taken
             * after eng_pipeline_get otherwise -- eng_fbf_fallback). */
            if (eng_fbf_candidate(u, &t, target_slots, n_targets, (u32)own_slot)) continue;
            const u32 snap = g.be->color_snapshot(g.be->user, g.surfaces[own_slot].handle);
            /* PS3RECOMP_ENG_CSNAP_LOG=1: which programs copy their own target
             * (first 400 such binds in world frames), with scissor and mask. */
            { static int on = -1, n; if (on < 0) on = getenv("PS3RECOMP_ENG_CSNAP_LOG") ? 1 : 0;
              if (on && n < 400 && g.guest_draws > 1000) { n++;
                  const u32 sh = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL), sv = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
                  fprintf(stderr, "[csnap] fp %016llx unit %u target 0x%08X %ux%u scissor %u,%u %ux%u cmask 0x%08X\n",
                          (unsigned long long)eng_current_fp_structural(), u, g.surfaces[own_slot].offset,
                          g.surfaces[own_slot].w, g.surfaces[own_slot].h, sh & 0xFFFFu, sv & 0xFFFFu, sh >> 16, sv >> 16,
                          rsx_dsp_reg(&g.rsx, M_COLOR_MASK)); } }
            if (snap) {
                const u32 view = g.be->surface_view
                    ? g.be->surface_view(g.be->user, snap, t.remap & 0xFFFFu, t.format)
                    : 0;
                textures[u] = view ? view : snap;
                continue;
            }
        }
        if (sampled >= 0) {
            u32 src = g.surfaces[sampled].handle;
            /* (fx12) PS3RECOMP_FX_GLOW=1: a draw into a target kept at the
             * guest's size reads a larger one (the lit picture at the
             * internal resolution, the particles at PS3RECOMP_FX_RES) through
             * a copy averaged down to that target's guest size, taken now:
             * the game's taps then land where they land on a PS3. Volatile
             * either way (the copy follows the target; the mode is live). */
            if (n_targets && g.surfaces[target_slots[0]].keep && !g.surfaces[sampled].keep && g.be->color_reduce) {
                s_tex_volatile = 1;
                if (__atomic_load_n(&s_glow_mode, __ATOMIC_RELAXED) == 1) {
                    const u32 r = g.be->color_reduce(g.be->user, src, g.surfaces[sampled].w, g.surfaces[sampled].h);
                    if (r) src = r;
                }
            }
            const u32 view = g.be->surface_view
                ? g.be->surface_view(g.be->user, src, t.remap & 0xFFFFu, t.format)
                : 0;
            textures[u] = view ? view : src;
            /* PS3RECOMP_ENG_TEXLOG=1 also names the first 300 render-target
             * reads: which target a unit's address resolved to, and whether
             * the texture's size matched it. */
            { static int on = -1; static int n;
              if (on < 0) on = getenv("PS3RECOMP_ENG_TEXLOG") ? 1 : 0;
              if (on && n < 300) { n++;
                  fprintf(stderr, "[rsx texlog] draw into 0x%08X: unit %u fmt 0x%02X %ux%u remap 0x%04X loc %u off 0x%08X -> surface %ux%u h%u view h%u%s\n",
                          n_targets ? g.surfaces[target_slots[0]].offset : 0u, u, t.format, t.width, t.height,
                          t.remap & 0xFFFFu, t.location, t.offset, g.surfaces[sampled].w, g.surfaces[sampled].h,
                          g.surfaces[sampled].handle, view,
                          (g.surfaces[sampled].w == t.width && g.surfaces[sampled].h == t.height) ? "" : " SIZE MISMATCH"); } }
            continue;
        }
        const u32 base_fmt = t.format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
        { static int dbg = -1; if (dbg < 0) dbg = getenv("PS3RECOMP_ENG_ZTEX_LOG") ? 1 : 0;
          if (dbg) for (u32 i = 0; i < g.n_zdepths; i++)
              if (g.zdepths[i].location == t.location && g.zdepths[i].offset == t.offset) {
                  static u32 seen[32]; static u32 ns;
                  const u32 key = (u << 16) ^ t.format ^ (t.remap << 8);
                  u32 k = 0; while (k < ns && seen[k] != key) k++;
                  if (k == ns && ns < 32) { seen[ns++] = key;
                      fprintf(stderr, "[rsx engine] depth-address texture unit=%u fmt=0x%02X base=0x%02X remap=0x%04X %ux%u zcur=%d\n",
                              u, t.format, base_fmt, t.remap & 0xFFFF, t.width, t.height, current_zslot == i); }
              } }
        if (base_fmt == RSX_TEX_FMT_DEPTH24_D8) {
            for (u32 i = 0; i < g.n_zdepths; i++)
                if (g.zdepths[i].location == t.location &&
                    g.zdepths[i].offset == t.offset && current_zslot != i) {
                    s_tex_volatile = 1;   /* (rnd1) */
                    const u32 snap = eng_zdepth_snapshot_sized(i, t.width, t.height);
                    if (snap) textures[u] = snap;
                    break;
                }
            if (textures[u]) continue;
        }
        /* A colour format over a depth buffer reads the depth bytes (fog,
         * depth-of-field, SSAO); the copy reflects depth before this draw, so
         * the current zeta qualifies too. */
        if (base_fmt == 0x85u || base_fmt == 0x9Eu) {
            for (u32 i = 0; i < g.n_zdepths; i++)
                if (g.zdepths[i].location == t.location && g.zdepths[i].offset == t.offset) {
                    s_tex_volatile = 1;   /* (rnd1) */
                    const u32 snap = eng_zdepth_snapshot_rgba8_sized(i, t.width, t.height);
                    if (snap) {
                        const u32 view = g.be->surface_view
                            ? g.be->surface_view(g.be->user, snap, t.remap & 0xFFFFu, t.format)
                            : 0;
                        textures[u] = view ? view : snap;
                    }
                    break;
                }
            if (textures[u]) continue;
        }
        /* CONTROL1's high word is the remap override the two-channel 16-bit
         * formats read (rsx_texture_component_remap); it rides along in the
         * cache key like the crossbar itself. */
        if ((textures[u] = eng_gpu_light_texture(&t)) != 0) { s_tex_volatile = 1; continue; }
        if ((textures[u] = eng_gpu_ssao_texture(&t)) != 0) { s_tex_volatile = 1; continue; }
        if ((textures[u] = eng_gpu_ssao_half_depth(&t)) != 0) { s_tex_volatile = 1; continue; }   /* (ripples) */
        textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                       t.width, t.height, t.mipmaps, t.pitch,
                                       (int)t.cubemap, t.remap & 0x1FFFFu,
                                       (t.dimension == 3 && !t.cubemap) ? t.depth : 1u);
        if (!textures[u]) s_tex_volatile = 1;   /* (rnd1) a failed texture may be made at the next bind */
        /* (critic) a GPU light / SSAO output address whose pass declined just
         * now (no port params yet, no sequence, a pass that returned 0) got the
         * guest buffer instead; the pass may succeed at the next draw with the
         * same registers, so that binding must not be reused (PS3RECOMP_ENG_DELTA) */
        else if ((t.location == RSX_LOCATION_MAIN && eng_gpu_light_on() &&
                  (t.offset == s_gl.diff_off || t.offset == s_gl.spec_off)) ||
                 (s_gs.on > 0 && t.location == RSX_LOCATION_LOCAL && t.offset == s_gs.off) ||
                 eng_gpu_ssao_hd_match(&t))
            s_tex_volatile = 1;
        /* PS3_MODS_DUMP: the effects draws' textures (fx_textures.txt). */
        if (__builtin_expect(s_mods.dump_dir[0] != 0, 0) && textures[u] && n_targets &&
            eng_fxres_listed(g.surfaces[target_slots[0]].offset, g.surfaces[target_slots[0]].w,
                             g.surfaces[target_slots[0]].h))
            eng_mods_fx_note(s_slot_hash, t.format, t.width, t.height);
        /* PS3RECOMP_ENG_RES_LOG=1: guest-memory textures of a screen-buffer
         * size (the display's, half, quarter) -- under PS3_RES_SCALE these
         * stay at the guest's resolution while the targets are scaled. Once
         * per (program, unit, address). */
        { static int on = -1; if (on < 0) on = getenv("PS3RECOMP_ENG_RES_LOG") ? 1 : 0;
          if (on && n_targets && t.width && t.height &&
              ((t.width == g.width && t.height == g.height) || (t.width * 2 == g.width && t.height * 2 == g.height) ||
               (t.width * 4 == g.width && t.height * 4 == g.height))) {
              static u64 seen[256]; static u32 ns;
              const u64 fk = eng_current_fp_structural();
              const u64 key = fk ^ ((u64)u << 59) ^ ((u64)t.location << 58) ^ t.offset;
              u32 k = 0; while (k < ns && seen[k] != key) k++;
              if (k == ns && ns < 256) { seen[ns++] = key;
                  fprintf(stderr, "[res-log] fp %016llx unit %u guest texture loc %u off 0x%08X fmt 0x%02X %ux%u filter 0x%08X"
                                  " (draw into 0x%08X %ux%u)\n",
                          (unsigned long long)fk, u, t.location, t.offset, t.format, t.width, t.height, t.filter,
                          g.surfaces[target_slots[0]].offset, g.surfaces[target_slots[0]].w, g.surfaces[target_slots[0]].h); } } }
        /* PS3RECOMP_ENG_TEXLOG_RT=<hex>: guest-memory bindings of draws into
         * colour target A at that offset (first 40). */
        { static long trt = -2; static int n;
          if (trt == -2) { const char* e = getenv("PS3RECOMP_ENG_TEXLOG_RT"); trt = e ? (long)strtoul(e, 0, 16) : -1; }
          if (trt >= 0 && n < 40 && u == 2 && n_targets && g.surfaces[target_slots[0]].offset == (u32)trt) { n++;
              fprintf(stderr, "[rsx texlog] unit %u guest loc %u off 0x%08X fmt 0x%02X %ux%u mips %u pitch %u cube %d remap 0x%04X -> h%u\n",
                      u, t.location, t.offset, t.format, t.width, t.height, t.mipmaps, t.pitch, (int)t.cubemap,
                      t.remap & 0xFFFF, textures[u]); } }
    }
    { static long trt = -2; static int n;
      if (trt == -2) { const char* e = getenv("PS3RECOMP_ENG_TEXLOG_RT"); trt = e ? (long)strtoul(e, 0, 16) : -1; }
      if (trt >= 0 && n < 60 && g.rsx.pair_packets == 0 && n_targets && g.surfaces[target_slots[0]].offset == (u32)trt && (mask & 4u)) {
          rsx_dsp_texture t; rsx_dsp_get_texture(&g.rsx, 2, &t); n++;
          fprintf(stderr, "[rsx texlog2] unit 2 loc %u off 0x%08X fmt 0x%02X %ux%u -> h%u\n",
                  t.location, t.offset, t.format, t.width, t.height, textures[2]); } }
    return mask;
}

static u32 sink_bind_vertex_textures(
    u32 vtex_mask, u32 textures[RSX_BE_MAX_VERTEX_TEXTURES],
    rsx_be_sampler_desc samplers[RSX_BE_MAX_VERTEX_TEXTURES])
{
    u32 bound = 0;
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
        if (!((vtex_mask >> u) & 1u)) continue;
        rsx_dsp_vertex_texture vt;
        rsx_dsp_get_vertex_texture(&g.rsx, u, &vt);
        eng_decode_sampler(vt.filter, vt.wrap, vt.control0, &samplers[u]);
        samplers[u].border = eng_border_class(vt.format, vt.border_color);
        /* A vertex unit has no crossbar, so its remap is the identity. */
        textures[u] = eng_texture_slot(vt.location, vt.offset, vt.format,
                                       vt.width, vt.height, vt.mipmaps,
                                       vt.pitch, 0, 0xAAE4u, 1u);
        if (textures[u]) bound |= 1u << u;
    }
    return bound;
}

/* PS3RECOMP_ENG_DROPLOG=1: name each draw sink_end drops (first 6 per
 * reason), with the primitive, packet/vertex counts and target address. */
static u32 s_drops_frame;   /* (rsx5) PS3RECOMP_LIMITS: draws dropped this frame */
static void eng_drop(const char* why, u32 prim)
{
    s_drops_frame++;
    if (!strcmp(why, "reserve_indices") || !strcmp(why, "n0"))
        rsx_lim_event(RSX_LIM_DROPS, 0, why);
    static int on = -1; static u32 from;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_DROPLOG"); on = e ? 1 : 0; from = e ? (u32)atoi(e) : 0; }
    if (!on || g.frames < from) return;   /* =<frame>: start counting there */
    static struct { const char* why; u32 n; } seen[16];
    u32 k = 0;
    while (k < 16 && seen[k].why && seen[k].why != why) k++;
    if (k == 16) return;
    seen[k].why = why;
    if (seen[k].n++ >= 6) return;
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    fprintf(stderr, "[rsx engine] drop #%u (%s): prim=%u packets=%u arr=%u idx=%u verts=%u fetch_ok=%d"
                    " rt=0x%X clip=%ux%u frame=%u\n", seen[k].n, why, prim, dc.n_packets, dc.n_arr,
            dc.n_idx, dc.n_verts, dc.fetch_ok, sf.color_offset[0], sf.clip_w, sf.clip_h, g.frames);
}

static u32 uploaded_hud_n(u32 n_verts, u32 n_draw, int indexed) { return indexed ? n_verts : n_draw; }

/* PS3_ASPECT_HUD_AFTER (see sink_end): the composite programs, the frame the
 * last draw was in, a count of frames that drew ("slices"), the slice that
 * last drew a composite (0 none yet) and whether this one has. */
static u64 s_hud_fp[8];
static u64 s_hud_comp_vp;                 /* (dofov) the composite's vertex program (PS3RECOMP_WIDE_FILL) */
/* (dofov) PS3RECOMP_WIDE_FILL, the UI's quads: the title's 2D draws (inFAMOUS 2: fp 2921adcb9c915692 and its
 * kin) place each element with two matrices in the vertex constants -- clip = ((pos.x c[256] + pos.y c[257]
 * + pos.z c[258] + c[259]).xyz) . rows c[260..263] -- so the hurt overlay is the same program as a prompt's
 * box, a quad of +-256 scaled over the screen. Such a program is recognised by its decompiled text (the
 * eight products, once per program), and a draw of it fills the picture when its position box, through
 * those two matrices, covers the whole guest screen. */
static struct { u64 hash; int ui; } s_wide_vpk[32];
static u32 s_wide_vpk_n, s_wide_vpk_at;
static int eng_wide_ui_vp(const eng_vp_memo* vm)
{
    if (!vm || !vm->instrs || vm->vpc_full) return 0;
    for (u32 i = 0; i < s_wide_vpk_n; i++) if (s_wide_vpk[i].hash == vm->hash) return s_wide_vpk[i].ui;
    int ui = 0;
    if (vm->vpc_lo >= 256u && vm->vpc_lo + vm->vpc_n <= 468u) {
        static char txt[64 * 1024];
        if (rsx_vp_decompile_compact_ex(vm->bytes, vm->instrs * 16u, 0, vm->input_mask, txt, sizeof txt) > 0) {
            static const char* const pat[] = {
                "((v[0]).xxxx),((vp_c[256]).xyzx)", "((v[0]).yyyy),((vp_c[257]).xyzx)",
                "((v[0]).zzzz),((vp_c[258]).xyzx)", "((vp_c[259]).xyzx)",
                "),((vp_c[260]).xyzw)", "),((vp_c[261]).xyzw)", "),((vp_c[262]).xyzw)", "((vp_c[263]).xyzw)" };
            ui = 1;
            for (u32 k = 0; k < sizeof pat / sizeof pat[0]; k++) if (!strstr(txt, pat[k])) { ui = 0; break; }
        }
    }
    const u32 i = s_wide_vpk_n < 32u ? s_wide_vpk_n++ : (s_wide_vpk_at++ & 31u);
    s_wide_vpk[i].hash = vm->hash; s_wide_vpk[i].ui = ui;
    if (ui) { static u32 said; if (said++ < 8) fprintf(stderr, "[engine] aspect: vertex program %016llx is a UI quad (two matrices)\n",
                                                        (unsigned long long)vm->hash); }
    return ui;
}
/* The position box b (x0 x1 y0 y1 z0 z1) through c[256..259] and c[260..263]: 1 = it covers the guest screen
 * (every corner in front, x and y past 0.98 of w on both sides). out (optional): the clip box x0 x1 y0 y1 (left
 * as it was when a corner is behind the camera). */
static int eng_wide_covers(const float* b, float* out)
{
    float m[8][4];
    for (int r = 0; r < 8; r++) memcpy(m[r], g.rsx.constants[256 + r], sizeof m[r]);
    float xn = 1e30f, xx = -1e30f, yn = 1e30f, yx = -1e30f;
    for (int i = 0; i < 8; i++) {
        const float px = b[i & 1], py = b[2 + ((i >> 1) & 1)], pz = b[4 + ((i >> 2) & 1)];
        float w3[3], c[4];
        for (int k = 0; k < 3; k++) w3[k] = px * m[0][k] + py * m[1][k] + pz * m[2][k] + m[3][k];
        for (int k = 0; k < 4; k++) c[k] = w3[0] * m[4][k] + w3[1] * m[5][k] + w3[2] * m[6][k] + m[7][k];
        if (!(c[3] > 0.0f)) return 0;
        const float x = c[0] / c[3], y = c[1] / c[3];
        if (x < xn) xn = x; if (x > xx) xx = x; if (y < yn) yn = y; if (y > yx) yx = y;
    }
    if (out) { out[0] = xn; out[1] = xx; out[2] = yn; out[3] = yx; }
    return xn <= -0.98f && xx >= 0.98f && yn <= -0.98f && yx >= 0.98f;
}
static int s_wide_fill = 1;               /* (dofov) PS3RECOMP_WIDE_FILL, read with PS3_ASPECT_HUD_AFTER */
static unsigned long long s_wide_filled;  /* (dofov) draws after the composite that filled (the [widelog] line) */
static int s_hud_n = -1, s_hud_after;
static u32 s_hud_frame = ~0u, s_hud_slice, s_hud_seen;

#ifdef __SWITCH__
static const rsx_constant_plan* eng_sparse_vs_plan(void)
{
    static int sparse = -1;
    if (sparse < 0) { const char* e = getenv("PS3RECOMP_VK_SPARSE_CONSTANTS"); sparse = e && *e == '1'; }
    return sparse && g.vpc_sparse.count && g.be->bind_vs_constants_sparse ? &g.vpc_sparse : NULL;
}
#endif
static void eng_bind_vs_range(const void* xf, u32 tail_bytes)
{
#ifdef __SWITCH__
    const rsx_constant_plan* plan = eng_sparse_vs_plan();
    if (plan) {
        rsx_replay_output_vs_sparse(s_replay_capture_enabled == 1 ? &s_replay_output : NULL,
            g.be, g.rsx.constants, g.vpc_lo,
            g.vpc_n, xf, tail_bytes, ENG_VP_CB_BYTES, plan);
        return;
    }
#endif
    rsx_replay_output_vs_range(s_replay_capture_enabled == 1 ? &s_replay_output : NULL,
        g.be, g.rsx.constants, g.vpc_lo, g.vpc_n, xf, tail_bytes, ENG_VP_CB_BYTES);
}

#include "rsx_draw_delta.inc"   /* (rnd1) PS3RECOMP_ENG_DELTA */
/* Guest depth-only cascade identified in route captures 60/61. */
static int eng_is_shadow_caster(const rsx_dispatch* r)
{
    return rsx_dsp_reg(r, 0x0214) == 0x0F2F0000u && /* SET_SURFACE_ZETA_OFFSET */
           rsx_dsp_reg(r, 0x0220) == 0 &&           /* SET_SURFACE_COLOR_TARGET */
           (rsx_dsp_reg(r, M_DEPTH_WRITE) & 1u);
}

#include "shcache_probe.inc"    /* HZ_SHADOW_CACHE_PROBE: counters for the far-cascade shadow cache design */

static void eng_shadow_finish_prep_cpu(void)
{
    if (g.shadow.cpu_start == UINT64_MAX) return;
    const u64 end = g.be->thread_cpu_ns();
    if (end != UINT64_MAX && end >= g.shadow.cpu_start) {
        g.shadow.prep_cpu_ns += end - g.shadow.cpu_start;
        g.shadow.cpu_samples++;
    }
}

static void eng_shadow_start_draw(void)
{
    shprobe_rsx_draw();
    if (!g.shadow.active) return;
    eng_shadow_finish_prep_cpu();
    g.shadow.draw_start = ps3_ft_now();
    g.shadow.waits_before_draw = g.shadow.waits;
}

static void eng_shadow_finish(void)
{
    const u64 end = ps3_ft_now();
    g.be->set_wait_counter(g.be->user, NULL);
    if (g.shadow.draw_start) {
        g.shadow.prep_ns += g.shadow.draw_start - g.shadow.start - g.shadow.waits_before_draw;
        g.shadow.draw_ns += end - g.shadow.draw_start - (g.shadow.waits - g.shadow.waits_before_draw);
        g.shadow.draws++;
    } else {
        eng_shadow_finish_prep_cpu();
        g.shadow.prep_ns += end - g.shadow.start - g.shadow.waits;
    }
    g.shadow.wait_ns += g.shadow.waits;
    g.shadow.attempts++;
    g.shadow.active = 0;
}

static void eng_shadow_frame_end(void)
{
    if (!g.shadow.enabled) return;
    if (g.shadow.sample_frame) {
        fprintf(stderr, "[shadow-time] frame=%u attempts=%u draws=%u prep_cpu_ms=%.3f prep_nonwait_wall_ms=%.3f draw_and_tail_nonwait_wall_ms=%.3f explicit_gpu_wait_ms=%.3f mono_ns=%llu\n",
                g.frames, g.shadow.attempts, g.shadow.draws,
                g.shadow.cpu_samples == g.shadow.attempts ? g.shadow.prep_cpu_ns / 1e6 : -1.0,
                g.shadow.prep_ns / 1e6,
                g.shadow.draw_ns / 1e6, g.shadow.wait_ns / 1e6, (unsigned long long)ps3_ft_now());
        g.shadow.attempts = g.shadow.draws = g.shadow.cpu_samples = 0;
        g.shadow.prep_cpu_ns = 0;
        g.shadow.prep_ns = g.shadow.draw_ns = g.shadow.wait_ns = 0;
    }
    g.shadow.sample_frame = g.frames % 30u == 0;
}

#include "rsx_draw_fast.inc"    /* (fastdraw) PS3RECOMP_ENG_FASTDRAW */

static rsx_replay_capture s_replay_capture;

static void eng_replay_capture_summary(void)
{
    fprintf(stderr, "[rsx-replay] payload-only captured=%llu declined=%llu equal=%llu changed=%llu; replay unavailable\n",
        (unsigned long long)s_replay_capture.captured,
        (unsigned long long)s_replay_capture.declined,
        (unsigned long long)s_replay_capture.equal_payloads,
        (unsigned long long)s_replay_capture.changed_payloads);
}

/* (rsx-replay) The submission-time payload capture of the earlier rounds (rsx_replay_capture.h and
 * friends) never became a replay: it kept no resource identity and compared nothing. PS3RECOMP_RSX_REPLAY=2
 * is now the check mode of rsx_replay.inc (eng_rr_begin below); this capture stays off in every mode. */
#include "rsx_replay.inc"       /* (rsx-replay) the check mode's recorder, table and compare */
static void eng_replay_capture_init(void)
{
    s_replay_capture_enabled = 0;
}

/* (rsx-replay) PS3RECOMP_RSX_REPLAY=2 (rsx_replay.h): the key of this draw and the recording copy of the
 * backend's table, installed before the draw is translated. The registers in the key are the ones a stage of
 * a draw reads (the delta engine's group map) plus the few that code every draw runs reads (the dynamic
 * state); the transform constants are not (a replay sends the current ones). */
static u8 s_rr_mask[DL_NREG];
static void eng_rr_begin(void)
{
    if (s_rr_on < 0) {
        s_rr_on = rsx_replay_mode() == 2;
        if (s_rr_on) {
            static const u32 dyn[] = { 0x0334, 0x08C0, 0x08C4, 0x0A68, 0x0A78, 0x0A7C, 0x1D88 };
            for (u32 i = 0; i < DL_NREG; i++) s_rr_mask[i] = s_dl_rg[i] != 0;
            for (u32 i = 0; i < sizeof dyn / sizeof dyn[0]; i++) s_rr_mask[dyn[i] >> 2] = 1;
            if (s_fd_verify >= 2) {   /* that mode runs every draw twice (the fast path dry, then the tail): the same draw would be filed twice */
                fprintf(stderr, "[rsx-replay] off: PS3RECOMP_ENG_FASTDRAW_VERIFY=2 sends every draw twice\n");
                s_rr_on = 0;
            }
        }
    }
    if (s_rr_on <= 0 || !g.ready) return;
    if (!rsx_replay_is_wrapper(g.be)) g.be = rsx_replay_wrap(g.be);
    u32 pk[8 + ENG_MAX_BATCHES * 6];
    u32 n = 0;
    pk[n++] = g.rsx.current_primitive; pk[n++] = dc.n_packets; pk[n++] = dc.n_arr; pk[n++] = dc.n_idx;
    for (u32 i = 0; i < dc.n_arr && i < ENG_MAX_BATCHES; i++) { pk[n++] = dc.arr[i].first; pk[n++] = dc.arr[i].count; pk[n++] = dc.arr[i].base; }
    for (u32 i = 0; i < dc.n_idx && i < ENG_MAX_BATCHES; i++) { pk[n++] = dc.idx[i].first; pk[n++] = dc.idx[i].count; pk[n++] = dc.idx[i].base; }
    rsx_replay_key_in in;
    memset(&in, 0, sizeof in);
    in.regs = g.rsx.regs; in.mask = s_rr_mask; in.nregs = DL_NREG;
    in.vp = g.rsx.vp; in.vp_words = RSX_DSP_VP_WORDS;
    in.a = pk; in.a_bytes = n * 4u;
    in.b = dc.inl; in.b_bytes = dc.inl ? dc.inl_bytes : 0u;
    in.xgen = __atomic_load_n(&g_gcm_xlate_gen, __ATOMIC_ACQUIRE);
    /* what the delta engine calls "something moved under it" (dl_begin), minus the frame: events (clears, write-backs,
     * presents, a new guest reader), the target / depth tables, the texture table, the icon generation */
    in.gen[0] = s_dl_ev; in.gen[1] = s_surf_gen; in.gen[2] = s_dl_zgen; in.gen[3] = s_tex_tgen; in.gen[4] = s_icon_gen;
    in.ngen = 5;
    rsx_replay_begin(&in);
}

#ifdef __SWITCH__
#include <hz_input_probe.h>
#include "rsx_pause_scene.h"
#include "pause_present.h"
#include "pause_boundary.h"
#include <hz_jump_flow.h>
#include <hz_pose_link.h>
static pause_scene s_pause;
static pause_present s_pause_target;
static int s_pause_learn;
static int s_pause_rotate;
static pause_rotation s_rotation;
static pause_boundary s_boundary;
static int s_boundary_active;

static int pause_display(u32 location, u32 offset)
{
    for (unsigned i=0;i<8;i++) {
        const eng_display_buffer *d=&g.display_buffers[i];
        if (d->valid && d->location==location && d->offset==offset) return 1;
    }
    return 0;
}

static int pause_world_draw(void)
{
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx,&sf);
    const unsigned sel=sf.color_target==CELL_GCM_SURFACE_TARGET_1;
    const unsigned key=sf.clip_w ^ ((unsigned)sf.clip_h<<16) ^ (sf.color_target<<8) ^
                       (sf.color_format<<4) ^ g.rsx.current_primitive;
    int display=pause_display(sf.color_location[sel],sf.color_offset[sel]);
    if (s_pause_learn && s_pause.count>=PAUSE_CHECK_DRAWS) {
        const u32 i=s_pause_rotate ? s_rotation.opening.slot : g.last_present_surface;
        if (s_pause_rotate && (!s_pause_target.opened || i>=g.n_surfaces ||
            g.surfaces[i].location!=s_rotation.opening.location ||
            g.surfaces[i].offset!=s_rotation.opening.offset)) display=1;
        if (i<g.n_surfaces && (g.surfaces[i].handle!=s_pause_target.presented ||
            (g.surfaces[i].location==sf.color_location[sel] && g.surfaces[i].offset==sf.color_offset[sel])))
            display=1;
    }
    return pause_skip(&s_pause,s_pause.skipped ? s_pause.epoch : hz_pause_epoch(),key,display);
}

static void pause_after_draw(u32 target)
{
    if (s_boundary_active) {
        const unsigned w=g.surfaces[target].w, h=g.surfaces[target].h;
        const int display=pause_display(g.surfaces[target].location,g.surfaces[target].offset);
        const int full=w==g.width && h==g.height;
        if (full || display || s_pause.count>=PAUSE_MIN_WORLD) {
            const u64 shader=eng_current_fp_structural();
            if (full || display || shader==0x136d0d1989147bd8ull)
                pause_note_surface(&s_boundary,g.guest_draws,full,display,g.surfaces[target].handle,shader,(w<<16)|h);
        }
    }
    const u32 surface=g.surfaces[target].handle;
    const int full=g.surfaces[target].w==g.width && g.surfaces[target].h==g.height;
    int op;
    if (s_pause_learn) {
        if (s_pause_rotate && s_pause.count==1 && full)
            pause_open_color(&s_rotation,&s_pause_target,&s_pause,(pause_color_id){
                surface,target,g.surfaces[target].location,g.surfaces[target].offset});
        if (s_pause.count!=1 && (!full || surface!=s_pause_target.presented)) return;
        const u64 fp=eng_current_fp_structural();
        const unsigned prior=s_pause.composites;
        op=pause_observe(&s_pause_target,&s_pause,full ? surface : 0,fp);
        if (s_pause_rotate && !prior && s_pause.composites)
            op=pause_check_composite(&s_rotation,&s_pause,fp,op);
    } else {
        if (!full || !pause_display(g.surfaces[target].location,g.surfaces[target].offset) ||
            eng_current_fp_structural()!=0x136d0d1989147bd8ull) return;
        op=pause_composite(&s_pause,surface);
    }
    if (op) {
        s_pause.copied=g.be->pause_scene_copy(g.be->user,surface,op==PAUSE_RESTORE);
        ++s_dl_ev; /* A transfer ended the render pass. Rebind the first overlay. */
    }
}

static void pause_presented(u32 target)
{
    const unsigned epoch=g.be->pause_scene_copy ? hz_pause_epoch() : 0;
    if (!epoch && !s_pause.epoch) return;
    if (s_boundary_active) {
        fprintf(stderr,"[pause-target] f=%u handle=%u expected=%ux%u draws=%u groups=%u dropped=%u\n",
                (unsigned)(hz_input_stamp()>>32),target==ENG_INVALID ? 0 : g.surfaces[target].handle,
                g.width,g.height,g.guest_draws,s_boundary.used,s_boundary.dropped);
        for (unsigned i=0;i<s_boundary.used;++i) {
            const pause_hit *q=&s_boundary.hits[i];
            fprintf(stderr,"[pause-target] draws=%u-%u handle=%u size=%ux%u full=%u display=%u fp=%016llx\n",
                    q->first,q->last,q->handle,q->size>>16,q->size&65535u,q->full,q->display,(unsigned long long)q->shader);
        }
    }
    if (epoch && !s_pause.epoch) {
        const char *trace=getenv("HZ_PAUSE_TARGETS");
        s_boundary.enabled=trace && !strcmp(trace,"1");
        const char *learn=getenv("HZ_PAUSE_PRESENT");
        s_pause_learn=learn && !strcmp(learn,"1");
        const char *rotate=getenv("HZ_PAUSE_ROTATE");
        s_pause_rotate=s_pause_learn && rotate && !strcmp(rotate,"1");
        s_rotation=(pause_rotation){0};
    }
    s_boundary_active=s_boundary.enabled && pause_probe_frame(&s_boundary,epoch,g.frames+1);
    const pause_scene old=s_pause;
    const u32 presented=target==ENG_INVALID ? 0 : g.surfaces[target].handle;
    const pause_present observed=s_pause_target;
    if (s_pause_rotate && old.epoch && (target!=s_rotation.opening.slot || target==ENG_INVALID ||
        g.surfaces[target].location!=s_rotation.opening.location ||
        g.surfaces[target].offset!=s_rotation.opening.offset)) s_pause.cancelled=1;
    if (s_pause_learn) pause_confirm_target(&s_pause_target,&s_pause,epoch,presented);
    else pause_flip(&s_pause,epoch,presented);
    if (s_pause_rotate && old.epoch) {
        pause_finish_color(&s_rotation,&s_pause);
        if (++s_rotation.frames<=12 || g.frames%60==0 || (old.skipped && !s_pause.cached))
            fprintf(stderr,"[pause-color] f=%u open=%u flip=%u valid=%u world=%u comp=%u menu=%u reject=%u display=%u stable=%u colors=%u skipped=%u\n",
                    (unsigned)(hz_input_stamp()>>32),observed.presented,presented,observed.opened,
                    observed.world,old.composites,observed.menu,old.cancelled,old.display_seen,
                    s_pause.stable,s_rotation.used,old.skipped);
    }
    if (epoch!=old.epoch || s_pause.cached!=old.cached || old.stable==PAUSE_WARMUP ||
        (g.frames%60)==0 || (old.skipped && !s_pause.cached))
        fprintf(stderr,"[pause-scene] f=%u epoch=%u next=%u full_prefix=%u comps=%u copied=%u cached=%u skipped=%u drawn=%u\n",
                (unsigned)(hz_input_stamp()>>32),old.epoch,epoch,old.count,old.composites,old.copied,
                s_pause.cached,old.skipped,g.guest_draws);
}
#endif

static void sink_end_body(void* user, const rsx_dispatch* r)
{
    (void)user; (void)r;
    if (!g.ready) return;
    if (++s_draw_serial == 0) s_draw_serial = 1;
    const u32 prim = g.rsx.current_primitive;
    /* (rnd1) PS3RECOMP_ENG_DELTA: the parts of the previous draw's work that
     * still hold for this one (dl_use), or, verifying, which to compare (dl_chk) */
    u32 dl_chk = 0;
    const int dl = s_dl_on > 0;
    const u32 dl_use = dl ? dl_begin(prim, &dl_chk) : 0u;
    DL_MARK(0);
    if (!dc.n_packets) { eng_drop("no_packets", prim); return; }

    /* Everything that becomes triangles -- lists, strips, fans, quads, quad
     * strips and polygons -- is REBUILT into one triangle list through an
     * index buffer. A host strip topology cannot express a restart cut, which
     * is the whole reason the reference engine rebuilds them, and rebuilding
     * is also what lets repeated references share an uploaded vertex. Points
     * and lines pass through as the guest issued them, and anything left that
     * would need an expansion this engine does not have is dropped rather
     * than drawn as something else. */
    rsx_topology topology = RSX_TOPOLOGY_TRIANGLES;
    int scratch = 0;
    const int rebuild = eng_topology_rebuild(prim, 0, &scratch) != 0;
    if (!rebuild) {
        if (rsx_primitive_needs_expansion(prim)) { eng_drop("needs_expansion", prim); return; }
        topology = rsx_primitive_topology(prim);
        if (topology == RSX_TOPOLOGY_UNSUPPORTED) { eng_drop("unsupported_topology", prim); return; }
    }

    rsx_vertex_layout_plan layout;
    const u64 ds_tl = eng_ds_enabled() ? eng_ds_now() : 0;
    if (dl_use & DL_PROG) dl_prog_restore(&layout);
    else {
        eng_vertex_layout(&layout);
        if (dl) dl_prog_note(&layout, (dl_chk & DL_PROG) != 0);
    }
    if (ds_tl) ds.ns_layout += eng_ds_now() - ds_tl;
    DL_MARK(1);
    s_eg.n = 0; s_eg.skip = 0;   /* (edge-gpu) the jobs are this draw's dc_fetch's */
    if (dl_use & DL_CONSTS) dl_consts_take();
    else {
        dl_cpred dl_pred;
        if (dl_chk & DL_CONSTS) dl_consts_predict(&dl_pred);
        dc_fetch(&layout, rebuild);
        if (dl_chk & DL_CONSTS) dl_consts_check(&dl_pred);
        if (dl) dl_consts_note(prim);
    }
    /* (rsx5, PS3RECOMP_ENG_PREFETCH) the backend's entries for the resident
     * buffers this draw will name, while the rest of the draw is prepared */
    if (g.be->vbuf_prefetch && eng_prefetch_on()) {
        if (dc.vbuf) g.be->vbuf_prefetch(g.be->user, dc.vbuf);
        if (s_ic_hit && s_ic_cur && s_ic_cur->ibuf) g.be->vbuf_prefetch(g.be->user, s_ic_cur->ibuf);
    }
    if (__builtin_expect(s_dl_cost != 0, 0))   /* (fastdraw) pair memo (or the delta's take) / vertex-cache probe / fetched */
        s_dlc.vx[s_dl_path][s_dl_pv ? 0 : (s_ic_hit && dc.vbuf_hit) ? 1 : 2]++;
    DL_MARK(2);
    const u64 ds_t0 = eng_ds_enabled() ? eng_ds_now() : 0;
    u64 ds_m = ds_t0;   /* stage marks within the rest of sink_end */
#define DS_MARK(field) do { if (ds_t0) { const u64 _t = eng_ds_now(); ds.field += _t - ds_m; ds_m = _t; } } while (0)
    if (!dc.n_verts || !dc.fetch_ok) { eng_drop("fetch", prim); return; }

    int indexed = 0;
    u32 n_draw = dc.n_source_refs;
    if (rebuild) {
        if (!eng_topology_rebuild(prim, dc.refs_remapped, &indexed)) { eng_drop("rebuild", prim); return; }
        n_draw = indexed
            ? rsx_draw_engine_topology_index_count(prim, dc.n_source_refs,
                                                   dc.cuts, dc.n_cuts)
            : dc.n_source_refs - dc.n_source_refs % 3u;
    }
    if (!n_draw) { eng_drop("n_draw0", prim); return; }
    /* (fastdraw) PS3RECOMP_ENG_FASTDRAW: a draw whose state is all the previous
     * draw's, with resident vertices and indices, takes the short tail
     * (rsx_draw_fast.inc); verifying, the tail below runs and is compared */
    /* (dofov) not after a wide frame's composite: whether such a draw is pinned with the HUD or fills the
     * picture also depends on its vertices and constants (PS3RECOMP_WIDE_FILL), which the short tail does not see */
    if ((dl_use & DL_STATE) == DL_STATE && s_fd_on > 0 && !(s_wide_box && s_hud_after)) {
        s_fdn.state++;
        if (indexed && fd_takes(n_draw)) {
            if (!s_fd_verify) { fd_draw(prim, topology, &layout, n_draw); return; }
            fdv_arm(topology, &layout, n_draw);
        }
    }
    /* The cache hands over a buffer of unique vertices for an indexed draw;
     * one that ended up non-indexed needs dc.verts after all. */
    if (dc.vbuf_hit && !indexed) {
        dc_refs_fill();
        if (dc.plan_stale) {   /* (rsx-vtx) a PS3RECOMP_ENG_PAIR_MEMO hit skipped the plan */
            eng_plan_init(&dc.layout);
            rsx_vertex_fetch_plan_set_inline(&dc.fetch_plan, &g.rsx, NULL, 0);
            rsx_vertex_fetch_plan_prepare_ex(&dc.fetch_plan, dc.refs, dc.n_refs, 1);
            dc.plan_stale = 0;
        }
        if (!dc_reserve_verts((u64)dc.n_refs * dc.layout.stride) ||
            !rsx_vertex_fetch_all_ex(&dc.fetch_plan, dc.refs, dc.n_refs, dc.verts,
                                     dc.consecutive && eng_fetch_fast_on())) {
            eng_drop("fetch", prim); return; }
        dc.vbuf = 0; dc.vbuf_hit = 0;
    }

    rsx_be_render_state rs;
    if (dl_use & DL_RS) rs = s_dl.rs;
    else {
        rsx_draw_engine_decode_render_state(&g.rsx, &rs);
        if (dl) dl_rs_note(&rs, (dl_chk & DL_RS) != 0);
    }

    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    u32 n_targets;
    if (dl_use & DL_SURF) n_targets = dl_surf_take(targets);
    else {
        s_dl_bump_rec = dl; s_dl_nbumps = 0; s_dl_surf_fail = 0;
        n_targets = eng_current_target_set(targets);
        s_dl_bump_rec = 0;
    }
    if (!n_targets) { eng_drop("no_targets", prim); return; }
    const u32 target = targets[0];

    rsx_dsp_surface sf;
    rsx_dsp_viewport vp;
    u32 tkq, zslot;
    if (dl_use & DL_SURF) { sf = s_dl.sf; vp = s_dl.vpt; tkq = s_dl.tkq; zslot = s_dl.zslot; }
    else {
        rsx_dsp_get_surface(&g.rsx, &sf);
        rsx_dsp_get_viewport(&g.rsx, &vp);
        /* PS3RECOMP_FX_RES: a scaled target's depth attachment is that much larger. */
        tkq = g.surfaces[target].kq > 4u ? g.surfaces[target].kq : 4u;
        zslot = eng_zdepth_get(sf.zeta_location, sf.zeta_offset,
                               eng_fxres_px(sf.clip_w, tkq), eng_fxres_px(sf.clip_h, tkq));
        if (dl) dl_surf_note(targets, n_targets, &sf, &vp, tkq, zslot, (dl_chk & DL_SURF) != 0);
    }

    /* Textures before any pipeline or target binding: a cache refresh can
     * replace a resource, and the backend is free to submit while doing it. */
    u32 textures[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES];
    u32 vtextures[RSX_BE_MAX_VERTEX_TEXTURES];
    rsx_be_sampler_desc vsamplers[RSX_BE_MAX_VERTEX_TEXTURES];
    if (!(dl_use & DL_TEX)) {   /* (rnd1) taken whole from the last draw otherwise */
        memset(textures, 0, sizeof textures);
        memset(samplers, 0, sizeof samplers);
        memset(vtextures, 0, sizeof vtextures);
        memset(vsamplers, 0, sizeof vsamplers);
    }
    DS_MARK(ns_bind);   /* render state, targets, zeta: counted with binds */
    DL_MARK(3);
    u32 tex_mask;
    if (dl_use & DL_TEX) { dl_tex_take(textures, samplers, &tex_mask); DL_MARK(4); }
    else {
        tex_mask = sink_bind_textures(targets, n_targets, zslot,
                                      textures, samplers);
        DL_MARK(4);
        tex_mask = eng_depth_bounds_prepare(zslot, &rs, target, dc.n_verts, tex_mask, textures, samplers);
    }
    /* PS3RECOMP_ENG_TEXSTATE=1: for a full-screen draw (<= 4 vertices) into
     * a 1280-wide target, every enabled unit's raw state and the backend
     * handle it resolved to, once per fragment program -- which buffer a
     * composite really reads, by address, location, format and flags. */
    { static int on = -1; if (on < 0) on = getenv("PS3RECOMP_ENG_TEXSTATE") ? 1 : 0;
      if (on && n_targets && g.surfaces[targets[0]].w >= 1280 && dc.n_verts <= 4) {
          const eng_fp_memo* fpm = NULL;
          static u64 seen[64]; static u32 ns;
          const u64 fk = eng_guest_programs(NULL, &fpm) && fpm ? fpm->structural : 0;
          u32 k = 0; while (k < ns && seen[k] != fk) k++;
          if (k == ns && ns < 64) { seen[ns++] = fk;
              fprintf(stderr, "[texstate] fp=0x%016llX draw into 0x%08X (h%u) verts=%u\n",
                      (unsigned long long)fk, g.surfaces[targets[0]].offset, g.surfaces[targets[0]].handle, dc.n_verts);
              for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
                  rsx_dsp_texture t; rsx_dsp_get_texture(&g.rsx, u, &t);
                  if (!t.enabled) continue;
                  fprintf(stderr, "[texstate]   unit %2u -> h%-5u loc %u off 0x%08X fmt 0x%02X %ux%u mips %u pitch %u cube %u remap 0x%08X filter 0x%08X ctl0 0x%08X addr 0x%08X\n",
                          u, textures[u], t.location, t.offset, t.format, t.width, t.height, t.mipmaps, t.pitch,
                          t.cubemap, t.remap, t.filter, t.control0, t.wrap);
              } } } }

    /* PS3RECOMP_ENG_SKIP_FP=<hex>[,<hex>...]: drop draws whose fragment
     * program has that structural hash (TEXSTATE's fp=). Pipeline numbers
     * drift between runs with asset streaming; the hash does not. */
    { static u64 skipfp[32]; static int nskip = -1;
      /* Re-read when PS3_TOGGLE_FILE changes the list (eng_skip_fp_set). */
      if (__builtin_expect(nskip < 0 || __atomic_load_n(&s_skip_fp_dirty, __ATOMIC_RELAXED), 0)) {
          if (nskip < 0) ps3_toggle_watch(PS3T_ENG_SKIP_FP, eng_skip_fp_set);
          __atomic_store_n(&s_skip_fp_dirty, 0, __ATOMIC_RELAXED);
          char buf[PS3_TOGGLE_STR]; const char* e = ps3_toggle_str(PS3T_ENG_SKIP_FP, buf, sizeof buf);
          nskip = 0;
          while (e && *e && nskip < 32) { skipfp[nskip++] = strtoull(e, (char**)&e, 16); if (*e == ',') e++; else break; } }
      if (nskip) { const eng_fp_memo* fpm = NULL;
          const u64 fk = eng_guest_programs(NULL, &fpm) && fpm ? fpm->structural : 0;
          for (int k = 0; k < nskip; k++) if (fk && skipfp[k] == fk) return; } }

    u32 vtex_mask;
    if (dl_use & DL_TEX) {
        memcpy(vtextures, s_dl.vtextures, sizeof vtextures);
        memcpy(vsamplers, s_dl.vsamplers, sizeof vsamplers);
        vtex_mask = s_dl.vtex_mask;
    } else {
        const u32 vreq = eng_vtex_mask();
        vtex_mask = sink_bind_vertex_textures(vreq, vtextures,
                                              vsamplers);
        if (dl) dl_tex_note(textures, samplers, tex_mask, vtextures, vsamplers, vtex_mask,
                            vtex_mask == vreq, (dl_chk & DL_TEX) != 0);
    }

    /* A guest program pair that will not translate has no fallback: the draw
     * is dropped, as the reference engine drops it. Substituting the built-in
     * program would draw the geometry in the wrong colours, which is harder to
     * see than a missing object and hides the translation failure. */
    DS_MARK(ns_tex);
    DL_MARK(5);
    int pipeline_is_fixed = 1;
    u32 pipeline;
    if (dl_use & DL_PIPE) {
        pipeline = s_dl.pipeline; pipeline_is_fixed = s_dl.pipe_fixed;
        s_fbf.applied = s_dl.fbf_applied; g.fp_constants = s_dl.fp_constants;
    } else {
        pipeline = eng_pipeline_get(&layout, &rs,
                                    eng_surface_format(sf.color_format),
                                    n_targets, &pipeline_is_fixed);
        if (dl) dl_pipe_note(pipeline, pipeline_is_fixed, (dl_chk & DL_PIPE) != 0);
    }
    if (!pipeline) { eng_drop("pipeline", prim); return; }
    eng_fbf_fallback(textures);   /* PS3RECOMP_ENG_FBFETCH */
    DS_MARK(ns_pipe);
    DL_MARK(6);
    /* PS3RECOMP_ENG_REGDUMP_PIPE=<p>[,<p>..]: the whole RSX register file (the
     * non-zero words) at the first draw of each listed pipeline, so two passes
     * can be diffed register by register -- which state a pass sets that the
     * engine may not honour (a mirrored render target, a clip plane). */
    { static const char* rd = (const char*)-1; static u32 done_mask;
      if (rd == (const char*)-1) rd = getenv("PS3RECOMP_ENG_REGDUMP_PIPE");
      if (rd) {
          const char* q = rd; int idx = 0, hit = -1;
          while (*q) { char* e; long v = strtol(q, &e, 10); if (e == q) break;
                       if (v == (long)pipeline) { hit = idx; break; } idx++; q = *e == ',' ? e + 1 : e; }
          if (hit >= 0 && hit < 32 && !(done_mask & (1u << hit))) {
              done_mask |= 1u << hit;
              const eng_fp_memo* fpm = NULL;
              const u64 fk = eng_guest_programs(NULL, &fpm) && fpm ? fpm->structural : 0;
              fprintf(stderr, "[regdump] p=%u fp=0x%016llX frame=%u begin\n", pipeline, (unsigned long long)fk, g.frames);
              for (u32 a = 0; a < RSX_DSP_NUM_REGS; a++) {
                  const u32 v = g.rsx.regs[a];
                  if (v) fprintf(stderr, "[regdump] p=%u 0x%04X=0x%08X\n", pipeline, a * 4u, v);
              }
              fprintf(stderr, "[regdump] p=%u end\n", pipeline);
          } } }
    /* PS3RECOMP_ENG_TEXSTATE_PIPE=<p>: the texture registers of every enabled
     * unit of draws through that pipeline, once per fragment program, with
     * the border colour (SET_TEXTURE_BORDER_COLOR, 0x1A1C + 0x20*unit) that
     * wrap mode BORDER returns outside 0..1. */
    { static long tp = -2; if (tp == -2) { const char* e = getenv("PS3RECOMP_ENG_TEXSTATE_PIPE"); tp = e ? strtol(e, 0, 10) : -1; }
      if (tp >= 0 && pipeline == (u32)tp) {
          const eng_fp_memo* fpm = NULL;
          static u64 seen[16]; static u32 ns;
          const u64 fk = eng_guest_programs(NULL, &fpm) && fpm ? fpm->structural : 0;
          u32 k = 0; while (k < ns && seen[k] != fk) k++;
          if (k == ns && ns < 16) { seen[ns++] = fk;
              fprintf(stderr, "[texstate] p=%u fp=0x%016llX verts=%u\n", pipeline, (unsigned long long)fk, dc.n_verts);
              for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
                  rsx_dsp_texture t; rsx_dsp_get_texture(&g.rsx, u, &t);
                  if (!t.enabled) continue;
                  fprintf(stderr, "[texstate]   unit %2u -> h%-5u loc %u off 0x%08X fmt 0x%02X %ux%u mips %u pitch %u cube %u remap 0x%08X filter 0x%08X ctl0 0x%08X addr 0x%08X border 0x%08X dim %u depth %u (FORMAT 0x%08X CTL3 0x%08X)\n",
                          u, textures[u], t.location, t.offset, t.format, t.width, t.height, t.mipmaps, t.pitch,
                          t.cubemap, t.remap, t.filter, t.control0, t.wrap, rsx_dsp_reg(&g.rsx, 0x1A1Cu + 0x20u * u),
                          (rsx_dsp_reg(&g.rsx, 0x1A04u + 0x20u * u) >> 4) & 0xFu, rsx_dsp_reg(&g.rsx, 0x1840u + 4u * u) >> 20,
                          rsx_dsp_reg(&g.rsx, 0x1A04u + 0x20u * u), rsx_dsp_reg(&g.rsx, 0x1840u + 4u * u));
              } } } }
    /* PS3RECOMP_ENG_TEXRAW_FP=<hex>:<unit>:<dir>: the guest bytes of the texture
     * bound on <unit> for draws of that fragment program, raw (before any
     * decode), once per distinct texture offset (first 16), with its registers
     * in <dir>/index.txt -- data for an offline check of how a program reads
     * a lookup texture (the occlusion volumes' 8x8x8 cone LUTs). */
    { static u64 rfp; static long runit = -1; static char rdir[400]; static int rinit;
      static u32 rseen[16]; static u32 rn;
      if (!rinit) { rinit = 1; const char* e = getenv("PS3RECOMP_ENG_TEXRAW_FP");
          if (e) { char* d; rfp = strtoull(e, &d, 16);
                   if (*d == ':') runit = strtol(d + 1, &d, 10);
                   if (*d == ':') snprintf(rdir, sizeof rdir, "%s", d + 1); } }
      if (rfp && runit >= 0 && runit < (long)RSX_BE_MAX_TEXTURES && rn < 16 && rdir[0]) {
          const eng_fp_memo* fpm = NULL;
          if (eng_guest_programs(NULL, &fpm) && fpm && fpm->structural == rfp) {
              rsx_dsp_texture t; rsx_dsp_get_texture(&g.rsx, (u32)runit, &t);
              const u32 key = t.offset ^ (t.location << 31);
              u32 k = 0; while (k < rn && rseen[k] != key) k++;
              if (k == rn && t.width && t.height) {
                  rseen[rn++] = key;
                  const u32 depth = (t.dimension == 3 && !t.cubemap && t.depth) ? t.depth : 1u;
                  const u32 span = depth > 1 ? eng_texture_span_3d(t.format, t.width, t.height, depth, t.mipmaps, t.pitch)
                                             : eng_texture_span(t.format, t.width, t.height, t.mipmaps, t.pitch, (int)t.cubemap);
                  const u8* src = span ? eng_guest_ptr(NULL, t.location, t.offset, span) : NULL;
                  char path[512]; snprintf(path, sizeof path, "%s/tex%02u.bin", rdir, rn - 1);
                  FILE* f = src ? fopen(path, "wb") : NULL;
                  if (f) { fwrite(src, 1, span, f); fclose(f); }
                  snprintf(path, sizeof path, "%s/index.txt", rdir);
                  FILE* ix = fopen(path, "a");
                  if (ix) { fprintf(ix, "tex%02u loc %u off 0x%08X fmt 0x%02X %ux%u depth %u dim %u mips %u pitch %u remap 0x%08X filter 0x%08X addr 0x%08X ctl0 0x%08X border 0x%08X span %u frame %u\n",
                                    rn - 1, t.location, t.offset, t.format, t.width, t.height, depth, t.dimension, t.mipmaps,
                                    t.pitch, t.remap, t.filter, t.wrap, t.control0, rsx_dsp_reg(&g.rsx, 0x1A1Cu + 0x20u * (u32)runit),
                                    span, g.frames); fclose(ix); }
              } } } }
    /* PS3RECOMP_ENG_DUMPTEX_FP=<hex>:<unit>:<sec>:<path>: once, at the first
     * draw of that fragment program <sec> seconds after its first draw, read
     * the texture bound on <unit> back (8-bit RGBA only) to <path>.ppm and
     * <path>.a.ppm -- the backend's DUMPTEX by p= number, keyed on the
     * program hash that survives streaming order. */
    { static u64 dfp; static long dunit, dsec; static char dpath[512]; static int dinit, ddone;
      if (!dinit) { dinit = 1; const char* e = getenv("PS3RECOMP_ENG_DUMPTEX_FP");
          if (e) { char* d; dfp = strtoull(e, &d, 16);
                   if (*d == ':') dunit = strtol(d + 1, &d, 10);
                   if (*d == ':') dsec = strtol(d + 1, &d, 10);
                   if (*d == ':') snprintf(dpath, sizeof dpath, "%s", d + 1); } }
      if (dfp && !ddone && dunit >= 0 && dunit < (long)RSX_BE_MAX_TEXTURES && g.be->readback) {
          const eng_fp_memo* fpm = NULL;
          if (eng_guest_programs(NULL, &fpm) && fpm && fpm->structural == dfp) {
              static unsigned long long t0; extern unsigned long long ps3_ms_now(void);
              if (!t0) t0 = ps3_ms_now();
              rsx_dsp_texture t; rsx_dsp_get_texture(&g.rsx, (u32)dunit, &t);
              if (ps3_ms_now() - t0 >= (unsigned long long)dsec * 1000ull && textures[dunit] && t.width && t.height) {
                  ddone = 1;
                  const u32 tw = t.width, th = t.height;
                  u8* px = (u8*)malloc((size_t)tw * th * 4);
                  if (px) {
                      g.be->readback(g.be->user, textures[dunit], 0, 0, tw, th, px, tw * 4);
                      char name[600]; snprintf(name, sizeof name, "%s.ppm", dpath);
                      FILE* f = fopen(name, "wb");
                      snprintf(name, sizeof name, "%s.a.ppm", dpath);
                      FILE* fa = fopen(name, "wb");
                      if (f)  fprintf(f,  "P6 %u %u 255\n", tw, th);
                      if (fa) fprintf(fa, "P6 %u %u 255\n", tw, th);
                      for (u32 i = 0; i < tw * th; i++) {
                          const u8 aaa[3] = { px[i * 4 + 3], px[i * 4 + 3], px[i * 4 + 3] };
                          if (f)  fwrite(px + i * 4, 1, 3, f);
                          if (fa) fwrite(aaa, 1, 3, fa);
                      }
                      if (f) fclose(f); if (fa) fclose(fa);
                      free(px);
                      fprintf(stderr, "[rsx engine] dumptex_fp %016llx unit %ld h%u %ux%u -> %s.ppm\n",
                              (unsigned long long)dfp, dunit, textures[dunit], tw, th, dpath);
                  } } } } }
    /* PS3RECOMP_ENG_MRTLOG=1: each distinct (pipeline, targets, COLOR_MASK,
     * COLOR_MASK_MRT 0x0370, BLEND_ENABLE, BLEND_ENABLE_MRT 0x036C) once --
     * whether an MRT pass gives its extra targets their own mask/blend. */
    /* =2 also logs single-target passes, and every line names each target's
     * guest offset, the engine surface (handle, size) it resolved to and the
     * surface format -- who writes which channel of which G-buffer plane. */
    { static int on = -1; if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_MRTLOG"); on = e ? atoi(e) : 0; }
      /* =3: also one line per frame that had multi-target draws, with the
       * count -- when the title renders its G-buffer at all. */
      if (on >= 3 && n_targets > 1) {
          static u32 mf_last = ~0u, mf_n, mf_lines;
          if (g.frames != mf_last) {
              if (mf_n && mf_lines++ < 4000) fprintf(stderr, "[mrtf] frame=%u multi_draws=%u\n", mf_last, mf_n);
              mf_last = g.frames; mf_n = 0;
          }
          mf_n++;
      }
      if (on && (n_targets > 1 || on >= 2)) {
          static u64 seen[2048]; static u32 ns;
          const u32 cm = rsx_dsp_reg(&g.rsx, 0x0324), cmm = rsx_dsp_reg(&g.rsx, 0x0370);
          const u32 be = rsx_dsp_reg(&g.rsx, 0x0310), bem = rsx_dsp_reg(&g.rsx, 0x036C);
          rsx_dsp_surface msf; rsx_dsp_get_surface(&g.rsx, &msf);
          u64 key = ((u64)pipeline << 40) ^ ((u64)n_targets << 36) ^ ((u64)cmm << 16) ^ ((u64)bem << 8) ^ (be & 1) ^ ((u64)cm * 0x9E3779B1u << 1);
          for (u32 t = 0; t < n_targets; t++) key = key * 1099511628211ull ^ g.surfaces[targets[t]].offset;
          key = key * 1099511628211ull ^ msf.color_target;
          u32 k = 0; while (k < ns && seen[k] != key) k++;
          if (k == ns && ns < 2048) { seen[ns++] = key;
              char tl[256]; int tn = 0; tl[0] = 0;
              for (u32 t = 0; t < n_targets && tn < (int)sizeof tl - 48; t++) {
                  const eng_surface* es = &g.surfaces[targets[t]];
                  tn += snprintf(tl + tn, sizeof tl - tn, " %c=0x%08X/h%u/%ux%u", 'A' + (int)t, es->offset, es->handle, es->w, es->h);
              }
              /* rt_en is the raw SET_SURFACE_COLOR_TARGET; the four guest
               * offsets/locations say which of the targets it names the
               * engine did not resolve (same address twice, or absent). */
              fprintf(stderr, "[mrt] frame=%u p=%u targets=%u rt_en=0x%02X fmt=%u clip=%ux%u offs=%X/%X/%X/%X locs=%u%u%u%u cmask=0x%08X cmask_mrt=0x%04X blend=%u blend_mrt=0x%X%s\n",
                      g.frames, pipeline, n_targets, msf.color_target, msf.color_format, msf.clip_w, msf.clip_h,
                      msf.color_offset[0], msf.color_offset[1], msf.color_offset[2], msf.color_offset[3],
                      msf.color_location[0], msf.color_location[1], msf.color_location[2], msf.color_location[3],
                      cm, cmm, be & 1, bem, tl); } } }

    /* PS3RECOMP_ENG_ICACHE: the rebuilt list is resident (dc_fetch). */
    const u32 ic_buf = (s_ic_hit && indexed && (dc.vbuf || dc.animated_index_eligible) &&
                        s_ic_cur && s_ic_cur->n_draw == n_draw)
                     ? s_ic_cur->ibuf : 0u;
    if (s_ic_hit && !ic_buf) {   /* cannot happen: the entry was made from this same state */
        static int n; if (PS3_LOG_FIRST(n, 4))
            fprintf(stderr, "[rsx engine] index cache: entry disagrees with the draw (n %u vs %u) -- dropped\n",
                    n_draw, s_ic_cur ? s_ic_cur->n_draw : 0u);
        if (s_ic_cur) eng_ic_drop(s_ic_cur);
        eng_drop("icache", prim); return;
    }
    const u32* draw_indices = NULL;
    if (indexed && !ic_buf) {
        if (g.direct_triangle_indices_enabled && prim == RSX_PRIMITIVE_TRIANGLES && dc.refs_remapped) {
            /* The remap survives this draw; backend draw/upload callbacks copy
             * borrowed CPU indices before returning. */
            draw_indices = dc.borrowed_indices ? dc.borrowed_indices : dc.ref_remap.occurrence_to_unique;
        } else {
            if (!dc_reserve_indices(n_draw)) { eng_drop("reserve_indices", prim); return; }
            rsx_draw_engine_write_topology_indices(
                prim, dc.n_source_refs, dc.cuts, dc.n_cuts,
                dc.refs_remapped ? dc.ref_remap.occurrence_to_unique : NULL,
                g.indices);
            draw_indices = g.indices;
        }
        if (s_ic_cur && (dc.vbuf || dc.animated_index_eligible))
            eng_ic_after_draw(s_ic_cur, s_ic_cur_content, n_draw, draw_indices);
    }

    /* The transform constant block, then the viewport epilogue the vertex
     * program's tail multiplies by: RSX window coordinates mapped into the
     * host's clip space (rsx_live_draw.c:6143-6156). */
    const float W = sf.clip_w ? (float)sf.clip_w : (float)g.width;
    const float H = sf.clip_h ? (float)sf.clip_h : (float)g.height;
    float xf[8] = { 1, 1, 1, 0, 0, 0, 0, 0 };
    if (vp.scale[0] != 0.0f || vp.translate[0] != 0.0f) {
        /* As RPCS3's Vulkan backend (fill_scale_offset_data, flip_y=false):
         * the window origin does not enter the position transform -- only
         * WPOS (see fp_alpha) -- and FRONT_FACE maps directly. */
        xf[0] = vp.scale[0] / (W * 0.5f);
        xf[1] = -(vp.scale[1] / (H * 0.5f));
        xf[2] = vp.scale[2];
        xf[4] = (vp.translate[0] - W * 0.5f) / (W * 0.5f);
        xf[5] = -((vp.translate[1] - H * 0.5f) / (H * 0.5f));
        xf[6] = vp.translate[2];
    }
    /* Only the rows the program reads go to the GPU when the backend can
     * take a range: copying all 512 rows twice per draw was ~240 MB of
     * memcpy per world frame in inFamous (T-0016). */
    /* PS3RECOMP_ENG_VPC_FULL=1: always upload the whole block (A/B, bisect). */
    static int vpc_force_full = -1;
    if (vpc_force_full < 0) vpc_force_full = getenv("PS3RECOMP_ENG_VPC_FULL") ? 1 : 0;
    const int vpc_range = g.be->bind_vs_constants_range && !g.vpc_full && !vpc_force_full;
    if (!vpc_range) {
        if (ds_t0 && !memcmp(g.vp_cb, g.rsx.constants, RSX_DSP_NUM_CONSTANTS * 16u)) ds.cb_same++;
        memcpy(g.vp_cb, g.rsx.constants, RSX_DSP_NUM_CONSTANTS * 16u);
        memcpy(g.vp_cb + RSX_DSP_NUM_CONSTANTS * 16u, xf, sizeof xf);
    }
    eng_constlog_draw(sf.color_offset[0], sf.clip_w, sf.clip_h, n_draw, indexed);

    /* The buffered fragment constants, then fp_alpha: the layout
     * rsx_fp_decompile_buffered_ex compiled the shader against. */
    const u32 nslots = g.fp_constants->count ? g.fp_constants->count : 1u;
    /* + fp_dbounds after fp_alpha for a depth-bounded draw. */
    const u32 fp_bytes = (nslots + (s_dbz.unit ? 2u : 1u)) * 16u;
    if (g.fp_cb_cap < fp_bytes) {
        u8* n = (u8*)realloc(g.fp_cb, fp_bytes);
        if (!n) { eng_drop("n0", prim); return; }
        g.fp_cb = n;
        g.fp_cb_cap = fp_bytes;
    }
    memset(g.fp_cb, 0, fp_bytes);
    if (g.fp_constants->count)
        memcpy(g.fp_cb, g.fp_constants->values, g.fp_constants->count * 16u);
    /* PS3RECOMP_ENG_FPK_PIPE=<p>: the fragment constants each draw through
     * pipeline <p> (pass-log p= number) receives, first N draws per 600
     * frames (PS3RECOMP_ENG_FPK_N, default 8) -- tells "the shader math is
     * wrong" from "it was handed zeros". PS3RECOMP_ENG_FPK_AFTER=<sec> waits
     * that long after the pipeline's first draw (a scene, not the boot), and
     * the vertex constants the program reads ([vpk]) come with each dump. */
    { static long fpk = -2; static u32 fpk_n; static long after; static u64 fpk_fp;
      if (fpk == -2) { const char* e = getenv("PS3RECOMP_ENG_FPK_PIPE"); fpk = e ? strtol(e, 0, 10) : -1;
                       const char* c = getenv("PS3RECOMP_ENG_FPK_N"); fpk_n = c ? (u32)atoi(c) : 8u;
                       const char* a = getenv("PS3RECOMP_ENG_FPK_AFTER"); after = a ? strtol(a, 0, 10) : 0;
                       /* PS3RECOMP_ENG_FPK_FP=<hex>: by fragment program hash instead of p= */
                       const char* h = getenv("PS3RECOMP_ENG_FPK_FP"); fpk_fp = h ? strtoull(h, 0, 16) : 0;
                       if (fpk_fp) fpk = 0x7FFFFFFFL; }
      int fpk_hit = fpk >= 0 && pipeline == (u32)fpk;
      if (fpk_fp) { const eng_fp_memo* fpm = NULL;
          fpk_hit = eng_guest_programs(NULL, &fpm) && fpm && fpm->structural == fpk_fp; }
      if (fpk_hit) {
          static u32 n, win = ~0u; static unsigned long long t0;
          extern unsigned long long ps3_ms_now(void);
          if (!t0) t0 = ps3_ms_now();
          if (g.frames / 600 != win) { win = g.frames / 600; n = 0; }
          if (ps3_ms_now() - t0 >= (unsigned long long)after * 1000ull && n++ < fpk_n) {
              const float* k = (const float*)g.fp_cb;
              fprintf(stderr, "[fpk] p=%u frame=%u draw=%u n=%u consts=%u fp=%u:0x%08X\n", pipeline,
                      g.frames, g.guest_draws, n_draw, g.fp_constants->count,
                      rsx_dsp_reg(&g.rsx, 0x08E4) & 3u, rsx_dsp_reg(&g.rsx, 0x08E4) & ~3u);
              for (u32 q = 0; q < g.fp_constants->count; q++)
                  fprintf(stderr, "[fpk]   k[%2u] = (%g %g %g %g)\n", q,
                          k[q * 4], k[q * 4 + 1], k[q * 4 + 2], k[q * 4 + 3]);
              for (u32 c = g.vpc_lo; c < g.vpc_lo + g.vpc_n && c < RSX_DSP_NUM_CONSTANTS; c++) {
                  float v[4]; memcpy(v, g.rsx.constants[c], sizeof v);
                  if (!(v[0] != 0.0f || v[1] != 0.0f || v[2] != 0.0f || v[3] != 0.0f)) continue;
                  fprintf(stderr, "[vpk]   c[%3u] = (%g %g %g %g)\n", c, v[0], v[1], v[2], v[3]);
              }
          }
      } }
    /* PS3RECOMP_ENG_VPC_WATCH=<p>:<c>: how often draws through pipeline <p>
     * run with vertex constant <c> all zero, per 600 frames -- a state
     * register that is sometimes unset at draw time is a FIFO ordering or
     * sync problem, not a shader one. */
    { static long wp = -2, wc; static u32 zero, total, win = ~0u;
      if (wp == -2) { const char* e = getenv("PS3RECOMP_ENG_VPC_WATCH"); wp = -1;
          if (e) { char* d; wp = strtol(e, &d, 10); wc = (*d == ':') ? strtol(d + 1, 0, 10) : 0; } }
      if (wp >= 0 && pipeline == (u32)wp && wc >= 0 && wc < RSX_DSP_NUM_CONSTANTS) {
          float v[4]; memcpy(v, g.rsx.constants[wc], sizeof v);
          total++; if (v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f && v[3] == 0.0f) { zero++;
              static u32 said; if (said++ < 40)
                  fprintf(stderr, "[vpcwatch] ZERO c[%ld] at frame %u draw %u (pipeline %ld)\n", wc, g.frames, g.guest_draws, wp); }
          if (g.frames / 600 != win) { if (win != ~0u)
              fprintf(stderr, "[vpcwatch] p=%ld c[%ld] zero at %u of %u draws (frames %u..%u)\n", wp, wc, zero, total, win * 600, g.frames);
              win = g.frames / 600; zero = total = 0; } } }
    { float* alpha = (float*)(g.fp_cb + nslots * 16u);
      alpha[0] = rsx_fp_alpha_ref(rs.alpha_ref_raw, rs.alpha_ref_format);
      /* WPOS y = pos.y * alpha[1] + alpha[2]: SHADER_WINDOW (0x1D88) bits
       * 0..11 height, bit 12 origin (1 = bottom: y counts up from the
       * bottom row). */
      const u32 win = rsx_dsp_reg(&g.rsx, 0x1D88);
      const int bottom = (win >> 12) & 1;
      alpha[1] = bottom ? -1.0f : 1.0f;
      alpha[2] = bottom ? (float)(win & 0xFFFu) : 0.0f;
      alpha[3] = 0.0f;
      if (s_dbz.unit) { alpha[4] = s_dbz.mn; alpha[5] = s_dbz.mx; alpha[6] = alpha[7] = 0.0f; } }

    /* PS3RECOMP_ENG_OCCDUMP=<sec>:<dir>[:<hex>,<hex>..]: DIAGNOSTIC for the
     * occlusion volumes (default programs 5f740845528b0e62 props and
     * 7875289ea6b856a6 characters). In one frame, <sec> seconds after their
     * first draw: the render target's bytes before every volume draw and
     * after the last one (rt_NNN.rgba), the depth snapshot and normals they
     * sample (unit0.rgba / unit1.rgba), each cone LUT raw (lut_<off>.bin) and
     * every draw's constants and state (draws.txt) -- so the per-draw alpha
     * the GPU produced can be checked against the program's math offline.
     * Every dump flushes and waits: one frame, debugging only.
     * PS3RECOMP_ENG_OCCDUMP_TRIGGER=<file>: instead of the timer, dump the next
     * frame each time <file> appears (it is removed), into <dir>/dNN -- for a
     * windowed session at the spot that looks wrong (tools/play_dump.sh). */
    { static int oinit; static u64 ofp[4] = { 0x5f740845528b0e62ull, 0x7875289ea6b856a6ull }; static int nofp = 2;
      static long osec = -1; static char odir[400]; static unsigned long long ot0;
      static u32 oframe = ~0u, on_draw, olast_h, olast_w, olast_hh; static int ostate; /* 0 wait, 1 capturing, 2 done */
      static u32 oluts[64], nluts; static int odone_u[16]; static char ocur[460]; static u32 ondump; static u32 ounits = 3;
      static const char* otrig;
      if (!oinit) { oinit = 1; const char* e = getenv("PS3RECOMP_ENG_OCCDUMP");
          otrig = getenv("PS3RECOMP_ENG_OCCDUMP_TRIGGER");
          /* PS3RECOMP_ENG_OCCDUMP_UNITS=<hex mask>: which texture units of the
           * listed programs to read back (default 3: depth snapshot, normals);
           * only 8-bit ARGB images (a cube or another format is skipped). With
           * the composite's hash (f384f111ad5956ba) and 0x3F, every input of
           * the lighting composite in one frame. */
          { const char* m = getenv("PS3RECOMP_ENG_OCCDUMP_UNITS"); if (m) ounits = (u32)strtoul(m, 0, 16); }
          if (e) { char* d; osec = strtol(e, &d, 10);
                   if (*d == ':') { const char* p = d + 1; const char* c = strchr(p, ':');
                       size_t n = c ? (size_t)(c - p) : strlen(p); if (n >= sizeof odir) n = sizeof odir - 1;
                       memcpy(odir, p, n); odir[n] = 0;
                       if (c) { nofp = 0; c++; while (*c && nofp < 4) { ofp[nofp++] = strtoull(c, (char**)&c, 16); if (*c == ',') c++; else break; } } } } }
      if (!ocur[0] && odir[0]) snprintf(ocur, sizeof ocur, "%s", odir);
      if ((osec >= 0 || otrig) && odir[0] && (ostate < 2 || otrig) && g.be->readback && g.be->submit_and_wait) {
          if (otrig && ostate == 2) ostate = 0;   /* ready for the next trigger */
          const u64 fk = eng_current_fp_structural();
          int vol = 0; for (int k = 0; k < nofp; k++) if (fk && fk == ofp[k]) vol = 1;
          extern unsigned long long ps3_ms_now(void);
          if (vol && !ot0) ot0 = ps3_ms_now();
          char path[512];
          /* PS3RECOMP_ENG_OCCDUMP_SPAN=1: the listed programs' draws are
           * spread over the frame (the sun mask: one draw after each shadow
           * cascade), so the dump goes on to the frame's end, and the first
           * other draw after each listed one dumps the target as that draw
           * left it (rt_NNN_after.rgba, NNN = the listed draw). */
          static int ospan = -1, olastvol;
          if (ospan < 0) { const char* e = getenv("PS3RECOMP_ENG_OCCDUMP_SPAN"); ospan = e ? atoi(e) : 0; }
          if (ospan && ostate == 1 && !vol && olastvol && g.frames == oframe && olast_h) {
              u8* px = (u8*)malloc((size_t)olast_w * olast_hh * 4);
              if (px) { g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
                  g.be->readback(g.be->user, olast_h, 0, 0, olast_w, olast_hh, px, olast_w * 4);
                  snprintf(path, sizeof path, "%s/rt_%03u_after.rgba", ocur, on_draw - 1u);
                  FILE* f = fopen(path, "wb"); if (f) { fwrite(px, 1, (size_t)olast_w * olast_hh * 4, f); fclose(f); }
                  free(px); }
          }
          if (!vol) olastvol = 0;
          /* the frame ended, or a non-volume draw follows the volumes: final dump */
          if (ostate == 1 && ((!vol && !ospan) || g.frames != oframe) && olast_h) {
              u8* px = (u8*)malloc((size_t)olast_w * olast_hh * 4);
              if (px) { g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
                  g.be->readback(g.be->user, olast_h, 0, 0, olast_w, olast_hh, px, olast_w * 4);
                  snprintf(path, sizeof path, "%s/rt_%03u.rgba", ocur, on_draw);
                  FILE* f = fopen(path, "wb"); if (f) { fwrite(px, 1, (size_t)olast_w * olast_hh * 4, f); fclose(f); }
                  free(px); }
              fprintf(stderr, "[occdump] frame %u: %u volume draws dumped to %s\n", oframe, on_draw, ocur);
              ostate = 2;
          }
          int arm = 0;
          static u32 ochk = ~0u;   /* the trigger file is looked for once a frame */
          if (otrig) { FILE* tf = (ostate == 0 && g.frames != ochk) ? fopen(otrig, "r") : NULL; ochk = g.frames;
              if (tf) { fclose(tf); remove(otrig); arm = 1;
                  snprintf(ocur, sizeof ocur, "%s/d%02u", odir, ++ondump); mkdir(ocur, 0755); } }
          else arm = vol && ps3_ms_now() - ot0 >= (unsigned long long)osec * 1000ull;
          if (ostate == 0 && arm) { ostate = 3; on_draw = 0; olast_h = 0; nluts = 0; memset(odone_u, 0, sizeof odone_u); }
          if (vol && ostate == 3) { ostate = 1; oframe = g.frames; }
          if (vol && ostate == 1 && g.frames == oframe && n_targets) {
              const eng_surface* es = &g.surfaces[targets[0]];
              g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
              u8* px = (u8*)malloc((size_t)es->w * es->h * 4);
              if (px) { g.be->readback(g.be->user, es->handle, 0, 0, es->w, es->h, px, es->w * 4);
                  snprintf(path, sizeof path, "%s/rt_%03u.rgba", ocur, on_draw);
                  FILE* f = fopen(path, "wb"); if (f) { fwrite(px, 1, (size_t)es->w * es->h * 4, f); fclose(f); }
                  free(px); }
              olast_h = es->handle; olast_w = es->w; olast_hh = es->h;
              for (u32 u = 0; u < 16; u++) {
                  if (!(ounits >> u & 1u)) continue;
                  rsx_dsp_texture t; rsx_dsp_get_texture(&g.rsx, u, &t);
                  if (ospan) snprintf(path, sizeof path, "%s/unit%u_d%03u.rgba", ocur, u, on_draw);
                  else snprintf(path, sizeof path, "%s/unit%u.rgba", ocur, u);
                  const u32 obase = t.format & 0x9Fu;
                  if (!t.enabled || !textures[u] || !t.width || !t.height || odone_u[u] || t.cubemap ||
                      (u >= 2 && obase != 0x85u && obase != 0x81u)) continue;
                  const u32 obpp = obase == 0x81u ? 1u : 4u;   /* B8 (the SSAO term) reads back one byte a texel */
                  if (obpp == 1u) snprintf(path, sizeof path, "%s/unit%u.r8", ocur, u);
                  if (!ospan) odone_u[u] = 1;   /* SPAN: every draw's inputs */
                  { char ip[512]; snprintf(ip, sizeof ip, "%s/units.txt", ocur); FILE* fi = fopen(ip, "a");
                    if (fi) { fprintf(fi, "unit %u fp %016llx loc %u off 0x%08X fmt 0x%02X %ux%u remap 0x%08X addr 0x%08X\n", u,
                                      (unsigned long long)fk, t.location, t.offset, t.format, t.width, t.height, t.remap, t.wrap); fclose(fi); } }
                  u8* tp = (u8*)malloc((size_t)t.width * t.height * 4);
                  if (!tp) continue;
                  g.be->readback(g.be->user, textures[u], 0, 0, t.width, t.height, tp, t.width * obpp);
                  FILE* f = fopen(path, "wb"); if (f) { fwrite(tp, 1, (size_t)t.width * t.height * obpp, f); fclose(f); }
                  free(tp);
              }
              rsx_dsp_texture lt; rsx_dsp_get_texture(&g.rsx, 2, &lt);
              if (lt.enabled && lt.width) {
                  const u32 key = lt.offset ^ (lt.location << 31);
                  u32 k = 0; while (k < nluts && oluts[k] != key) k++;
                  if (k == nluts && nluts < 64) { oluts[nluts++] = key;
                      const u32 depth = (lt.dimension == 3 && !lt.cubemap && lt.depth) ? lt.depth : 1u;
                      const u32 span = depth > 1 ? eng_texture_span_3d(lt.format, lt.width, lt.height, depth, lt.mipmaps, lt.pitch)
                                                 : eng_texture_span(lt.format, lt.width, lt.height, lt.mipmaps, lt.pitch, (int)lt.cubemap);
                      const u8* src = span ? eng_guest_ptr(NULL, lt.location, lt.offset, span) : NULL;
                      snprintf(path, sizeof path, "%s/lut_%u_%08X.bin", ocur, lt.location, lt.offset);
                      FILE* f = src ? fopen(path, "wb") : NULL; if (f) { fwrite(src, 1, span, f); fclose(f); } } }
              snprintf(path, sizeof path, "%s/draws.txt", ocur);
              FILE* f = fopen(path, "a");
              if (f) {
                  fprintf(f, "draw %u frame %u fp %016llx p %u n %u rt h%u off 0x%08X %ux%u ztest %u zfunc 0x%X zwrite %u cull %u/0x%X front 0x%X stencil %u func 0x%X ref 0x%02X mask 0x%02X blend 0x%08X cmask 0x%08X\n",
                          on_draw, g.frames, (unsigned long long)fk, pipeline, n_draw, es->handle, es->offset, es->w, es->h,
                          rs.depth_test, rs.depth_func, rs.depth_write, rs.cull_enable, rs.cull_face, rs.front_face,
                          rs.stencil_enable, rs.s_func, rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC_REF) & 0xFFu,
                          rsx_dsp_reg(&g.rsx, 0x0330) & 0xFFu, rsx_dsp_reg(&g.rsx, 0x0314), rsx_dsp_reg(&g.rsx, 0x0324));
                  for (u32 u = 0; u < 3; u++) { rsx_dsp_texture t; rsx_dsp_get_texture(&g.rsx, u, &t);
                      fprintf(f, "tex %u en %u h%u loc %u off 0x%08X fmt 0x%02X %ux%u depth %u dim %u remap 0x%08X filter 0x%08X addr 0x%08X\n",
                              u, t.enabled, textures[u], t.location, t.offset, t.format, t.width, t.height, t.depth, t.dimension,
                              t.remap, t.filter, t.wrap); }
                  fprintf(f, "xf %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g\n", xf[0], xf[1], xf[2], xf[3], xf[4], xf[5], xf[6], xf[7]);
                  const float* k = (const float*)g.fp_cb;
                  for (u32 q = 0; q < g.fp_constants->count; q++)
                      fprintf(f, "k %u %.9g %.9g %.9g %.9g\n", q, k[q * 4], k[q * 4 + 1], k[q * 4 + 2], k[q * 4 + 3]);
                  for (u32 c = 0; c < RSX_DSP_NUM_CONSTANTS; c++) {
                      float v[4]; memcpy(v, g.rsx.constants[c], sizeof v);
                      if (!(v[0] != 0.0f || v[1] != 0.0f || v[2] != 0.0f || v[3] != 0.0f)) continue;
                      if (!(c >= 256 && c <= 272) && c != 466 && c != 467) continue;
                      fprintf(f, "c %u %.9g %.9g %.9g %.9g\n", c, v[0], v[1], v[2], v[3]);
                  }
                  fclose(f);
              }
              on_draw++; olastvol = 1;
          }
      } }

    DL_MARK(7);
    /* The depth attachment is cleared the first time it is bound, so a title
     * that never clears its shadow zeta still tests against something. */
    const u32 depth_handle = (zslot != ENG_INVALID) ? g.zdepths[zslot].handle : 0;
    if (zslot != ENG_INVALID && !g.zdepths[zslot].cleared) {
        g.be->clear_depth_stencil(g.be->user, depth_handle,
                                  RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL,
                                  1.0f, 0);
        g.zdepths[zslot].cleared = 1;
        g.zdepths[zslot].had_write = 0;
    }

    u32 handles[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 i = 0; i < n_targets; i++) handles[i] = g.surfaces[targets[i]].handle;
    g.be->bind_targets(g.be->user, handles, n_targets, depth_handle);
    g.be->bind_pipeline(g.be->user, pipeline);
    if (vpc_range) {
        if (g.be->vs_constants_gen) g.be->vs_constants_gen(g.be->user, g.rsx.const_gen);   /* (rsx-vtx) */
        eng_bind_vs_range(xf, sizeof xf);
    }
    else
        rsx_replay_output_vs_constants(s_replay_capture_enabled == 1 ? &s_replay_output : NULL,
            g.be, g.vp_cb, ENG_VP_CB_BYTES);
    rsx_replay_output_ps_constants(s_replay_capture_enabled ? &s_replay_output : NULL,
        g.be, g.fp_cb, fp_bytes);
    g.be->bind_textures(g.be->user, textures, samplers, tex_mask);
    g.be->bind_vertex_textures(g.be->user, vtextures, vsamplers, vtex_mask);
    DL_MARK(8);
    /* (fx12) PS3RECOMP_FX_GLOW: a target kept at the guest's size shares its
     * depth buffer with targets drawn at the internal resolution. The glow
     * chain's passes test no depth (HUDLOG cut3, kuo8-soft); say so if one
     * ever does. */
    if (__builtin_expect(n_targets && g.surfaces[targets[0]].keep && rs.depth_test && zslot != ENG_INVALID, 0)) {
        static u32 said;
        if (said < 8) {
            said++;
            fprintf(stderr, "[glow] depth-tested draw into the guest-size target 0x%08X %ux%u (fp %016llx, zeta 0x%08X):"
                            " its depth buffer may be at the render resolution\n",
                    g.surfaces[targets[0]].offset, g.surfaces[targets[0]].w, g.surfaces[targets[0]].h,
                    (unsigned long long)eng_current_fp_structural(), g.zdepths[zslot].offset);
        }
    }
    /* PS3RECOMP_ENG_CUBELOG=1 (eng_cube_unit): the reporting composite draw's
     * bound handles and the ambient constants it was handed. */
    if (__builtin_expect(s_cube_rep, 0)) {
        s_cube_rep = 0; s_cube_armed = 0;
        const float* k = (const float*)g.fp_cb;
        const u32 nk = g.fp_constants ? g.fp_constants->count : 0u;
        char tb[256]; int tp = 0; tb[0] = 0;
        for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES && tp < (int)sizeof tb - 16; u++)
            if (tex_mask & (1u << u)) tp += snprintf(tb + tp, sizeof tb - (size_t)tp, " u%u=h%u", u, textures[u]);
        rsx_logf("[cubelog]   bound:%s\n", tb);
        if (k && nk > 15u)
            rsx_logf("[cubelog]   ambient scale fpc[9].x %g (stencil bit 7) fpc[11].x %g (world); sun fpc[15] (%g %g %g); fpc[22] (%g %g %g %g)%s\n",
                     k[9 * 4], k[11 * 4], k[15 * 4], k[15 * 4 + 1], k[15 * 4 + 2],
                     nk > 22u ? k[22 * 4] : 0.0f, nk > 22u ? k[22 * 4 + 1] : 0.0f, nk > 22u ? k[22 * 4 + 2] : 0.0f,
                     nk > 22u ? k[22 * 4 + 3] : 0.0f, nk > 22u ? "" : " (fewer than 23 constants)");
        else rsx_logf("[cubelog]   fragment constants: %u (not the composite's layout)\n", nk);
    }
    /* PS3RECOMP_ENG_HUDLOG=<sec>: DIAGNOSTIC (PS3_ASPECT). Every draw without
     * a depth test into a single target, for the first world frame <sec>
     * seconds after the first draw and the two after it (a game frame spans
     * two present slices): programs, vertex count, the
     * position attribute's range and the guest viewport -- what tells the
     * title's 2D overlay from its full-screen passes. */
    { static long hsec = -2; static u32 hframe = ~0u, hdone, hafter_frame = ~0u; static unsigned long long ht0;
      static u64 hafter;   /* PS3RECOMP_ENG_HUDLOG_AFTER=<fp hex>: also every draw after it in its frame */
      /* PS3RECOMP_ENG_HUDLOG=<sec>[,<sec>...]: one three-frame window per time
       * (A/B inside one run: a working scene, then a broken one). */
      static long hlist[8]; static u32 hn, hi;
      if (hsec == -2) { const char* e = getenv("PS3RECOMP_ENG_HUDLOG");
                        while (e && *e && hn < 8) { char* q; const long v = strtol(e, &q, 10);
                                                    if (q == e) break; hlist[hn++] = v; e = *q == ',' ? q + 1 : q; }
                        hsec = hn ? hlist[0] : -1;
                        const char* f = getenv("PS3RECOMP_ENG_HUDLOG_AFTER"); hafter = f ? strtoull(f, 0, 16) : 0; }
      if (hdone && hi + 1u < hn) { hsec = hlist[++hi]; hdone = 0; hframe = ~0u; }
      /* (minimap) PS3RECOMP_ENG_HUDLOG_KEY=1: the host key (F9, the playlog
       * MARK) asks for the next two frames' draws into a display buffer, depth
       * tested or not -- the HUD's layers ARE depth tested (inFAMOUS 2: LessEqual
       * + write, one z per layer, drawn back to front), so the timed window's
       * "no depth test" filter does not see them. Every HUD quad of the moment
       * the player saw something wrong: the minimap's markers among them, with
       * their textures, constants (c[256..] the minimap matrix, c[466].x the
       * layer) and input position/colour ranges. */
      static int hkey = -1; static u32 kframe = ~0u;
      if (__builtin_expect(hkey < 0, 0)) { const char* e = getenv("PS3RECOMP_ENG_HUDLOG_KEY"); hkey = e && *e && *e != '0'; }
      if (hkey && __atomic_load_n(&g_rsx_hudlog_key, __ATOMIC_ACQUIRE)) {
          __atomic_store_n(&g_rsx_hudlog_key, 0, __ATOMIC_RELAXED);
          kframe = g.frames + 1u;
          rsx_logf("[hudlog] key at frame %u: every draw into a display buffer in frames %u..%u follows\n",
                   g.frames, kframe, kframe + 1u);
      }
      int kdisp = 0;
      if (kframe != ~0u && g.frames - kframe <= 1u && n_targets == 1)
          for (u32 b = 0; b < 8u && !kdisp; b++)
              kdisp = g.display_buffers[b].valid && g.display_buffers[b].location == g.surfaces[target].location &&
                      g.display_buffers[b].offset == g.surfaces[target].offset;
      int hlog = 0;
      const eng_vp_memo* vpm = NULL; const eng_fp_memo* fpm = NULL;
      if (hsec >= 0 && !hdone) {
          extern unsigned long long ps3_ms_now(void);
          if (!ht0) ht0 = ps3_ms_now();
          if (hframe == ~0u && g.guest_draws > 1000 && ps3_ms_now() - ht0 >= (unsigned long long)hsec * 1000ull) hframe = g.frames;
          if (hframe != ~0u && g.frames > hframe + 2u) hdone = 1;
          if (hframe != ~0u && g.frames - hframe <= 2u) eng_guest_programs(&vpm, &fpm);
          const int after = hafter_frame == g.frames;
          if (hafter && fpm && fpm->structural == hafter) hafter_frame = g.frames;
          /* PS3RECOMP_ENG_HUDLOG_RT=<hex offset>: every draw into that colour
           * target too, depth-tested or not (light volumes, MRT passes). */
          static long hrt = -2;
          if (hrt == -2) { const char* e = getenv("PS3RECOMP_ENG_HUDLOG_RT"); hrt = e ? (long)strtoul(e, 0, 16) : -1; }
          const int rt_match = hrt >= 0 && n_targets && g.surfaces[target].offset == (u32)hrt;
          hlog = hframe != ~0u && g.frames - hframe <= 2u && (after || rt_match || (n_targets == 1 && !rs.depth_test));
      }
      if (kdisp) { if (!fpm) eng_guest_programs(&vpm, &fpm); hlog = 1; }
      if (hlog) {
              float mn[4] = { 1e30f, 1e30f, 1e30f, 1e30f }, mx[4] = { -1e30f, -1e30f, -1e30f, -1e30f };
              const s8 ps = layout.slot_by_attr[0];
              if (ps >= 0 && dc.verts && !(dc.vbuf_hit && indexed))
                  for (u32 v = 0; v < uploaded_hud_n(dc.n_verts, n_draw, indexed); v++) {
                      const float* q = (const float*)((const u8*)dc.verts + (size_t)v * layout.stride + (size_t)ps * 16u);
                      for (int c = 0; c < 4; c++) { if (q[c] < mn[c]) mn[c] = q[c]; if (q[c] > mx[c]) mx[c] = q[c]; } }
              rsx_logf("[hudlog] f=%u d=%u nt=%u z=%u/0x%X rt=0x%08X %ux%u fp=%016llx vp=%016llx vpc=%u+%u n=%u blend=%u cmask=0x%08X vps=(%g %g) vpt=(%g %g) pos x[%g,%g] y[%g,%g] z[%g,%g] w[%g,%g]\n",
                      g.frames, g.guest_draws, n_targets, rs.depth_test, rs.depth_func, g.surfaces[target].offset, g.surfaces[target].w, g.surfaces[target].h,
                      (unsigned long long)(fpm ? fpm->structural : 0), (unsigned long long)(vpm ? vpm->hash : 0),
                      g.vpc_lo, g.vpc_n, dc.n_verts, rs.blend_enable, rsx_dsp_reg(&g.rsx, 0x0324),
                      vp.scale[0], vp.scale[1], vp.translate[0], vp.translate[1],
                      mn[0], mx[0], mn[1], mx[1], mn[2], mx[2], mn[3], mx[3]);
              /* (minimap) the colour input (attribute 3, COLOR0) the same way: a
               * marker drawn with alpha 0 is drawn and still invisible. No ranges
               * (1e+30) = the vertices came from the vertex cache unread. */
              { const s8 cs = layout.slot_by_attr[3];
                if (cs >= 0) {
                    float cn[4] = { 1e30f, 1e30f, 1e30f, 1e30f }, cx[4] = { -1e30f, -1e30f, -1e30f, -1e30f };
                    if (dc.verts && !(dc.vbuf_hit && indexed))
                        for (u32 v = 0; v < uploaded_hud_n(dc.n_verts, n_draw, indexed); v++) {
                            const float* q = (const float*)((const u8*)dc.verts + (size_t)v * layout.stride + (size_t)cs * 16u);
                            for (int c = 0; c < 4; c++) { if (q[c] < cn[c]) cn[c] = q[c]; if (q[c] > cx[c]) cx[c] = q[c]; } }
                    rsx_logf("[hudlog]   colour r[%g,%g] g[%g,%g] b[%g,%g] a[%g,%g]\n",
                             cn[0], cx[0], cn[1], cx[1], cn[2], cx[2], cn[3], cx[3]);
                } }
              /* The blend itself (SFACTOR/DFACTOR/EQUATION, A<<16|RGB) and the
               * blend colour 0x0310+.. -- what a fade or composite does with
               * the frame under it. */
              rsx_logf("[hudlog]   blend sf=0x%08X df=0x%08X eq=0x%08X color=0x%08X tex_mask=0x%X\n",
                      rsx_dsp_reg(&g.rsx, M_BLEND_SFACTOR), rsx_dsp_reg(&g.rsx, M_BLEND_DFACTOR),
                      rsx_dsp_reg(&g.rsx, M_BLEND_EQUATION), rsx_dsp_reg(&g.rsx, 0x031C), tex_mask);
              /* What can reject every fragment of a draw whose depth test is
               * off: the stencil test, the scissor, depth bounds. */
              rsx_logf("[hudlog]   stencil en=%u func=0x%X ref=0x%02X fmask=0x%02X wmask=0x%02X ops=0x%X/0x%X/0x%X two=%u dbounds=%u scissor=0x%08X/0x%08X zslot=%d vpz=(%g %g) zminmax=0x%X\n",
                      rsx_dsp_reg(&g.rsx, M_STENCIL_TEST_ENABLE) & 1u, rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC),
                      rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC_REF) & 0xFFu, rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC_MASK) & 0xFFu,
                      rsx_dsp_reg(&g.rsx, M_STENCIL_MASK) & 0xFFu, rsx_dsp_reg(&g.rsx, M_STENCIL_OP_FAIL),
                      rsx_dsp_reg(&g.rsx, M_STENCIL_OP_ZFAIL), rsx_dsp_reg(&g.rsx, M_STENCIL_OP_ZPASS),
                      rsx_dsp_reg(&g.rsx, M_TWO_SIDED_STENCIL) & 1u, rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_ENABLE) & 1u,
                      rsx_dsp_reg(&g.rsx, 0x08C0), rsx_dsp_reg(&g.rsx, 0x08C4), zslot == ENG_INVALID ? -1 : (int)zslot,
                      vp.scale[2], vp.translate[2], rsx_dsp_reg(&g.rsx, 0x1D78));
              { const float* k = (const float*)g.fp_cb;   /* the fragment constants handed over */
                const u32 nk = g.fp_constants->count;
                for (u32 i = 0; i < nk && i < 32u; i++)
                    rsx_logf("[hudlog]   fpc[%u] = (%g %g %g %g)\n", i, k[i*4], k[i*4+1], k[i*4+2], k[i*4+3]);
                if (!nk) rsx_logf("[hudlog]   fpc: none\n");
                char tb[256]; int tp = 0;
                tb[0] = 0;   /* (minimap) no unit bound: an empty list, not stack bytes */
                for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES && tp < (int)sizeof tb - 16; u++)
                    if (tex_mask & (1u << u)) tp += snprintf(tb + tp, sizeof tb - (size_t)tp, " u%u=h%u", u, textures[u]);
                rsx_logf("[hudlog]   textures:%s\n", tb);
                /* Each sampled unit's raw state: what a read returning black
                 * was given (format, remap, filter, wrap, LOD control). */
                for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
                    if (!(tex_mask & (1u << u))) continue;
                    rsx_dsp_texture t; rsx_dsp_get_texture(&g.rsx, u, &t);
                    rsx_logf("[hudlog]     u%u en %u loc %u off 0x%08X fmt 0x%02X %ux%u mips %u pitch %u cube %u dim %u remap 0x%08X filter 0x%08X ctl0 0x%08X wrap 0x%08X\n",
                            u, t.enabled, t.location, t.offset, t.format, t.width, t.height, t.mipmaps, t.pitch,
                            t.cubemap, t.dimension, t.remap, t.filter, t.control0, t.wrap);
                } }
              for (u32 c = g.vpc_lo; c < g.vpc_lo + g.vpc_n && c < g.vpc_lo + 6u && c < RSX_DSP_NUM_CONSTANTS; c++) {
                  float v4[4]; memcpy(v4, g.rsx.constants[c], sizeof v4);
                  rsx_logf("[hudlog]   c[%u] = (%g %g %g %g)\n", c, v4[0], v4[1], v4[2], v4[3]); }
              /* The rows full-screen passes take clip z/w and texcoord
               * transforms from (463..467), whatever the program's range. */
              if (g.vpc_lo + g.vpc_n > 463u && g.vpc_lo < 458u)
                  for (u32 c = 463; c < 468; c++) {
                      float v4[4]; memcpy(v4, g.rsx.constants[c], sizeof v4);
                      rsx_logf("[hudlog]   c[%u] = (%g %g %g %g)\n", c, v4[0], v4[1], v4[2], v4[3]); }
          } }
    /* PS3RECOMP_FX_LOG=1 (diagnostic): once a second, how strong the game's
     * DOF/edge-blur pass is (ENG_DOF_BLEND_FP): the largest edge weight of its
     * screen mesh (vertex attribute 8, the tc0.z the pass reads; "cached" =
     * the vertices did not change since they were last read), and the depth
     * of field strengths c4.x / c5.x. */
    { static int on = -1; if (on < 0) on = getenv("PS3RECOMP_FX_LOG") ? 1 : 0;
      const eng_fp_memo* xfm = NULL;
      if (on && eng_guest_programs(NULL, &xfm) && xfm && xfm->structural == ENG_DOF_BLEND_FP) {
          extern unsigned long long ps3_ms_now(void);
          static unsigned long long t0, last; static float emax = -1.0f, dmax; static u32 draws, nread;
          if (!t0) t0 = ps3_ms_now();
          const s8 es = layout.slot_by_attr[8];
          if (es >= 0 && dc.verts && !(dc.vbuf_hit && indexed)) {
              float e = 0.0f;
              for (u32 v = 0; v < uploaded_hud_n(dc.n_verts, n_draw, indexed); v++) {
                  const float* q = (const float*)((const u8*)dc.verts + (size_t)v * layout.stride + (size_t)es * 16u);
                  if (fabsf(q[0]) > e) e = fabsf(q[0]);
              }
              if (e > emax) emax = e;
              nread++;
          }
          if (g.fp_constants->count > 5u) { const float* k = (const float*)g.fp_cb;
              if (k[16] > dmax) dmax = k[16]; if (k[20] > dmax) dmax = k[20]; }
          draws++;
          const unsigned long long now = ps3_ms_now();
          if (now - last >= 1000ull) {
              /* (dofov) the setting, what it gives now, what the title says (1 gameplay, 0 not, -1 nothing) */
              const int dmode = __atomic_load_n(&s_fx_dof_mode, __ATOMIC_RELAXED);
              const int deff = __atomic_load_n(&s_fx_dof, __ATOMIC_RELAXED), dview = ps3_title_view_gameplay(now);
              if (emax >= 0.0f) fprintf(stderr, "[fxlog] t=%.0f s (clock %.1f) DOF pass x%u: edge weight max %.3f, dof strength max %.3f (setting %d, on %d, view %d)\n",
                                        (double)(now - t0) / 1000.0, (double)now / 1000.0, draws, emax, dmax, dmode, deff, dview);
              else fprintf(stderr, "[fxlog] t=%.0f s (clock %.1f) DOF pass x%u: edge weight cached, dof strength max %.3f (setting %d, on %d, view %d)\n",
                           (double)(now - t0) / 1000.0, (double)now / 1000.0, draws, dmax, dmode, deff, dview);
              last = now; emax = -1.0f; dmax = 0.0f; draws = nread = 0;
          } } }
    /* PS3_ASPECT_HUD_AFTER=<fp hex>[,<fp hex>..]: the title's 2D overlay for
     * a backend rendering wide (PS3_ASPECT, set_hud). The listed fragment
     * programs are the title's last full-screen pass of a 3D frame (its
     * composite); the draws after it in that frame into a display-sized
     * target are the HUD, and so is every display-sized draw of a frame that
     * has no composite at all (menus, motion comics, movies, loading screens;
     * judged by the frame before, since draws are recorded in order). Those
     * keep 16:9 in the middle of the wide picture; the 3D frame up to and
     * including the composite fills it. Frames are counted when they draw
     * (the host clock's repeat presents do not). Unset: nothing is flagged
     * and everything stretches with the 3D picture. */
    if (g.be->set_hud) {
        if (s_hud_n < 0) { s_hud_n = 0;
            /* Only while a wide picture is asked for: unset (or 16:9) costs nothing.
             * [wide] PS3RECOMP_ASPECT is the Vulkan backend's name; it installs
             * set_hud only when the picture really is wide. */
            const char* asp = getenv("PS3_ASPECT");
            const char* asp2 = getenv("PS3RECOMP_ASPECT");
            const int wide = (asp && *asp && strcmp(asp, "16:9")) || (asp2 && *asp2 && strcmp(asp2, "16:9"));
            const char* e = wide ? getenv("PS3_ASPECT_HUD_AFTER") : NULL;
            { const char* wf = getenv("PS3RECOMP_WIDE_FILL"); s_wide_fill = !(wf && wf[0] == '0'); }   /* (dofov) */
            while (e && *e && s_hud_n < 8) { s_hud_fp[s_hud_n++] = strtoull(e, (char**)&e, 16); if (*e == ',') e++; else break; }
            s_wide_box = s_hud_n > 0 && s_wide_fill;
            if (s_hud_n) fprintf(stderr, "[engine] aspect: %d composite program(s) (PS3_ASPECT_HUD_AFTER, first %016llx): "
                                         "display draws after them keep 16:9%s\n", s_hud_n, (unsigned long long)s_hud_fp[0],
                                         s_wide_fill ? ", except full-screen passes (the composite's vertex program, or a UI "
                                                       "quad over the whole screen; PS3RECOMP_WIDE_FILL=0: those too)" : "");
            else if (wide) fprintf(stderr, "[engine] aspect: no PS3_ASPECT_HUD_AFTER: the HUD stretches with the picture\n"); }
        int hud = 0, display = 0, filled = 0, wui = 0;
        float wbx[6] = { 0 }, wcb[4] = { 0 };   /* (dofov) a UI quad's position box and its clip box */
        if (s_hud_n) {
            if (g.frames != s_hud_frame) { s_hud_frame = g.frames; s_hud_slice++; s_hud_after = 0; }
            const eng_fp_memo* hfm = NULL; const eng_vp_memo* hvm = NULL;
            const u64 fk = eng_guest_programs(&hvm, &hfm) && hfm ? hfm->structural : 0;
            const u64 vk = hfm && hvm ? hvm->hash : 0;
            int composite = 0;
            for (int k = 0; k < s_hud_n; k++) if (fk && fk == s_hud_fp[k]) composite = 1;
            display = g.surfaces[target].w == g.width && g.surfaces[target].h == g.height;
            if (composite) { s_hud_after = 1; s_hud_seen = s_hud_slice; s_hud_comp_vp = vk; }
            else if (display) hud = s_hud_after || !s_hud_seen || s_hud_slice - s_hud_seen > 1u;
            /* (dofov) PS3RECOMP_WIDE_FILL (default 1): a draw after the composite that covers the whole guest
             * screen is a full-screen effect (the hurt overlay, fades, colour flashes), not a HUD piece: it fills
             * the wide picture like the 3D frame under it (stretched across, as the game drew it over 16:9).
             * Two ways to know: it uses the composite's own vertex program (the post passes' screen mesh), or it
             * is a UI quad (eng_wide_ui_vp) whose position box, through its two matrices, covers the screen (the
             * box comes from the vertices read now, or from the vertex cache entry they were made from). The
             * HUD's pieces (meters, minimap, prompts, subtitles, text) cover less and stay pinned. Only in a
             * frame with a composite (s_hud_after): a frame of overlay alone (menus, movies, loading) keeps its
             * 16:9 and its bars. 0 = every draw after the composite pinned (v0.5). */
            if (hud && s_hud_after && s_wide_fill) {
                if (vk && vk == s_hud_comp_vp) filled = 1;
                else if ((wui = eng_wide_ui_vp(hvm)) != 0) {
                    int have = 0;
                    if (!dc.vbuf_hit && dc.verts) have = eng_pos_box(dc.verts, &layout, uploaded_hud_n(dc.n_verts, n_draw, indexed), wbx);
                    else if (dc.vce && ((const eng_vc_entry*)dc.vce)->wbox_ok) { memcpy(wbx, ((const eng_vc_entry*)dc.vce)->wbox, sizeof wbx); have = 1; }
                    if (!have) wui = 3;                                   /* a UI quad whose vertices are unknown: pinned */
                    else if (eng_wide_covers(wbx, wcb)) filled = 2;
                    /* ... or one that reaches past the screen's left or right edge (the hurt overlay's blood splats
                     * sit half off the screen: pinned, the 16:9 border cut them with a hard vertical line) */
                    else if (wcb[0] < -1.001f || wcb[1] > 1.001f) filled = 3;
                }
                if (filled) { hud = 0; s_wide_filled++; }
            }
            /* (dofov) PS3RECOMP_WIDE_LOG=1 (diagnostic): once a second, the draws pinned as the HUD (after the
             * composite, display-sized): program, vertex count, the position attribute's range, the guest
             * viewport, the blend -- what tells a full-screen tint or fade from a HUD piece. */
            { static int wl = -1; static unsigned long long wl_last; static u32 wl_n;
              static struct { u64 fp, vph; u32 n, cnt; float x0, x1, y0, y1; float vs0, vs1, vt0, vt1; u32 sf, df, tm; int fill, ui; float cb[4]; } wl_e[32];
              if (wl < 0) { const char* e = getenv("PS3RECOMP_WIDE_LOG"); wl = e && *e == '1'; }
              if (wl && (hud || filled)) {
                  float mn[2] = { 1e30f, 1e30f }, mx[2] = { -1e30f, -1e30f };
                  const s8 ps = layout.slot_by_attr[0];
                  if (ps >= 0 && dc.verts && !(dc.vbuf_hit && indexed))
                      for (u32 v = 0; v < uploaded_hud_n(dc.n_verts, n_draw, indexed); v++) {
                          const float* q = (const float*)((const u8*)dc.verts + (size_t)v * layout.stride + (size_t)ps * 16u);
                          for (int c = 0; c < 2; c++) { if (q[c] < mn[c]) mn[c] = q[c]; if (q[c] > mx[c]) mx[c] = q[c]; } }
                  const u32 sf = rsx_dsp_reg(&g.rsx, M_BLEND_SFACTOR), df = rsx_dsp_reg(&g.rsx, M_BLEND_DFACTOR);
                  const eng_vp_memo* wvm = NULL; const eng_fp_memo* wfm = NULL;
                  eng_guest_programs(&wvm, &wfm);
                  const u64 vph = wvm ? wvm->hash : 0;
                  u32 i = 0;
                  for (; i < wl_n; i++)
                      if (wl_e[i].fp == fk && wl_e[i].vph == vph && wl_e[i].fill == filled && wl_e[i].n == dc.n_verts && wl_e[i].x0 == mn[0] && wl_e[i].x1 == mx[0] &&
                          wl_e[i].y0 == mn[1] && wl_e[i].y1 == mx[1] && wl_e[i].vs0 == vp.scale[0] && wl_e[i].vt0 == vp.translate[0]) break;
                  if (i == wl_n && wl_n < 32u) {
                      wl_e[i].fp = fk; wl_e[i].vph = vph; wl_e[i].tm = tex_mask; wl_e[i].fill = filled; wl_e[i].n = dc.n_verts; wl_e[i].cnt = 0;
                      wl_e[i].ui = wui; memcpy(wl_e[i].cb, wcb, sizeof wcb);
                      if (wui == 1 || filled == 2) { mn[0] = wbx[0]; mx[0] = wbx[1]; mn[1] = wbx[2]; mx[1] = wbx[3]; }
                      wl_e[i].x0 = mn[0]; wl_e[i].x1 = mx[0]; wl_e[i].y0 = mn[1]; wl_e[i].y1 = mx[1];
                      wl_e[i].vs0 = vp.scale[0]; wl_e[i].vs1 = vp.scale[1]; wl_e[i].vt0 = vp.translate[0]; wl_e[i].vt1 = vp.translate[1];
                      wl_e[i].sf = sf; wl_e[i].df = df; wl_n++;
                  }
                  if (i < wl_n) wl_e[i].cnt++;
                  extern unsigned long long ps3_ms_now(void);
                  const unsigned long long now = ps3_ms_now();
                  if (now - wl_last >= 1000ull) {
                      wl_last = now;
                      for (u32 k = 0; k < wl_n; k++)
                          fprintf(stderr, "[widelog] clock %.1f frame %u %s ui=%d clip x[%.3f,%.3f] y[%.3f,%.3f] fp=%016llx vp=%016llx (composite vp %016llx) tex=0x%X n=%u x%u pos x[%g,%g] y[%g,%g] vps=(%g %g) vpt=(%g %g) blend sf=0x%08X df=0x%08X\n",
                                  (double)now / 1000.0, g.frames, wl_e[k].fill == 1 ? "FILLc" : wl_e[k].fill == 2 ? "FILLq" : wl_e[k].fill ? "FILLe" : "pin  ",
                                  wl_e[k].ui, wl_e[k].cb[0], wl_e[k].cb[1], wl_e[k].cb[2], wl_e[k].cb[3], (unsigned long long)wl_e[k].fp,
                                  (unsigned long long)wl_e[k].vph, (unsigned long long)s_hud_comp_vp,
                                  wl_e[k].tm, wl_e[k].n, wl_e[k].cnt,
                                  wl_e[k].x0, wl_e[k].x1, wl_e[k].y0, wl_e[k].y1, wl_e[k].vs0, wl_e[k].vs1, wl_e[k].vt0, wl_e[k].vt1,
                                  wl_e[k].sf, wl_e[k].df);
                      wl_n = 0;
                  }
              } }
        }
        rsx_replay_output_hud(s_replay_capture_enabled ? &s_replay_output : NULL,
            g.be, hud ? 1 : (s_hud_n && display ? 2 : 0), g.surfaces[target].w);
    }
    /* PS3RECOMP_FX_RES: the same picture over the scaled target's pixels. */
    const float fxk = tkq > 4u ? (float)tkq * 0.25f : 1.0f;
    static rsx_replay_dynamic replay_dynamic;
    if (__builtin_expect(s_replay_capture_enabled < 0, 0)) eng_replay_capture_init();
    rsx_replay_dynamic* dynamic_output = s_replay_capture_enabled ? &replay_dynamic : NULL;
    if (dynamic_output) dynamic_output->present = 0;
    rsx_replay_dynamic_viewport(dynamic_output, g.be, 0.0f, 0.0f, W * fxk, H * fxk);

    /* The guest scissor intersected with the surface. The nv40 reset is a
     * full 4096x4096 window and a never-written register reads 0 here, which
     * the w == 0 test treats as no scissor, so only a real game scissor
     * narrows anything (rsx_live_draw.c:6180-6197). */
    {
        u32 sx = 0, sy = 0;
        u32 sw = g.surfaces[target].w, sh = g.surfaces[target].h;
        const u32 h = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
        const u32 v = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
        const u32 gx = h & 0xFFFFu, gw = h >> 16;
        const u32 gy = v & 0xFFFFu, gh = v >> 16;
        if (gw > 0 && gh > 0) {
            u32 right = sx + sw, bottom = sy + sh;
            if (gx > sx) sx = gx;
            if (gy > sy) sy = gy;
            if (gx + gw < right)  right = gx + gw;
            if (gy + gh < bottom) bottom = gy + gh;
            sw = right > sx ? right - sx : 0;
            sh = bottom > sy ? bottom - sy : 0;
        }
        if (tkq > 4u) {   /* PS3RECOMP_FX_RES: edges on the scaled grid (left/top down, right/bottom up) */
            const u32 r = eng_fxres_px(sx + sw, tkq), b = eng_fxres_px(sy + sh, tkq);
            sx = sx * tkq / 4u; sy = sy * tkq / 4u; sw = r - sx; sh = b - sy;
        }
        rsx_replay_dynamic_scissor(dynamic_output, g.be, sx, sy, sw, sh);
    }
    /* Dynamic, and deliberately outside the pipeline key. */
    rsx_replay_dynamic_stencil(dynamic_output, g.be,
                          rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC_REF) & 0xFFu);
    if (dynamic_output) {
        static rsx_replay_dynamic previous_dynamic;
        static unsigned long long dynamic_samples, dynamic_equal;
        dynamic_equal += rsx_replay_dynamic_equal(&previous_dynamic, dynamic_output);
        previous_dynamic = *dynamic_output;
        if ((++dynamic_samples & 65535u) == 0)
            fprintf(stderr, "[rsx-replay] dynamic-slice samples=%llu consecutive-equal=%llu (not complete draw reuse)\n",
                dynamic_samples, dynamic_equal);
    }
    eng_apply_depth_bias(sf.zeta_offset, &rs);
    eng_apply_depth_clip(sf.zeta_offset, &rs, vp.scale[1]);

    const u32 uploaded = indexed ? dc.n_verts : n_draw;
    if (__builtin_expect(s_replay_capture_enabled < 0, 0)) eng_replay_capture_init();
    if (__builtin_expect(s_replay_capture_enabled, 0)) {
        rsx_replay_tail_capture(&s_replay_capture, topology, dc.verts,
            uploaded, layout.stride, draw_indices, n_draw, indexed, dc.vbuf, ic_buf);
        rsx_replay_output_finish(&s_replay_output, dynamic_output, &s_replay_capture);
        if (((s_replay_capture.captured + s_replay_capture.declined) & 65535u) == 0)
            eng_replay_capture_summary();
    }
    DS_MARK(ns_bind);
    DL_MARK_DRAW0();
#ifdef __SWITCH__
    const unsigned pose_jobs=s_eg.n;
#endif
    if (__builtin_expect(s_eg.n != 0, 0) && !eng_egpu_submit(indexed, uploaded)) { eng_drop("edge-gpu", prim); return; }
    if (dc.implicit_range) {
        g.implicit_indices += dc.n_source_refs;
        if (dc.refs_lazy) g.implicit_ref_bytes += (u64)(dc.n_refs - 1u) * sizeof(*dc.refs);
        else g.implicit_fallbacks++;
        if (++g.implicit_draws == 1 || !(g.implicit_draws % 32768u))
            fprintf(stderr, "[implicit-range] draws=%llu indices=%llu refs_bytes_saved=%llu materialized=%llu\n",
                    (unsigned long long)g.implicit_draws, (unsigned long long)g.implicit_indices,
                    (unsigned long long)g.implicit_ref_bytes, (unsigned long long)g.implicit_fallbacks);
    }
    eng_shadow_start_draw();
    rsx_replay_tail_submit(g.be, topology, dc.verts, uploaded, layout.stride,
        draw_indices, n_draw, indexed, dc.vbuf, ic_buf);
    if (ic_buf && !dc.vbuf) {
        const u64 draws = ++g.animated_index_draws;
        g.animated_index_bytes += (u64)n_draw * sizeof(u32);
        if (draws == 1u || (draws & 4095u) == 0)
            fprintf(stderr, "[animated-index] reused %llu index lists (%llu index bytes)\n",
                    (unsigned long long)draws, (unsigned long long)g.animated_index_bytes);
    }
    DL_MARK_DRAW1();
    DS_MARK(ns_draw);
#undef DS_MARK
    /* Counted only when the draw ran the guest's OWN programs, which is what
     * the test hook means: a draw through the built-in pair is a draw, not
     * evidence that the decompile-translate-compile path worked. */
    if (!pipeline_is_fixed) g.guest_draws++;
#ifdef __SWITCH__
    if (__builtin_expect(s_pause.epoch!=0,0) && !pipeline_is_fixed) pause_after_draw(target);
    if (g.guest_draws==1 && !pipeline_is_fixed && hz_flow_enabled) hz_flow_render();
    if (pose_jobs && s_eg.skip && hz_link_enabled && hz_flow_watching())
        for (u32 j=0;j<pose_jobs;j++) hz_link_draw(s_eg.it[j].seq,g.guest_draws);
#endif
    if (ds_t0) {
        ds.draws++;
        ds.vbytes += (u64)uploaded * layout.stride;
        ds.ibytes += (indexed && !ic_buf) ? (u64)n_draw * 4u : 0;
        ds.cbytes += vpc_range ? g.vpc_n * 16u + sizeof xf : ENG_VP_CB_BYTES;
        if (vpc_range) ds.cb_range++;
        ds.ns_rest += eng_ds_now() - ds_t0;
    }

    if (zslot != ENG_INVALID && rs.depth_test && rs.depth_write) {
        g.zdepths[zslot].had_write = 1;
        g.zdepths[zslot].stamp = ++s_surf_clock;
        g.zdepths[zslot].kq = (u8)tkq;   /* PS3RECOMP_FX_RES: readers crop at this scale */
        /* A published depth image is only good until the next depth write:
         * a reader later in the stream resolves again. Kept across writes,
         * inFAMOUS 2's occlusion volumes (drawn after the G-buffer) sampled a
         * snapshot an earlier reader had frozen and reconstructed positions
         * from the wrong depth: flat dark boxes around props and characters. */
        g.zdepths[zslot].snapshot_valid = 0; g.zdepths[zslot].crop_z_valid = 0;
        g.zdepths[zslot].snapshot_rgba_valid = 0; g.zdepths[zslot].crop_valid = 0;
        { static int on = -1;
          if (on < 0) on = getenv("PS3RECOMP_ENG_RESOLVE_LOG") ? 1 : 0;
          if (on) g.zdepths[zslot].writer_fp = eng_current_fp_structural(); }
    }
    if (dl) dl_end();   /* (rnd1) completed: its parts are the next draw's to take */
}

/* (rnd1) PS3RECOMP_ENG_DELTA's counters: the time a draw takes on this thread. */
static void sink_end(void* user, const rsx_dispatch* r)
{
#ifdef __SWITCH__
    if (__builtin_expect(s_pause.epoch!=0,0) && !s_pause.composites && g.ready && pause_world_draw()) {
        ++s_dl_ev;
        return;
    }
#endif
    if (__builtin_expect(s_replay_capture_enabled < 0, 0)) eng_replay_capture_init();
    if (s_replay_capture_enabled) rsx_replay_output_begin(&s_replay_output);
    if (__builtin_expect(g.shadow.sample_frame && g.ready, 0) && eng_is_shadow_caster(r)) {
        g.shadow.active = 1;
        g.shadow.waits = g.shadow.draw_start = 0;
        g.be->set_wait_counter(g.be->user, &g.shadow.waits);
        g.shadow.start = ps3_ft_now();
        g.shadow.cpu_start = g.be->thread_cpu_ns ? g.be->thread_cpu_ns() : UINT64_MAX;
    }
    if (__builtin_expect(s_fd_on < 0, 0) && g.ready) fd_init();   /* (fastdraw) PS3RECOMP_ENG_FASTDRAW */
    if (__builtin_expect(s_rr_on != 0, 0)) eng_rr_begin();         /* (rsx-replay) PS3RECOMP_RSX_REPLAY=2 */
    if (__builtin_expect(s_dl_stats != 0, 0)) {
        if (__builtin_expect(s_dl_cost != 0, 0)) {   /* (fastdraw) two marks back to back: one mark's own cost */
            const u64 c0 = dl_tsc(), c1 = dl_tsc();
            s_dlc.cal += c1 - c0; s_dlc.caln++;
        }
        u64 x0[5] = { 0, 0, 0, 0, 0 };
        if (s_dl_cost) { x0[0] = s_dlx_ts[0]; x0[1] = s_dlx_ts[1]; x0[2] = s_dlx_pk[0]; x0[3] = s_dlx_pk[1]; x0[4] = s_dlx_pk[2]; }
        const u64 t0 = dl_tsc();
        s_dl_path = DLP_WHOLE; s_dl_mt = t0;
        sink_end_body(user, r);
        const u64 t1 = dl_tsc();
        if (s_dl_cost) {
            s_dlc.st[s_dl_path][DLM_N - 1u] += t1 - s_dl_mt;
            s_dlc.ts[s_dl_path][0] += s_dlx_ts[0] - x0[0]; s_dlc.ts[s_dl_path][1] += s_dlx_ts[1] - x0[1];
            s_dlc.pk[s_dl_path][0] += s_dlx_pk[0] - x0[2]; s_dlc.pk[s_dl_path][1] += s_dlx_pk[1] - x0[3];
            s_dlc.pk[s_dl_path][2] += s_dlx_pk[2] - x0[4];
        }
        s_dlc.pt[s_dl_path] += t1 - t0; s_dlc.pn[s_dl_path]++;
        g_eng_bst_t = 0;
        s_dlc.ticks += t1 - t0;
        s_dlc.timed++;
    } else sink_end_body(user, r);
    if (__builtin_expect(s_rr_on > 0, 0)) {                         /* (rsx-replay) */
        /* the delta engine's own test for "this draw's textures depend on state outside registers and memory" */
        if (s_tex_volatile || s_dbz.unit || s_fbf.cand) rsx_replay_volatile();
        rsx_replay_end();
    }
    if (__builtin_expect(g.shadow.active, 0)) eng_shadow_finish();
    if (__builtin_expect(s_fdv.armed != 0, 0)) fdv_check();   /* (fastdraw) VERIFY: the tail against the plan */
}

static void sink_clear(void* user, const rsx_dispatch* r, u32 mask)
{
    (void)user; (void)r;
    if (!g.ready) return;
    s_dl_ev++;   /* (rnd1) PS3RECOMP_ENG_DELTA: the next draw goes the whole way */
    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    const u32 n_targets = eng_current_target_set(targets);
    if (!n_targets) return;

    /* PS3RECOMP_ENG_MRTLOG=2: each distinct colour clear -- which channels
     * CLEAR_SURFACE names, the value, and the targets it lands on. */
    { static int on = -1; if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_MRTLOG"); on = e ? atoi(e) : 0; }
      if (on >= 2 && (mask & 0xF0u)) {
          static u64 seen[512]; static u32 ns;
          u64 key = ((u64)(mask & 0xF3u) << 56) ^ rsx_dsp_clear_color(&g.rsx);
          for (u32 t = 0; t < n_targets; t++) key = key * 1099511628211ull ^ g.surfaces[targets[t]].offset;
          u32 k = 0; while (k < ns && seen[k] != key) k++;
          if (k == ns && ns < 512) { seen[ns++] = key;
              fprintf(stderr, "[clr] mask=0x%02X color=0x%08X targets=%u", mask & 0xF3u,
                      rsx_dsp_clear_color(&g.rsx), n_targets);
              for (u32 t = 0; t < n_targets; t++)
                  fprintf(stderr, " %c=0x%08X/h%u", 'A' + (int)t, g.surfaces[targets[t]].offset,
                          g.surfaces[targets[t]].handle);
              fprintf(stderr, "\n"); } } }
    if (mask & (RSX_CLEAR_COLOR_R | RSX_CLEAR_COLOR_G |
                RSX_CLEAR_COLOR_B | RSX_CLEAR_COLOR_A)) {
        const u32 c = rsx_dsp_clear_color(&g.rsx);
        const float rgba[4] = {
            (float)((c >> 16) & 0xFF) / 255.0f,
            (float)((c >>  8) & 0xFF) / 255.0f,
            (float)( c        & 0xFF) / 255.0f,
            (float)((c >> 24) & 0xFF) / 255.0f,
        };
        /* Every target the set names, not only A: a deferred pass clears its
         * whole G-buffer in one CLEAR_SURFACE, and B, C and D would otherwise
         * keep whatever the last frame left in them. */
        for (u32 i = 0; i < n_targets; i++)
            g.be->clear_color(g.be->user, g.surfaces[targets[i]].handle, rgba);
    }
    if (mask & (RSX_CLEAR_DEPTH | RSX_CLEAR_STENCIL)) {
        rsx_dsp_surface sf;
        rsx_dsp_get_surface(&g.rsx, &sf);
        const u32 zslot = eng_zdepth_get(sf.zeta_location, sf.zeta_offset,
                                         sf.clip_w, sf.clip_h);
        if (zslot == ENG_INVALID) return;
        u32 flags = 0;
        if (mask & RSX_CLEAR_DEPTH)   flags |= RSX_BE_CLEAR_DEPTH;
        if (mask & RSX_CLEAR_STENCIL) flags |= RSX_BE_CLEAR_STENCIL;
        /* ZSTENCIL_CLEAR_VALUE is Z24S8: depth24 << 8 | stencil8, with the
         * nv40 reset 0xFFFFFF00 seeded by rsx_dispatch_init, so a stream that
         * never writes it still clears to 1.0 / 0. */
        const u32 zs = rsx_dsp_reg(&g.rsx, M_ZSTENCIL_CLEAR);
        g.be->clear_depth_stencil(g.be->user, g.zdepths[zslot].handle, flags,
                                  zs ? (float)(zs >> 8) / 16777215.0f : 1.0f,
                                  (u8)(zs & 0xFFu));
        g.zdepths[zslot].cleared = 1;
        if (mask & RSX_CLEAR_DEPTH) {
            shprobe_rsx_depth_clear(sf.zeta_offset);
            /* A clear invalidates the older published depth image; the next
             * texture consumer resolves the newly written pass exactly once. */
            g.zdepths[zslot].had_write = 0;
            g.zdepths[zslot].snapshot_valid = 0; g.zdepths[zslot].crop_z_valid = 0;
            g.zdepths[zslot].snapshot_rgba_valid = 0; g.zdepths[zslot].crop_valid = 0;
        }
    }
}

/* Resolve a flip's buffer id to a REGISTERED surface rather than whatever is
 * currently bound: the live target at that instant is often an offscreen
 * shadow or post-process surface, and copying it presents black despite the
 * scene's draws having executed (rsx_live_draw.c:7557-7570). */
static u32 eng_present_surface(u32 buffer_id)
{
    if (buffer_id < 8 && g.display_buffers[buffer_id].valid) {
        const eng_display_buffer* d = &g.display_buffers[buffer_id];
        u32 best = ENG_INVALID;
        for (u32 i = 0; i < g.n_surfaces; i++)
            if (g.surfaces[i].handle && g.surfaces[i].location == d->location &&
                g.surfaces[i].offset == d->offset &&
                (best == ENG_INVALID || g.surfaces[i].stamp > g.surfaces[best].stamp))
                best = i;
        if (best != ENG_INVALID) return best;
    }
    return eng_current_surface();
}

/* PS3RECOMP_ENG_CONSTLOG=<file>: one line per draw (colour target, clip,
 * count; every non-zero transform constant for the first 4 draws) for world
 * frames (>5000 draws), every 50th such frame, at most 3. Same shape as
 * RPCS3's RPCS3_DRAWLOG with RPCS3_DRAWLOG_CONSTS=4, so the camera matrices
 * can be compared. */
static char*  s_cl_buf;
static size_t s_cl_len, s_cl_cap;
static u32    s_cl_n;
static FILE* eng_constlog_file(void)
{
    static FILE* f = (FILE*)-1;
    if (f == (FILE*)-1) { const char* e = getenv("PS3RECOMP_ENG_CONSTLOG"); f = e ? fopen(e, "w") : NULL; }
    return f;
}
static void eng_constlog_draw(u32 rt, u32 cw, u32 ch, u32 n, int indexed)
{
    if (!eng_constlog_file()) return;
    if (s_cl_cap - s_cl_len < 65536) {
        size_t nc = s_cl_cap ? s_cl_cap * 2 : (1u << 20);
        char* nb = (char*)realloc(s_cl_buf, nc);
        if (!nb) return;
        s_cl_buf = nb; s_cl_cap = nc;
    }
    int k = snprintf(s_cl_buf + s_cl_len, s_cl_cap - s_cl_len, "D%u rt=%x clip=%ux%u n=%u idx=%d",
                     s_cl_n++, rt, cw, ch, n, indexed);
    s_cl_len += (size_t)k;
    for (u32 c = 0; c < RSX_DSP_NUM_CONSTANTS && s_cl_n <= 4; c++) {
        if (!(g.rsx.constants[c][0] | g.rsx.constants[c][1] | g.rsx.constants[c][2] | g.rsx.constants[c][3])) continue;
        if (s_cl_cap - s_cl_len < 128) break;
        float v[4]; memcpy(v, g.rsx.constants[c], 16);
        k = snprintf(s_cl_buf + s_cl_len, s_cl_cap - s_cl_len, " c%u=%g,%g,%g,%g", c, v[0], v[1], v[2], v[3]);
        s_cl_len += (size_t)k;
    }
    s_cl_buf[s_cl_len++] = '\n';
}
static void eng_constlog_frame_end(void)
{
    static u32 big, dumped;
    FILE* f = eng_constlog_file();
    if (!f) return;
    if (s_cl_n > 5000 && dumped < 3 && (big++ % 50) == 0) {
        fprintf(f, "---- frame %u draws=%u ----\n", g.frames, s_cl_n);
        /* Where does the camera live? Find a constant row's xyz (default c268,
         * PS3RECOMP_ENG_CONSTLOG_FIND=<n>) as the guest stored it (big-endian
         * floats) in guest memory. */
        { extern uint8_t* vm_base;
          uint8_t pat[12];
          for (int k = 0; k < 3; k++) {
              static int s_row = -1;
              if (s_row < 0) { const char* e = getenv("PS3RECOMP_ENG_CONSTLOG_FIND"); s_row = e ? atoi(e) : 268; }
              u32 w = g.rsx.constants[s_row][k];
              pat[k*4] = (uint8_t)(w >> 24); pat[k*4+1] = (uint8_t)(w >> 16);
              pat[k*4+2] = (uint8_t)(w >> 8); pat[k*4+3] = (uint8_t)w;
          }
          int hits = 0;
#if defined(__APPLE__)
          /* Only readable host regions: most of the 4 GB window is PROT_NONE. */
          if (vm_base && (pat[0] | pat[1] | pat[4] | pat[5])) {
              mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)vm_base;
              const mach_vm_address_t end = addr + 0x100000000ull;
              while (addr < end && hits < 24) {
                  mach_vm_size_t size = 0; vm_region_basic_info_data_64_t info;
                  mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj;
                  if (mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64,
                                     (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS) break;
                  if (addr >= end) break;
                  if (info.protection & VM_PROT_READ) {
                      const uint8_t* p0 = (const uint8_t*)(uintptr_t)addr;
                      mach_vm_size_t lim = (addr + size > end ? end - addr : size);
                      for (mach_vm_size_t o = 0; o + 12 <= lim && hits < 24; o += 4)
                          if (p0[o] == pat[0] && !memcmp(p0 + o, pat, 12)) {
                              fprintf(f, "  find-row xyz found at EA 0x%08X\n",
                                      (u32)((uintptr_t)(p0 + o) - (uintptr_t)vm_base));
                              hits++;
                          }
                  }
                  addr += size;
              }
          }
#endif
        }
        fwrite(s_cl_buf, 1, s_cl_len, f);
        fflush(f);
        dumped++;
    }
    s_cl_len = 0; s_cl_n = 0;
}

#include "hz_occl_eng.inc"      /* HZ_OCCL: the FIFO CALL hook and the flip tick of the main-pass occlusion cull */
/* FPSLOG: where presents come from. 0 = the FIFO's flip (sink_flip), 1 = a
 * host call (rsx_draw_engine_present / _present_buffer). */
static int s_present_src;
static u32 s_pres_n[2], s_pres_drew[2];
static u64 s_pres_ns[2];
static u64 eng_ds_now(void);

static void eng_present(u32 buffer_id)
{
    if (!g.ready) return;
    s_dl_ev++;   /* (rnd1) PS3RECOMP_ENG_DELTA */
    dl_frame_report();
    /* (rsx5) PS3RECOMP_LIMITS: this frame's uses */
    rsx_lim_use(RSX_LIM_DROPS, s_drops_frame); s_drops_frame = 0;
    rsx_lim_use(RSX_LIM_TEXCACHE, s_tex_ws); s_tex_ws = 0;
    rsx_lim_use(RSX_LIM_SURFACES, g.n_surfaces);
    rsx_lim_use(RSX_LIM_ZDEPTHS, g.n_zdepths);
    rsx_lim_use(RSX_LIM_VCACHE, s_vc_used);
    rsx_lim_use(RSX_LIM_VCACHE_MB, s_vc_bytes >> 20);
    rsx_lim_use(RSX_LIM_ICACHE, s_ic_used);
    rsx_lim_use(RSX_LIM_ICACHE_MB, s_ic_bytes >> 20);
    /* PS3_TOGGLE_FILE runs: the Lighting page's names from the toggle file,
     * once a presented frame (one load and out otherwise). Here, not in
     * sink_flip: inFAMOUS 2 presents through rsx_draw_engine_present (the
     * host flip), and its FIFO carries no flip method. */
    { const unsigned ch = ps3_lightfx_test_poll();
      if (ch & (1u << PS3_LFX_SOFT_SHADOWS)) eng_soft_shadows_set(ps3_lightfx_get(PS3_LFX_SOFT_SHADOWS));
      if (ch) fprintf(stderr, "[light] test toggles applied: soft shadows %d, ssao %d, strength %d%%, dither %d, "
                      "tone %d/%d/%d, clarity %d\n",
                      ps3_lightfx_get(PS3_LFX_SOFT_SHADOWS), ps3_lightfx_get(PS3_LFX_SSAO),
                      ps3_lightfx_get(PS3_LFX_SSAO_STRENGTH), ps3_lightfx_get(PS3_LFX_LIGHT_DITHER),
                      ps3_lightfx_get(PS3_LFX_TONE_SHADOWS), ps3_lightfx_get(PS3_LFX_TONE_MIDTONES),
                      ps3_lightfx_get(PS3_LFX_TONE_HIGHLIGHTS), ps3_lightfx_get(PS3_LFX_CLARITY)); }
    eng_mods_poll();   /* the PC menu switched texture packs or their dump (and the tests' toggle file) */
    const u32 target = eng_present_surface(buffer_id);
#ifdef __SWITCH__
    pause_presented(target);
#endif
    if (target == ENG_INVALID) return;
    if (getenv("PS3RECOMP_METAL_FRAME_DUMP") && g.frames % 120 == 0) {
        u32 current = eng_current_surface();
        fprintf(stderr, "[rsx capture] frame=%u buffer=%u selected=%u current=%u draws=%u surfaces=%u\n",
                g.frames, buffer_id, target, current, g.guest_draws, g.n_surfaces);
        for (u32 i = 0; i < g.n_surfaces; ++i)
            fprintf(stderr, "[rsx capture] surface %u loc=%u offset=%08X size=%ux%u handle=%u\n",
                    i, g.surfaces[i].location, g.surfaces[i].offset,
                    g.surfaces[i].w, g.surfaces[i].h, g.surfaces[i].handle);
    }
    g.last_present_surface = target;
    /* PS3RECOMP_ENG_PRESENT_OFFSET=<hex>: present the registered surface at
     * that offset instead (as it stands at the end of the frame), to look
     * at an intermediate render target. */
    { static int on = -1; static u32 off;
      if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_PRESENT_OFFSET");
                    on = e ? 1 : 0; if (e) off = (u32)strtoul(e, NULL, 16); }
      if (on) for (u32 i = 0; i < g.n_surfaces; ++i)
          if (g.surfaces[i].offset == off) { g.be->present(g.be->user, g.surfaces[i].handle); goto presented; } }
    /* PS3_ASPECT_HUD_AFTER: a frame of overlay alone (no composite in it or
     * the one before) is presented with black bars beside its 16:9. */
    if (g.be->set_hud && s_hud_n > 0 && g.guest_draws && s_hud_frame == g.frames)
        g.be->set_hud(g.be->user, (!s_hud_after && (!s_hud_seen || s_hud_slice - s_hud_seen > 1u)) ? 3 : 4, 0);
    { const u64 t = eng_ds_now();
      g.be->present(g.be->user, g.surfaces[target].handle);
      const int src = s_present_src;
      s_pres_n[src]++; s_pres_drew[src] += g.guest_draws != 0;
      s_pres_ns[src] += eng_ds_now() - t; }
presented:;
    /* PS3RECOMP_ENG_FPSLOG=1: per 10 s, the frame rate -- presents that drew
     * something since the previous present -- and every present bucketed by
     * how many draws preceded it. A present with no draws re-shows an image
     * the title already presented, so it is not a frame; "world" (>1000
     * draws) separates a full 3D frame from a light 2D one. */
    { static int on = -1; static u32 pf, b0, b1, bw; static time_t t0;
      if (on < 0) on = getenv("PS3RECOMP_ENG_FPSLOG") ? 1 : 0;
      if (on) { pf++;
          if (!g.guest_draws) b0++; else if (g.guest_draws > 1000) bw++; else b1++;
          time_t now = time(NULL); if (!t0) t0 = now;
          if (now - t0 >= 10) {
              const double dt = (double)(now - t0);
              fprintf(stderr, "[rsx fps] %.2f fps (%u frames in %lds: %u world, %u light);"
                      " %u presents, %u with no draws\n",
                      (b1 + bw) / dt, b1 + bw, (long)(now - t0), bw, b1, pf, b0);
              fprintf(stderr, "[rsx fps] presents by source: fifo flip %u (%u drew, %.1f ms in present),"
                      " host %u (%u drew, %.1f ms in present)\n",
                      s_pres_n[0], s_pres_drew[0], s_pres_ns[0] / 1e6,
                      s_pres_n[1], s_pres_drew[1], s_pres_ns[1] / 1e6);
              memset(s_pres_n, 0, sizeof s_pres_n); memset(s_pres_drew, 0, sizeof s_pres_drew);
              memset(s_pres_ns, 0, sizeof s_pres_ns);
              pf = b0 = b1 = bw = 0; t0 = now; } } }
    /* PS3RECOMP_ENG_MEMSNAP=<sec>[/<sec>..]:<dir>:<hexEA>:<hexLen>[,<hexEA>:<hexLen>..]:
     * DIAGNOSTIC. Raw guest bytes of every listed range, written to
     * <dir>/t<sec>_<EA>.bin at each listed time (seconds after the first
     * draw), so heap structures can be walked offline (pointers followed
     * within the dumped ranges) and compared between game states. */
    { static int sinit; static u32 ssec[8], nsec, sdone; static char sdir[400];
      static u32 sea[32], slen[32], nr; static struct timespec st0;
      if (!sinit) { sinit = 1; const char* e = getenv("PS3RECOMP_ENG_MEMSNAP");
          if (e) { char* d = (char*)e;
              while (nsec < 8) { ssec[nsec++] = (u32)strtoul(d, &d, 10); if (*d == '/') d++; else break; }
              if (*d == ':') { d++; const char* c = strchr(d, ':'); size_t n = c ? (size_t)(c - d) : 0;
                  if (n && n < sizeof sdir) { memcpy(sdir, d, n); sdir[n] = 0; d = (char*)c + 1;
                      while (*d && nr < 32) { sea[nr] = (u32)strtoul(d, &d, 16); if (*d != ':') break;
                          slen[nr] = (u32)strtoul(d + 1, &d, 16); nr++; if (*d == ',') d++; else break; } } }
              clock_gettime(CLOCK_MONOTONIC, &st0); } }
      if (nr && sdone < nsec) {
          struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
          const double el = (double)(now.tv_sec - st0.tv_sec) + (double)(now.tv_nsec - st0.tv_nsec) * 1e-9;
          if (el >= (double)ssec[sdone]) {
              extern uint8_t* vm_base;
              for (u32 i = 0; i < nr && vm_base; i++) {
                  char path[512]; snprintf(path, sizeof path, "%s/t%u_%08X.bin", sdir, ssec[sdone], sea[i]);
                  FILE* f = fopen(path, "wb"); if (f) { fwrite(vm_base + sea[i], 1, slen[i], f); fclose(f); } }
              fprintf(stderr, "[rsx memsnap] t=%us: %u range(s) -> %s\n", ssec[sdone], nr, sdir);
              sdone++;
          } } }
    /* PS3RECOMP_ENG_MEMDUMP=<hexEA>:<hexLen>:<worldframe>[:file]: at that world
     * frame, write the guest range as hex words, 16 bytes per line -- the same
     * format as the RPCS3 oracle's RPCS3_LP_DUMP, so the two diff directly.
     * "<n>s" in place of the frame dumps n seconds after the first frame
     * (world-frame counts drift with load times; capture.sh timings do not). */
    { static const char* md = (const char*)-1; static u32 dea, dlen, dat, dn, dsec; static char dpath[512];
      static struct timespec dt0;
      if (md == (const char*)-1) { md = getenv("PS3RECOMP_ENG_MEMDUMP");
          if (md) { char* d; dea = (u32)strtoul(md, &d, 16); dlen = (u32)strtoul(d + 1, &d, 16);
                    dat = (u32)strtoul(d + 1, &d, 10);
                    if (*d == 's') { dsec = dat; dat = 0; d++; }
                    snprintf(dpath, sizeof dpath, "%s", *d == ':' ? d + 1 : "/tmp/our_memdump.txt");
                    clock_gettime(CLOCK_MONOTONIC, &dt0); } }
      int due = 0;
      if (md && dsec && !dn) { struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
          if ((double)(now.tv_sec - dt0.tv_sec) + (double)(now.tv_nsec - dt0.tv_nsec) * 1e-9 >= (double)dsec) { dn = 1; due = 1; } }
      else if (md && !dsec && g.guest_draws > 1000 && ++dn == dat) due = 1;
      if (due) {
          fprintf(stderr, "[rsx memdump] 0x%08X+0x%X -> %s\n", dea, dlen, dpath);
          extern uint8_t* vm_base;
          FILE* f = fopen(dpath, "w");
          if (f && vm_base) {
              for (u32 o = 0; o < dlen; o += 16) {
                  fprintf(f, "%08x:", dea + o);
                  for (u32 k = 0; k < 16; k += 4) {
                      const uint8_t* q = vm_base + dea + o + k;
                      fprintf(f, " %02x%02x%02x%02x", q[0], q[1], q[2], q[3]);
                  }
                  fprintf(f, "\n");
              }
          }
          if (f) fclose(f);
      } }
    /* PS3RECOMP_ENG_MEMPROBE=<loc>:<hex offset>:<bytes>: on world frames, how
     * much of that guest range is nonzero (is a texture's source populated?). */
    { static const char* me = (const char*)-1; static u32 mloc, moff, mlen;
      if (me == (const char*)-1) { me = getenv("PS3RECOMP_ENG_MEMPROBE");
          if (me) { char* d; mloc = (u32)strtoul(me, &d, 10); moff = (u32)strtoul(d + 1, &d, 16); mlen = (u32)strtoul(d + 1, 0, 0); } }
      if (me && g.guest_draws > 1000) { static u32 n; if ((n++ % 20) == 0) {
          const u8* q = eng_guest_ptr(NULL, mloc, moff, mlen);
          u32 nz = 0, hsh = 2166136261u; if (q) for (u32 k = 0; k < mlen; k++) { nz += q[k] != 0; hsh = (hsh ^ q[k]) * 16777619u; }
          fprintf(stderr, "[rsx memprobe] world frame %u: loc %u off 0x%08X: %u/%u nonzero hash %08X first %02X%02X%02X%02X%s\n",
                  n - 1, mloc, moff, nz, mlen, hsh, q && mlen >= 4 ? q[0] : 0, q && mlen >= 4 ? q[1] : 0,
                  q && mlen >= 4 ? q[2] : 0, q && mlen >= 4 ? q[3] : 0, q ? "" : " (unmapped)"); } } }
    /* PS3RECOMP_ENG_PROBE=<hex offset>[,<file.ppm>]: on world frames, read
     * back the newest target at that guest address and print its mean --
     * handles are not stable across runs, addresses are. */
    { static const char* pe = (const char*)-1; static u32 paddr; static const char* ppath;
      if (pe == (const char*)-1) { pe = getenv("PS3RECOMP_ENG_PROBE");
          if (pe) { char* d; paddr = (u32)strtoul(pe, &d, 16); ppath = (*d == ',') ? d + 1 : NULL; } }
      if (pe && g.guest_draws > 1000 && g.be->readback) {
          static u32 nprobe;
          if ((nprobe++ % 20) == 0) {
              u32 best = ENG_INVALID;
              for (u32 i = 0; i < g.n_surfaces; i++)
                  if (g.surfaces[i].handle && g.surfaces[i].offset == paddr &&
                      (best == ENG_INVALID || g.surfaces[i].w * g.surfaces[i].h > g.surfaces[best].w * g.surfaces[best].h)) best = i;
              if (best != ENG_INVALID) {
                  const u32 w = g.surfaces[best].w, h = g.surfaces[best].h;
                  u8* px = (u8*)malloc((size_t)w * h * 4);
                  if (px) {
                      g.be->readback(g.be->user, g.surfaces[best].handle, 0, 0, w, h, px, w * 4);
                      unsigned long long sum = 0;
                      for (u32 k = 0; k < w * h; k++) sum += px[k * 4] + px[k * 4 + 1] + px[k * 4 + 2];
                      fprintf(stderr, "[rsx probe] world frame %u: 0x%08X %ux%u fmt %d mean rgb %.2f\n",
                              nprobe - 1, paddr, w, h, (int)g.surfaces[best].fmt, (double)sum / (3.0 * w * h));
                      if (ppath) { FILE* f = fopen(ppath, "wb");
                          if (f) { fprintf(f, "P6\n%u %u\n255\n", w, h);
                              for (u32 k = 0; k < w * h; k++) fwrite(px + k * 4, 1, 3, f); fclose(f); } }
                      free(px);
                  }
              }
          } } }
    eng_constlog_frame_end();
    /* PS3RECOMP_ENG_WORLD_MARK=<path>: create the file on the first world
     * frame (a frame with more than 2500 guest draws), for PAD_SCRIPT_WAIT. */
    { static const char* mark = (const char*)-1; static int done; static long after; static unsigned long long t0;
      if (mark == (const char*)-1) { mark = getenv("PS3RECOMP_ENG_WORLD_MARK");
          /* PS3RECOMP_ENG_WORLD_MARK_AFTER=<sec>: not before that many seconds
           * after the first present -- the in-engine cutscene that opens the
           * save is a world frame too; the pad script's X presses end it. */
          const char* a = getenv("PS3RECOMP_ENG_WORLD_MARK_AFTER"); after = a ? atol(a) : 0; }
      if (mark && !done) {
          extern unsigned long long ps3_ms_now(void);
          if (!t0) t0 = ps3_ms_now();
          if (g.guest_draws > 2500 && ps3_ms_now() - t0 >= (unsigned long long)after * 1000ull) {
              done = 1; FILE* f = fopen(mark, "w"); if (f) fclose(f);
              fprintf(stderr, "[rsx engine] world mark: frame %u, %u draws -> %s\n", g.frames, g.guest_draws, mark); } } }
    eng_occl_flip();
    g.frames++;
    if (g.direct_reuse && !(g.frames % 60u)) {
        const rsx_direct_cache *cache = g.direct_reuse;
        fprintf(stderr, "[direct-reuse] frame=%u probes=%llu hits=%llu indices=%llu copied=%llu\n",
                g.frames, (unsigned long long)cache->probes, (unsigned long long)cache->hits,
                (unsigned long long)cache->indices, (unsigned long long)cache->copied);
    }
    if (__atomic_load_n(&s_fx_dof_mode, __ATOMIC_RELAXED) == 2) eng_fx_dof_frame();   /* (dofov) =play */
    eng_hash_track_frame();
    rsx_he_frame(g.frames);                    /* (rhash) frame boundary = sync epoch, 10 s stats */
    s_icon_gen = rsx_button_icons_frame();
    eng_shadow_frame_end();
    shprobe_rsx_frame_end();
    eng_ds_frame_end(g.guest_draws);
    g.last_guest_draws = g.guest_draws;
    g.guest_draws = 0;
}

static void sink_flip(void* user, const rsx_dispatch* r, u32 arg)
{
    (void)user; (void)r;
    g.last_flip_buffer = arg & 7u;
    eng_present(g.last_flip_buffer);
}

/* ---- public API ---------------------------------------------------------- */

void rsx_draw_engine_set_backend(const rsx_draw_backend* backend)
{
    g.be = backend;
}

void rsx_draw_engine_set_default(int on)
{
    g.default_on = on;
}

int rsx_draw_engine_enabled(void)
{
    static int cached = -1;
    static int env_seen = 0;
    static int env_on = 0;
    if (!env_seen) {
        const char* e = getenv("PS3RECOMP_RSX_ENGINE");
        env_seen = 1;
        if (e && *e) env_on = (strcmp(e, "dispatch") == 0) ? 1 : -1;
    }
    /* The environment is authoritative in both directions; without it the
     * backend's own default decides. Cached after the first backend has
     * registered, so the FIFO walker pays one compare. */
    const int on = env_on > 0 ? 1 : (env_on < 0 ? 0 : g.default_on);
    if (!g.be) return 0;
    if (cached < 0) cached = on;
    return cached;
}

int rsx_draw_engine_init(u32 width, u32 height)
{
    if (!g.be) return -1;
    const char* shadow_timing = getenv("PS3RECOMP_SHADOW_TIMING");
    g.shadow.enabled = g.be->set_wait_counter && shadow_timing && !strcmp(shadow_timing, "1");
    g.shadow.sample_frame = g.shadow.enabled;
    { const char* e = getenv("PS3RECOMP_ENG_TEX_TIMING");
      g.texture_timing_enabled = !(e && !strcmp(e, "0")); }
    { const char* e = getenv("PS3RECOMP_ENG_DIRECT_TRI_INDICES");
      g.direct_triangle_indices_enabled = !(e && !strcmp(e, "0")); }
    { const char* e = getenv("PS3RECOMP_ENG_INDEX_BOUNDS");
      g.index_bounds_enabled = !(e && !strcmp(e, "0")); }
    { const char* e = getenv("PS3RECOMP_ENG_DIRECT_REMAP");
      g.direct_remap_enabled = e && !strcmp(e, "1"); }
    { const char* e = getenv("PS3RECOMP_ENG_IMPLICIT_RANGE");
      g.implicit_range_enabled = e && !strcmp(e, "1");
      if (g.implicit_range_enabled) fprintf(stderr, "[implicit-range] enabled\n"); }
    { const char* e = getenv("PS3RECOMP_ENG_HASH_PAIR");
      g.hash_pair_enabled = e && !strcmp(e, "1");
      if (g.hash_pair_enabled) fprintf(stderr, "[rsx] paired XXH3 validation active\n"); }
    { const char* e = getenv("PS3RECOMP_ENG_ANIM_INDEX_REUSE");
      g.animated_index_reuse = g.be->draw_vertices_ib && e && !strcmp(e, "1"); }
    g.width  = width  ? width  : 1280;
    g.height = height ? height : 720;
    g.vp_cb = (u8*)calloc(1, ENG_VP_CB_BYTES);
    if (!g.vp_cb) return -1;
    if (g.be->init && g.be->init(g.be->user, g.width, g.height) != 0) {
        free(g.vp_cb); g.vp_cb = NULL;
        return -1;
    }
    rsx_dispatch_sink sink;
    memset(&sink, 0, sizeof sink);
    sink.clear            = sink_clear;
    sink.begin            = sink_begin;
    sink.end              = sink_end;
    sink.draw_arrays      = sink_draw_arrays;
    sink.draw_index_array = sink_draw_index;
    sink.inline_array     = sink_inline_array;
    sink.flip             = sink_flip;
    rsx_dispatch_init(&g.rsx, &sink);
    /* (rsx5) PS3RECOMP_DSP_SEEN=1: count rsx_dispatch.seen[] again (nothing on
     * this path reads it; see rsx_dispatch.h no_seen). */
    { const char* e = getenv("PS3RECOMP_DSP_SEEN"); g.rsx.no_seen = !(e && *e == '1'); }
    dl_init();   /* (rnd1) PS3RECOMP_ENG_DELTA: the dirty bitmap of this instance, the group map */
    s_vpgen_memo = NULL;   /* PS3RECOMP_ENG_VP_GEN: vp_gen starts over */
    /* The game's post effects the PC menu turns off (ENG_DOF_BLEND_FP). */
    ps3_setting_register("PS3RECOMP_DOF", eng_fx_dof_apply);
    ps3_setting_register("PS3RECOMP_EDGE_BLUR", eng_fx_edge_apply);
    ps3_setting_register("PS3RECOMP_SOFT_SHADOWS", eng_soft_shadows_apply);   /* Lighting page */
    /* The PC menu's Effects page: effects resolution and texture packs. */
    eng_fxres_init();
    ps3_setting_register("PS3RECOMP_FX_RES", eng_fxres_apply);
    eng_glow_init();                                                  /* (fx12) */
    ps3_setting_register("PS3RECOMP_FX_GLOW", eng_glow_apply);
    eng_texpack_register();
    eng_fbf_init();                                                   /* (lowend) PS3RECOMP_ENG_FBFETCH: a setting too */
    s_tex_bytes = 0;                                                  /* (lowend) g starts empty */
    eng_texcache_mb_apply(getenv("PS3RECOMP_ENG_TEXCACHE_MB"));
    ps3_setting_register("PS3RECOMP_ENG_TEXCACHE_MB", eng_texcache_mb_apply);
    /* PS3RECOMP_LIMITS: the engine's capacities, and the one line at exit */
    rsx_lim_cap(RSX_LIM_TEXCACHE, eng_tex_cap());
    rsx_lim_cap(RSX_LIM_SURFACES, ENG_MAX_SURFACES);
    rsx_lim_cap(RSX_LIM_ZDEPTHS, ENG_MAX_ZDEPTHS);
    rsx_lim_cap(RSX_LIM_PIPELINES, ENG_MAX_PIPELINES);
    rsx_lim_cap(RSX_LIM_VCACHE, ENG_VC_SIZE / 4u * 3u);
    rsx_lim_cap(RSX_LIM_VCACHE_MB, ENG_VC_BUDGET >> 20);
    rsx_lim_cap(RSX_LIM_ICACHE, ENG_IC_SIZE / 4u * 3u);
    rsx_lim_cap(RSX_LIM_ICACHE_MB, ENG_IC_BUDGET >> 20);
    rsx_lim_cap(RSX_LIM_DRAW_BATCHES, ENG_MAX_BATCHES);
    rsx_lim_cap(RSX_LIM_INLINE, RSX_DSP_INLINE_MAX_BYTES);
    rsx_lim_cap(RSX_LIM_IMM, RSX_DSP_IMM_MAX);
    rsx_lim_cap(RSX_LIM_GPU_LIGHTS, RSX_GPU_LIGHT_MAX);
    { static int reg; if (!reg) { reg = 1; atexit(rsx_lim_atexit); } }
    g_rsx_dsp_limit_hook = eng_dsp_limit;
    g.ready = 1;
    if (g.direct_triangle_indices_enabled && g.direct_remap_enabled && g.implicit_range_enabled && !g.direct_reuse) {
        const char *request = getenv("PS3_EDGE_DIRECT_REUSE");
        if (request && !strcmp(request, "1")) {
            g.direct_reuse = (rsx_direct_cache*)calloc(1, sizeof *g.direct_reuse);
            if (!g.direct_reuse) fprintf(stderr, "[direct-reuse] allocation declined, using normal decoder\n");
        }
    }
    fprintf(stderr, "[rsx engine] register-file draw engine up (%ux%u)\n",
            g.width, g.height);
    return 0;
}

void rsx_draw_engine_shutdown(void)
{
    if (!g.be) return;
    dl_frame_report_ex(1);   /* (rnd1) PS3RECOMP_ENG_DELTA: the last counters */
    /* Only draws that admitted animated index buffers need this cache cleanup.
     * The backend retires those releases after the submitted draws. */
    if (g.animated_index_cache_used) {
        eng_ic_clear();
        eng_vc_clear();
    }
    if (g.ready && g.be->submit_and_wait)
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_SHUTDOWN);
    for (u32 i = 0; i < g.n_textures; i++)
        if (g.textures[i].handle) g.be->texture_release(g.be->user, g.textures[i].handle);
    for (u32 i = 0; i < g.n_pipelines; i++)
        if (g.pipelines[i].handle) g.be->pipeline_release(g.be->user, g.pipelines[i].handle);
    for (u32 i = 0; i < g.n_surfaces; i++)
        if (g.surfaces[i].handle) g.be->color_target_release(g.be->user, g.surfaces[i].handle);
    for (u32 i = 0; i < g.n_zdepths; i++)
        if (g.zdepths[i].handle) g.be->depth_target_release(g.be->user, g.zdepths[i].handle);
    if (g.ready && g.be->shutdown) g.be->shutdown(g.be->user);

    rsx_draw_engine_set_guest_memory(NULL, NULL);
    free(dc.refs); free(dc.cuts); free(dc.verts);
    free(g.direct_reuse);
    rsx_vertex_remap_destroy(&dc.ref_remap);
    memset(&dc, 0, sizeof dc);
    free(g.tex_staging); free(g.vp_cb); free(g.fp_cb); free(g.indices);
    const rsx_draw_backend* be = g.be;
    memset(&g, 0, sizeof g);
    g.be = be;
    s_tex_bytes = 0;   /* (lowend) */
    eng_tidx_rebuild();
}

void rsx_draw_engine_method(u32 method, u32 arg)
{
    if (!g.ready) return;
    /* The subchannel is a binding slot, not an engine selector, and a title
     * whose SPU-built command lists bind NV4097 elsewhere would otherwise
     * store its state in the wrong register bank.  Standard NV4097 methods
     * (< 0x2000) strip the subchannel with & 0x1FFC.  Driver methods
     * (0xE9xx, 0xEBxx) encode the subchannel bits as part of the address;
     * preserve them with the wider mask. */
    u32 m = (method >= 0xE000u) ? (method & 0xFFFCu) : (method & 0x1FFCu);
    rsx_dispatch_method(&g.rsx, m, arg);
}

/* rsx_draw_engine_method for a whole header (cellGcmSys's walker: only for
 * methods whose mask leaves them unchanged over the burst, < 0x2000). */
void rsx_draw_engine_burst(u32 method, int incr, const u32* be_words, u32 count)
{
    if (!g.ready) return;
    rsx_dispatch_burst(&g.rsx, method & 0x1FFCu, incr, be_words, count);
}

/* (rsx-par) rsx_split.c: the engine's dispatcher instance (its sinks are the
 * engine's), and whether the engine takes methods at all. */
rsx_dispatch* rsx_draw_engine_dsp(void) { return &g.rsx; }
int rsx_draw_engine_ready(void) { return g.ready; }

void rsx_draw_engine_set_display_buffer(u32 buffer_id, u32 location, u32 offset,
                                        u32 pitch, u32 width, u32 height)
{
    if (buffer_id >= 8) return;
    eng_display_buffer* d = &g.display_buffers[buffer_id];
    d->location = location;
    d->offset = offset;
    d->pitch = pitch;
    d->width = width;
    d->height = height;
    d->valid = width && height;
}

/* ---- GPU -> guest memory ------------------------------------------------- */

/* Host R,G,B,A rows into the guest's A8R8G8B8 (bytes A,R,G,B, the big-endian
 * 0xAARRGGBB word). The depth decode uses the same shuffle: its RGBA8 is
 * a = D[23:16], r = D[15:8], g = D[7:0], b = stencil, which lands as the
 * big-endian Z24S8 word D << 8 | S. */
static void eng_rgba_to_guest_argb(u8* dst, u32 dst_pitch, const u8* src,
                                   u32 w, u32 h)
{
    for (u32 y = 0; y < h; y++) {
        const u8* sp = src + (size_t)y * w * 4u;
        u8* dp = dst + (size_t)y * dst_pitch;
        for (u32 x = 0; x < w; x++, sp += 4, dp += 4) {
            dp[0] = sp[3]; dp[1] = sp[0]; dp[2] = sp[1]; dp[3] = sp[2];
        }
    }
}

int rsx_draw_engine_write_back(int local, u32 offset, u32 pitch)
{
    return rsx_draw_engine_write_back_to(local, offset, pitch, -1, 0);
}

int rsx_draw_engine_write_back_to(int local, u32 offset, u32 pitch, int dst_local, u32 dst_offset)
{
    s_gl_wb_skipped = 0;
    s_dl_ev++;   /* (rnd1) PS3RECOMP_ENG_DELTA: targets put back, light copies taken */
    if (!g.ready || !g.be->readback || !g.be->submit_and_wait) return 0;
    if (eng_gpu_light_blit(local ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN, offset, pitch,
                           dst_local, dst_offset)) { s_gl_wb_skipped = 1; return 0; }
    /* PS3RECOMP_ENG_WRITEBACK=0 turns the write-back off, 1 writes colour
     * targets only, 2 depth only (bisecting); unset or 3 is both. */
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_WRITEBACK"); on = e ? atoi(e) : 3; }
    if (!on) return 0;
    const u32 location = local ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
    int wrote = 0;
    static int log_on = -1, logged;
    if (log_on < 0) log_on = getenv("PS3RECOMP_ENG_TEXLOG") ? 1 : 0;

    /* The newest colour target that starts at the offset, or within whose
     * first row it lies: a blit may start inside a row (inFAMOUS 2 copies its
     * 1280-wide G-buffer as 1024 + 256 columns) but never deeper, and a looser
     * match let the phantom 1280x720 target at offset 0 (the zeroed surface
     * registers at boot) claim the depth buffer at 0x10000 and overwrite VRAM
     * 0..0x384000. Only 8-bit targets are stored the way the guest expects. */
    u32 best = ENG_INVALID;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        const eng_surface* sf = &g.surfaces[i];
        if (!sf->handle || sf->location != location || sf->fmt != RSX_BE_FMT_R8G8B8A8) continue;
        const u32 row = pitch ? pitch : sf->w * 4u;
        if (offset < sf->offset || offset >= sf->offset + row) continue;
        if (best == ENG_INVALID || sf->stamp > g.surfaces[best].stamp) best = i;
    }
    if ((on & 1) && best != ENG_INVALID && g.surfaces[best].kq > 4u) {
        /* PS3RECOMP_FX_RES: the guest wants this target's pixels; it goes back
         * to its own size (this read gets what memory holds). */
        eng_fxres_block(&g.surfaces[best]);
        g.surfaces[best].wb_stamp = g.surfaces[best].stamp;
    }
    if ((on & 1) && best != ENG_INVALID && g.surfaces[best].wb_stamp != g.surfaces[best].stamp) {
        eng_surface* sf = &g.surfaces[best];
        const u32 row = pitch ? pitch : sf->w * 4u;
        u8* dst = (u8*)eng_guest_ptr(NULL, location, sf->offset, row * sf->h);
        if (dst && eng_staging_reserve(sf->w * sf->h * 4u)) {
            g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
            g.be->readback(g.be->user, sf->handle, 0, 0, sf->w, sf->h, g.tex_staging, sf->w * 4u);
            eng_rgba_to_guest_argb(dst, row, g.tex_staging, sf->w, sf->h);
            rsx_wt_note_write((u32)(dst - vm_base), row * sf->h);   /* (rhash) PS3RECOMP_WTRACK stamps */
            sf->wb_stamp = sf->stamp;
            wrote = 1;
            if (log_on && logged < 40) { logged++;
                fprintf(stderr, "[rsx engine] write-back colour %u:0x%08X %ux%u pitch %u -> guest\n",
                        location, sf->offset, sf->w, sf->h, row); }
        }
    }

    /* The depth buffer at the offset, stored as the RSX stores Z24S8. */
    for (u32 i = 0; (on & 2) && i < g.n_zdepths; i++) {
        eng_zdepth* z = &g.zdepths[i];
        if (!z->handle || !z->had_write || z->location != location) continue;
        const u32 row = pitch ? pitch : z->w * 4u;
        if (offset < z->offset || offset >= z->offset + row) continue;
        if (z->wb_stamp == z->stamp) break;
        if (z->kq > 4u) {   /* PS3RECOMP_FX_RES: written at a scale the guest's layout does not have */
            static int said; if (!said++)
                fprintf(stderr, "[fxres] depth %u:0x%08X written at effects scale is read back by the guest: skipped\n",
                        location, z->offset);
            z->wb_stamp = z->stamp;
            break;
        }
        z->snapshot_rgba_valid = 0; z->crop_valid = 0;   /* the decode must follow the latest depth write */
        const u32 snap = eng_zdepth_snapshot_rgba8(i);   /* queues the decode */
        u8* dst = (u8*)eng_guest_ptr(NULL, location, z->offset, row * z->h);
        if (!snap || !dst || !eng_staging_reserve(z->w * z->h * 4u)) break;
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
        g.be->readback(g.be->user, snap, 0, 0, z->w, z->h, g.tex_staging, z->w * 4u);
        eng_rgba_to_guest_argb(dst, row, g.tex_staging, z->w, z->h);
        rsx_wt_note_write((u32)(dst - vm_base), row * z->h);   /* (rhash) */
        /* This decode served the write-back only: a texture consumer later in
         * the frame must resolve at its own point in the stream, after the
         * depth written in between, as it did before. */
        z->snapshot_rgba_valid = 0; z->crop_valid = 0;
        z->wb_stamp = z->stamp;
        wrote = 1;
        if (log_on && logged < 40) { logged++;
            fprintf(stderr, "[rsx engine] write-back depth %u:0x%08X %ux%u pitch %u -> guest\n",
                    location, z->offset, z->w, z->h, row); }
        break;
    }
    return wrote;
}

void rsx_draw_engine_flush(void)
{
    if (g.ready && g.be->submit_and_wait)
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
}

void rsx_draw_engine_present(void)
{
    /* A host that drives the flip itself gets whichever buffer the guest's
     * own last flip named, and display buffer 0 before there has been one:
     * a runner that both consumes 0xE944 and calls here would otherwise
     * re-present a double-buffered title's OTHER scanout. Presenting twice is
     * harmless either way -- the engine never clears the surface, so a second
     * present just blits the same image again. */
    s_present_src = 1;
    eng_present(g.last_flip_buffer);
    s_present_src = 0;
    g_rsx_hattr.tex_cached = g.n_textures;
}

void rsx_draw_engine_present_buffer(u32 buffer_id)
{
    g.last_flip_buffer = buffer_id & 7u;
    s_present_src = 1;
    eng_present(g.last_flip_buffer);
    s_present_src = 0;
}

u32 rsx_draw_engine_guest_draws(void)
{
    return g.last_guest_draws;
}

u32 rsx_draw_engine_readback_center(void)
{
    if (!g.ready || !g.be->readback) return 0;
    const u32 slot = g.last_present_surface;
    if (slot >= g.n_surfaces) return 0;
    const eng_surface* s = &g.surfaces[slot];
    if (!s->handle || s->fmt != RSX_BE_FMT_R8G8B8A8 || !s->w || !s->h) return 0;
    u8 px[4] = { 0, 0, 0, 0 };
    g.be->readback(g.be->user, s->handle, s->w / 2u, s->h / 2u, 1, 1, px, 4);
    /* Decoded rows are R,G,B,A; the guest's own clear colour is A8R8G8B8, and
     * a host comparing the two wants them in the same order. */
    return ((u32)px[3] << 24) | ((u32)px[0] << 16) |
           ((u32)px[1] << 8)  |  (u32)px[2];
}
