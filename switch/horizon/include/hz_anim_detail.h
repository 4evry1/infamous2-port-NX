#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { uint64_t wall, jobs, run_ns; } hz_anim_span;
typedef struct hz_anim_root {
    struct hz_anim_root *previous;
    hz_anim_span start;
    unsigned lifted;
} hz_anim_root;
extern int hz_anim_detail_enabled;
void hz_anim_configure(const char *setting);
void hz_anim_enter(hz_anim_root *scope, unsigned caller);
void hz_anim_leave(hz_anim_root *scope);
void hz_anim_note_lifted(void);
hz_anim_span hz_anim_begin(void);
void hz_anim_end(hz_anim_span start, unsigned site, unsigned target);
#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
class hz_anim_timer {
    hz_anim_span start;
    unsigned site, target;
public:
    hz_anim_timer(unsigned call_site, unsigned callee) :
        start(hz_anim_detail_enabled ? hz_anim_begin() : hz_anim_span{}), site(call_site), target(callee) {}
    ~hz_anim_timer() { if (start.wall) hz_anim_end(start,site,target); }
    hz_anim_timer(const hz_anim_timer&) = delete;
    hz_anim_timer& operator=(const hz_anim_timer&) = delete;
};
#endif
