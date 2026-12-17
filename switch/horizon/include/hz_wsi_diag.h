#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Window-system diagnostics (fps3 lsfg). The Vulkan driver (the prebuilt mesa-switch libvulkan.a of the build image) maps every libnx
 * window failure to VK_ERROR_SURFACE_LOST_KHR and then keeps that window "poisoned" for the rest of the process, so the libnx Result
 * is only visible at the libnx call itself: hz_wsi_diag.c wraps those calls (linked with --wrap=, see link.sh) and logs there. */

/* Reset before a WSI call; the libnx wrappers keep only the first failure that happens after it on this thread. The first call also reads
 * the toggles (PS3RECOMP_WSI_RETRY and the test hook PS3RECOMP_WSI_FAULT_QUEUE): the Vulkan backend makes it after env.txt is applied, whereas
 * the wrappers already run in the boot text console, so until it is made every toggle reads as off. */
void hz_wsi_begin(void);

/* The applet message owner publishes the cached libnx focus state. */
void hz_wsi_focus_poll(void);
int hz_wsi_focus_state(void);
int hz_wsi_window_hidden(void);
/* The Vulkan presentation owner marks terminal loss for this device. */
int hz_wsi_surface_lost(void);
void hz_wsi_mark_surface_lost(void);
void hz_wsi_reset_surface(void);
int hz_wsi_auto_profile_allowed(void);
/* A terminal binder failure observed in this thread's current WSI call. */
int hz_wsi_session_closed(void);
/* Names have static storage. Only the serialized presenter publishes them. */
void hz_wsi_phase(const char *phase);
const char *hz_wsi_current_phase(void);
/* A libnx call of the current WSI call failed (called by the wrappers, and by the nwindowQueueBuffer wrap in hz_entry.c). */
void hz_wsi_native_error(const char *call, uint32_t result);
/* One line to stderr and to the fsync'd hb.log: tick, thread, the Vulkan call, its VkResult, the libnx Result of this thread's last
 * failed libnx call (module/description decoded) and what the caller does next. Success results and VK_SUBOPTIMAL_KHR are not
 * logged; TIMEOUT / NOT_READY are (first 16, then at powers of two); errors, "recreate", "drop" and "fatal" actions always (first
 * 256, then at powers of two). */
void hz_wsi_report(const char *call, int32_t result, const char *action);
#ifdef __cplusplus
}
#endif
