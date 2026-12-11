#ifndef PS3EMU_RSX_REF_WAKE_H
#define PS3EMU_RSX_REF_WAKE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void hz_rsx_ref_configure(bool enabled, bool count_diagnostics, bool idle_wait);
bool hz_rsx_ref_enabled(void);
/* Call after publishing a new reference queue tail. */
void hz_rsx_ref_queued(void);
/* Call after publishing the guest reference word. */
void hz_rsx_ref_published(void);
/* Single MAIN waiter. On return the guest rechecks its reference predicate. */
bool hz_rsx_ref_wait(const uint32_t *be_ref, uint32_t target, bool (*queue_pending)(void));
void hz_rsx_ref_report(unsigned seconds);

#ifdef __cplusplus
}
#endif

#endif
