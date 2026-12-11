/* spu_shufb (pshufb / NEON tbl path) must match the byte-loop reference for
 * every selector class: a/b sources, 0x00 / 0xFF / 0x80 specials. Build with
 * -msse4.1 on x86 so the SIMD version is the one under test (NEON is always
 * on for arm64). On NEON every form is compared: the old one (spu_shufb_neon_old), the lean
 * one (spu_shufb_neon_lean), the TBX one (spu_shufb_neon_tbx), the one-register forms used when both
 * sources are the same register (spu_shufb_neon_same_lean / _tbx; checked against spu_shufb_ref(a, a, c)),
 * and spu_shufb itself both ways: spu_shufb(a, b, c) and spu_shufb(x, x, c) (SPU_SHUFB_FORM picks which
 * form each is).
 *
 * Every output lane depends only on the same lane of the control quadword (and on a and b), so the
 * proof is: (1) every control byte value 0..255 in every one of the 16 lanes, with a and b holding
 * 32 DISTINCT bytes so a wrong source byte shows; the other control lanes random; (2) the same with
 * the sources made of the special values; (3) random (a, b, c) triples, the controls drawn from
 * uniform bytes, the valid selectors and the special classes.
 * Usage: test_spu_shufb [random-cases [seed]]  (default 2,000,000 cases; the AArch64 run under unicorn
 * does 10,000,000, see codex-work/2026-12-06/fps-par/spulean/). */
#include "../spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>

static uint64_t s_rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) {                        /* xorshift64* */
    s_rng ^= s_rng >> 12; s_rng ^= s_rng << 25; s_rng ^= s_rng >> 27;
    return s_rng * 0x2545F4914F6CDD1Dull;
}

#if defined(__SSE4_1__) || defined(__ARM_NEON)
typedef u128 (*shufb_fn)(u128, u128, u128);
/* same = 1: the form takes one source operand (a); it is compared with spu_shufb_ref(a, a, c) */
struct form { const char* name; shufb_fn fn; int same; };
static u128 f_spu_shufb(u128 a, u128 b, u128 c) { return spu_shufb(a, b, c); }
#ifdef __ARM_NEON
static u128 f_old(u128 a, u128 b, u128 c)  { return spu_shufb_neon_old(a, b, c); }
static u128 f_lean(u128 a, u128 b, u128 c) { return spu_shufb_neon_lean(a, b, c); }
static u128 f_tbx(u128 a, u128 b, u128 c)  { return spu_shufb_neon_tbx(a, b, c); }
static u128 f_same_lean(u128 a, u128 b, u128 c) { (void)b; return spu_shufb_neon_same_lean(a, c); }
static u128 f_same_tbx(u128 a, u128 b, u128 c)  { (void)b; return spu_shufb_neon_same_tbx(a, c); }
/* what the lifted code writes: the two source operands are the same expression, so the macro takes the one-register form */
static u128 f_macro_same(u128 a, u128 b, u128 c) { (void)b; u128 x = a; return spu_shufb(x, x, c); }
static const struct form k_forms[] = {
    { "spu_shufb", f_spu_shufb, 0 }, { "neon_old", f_old, 0 }, { "neon_lean", f_lean, 0 }, { "neon_tbx", f_tbx, 0 },
    { "neon_same_lean", f_same_lean, 1 }, { "neon_same_tbx", f_same_tbx, 1 }, { "spu_shufb(x,x,c)", f_macro_same, 1 } };
#else
static u128 f_macro_same(u128 a, u128 b, u128 c) { (void)b; u128 x = a; return spu_shufb(x, x, c); }
static const struct form k_forms[] = { { "spu_shufb", f_spu_shufb, 0 }, { "spu_shufb(x,x,c)", f_macro_same, 1 } };
#endif
#define NFORMS ((int)(sizeof k_forms / sizeof k_forms[0]))

static long s_cases, s_bad;
static int check(u128 a, u128 b, u128 c, const char* what) {
    const u128 y = spu_shufb_ref(a, b, c), ys = spu_shufb_ref(a, a, c);
    s_cases++;
    for (int f = 0; f < NFORMS; f++) {
        const u128 x = k_forms[f].fn(a, b, c);
        const u128 w = k_forms[f].same ? ys : y;
        if (memcmp(&x, &w, 16)) {
            if (s_bad++ < 8) {
                printf("test_spu_shufb: MISMATCH form %s (%s), case %ld\n  a=", k_forms[f].name, what, s_cases);
                for (int i = 0; i < 16; i++) printf("%02X", a._u8[i]);
                printf(" b="); for (int i = 0; i < 16; i++) printf("%02X", b._u8[i]);
                printf(" c="); for (int i = 0; i < 16; i++) printf("%02X", c._u8[i]);
                printf("\n  got "); for (int i = 0; i < 16; i++) printf("%02X", x._u8[i]);
                printf(" want "); for (int i = 0; i < 16; i++) printf("%02X", w._u8[i]);
                printf("  (host byte order)\n");
            }
            return 1;
        }
    }
    return 0;
}

