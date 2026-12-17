#pragma once
#include <stdint.h>
#include <stddef.h>

void hz_mission_configure(const char *setting);
int hz_mission_enabled(void);
void hz_mission_world(unsigned frame, unsigned ms, unsigned world, unsigned ui, int paused,
                      int valid, int x, int y, int z);
int hz_mission_render(unsigned frame, unsigned batch_draws);
void hz_mission_image(unsigned frame, const unsigned char *rgba);
void hz_mission_state_start(void);
void hz_mission_movie(int substituted, int failed);
void hz_mission_format(char *line, size_t capacity);
