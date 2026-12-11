// What a guest process would bring and the real-path test does not need. Everything on the path under test
// (lv2_syscall, lv2_try_syscall, sys_timer_usleep, ps3_jobwait, spu_wrch and the MFC PUT / lock-line code, the
// coherence layer, the guest memory accessors) is the repository's own code.
#include "ppu_recomp.h"
#include <stdint.h>
#include <stdio.h>
#include <time.h>

extern "C" {
// the lifted function table of a game: none (nothing is called through it here)
const func_entry function_table[] = { { 0, 0, 0 } };
const uint64_t function_table_count = 0;

// (fp3 major1) the WWS runner is not linked: the polled sites never ask it
volatile int wws_runner_polls = 0;
int wws_runner_poll_notyet(uint32_t, uint32_t, uint32_t) { return 0; }
void wws_runner_install(void) {}

const char* g_hle_inflight[64];
uint32_t g_spu_image_ls_start, g_spu_image_span, g_spu_image_src_ea;
uint32_t g_ydkj_real_spurs_ea, g_ydkj_real_taskid, g_ydkj_real_taskset_ea;
uint32_t ppu_hle_inject_base = 0x20000000u;
uint32_t ps3_hle_count(void) { return 1; }
void ps3_hle_register_ctx(uint32_t, const char*, void (*)(ppu_context*)) {}
uint32_t ps3_mmapper_block_size(uint32_t) { return 0x100000u; }
void ps3_msf(const char*, ...) {}
unsigned long long ps3_qpc_us(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)(ts.tv_nsec / 1000);
}
unsigned long long ps3_ms_now(void) { return ps3_qpc_us() / 1000ull; }

unsigned cellGcm_flip_request_count(void) { return 0; }
void cellGcm_ref_on_poll(void) {}
int gcm_stall_snapshot(char*, int) { return 0; }
int rsx_stall_snapshot(char*, int) { return 0; }
const char* edat_resolve(const char* host_path, char*, unsigned long) { return host_path; }
const char* np_psnr_identity(void) { return "test"; }
void sys_rsx_init(void*) {}
void sys_process_exit(int32_t) {}
int32_t sys_process_getpid(void) { return 1; }

uint32_t spurs_port_queue(uint32_t) { return 0; }
uint64_t spurs_pm_build_context(uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
void spurs_ef_set_from_spu(uint32_t, uint16_t) {}
}

// a lifted function the poll functions reach only on a path the test does not take (func_0054CE30's queue probe)
void func_00740938(ppu_context*) {}
