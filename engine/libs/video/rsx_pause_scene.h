#pragma once
#include <stdint.h>

/* Renderer-owned. A cache entry is provisional until the exact pre-overlay
 * composite target reaches the flip. Never learn from a partially drawn scene. */
enum { PAUSE_NONE, PAUSE_SAVE, PAUSE_RESTORE };
enum { PAUSE_CHECK_DRAWS=8, PAUSE_PROTECT_TAIL=32, PAUSE_WARMUP=5, PAUSE_MIN_WORLD=1000 };
typedef struct {
    unsigned epoch, stable, cached, prefix, signature;
    unsigned count, hash, display_seen, skipped, composites, surface, copied, cancelled;
} pause_scene;

static inline int pause_skip(pause_scene *s, unsigned epoch, unsigned key, int display)
{
    if (!s->epoch || s->composites) return 0;
    ++s->count;
    if (s->count<=PAUSE_CHECK_DRAWS) s->hash=(s->hash^key)*16777619u;
    if (display) s->display_seen=1;
    if (!s->cached || s->display_seen || s->count<=PAUSE_CHECK_DRAWS ||
        s->count+PAUSE_PROTECT_TAIL>=s->prefix) return 0;
    /* Once any draw is skipped finish this frame with the saved background,
     * even if a concurrent packet closes the session. */
    if (!s->skipped && (s->epoch!=epoch || s->hash!=s->signature)) s->cancelled=1;
    if (s->cancelled) return 0;
    ++s->skipped;
    return 1;
}

static inline int pause_composite(pause_scene *s, unsigned surface)
{
    if (++s->composites!=1 || !surface || s->cancelled) return PAUSE_NONE;
    s->surface=surface;
    if (s->skipped) return PAUSE_RESTORE;
    if (s->count>=PAUSE_MIN_WORLD && s->stable>=PAUSE_WARMUP-1 && s->hash==s->signature)
        return PAUSE_SAVE;
    return PAUSE_NONE;
}

static inline void pause_flip(pause_scene *s, unsigned next, unsigned presented)
{
    pause_scene clean={.epoch=next};
    if (next && s->epoch==next && !s->cancelled && s->composites==1 &&
        presented && presented==s->surface && s->count>=PAUSE_MIN_WORLD &&
        (!s->skipped || s->copied)) {
        clean.stable=s->hash==s->signature ? s->stable+1 : 1;
        clean.signature=s->hash;
        clean.prefix=s->count;
        clean.cached=s->copied;
    }
    *s=clean;
}
