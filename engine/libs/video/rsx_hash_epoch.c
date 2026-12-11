/* rsx_hash_epoch.c -- see rsx_hash_epoch.h. */
#include "rsx_hash_epoch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern uint8_t* vm_base;

rsx_he_ent g_rsx_he_tab[RSX_HE_SIZE];
uint32_t   g_rsx_he_epoch = 1u;
int        g_rsx_he_mode = -1;
uint32_t   g_rsx_he_min = RSX_HE_MIN;
uint64_t   g_rsx_he_calls, g_rsx_he_call_bytes, g_rsx_he_lookups, g_rsx_he_hits, g_rsx_he_hit_bytes, g_rsx_he_stores;

static uint32_t s_bumps[RSX_HE_REASONS];
static uint64_t s_mismatch;
static int      s_last_why = -1;
static const char* const s_why_name[RSX_HE_REASONS] = { "word", "sema", "flip", "publish", "split", "frame" };

int rsx_he_init(void)
{
    int m = __atomic_load_n(&g_rsx_he_mode, __ATOMIC_ACQUIRE);
    if (m >= 0) return m;
    const char* e = getenv("PS3RECOMP_ENG_HASH_EPOCH");
    m = e && *e ? atoi(e) : 0;
    if (m < 0 || m > 2) m = 0;
    { const char* n = getenv("PS3RECOMP_ENG_HASH_EPOCH_MIN"); if (n && *n) { long v = atol(n); g_rsx_he_min = v < 1 ? 1u : v > 65536 ? 65536u : (uint32_t)v; } }
    fprintf(stderr, "[rhash] epoch memo (PS3RECOMP_ENG_HASH_EPOCH): %s%s (spans of at least %u bytes; table %u entries)\n",
            m == 2 ? "CHECK (memo hits re-verified by hashing; the fresh hash is used)" : m ? "on" : "off", "", g_rsx_he_min, RSX_HE_SIZE);
    __atomic_store_n(&g_rsx_he_mode, m, __ATOMIC_RELEASE);
    return m;
}

void rsx_hash_epoch_bump_slow(int why)
{
    const int m = rsx_he_init();
    if (m <= 0) return;
    if ((unsigned)why >= RSX_HE_REASONS) why = RSX_HE_WORD;
    __atomic_add_fetch(&g_rsx_he_epoch, 1u, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&s_bumps[why], 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_last_why, why, __ATOMIC_RELAXED);
}

void rsx_he_note_mismatch(const void* p, uint64_t n, uint64_t seed, uint64_t memo, uint64_t fresh, uint32_t hits)
{
    (void)hits;
    const uint64_t k = ++s_mismatch;
    if (k <= 32u)
        fprintf(stderr, "[rhash] EPOCH MEMO MISMATCH #%llu: guest 0x%08X +%llu seed %016llX memo %016llX fresh %016llX "
                "(epoch %u, last bump: %s) -- bytes changed with no sync in between\n",
                (unsigned long long)k, (unsigned)((const uint8_t*)p - vm_base), (unsigned long long)n,
                (unsigned long long)seed, (unsigned long long)memo, (unsigned long long)fresh,
                g_rsx_he_epoch, s_last_why >= 0 ? s_why_name[s_last_why] : "none");
}

void rsx_he_report(const char* tag)
{
    if (g_rsx_he_mode <= 0) return;
    uint32_t b = 0; for (int i = 0; i < RSX_HE_REASONS; i++) b += __atomic_load_n(&s_bumps[i], __ATOMIC_RELAXED);
    fprintf(stderr, "[rhash] epoch memo totals (%s): mode %d, epochs %u, hash calls %llu (%llu KB), memo lookups %llu, hits %llu (%.1f%% of the calls), "
            "calls skipped %llu KB, mismatches %llu\n", tag ? tag : "", g_rsx_he_mode, (unsigned)b,
            (unsigned long long)g_rsx_he_calls, (unsigned long long)(g_rsx_he_call_bytes >> 10), (unsigned long long)g_rsx_he_lookups,
            (unsigned long long)g_rsx_he_hits, g_rsx_he_calls ? 100.0 * (double)g_rsx_he_hits / (double)g_rsx_he_calls : 0.0,
            (unsigned long long)(g_rsx_he_hit_bytes >> 10), (unsigned long long)s_mismatch);
}

static uint64_t he_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* The frame boundary is a sync point too (the flip word moved the epoch
 * already; this covers an engine that presents without one). Every 10 s: the
 * stats line. */
void rsx_he_frame(uint32_t frame)
{
    const int m = g_rsx_he_mode;
    if (m <= 0) return;
    rsx_hash_epoch_bump(RSX_HE_FRAME);
    static uint64_t t0, l0, h0, b0, s0; static uint32_t f0; static uint32_t bk0[RSX_HE_REASONS];
    const uint64_t now = he_ms();
    if (!t0) { t0 = now; f0 = frame; return; }
    if (now - t0 < 10000u) return;
    uint32_t bk[RSX_HE_REASONS], dtot = 0;
    char bs[160]; bs[0] = 0;
    for (int i = 0; i < RSX_HE_REASONS; i++) {
        bk[i] = __atomic_load_n(&s_bumps[i], __ATOMIC_RELAXED);
        const uint32_t d = bk[i] - bk0[i]; dtot += d;
        char one[32]; snprintf(one, sizeof one, "%s%s %u", i ? ", " : "", s_why_name[i], d); strncat(bs, one, sizeof bs - strlen(bs) - 1);
        bk0[i] = bk[i];
    }
    const uint64_t dl = g_rsx_he_lookups - l0, dh = g_rsx_he_hits - h0, db = g_rsx_he_hit_bytes - b0, ds = g_rsx_he_stores - s0;
    const uint32_t df = frame - f0 ? frame - f0 : 1u;
    fprintf(stderr, "[rhash] epoch memo %s: %u frames in %llu ms; epochs %u (%.1f/frame: %s); span lookups %llu, memo hits %llu (%.1f%%), "
            "stores %llu, bytes not hashed %llu KB (%.0f KB/frame); mismatches %llu\n",
            m == 2 ? "CHECK" : "on", (unsigned)df, (unsigned long long)(now - t0), (unsigned)dtot, (double)dtot / df, bs,
            (unsigned long long)dl, (unsigned long long)dh, dl ? 100.0 * (double)dh / (double)dl : 0.0,
            (unsigned long long)ds, (unsigned long long)(db >> 10), (double)(db >> 10) / df, (unsigned long long)s_mismatch);
    t0 = now; f0 = frame; l0 = g_rsx_he_lookups; h0 = g_rsx_he_hits; b0 = g_rsx_he_hit_bytes; s0 = g_rsx_he_stores;
}
