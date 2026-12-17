#pragma once
#include "rsx_pause_scene.h"

/* In the fallback path the presented color isn't a registered display buffer.
 * Require the full ordered sequence seen on that color in both run 237 samples.
 * No frame number, draw ordinal or numeric surface handle is a cache key. */
typedef struct {
    unsigned presented, opened, world, menu;
} pause_present;

static inline int pause_observe(pause_present *t, pause_scene *s, unsigned surface, uint64_t fp)
{
    const int same = surface && surface == t->presented;
    if (s->count == 1) {
        t->opened = same && fp == UINT64_C(0x6304bfd61114c039);
        if (!t->opened) s->cancelled = 1;
    }
    if (!same || !t->opened || s->cancelled) return PAUSE_NONE;
    if (fp == UINT64_C(0x2921adcb9c915692) || fp == UINT64_C(0xa263e357d09728ab)) {
        if (s->composites == 1) t->menu = 1;
        else s->cancelled = 1;
    } else if (fp == UINT64_C(0x1fee50e6424f17f9)) {
        if (t->world || s->composites || s->count < PAUSE_MIN_WORLD) s->cancelled = 1;
        else t->world = s->count;
    } else if (fp == UINT64_C(0x136d0d1989147bd8) || fp == UINT64_C(0x7e4cfd59968437ac)) {
        if (!t->world || s->count <= t->world || s->count - t->world > PAUSE_PROTECT_TAIL) {
            s->cancelled = 1;
            return PAUSE_NONE;
        }
        if (!s->skipped && s->prefix != s->count) s->stable = 0;
        return pause_composite(s, surface);
    }
    return PAUSE_NONE;
}

static inline void pause_confirm_target(pause_present *t, pause_scene *s, unsigned next, unsigned presented)
{
    /* A save is provisional until a menu and the actual flip confirm it.
     * Always finish a frame that has skipped work before dropping its entry. */
    if (!t->menu || t->presented != presented || (s->skipped && s->prefix != s->count))
        s->cancelled = 1;
    pause_flip(s, next, presented);
    *t = (pause_present){.presented = next ? presented : 0};
}

/* Alternating color buffers share one background copy. Only a complete menu
 * frame that actually flipped on its opening color can teach us a new slot. */
enum { PAUSE_COLORS = 3 };
typedef struct {
    unsigned handle, slot, location, offset;
} pause_color_id;
typedef struct {
    pause_color_id opening, confirmed[PAUSE_COLORS];
    uint64_t composite_fp;
    unsigned used, frames;
} pause_rotation;

static inline int pause_color_known(const pause_rotation *r, pause_color_id id)
{
    for (unsigned i=0; i<r->used; ++i) {
        const pause_color_id *p=&r->confirmed[i];
        if (p->handle==id.handle && p->slot==id.slot &&
            p->location==id.location && p->offset==id.offset) return 1;
    }
    return 0;
}

static inline void pause_open_color(pause_rotation *r, pause_present *t, pause_scene *s, pause_color_id id)
{
    r->opening=id;
    t->presented=id.handle;
    if (!pause_color_known(r,id)) {
        if (s->cached) s->stable=0;
        s->cached=0;
        if (r->used==PAUSE_COLORS) s->cancelled=1;
    }
}

/* A fade can change the composite shader without changing the draw count.
 * If we already skipped work, finish the transfer once, then retire it. */
static inline int pause_check_composite(pause_rotation *r, pause_scene *s, uint64_t fp, int op)
{
    const int changed=r->composite_fp && r->composite_fp!=fp;
    r->composite_fp=fp;
    if (!changed) return op;
    s->stable=0;
    if (s->skipped) s->cancelled=1;
    return op==PAUSE_SAVE ? PAUSE_NONE : op;
}

static inline void pause_finish_color(pause_rotation *r, const pause_scene *s)
{
    if (!s->stable) {
        r->used=0;
        r->composite_fp=0;
    }
    else if (r->used<PAUSE_COLORS && !pause_color_known(r,r->opening))
        r->confirmed[r->used++]=r->opening;
    r->opening=(pause_color_id){0};
}
