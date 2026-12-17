#ifndef SPU_GET_OBSERVER_H
#define SPU_GET_OBSERVER_H

#include "spu_context.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Optional synchronous observation around the full DMA path or replay GET copy. */
typedef struct {
    void *(*before)(spu_context *, uint32_t lsa, uint64_t ea, uint32_t size);
    void (*after)(spu_context *, void *token);
} spu_get_observer;

extern const spu_get_observer *g_spu_get_observer;

#ifdef __cplusplus
}
#endif

static inline void *spu_get_before(const spu_get_observer *observer, spu_context *spu,
                                   uint32_t lsa, uint64_t ea, uint32_t size)
{
    return __builtin_expect(observer != NULL, 0) ? observer->before(spu, lsa, ea, size) : NULL;
}

static inline void spu_get_after(const spu_get_observer *observer, spu_context *spu, void *token)
{
    if (__builtin_expect(token != NULL, 0)) observer->after(spu, token);
}
#endif
