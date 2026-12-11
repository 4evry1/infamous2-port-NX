/* hz_occl.h: main-pass occlusion cull, the contract between its four parts (fps3 round 7, design v2).
 *
 * FROZEN for jobs J1..J5 (FR/round7/occl/DESIGN.md). Do not edit it in a job tree: a needed change is a
 * stop condition, reported to the coordinator. Installed as engine/include/ps3emu/hz_occl.h by J1, byte
 * for byte.
 *
 * Plain C11, also valid C++17. No Vulkan header, no SPU header, no engine header: the host tests build
 * the core (engine/libs/video/hz_occl.c) with this file alone.
 *
 * Parts and who calls what:
 *   core      hz_occl.c (J1)                 implements every function below; calls nobody
 *   job 204   natives/spu/job204_native.c, one line in wws_runner.c (J4)
 *             hz_occl_thread_may_build, hz_occl_note_list, hz_occl_job_begin, hz_occl_box_hidden
 *   engine    rsx_draw_engine.c helpers, one line in cellGcmSys.c (J3)
 *             hz_occl_fifo_call, hz_occl_flip, hz_occl_force_off
 *   backend   vk_hiz.inc, hooks in rsx_vulkan_backend.c (J2)
 *             hz_occl_snapshot_begin, hz_occl_snapshot_deliver, hz_occl_snapshot_abort, hz_occl_force_off
 *   probe     vk_occl_probe.h/.inc (J5): only the marker constants at the end of this file
 *
 * Conventions every part must follow (design review item 10):
 *
 * 1. MATRIX. A view-projection matrix is 16 words exactly as they lie in the job input at IN+0x80..0xBF
 *    (big-endian IEEE-754 single precision), row-major: row r is the four words at IN+0x80+16*r.
 *    Points are ROW vectors: clip = (x, y, z, 1) * VP, that is
 *        clip[c] = x*VP[0][c] + y*VP[1][c] + z*VP[2][c] + VP[3][c]
 *    (job204_native.c mvp_body 561-569 and om_body 531-534 in FR/integ193). Callers pass the 16 words
 *    unconverted (vp_be); the core byte-swaps. Nobody transposes.
 *
 * 2. SPU FLOATS. The SPU has no infinity and no NaN: a word with (bits & 0x7FFFFFFF) >= 0x7F800000 is a
 *    large finite number there and inf/NaN on ARM. The core treats any such word in a matrix or a box as
 *    "draw": hz_occl_job_begin returns no grid, hz_occl_box_hidden returns 0. Boxes therefore cross this
 *    interface as BIT PATTERNS (host-endian uint32_t), never as float, so no caller converts first.
 *
 * 3. BOX AND PADDING. The caller passes the UNPADDED world-space axis-aligned box of the mesh (the
 *    record's local box at rec+0x10 / rec+0x1C through the object matrix, as ov_body 695-704 computes
 *    it). The CORE pads (HZ_OCCL_PAD of the extent plus a fixed 0.25 world units per side). Before it
 *    calls, the CALLER checks the raw local box: max >= min on all three axes and max > min on at least
 *    two; otherwise it does not call (the item is drawn). The core checks the world box the same way.
 *
 * 4. ZETA NAMESPACE. One id for a depth target everywhere: the engine's depth-target handle, the u32 the
 *    draw engine stores in eng_zdepth.handle and passes as `depth` to rsx_backend.depth_snapshot
 *    (rsx_draw_engine.c 372, 1726, 6857; rsx_vulkan_backend.c 6528). 0 = none / not known. The engine
 *    side resolves the bound target (SET_SURFACE_ZETA_OFFSET 0x0214 and its location) to that handle at
 *    the FIFO CALL; the backend side passes the handle it was given.
 *
 * 5. VIEWPORT AND DEPTH RANGE are those in force at the FIFO CALL of the list (not at the snapshot):
 *        window_x = ndc_x * scale[0] + offset[0]      ndc = clip.xyz / clip.w
 *        window_y = ndc_y * scale[1] + offset[1]
 *        depth    = ndc_z * scale[2] + offset[2]
 *    scale = NV4097_SET_VIEWPORT_SCALE (0x0A30..0x0A38), offset = NV4097_SET_VIEWPORT_OFFSET
 *    (0x0A20..0x0A28), passed as bit patterns. scale[2] must be > 0 (far = larger depth).
 *
 * 6. GRID CELLS. Cell (cx, cy) of a reduced snapshot covers guest window pixels x in [8*cx, 8*cx+8),
 *    y in [8*cy, 8*cy+8) of the depth target, in the window coordinates of rule 5; cells are stored row
 *    by row, cy = 0 first. A cell holds the FARTHEST (largest) depth of every image pixel it overlaps
 *    (render-scale and wide-screen scaling make that more or fewer than 64). The backend glue owns the
 *    mapping from image rows to window rows.
 *
 * 7. EMPTY TEXELS. A cell whose depth is NaN, is >= offset[2] + scale[2] (the far plane or a cleared
 *    pixel) or is < offset[2] - scale[2] is EMPTY: it is never unprojected and never occludes.
 *
 * 8. DEFAULT OFF. With HZ_OCCL unset or 0 every function returns at once, allocates nothing and writes
 *    nothing; hz_occl_job_begin returns {NULL, 0}.
 */
