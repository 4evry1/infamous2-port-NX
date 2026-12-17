#pragma once

/* A single worker may interrupt ordinary service, never a job it already owns. */
enum { COLLISION_MODULE=220, COLLISION_BACKLOG=4, ORDINARY_QUOTA=4, COLLISION_QUOTA=4 };
typedef struct { unsigned ordinary, redirected; } collision_turn;

static inline int collision_ready(int head, unsigned depth)
{
    return head==COLLISION_MODULE && depth>=COLLISION_BACKLOG;
}

static inline int collision_due(const collision_turn *turn, int enabled, unsigned worker, int preclaimed)
{
    return enabled && !worker && !preclaimed && turn->ordinary>=ORDINARY_QUOTA;
}

static inline void collision_account(collision_turn *turn, int redirected)
{
    if (redirected) {
        if (++turn->redirected>=COLLISION_QUOTA) *turn=(collision_turn){0};
        return;
    }
    if (turn->redirected) *turn=(collision_turn){0};
    if (turn->ordinary<ORDINARY_QUOTA) ++turn->ordinary;
}
