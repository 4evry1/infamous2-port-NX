#pragma once
#include <stdint.h>
#include <hz_jump_flow.h>
#ifdef __cplusplus
extern "C" {
#endif
enum hz_jump_stage { HZ_JUMP_READ, HZ_JUMP_REQUEST, HZ_JUMP_BIND, HZ_JUMP_UPDATE,
                     HZ_JUMP_DISPATCH, HZ_JUMP_RETURN };
extern int hz_jump_enabled;
void hz_jump_configure(const char *setting);
void hz_jump_arm(unsigned event);
void hz_jump_cancel(void);
int hz_jump_active(void);
void hz_jump_guest_read(unsigned port, unsigned raw, unsigned mask, unsigned mapped);
int hz_jump_mark(enum hz_jump_stage stage, unsigned skill, unsigned pc, unsigned value);
/* Guest objects are verified against the current player in game_clock.c. */
void hz_jump_request(unsigned manager, unsigned pc);
void hz_jump_bind(unsigned skill);
unsigned hz_jump_dispatch(unsigned skill, unsigned target);
int hz_jump_return(unsigned event, unsigned skill, unsigned state);
void hz_jump_after_dispatch(unsigned event, unsigned skill);
#ifdef __cplusplus
}
#endif
