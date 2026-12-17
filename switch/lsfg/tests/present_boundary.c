
#include "rsx_present_processor.h"
#include <assert.h>
#include <stdio.h>
static struct {rsx_present_processor *present_processor; uint64_t present_processor_serial; VkQueue queue; int surface_unavailable, present_blocked;} s_vk;
static int g_vk_overlay_active, s_vk_holding, raw_calls, processed_calls;
static VkResult injected_result, raw_result;
static int native_session_closed;
static const VkPresentInfoKHR *expected;
static VkResult pvkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *info) {
    assert(q == s_vk.queue && info == expected); ++raw_calls; return raw_result;
}
VkResult rsx_present_processor_present(rsx_present_processor *p, const VkPresentInfoKHR *info, uint64_t serial, int allowed) {
    assert(p == s_vk.present_processor && info == expected && serial == (uint64_t)processed_calls + 1);
    assert(allowed == (!g_vk_overlay_active && !s_vk_holding));
    ++processed_calls; return injected_result;
}
/* fps3 lsfg: the window diagnostics the production function calls (hz_wsi_diag.c on the console). */
static unsigned wsi_begins, wsi_reports;
#define VK_LOG(...) ((void)0)
static int hz_wsi_surface_lost(void) { return s_vk.surface_unavailable; }
static void hz_wsi_mark_surface_lost(void) { s_vk.surface_unavailable = 1; }
static int hz_wsi_session_closed(void) { return native_session_closed; }
static void hz_wsi_phase(const char *phase) { assert(phase && *phase); }
static void hz_wsi_begin(void) { ++wsi_begins; }
static void hz_wsi_report(const char *call, int result, const char *action) { (void)call; (void)result; (void)action; ++wsi_reports; }
#include "production.inc"
int main(void) {
    VkSemaphore wait = (VkSemaphore)(uintptr_t)7;
    const VkPresentInfoKHR info = {.sType=VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,.waitSemaphoreCount=1,.pWaitSemaphores=&wait};
    expected=&info;
    assert(vk_present_processed(&info) == VK_SUCCESS && raw_calls == 1 && processed_calls == 0);
    s_vk.present_processor = (rsx_present_processor*)(uintptr_t)1;
    const VkResult cases[] = {VK_SUCCESS,VK_SUBOPTIMAL_KHR,VK_ERROR_OUT_OF_DATE_KHR,VK_TIMEOUT,VK_NOT_READY,VK_ERROR_DEVICE_LOST};
    for (unsigned i=0;i<sizeof(cases)/sizeof(*cases);++i) {
        injected_result=cases[i];g_vk_overlay_active=i%2;s_vk_holding=i%3==0;
        const VkResult want = cases[i]==VK_TIMEOUT || cases[i]==VK_NOT_READY ? VK_ERROR_OUT_OF_DATE_KHR : cases[i];
        assert(vk_present_processed(&info)==want && raw_calls==1);
    }
    assert(processed_calls==6 && info.waitSemaphoreCount==1 && info.pWaitSemaphores==&wait);
    /* the diagnostics only observe: one report for each of the two legacy timeout cases, none for the raw path (which reports its own failures) */
    assert(wsi_reports == 2 && wsi_begins == 1);
    // A terminal result can originate in either owner.
    injected_result = VK_ERROR_SURFACE_LOST_KHR;
    assert(vk_present_processed(&info) == VK_ERROR_SURFACE_LOST_KHR);
    assert(vk_surface_unavailable() && raw_calls == 1);
    s_vk.surface_unavailable = 0;
    s_vk.present_processor = NULL;
    raw_result = VK_ERROR_OUT_OF_DATE_KHR;
    native_session_closed = 1;
    assert(vk_present_processed(&info) == VK_ERROR_SURFACE_LOST_KHR);
    assert(vk_surface_unavailable() && raw_calls == 2);
    s_vk.surface_unavailable = native_session_closed = 0;
    assert(!vk_surface_unavailable());
    unsigned prior_reports = wsi_reports;
    vk_present_block("acquire-drain", VK_ERROR_DEVICE_LOST);
    assert(vk_surface_unavailable() && !s_vk.surface_unavailable && wsi_reports == prior_reports + 1);
    assert(raw_calls == 2 && processed_calls == 7);
    puts("PASS: one presentation owner, unchanged waits, and terminal surface loss from either owner");
}
