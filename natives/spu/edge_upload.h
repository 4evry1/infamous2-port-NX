#pragma once
#include <stdint.h>
#include <string.h>

/* Palette, weights, position, up to three attributes, normal and three static streams. */
enum { EG_UPLOAD_MAX = 10 };
typedef struct {
    const uint8_t *src;
    uint32_t offset, size;
} eg_upload_span;
typedef struct {
    eg_upload_span spans[EG_UPLOAD_MAX];
    unsigned count, pieces;
} eg_upload_plan;

static inline void eg_upload_append(eg_upload_plan *plan, uint32_t at, const uint8_t *src, uint32_t size)
{
    if (!size) return;
    ++plan->pieces;
    if (plan->count) {
        eg_upload_span *last = &plan->spans[plan->count - 1];
        if (last->offset + last->size == at && last->src + last->size == src) {
            last->size += size;
            return;
        }
    }
    if (plan->count == EG_UPLOAD_MAX) return; /* Caller falls back on excess pieces. */
    plan->spans[plan->count++] = (eg_upload_span){src, at, size};
}

static inline void eg_upload_copy(const eg_upload_plan *plan, uint8_t *out, uint32_t base, uint32_t *h)
{
    /* Zero denotes an unused stream. Word 7 alone is byte-addressed. */
    for (unsigned i = 6; i <= 12; ++i)
        if (h[i]) h[i] += i == 7 ? base : base / 4;
    for (unsigned i = 17; i <= 19; ++i)
        if (h[i]) h[i] += base / 4;
    for (unsigned i = 0; i < plan->count; ++i) {
        const eg_upload_span *span = &plan->spans[i];
        memcpy(out + span->offset, span->src, span->size);
    }
}
