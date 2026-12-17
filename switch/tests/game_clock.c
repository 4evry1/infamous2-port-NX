/* Tests patch 0017's game_clock.c on a fake 4 GiB lazy guest window. test_game_clock.py builds this twice: for the
 * plain host, and with -D__SWITCH__ plus the hz_mman_query stub below. Usage: game_clock <log-file> */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
volatile int ps3_tb_scale_pct = 100;
void infamous2_gclock_frame(void);

static void wr32(uint32_t ea, uint32_t v) { vm_base[ea] = v >> 24; vm_base[ea + 1] = v >> 16; vm_base[ea + 2] = v >> 8; vm_base[ea + 3] = v; }
static uint32_t rd32(uint32_t ea) { return (uint32_t)vm_base[ea] << 24 | vm_base[ea + 1] << 16 | vm_base[ea + 2] << 8 | vm_base[ea + 3]; }
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float bitsf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static int fails;
static void expect(const char* what, int ok) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) fails++; }

#define COLE_PTR    0x00A6E9E4u
#define COLE        0x01000000u
#ifdef __SWITCH__
#include <hz_input_probe.h>
#include <hz_bertrand.h>
#include <hz_mission.h>
#include <hz_jump_trace.h>
static unsigned clock_samples, input_samples, mission_samples;
static int mission_valid;
void hz_bertrand_frame(void) { ++clock_samples; }
int hz_input_updates_enabled(void) { return 1; }
int hz_input_paused(void) { return 0; }
uint64_t hz_input_stamp(void) { return (uint64_t)input_samples << 32; }
void hz_input_frame(double time, int paused) { ++input_samples; }
int hz_mission_enabled(void) { return 1; }
void hz_mission_world(unsigned frame, unsigned ms, unsigned world, unsigned ui, int paused,
                      int valid, int x, int y, int z)
{
    ++mission_samples;
    mission_valid = valid && frame == input_samples && x == -17 && y == 23 && z == 8;
}
int hz_flow_enabled;
int hz_jump_active(void) { return 0; }
int hz_jump_mark(enum hz_jump_stage stage, unsigned skill, unsigned pc, unsigned value) { return 0; }
int hz_jump_return(unsigned event, unsigned skill, unsigned state) { return 0; }
void hz_flow_update(unsigned skill, unsigned state, int returned) {}
#endif
#define MODE_OFFSET 0x1CACu
#define MODE        (COLE + MODE_OFFSET)
#define STEP0       0x009A0AD4u
#define STEP1       0x009A0ADCu
#define GUARD       0x00B30E50u
#define LANES       0x00B30E60u

/* The 2 MiB slab the Switch stub reports as uncommitted. The log probes read the word just below it (1FFFFFC, aligned)
 * and the unaligned word across its edge (1FFFFFE: its last two bytes are the slab's first two). */
#define SLAB_LOW        0x02000000u
#define SLAB_HIGH       0x02200000u
#define COLE_IN_SLAB    SLAB_LOW
#define WORD_BELOW_SLAB 0x01FFFFFCu

#ifdef __SWITCH__
/* Stands in for switch/horizon's hz_mman_query: every guest address is committed except the slab above. */
int hz_mman_query(const void* address, int* committed)
{
    const uint64_t ea = (uint64_t)((const uint8_t*)address - vm_base);
    *committed = !(ea >= SLAB_LOW && ea < SLAB_HIGH);
    return 1;
}
#endif

