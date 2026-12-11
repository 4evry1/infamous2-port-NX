/* Start-up check of spu_shufb on the real CPU (switch/horizon/src/hz_spu_selftest.c includes this).
 *
 * The NEON forms of spu_shufb (spu_helpers.h: SPU_SHUFB_FORM) were written and proved on an x86 machine, the
 * proof being the same AArch64 code run under an emulator library (tests/test_spu_shufb.c, 10 million random
 * cases per form plus every control byte value in every lane). The console is the one place that runs them on the
 * real silicon, so before the game starts this runs a smaller version of the same proof and prints one line:
 *
 *   [hz] spu shufb self-test: 212544 cases, 0 differ (spu_shufb form 1, all NEON forms and the one-register forms checked), spare forms 0 differ
 *
 * (12,544 structured cases and the 200,000 random ones.)
 *
 * Every output lane of shufb depends only on the same lane of the control quadword (and on a and b), so the
 * check is (1) every control byte value 0..255 in every one of the 16 lanes with a and b holding 32 distinct bytes
 * (so a wrong source byte shows) and again with sources made of the special values 0x00, 0x80, 0xFF, 0x7F, then
 * (2) random (a, b, c) triples, the control bytes drawn from uniform bytes, the plain selectors and the special
 * classes. Each triple goes through spu_shufb itself, through the one-register form the macro takes for
 * spu_shufb(x, x, c), and (on NEON) through every form kept in the header (old, lean, tbx and the two
 * one-register forms), all compared with spu_shufb_ref, the byte loop.
 *
 * The number of random triples is HZ_SPU_SHUFB_SELFTEST_CASES (default 200000; 0 skips the random part, the
 * structured part always runs). Returns the number of cases that differ in the two forms the lifted code is built
 * with (spu_shufb(a,b,c) and spu_shufb(x,x,c), the macro as compiled): any such difference means SPU shuffles in the
 * game are wrong and the caller must not start the game. *spare gets the differences in the other forms kept in the
 * header for comparison (old, lean, tbx and the two one-register forms called by name): the game does not run them,
 * so the caller reports them and starts the game (fp2, review finding 2). No clock is read here. */
#ifndef SPU_SHUFB_SELFTEST_H
#define SPU_SHUFB_SELFTEST_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "spu_helpers.h"

#if defined(__SSE4_1__) || defined(__ARM_NEON)

static uint64_t spu__sbst_rng = 0xA24BAED4963EE407ull;
static inline uint64_t spu__sbst_rnd(void) {                 /* xorshift64* */
    spu__sbst_rng ^= spu__sbst_rng >> 12; spu__sbst_rng ^= spu__sbst_rng << 25; spu__sbst_rng ^= spu__sbst_rng >> 27;
    return spu__sbst_rng * 0x2545F4914F6CDD1Dull;
}
static inline uint8_t spu__sbst_ctl(void) {
    const uint64_t r = spu__sbst_rnd();
    switch ((r >> 60) & 7) {
    case 0: case 1: return (uint8_t)r;                              /* any byte */
    case 2: case 3: return (uint8_t)((r >> 8) & 0x1F);              /* a plain selector 0..31 */
    case 4: return (uint8_t)(0x80 | ((r >> 8) & 0x3F));             /* 10xxxxxx -> 0x00 */
    case 5: return (uint8_t)(0xC0 | ((r >> 8) & 0x1F));             /* 110xxxxx -> 0xFF */
    case 6: return (uint8_t)(0xE0 | ((r >> 8) & 0x1F));             /* 111xxxxx -> 0x80 */
    default: return (uint8_t)(((r >> 8) & 0x1F) | (((r >> 16) & 3) << 5));   /* bit 7 clear, bits 5-6 free */
    }
}

typedef struct { long cases, bad, bad_spare; } spu__sbst_state;   /* bad: the game's two forms; bad_spare: the rest */

/* The same-source macro takes the one-register form only when both operands are the same expression text */
static inline u128 spu__sbst_macro_same(u128 a, u128 c) { u128 x = a; return spu_shufb(x, x, c); }

static inline void spu__sbst_check(spu__sbst_state* st, u128 a, u128 b, u128 c, const char* what)
{
    const u128 y = spu_shufb_ref(a, b, c), ys = spu_shufb_ref(a, a, c);
    u128 got[8]; const u128* want[8]; const char* name[8]; int n = 0;
    got[n] = spu_shufb(a, b, c);              want[n] = &y;  name[n++] = "spu_shufb(a,b,c)";
    got[n] = spu__sbst_macro_same(a, c);      want[n] = &ys; name[n++] = "spu_shufb(x,x,c)";
#ifdef __ARM_NEON
    got[n] = spu_shufb_neon_old(a, b, c);     want[n] = &y;  name[n++] = "neon_old";
    got[n] = spu_shufb_neon_lean(a, b, c);    want[n] = &y;  name[n++] = "neon_lean";
    got[n] = spu_shufb_neon_tbx(a, b, c);     want[n] = &y;  name[n++] = "neon_tbx";
    got[n] = spu_shufb_neon_same_lean(a, c);  want[n] = &ys; name[n++] = "neon_same_lean";
    got[n] = spu_shufb_neon_same_tbx(a, c);   want[n] = &ys; name[n++] = "neon_same_tbx";
#endif
    st->cases++;
    for (int i = 0; i < n; i++) {
        if (memcmp(&got[i], want[i], 16) == 0) continue;
        long* const count = i < 2 ? &st->bad : &st->bad_spare;   /* got[0], got[1]: the macro, the forms the game runs */
        if ((*count)++ < 8) {
            fprintf(stderr, "[hz] SPU SHUFB SELF-TEST MISMATCH %s%s (%s)\n  a=", name[i],
                    i < 2 ? "" : " (a spare form the game does not run)", what);
            for (int k = 0; k < 16; k++) fprintf(stderr, "%02X", a._u8[k]);
            fprintf(stderr, " b="); for (int k = 0; k < 16; k++) fprintf(stderr, "%02X", b._u8[k]);
            fprintf(stderr, " c="); for (int k = 0; k < 16; k++) fprintf(stderr, "%02X", c._u8[k]);
            fprintf(stderr, "\n  got ");  for (int k = 0; k < 16; k++) fprintf(stderr, "%02X", got[i]._u8[k]);
            fprintf(stderr, " want ");    for (int k = 0; k < 16; k++) fprintf(stderr, "%02X", want[i]->_u8[k]);
            fprintf(stderr, "  (host byte order)\n");
        }
    }
}