#ifndef PS3EMU_HZ_OCCL_H
#define PS3EMU_HZ_OCCL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HZ_OCCL_CONTRACT_VERSION 2

/* ---- settings (each read once; first use prints one stderr line) ---------------------------------- */

enum { HZ_OCCL_OFF = 0, HZ_OCCL_CULL = 1, HZ_OCCL_MEASURE = 2 };

/* HZ_OCCL: 0/unset off, 1 cull, 2 measure (nothing is culled). Any thread. After hz_occl_force_off it
 * returns HZ_OCCL_OFF for the rest of the run. */
int hz_occl_mode(void);

/* HZ_OCCL_MARK (0/1, default 0; honoured only in mode 2): job 204 writes a marker before every tested
 * item so the occlusion probe can tell which draws the cull would hide. */
int hz_occl_mark(void);

/* A part that cannot work (compute pipeline failed, PS3RECOMP_VK_THREADED=1, PS3RECOMP_RSX_SPLIT=1,
 * PS3_JOB204_CAPTURE=1, a compare mode) turns the whole feature off. Prints one line with `reason` the
 * first time. Any thread, idempotent. */
void hz_occl_force_off(const char* reason);

/* ---- grid geometry -------------------------------------------------------------------------------- */

enum {
    HZ_OCCL_CELL_PX      = 8,     /* guest pixels per cell edge */
    HZ_OCCL_GRID_W_MAX   = 160,   /* a 1280 x 720 target; a larger target is not reduced */
    HZ_OCCL_GRID_H_MAX   = 90,
    HZ_OCCL_CELLS_MAX    = 160 * 90
};

/* ---- material classes (design review item 9) ------------------------------------------------------ */

/* Bits of `cls`: reasons a mesh may leave its record box or the box may be unproven. A job with cls == 0
 * may be culled in mode 1. A job with any bit set is tested and counted per bit, and is culled only if
 * every one of its bits is in HZ_OCCL_CLASSES (default 0), which the coordinator sets after the probe
 * ground truth cleared that class. */
enum {
    HZ_OCCL_CLS_NOBOX  = 1u << 0,  /* IN1[9] == 0: the lifted job never uses this record box itself */
    HZ_OCCL_CLS_SLOT10 = 1u << 1,  /* uploads the camera point in object space (slot 10) */
    HZ_OCCL_CLS_SLOT11 = 1u << 2,  /* uploads the camera directions in object space (slot 11) */
    HZ_OCCL_CLS_SLOT13 = 1u << 3,  /* sprite-sheet upload (slot 13) */
    HZ_OCCL_CLS_OP12   = 1u << 4,  /* per-object time phase (op 12) */
    HZ_OCCL_CLS_COUNT  = 5
};

/* ---- job side (any thread; several threads at once) ----------------------------------------------- */

/* What job 204 knows about the view its list is built for. view0 (IN+0x2C) names the camera and is the same in every
 * frame: it is the only view word that identifies a camera across frames. view1 (IN+0x30) is a per-frame view serial,
 * not a view id: every view takes the next number each frame (+5 per frame per camera in the shipped game), so it
 * identifies the view of one RSX frame only. */
typedef struct hz_occl_view {
    uint32_t view0, view1;    /* the words at IN+0x2C (camera name) and IN+0x30 (per-frame view serial), host-endian values */
    uint32_t bucket;          /* low byte of IN1+0 */
    uint32_t cls;             /* HZ_OCCL_CLS_* of this job's material */
    uint32_t relative;        /* IN1[0x178] != 0: object matrices have IN+0xC0 subtracted (om_body 533) */
    uint32_t vp_be[16];       /* the words at IN+0x80..0xBF as stored (rule 1) */
    uint32_t origin_be[3];    /* the words at IN+0xC0..0xCB as stored when relative, else 0 */
} hz_occl_view;

/* The calling thread is an SPU pool thread: it may build grids. Threads that never call this (MAIN when
 * it runs a job as a helper, any PPU thread) only look grids up. Call once per thread; cheap, any mode. */
void hz_occl_thread_may_build(void);

/* Once per published list. block0_ea = guest address of the list's first 4,096-byte block; first16 =
 * its first 16 bytes exactly as written to guest memory. Safe from several threads at once: an entry is
 * taken with a compare-and-swap; a thread that finds the entry busy drops its note (the list is then
 * drawn in full and teaches nothing). */
