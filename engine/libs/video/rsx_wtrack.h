/* rsx_wtrack -- page-protection write tracking of guest memory for the draw
 * engine's content caches (textures, resident vertex and index buffers).
 *
 * Each cache entry used to re-hash its guest bytes every frame to learn that
 * they had not changed: ~2 ms of the RSX thread a frame in New Marais, almost
 * all of it cache misses on bytes nobody wrote. Instead the pages under an
 * entry are write-protected when it is hashed; a write to one of them faults
 * once, the handler makes the page writable again and bumps its version, and
 * an entry whose pages are all still protected with the versions it saw is
 * unchanged without reading a byte.
 *
 * The protocol (any thread may write, only the RSX thread arms and queries):
 *   arm:     protect the pages (under s_lock), THEN read their versions, THEN
 *            hash -- a write after the protect faults and bumps a version.
 *   fault:   make the page writable, THEN bump its version, THEN clear its
 *            protected flag -- every unprotect is followed by a bump.
 *   query:   clean = every page still flagged protected and the version sum
 *            equal to the one stored at arm time.
 * Writes the kernel makes (ReadFile / recv into guest memory) do not fault --
 * they fail with ERROR_NOACCESS -- so those paths call rsx_wt_host_io_begin /
 * _end around the call (through g_vm_host_io_hook, set here).
 * Pages written in three frames running rest for 240 frames (not protected):
 * an entry over them is hashed every frame, as before.
 *
 * PS3RECOMP_WTRACK: 0 = off (hash as before), 1 = on (default), 2 = shadow:
 * track AND hash, and report every entry the tracker called clean whose bytes
 * had changed (a missed write) -- the gate for 1.
 *
 * (texstamps) PS3RECOMP_ENG_TEX_STAMPS: 0 = off (default), 1 = on, 2 = shadow: the
 * stamps are kept for the texture cache only (the vertex, index, pair and delta
 * consumers keep their own PS3RECOMP_WTRACK setting), and a texture they call
 * clean is checked by a coarse sentinel and a periodic full-hash audit
 * (PS3RECOMP_ENG_TEX_STAMPS_AUDIT frames, default 8) instead of the sparse hash. */
#ifndef RSX_WTRACK_H
#define RSX_WTRACK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* (texstamps) counters of the texture stamps (the RSX thread only), and the baseline a stats line is read against */
enum {
    RSX_WT_TC_CLEAN,            /* textures the stamps called clean and the sentinel checked */
    RSX_WT_TC_SPARSE_SKIPPED,   /* bytes the sparse hash would have read for them */
    RSX_WT_TC_SENTINEL,         /* bytes the sentinel read */
    RSX_WT_TC_AUDITS,           /* clean textures that took a full hash (audit due, or the sentinel moved) */
    RSX_WT_TC_AUDIT_BYTES,
    RSX_WT_TC_DIRTY,            /* checks that found a noted write (armed again, hashed in full) */
    RSX_WT_TC_RESTING,          /* checks of a texture on the old path (resting, or its pages cannot be armed) */
    RSX_WT_TC_REST_ENTERED,
    RSX_WT_TC_UNSEEN,           /* called clean, bytes had changed: a writer the stamps do not see */
    RSX_WT_TC_STALE_IF_SKIPPED, /* shadow: of those, the ones neither sentinel nor audit would have caught */
    RSX_WT_TC_N
};
typedef struct { uint64_t c[RSX_WT_TC_N]; uint32_t frame; } rsx_wt_tc_mark;

/* 0 off, 1 on, 2 shadow. Installs the fault handler on first use. */
#ifdef _WIN32
int  rsx_wt_mode(void);
/* The page-protection tracker sees every write itself. */
#define rsx_wt_note_write(ea, len) ((void)0)
static inline int rsx_wt_tex_mode(void) { return 0; }
static inline int rsx_wt_vtx_mode(void) { return 0; }
static inline int rsx_wt_geometry_query(const void* p, size_t n, uint64_t* stamp)
{ (void)p; (void)n; (void)stamp; return 0; }
static inline int rsx_wt_geometry_arm(const void* p, size_t n, uint64_t* stamp)
{ (void)p; (void)n; (void)stamp; return 0; }
static inline void rsx_wt_geometry_distrust(const void* p, size_t n)
{ (void)p; (void)n; }
#define rsx_wt_distrust(p, n) ((void)0)
#define rsx_wt_tc_add(i, n) ((void)0)
static inline void rsx_wt_tex_stats_text(char* buf, size_t cap, uint32_t frame, rsx_wt_tc_mark* mark)
{ (void)frame; (void)mark; if (cap) buf[0] = 0; }
#else
/* (rhash) No page protection here (a fault per first write is too dear on Horizon): software stamps, see
 * rsx_wtrack_soft.inc. The writers say what they wrote; PS3RECOMP_WTRACK 0 (default) / 1 / 2 as above. */
