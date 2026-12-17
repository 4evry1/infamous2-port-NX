#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct hz_flow_scope {
    struct hz_flow_scope *parent;
    unsigned object, event, frame, claims, done;
    uint64_t start;
} hz_flow_scope;
extern int hz_flow_enabled;
void hz_flow_configure(const char *setting);
int hz_flow_watching(void);
void hz_flow_enter(hz_flow_scope *scope, unsigned object);
void hz_flow_leave(hz_flow_scope *scope);
void hz_flow_update(unsigned skill, unsigned state, int returned);
void hz_flow_render(void);
void hz_flow_job(int completed);
#ifdef __cplusplus
}
#endif