void hz_occl_note_list(uint32_t block0_ea, const uint8_t first16[16], const hz_occl_view* view);

typedef struct hz_occl_grid hz_occl_grid;   /* immutable once handed out */

enum {
    HZ_OCCL_T_CULL   = 1u << 0,   /* hz_occl_box_hidden may return 1 */
    HZ_OCCL_T_RECORD = 1u << 1    /* count the verdicts and give boxes to the monitor */
};

typedef struct hz_occl_ticket {
    const hz_occl_grid* grid;     /* NULL: test nothing in this job */
    uint32_t flags;               /* HZ_OCCL_T_* */
} hz_occl_ticket;

/* Once per job, before its first item. Never blocks: the lookup is lock-free, and a grid is built only
 * by a thread that called hz_occl_thread_may_build and only if it wins a try-lock; everybody else gets
 * an older grid of the same (view, matrix) that is still within HZ_OCCL_MAXAGE, or {NULL, 0}.
 * Returns {NULL, 0} when: mode off, breaker open, the (view0, bucket) pair is not permitted
 * (view1 is a per-frame serial and is not part of the permission key), the newest snapshot is not of this
 * view0 or is older than HZ_OCCL_MAXAGE RSX frames,
 * coverage after reprojection is under 25 %, a matrix word is not finite (rule 2), or the pool is full.
 *
 * Relative views (IN1[0x178] != 0) are tested since J1b: the origin is part of the projection identity.
 *
 * DIRECT MODE (design review item 2): a job that is run twice must call this ONCE and reuse the ticket
 * for the second run (job204_prepare_direct keeps it in the product). The ticket stays valid for at
 * least 8 RSX frames after it was handed out. With the same ticket and the same box,
 * hz_occl_box_hidden returns the same value on every call. */
hz_occl_ticket hz_occl_job_begin(const hz_occl_view* view);

/* One item. mn_bits / mx_bits: the unpadded world box as bit patterns (rules 2 and 3), in the space of
 * the job's own matrices. Returns 1 only when flags has HZ_OCCL_T_CULL and the padded box is wholly
 * outside the view frustum's side planes (HZ_OCCL_FRUSTUM, default 1) or wholly behind the eroded depth
 * of the grid; 0 = draw.
 * With HZ_OCCL_T_RECORD it also counts the verdict under `cls` and hands hidden / would-hide boxes to the
 * monitor; without it the call has no side effect at all (the second run of a direct-mode job passes
 * flags & ~HZ_OCCL_T_RECORD). grid == NULL returns 0.
 * `verdict` (may be NULL) receives the verdict before the T_CULL and class rules, which is what the
 * marker reports in mode 2: HZ_OCCL_V_DRAW, HZ_OCCL_V_OCCLUDED or HZ_OCCL_V_OUTSIDE. */
enum { HZ_OCCL_V_DRAW = 0, HZ_OCCL_V_OCCLUDED = 1, HZ_OCCL_V_OUTSIDE = 2 };
int hz_occl_box_hidden(const hz_occl_grid* grid, uint32_t flags, uint32_t cls,
                       const uint32_t mn_bits[3], const uint32_t mx_bits[3], int* verdict);

/* ---- RSX thread: FIFO side ------------------------------------------------------------------------ */

/* Raw state at the moment the FIFO walker decodes a CALL (design review items 4 and 5). Register values
 * are passed as read; the CORE decides what is acceptable, so the rule is tested on the host:
 * a list is "clean" when depth_test & 1, depth_func is LESS (0x0201) or LEQUAL (0x0203), zeta != 0,
 * scale[2] > 0, and stencil cannot be written by a fragment that fails: stencil_test & 1 == 0, or
 * s_fail and s_zfail are KEEP (0x1E00) and (two_sided & 1 == 0 or bs_fail and bs_zfail are KEEP). */
typedef struct hz_occl_call_state {
    uint32_t zeta;                 /* rule 4 */
    uint32_t zeta_w, zeta_h;       /* guest size of that target (surface clip width / height) */
    uint32_t depth_test;           /* 0x0A74 */
    uint32_t depth_func;           /* 0x0A6C */
    uint32_t stencil_test;         /* 0x0328 */
    uint32_t two_sided;            /* 0x0348 */
    uint32_t s_fail, s_zfail;      /* 0x033C, 0x0340 */
    uint32_t bs_fail, bs_zfail;    /* 0x035C, 0x0360 */
    uint32_t vp_scale_bits[3];     /* 0x0A30, 0x0A34, 0x0A38 (rule 5) */
    uint32_t vp_offset_bits[3];    /* 0x0A20, 0x0A24, 0x0A28 */
    uint32_t clip_min_bits;        /* 0x0394, for the log only */
    uint32_t clip_max_bits;        /* 0x0398, for the log only */
} hz_occl_call_state;