/* a and b hold 32 distinct bytes between them (never 0x00/0x80/0xFF when `plain`) */
static inline void spu__sbst_distinct(u128* a, u128* b, int plain) {
    uint8_t pool[256]; int n = 0;
    for (int v = 0; v < 256; v++) if (!plain || (v != 0x00 && v != 0x80 && v != 0xFF)) pool[n++] = (uint8_t)v;
    for (int i = 0; i < 32; i++) {
        const int j = i + (int)(spu__sbst_rnd() % (uint64_t)(n - i));
        const uint8_t t = pool[i]; pool[i] = pool[j]; pool[j] = t;
    }
    for (int i = 0; i < 16; i++) { a->_u8[i] = pool[i]; b->_u8[i] = pool[16 + i]; }
}

/* Returns the number of mismatches in the game's two forms (0 = good); *checked gets the number of (a, b, c) triples
 * run, *spare the mismatches in the other forms. */
static inline long hz_spu_shufb_selftest(long* checked, long* spare)
{
    spu__sbst_state st = { 0, 0, 0 };
    const char* e = getenv("HZ_SPU_SHUFB_SELFTEST_CASES");
    const long random_cases = e ? atol(e) : 200000;
    /* (1) every control value in every lane, distinct sources, then the special-valued sources */
    for (int pass = 0; pass < 2; pass++)
        for (int lane = 0; lane < 16; lane++)
            for (int v = 0; v < 256; v++) {
                u128 a, b, c;
                spu__sbst_distinct(&a, &b, pass);
                for (int i = 0; i < 16; i++) c._u8[i] = spu__sbst_ctl();
                c._u8[lane] = (uint8_t)v;
                spu__sbst_check(&st, a, b, c, "every value, distinct sources");
            }
    for (int lane = 0; lane < 16; lane++)
        for (int v = 0; v < 256; v++) {
            static const uint8_t sp[4] = { 0x00, 0x80, 0xFF, 0x7F };
            u128 a, b, c;
            for (int i = 0; i < 16; i++) {
                a._u8[i] = sp[spu__sbst_rnd() & 3]; b._u8[i] = sp[spu__sbst_rnd() & 3]; c._u8[i] = spu__sbst_ctl();
            }
            c._u8[lane] = (uint8_t)v;
            spu__sbst_check(&st, a, b, c, "every value, special-valued sources");
        }
    /* every value in every lane at once (the value ramp, all 256 rotations) */
    for (int rot = 0; rot < 256; rot++) {
        u128 a, b, c;
        spu__sbst_distinct(&a, &b, 0);
        for (int i = 0; i < 16; i++) c._u8[i] = (uint8_t)(rot + 16 * i);
        spu__sbst_check(&st, a, b, c, "value ramp");
    }
    /* (2) random triples */
    for (long it = 0; it < random_cases; it++) {
        u128 a, b, c;
        for (int i = 0; i < 16; i++) { a._u8[i] = (uint8_t)spu__sbst_rnd(); b._u8[i] = (uint8_t)spu__sbst_rnd(); }
        if (it & 1) for (int i = 0; i < 16; i++) c._u8[i] = spu__sbst_ctl();
        else for (int i = 0; i < 16; i++) c._u8[i] = (uint8_t)spu__sbst_rnd();
        spu__sbst_check(&st, a, b, c, "random");
    }
    *checked = st.cases;
    *spare = st.bad_spare;
#ifdef SPU_SHUFB_FORM
    fprintf(stderr, "[hz] spu shufb self-test: %ld cases, %ld differ (spu_shufb form %d%s), spare forms %ld differ\n", st.cases,
            st.bad, SPU_SHUFB_FORM,
# ifdef __ARM_NEON
            ", all NEON forms and the one-register forms checked"
# else
            ""
# endif
            , st.bad_spare);
#else
    fprintf(stderr, "[hz] spu shufb self-test: %ld cases, %ld differ, spare forms %ld differ\n", st.cases, st.bad, st.bad_spare);
#endif
    return st.bad;
}

#else /* neither SSE4.1 nor NEON: spu_shufb is the byte loop itself, nothing to compare */

static inline long hz_spu_shufb_selftest(long* checked, long* spare) { *checked = 0; *spare = 0; return 0; }

#endif

#endif /* SPU_SHUFB_SELFTEST_H */
