#pragma once
#ifdef HZ_PGO2
/* pgo2 (hz-0.186-pgo2j on hz-0.185-rsx-ref-idle): the shipping build (renderer profile-use) plus IR instrumentation of the SPU runtime / natives / lifted code,
 * with a checkpoint writer (switch/pgo/hz_pgo2.c). Training NRO only. */
#define HZ_PGO2_VERSION "hz-0.186-pgo2k"
#define HZ_VERSION HZ_PGO2_VERSION
#elif defined(HZ_RENDERER_PGO)
#define HZ_VERSION HZ_PGO_VERSION
#define HZ_PGO_VERSION "hz-0.120-pgo"
#elif defined(HZ_RENDERER_PROFILE_USE)
#define HZ_PROFILE_USE_VERSION "hz-0.240g-mesh"
/* hz-0.197-edge: default-off pre-DMA Edge decode validation on the full DMA path. */
/* hz-0.194i: hz-0.194h + HZ_OCCL keyed per camera (view0; view1 is a per-frame serial, so run 193 never permitted a pair) with 256 permission entries and clean/bad reason counters, + PS3_PICKUP_ARRIVE_RADIUS (interaction arrival radius 2.0 -> the MoveToPoint child's 5.0; slide ends 3.3 off at 70 ms steps) and an 80-frame cap on PS3_GAME_MOVE_DT_MS; hz-0.194h: hz-0.194g + PS3_GAME_MOVE_DT_MS (small game steps during Cole's scripted moves: the pickup slide ended outside the 2.0 arrival radius with 70 ms steps); hz-0.194g: hz-0.194 + PS3_GCLOCK_PROBE raw-word probes (":<n>x", guarded guest reads) and HZ_REPORT_COMBO (l3r3|both; default MINUS+PLUS); hz-0.194: hz-0.193 + fps3 round 7, every change default off: HZ_OCCL main-pass occlusion cull (hz_occl.c core with relative views, vk_hiz.inc reduction, hz_occl_eng.inc FIFO/CALL hook, job 204 ticket/test/markers, vk_occl_probe ground truth), HZ_SHADOW_CACHE_PROBE far-cascade counters (job210/208 shadow helpers, shcache_probe.inc), PS3_EDGE_PROBE Edge job 223 reuse/decode-key counters (edge223_probe.h), PS3RECOMP_VK_SNAP_POOL depth-snapshot image pool, PS3RECOMP_ENG_FP_MEMO_CAP grow-only FP memo copies, 16 guest frames in HZPROF2 chains; hz-0.193: hz-0.192 + fps3 rounds 5-6, every change default off: PS3_WWS_DMA_DIRECT and PGO-keep getenv helpers (wws_native.c, spu_channels.c, sys_event.c), PS3RECOMP_ENG_TEX_STAMPS texture write stamps (rsx_wtrack*, cellGcmSys.c, rsx_draw_engine.c, vk_vram.inc), HZ_LOCK_PROF mutex recorder (hz_lockprof.c, link.sh wraps), PS3_NATIVE_BINK_REAL_AREA (bink_spu_native.c), HZ_SHADOW_SIZE_CULL shadow-view size cull (job210/job208 natives), HZ_ANIM_LOD animation rate LOD with time-base counters (ppu_scan_native.h, ppu_recomp_000.cpp), PS3_SPU_COH_FILTER and PS3_SPURS_PM_SKIP_NATIVE (spu_coherency.c, spu_channels.c), PS3_WWS_NATIVE_RESIDENT resident module stores and PS3_WWS_NATIVE_FAST one-lock completion with targeted wakes (wws_runner.c, wws_native.c), PS3RECOMP_OCCL_PROBE main-pass occlusion probe (rsx_vulkan_backend.c, vk_occl_probe.*), HZ_PROFILE_CHAINS host and guest call chains in profiles (hz_tls.c, hz_prof_chain.h); hz-0.192: hz-0.191 + fps3 round 4: PS3_WWS_NATIVE_POLL_WAIT_US (the drain 0x29A8EC sleeps on the publish event, default off; wws_runner.c), SPU_ARGWATCH and PS3_EVT_RECV_TRACE read once (spu_channels.c, sys_event.c), log-only pedestrian creation/registration lines while HZ_PED_DENSITY is set (hz_density.c); hz-0.191: hz-0.190 + env.txt can set PS3RECOMP_LSFG_MULTIPLIER (the PGO default 3 no longer overwrites it) and log-only pedestrian-spawner diagnostics that run only while HZ_PED_DENSITY is set (hz_density.c); hz-0.190: hz-0.189 + fps3: window-system diagnostics (hz_wsi_diag.c), LSFG soft acquire timeout and libnx retry toggles, HZ_PED_DENSITY/HZ_TRAFFIC (hz_density.c), PGO of the hot lifted PPU functions (run 186) */
/* hz-0.189-pgo2-fswatch: hz-0.188 + file-system watchdog and HZ_FS_SERIAL (hz_tls.c fs-watch) */
/* hz-0.188-pgo2-fsdiag: hz-0.187 + short-read logging/retry in cellFs (ppu_fs.cpp) and sys_fs_read */
/* hz-0.187-pgo2-use: rt/nat/spu profile of runs 178+179 (sparse), renderer route.profdata as before */
#define HZ_VERSION HZ_PROFILE_USE_VERSION
#else
#define HZ_VERSION "hz-0.240g-src"
#endif
