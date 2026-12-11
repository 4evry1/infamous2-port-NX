#ifndef SPU_HOST_PUT_H
#define SPU_HOST_PUT_H

#include <stdbool.h>
#include <stdint.h>

struct spu_context;
typedef void (*spu_put_ls_hook_fn)(struct spu_context*, uint32_t lsa, uint32_t ea, uint32_t size);

typedef struct {
    spu_put_ls_hook_fn local_store_hook;
    bool (*can_publish)(const struct spu_context*);
    void (*before_publish)(uint32_t ea, uint32_t size);
} spu_host_put_hooks;

extern spu_put_ls_hook_fn g_spu_put_ls_hook;
extern const spu_host_put_hooks* g_spu_host_put_hooks;

/* A local-store hook can rewrite its source. Use its host equivalent only
 * when that adapter owns the installed hook and the worker is eligible. */
static inline bool spu_host_put_allowed(const struct spu_context* worker)
{
    const spu_host_put_hooks* hooks = g_spu_host_put_hooks;
    return !g_spu_put_ls_hook ||
           (hooks && hooks->local_store_hook == g_spu_put_ls_hook && hooks->can_publish(worker));
}

static inline void spu_host_put_notify(uint32_t ea, uint32_t size)
{
    const spu_host_put_hooks* hooks = g_spu_host_put_hooks;
    if (g_spu_put_ls_hook && hooks && hooks->local_store_hook == g_spu_put_ls_hook)
        hooks->before_publish(ea, size);
}

#endif