static void rand_bytes(u128* v) { for (int i = 0; i < 16; i++) v->_u8[i] = (uint8_t)rnd(); }
/* 32 distinct bytes spread over a and b (a Fisher-Yates shuffle of a fresh byte set, never 0x00/0x80/0xFF
 * when `plain`), so any wrong source byte changes the result. */
static void distinct(u128* a, u128* b, int plain) {
    uint8_t pool[256]; int n = 0;
    for (int v = 0; v < 256; v++) if (!plain || (v != 0x00 && v != 0x80 && v != 0xFF)) pool[n++] = (uint8_t)v;
    for (int i = 0; i < 32; i++) {
        const int j = i + (int)(rnd() % (uint64_t)(n - i));
        const uint8_t t = pool[i]; pool[i] = pool[j]; pool[j] = t;
    }
    for (int i = 0; i < 16; i++) { a->_u8[i] = pool[i]; b->_u8[i] = pool[16 + i]; }
}
static uint8_t ctl_byte(void) {
    const uint64_t r = rnd();
    switch ((r >> 60) & 7) {
    case 0: case 1: return (uint8_t)r;                              /* any byte */
    case 2: case 3: return (uint8_t)((r >> 8) & 0x1F);              /* a plain selector 0..31 */
    case 4: return (uint8_t)(0x80 | ((r >> 8) & 0x3F));             /* 10xxxxxx -> 0x00 */
    case 5: return (uint8_t)(0xC0 | ((r >> 8) & 0x1F));             /* 110xxxxx -> 0xFF */
    case 6: return (uint8_t)(0xE0 | ((r >> 8) & 0x1F));             /* 111xxxxx -> 0x80 */
    default: return (uint8_t)(((r >> 8) & 0x1F) | (((r >> 16) & 3) << 5));   /* bit 7 clear, bits 5-6 free */
    }
}
#endif

int main(int argc, char** argv)
{
#if !defined(__SSE4_1__) && !defined(__ARM_NEON)
    (void)argc; (void)argv;
    puts("test_spu_shufb: built without SSE4.1 or NEON, nothing to compare");
    return 0;
#else
    const long random_cases = argc > 1 ? atol(argv[1]) : 2000000;
    if (argc > 2) s_rng ^= (uint64_t)atol(argv[2]) * 0xD1342543DE82EF95ull;      /* another seed */
    /* (1) every control value in every lane, the sources 32 distinct bytes */
    for (int pass = 0; pass < 8; pass++)
        for (int lane = 0; lane < 16; lane++)
            for (int v = 0; v < 256; v++) {
                u128 a, b, c;
                distinct(&a, &b, pass & 1);
                for (int i = 0; i < 16; i++) c._u8[i] = ctl_byte();
                c._u8[lane] = (uint8_t)v;
                check(a, b, c, "every value, distinct sources");
            }
    /* every value in every lane at once (all 256 rotations of the value ramp) */
    for (int rot = 0; rot < 256; rot++) {
        u128 a, b, c;
        distinct(&a, &b, 0);
        for (int i = 0; i < 16; i++) c._u8[i] = (uint8_t)(rot + 16 * i);
        check(a, b, c, "value ramp");
        for (int i = 0; i < 16; i++) c._u8[i] = (uint8_t)(rot + 17 * i);
        check(a, b, c, "value ramp 2");
    }
    /* (2) sources made of the special values (so a special result and a data byte can coincide) */
    for (int lane = 0; lane < 16; lane++)
        for (int v = 0; v < 256; v++)
            for (int rep = 0; rep < 8; rep++) {
                static const uint8_t sp[4] = { 0x00, 0x80, 0xFF, 0x7F };
                u128 a, b, c;
                for (int i = 0; i < 16; i++) { a._u8[i] = sp[rnd() & 3]; b._u8[i] = sp[rnd() & 3]; c._u8[i] = ctl_byte(); }
                c._u8[lane] = (uint8_t)v;
                check(a, b, c, "special-valued sources");
            }
    /* (3) random triples */
    for (long it = 0; it < random_cases; it++) {
        u128 a, b, c;
        rand_bytes(&a); rand_bytes(&b);
        if (it & 1) for (int i = 0; i < 16; i++) c._u8[i] = ctl_byte(); else rand_bytes(&c);
        check(a, b, c, "random");
    }
    if (s_bad) { printf("test_spu_shufb: FAILED, %ld of %ld cases, %d form(s)\n", s_bad, s_cases, NFORMS); return 1; }
    printf("test_spu_shufb: ok (%ld cases x %d form(s): every selector value in every lane + %ld random)\n", s_cases, NFORMS, random_cases);
    return 0;
#endif
}