/* At every FIFO CALL, before the list is walked or handed off. target_ea = guest address of the CALL
 * target; host16 = its first 16 bytes in host memory (never NULL). A table entry pairs with the CALL
 * only if block0_ea == target_ea, its first16 equal host16, and it was noted at most 2 RSX frames ago.
 * Paired lists teach permission and define the projection of `zeta` for this frame; if two paired
 * non-relative lists that wrote the same zeta since the last flip disagree on (view0, view1, vp_be,
 * viewport), that zeta is ambiguous until the next flip and its snapshot is dropped (within one frame view1
 * is the same for every list of a view). Across frames a camera is identified by view0 alone: permission
 * is kept per (view0, bucket) and a list is clean only against the last snapshot of its view0. */
void hz_occl_fifo_call(uint32_t target_ea, const uint8_t* host16, const hz_occl_call_state* state);

/* Once per presented frame, in FIFO order (the engine's present). Advances the RSX frame counter that
 * every age in this design is measured in, and clears the per-frame projection sets. */
void hz_occl_flip(void);

/* ---- RSX thread: snapshot side -------------------------------------------------------------------- */

typedef struct hz_occl_snap {
    uint32_t serial;               /* never 0; names this snapshot in deliver / abort and in grid keys */
    uint32_t grid_w, grid_h;       /* cells to produce: ceil(w / 8), ceil(h / 8) */
} hz_occl_snap;

/* The backend has just made a copy of depth target `zeta` (w x h guest pixels were asked for). Returns
 * 1 and fills *out when this copy should be reduced: mode on, one projection is known for zeta in this
 * frame and is not ambiguous, w x h is the whole target and at most 1280 x 720, and no other snapshot
 * was accepted since the last flip. Returns 0 otherwise and counts the reason (no-view, ambiguous,
 * size, second, off). */
int hz_occl_snapshot_begin(uint32_t zeta, uint32_t w, uint32_t h, hz_occl_snap* out);

/* After the fence of the batch that held the reduction: cells[cy * grid_w + cx], rule 6 and 7 values.
 * The core copies them before it returns. Also runs the monitor for this snapshot's matrix. */
void hz_occl_snapshot_deliver(uint32_t serial, const float* cells, uint32_t n_cells);

/* The batch was lost (failed submit, slot reused before completion). */
void hz_occl_snapshot_abort(uint32_t serial);

/* ---- reporting ------------------------------------------------------------------------------------ */

/* The 10 s counter line(s); prints only when mode != off and 10 s have passed. RSX thread. */
void hz_occl_report(uint64_t now_ms);

/* ---- probe marker (HZ_OCCL_MARK; J4 writes it, J3 exposes it, J5 reads it) ------------------------- */

/* Before each TESTED item, job 204 writes two FIFO words into its list:
 *     HZ_OCCL_MARK_HEADER, HZ_OCCL_MARK_ARG(verdict, cls, seq)
 * that is NV4097 method 0x0100 (the reserved no-operation method) with ONE argument (a header with
 * count 0 is dropped by the job 204 hand-off decoder, rsx_job204_handoff.c 101-103, and would never
 * reach the engine). The dispatcher stores the argument in its register file (rsx_dispatch.c 541), from
 * where the probe reads it at each queried draw through the engine accessor
 *     uint32_t rsx_draw_engine_occl_marker(void);      (J3; the last argument written to method 0x0100)
 * A queried draw belongs to a tested item iff the value has the magic and differs from the value seen
 * at the previous queried draw. seq counts tested items inside one job from 0, so the two runs of a
 * direct-mode job write the same words.
 * Argument bits: 31..16 magic, 15..14 verdict (HZ_OCCL_V_*), 13..9 cls, 8..0 seq. */
#define HZ_OCCL_MARK_HEADER 0x00040100u
#define HZ_OCCL_MARK_MAGIC  0x4F430000u
#define HZ_OCCL_MARK_ARG(verdict, cls, seq) \
    (HZ_OCCL_MARK_MAGIC | (((uint32_t)(verdict) & 3u) << 14) | (((uint32_t)(cls) & 0x1Fu) << 9) | ((uint32_t)(seq) & 0x1FFu))
#define HZ_OCCL_MARK_IS(arg)      (((uint32_t)(arg) & 0xFFFF0000u) == HZ_OCCL_MARK_MAGIC)
#define HZ_OCCL_MARK_VERDICT(arg) ((((uint32_t)(arg)) >> 14) & 3u)
#define HZ_OCCL_MARK_CLS(arg)     ((((uint32_t)(arg)) >> 9) & 0x1Fu)

#ifdef __cplusplus
}
#endif

#endif /* PS3EMU_HZ_OCCL_H */
