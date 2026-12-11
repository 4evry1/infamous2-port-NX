/* stubs_ez.c -- the runtime symbols the lifted edgezlib module (image 1) refers to, for the host replay harness.
 * A channel access, a stop or a halt in the code under test is not modelled: it records itself and unwinds the whole call (longjmp),
 * so the harness can tell "the lifted code took an error / assert / printf path" from "it returned normally". */
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <setjmp.h>

volatile int g_spu_direct = 1;
volatile int g_spu_const_bi = 0;
volatile int g_spu_jobrec_mode = 0;
uint8_t g_spu_stack_reset_hint[1024];
uint32_t g_spu_depth_max_pub = 1000;
int g_spu_drain_inline = 0, g_spu_fastch = 0, g_spu_rdch_inline = 0, g_spu_wrch_inline = 0;
int g_h_stop;

/* the harness arms ez_jb before a call; any effect the replay does not model lands here */
jmp_buf ez_jb;
int ez_jb_armed;
const char* ez_effect;                  /* what interrupted the call: "stop", "halt", "wrch", "rdch", "rchcnt", "indirect" */
unsigned ez_effect_ch;

static void effect(const char* what, unsigned ch)
{
    ez_effect = what; ez_effect_ch = ch;
    if (ez_jb_armed) longjmp(ez_jb, 1);
    fprintf(stderr, "stubs_ez: %s outside a call\n", what);
    abort();
}

/* spu_drain_call, spu_indirect_branch and the channel functions (spu_rdch, spu_wrch, spu_rchcnt: they record a trace and go on) are in
 * ez_harness.c (they need the engine's function registry and the context type) */
void spu_halt(void* c) { (void)c; effect("halt", 0); }
void spu_stop(void* c) { (void)c; effect("stop", 0); }
void spu_wrch_cmd_fast(void* c, uint32_t v) { (void)c; (void)v; effect("wrch-cmd", 0x15); }
void spu_wrch_tagupd_fast(void* c, uint32_t v) { (void)c; (void)v; effect("wrch-tag", 0x17); }
