#pragma once
#include <stdint.h>
enum { HZ_POSE_W=160, HZ_POSE_H=144, HZ_POSE_PIXELS=HZ_POSE_W*HZ_POSE_H };
void hz_pose_configure(const char *setting);
int hz_pose_enabled(void);
uint64_t hz_pose_edge(void);
void hz_pose_retired(unsigned frame, unsigned tag, uint64_t edge, const unsigned char *rgba);
void hz_pose_poll(const char *directory);
