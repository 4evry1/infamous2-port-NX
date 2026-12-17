/* edge223_memo.h: an exact, input-keyed memo of two pure local-store stages of the Edge Geometry job (image 223),
 * 0x4448 vertex decompression (edge_dec_core) and 0xC7B8 index decompression (edge_idx_core), included by edge223_native.c.
 * (2026-11-27, edge-views; design and proofs: codex-work/2026-11-27/edge-views/RESULT.md)
 *
 * Why: both stages read the mesh's compressed streams, which are static game data, so the same mesh is decompressed again and again
 * (99.5 % of the segments in the two recordings had inputs byte-identical to an earlier segment). Each stage is a pure function of
 * a few registers and of the local-store bytes it reads: it issues no channel or MFC operation. A hit therefore changes neither the
 * DMA commands nor their order; it writes the same bytes the stage would have written.
 *
 * Exactness (what makes a hit equal to a run of the stage):
 *   - The KEY is every register value and every local-store byte the stage's result depends on. The stage builds it after all its
 *     guards (shape, overlap, tables, FPCR), so a hit is taken only where the native would have run. A key is a list of words
 *     (register values, and values read from the store) and a list of spans (address, length, bytes). The address of every span is
 *     part of the key.
 *   - A hit needs a FULL compare of the stored key against the live store; the 64-bit hash only chooses the entry. A hash
 *     collision therefore cannot produce a wrong hit.
 *   - The ENTRY holds the final bytes of every local-store extent the stage writes (the stage's own loops write every byte of each
 *     extent), and nothing else. Bytes the stage leaves alone are left alone on a hit. Registers: the stage changes none (an
 *     insertion is refused if a register differs after the run), so a hit writes none. The stack frame the stage spills its
 *     callee-saved registers to depends on registers outside the key: the stage code does those stores itself on a hit as on a run.
 *   - The extent list of the entry must equal the one the live call computes (checked on a hit).
 *   - Entries are immutable once published; they are replaced, never changed.
 *
 * Shared table, 4 cores: set associative (sets x EM_WAYS), one 64-bit tag per way (0 = empty) and one state word per way:
 * bit 31 = being written, low bits = readers. A reader increments the count by compare-and-swap when the bit is clear and decrements
 * (release) when done; a writer takes a way only by compare-and-swap 0 -> being-written, so it never touches an entry a reader holds.
 * A reader that finds the way busy treats it as a miss; a writer that finds every way busy drops the insertion. Neither ever waits.
 * Memory is bounded per set (budget / sets); an insertion that does not fit evicts the least recently used ways of its set.
 *
 * PS3_EDGE_DEC_MEMO: 0 = off (the stages as before), 1 = memo on, 2 = check (look up, also run the stage, compare the entry's
 * extents with the stage's result byte for byte, use the stage's result), 3 = probe (key and counters only: the stage always runs,
 * the table keeps tags only). PS3_EDGE_DEC_MEMO_MB: table budget in MB (default 24). One line on stderr every ~10 s: [edge-memo].
 *
 * Time: __rdtsc() (cntpct_el0 on aarch64: edge_simde.h; never cntvct_el0 or a pm*_el0 register). */
#ifndef EDGE223_MEMO_H
#define EDGE223_MEMO_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#ifndef EM_LS_SIZE
#  ifdef SPU_LS_SIZE
#    define EM_LS_SIZE SPU_LS_SIZE
#  else
#    define EM_LS_SIZE 0x40000u
#  endif
#endif
#ifndef EM_TICKS
#  define EM_TICKS() em_clock_ns()
#endif

#ifndef EM_MUT
#  define EM_MUT 0                            /* mutants of the memo for the proofs (-DEM_MUT=n); 0 in every real build */
#endif
#define EM_M(n) (EM_MUT == (n))
#define EM_WRITING 0x80000000u
#define EM_MAX_WORDS 32
#define EM_MAX_SPANS 8
#define EM_MAX_EXT 8
#define EM_MAX_PROT 32
#define EM_AUX_MAX 32
#define EM_MAX_KEY (48u << 10)               /* key blob bytes */
#define EM_MAX_ENTRY (128u << 10)            /* key blob + extent blob */
#define EM_WAYS 32
#define EM_MAX_SLOTS 64                      /* per-thread statistics slots */
#define EM_SET_BYTES (384u << 10)            /* default budget of one set */

enum { EM_DEC = 0, EM_IDX = 1, EM_KINDS = 2 };
enum { EM_NONE = 0, EM_HIT = 1, EM_MISS = 2, EM_CHECK = 3 };
enum { EM_DMA_VALIDATE = 4 };
enum { EM_INS_OK = 0, EM_INS_DUP, EM_INS_BUSY, EM_INS_FULL, EM_INS_BIG, EM_INS_NOMEM };

typedef struct { uint32_t addr, len; } EmRange;
typedef struct EmDmaKey { uint32_t ea, base_ea, size; uint64_t stamp; } EmDmaKey;
#ifndef EM_RESOLVE_DMA
#define EM_RESOLVE_DMA(ls, gpr, a, n, key) (0)
#endif
typedef int (*EmCore)(void* gpr, uint8_t* ls);

typedef struct EmCall {
    uint32_t kind, nw, ns, ne, np;
    uint32_t w[EM_MAX_WORDS];
    EmRange s[EM_MAX_SPANS];                 /* key spans: bytes of the store the result depends on */
    uint8_t stag[EM_MAX_SPANS];              /* diagnostics: 0 = the mesh's own data, 1.. = bytes the job left in the store */
    EmRange e[EM_MAX_EXT];                   /* extents the stage writes (final bytes are the entry) */
    EmRange p[EM_MAX_PROT];                  /* test only: the store bytes the value words were read from */
    EmRange wr[EM_MAX_EXT];                  /* test only: bytes the stage writes that are not entry extents (the hit's pre step writes them) */
    uint32_t nwr;
    uint8_t aux[EM_AUX_MAX]; uint32_t naux;  /* a few bytes the stage hands the hit's pre step (stored in the entry, filled while the stage runs) */
    int (*pre)(const struct EmCall* c, uint8_t* ls, const uint8_t* aux, uint32_t naux);   /* the hit's pre step (before the extents are written), or 0; returns 0 if it cannot do its work (nothing written) */
    EmRange hr[4]; uint32_t nhr;             /* the store bytes the pre step reads beyond the key's spans (check mode copies them with the key spans) */
    uint32_t u[12];                          /* parameters of the pre step */
    uint64_t h;
    uint32_t klen, elen;
    int state;
    struct EmSlot* pin;
    uint64_t t0, t1;
    EmCore core;                             /* test only: the stage itself */
    void* gpr;
    uint32_t sp, kerr;
    const EmDmaKey* dma_keys;                /* used only during em_enter */
    uint32_t dma_audit_bytes;
} EmCall;

typedef struct EmSlot {
    uint32_t st;                             /* atomic: bit 31 being written, low bits readers */
    uint32_t tick;                           /* atomic: last use (epoch) */
    uint32_t klen, elen, cap;                /* under a pin / the write bit */
    uint8_t* blob;                           /* key blob, then extent blob */
} EmSlot;

/* ------------------------------------------------------------------------------------------------ statistics */
enum { ES_LOOKUPS, ES_HITS, ES_MISSES, ES_UNCACHEABLE, ES_INSERTS, ES_DROPPED, ES_DUP, ES_REGREFUSED, ES_CHK, ES_CHKDIFF, ES_CHKREG,
       ES_HASHED, ES_COMPARED, ES_COPIED_HIT, ES_COPIED_MISS, ES_T_HIT, ES_T_MISS, ES_T_INS, ES_T_CORE_MISS, ES_T_CORE_CHK, ES_T_APPLY, ES_T_KEY, ES_T_UNC, ES_REFUSED,
       ES_DMA_NO_KEY, ES_DMA_INPUT_DIFF, ES_DMA_CHECK_DROPPED, ES_N };
#define EM_UNC_N 14
typedef struct { uint64_t v[EM_KINDS][ES_N]; uint64_t unc[EM_KINDS][EM_UNC_N]; } __attribute__((aligned(128))) EmTS;

typedef struct {
    uint8_t* key;                            /* the key blob of the call being run (miss path) */
    uint8_t* scratch;                        /* check mode: a copy of the stage's inputs, the hit applied to it, compared with the real store after the stage */
    int scratch_ok;                          /* 0 no hit applied, 1 applied, 2 the pre step refused */
    uint8_t gpr[2048];                       /* the registers before the stage */
} EmBuf;

static struct {
    int mode, ready;
    uint32_t sets, set_mask, ways;
    uint32_t set_budget;
    uint64_t budget;
    uint64_t* tags;
    EmSlot* slots;
    uint32_t* set_bytes;
    uint32_t epoch;
    uint64_t entries, bytes, evictions;      /* atomics */
    uint64_t start_ns, start_ticks;
    uint64_t next_ns;                        /* the next report, atomic */
    int test;
} g_em;
static EmTS g_em_ts[EM_MAX_SLOTS];
static int g_em_nts;
static _Thread_local EmTS* t_em_ts;
static _Thread_local EmBuf* t_em_buf;
static _Thread_local int t_em_off;           /* tests: run the stage without the memo */
static _Thread_local unsigned long long t_em_n;

#define EM_LIKELY(x) __builtin_expect(!!(x), 1)
#define EM_UNLIKELY(x) __builtin_expect(!!(x), 0)
static inline uint64_t em_clock_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static inline int em_mode(void) { return __atomic_load_n(&g_em.mode, __ATOMIC_RELAXED); }
static inline uint32_t em_rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void em_wr32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }
#define EM_ADD(ts, k, i, n) __atomic_store_n(&(ts)->v[k][i], __atomic_load_n(&(ts)->v[k][i], __ATOMIC_RELAXED) + (uint64_t)(n), __ATOMIC_RELAXED)

static EmTS* em_ts(void)
{
    if (EM_UNLIKELY(!t_em_ts)) {
        const int s = __atomic_fetch_add(&g_em_nts, 1, __ATOMIC_RELAXED);
        t_em_ts = &g_em_ts[s < EM_MAX_SLOTS ? s : EM_MAX_SLOTS - 1];
    }
    return t_em_ts;
}
static pthread_key_t g_em_pkey;
static pthread_once_t g_em_once = PTHREAD_ONCE_INIT;
static void em_buf_free(void* p) { EmBuf* b = (EmBuf*)p; if (b) { free(b->key); free(b->scratch); free(b); } }
static void em_pkey_init(void) { pthread_key_create(&g_em_pkey, em_buf_free); }
static EmBuf* em_buf(void)
{
    if (EM_UNLIKELY(!t_em_buf)) {
        EmBuf* b = (EmBuf*)calloc(1, sizeof *b);
        if (b) { b->key = (uint8_t*)malloc(EM_MAX_KEY + 64); if (!b->key) { free(b); b = 0; } }
        if (b) { pthread_once(&g_em_once, em_pkey_init); pthread_setspecific(g_em_pkey, b); }      /* freed when the thread ends */
        t_em_buf = b;
    }
    return t_em_buf;
}

/* ------------------------------------------------------------------------------------------------ hash (multiply / rotate lanes) */
#define EM_P1 0x9E3779B185EBCA87ull
#define EM_P2 0xC2B2AE3D27D4EB4Full
#define EM_P3 0x165667B19E3779F9ull
static inline uint64_t em_rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
static inline uint64_t em_rd64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline uint64_t em_mix(uint64_t h, uint64_t v) { h ^= v * EM_P2; h = em_rotl(h, 29) * EM_P1; return h + EM_P3; }
static uint64_t em_hash_bytes(uint64_t h, const uint8_t* p, size_t n)
{
    uint64_t a0 = h ^ EM_P1, a1 = h + EM_P2, a2 = h, a3 = h - EM_P1;
    const size_t n0 = n;
    while (n >= 32) {
        a0 = em_rotl(a0 + em_rd64(p) * EM_P2, 31) * EM_P1;
        a1 = em_rotl(a1 + em_rd64(p + 8) * EM_P2, 31) * EM_P1;
        a2 = em_rotl(a2 + em_rd64(p + 16) * EM_P2, 31) * EM_P1;
        a3 = em_rotl(a3 + em_rd64(p + 24) * EM_P2, 31) * EM_P1;
        p += 32; n -= 32;
    }
    uint64_t r = em_rotl(a0, 1) + em_rotl(a1, 7) + em_rotl(a2, 12) + em_rotl(a3, 18) + n0;
    while (n >= 8) { r ^= em_rotl(em_rd64(p) * EM_P2, 31) * EM_P1; r = em_rotl(r, 27) * EM_P1 + EM_P3; p += 8; n -= 8; }
    while (n) { r ^= (uint64_t)*p * EM_P3; r = em_rotl(r, 11) * EM_P1; p++; n--; }
    r ^= r >> 33; r *= EM_P2; r ^= r >> 29; r *= EM_P3; r ^= r >> 32;
    return r;
}

/* ------------------------------------------------------------------------------------------------ key building */
static inline void em_begin_call(EmCall* c, uint32_t kind)
{
    c->kind = kind; c->nw = c->ns = c->ne = c->np = c->nwr = c->naux = c->nhr = 0; c->state = EM_NONE; c->pin = 0; c->kerr = 0; c->pre = 0;
    c->t0 = EM_TICKS();                      /* the memo's clock starts with the key: its cost is part of every call it is built for */
    c->core = 0; c->gpr = 0; c->sp = 0; c->dma_keys = NULL; c->dma_audit_bytes = 0;
}
static inline void em_w(EmCall* c, uint32_t v) { if (EM_LIKELY(c->nw < EM_MAX_WORDS)) c->w[c->nw++] = v; else c->kerr = 1; }
/* why a call is not cached (the first cause is kept; 1 = more words, spans or extents than the key holds, 8 = a bound or the size of the entry, 2.. = the stage's own) */
static inline void em_nocache(EmCall* c, uint32_t why) { if (!c->kerr) c->kerr = why; }
/* a word read from the store at src (len bytes; the test keeps those bytes out of its randomisation) */
static inline void em_prot(EmCall* c, uint32_t addr, uint32_t len)
{
    if (!len) return;
    const uint32_t lo = addr & ~15u, hi = (addr + len + 15) & ~15u;        /* whole quadwords: the stage reads them through quad loads and rotates */
    if (c->np < EM_MAX_PROT) { c->p[c->np].addr = lo; c->p[c->np].len = hi - lo; c->np++; } else c->kerr = 1;
}
static inline void em_wv(EmCall* c, uint32_t v, uint32_t src, uint32_t len) { em_w(c, v); em_prot(c, src, len); }
static inline void em_span_t(EmCall* c, uint32_t addr, uint32_t len, uint8_t tag)
{
    if (!len) return;
    if (EM_M(1) && len > 1) len--;
    if (EM_LIKELY(c->ns < EM_MAX_SPANS)) { c->s[c->ns].addr = addr; c->s[c->ns].len = len; c->stag[c->ns] = tag; c->ns++; } else c->kerr = 1;
}
static inline void em_span(EmCall* c, uint32_t addr, uint32_t len) { em_span_t(c, addr, len, 0); }
static inline void em_wr(EmCall* c, uint32_t addr, uint32_t len)
{
    if (!len) return;
    if (EM_LIKELY(c->nwr < EM_MAX_EXT)) { c->wr[c->nwr].addr = addr; c->wr[c->nwr].len = len; c->nwr++; } else c->kerr = 1;
}
static inline void em_hr(EmCall* c, uint32_t addr, uint32_t len)
{
    if (!len) return;
    if (EM_LIKELY(c->nhr < 4)) { c->hr[c->nhr].addr = addr; c->hr[c->nhr].len = len; c->nhr++; } else c->kerr = 1;
}
static inline void em_ext(EmCall* c, uint32_t addr, uint32_t len)
{
    if (!len) return;
    if (EM_LIKELY(c->ne < EM_MAX_EXT)) { c->e[c->ne].addr = addr; c->e[c->ne].len = len; c->ne++; } else c->kerr = 1;
}
#define EM_DMA_KEY_BYTES 20
static void em_write_dma_key(uint8_t* out, const EmDmaKey* key)
{
    em_wr32(out, key->ea);
    em_wr32(out + 4, key->base_ea);
    em_wr32(out + 8, key->size);
    memcpy(out + 12, &key->stamp, sizeof key->stamp);
}
static uint32_t em_key_kind(const EmCall* c)
{
    return c->kind + (c->dma_keys ? EM_KINDS : 0);
}

/* sizes, bounds, hash; 0 = this call cannot be cached (the stage then simply runs) */
static int em_finish(EmCall* c, const uint8_t* ls)
{
    if (c->kerr) return 0;
    uint64_t kl = 4 + 4 + 4ull * c->nw + 4, el = 4;
    for (uint32_t i = 0; i < c->ns; i++) {
        if ((uint64_t)c->s[i].addr + c->s[i].len > EM_LS_SIZE) { c->kerr = 8; return 0; }
        kl += 8 + c->s[i].len;
        if (c->dma_keys) kl += 4 + (c->dma_keys[i].ea ? EM_DMA_KEY_BYTES : 0);
    }
    for (uint32_t i = 0; i < c->ne; i++) {
        if ((uint64_t)c->e[i].addr + c->e[i].len > EM_LS_SIZE) { c->kerr = 8; return 0; }
        el += 8 + c->e[i].len;
    }
    for (uint32_t i = 0; i < c->nhr; i++) if ((uint64_t)c->hr[i].addr + c->hr[i].len > EM_LS_SIZE) { c->kerr = 8; return 0; }
    if (c->dma_keys)
        for (uint32_t i = 0; i < c->nwr; i++)
            if ((uint64_t)c->wr[i].addr + c->wr[i].len > EM_LS_SIZE) { c->kerr = 8; return 0; }
    if (kl > EM_MAX_KEY || kl + el > EM_MAX_ENTRY) { c->kerr = 8; return 0; }
    c->klen = (uint32_t)kl; c->elen = (uint32_t)el;
    uint64_t h = em_mix(EM_P1, em_key_kind(c));
    h = em_hash_bytes(h, (const uint8_t*)c->w, 4ull * c->nw);
    h = em_mix(h, ((uint64_t)c->nw << 32) | c->ns);
    for (uint32_t i = 0; i < c->ns; i++) {
        h = em_mix(h, ((uint64_t)c->s[i].addr << 32) | c->s[i].len);
        const EmDmaKey* dma = c->dma_keys ? &c->dma_keys[i] : NULL;
        if (c->dma_keys) h = em_mix(h, dma->ea != 0);
        if (dma && dma->ea) {
            c->dma_audit_bytes += c->s[i].len;
            uint8_t encoded[EM_DMA_KEY_BYTES];
            em_write_dma_key(encoded, dma);
            h = em_hash_bytes(h, encoded, sizeof encoded);
        } else {
            h = em_hash_bytes(h, ls + c->s[i].addr, c->s[i].len);
        }
    }
    c->h = h ? h : 1;
    return 1;
}
/* Mode 4 inserts a stamp marker and tuple before each stamped span's audit bytes. */
static uint32_t em_serialize_key(const EmCall* c, const uint8_t* ls, uint8_t* out)
{
    uint8_t* o = out;
    em_wr32(o, em_key_kind(c)); o += 4;
    em_wr32(o, c->nw); o += 4;
    memcpy(o, c->w, 4ull * c->nw); o += 4ull * c->nw;
    em_wr32(o, c->ns); o += 4;
    for (uint32_t i = 0; i < c->ns; i++) {
        em_wr32(o, c->s[i].addr); em_wr32(o + 4, c->s[i].len); o += 8;
        if (c->dma_keys) {
            const EmDmaKey* dma = &c->dma_keys[i];
            em_wr32(o, dma->ea != 0); o += 4;
            if (dma->ea) { em_write_dma_key(o, dma); o += EM_DMA_KEY_BYTES; }
        }
        memcpy(o, ls + c->s[i].addr, c->s[i].len); o += c->s[i].len;
    }
    return (uint32_t)(o - out);
}
/* With audit set, also compare the saved raw bytes of each stamped span. */
static int em_key_compare(const uint8_t* b, const EmCall* c, const uint8_t* ls, int audit)
{
    if ((!EM_M(20) && em_rd32(b) != em_key_kind(c)) || em_rd32(b + 4) != c->nw) return 0;
    b += 8;
    if (memcmp(b, c->w, 4ull * c->nw)) return 0;
    b += 4ull * c->nw;
    if (em_rd32(b) != c->ns) return 0;
    b += 4;
    for (uint32_t i = 0; i < c->ns; i++) {
        if (em_rd32(b) != c->s[i].addr || em_rd32(b + 4) != c->s[i].len) return 0;
        b += 8;
        int stamped = 0;
        if (c->dma_keys) {
            const EmDmaKey* dma = &c->dma_keys[i];
            stamped = dma->ea != 0;
            if (em_rd32(b) != (uint32_t)stamped) return 0;
            b += 4;
            if (stamped) {
                uint8_t encoded[EM_DMA_KEY_BYTES];
                em_write_dma_key(encoded, dma);
                if (memcmp(b, encoded, sizeof encoded)) return 0;
                b += sizeof encoded;
            }
        }
        if ((!stamped || audit) && memcmp(b, ls + c->s[i].addr, c->s[i].len)) return 0;
        b += c->s[i].len;
    }
    return 1;
}
static int em_key_eq(const uint8_t* b, const EmCall* c, const uint8_t* ls)
{
    return em_key_compare(b, c, ls, 0);
}
/* the stored extent list against the live call's */
static int em_ext_list_eq(const uint8_t* b, const EmCall* c)
{
    if (em_rd32(b) != c->ne) return 0;
    b += 4;
    for (uint32_t i = 0; i < c->ne; i++) {
        if (em_rd32(b) != c->e[i].addr || em_rd32(b + 4) != c->e[i].len) return 0;
        b += 8 + c->e[i].len;
    }
    return 1;
}

/* ------------------------------------------------------------------------------------------------ the table */
static int em_configure_ex(int mode, uint64_t budget, uint32_t sets, uint32_t ways)
{
    if (mode <= 0) { __atomic_store_n(&g_em.mode, 0, __ATOMIC_RELAXED); return 0; }
    if (g_em.ready) { __atomic_store_n(&g_em.mode, mode, __ATOMIC_RELAXED); return 1; }
    if (!sets) { sets = 1; while ((uint64_t)sets * EM_SET_BYTES < budget && sets < 4096) sets <<= 1; }
    if (!ways) ways = EM_WAYS;
    if (ways > 32) ways = 32;
    g_em.sets = sets; g_em.set_mask = sets - 1; g_em.ways = ways; g_em.budget = budget; g_em.set_budget = (uint32_t)(budget / sets);
    g_em.tags = (uint64_t*)calloc((size_t)sets * ways, sizeof(uint64_t));
    g_em.slots = (EmSlot*)calloc((size_t)sets * ways, sizeof(EmSlot));
    g_em.set_bytes = (uint32_t*)calloc(sets, sizeof(uint32_t));
    if (!g_em.tags || !g_em.slots || !g_em.set_bytes) { free(g_em.tags); free(g_em.slots); free(g_em.set_bytes); g_em.tags = 0; g_em.slots = 0; g_em.set_bytes = 0; return 0; }
    g_em.start_ns = em_clock_ns(); g_em.start_ticks = EM_TICKS();
    g_em.next_ns = g_em.start_ns + 10000000000ull;
    g_em.ready = 1;
    __atomic_store_n(&g_em.mode, mode, __ATOMIC_RELEASE);
    return 1;
}
static inline uint32_t em_set_of(uint64_t h) { return (uint32_t)(h >> 20) & g_em.set_mask; }

/* a held entry whose key equals the live call's, or 0. The entry stays pinned. */
static EmSlot* em_find_pin(const EmCall* c, const uint8_t* ls)
{
    const uint32_t base = em_set_of(c->h) * g_em.ways;
    for (uint32_t w = 0; w < g_em.ways; w++) {
        if (__atomic_load_n(&g_em.tags[base + w], __ATOMIC_RELAXED) != c->h) continue;
        EmSlot* s = &g_em.slots[base + w];
        uint32_t x = __atomic_load_n(&s->st, __ATOMIC_RELAXED);
        int pinned = 0;
        while (!(x & EM_WRITING)) {
            if (__atomic_compare_exchange_n(&s->st, &x, x + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) { pinned = 1; break; }
        }
        if (!pinned) continue;
        if (__atomic_load_n(&g_em.tags[base + w], __ATOMIC_RELAXED) == c->h && s->klen == c->klen && s->elen == c->elen &&
            (EM_M(18) || em_key_eq(s->blob, c, ls)) && (EM_M(19) || em_ext_list_eq(s->blob + s->klen, c)))
            return s;
        __atomic_fetch_sub(&s->st, 1, __ATOMIC_RELEASE);
    }
    return 0;
}
static inline void em_unpin(EmSlot* s) { __atomic_fetch_sub(&s->st, 1, __ATOMIC_RELEASE); }

/* the slot's entry is gone (the write bit is held) */
static void em_evict_locked(EmSlot* s, uint32_t idx, uint32_t set)
{
    __atomic_store_n(&g_em.tags[idx], 0, __ATOMIC_RELAXED);
    if (s->cap) {
        __atomic_fetch_sub(&g_em.set_bytes[set], s->cap, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&g_em.bytes, s->cap, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&g_em.entries, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_em.evictions, 1, __ATOMIC_RELAXED);
    }
    free(s->blob);
    s->blob = 0; s->cap = s->klen = s->elen = 0;
}
/* take the write bit of the best way of the set that is not in *skip and not busy: an empty one if there is one (unless
 * nonempty_only), else the least recently used; every way tried is added to *skip. Returns the way, or -1. */
static int em_lock_way(uint32_t base, uint32_t* skip, int nonempty_only)
{
    for (uint32_t tries = 0; tries < g_em.ways; tries++) {
        int best = -1; uint32_t bt = 0;
        for (uint32_t w = 0; w < g_em.ways; w++) {
            if (*skip >> w & 1) continue;
            EmSlot* s = &g_em.slots[base + w];
            if (__atomic_load_n(&s->st, __ATOMIC_RELAXED) != 0) continue;
            const uint64_t tag = __atomic_load_n(&g_em.tags[base + w], __ATOMIC_RELAXED);
            if (!tag) { if (nonempty_only) continue; best = (int)w; break; }
            const uint32_t t = __atomic_load_n(&s->tick, __ATOMIC_RELAXED);
            if (best < 0 || (int32_t)(t - bt) < 0) { best = (int)w; bt = t; }
        }
        if (best < 0) return -1;
        *skip |= 1u << best;
        uint32_t z = 0;
        if (EM_M(24)) return best;
        if (__atomic_compare_exchange_n(&g_em.slots[base + best].st, &z, EM_WRITING, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return best;
    }
    return -1;
}
/* publish an entry for call c: keyblob = the key bytes as the call found them, the extents are read from ls (after the stage).
 * probe: no bytes are kept, only the tag and the size the entry would have. */
static int em_insert(const EmCall* c, const uint8_t* keyblob, const uint8_t* ls, int probe)
{
    const uint32_t need = c->klen + c->elen + 4 + c->naux;
    if (need > g_em.set_budget / 2) return EM_INS_BIG;
    const uint32_t set = em_set_of(c->h), base = set * g_em.ways;
    for (uint32_t w = 0; w < g_em.ways; w++)
        if (__atomic_load_n(&g_em.tags[base + w], __ATOMIC_RELAXED) == c->h) return EM_INS_DUP;
    uint32_t skip = 0;
    const int v = em_lock_way(base, &skip, 0);
    if (v < 0) return EM_INS_BUSY;
    EmSlot* s = &g_em.slots[base + v];
    const uint32_t idx = base + v;
    /* another thread may have published the same key since the scan above */
    for (uint32_t w = 0; w < g_em.ways; w++)
        if (w != (uint32_t)v && __atomic_load_n(&g_em.tags[base + w], __ATOMIC_RELAXED) == c->h) { __atomic_store_n(&s->st, 0, __ATOMIC_RELEASE); return EM_INS_DUP; }
    if (__atomic_load_n(&g_em.tags[idx], __ATOMIC_RELAXED)) em_evict_locked(s, idx, set);
    /* room: evict the least recently used other ways of the set until the new entry fits */
    int ok = 1;
    while (!EM_M(23) && (uint64_t)__atomic_load_n(&g_em.set_bytes[set], __ATOMIC_RELAXED) + need > g_em.set_budget) {
        const int v2 = em_lock_way(base, &skip, 1);
        if (v2 < 0) { ok = 0; break; }
        EmSlot* s2 = &g_em.slots[base + v2];
        if (__atomic_load_n(&g_em.tags[base + v2], __ATOMIC_RELAXED)) em_evict_locked(s2, base + v2, set);
        __atomic_store_n(&s2->st, 0, __ATOMIC_RELEASE);
    }
    uint8_t* blob = 0;
    if (ok && !probe) { blob = (uint8_t*)malloc(need); if (!blob) ok = 0; }
    if (ok) {
        const uint32_t old = __atomic_fetch_add(&g_em.set_bytes[set], need, __ATOMIC_RELAXED);
        if (!EM_M(23) && (uint64_t)old + need > g_em.set_budget) { __atomic_fetch_sub(&g_em.set_bytes[set], need, __ATOMIC_RELAXED); ok = 0; }
    }
    if (!ok) { free(blob); __atomic_store_n(&s->st, 0, __ATOMIC_RELEASE); return EM_INS_FULL; }
    if (!probe) {
        memcpy(blob, keyblob, c->klen);
        uint8_t* o = blob + c->klen;
        em_wr32(o, c->ne); o += 4;
        for (uint32_t i = 0; i < c->ne; i++) {
            em_wr32(o, c->e[i].addr); em_wr32(o + 4, c->e[i].len); o += 8;
            memcpy(o, ls + c->e[i].addr, c->e[i].len); o += c->e[i].len;
        }
        em_wr32(o, c->naux); o += 4;
        memcpy(o, c->aux, c->naux);
    }
    s->blob = blob; s->klen = c->klen; s->elen = c->elen; s->cap = need;
    __atomic_fetch_add(&g_em.bytes, need, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_em.entries, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s->tick, __atomic_fetch_add(&g_em.epoch, 1, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    __atomic_store_n(&g_em.tags[idx], c->h, __ATOMIC_RELAXED);
    __atomic_store_n(&s->st, 0, __ATOMIC_RELEASE);
    return EM_INS_OK;
}
/* probe: is the tag present (no entry bytes are kept) */
static int em_probe_find(const EmCall* c)
{
    const uint32_t base = em_set_of(c->h) * g_em.ways;
    for (uint32_t w = 0; w < g_em.ways; w++)
        if (__atomic_load_n(&g_em.tags[base + w], __ATOMIC_RELAXED) == c->h) {
            __atomic_store_n(&g_em.slots[base + w].tick, __atomic_load_n(&g_em.epoch, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
            return 1;
        }
    return 0;
}

/* ------------------------------------------------------------------------------------------------ report */
static void em_report(int final)
{
    if (!g_em.ready) return;
    static uint64_t prev[EM_KINDS][ES_N];
    static uint64_t prev_ns;
    static int busy;
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) return;
    uint64_t cur[EM_KINDS][ES_N];
    memset(cur, 0, sizeof cur);
    const int nts = __atomic_load_n(&g_em_nts, __ATOMIC_RELAXED) < EM_MAX_SLOTS ? __atomic_load_n(&g_em_nts, __ATOMIC_RELAXED) : EM_MAX_SLOTS;
    for (int t = 0; t < nts; t++)
        for (int k = 0; k < EM_KINDS; k++)
            for (int i = 0; i < ES_N; i++) cur[k][i] += __atomic_load_n(&g_em_ts[t].v[k][i], __ATOMIC_RELAXED);
    const uint64_t now = em_clock_ns(), tk = EM_TICKS();
    const double secs = (now - (prev_ns ? prev_ns : g_em.start_ns)) / 1e9;
    const double tps = (double)(tk - g_em.start_ticks) / ((now - g_em.start_ns) / 1e9 + 1e-9);   /* ticks per second since the start */
    char buf[2200];
    int n = snprintf(buf, sizeof buf, "[edge-memo] mode %d%s %.1f s: table %llu entries %.1f of %.0f MB (evicted %llu)",
                     em_mode(), final ? " final" : "", secs, (unsigned long long)__atomic_load_n(&g_em.entries, __ATOMIC_RELAXED),
                     __atomic_load_n(&g_em.bytes, __ATOMIC_RELAXED) / 1048576.0, g_em.budget / 1048576.0,
                     (unsigned long long)__atomic_load_n(&g_em.evictions, __ATOMIC_RELAXED));
    static const char* const kn[EM_KINDS] = { "dec", "idx" };
    for (int k = 0; k < EM_KINDS && n > 0 && n < (int)sizeof buf - 400; k++) {
        uint64_t d[ES_N];
        for (int i = 0; i < ES_N; i++) d[i] = cur[k][i] - prev[k][i];
        const double hit_us = d[ES_HITS] ? d[ES_T_HIT] / tps * 1e6 / d[ES_HITS] : 0.0;
        const double ovh_us = d[ES_MISSES] ? (d[ES_T_MISS] + d[ES_T_INS]) / tps * 1e6 / d[ES_MISSES] : 0.0;
        const double core_us = d[ES_MISSES] ? d[ES_T_CORE_MISS] / tps * 1e6 / d[ES_MISSES] : 0.0;
        const double chk_us = d[ES_CHK] ? d[ES_T_CORE_CHK] / tps * 1e6 / d[ES_CHK] : 0.0;
        n += snprintf(buf + n, sizeof buf - n,
                      " | %s: lookups %llu hits %llu (%.1f%%) misses %llu uncacheable %llu inserts %llu (dup %llu dropped %llu regrefused %llu), "
                      "bytes hashed %llu compared %llu copied hit %llu miss %llu, us per hit %.2f (key build, lookup, hash, compare; mode 1 adds the writes), "
                      "per miss (key build, lookup, key copy, insertion; the stage's own run not in it) %.2f, core run on a miss %.2f, key build %.2f a call, %.2f a call that was not cacheable, refused %llu",
                      kn[k], (unsigned long long)d[ES_LOOKUPS], (unsigned long long)d[ES_HITS], d[ES_LOOKUPS] ? 100.0 * d[ES_HITS] / d[ES_LOOKUPS] : 0.0,
                      (unsigned long long)d[ES_MISSES], (unsigned long long)d[ES_UNCACHEABLE], (unsigned long long)d[ES_INSERTS],
                      (unsigned long long)d[ES_DUP], (unsigned long long)d[ES_DROPPED], (unsigned long long)d[ES_REGREFUSED],
                      (unsigned long long)d[ES_HASHED], (unsigned long long)d[ES_COMPARED], (unsigned long long)d[ES_COPIED_HIT],
                      (unsigned long long)d[ES_COPIED_MISS], hit_us, ovh_us, core_us,
                      (d[ES_LOOKUPS] + d[ES_UNCACHEABLE]) ? d[ES_T_KEY] / tps * 1e6 / (d[ES_LOOKUPS] + d[ES_UNCACHEABLE]) : 0.0,
                      d[ES_UNCACHEABLE] ? d[ES_T_UNC] / tps * 1e6 / d[ES_UNCACHEABLE] : 0.0, (unsigned long long)d[ES_REFUSED]);
        if (d[ES_UNCACHEABLE] && n > 0 && n < (int)sizeof buf - 300) {
            n += snprintf(buf + n, sizeof buf - n, " [uncacheable by cause");
            for (int w = 1; w < EM_UNC_N; w++) {
                uint64_t u = 0;
                for (int t = 0; t < nts; t++) u += __atomic_load_n(&g_em_ts[t].unc[k][w], __ATOMIC_RELAXED);
                if (u) n += snprintf(buf + n, sizeof buf - n, " %d:%llu", w, (unsigned long long)u);
            }
            n += snprintf(buf + n, sizeof buf - n, " (cumulative)]");
        }
        if (em_mode() == 2 && n > 0 && n < (int)sizeof buf - 200)
            n += snprintf(buf + n, sizeof buf - n, ", check: compared %llu differ %llu (registers %llu), core run on hit %.2f us, the hit's writes on a scratch store %.2f us (so a mode 1 hit is %.2f us)",
                          (unsigned long long)d[ES_CHK], (unsigned long long)d[ES_CHKDIFF], (unsigned long long)d[ES_CHKREG], chk_us,
                          d[ES_CHK] ? d[ES_T_APPLY] / tps * 1e6 / d[ES_CHK] : 0.0, hit_us + (d[ES_CHK] ? d[ES_T_APPLY] / tps * 1e6 / d[ES_CHK] : 0.0));
        if (em_mode() == EM_DMA_VALIDATE && n > 0 && n < (int)sizeof buf - 200)
            n += snprintf(buf + n, sizeof buf - n, ", DMA audit: no stamp %llu, raw-input differences %llu, checks dropped %llu,"
                          " checked outputs %llu, output differences %llu (registers %llu)",
                          (unsigned long long)d[ES_DMA_NO_KEY], (unsigned long long)d[ES_DMA_INPUT_DIFF],
                          (unsigned long long)d[ES_DMA_CHECK_DROPPED], (unsigned long long)d[ES_CHK],
                          (unsigned long long)d[ES_CHKDIFF], (unsigned long long)d[ES_CHKREG]);
    }
    fprintf(stderr, "%s\n", buf);
    memcpy(prev, cur, sizeof prev);
    prev_ns = now;
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}
static inline void em_tick(void)
{
    if (EM_LIKELY((++t_em_n & 0xFF) != 0)) return;
    const uint64_t now = em_clock_ns();
    uint64_t nx = __atomic_load_n(&g_em.next_ns, __ATOMIC_RELAXED);
    if (now >= nx && __atomic_compare_exchange_n(&g_em.next_ns, &nx, now + 10000000000ull, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) em_report(0);
}

/* ------------------------------------------------------------------------------------------------ the call protocol */
#ifdef EDGE_MEMO_TEST
static void em_selftest(EmCall* c, uint8_t* ls, void* gpr);
#endif
static int em_apply(const EmCall* c, const EmSlot* s, uint8_t* ls, uint64_t* total);
/* After the stage's guards and key building: look up. Returns EM_HIT (mode 1: the caller applies the entry and returns 1),
 * EM_CHECK (mode 2: run the stage, then em_leave), EM_MISS (run the stage, then em_leave: the entry is inserted) or EM_NONE. */
static int em_enter(EmCall* c, uint8_t* ls, void* gpr)
{
    c->state = EM_NONE;
    if (t_em_off) return EM_NONE;
    EmTS* ts = em_ts();
    const int mode = em_mode();
    EmDmaKey dma_keys[EM_MAX_SPANS];
    if (mode == EM_DMA_VALIDATE && !c->kerr) {
        memset(dma_keys, 0, sizeof dma_keys);
        int stamped = 0;
        for (uint32_t i = 0; i < c->ns; i++)
            stamped |= EM_RESOLVE_DMA(ls, gpr, c->s[i].addr, c->s[i].len, &dma_keys[i]);
        if (!stamped) {
            EM_ADD(ts, c->kind, ES_DMA_NO_KEY, 1);
            em_tick();
            return EM_NONE;
        }
        c->dma_keys = dma_keys;
    }
    const uint64_t t0 = c->t0;               /* stamped when the key was begun */
    const uint64_t tk = EM_TICKS() - t0;     /* the key builder's time (all of it a call pays, whether or not the key turns out to be usable) */
    if (!em_finish(c, ls)) { EM_ADD(ts, c->kind, ES_T_KEY, tk); EM_ADD(ts, c->kind, ES_T_UNC, EM_TICKS() - t0); EM_ADD(ts, c->kind, ES_UNCACHEABLE, 1); { const uint32_t why = c->kerr < EM_UNC_N ? c->kerr : EM_UNC_N - 1; __atomic_store_n(&ts->unc[c->kind][why], __atomic_load_n(&ts->unc[c->kind][why], __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED); } return EM_NONE; }
    EM_ADD(ts, c->kind, ES_T_KEY, tk);
    EM_ADD(ts, c->kind, ES_LOOKUPS, 1); EM_ADD(ts, c->kind, ES_HASHED, c->klen - c->dma_audit_bytes);
    em_tick();
#ifdef EDGE_MEMO_TEST
    if (g_em.test && mode != EM_DMA_VALIDATE) { c->gpr = gpr; em_selftest(c, ls, gpr); }
#endif
    if (mode == 3) {
        if (em_probe_find(c)) EM_ADD(ts, c->kind, ES_HITS, 1);
        else {
            EM_ADD(ts, c->kind, ES_MISSES, 1);
            const int r = em_insert(c, 0, ls, 1);
            if (r == EM_INS_OK) EM_ADD(ts, c->kind, ES_INSERTS, 1); else if (r == EM_INS_DUP) EM_ADD(ts, c->kind, ES_DUP, 1); else EM_ADD(ts, c->kind, ES_DROPPED, 1);
        }
        EM_ADD(ts, c->kind, ES_T_MISS, EM_TICKS() - t0);
        return EM_NONE;
    }
    EmSlot* s = em_find_pin(c, ls);
    if (s) {
        EM_ADD(ts, c->kind, ES_HITS, 1); EM_ADD(ts, c->kind, ES_COMPARED, c->klen);
        c->pin = s;
        if (mode == 1) { c->state = EM_HIT; return EM_HIT; }
        if (mode == EM_DMA_VALIDATE && !em_key_compare(s->blob, c, ls, 1)) {
            EM_ADD(ts, c->kind, ES_DMA_INPUT_DIFF, 1);
            static int shown;
            if (__atomic_fetch_add(&shown, 1, __ATOMIC_RELAXED) < 12)
                fprintf(stderr, "[edge-memo] DMA stamp matched changed input bytes (%s)\n", c->kind == EM_DEC ? "dec" : "idx");
        }
        EmBuf* b = em_buf();
        if (!b) {
            if (mode == EM_DMA_VALIDATE) EM_ADD(ts, c->kind, ES_DMA_CHECK_DROPPED, 1);
            em_unpin(s); c->pin = 0; return EM_NONE;
        }
        memcpy(b->gpr, gpr, sizeof b->gpr);
        EM_ADD(ts, c->kind, ES_T_HIT, EM_TICKS() - t0);
        if (!b->scratch) b->scratch = (uint8_t*)calloc(1, EM_LS_SIZE);
        if (!b->scratch && mode == EM_DMA_VALIDATE) {
            EM_ADD(ts, c->kind, ES_DMA_CHECK_DROPPED, 1);
            em_unpin(s); c->pin = 0; return EM_NONE;
        }
        b->scratch_ok = 0;
        if (b->scratch) {
            /* what a mode 1 hit would write, on a store of its own: the stage's inputs (the key's spans and what the pre step reads) are copied from the real
             * store as the stage will find them, the entry is applied, and after the stage em_leave compares the bytes the pre step wrote with the real store's */
            if (!EM_M(29)) {
                for (uint32_t i = 0; i < c->ns; i++) memcpy(b->scratch + c->s[i].addr, ls + c->s[i].addr, c->s[i].len);
                for (uint32_t i = 0; i < c->nhr; i++) memcpy(b->scratch + c->hr[i].addr, ls + c->hr[i].addr, c->hr[i].len);
            }
            if (mode == EM_DMA_VALIDATE) {
                for (uint32_t i = 0; i < c->ne; i++)
                    memcpy(b->scratch + c->e[i].addr, ls + c->e[i].addr, c->e[i].len);
                for (uint32_t i = 0; i < c->nwr; i++)
                    memcpy(b->scratch + c->wr[i].addr, ls + c->wr[i].addr, c->wr[i].len);
            }
            const uint64_t ta = EM_TICKS();
            uint64_t tot;
            b->scratch_ok = em_apply(c, s, b->scratch, &tot) ? 1 : 2;
            EM_ADD(ts, c->kind, ES_T_APPLY, EM_TICKS() - ta);
        }
        c->state = EM_CHECK; c->t1 = EM_TICKS();
        c->dma_keys = NULL;
        return EM_CHECK;
    }
    EM_ADD(ts, c->kind, ES_MISSES, 1);
    EmBuf* b = em_buf();
    if (!b) return EM_NONE;
    em_serialize_key(c, ls, b->key);
    c->dma_keys = NULL;
    memcpy(b->gpr, gpr, sizeof b->gpr);
    EM_ADD(ts, c->kind, ES_COPIED_MISS, c->klen);
    c->state = EM_MISS; c->t1 = EM_TICKS();
    EM_ADD(ts, c->kind, ES_T_MISS, c->t1 - t0);
    return EM_MISS;
}
/* the entry's effect on a store: the pre step (bytes the stage derives from live bytes), then the extents. 0 if the pre step could not do its work
 * (it has written nothing then, and nothing else has been written either). */
static int em_apply(const EmCall* c, const EmSlot* s, uint8_t* ls, uint64_t* total)
{
    const uint8_t* p = s->blob + s->klen;
    const uint32_t ne = em_rd32(p);
    p += 4;
    const uint8_t* ext0 = p;
    for (uint32_t i = 0; i < ne; i++) p += 8 + em_rd32(p + 4);
    const uint32_t naux = em_rd32(p);
    if (c->pre && !EM_M(25) && !c->pre(c, ls, p + 4, naux)) return 0;
    p = ext0;
    uint64_t t = 0;
    for (uint32_t i = 0; i < ne; i++) {
        const uint32_t a = em_rd32(p), n = em_rd32(p + 4);
        p += 8;
        memcpy(ls + a, p, n);
        p += n; t += n;
    }
    if (c->pre && EM_M(25)) { p = ext0; for (uint32_t i = 0; i < ne; i++) p += 8 + em_rd32(p + 4); c->pre(c, ls, p + 4, naux); }
    *total = t;
    return 1;
}
/* mode 1 hit: write the entry into the store and let go of it. Returns 0 if the pre step refused: nothing has been written, the stage must run. */
static int em_hit_apply(EmCall* c, uint8_t* ls)
{
    EmSlot* s = c->pin;
    uint64_t total = 0;
    const int ok = em_apply(c, s, ls, &total);
    __atomic_store_n(&s->tick, __atomic_load_n(&g_em.epoch, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    if (!EM_M(22)) em_unpin(s);
    c->pin = 0; c->state = EM_NONE;
    EmTS* ts = em_ts();
    if (!ok) {
        EM_ADD(ts, c->kind, ES_REFUSED, 1);
        static int shown;
        if (!__atomic_exchange_n(&shown, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "[edge-memo] a hit was refused by the stage's pre step (%s): the stage runs instead; counted as `refused` in the lines that follow\n", c->kind == EM_DEC ? "dec" : "idx");
        return 0;
    }
    EM_ADD(ts, c->kind, ES_COPIED_HIT, total);
    EM_ADD(ts, c->kind, ES_T_HIT, EM_TICKS() - c->t0);
    return 1;
}
/* after the stage ran (EM_MISS: insert; EM_CHECK: compare the entry with what the stage left) */
static void em_leave(EmCall* c, const uint8_t* ls, const void* gpr)
{
    EmTS* ts = em_ts();
    EmBuf* b = em_buf();
    const uint64_t t2 = EM_TICKS();
    if (c->state == EM_MISS) {
        EM_ADD(ts, c->kind, ES_T_CORE_MISS, t2 - c->t1);
        if (!b || memcmp(b->gpr, gpr, sizeof b->gpr)) { EM_ADD(ts, c->kind, ES_REGREFUSED, 1); c->state = EM_NONE; return; }
        const int r = em_insert(c, b->key, ls, 0);
        if (r == EM_INS_OK) { EM_ADD(ts, c->kind, ES_INSERTS, 1); EM_ADD(ts, c->kind, ES_COPIED_MISS, c->elen); }
        else if (r == EM_INS_DUP) EM_ADD(ts, c->kind, ES_DUP, 1);
        else EM_ADD(ts, c->kind, ES_DROPPED, 1);
        EM_ADD(ts, c->kind, ES_T_INS, EM_TICKS() - t2);
    } else if (c->state == EM_CHECK) {
        EmSlot* s = c->pin;
        EM_ADD(ts, c->kind, ES_T_CORE_CHK, t2 - c->t1);
        EM_ADD(ts, c->kind, ES_CHK, 1);
        uint32_t bad = 0, first = 0xFFFFFFFFu, nb = 0;
        const uint8_t* p = s->blob + s->klen + 4;
        for (uint32_t i = 0; i < c->ne; i++) {
            const uint32_t a = em_rd32(p), n = em_rd32(p + 4);
            p += 8;
            const uint8_t* expected = c->dma_audit_bytes && b && b->scratch_ok == 1 ? b->scratch + a : p;
            if (memcmp(expected, ls + a, n)) {
                for (uint32_t j = 0; j < n; j++) if (expected[j] != ls[a + j]) { if (first == 0xFFFFFFFFu) first = a + j; nb++; }
                bad = 1;
            }
            p += n;
        }
        {   /* the bytes the stage handed the pre step */
            const uint8_t* q = s->blob + s->klen + 4;
            for (uint32_t i = 0; i < c->ne; i++) q += 8 + em_rd32(q + 4);
            if (em_rd32(q) != c->naux || memcmp(q + 4, c->aux, c->naux)) { bad = 1; if (first == 0xFFFFFFFFu) first = 0; nb++; }
        }
        if (b && b->scratch) {   /* what the hit would write that is not an extent (the pre step's bytes), applied to a copy of the inputs, against what the stage wrote */
            if (b->scratch_ok == 2) { bad = 1; if (first == 0xFFFFFFFFu) first = 0; nb++; }
            else if (b->scratch_ok == 1)
                for (uint32_t i = 0; i < c->nwr; i++) {
                    const uint32_t a = c->wr[i].addr, n = c->wr[i].len;
                    if (memcmp(b->scratch + a, ls + a, n)) {
                        for (uint32_t j = 0; j < n; j++) if (b->scratch[a + j] != ls[a + j]) { if (first == 0xFFFFFFFFu) first = a + j; nb++; }
                        bad = 1;
                    }
                }
            b->scratch_ok = 0;
        }
        const int regdiff = b ? memcmp(b->gpr, gpr, sizeof b->gpr) != 0 : 0;
        if (regdiff) EM_ADD(ts, c->kind, ES_CHKREG, 1);
        if (bad || regdiff) {
            EM_ADD(ts, c->kind, ES_CHKDIFF, 1);
            static int shown;
            if (__atomic_fetch_add(&shown, 1, __ATOMIC_RELAXED) < 12)
                fprintf(stderr, "[edge-memo] CHECK DIFFERS (%s): %u bytes differ (the entry's extents or the bytes its pre step writes), first at LS 0x%05X%s\n",
                        c->kind == EM_DEC ? "dec" : "idx", nb, first == 0xFFFFFFFFu ? 0 : first, regdiff ? ", registers differ" : "");
        }
        em_unpin(s);
        c->pin = 0;
    }
    c->state = EM_NONE;
}
#endif /* EDGE223_MEMO_H */