int main(int argc, char** argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <log-file>\n", argv[0]); return 2; }
    vm_base = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (vm_base == MAP_FAILED) return 2;
    ppu_vm_size = 0;
    setenv("PS3_GAME_MOVE_DT_MS", "50", 1);
    setenv("PS3_PICKUP_ARRIVE_RADIUS", "5", 1);
    setenv("PS3_GCLOCK_LOG", argv[1], 1);
    setenv("PS3_GCLOCK_PROBE", "A6E9E4@1CAC:1x,9A0AD4:2,F0000000:1x,1FFFFFC:1x,1FFFFFE:1x", 1);

    wr32(COLE_PTR, COLE);
    wr32(MODE, 0xFFFFFFFFu);              /* idle */
    wr32(STEP0, fbits(1.0f / 15));
    wr32(STEP1, fbits(1.0f / 30));
    for (int l = 0; l < 4; l++) wr32(LANES + 4 * l, fbits(2.0f));
    vm_base[GUARD] = 1;                    /* the game built its 2.0 already */
#ifdef __SWITCH__
    wr32(COLE + 0x1560, fbits(-17.5f));
    wr32(COLE + 0x1564, fbits(23.5f));
    wr32(COLE + 0x1568, fbits(8.0f));
#endif

    infamous2_gclock_frame();
#ifdef __SWITCH__
    expect("clock publishes controller and world samples together",
           clock_samples == 1 && input_samples == 1 && mission_samples == 1 && mission_valid);
#endif
    expect("idle: step floats untouched", rd32(STEP0) == fbits(1.0f / 15) && rd32(STEP1) == fbits(1.0f / 30));
    int lanes_ok = 1; for (int l = 0; l < 4; l++) lanes_ok &= rd32(LANES + 4 * l) == fbits(5.0f);
    expect("arrival radius 2.0 -> 5.0 in all lanes", lanes_ok);
    expect("guard stays set", vm_base[GUARD] == 1);

    wr32(MODE, 0);                         /* a scripted move starts */
    infamous2_gclock_frame();
    expect("move: both step floats 50 ms", rd32(STEP0) == fbits(0.05f) && rd32(STEP1) == fbits(0.05f));
    wr32(STEP1, fbits(0.07f));             /* someone else rewrites one */
    infamous2_gclock_frame();
    expect("move: reasserted over a foreign write", rd32(STEP1) == fbits(0.05f));
    wr32(MODE, 0xFFFFFFFFu);               /* move over */
    infamous2_gclock_frame();
    expect("move over: gameplay step back to 1/15", rd32(STEP0) == fbits(1.0f / 15));
    expect("move over: other step back to the foreign 70 ms", rd32(STEP1) == fbits(0.07f));

    wr32(MODE, 3);                         /* a stuck move: hits the 80-frame cap */
    for (int i = 0; i < 85; i++) infamous2_gclock_frame();
    expect("stuck move: capped, step back to 1/15", rd32(STEP0) == fbits(1.0f / 15));
    wr32(MODE, 0xFFFFFFFFu); infamous2_gclock_frame();
    wr32(MODE, 0); infamous2_gclock_frame();
    expect("after idle once: a new move gets 50 ms again", rd32(STEP0) == fbits(0.05f));
    wr32(MODE, 0xFFFFFFFFu); infamous2_gclock_frame();

    vm_base[GUARD] = 0;                    /* the game has not built its radius yet */
    for (int l = 0; l < 4; l++) wr32(LANES + 4 * l, 0);
    infamous2_gclock_frame();
    lanes_ok = 1; for (int l = 0; l < 4; l++) lanes_ok &= rd32(LANES + 4 * l) == fbits(5.0f);
    expect("unbuilt: lanes set to 5.0", lanes_ok);
    expect("unbuilt: guard set after the lanes", vm_base[GUARD] == 1);
    printf("radius lane0 = %g\n", (double)bitsf(rd32(LANES)));

#ifdef __SWITCH__
    {   /* Cole's mode word lies in the uncommitted slab and reads "moving" if anyone could read it: no move may start. */
        const uint32_t step0 = rd32(STEP0), step1 = rd32(STEP1);
        wr32(COLE_PTR, COLE_IN_SLAB);
        wr32(COLE_IN_SLAB + MODE_OFFSET, 0);
        infamous2_gclock_frame();
        expect("switch: mode word in an uncommitted slab: no move starts", rd32(STEP0) == step0 && rd32(STEP1) == step1);
        wr32(COLE_PTR, COLE);              /* back to the committed Cole */
    }
#endif

    /* The last log line's probe columns: a word above the guest window, one below the slab, one across its edge. */
    wr32(WORD_BELOW_SLAB, 0x11223344u);
    vm_base[SLAB_LOW] = 0;
    vm_base[SLAB_LOW + 1] = 0;
    infamous2_gclock_frame();

    printf("%s (%d failed)\n", fails ? "SMOKE_FAIL" : "SMOKE_PASS", fails);
    return fails ? 1 : 0;
}
