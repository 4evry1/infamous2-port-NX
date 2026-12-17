#pragma once
enum { PAUSE_PICK_COUNT = 3 };
typedef struct { unsigned ordinal, draws; } pause_pick;

static inline void pause_rank(pause_pick picks[PAUSE_PICK_COUNT], unsigned ordinal, unsigned draws)
{
    pause_pick candidate = {ordinal, draws};
    for (unsigned i = 0; i < PAUSE_PICK_COUNT; i++) {
        if (candidate.draws <= picks[i].draws) continue;
        pause_pick previous = picks[i];
        picks[i] = candidate;
        candidate = previous;
    }
}
