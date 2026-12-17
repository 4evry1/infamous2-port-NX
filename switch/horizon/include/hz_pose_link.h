#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
extern int hz_link_enabled;
unsigned hz_link_owner(void);
void hz_link_begin(unsigned event, unsigned index);
void hz_link_put(uint32_t ea, const uint8_t *bytes, unsigned size);
void hz_link_end(void);
int hz_link_palette(uint64_t seq, const uint8_t *bytes, unsigned joints);
int hz_link_draw(uint64_t seq, unsigned draw);
#ifdef __cplusplus
}
#endif
