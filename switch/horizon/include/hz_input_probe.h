#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void hz_input_configure(const char *setting);
void hz_pause_configure(const char *setting);
unsigned hz_pause_epoch(void);
int hz_input_enabled(void);
/* Only optical capture needs two frame numbers across the LSFG pair. */
int hz_input_overlay_enabled(void);
void hz_action_configure(const char *setting);
void hz_direct_configure(const char *setting);
int hz_action_direct_frame(void);
int hz_input_updates_enabled(void);
int hz_action_real_frame(void);
void hz_input_packet(unsigned buttons, unsigned left_y);
void hz_input_frame(double game_clock_time, int paused);
uint64_t hz_input_stamp(void);
int hz_input_paused(void);
int hz_input_take_capture(void);
uint64_t hz_input_now_ns(void);
void hz_input_queue(const char *phase, uint64_t start_ns, int result);
void hz_input_queue_image(const char *phase, uint64_t start_ns, int result, unsigned image);
#ifdef __cplusplus
}
#endif
