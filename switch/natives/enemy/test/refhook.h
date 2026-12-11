/* refhook.h: the reference TU (the lifted function closure, no hooks) logs the local-store lines it reads, for the fuzzer to mutate */
#ifndef REFHOOK_H
#define REFHOOK_H
#include <stdint.h>
extern uint32_t g_rl[16384];
extern int g_rl_n, g_rl_on;
static inline u128 logged_read(const spu_context* c, uint32_t a)
{
    if (g_rl_on && g_rl_n < 16384) g_rl[g_rl_n++] = a & 0x3FFF0u;
    return spu_ls_read128(c, a);
}
#define spu_ls_read128 logged_read
#endif
