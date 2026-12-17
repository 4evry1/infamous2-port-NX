#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void hz_light_configure(bool on);
void hz_light_report(void);
bool hz_light_wait(uint64_t tid, uint64_t return_pc, uint64_t sleep_us,
                   uint8_t *object, uint8_t *label_window, uint32_t guest_label_base);
void hz_light_stage_published(void *word);
void hz_light_label_published(void *word, uint32_t offset);

#ifdef __cplusplus
}
#endif