extern int g_rsx_wt_mode;                  /* -1 until the first rsx_wt_mode() */
extern int g_rsx_wt_on;                    /* 1 while stamps are being kept */
extern int g_rsx_wt_tex_mode;              /* (texstamps) PS3RECOMP_ENG_TEX_STAMPS: 0 off, 1 on, 2 shadow */
extern int g_rsx_wt_vtx_mode;
extern uint64_t g_rsx_wt_tc[RSX_WT_TC_N];
int  rsx_wt_mode_init(void);
int  rsx_wt_tracking_active(void);
void rsx_wt_note_write_slow(uint32_t ea, uint32_t len);
void rsx_wt_report(const char* tag);       /* totals line (tests) */
static inline int rsx_wt_mode(void)
{
    const int m = __atomic_load_n(&g_rsx_wt_mode, __ATOMIC_RELAXED);   /* fp2: an atomic load (same code as the plain one) */
    return __builtin_expect(m >= 0, 1) ? m : rsx_wt_mode_init();
}
/* Bytes [ea, ea+len) of guest memory were just written (call AFTER the stores; any thread). One load while off. */
static inline void rsx_wt_note_write(uint32_t ea, uint32_t len)
{
    if (__builtin_expect(__atomic_load_n(&g_rsx_wt_on, __ATOMIC_RELAXED), 0)) rsx_wt_note_write_slow(ea, len);
}
/* (texstamps) the texture cache's setting; the first call reads both settings (rsx_wt_mode_init). */
static inline int rsx_wt_tex_mode(void)
{
    if (__builtin_expect(__atomic_load_n(&g_rsx_wt_mode, __ATOMIC_ACQUIRE) < 0, 0)) rsx_wt_mode_init();
    return __atomic_load_n(&g_rsx_wt_tex_mode, __ATOMIC_RELAXED);
}
/* The RSX thread has already initialized the tracker via rsx_wt_mode(). */
static inline int rsx_wt_vtx_mode(void)
{
    return __atomic_load_n(&g_rsx_wt_vtx_mode, __ATOMIC_RELAXED);
}
/* The geometry inventory is independent of the live texture inventory.
 * The probe/renderer may watch concurrently. Writers note both inventories. */
int rsx_wt_geometry_query(const void* p, size_t n, uint64_t* stamp);
int rsx_wt_geometry_arm(const void* p, size_t n, uint64_t* stamp);
int rsx_wt_geometry_arm_guest(uint32_t ea, size_t n, uint64_t* stamp);
int rsx_wt_geometry_query_guest(uint32_t ea, size_t n, uint64_t* stamp);
void rsx_wt_geometry_distrust(const void* p, size_t n);
#define rsx_wt_tc_add(i, n) (g_rsx_wt_tc[i] += (n))
/* The pages of [p, p+n) were written by something the stamps do not see: they are not armed again, and entries
 * watching them stop being clean. RSX thread only. */
void rsx_wt_distrust(const void* p, size_t n);
/* The counters since *mark, as "; texture stamps ..." text for a stats line ("" when the texture stamps are off). */
void rsx_wt_tex_stats_text(char* buf, size_t cap, uint32_t frame, rsx_wt_tc_mark* mark);
#endif
/* Every page of [p, p+n) protected and unwritten: adds their version sum to
 * *stamp and returns 1. Otherwise returns 0. */
int  rsx_wt_query(const void* p, size_t n, uint64_t* stamp);
/* Protect every page of [p, p+n) that may be; adds the version sum read after
 * protecting to *stamp. 1 = every page is protected now. */
int  rsx_wt_arm(const void* p, size_t n, uint64_t* stamp);
/* The presented frame (heuristics: pages that keep faulting rest). */
void rsx_wt_frame(uint32_t frame);
/* Shadow mode found a changed entry the tracker called clean. */
void rsx_wt_report_miss(const char* what, const void* p, size_t n);
/* Shadow mode: an entry called clean whose bytes were indeed unchanged. */
void rsx_wt_note_verified(void);
/* Kernel-side writes into guest memory [ea, ea+len): unprotect and pin the
 * pages before, bump their versions and unpin after. */
void rsx_wt_host_io_begin(uint32_t ea, uint32_t len);
void rsx_wt_host_io_end(uint32_t ea, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif
