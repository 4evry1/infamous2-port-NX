/* fuzz_native.c -- HOST TEST ONLY: differential fuzz of the job 218 natives against the lifted functions, on the real dispatch path.
 *
 * This translation unit IS job218_native.c (it includes it) plus a hook that every native entry calls first. With
 * PS3_J218_FUZZ=<rounds> each call that reaches a native first runs <rounds> fuzz rounds on the call's own context:
 *   save the local store, the registers and the pc; mutate them (garbage in the unused lanes, random counts and pointers inside
 *   the store, random bytes where the inputs are, forced slot collisions, stores aimed at the inputs, overlapping copies ...);
 *   run the native model on a copy; run the lifted function on the real context; compare the whole local store and every register
 *   the ABI lets a caller see (r0, r1, r80..r127) plus the registers the model sets itself (k_fn[].xr); restore everything.
 * A model that declines a mutated call is counted (the lifted code then simply runs: nothing to compare).
 * PS3_J218_FUZZ_SEED=<n> seeds the generator. Output: "[j218-fuzz] ..." lines at exit and on the first 20 differences. */
#define J218_TEST_HOOK(ctx, fn) j218_fuzz_hook((ctx), (fn))
static void j218_fuzz_hook(void* ctx, int fn);
#include "job218_native.c"

static unsigned long long s_fz_cases[FN_N], s_fz_declined[FN_N], s_fz_bad[FN_N], s_fz_native[FN_N];
static _Thread_local uint64_t t_rng;
static uint64_t rnd(void)
{
    uint64_t x = t_rng;
    if (!x) { const char* e = getenv("PS3_J218_FUZZ_SEED"); x = 0x9E3779B97F4A7C15ull ^ (uint64_t)(e ? strtoull(e, 0, 0) : 1) ^ (uint64_t)(uintptr_t)&x; }
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return t_rng = x;
}
static uint32_t rn(uint32_t n) { return n ? (uint32_t)(rnd() >> 11) % n : 0; }
static void put32(uint8_t* ls, uint32_t a, uint32_t v) { v = __builtin_bswap32(v); memcpy(ls + (a & SPU_LS_MASK & ~3u), &v, 4); }
static uint32_t get32(const uint8_t* ls, uint32_t a) { uint32_t v; memcpy(&v, ls + (a & SPU_LS_MASK & ~3u), 4); return __builtin_bswap32(v); }

static void fz_garbage_lanes(u128* g)                      /* lanes 1..3 of the argument registers: the model reads word 0 only */
{
    for (int r = 3; r <= 22; r++) for (int k = 1; k < 4; k++) g[r]._u32[k] = (uint32_t)rnd();
}


/* ---- the keyframe samplers 0x19A20 / 0x1B5F0: structure-aware mutation of a recorded call ----
 * The call's own regions are rewritten with random content of the formats (sparse bitmaps and prefix / arbitrary masks, headers with random widths,
 * random records, random slots with collisions and aimed stores into what the call reads) and its registers are varied per lane. */
static uint32_t fz_dens(int d)                                /* a random word, density d: 0 = 1/16, 1 = 1/8, 2 = 1/4, 3 = 1/2, 4 = 3/4 ones */
{
    uint32_t w = (uint32_t)rnd();
    switch (d) { case 0: return w & (uint32_t)rnd() & (uint32_t)rnd() & (uint32_t)rnd(); case 1: return w & (uint32_t)rnd() & (uint32_t)rnd();
                 case 2: return w & (uint32_t)rnd(); case 3: return w; default: return w | (uint32_t)rnd(); }
}
static int fz_protect(uint32_t a, uint32_t sp)                /* the pool and the spill area keep their contents (a call that has them overwritten is declined anyway) */
{
    return (a >= 0x1E100u && a < 0x1E500u) || (a + 0x300u >= sp && a < sp + 0x10u);
}
static void fz_fill(uint8_t* ls, uint32_t at, uint32_t len, int d, uint32_t sp)
{
    for (uint32_t i = 0; i < len; i++) { const uint32_t a = (at + i) & SPU_LS_MASK; if (!fz_protect(a, sp)) ls[a] = (uint8_t)(fz_dens(d) >> (rn(4) * 8)); }
}
static void fz_mutate_trk(spu_context* ctx, int fn)
{
    uint8_t* ls = ctx->ls;
    u128* g = ctx->gpr;
    const uint32_t sp = g[1]._u32[0];
    const int g15 = fn == FN_T15;
    for (int r = 17; r <= 22; r++) for (int k = 1; k < 4; k++) g[r]._u32[k] = (uint32_t)rnd();     /* lane 0 only is read of these */
    uint32_t n = g[17]._u32[0];
    if (rn(3) == 0 || n == 0 || n > 400) n = 1 + rn(rn(2) ? 12 : 60);
    if (rn(60) == 0) n = 0;
    g[17]._u32[0] = n;
    const uint32_t P = (n + 3) >> 2;
    uint32_t stride = g[20]._u32[0];
    if (rn(2) || stride == 0 || stride > 300) stride = 1 + rn(rn(3) ? 130 : 20);
    g[20]._u32[0] = stride;
    /* the masks: prefix masks of the item's bits (the layout the job uses) or arbitrary words; lane-wise the same, or one lane different */
    uint32_t A[4], B[4], Bl[4][4], Al[4][4];
    const uint32_t abits = rn(6) ? (stride > 128 ? 128 : stride) : 1 + rn(128), bbits = rn(4) ? rn(abits + 1) : rn(129);
    const int arb = rn(6) == 0;
    for (int w = 0; w < 4; w++) {
        const int a = (int)abits - 32 * w, b = (int)bbits - 32 * w;
        A[w] = arb ? fz_dens((int)rn(5)) : a <= 0 ? 0u : a >= 32 ? 0xFFFFFFFFu : 0xFFFFFFFFu << (32 - a);
        B[w] = arb ? fz_dens((int)rn(5)) : b <= 0 ? 0u : b >= 32 ? 0xFFFFFFFFu : 0xFFFFFFFFu << (32 - b);
    }
    const int odd = rn(8) == 0 ? (int)rn(4) : -1;
    for (int k = 0; k < 4; k++) for (int w = 0; w < 4; w++) {
        Al[k][w] = k == odd && rn(2) ? fz_dens((int)rn(5)) : A[w]; Bl[k][w] = k == odd && rn(2) ? fz_dens((int)rn(5)) : B[w];
        g[4 + w]._u32[k] = Al[k][w]; g[8 + w]._u32[k] = Bl[k][w];
    }
    const uint32_t frame = rn(8) ? bbits : rn(rn(2) ? 140 : 0xFFFFFFFFu);
    for (int k = 0; k < 4; k++) g[12]._u32[k] = k == odd && rn(2) ? rn(140) : frame;
    {
        uint32_t fr = rn(8) == 0 ? (uint32_t)rnd() : rn(12) == 0 ? 0u : rn(12) == 0 ? 0x3F800000u : 0x3F800000u - 1u - (uint32_t)(rnd() >> 40) % 0x7FFFFFu;   /* a fraction in [0, 1) mostly */
        if (rn(16) == 0) fr = (uint32_t)rnd() & 0xFF800000u;
        for (int k = 0; k < 4; k++) g[13]._u32[k] = k == odd && rn(2) ? (uint32_t)rnd() : fr;
    }
    /* the bitmap: the lanes' bit positions (base + k * stride; one lane may differ) and random sparse bits over the whole region */
    const uint32_t base = g[3]._u32[0];
    for (int k = 0; k < 4; k++) g[3]._u32[k] = base + (uint32_t)k * stride + (k == odd && rn(2) ? rn(40) : 0u);
    {
        const uint32_t b0 = (base >> 3) - 4u, len = (4u * P * stride + 3u * stride + 160u) / 8u + 16u;
        if (rn(5)) fz_fill(ls, b0, len > 6000u ? 6000u : len, (int)rn(5), sp);
    }
    /* the slots */
    const uint32_t slp = g[19]._u32[0], dst = g[18]._u32[0];
    uint32_t sl[1100];
    for (uint32_t i = 0; i < 4 * P + 8 && i < 1100; i++) sl[i] = rn(3) ? rn(200) : rn(8);
    if (rn(3) == 0) for (uint32_t i = 1; i < 4 * P && i < 1100; i++) if (rn(4) == 0) sl[i] = sl[rn(i)];          /* collisions: the store order shows */
    /* the keyframes' streams and the headers */
    const uint32_t r14 = g[14]._u32[0], r15 = g[15]._u32[0], r16 = g[16]._u32[0], hdp = g[21]._u32[0];
    for (int k = 1; k < 4; k++) if (!g15) { g[14]._u32[k] = (uint32_t)rnd(); g[15]._u32[k] = (uint32_t)rnd(); g[16]._u32[k] = (uint32_t)rnd(); }     /* lane 0 only (bit positions are made from it) */
    if (g15) for (int k = 1; k < 4; k++) {                      /* lanes: r14 splat, r15 / r16 a record apart */
        g[14]._u32[k] = r14; g[15]._u32[k] = r15 + 6u * (uint32_t)k; g[16]._u32[k] = r16 + 6u * (uint32_t)k;
        if (k == odd && rn(3) == 0) { g[14]._u32[k] += rn(64); g[15]._u32[k] += rn(64); g[16]._u32[k] += rn(64); }
    }
    {
        const int d = (int)rn(5);
        if (rn(4)) fz_fill(ls, r14, g15 ? 6u * (4u * P * 24u + 16u) : 2400u, d, sp);
        if (rn(4)) fz_fill(ls, r15, g15 ? 24u * P + 32u : 80u * P + 32u, d, sp);
        if (rn(4)) fz_fill(ls, r16, g15 ? 24u * P + 32u : 80u * P + 32u, d, sp);
        if (!g15 && rn(4)) {                                     /* headers: random widths, the rebuilt component's place */
            for (uint32_t i = 0; i < 4 * P + 4; i++) {
                uint32_t H;
                if (rn(6) == 0) H = (uint32_t)rnd();
                else {
                    const uint32_t em = rn(3) ? 7u : 15u, mm = rn(3) ? 15u : 31u;
                    H = (rn(2) << 31) | (rn(em + 1) << 27) | (rn(mm + 1) << 22) | (rn(2) << 21) | (rn(em + 1) << 17) | (rn(mm + 1) << 12) |
                        (rn(2) << 11) | (rn(em + 1) << 7) | (rn(mm + 1) << 2) | rn(4);
                    if (rn(4) == 0) H = (H & ~0x07C00000u);        /* a zero mantissa width: the integer path with 1 / 0 */
                    if (rn(5) == 0) H &= ~0x78000000u;             /* e = 0: the signed integer form */
                }
                put32(ls, hdp + 4 * i, H);
            }
        }
    }
    if (!g15) g[22]._u32[0] = rn(3) == 0 ? (uint32_t)(rnd() | 1u) : (uint32_t)(rnd() & ~1ull);
    /* pointers jittered */
    if (rn(8) == 0) { g[14]._u32[0] += rn(16); if (g15) for (int k = 1; k < 4; k++) g[14]._u32[k] = g[14]._u32[0]; }
    /* stores aimed at what the call reads (some of the time): the bitmap, the keyframe streams, the slots, the headers, the pool, the spill area */
    if (rn(6) == 0 && P) {
        const uint32_t t0 = rn(7);
        for (uint32_t j = 0, nj = 1 + rn(3); j < nj; j++) {
            uint32_t A0;
            switch (t0 == 6 ? rn(6) : t0) {
            case 0: A0 = (base >> 3) + rn(4 * P * stride / 8 + 20); break;
            case 1: A0 = r14 + rn(300); break;
            case 2: A0 = (rn(2) ? r15 : r16) + rn(24 * P + 8); break;
            case 3: A0 = slp + rn(8 * P + 8); break;
            case 4: A0 = g15 ? 0x1E140u + rn(0x300) : rn(2) ? hdp + rn(16 * P + 8) : 0x1E340u + rn(0x1A0); break;
            default: A0 = sp - 1 - rn(g15 ? 0x200u : 0x2C0u); break;
            }
            const uint32_t slot = ((A0 - dst) & 0x3FFFFu) / 48u + rn(2);
            sl[rn(4 * P)] = slot & 0xFFFFu;
        }
    }
    /* inputs inside the area the call spills its registers over (the lifted code then reads the spilled registers: the model must decline) */
    uint32_t slp2 = slp;
    if (rn(12) == 0) {
        const uint32_t sa = sp - 0x120u + 16u * rn(8);
        switch (rn(5)) {
        case 0: slp2 = sa; g[19]._u32[0] = slp2; break;
        case 1: { const uint32_t nb = (sa << 3) + rn(8); for (int k = 0; k < 4; k++) g[3]._u32[k] = nb + (uint32_t)k * stride; } break;
        case 2: g[14]._u32[0] = sa; if (g15) for (int k = 1; k < 4; k++) g[14]._u32[k] = sa; break;
        case 3: g[15]._u32[0] = sa; if (g15) for (int k = 0; k < 4; k++) g[15]._u32[k] = sa + 6u * (uint32_t)k; break;
        default: if (!g15) g[21]._u32[0] = sa; else g[16]._u32[0] = sa; break;
        }
    }
    /* the stack pointer where the spill area covers the job's constant pool (the lifted code then reads the pool's constants from the spilled registers) */
    if (rn(24) == 0) g[1]._u32[0] = 0x1E100u + 16u * rn(0x5C);
    /* a frame distance of zero: the next keyframe at the previous one (the first position outside A is a set bit of the window that is also the last of B) */
    if (rn(10) == 0 && P) {
        const uint32_t pp = rn(abits ? abits : 1), nbits = 3u * (pp + 1u);
        for (int k = 0; k < 4; k++) for (uint32_t gg = 0; gg < P; gg++) {
            const uint32_t pos = g[3]._u32[k] + gg * 4u * stride;
            for (uint32_t b = pp; b < nbits && b < 128u; b++) { const uint32_t a = (pos + b) >> 3, m = 0x80u >> ((pos + b) & 7u); ls[a & SPU_LS_MASK] = (uint8_t)(b == pp ? (ls[a & SPU_LS_MASK] | m) : (ls[a & SPU_LS_MASK] & ~m)); }
        }
        for (int w = 0; w < 4; w++) { const int a = (int)pp - 32 * w, b = (int)nbits - 32 * w;
            for (int k = 0; k < 4; k++) { g[4 + w]._u32[k] = a <= 0 ? 0u : a >= 32 ? 0xFFFFFFFFu : 0xFFFFFFFFu << (32 - a); g[8 + w]._u32[k] = b <= 0 ? 0u : b >= 32 ? 0xFFFFFFFFu : 0xFFFFFFFFu << (32 - b); } }
        for (int k = 0; k < 4; k++) g[12]._u32[k] = nbits - 1u;
    }
    for (uint32_t i = 0; i < 4 * P + 4 && i < 1100; i++) { ls[(slp2 + 2 * i) & SPU_LS_MASK] = (uint8_t)(sl[i] >> 8); ls[(slp2 + 2 * i + 1) & SPU_LS_MASK] = (uint8_t)sl[i]; }
    if (rn(40) == 0) g[18]._u32[0] = dst + 1 + rn(15);          /* an unaligned joint array */
    if (rn(40) == 0) g[19]._u32[0] = slp2 + 2 * rn(8);          /* a slot array not on a quadword (the slots wrap inside it) */
}

static void fz_mutate(spu_context* ctx, int fn)
{
    if (fn == FN_T15 || fn == FN_TRKG) { fz_mutate_trk(ctx, fn); return; }
    uint8_t* ls = ctx->ls;
    u128* g = ctx->gpr;
    const unsigned mode = rn(8);
    if (mode < 6) fz_garbage_lanes(g);
    /* flip bytes next to the pointers the arguments hold */
    const unsigned flips = rn(4);
    for (unsigned f = 0; f < flips; f++) {
        const uint32_t p = g[3 + rn(9)]._u32[0];
        if (p < 0x40000u) ls[(p + rn(600) - (rn(2) ? 0 : 64)) & SPU_LS_MASK] ^= (uint8_t)(1u << rn(8));
    }
    if (fn == FN_COPY) {
        const unsigned kind = rn(10);
        const uint32_t n = kind < 7 ? rn(40) : kind < 9 ? rn(200) : rn(1200);
        uint32_t d = (rn(0x3800) << 4), s = (rn(0x3800) << 4);
        if (rn(3) == 0) s = d + (rn(40) << 4) - (rn(40) << 4);                       /* overlapping ranges */
        if (rn(5) == 0) d = s;                                                          /* the same range */
        if (rn(4) == 0) { d += rn(16); s += rn(16); }                                   /* unaligned */
        if (rn(20) == 0) s = 0x3FF00 - (rn(8) << 4);                                    /* near the end of the store */
        g[3]._u32[0] = d & 0x3FFFFu; g[4]._u32[0] = s & 0x3FFFFu; g[5]._u32[0] = n;
        for (uint32_t i = 0; i < n * 16 && i < 4096; i++) ls[(g[4]._u32[0] + i) & SPU_LS_MASK] = (uint8_t)rnd();
        if (rn(6) == 0) { g[5]._u32[0] = rn(2) ? 0x10000u + rn(100) : 0xFFFFFFF8u + rn(8); }
    } else if (fn == FN_Q15) {
        const uint32_t dst = g[3]._u32[0], data = g[4]._u32[0], list = g[6]._u32[0], tab = g[7]._u32[0];
        uint32_t n = g[5]._u32[0];
        if (rn(3) == 0) { n = 1 + rn(40); g[5]._u32[0] = n; }
        const uint32_t K = (n + 7) >> 3;
        if (rn(2) && data < 0x3E000u) for (uint32_t i = 0; i < 48 * (K + 1); i++) ls[(data + i) & SPU_LS_MASK] = (uint8_t)rnd();   /* any bits */
        if (rn(2)) for (uint32_t i = 0; i < 16 * (K + 1); i += 2) {                                                              /* slots */
            uint32_t sl = rn(6) == 0 ? 0 : rn(300);
            if (rn(10) == 0 && data >= dst) sl = (data - dst) / 48 + rn(3);                                                       /* a store into the data */
            if (rn(12) == 0 && list >= dst) sl = (list - dst) / 48 + rn(2);                                                       /* ... into the list */
            if (rn(12) == 0) sl = (0x1E3A0u - dst) / 48;                                                                           /* ... into the pool */
            ls[(list + i) & SPU_LS_MASK] = (uint8_t)(sl >> 8); ls[(list + i + 1) & SPU_LS_MASK] = (uint8_t)sl;
        }
        if (rn(3) == 0) for (uint32_t i = 0; i < 8 * K; i++) {                                                                    /* duplicate slots */
            const uint32_t a = get32(ls, list + 4 * (i >> 1)) >> 16;
            ls[(list + 2 * i) & SPU_LS_MASK] = (uint8_t)(a >> 8); ls[(list + 2 * i + 1) & SPU_LS_MASK] = (uint8_t)a;
        }
        if (rn(25) == 0) ls[(tab + rn(64)) & SPU_LS_MASK] ^= 0x01;                                                                 /* a pattern changed: decline */
        if (rn(30) == 0) g[3]._u32[0] = dst + 1 + rn(15);                                                                          /* unaligned */
        if (rn(40) == 0) g[5]._u32[0] = rn(2) ? 0u : 0x10001u;
    } else if (fn == FN_HIER) {
        /* a list with chosen dependencies: PS3_J218_HDEP = 0 any, 1 only the same group (4 words), 2 the group before, 3 two groups before,
         * 4 three or more before, 5 none (every parent is a joint no word of the list names) */
        uint32_t P = g[3]._u32[0];
        const uint32_t list = g[6]._u32[0];
        if (rn(10) == 0) { P = ((rn(2) ? list : 0x1E150u + 16 * rn(12)) - 48 * rn(20)) & 0x3FFF0u; g[3]._u32[0] = P; }   /* the world array just below the list or the constants */
        static int dep = -1;
        if (dep < 0) { const char* e = getenv("PS3_J218_HDEP"); dep = e ? atoi(e) : 0; }
        uint32_t n = 1 + rn(40);
        if (rn(4) == 0) n = g[7]._u32[0] > 0 && g[7]._u32[0] < 200 ? g[7]._u32[0] : n;
        g[7]._u32[0] = n;
        const uint32_t ne = ((n + 3) >> 2) * 4;
        uint32_t dst[256];
        const uint32_t nd = 4 + rn(20);                                              /* joints named: 0..nd-1 + 1 */
        for (uint32_t e = 0; e < ne; e++) {
            uint32_t d = rn(nd);
            if (dep == 5) d = rn(nd);
            uint32_t p;
            const unsigned kind = dep ? dep : 1 + rn(4);
            const uint32_t grp = e >> 2;
            uint32_t lo_e = 0, hi_e = 0;                                              /* the range of earlier words a parent may come from */
            if (kind == 1) { lo_e = grp * 4; hi_e = e; }
            else if (kind == 2 && grp >= 1) { lo_e = (grp - 1) * 4; hi_e = grp * 4; }
            else if (kind == 3 && grp >= 2) { lo_e = (grp - 2) * 4; hi_e = (grp - 1) * 4; }
            else if (kind == 4 && grp >= 3) { lo_e = 0; hi_e = (grp - 2) * 4; }
            if (kind != 5 && hi_e > lo_e) p = dst[lo_e + rn(hi_e - lo_e)];
            else p = nd + 1 + rn(8);                                                  /* a joint no word names */
            if (rn(12) == 0) p = 0x4000 + rn(0x3000);                                 /* no parent */
            if (rn(3) == 0) p |= 0x8000;                                              /* the inverse flag */
            dst[e] = d;
            put32(ls, list + 4 * e, (d << 16) | p);
        }
        if (rn(8) == 0) {                                                                /* one word whose joint is stored over the list, or the constants */
            const uint32_t e = rn(ne), lo_a = rn(2) ? (list & 0x3FFF0u) + 16 * rn((ne >> 2) + 1) : 0x1E150u + 16 * rn(12);
            for (uint32_t d = 0; d < 0x10000u; d++)
                if (((P + 48u * d) & 0x3FFF0u) <= lo_a && lo_a < ((P + 48u * d) & 0x3FFF0u) + 48) {
                    const uint32_t w = get32(ls, list + 4 * e); put32(ls, list + 4 * e, (d << 16) | (w & 0xFFFFu)); break;
                }
        }
        if (rn(6) == 0) g[4]._u32[0] = (P + 16 * rn(4)) & 0x3FFF0u;                   /* the local array on the world array: reads of what the pass stores */
        if (rn(8) == 0) g[5]._u32[0] = (P + 48 * rn(nd)) & 0x3FFF0u;                  /* the record of 'no parent' inside the world array */
    } else {
        /* the other models: flip bits in the float data next to every pointer register (exponents too) */
        for (unsigned f = 0; f < 3; f++) {
            const uint32_t p = g[3 + rn(9)]._u32[0];
            if (p < 0x3F000u) put32(ls, p + 4 * rn(40), (uint32_t)rnd() & (rn(2) ? 0xFFFFFFFFu : 0xFF800000u));
        }
    }
}

static int fz_cmp(spu_context* ctx, const uint8_t* cp, const u128* gn, const u128* g0, int fn, uint32_t* first)
{
    if (memcmp(ctx->ls, cp, SPU_LS_SIZE)) {
        for (uint32_t i = 0; i < SPU_LS_SIZE; i++) if (ctx->ls[i] != cp[i]) { *first = i; return 1; }
    }
    for (int r = 0; r < 128; r++)
        if ((r < 2 || r >= 80) && memcmp(&ctx->gpr[r], &g0[r], 16)) { *first = 0x100000u + (uint32_t)r; return 2; }
    /* the two keyframe samplers: EVERY register but the ones the liveness proof shows dead (j218_dead_after) must equal the model's final value */
    if (fn == FN_T15 || fn == FN_TRKG)
        for (int r = 2; r < 80; r++)
            if (!j218_dead_after(fn, r) && memcmp(&ctx->gpr[r], &gn[r], 16)) { *first = 0x100000u + (uint32_t)r; return 4; }
    for (int k = 0; k < 4; k++) {
        const int r = k_fn[fn].xr[k];
        if (r && memcmp(&ctx->gpr[r], &gn[r], 16)) { *first = 0x100000u + (uint32_t)r; return 3; }
    }
    return 0;
}

#include <x86intrin.h>
static unsigned long long s_bn_calls[FN_N], s_bn_lift[FN_N], s_bn_nat[FN_N];
/* PS3_J218_BENCH=<reps>: time the lifted function and the model on the real calls (x86 cycles; the model alone, without the hook) */
static void j218_bench(spu_context* ctx, int fn, int reps)
{
    void (*lifted)(spu_context*) = spu_lookup(k_fn[fn].addr, ctx->resident_ovl);
    if (!lifted) return;
    static _Thread_local uint8_t* cp;
    if (!cp) cp = (uint8_t*)malloc(SPU_LS_SIZE);
    memcpy(cp, ctx->ls, SPU_LS_SIZE);
    u128 g0[128], gn[128];
    memcpy(g0, ctx->gpr, sizeof g0);
    int why = DECL_NONE;
    memcpy(gn, g0, sizeof gn);
    if (!j218_core(fn, gn, cp, &why)) return;               /* declined: nothing to compare */
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t r0 = ctx->gpr[0]._u32[0], pc0 = ctx->pc;
    unsigned long long t0 = __rdtsc();
    for (int r = 0; r < reps; r++) {
        memcpy(ctx->gpr, g0, sizeof g0);
        t_bypass = 1; ctx->host_depth++; lifted(ctx); spu_drain_call(ctx, r0); ctx->host_depth--; spu_img_restore(ctx, si); t_bypass = 0;
    }
    unsigned long long t1 = __rdtsc();
    for (int r = 0; r < reps; r++) { memcpy(gn, g0, sizeof gn); j218_core(fn, gn, cp, &why); }
    unsigned long long t2 = __rdtsc();
    memcpy(ctx->gpr, g0, sizeof g0);
    ctx->pc = pc0;
    s_bn_calls[fn] += (unsigned)reps; s_bn_lift[fn] += t1 - t0; s_bn_nat[fn] += t2 - t1;
}

static void j218_fuzz_hook(void* vctx, int fn)
{
    spu_context* ctx = (spu_context*)vctx;
    { static int reps = -1;
      if (reps < 0) { const char* e = getenv("PS3_J218_BENCH"); reps = e ? atoi(e) : 0; }
      if (reps > 0 && fn != FN_LOOP) { j218_bench(ctx, fn, reps); return; } }
    static int rounds = -1;
    if (rounds < 0) { const char* e = getenv("PS3_J218_FUZZ"); rounds = e ? atoi(e) : 0; }
    if (rounds <= 0 || fn == FN_LOOP) return;
    static _Thread_local uint8_t *bk, *cp;
    if (!bk) { bk = (uint8_t*)malloc(SPU_LS_SIZE); cp = (uint8_t*)malloc(SPU_LS_SIZE); }
    void (*lifted)(spu_context*) = spu_lookup(k_fn[fn].addr, ctx->resident_ovl);
    if (!lifted) return;
    u128 gbk[128];
    memcpy(bk, ctx->ls, SPU_LS_SIZE);
    memcpy(gbk, ctx->gpr, sizeof gbk);
    const uint32_t pc0 = ctx->pc;
    for (int rd = 0; rd < rounds; rd++) {
        fz_mutate(ctx, fn);
        memcpy(cp, ctx->ls, SPU_LS_SIZE);
        u128 g0[128], gn[128];
        memcpy(g0, ctx->gpr, sizeof g0);
        memcpy(gn, ctx->gpr, sizeof gn);
        int why = DECL_NONE;
        __atomic_fetch_add(&s_fz_cases[fn], 1, __ATOMIC_RELAXED);
        if (!j218_core(fn, gn, cp, &why)) {
            __atomic_fetch_add(&s_fz_declined[fn], 1, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&s_fz_native[fn], 1, __ATOMIC_RELAXED);
            const int32_t si = (int32_t)ctx->image_id;
            const uint32_t r0 = ctx->gpr[0]._u32[0];
            t_bypass = 1;
            ctx->host_depth++; lifted(ctx); spu_drain_call(ctx, r0); ctx->host_depth--;
            spu_img_restore(ctx, si);
            t_bypass = 0;
            uint32_t first = 0;
            const int d = fz_cmp(ctx, cp, gn, g0, fn, &first);
            if (d) {
                const unsigned long long nb = __atomic_add_fetch(&s_fz_bad[fn], 1, __ATOMIC_RELAXED);
                if (nb <= 20)
                    fprintf(stderr, "[j218-fuzz] DIFFER %s #%llu: %s at 0x%X; r3..r7 = %X %X %X %X %X\n", k_fn[fn].name, nb,
                            d == 1 ? "local store" : "register", first, g0[3]._u32[0], g0[4]._u32[0], g0[5]._u32[0], g0[6]._u32[0], g0[7]._u32[0]);
            }
        }
        memcpy(ctx->ls, bk, SPU_LS_SIZE);
        memcpy(ctx->gpr, gbk, sizeof gbk);
        ctx->pc = pc0;
    }
}

__attribute__((destructor)) static void j218_fuzz_report(void)
{
    for (int f = 0; f < FN_N; f++)
        if (s_bn_calls[f])
            fprintf(stderr, "[j218-bench] %s 0x%X: %llu calls: lifted %.0f cycles/call, model %.0f cycles/call, x%.2f\n", k_fn[f].name, k_fn[f].addr,
                    s_bn_calls[f], (double)s_bn_lift[f] / s_bn_calls[f], (double)s_bn_nat[f] / s_bn_calls[f], (double)s_bn_lift[f] / (double)(s_bn_nat[f] ? s_bn_nat[f] : 1));
    for (int f = 0; f < FN_N; f++)
        if (s_fz_cases[f])
            fprintf(stderr, "[j218-fuzz] %s 0x%X: %llu cases, model took %llu, declined %llu, DIFFER %llu (groups %llu, not raw %llu, exact %llu; declined: args %llu overlap %llu)\n", k_fn[f].name, k_fn[f].addr,
                    s_fz_cases[f], s_fz_native[f], s_fz_declined[f], s_fz_bad[f], stat_total(f).groups, stat_total(f).spec, stat_total(f).exact, stat_total(f).declined[DECL_ARGS], stat_total(f).declined[DECL_OVERLAP]);
}
