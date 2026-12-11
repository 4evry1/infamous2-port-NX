// PS3_MAIN_SCAN_NATIVE, through the real path.
//
//   guest side : the four lifted job-scan functions of the live lift with their hook entries (hot.cpp, extracted verbatim:
//                func_0038ABF8, 00032F24, 00323D8C, 0029A8EC), called the way their callers call them
//   runtime    : ppu_loader.cpp as it is: the guest accessors (vm_read* out of line, the page map, the gate), the hook registry
//                (ppu_hook_register / ppu_hook_set / ppu_hook_exists), ppu_hook_call, ps3_indirect_call, spu_coh_pmap_init
//   hooks      : the header under test (ppu_scan_native.h, or a mutant of it) compiled into THIS TU in the namespace ppsn_t; its
//                ppu_scan_native_init (the same code ppu_run calls) installs them through the real registry
//
// Old versus new: every trial builds a guest world (objects, tokens, sync rows, job and entity objects, a list for the drain,
// a stack with live words around it), runs the lifted function with NO hook (the lifted code alone), restores the memory and runs it
// again with a random subset of the four hooks installed, and compares the whole context (gpr, fpr, vr, cr, lr, ctr, xer, ...), every
// byte of the world and the stack, and the log of the guest functions it called (their arguments and results).
//
// usage: test_scan_real <mode> [--trials N] [--seed S]
//   equiv    : the equivalence trials (default)                     [expects: all identical, hooks used]
//   nohook   : same, the hooks are never installed                  [negative control: must FAIL (hooks not used)]
//   swap     : hooks installed in the wrong slots                   [negative control: must FAIL (results differ)]
//   off      : PS3_MAIN_SCAN_NATIVE=0 from the environment           [no hook may run]
//   spin     : the drain waits for a writer thread (all pending)     [native idle scan; PS3_MAIN_SCAN_IDLE_SLEEP_US=n: with sleeps]
//   unit     : slot_to_object against the lifted rotate/mask formula, the vector row minimum against the scalar one
//   lod      : the animation LOD (HZ_ANIM_LOD, HZ_ANIM_LOD_TIMEBASE_OK from the environment; expectations follow the setting): the
//              decision at the count-0 call of func_00032F24 against the lifted function, and the func_000323C8 diagnostic
#include "ppu_recomp.h"
#include "ps3emu/ppu_hooks.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <sys/mman.h>
#include <signal.h>
#include <unistd.h>

extern "C" {
uint8_t* vm_base;
extern int vm_inline_ok;
extern uint32_t ppu_vm_size;
extern uint32_t ppu_hle_inject_base;
void ppu_mm_gate_refresh(void);
void spu_coh_pmap_init(uint32_t lo, uint32_t hi, uint32_t wlo, uint32_t whi);
}
extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
extern "C" constinit PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);

// the header under test, in a private namespace with private entry points
#define ppsn ppsn_t
#define ppu_scan_native_init ppu_scan_native_init_t
#define ppu_scan_native_stats ppu_scan_native_stats_t
#define ppu_scan_native_report ppu_scan_native_report_t
#define ppu_scan_native_lod_stats ppu_scan_native_lod_stats_t
#define ppu_anim_lod_note_323c8 ppu_anim_lod_note_323c8_t
#define ppu_anim_lod_diag ppu_anim_lod_diag_t
#include SCAN_HEADER

void func_0038ABF8(ppu_context*);
void func_00032F24(ppu_context*);
void func_00323D8C(ppu_context*);
void func_0029A8EC(ppu_context*);
static void (*const kFn[4])(ppu_context*) = { func_0038ABF8, func_00032F24, func_00323D8C, func_0029A8EC };

static int g_pass, g_fail;
#define CHECK(cond, ...) do { if (cond) { g_pass++; } else { g_fail++; if (g_fail < 40) { printf("  FAIL %s:%d: %s -- ", __FILE__, __LINE__, #cond); printf(__VA_ARGS__); printf("\n"); } } } while (0)

// ------------------------------------------------------------------------------------------------ rng
struct Rng {
    uint64_t s;
    uint64_t next() { uint64_t z = (s += 0x9E3779B97F4A7C15ull); z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull; z = (z ^ (z >> 27)) * 0x94D049BB133111EBull; return z ^ (z >> 31); }
    uint32_t below(uint32_t n) { return (uint32_t)(next() % n); }
    bool chance(unsigned pct) { return below(100) < pct; }
};

// ------------------------------------------------------------------------------------------------ the guest world
static const uint32_t TB = 0x00508000u;                  // object table: slot s lives at TB + s * 0x180
static const uint32_t SYNCB = 0x00600000u, TOKB = 0x00700000u, JOBB = 0x00800000u, ENTB = 0x00B00000u, MGR = 0x00C00000u;
static const uint32_t TABP1 = 0x0099F698u, TABP2 = 0x009A8CB8u, CHAINP = 0x009A8C7Cu, CHAINH = 0x009A9000u;
static const uint32_t TOCV1 = 0x009D37B8u, TOCV2 = 0x009D3B44u;
static const uint32_t STK_LO = 0xD0F00000u, STK_SZ = 0x10000u;
static const uint32_t OBJV = ENTB + 0x2000, VT = ENTB + 0x2100, OPD = ENTB + 0x2200, CODE = 0x00ABC000u;
struct Reg { uint32_t base, size; };
static const Reg REG[] = { { TB - 0x3000, 0x6000 }, { SYNCB, 0x1000 }, { TOKB, 0x1000 }, { JOBB, 0x4000 }, { ENTB, 0x4000 },
                           { 0x0099F000, 0x1000 }, { 0x009A8000, 0x2000 }, { 0x009D3000, 0x1000 }, { MGR, 0x1000 },
                           { MGR + 0x40000u, 0x1000 }, { STK_LO, STK_SZ },
                           { 0x7000, 0x2000 },        // the null-page stack of the out-of-range trials: the flat VM keeps what is stored there
                           { 0x00A6E000, 0x1000 }, { 0x00D00000, 0x8000 } };   // the LOD trials: the word that holds Cole's pointer; the owners, Cole, the frame stamp record
static const int NREG = (int)(sizeof REG / sizeof REG[0]);

static void p8(uint32_t ea, uint8_t v) { vm_base[ea] = v; }
static void p16(uint32_t ea, uint16_t v) { vm_base[ea] = (uint8_t)(v >> 8); vm_base[ea + 1] = (uint8_t)v; }
static void p32(uint32_t ea, uint32_t v) { p16(ea, (uint16_t)(v >> 16)); p16(ea + 2, (uint16_t)v); }
static uint8_t g8(uint32_t ea) { return vm_base[ea]; }
static uint16_t g16(uint32_t ea) { return (uint16_t)((vm_base[ea] << 8) | vm_base[ea + 1]); }
static uint32_t g32(uint32_t ea) { return ((uint32_t)g16(ea) << 16) | g16(ea + 2); }

static void world_clear()
{
    for (const Reg& r : REG) memset(vm_base + r.base, 0, r.size);
    p32(TABP1, TB); p32(TABP2, TB); p32(CHAINP, CHAINH); p32(TOCV1, 0x009A75F8u); p32(TOCV2, 0x009B0C78u);
    p32(OBJV, VT); p32(VT + 0xA4, OPD); p32(VT + 0xB4, OPD); p32(OPD, CODE); p32(OPD + 4, 0x009DB730u);
}

struct Snap { std::vector<uint8_t> mem; };
static void snap_take(Snap& s) { s.mem.clear(); for (const Reg& r : REG) s.mem.insert(s.mem.end(), vm_base + r.base, vm_base + r.base + r.size); }
static void snap_put(const Snap& s) { size_t o = 0; for (const Reg& r : REG) { memcpy(vm_base + r.base, s.mem.data() + o, r.size); o += r.size; } }

// the rows of the SPU-written sync block, one object, one token
static int g_wait_bias = 0;                          // percent of rows built behind their ticket (the running case)
static void fill_row(Rng& g, uint32_t ea, uint32_t ticket)
{
    p16(ea, (uint16_t)g.next());
    uint16_t lane[7];
    uint32_t mode = g.below(8);
    if ((int)g.below(100) < g_wait_bias) mode = g.chance(50) ? 6 : 7;
    for (int i = 0; i < 7; i++) {
        switch (mode) {
        case 0: case 1: lane[i] = (uint16_t)std::min<uint32_t>(0xFFFF, ticket + g.below(3)); break;                  // done
        case 2: case 3: lane[i] = (uint16_t)std::min<uint32_t>(0xFFFF, ticket + 1 + g.below(5)); break;
        case 4: lane[i] = (uint16_t)g.next(); break;
        case 5: lane[i] = 0xFFFF; break;
        case 6: lane[i] = 0; break;
        default: lane[i] = (uint16_t)(ticket + g.below(3) - 1); break;                                               // around the ticket
        }
    }
    if (mode == 1 || mode == 3) { const int k = (int)g.below(7); lane[k] = (uint16_t)(ticket ? ticket - 1 - g.below(std::min<uint32_t>(ticket, 3)) : 0xFFFF); }   // one lane behind
    if (mode == 0 && g.chance(30)) lane[g.below(7)] = (uint16_t)ticket;
    for (int i = 0; i < 7; i++) p16(ea + 2 + 2 * (uint32_t)i, lane[i]);
}
static uint32_t pick_ticket(Rng& g)
{
    switch (g.below(6)) { case 0: return 0; case 1: return 1; case 2: return 0xFFFF; case 3: return 0x7FFF; default: return g.below(65536); }
}
struct Slot { uint32_t obj, sync, ticket; uint8_t gen; int idx; };
// slot idx: object at TB + idx * 0x180, its sync block k; the token's generation matches row 0, row 1, both or neither
static Slot make_slot(Rng& g, int idx, uint32_t ticket, int match /*0 none 1 row0 2 row1 3 both*/, int k = -1)
{
    Slot s; s.idx = idx; s.obj = (uint32_t)((int64_t)TB + (int64_t)idx * 0x180); s.ticket = ticket;
    s.gen = (uint8_t)(1 + g.below(250));
    if (k < 0) k = (int)g.below(4);
    s.sync = SYNCB + 0x100u * (uint32_t)k + (g.chance(8) ? 1u + g.below(7) : 0u);
    const uint8_t other = (uint8_t)(s.gen + 1 + g.below(200));
    p32(s.obj + 0x80, s.sync);
    p8(s.obj + 0xB8, (match & 1) ? s.gen : other);
    p8(s.obj + 0xD4, (match & 2) ? s.gen : (uint8_t)(other + 3));
    for (int r = 0; r < 2; r++) fill_row(g, s.sync + 0x40 + 16u * (uint32_t)r, ticket);
    return s;
}
static void make_token(uint32_t ea, int idx, uint8_t gen, uint32_t ticket) { p8(ea, (uint8_t)idx); p8(ea + 1, gen); p16(ea + 2, (uint16_t)ticket); }

// ------------------------------------------------------------------------------------------------ the guest functions the four call
static std::vector<uint64_t> g_log;
static std::vector<int> g_pending_nodes;           // drain trials: advance() completes these at the end of a pass
static uint32_t g_virt_ret;
static std::vector<std::pair<uint32_t, uint32_t>> g_pend_rows;   // (row ea, ticket) of the drain's pending nodes
static void advance_world();
extern "C" void scan_stub_effect(ppu_context* ctx, uint32_t addr)
{
    if (g_log.size() > 4000000) { fprintf(stderr, "RUNAWAY: a guest function called its callees more than 800000 times in one run\n"); fflush(stderr); _exit(3); }   // a mutant (or a bug) that makes the lifted loop endless
    g_log.push_back(addr); g_log.push_back(ctx->gpr[3]); g_log.push_back(ctx->gpr[4]); g_log.push_back(ctx->lr); g_log.push_back(ctx->gpr[1] & 0xFFFFFFFFull);
    ctx->gpr[3] = (ctx->gpr[3] + addr) * 0x2545F4914F6CDD1Dull >> 7;
    ctx->gpr[4] ^= addr; ctx->gpr[0] = addr;
    if (addr == 0x006976C0u) {
        static long passes = 0;
        if (++passes > 200000000 && getenv("SCAN_PROGRESS")) {
            fprintf(stderr, "[spin] drain pass %ld: list first=%08x last=%08x pend=%zu\n", passes, g32(MGR + 0x40144), g32(MGR + 0x40148), g_pend_rows.size());
            for (uint32_t N = g32(MGR + 0x40144), k = 0; N && k < 8; N = g32(N + 0x20), k++) fprintf(stderr, "  node %08x tok idx %d gen %02x tk %04x\n", N, (int8_t)g8(N + 0x18), g8(N + 0x19), g16(N + 0x1A));
            { const uint32_t N = g32(MGR + 0x40144); const int idx = (int8_t)g8(N + 0x18); const uint32_t obj = (uint32_t)((int64_t)TB + (int64_t)idx * 0x180);
              fprintf(stderr, "  obj %08x gen0 %02x gen1 %02x base %08x tab %08x\n", obj, g8(obj + 0xB8), g8(obj + 0xD4), g32(obj + 0x80), g32(TABP2));
              for (int r = 0; r < 2; r++) { const uint32_t ea = g32(obj + 0x80) + 0x40 + 16 * r; fprintf(stderr, "  row%d @%08x:", r, ea); for (int l = 0; l < 8; l++) fprintf(stderr, " %04x", g16(ea + 2 * l)); fprintf(stderr, "\n"); } }
            abort();
        }
        advance_world();
    }       // the end of a drain pass: the SPUs have made progress
}
static uint32_t g_nested_c8_job;                     // LOD trials: the owner's virtual call (run by the lifted count-0 body) reports func_000323C8 for this job
static void test_virtual(ppu_context* ctx)
{
    g_log.push_back(0xABC000u); g_log.push_back(ctx->gpr[3]); g_log.push_back(ctx->gpr[4]); g_log.push_back(ctx->gpr[1] & 0xFFFFFFFFull);
    if (g_nested_c8_job) { ppu_context c = *ctx; c.gpr[2] = 0x009DB730ull; c.gpr[3] = g_nested_c8_job; if (ppu_anim_lod_diag_t) ppu_anim_lod_note_323c8_t(&c); }
    ctx->gpr[3] = g_virt_ret;
}

// ------------------------------------------------------------------------------------------------ bounded guest memory
// Only the regions above are mapped.  A guest pointer anywhere else (a garbage register, a table that is not there) takes a
// fault: the page is mapped zero-filled, at most DEMAND_MAX of them, and given back after every run, so that every run sees
// the same zeros and a runaway guest loop that stores through garbage fails fast instead of eating the machine's memory.
static const unsigned DEMAND_MAX = 4096;
static uint32_t g_dem[DEMAND_MAX]; static volatile unsigned g_ndem;
static void segv_demand(int, siginfo_t* si, void*)
{
    const uintptr_t a = (uintptr_t)si->si_addr, b = (uintptr_t)vm_base;
    if (a < b || a >= b + 0x100010000ull) { signal(SIGSEGV, SIG_DFL); return; }             // a real crash: the default action on return
    if (g_ndem >= DEMAND_MAX) { static const char m[] = "RUNAWAY: a guest loop touched more than 4096 pages outside the test's regions\n"; if (write(2, m, sizeof m - 1) < 0) {} _exit(3); }
    const uint32_t page = (uint32_t)((a - b) >> 12);
    mprotect(vm_base + ((uint64_t)page << 12), 4096, PROT_READ | PROT_WRITE);
    g_dem[g_ndem++] = page;
}
static void release_demand()
{
    for (unsigned i = 0; i < g_ndem; i++) { madvise(vm_base + ((uint64_t)g_dem[i] << 12), 4096, MADV_DONTNEED); mprotect(vm_base + ((uint64_t)g_dem[i] << 12), 4096, PROT_NONE); }
    g_ndem = 0;
}

// ------------------------------------------------------------------------------------------------ trials
struct Trial { int fn; ppu_context ctx; std::vector<std::pair<uint32_t, uint32_t>> nodes_sync; };

static void advance_world()
{
    for (auto& pr : g_pend_rows) for (int i = 0; i < 7; i++) p16(pr.first + 2 + 2 * (uint32_t)i, (uint16_t)std::min<uint32_t>(0xFFFF, pr.second + 1));
    g_pend_rows.clear();
}

static uint32_t pick_sp(Rng& g, uint32_t& pm_page_mode)
{
    uint32_t sp;
    pm_page_mode = 0;
    const uint32_t r = g.below(100);
    if (r < 2) sp = 0x00008000u + (g.below(0x100) & ~15u);                     // the null page: out of the gate range
    else if (r < 12) sp = STK_LO + 0x4000u + 0x1000u * g.below(4) - (g.below(0x1D0) & ~15u);   // a frame across a page boundary
    else sp = STK_LO + 0x2000u + (g.below(0xC000) & ~15u);
    if (g.chance(10)) pm_page_mode = 1 + g.below(2);                           // page map: not fast
    return sp;
}

static void rand_ctx(Rng& g, ppu_context& c)
{
    memset(&c, 0, sizeof c);
    for (int i = 0; i < 32; i++) { c.gpr[i] = g.next(); if (g.chance(50)) c.gpr[i] &= 0xFFFFFFFFull; }
    for (int i = 0; i < 32; i++) { const uint64_t a = g.next(); memcpy(&c.fpr[i], &a, 8); }
    for (int i = 0; i < 32; i++) { const uint64_t a = g.next(), b = g.next(); memcpy(&c.vr[i], &a, 8); memcpy((uint8_t*)&c.vr[i] + 8, &b, 8); }
    c.cr = (uint32_t)g.next(); c.lr = 0x10000u + (uint32_t)(g.next() & 0xFFFFC); c.ctr = g.next(); c.xer = 0; c.vscr = 0x00010000u;
    c.thread_id = 1;
    c.gpr[2] = g.chance(88) ? 0x009DB730ull : (uint64_t)(0x009DB730u + 16u * g.below(64));
}
static uint64_t hi_garbage(Rng& g, uint32_t v) { return g.chance(10) ? ((uint64_t)(uint32_t)g.next() << 32) | v : (uint64_t)v; }

static void build_trial(Rng& g, Trial& t, uint32_t& pm_mode, int forced_fn)
{
    world_clear();
    g_pend_rows.clear();
    t.fn = forced_fn >= 0 ? forced_fn : (int)g.below(4);
    g_wait_bias = t.fn == 1 ? 45 : t.fn == 2 ? 65 : 0;
    rand_ctx(g, t.ctx);
    uint32_t sp = pick_sp(g, pm_mode);
    if (t.fn == 3 && sp < 0x10000u) sp = STK_LO + 0x6000u;          // the drain keeps a cursor on the stack: with the stores dropped (null page) the lifted loop never ends
    t.ctx.gpr[1] = sp;
    if (t.fn == 3) t.ctx.gpr[2] = 0x009DB730ull;                      // the drain reads its tables through the TOC: with a wrong one the LIFTED loop walks garbage forever (it dirties pages until the cgroup kills it)
    g_virt_ret = g.below(3);
    const uint32_t tk = pick_ticket(g);
    const int idx = (int)g.below(64) - 32;
    const int match = (int)g.below(10) < 4 ? 1 : (int)g.below(10) < 6 ? 2 : (int)g.below(10) < 2 ? 3 : 0;
    if (g.chance(25)) t.ctx.gpr[27 + g.below(5)] = (uint64_t)STK_LO + g.below(STK_SZ);   // callee-saves that look like pointers
    switch (t.fn) {
    case 0: {                                                                       // func_0038ABF8(obj, token)
        Slot s = make_slot(g, idx, tk, match);
        const uint32_t tok = TOKB + 0x40u * g.below(32) + (g.chance(5) ? 1u : 0u);
        make_token(tok, idx, s.gen, tk);
        t.ctx.gpr[3] = hi_garbage(g, s.obj); t.ctx.gpr[4] = hi_garbage(g, tok);
        if (g.chance(5)) t.ctx.gpr[4] = (uint64_t)sp - 0x80 - 1 + g.below(3) * 8;       // a token whose generation byte is a frame word: aliasing
        if (g.chance(3)) t.ctx.gpr[3] = (uint64_t)sp - 0x80 - 0xB8 + 8 * g.below(2);   // an object whose generation byte is a frame word
        break; }
    case 1: case 2: {                                                               // func_00032F24(job) / func_00323D8C(entity)
        const uint32_t P = JOBB + 0x700u * g.below(8);
        Slot s = make_slot(g, idx, tk, match);
        const bool minus1 = g.chance(10);
        make_token(P + 0x610, minus1 ? -1 : idx, s.gen, tk);
        p8(P + 0x66C, g.chance(14) ? 0 : (uint8_t)(1 + g.below(9)));
        p32(P + 0x618, OBJV);                                                       // the count-0 path's virtual call
        if (g.chance(2)) p32(OBJV, 0);
        t.ctx.gpr[31] = g.next(); t.ctx.gpr[29] = g.next(); t.ctx.gpr[30] = g.next();
        if (t.fn == 1) {
            t.ctx.gpr[3] = hi_garbage(g, P);
            if (g.chance(4)) t.ctx.gpr[3] = (uint64_t)sp - 0x66C - 0x70 + 8 * g.below(3);        // the count byte inside the frame
            if (sp >= STK_LO && g.chance(5)) {      // the count byte IS a byte the saved LR lands on: the lifted order stores it, then loads it
                const uint32_t fb = sp - 0x90u, Pa = fb + 0xA0u - 0x66Cu;
                p8(fb + 0xA0u, 7);                  // what the word held before the call: a count that would send a naive native down the fast path
                make_token(fb + 0x44u, idx, s.gen, tk); p32(fb + 0x4Cu, OBJV);
                t.ctx.lr = 0x1234; t.ctx.gpr[3] = Pa;
            }
        }
        else {
            const uint32_t E = ENTB + 0x400u * g.below(4);
            p32(E, OBJV);
            p32(E + 0x190, g.chance(6) ? 0 : P);
            p32(E + 0x1D8, g.chance(12) ? 1 + g.below(3) : 0);
            p32(E + 0x1B4, g.chance(30) ? E : 0); p32(E + 0x1B8, g.chance(30) ? E : 0); p32(E + 0x1BC, g.chance(30) ? E : 0);
            t.ctx.gpr[3] = hi_garbage(g, E);
            if (g.chance(3)) t.ctx.gpr[3] = (uint64_t)sp - 0x1D8 - 0x40 + 8 * g.below(8);          // entity words inside the frames: aliasing
            if (sp >= STK_LO && g.chance(5)) {      // E+0x1D8 IS a word the lifted order has stored before it loads it (r1, r27, the saved LR: nonzero)
                const uint32_t fa = sp - 0xA0u, slots[3] = { fa, fa + 0x78u, fa + 0xB0u };
                const uint32_t sl = slots[g.below(3)] + 4u, Ea = sl - 0x1D8u;
                p32(Ea + 0x190u, P);                // zero before the call: a naive native reads "no virtual call" and goes on
                t.ctx.gpr[27] = 1 + g.below(1000); t.ctx.lr = 0x1234;
                t.ctx.gpr[3] = Ea;
            }
        }
        break; }
    default: {                                                                      // func_0029A8EC(manager)
        p32(MGR + 0x40000u + 0x144, 0);                                             // the list's first / last words at MGR+0x40144
        const int n = g.chance(8) ? 0 : 1 + (int)g.below(4);
        std::vector<uint32_t> nodes;
        for (int i = 0; i < n; i++) {                                               // distinct slots and sync blocks: no node shares a row
            const uint32_t N = TOKB + 0x80u * (uint32_t)i;
            const int ni = 4 * i - 6 + (int)g.below(3);
            const uint32_t ntk = pick_ticket(g);
            const uint32_t kind = g.below(10);                                      // 0 slot -1, 1-2 stale, 3-9 whatever the row says
            Slot s = make_slot(g, ni, ntk, kind < 3 ? 0 : 1 + (int)g.below(3), i);
            if (kind == 0) make_token(N + 0x18, -1, s.gen, ntk);
            else if (kind < 3) make_token(N + 0x18, ni, (uint8_t)(s.gen + 77), ntk);
            else make_token(N + 0x18, ni, s.gen, ntk);
            p32(N + 0x14, 0);
            nodes.push_back(N);
        }
        // what each node really is, from the memory just built: pending ones are finished by advance_world at the end of a pass
        bool any_ready = n == 0;
        for (uint32_t N : nodes) {
            const uint32_t tok = N + 0x18;
            const int idx = (int8_t)g8(tok);
            if (idx == -1) { any_ready = true; continue; }
            const uint32_t obj = (uint32_t)((int64_t)TB + (int64_t)idx * 0x180), gen = g8(tok + 1), tk = g16(tok + 2);
            int row = g8(obj + 0xB8) == gen ? 0 : g8(obj + 0xD4) == gen ? 1 : -1;
            if (row < 0) { any_ready = true; continue; }
            const uint32_t ea = g32(obj + 0x80) + 0x40 + 16u * (uint32_t)row;
            uint32_t mn = 0xFFFF; for (int l = 0; l < 7; l++) mn = std::min<uint32_t>(mn, g16(ea + 2 + 2 * (uint32_t)l));
            if (mn >= tk) any_ready = true; else g_pend_rows.push_back({ ea, tk });
        }
        if (getenv("SCAN_PROGRESS") && atol(getenv("SCAN_PROGRESS")) == 1) { fprintf(stderr, "  build: %zu nodes, ready %d, pend", nodes.size(), (int)any_ready); for (auto& pr : g_pend_rows) fprintf(stderr, " (%08x,%04x)", pr.first, pr.second); fprintf(stderr, "\n"); }
        if (!any_ready) make_token(nodes[0] + 0x18, -1, 1, 1);      // the idle scan needs one finished entry to hand over; the pending ones are finished by advance_world      // the drain needs one finished entry to end
        uint32_t prev = 0, first = 0;
        for (size_t i = 0; i < nodes.size(); i++) {
            const uint32_t N = nodes[i];
            p32(N + 0x20, i + 1 < nodes.size() ? nodes[i + 1] : 0);
            p32(N + 0x24, prev);
            if (!first) first = N;
            prev = N;
        }
        p32(MGR + 0x40000u + 0x144, first); p32(MGR + 0x40000u + 0x148, prev);
        t.ctx.gpr[3] = hi_garbage(g, MGR);
        break; }
    }
}

// registers, memory and the call log of one run
struct Result { ppu_context ctx; Snap mem; std::vector<uint64_t> log; };
static void set_pm(uint32_t sp, uint32_t mode)
{
    if (!mode) return;
    for (uint32_t a = (sp - 0x400) >> 12; a <= (sp + 0x100) >> 12; a++) if (a >= 0x10) g_ppu_st_pmap[a] = (unsigned char)(mode == 1 ? 0 : 2);
}
static void restore_pm(uint32_t sp, uint32_t mode)
{
    if (!mode) return;
    for (uint32_t a = (sp - 0x400) >> 12; a <= (sp + 0x100) >> 12; a++) if (a >= 0x10 && a < 0xE0000) g_ppu_st_pmap[a] = 1;
}
static void run_one(const Trial& t, const Snap& world, uint32_t pm_mode, Result& r)
{
    snap_put(world);
    r.ctx = t.ctx; g_log.clear();
    g_trampoline_fn = 0;
    set_pm((uint32_t)t.ctx.gpr[1], pm_mode);
    kFn[t.fn](&r.ctx);
    while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(&r.ctx); }
    restore_pm((uint32_t)t.ctx.gpr[1], pm_mode);
    snap_take(r.mem); r.log = g_log;
    release_demand();
}

static std::string diff_results(const Result& a, const Result& b)
{
    char buf[512];
    for (int i = 0; i < 32; i++) if (a.ctx.gpr[i] != b.ctx.gpr[i]) { snprintf(buf, sizeof buf, "gpr[%d] %016llx vs %016llx", i, (unsigned long long)a.ctx.gpr[i], (unsigned long long)b.ctx.gpr[i]); return buf; }
    if (memcmp(&a.ctx, &b.ctx, sizeof a.ctx)) { snprintf(buf, sizeof buf, "ctx differs outside gpr (cr %08x/%08x lr %llx/%llx ctr %llx/%llx)", a.ctx.cr, b.ctx.cr, (unsigned long long)a.ctx.lr, (unsigned long long)b.ctx.lr, (unsigned long long)a.ctx.ctr, (unsigned long long)b.ctx.ctr); return buf; }
    size_t o = 0;
    for (const Reg& r : REG) {
        if (memcmp(a.mem.mem.data() + o, b.mem.mem.data() + o, r.size)) {
            size_t k = 0; while (a.mem.mem[o + k] == b.mem.mem[o + k]) k++;
            snprintf(buf, sizeof buf, "memory differs at 0x%08x: %02x vs %02x", r.base + (uint32_t)k, a.mem.mem[o + k], b.mem.mem[o + k]); return buf;
        }
        o += r.size;
    }
    if (a.log != b.log) { snprintf(buf, sizeof buf, "call log differs (%zu vs %zu words)", a.log.size(), b.log.size()); return buf; }
    return "";
}

static void set_hooks(unsigned mask, bool swap)
{
    for (int f = 0; f < 4; f++) {
        ppu_hook_fn fn = (mask >> f) & 1 ? ppsn_t::kHook[swap ? (f + 1) & 3 : f] : nullptr;
        ppu_hook_set(ppsn_t::kAddr[f], fn);
    }
}

static int equiv(uint64_t seed, long trials, bool nohook, bool swap)
{
    Rng g{seed};
    long diff = 0, ran[4] = {0, 0, 0, 0};
    uint64_t before[48], after[48];
    ppu_scan_native_stats_t(before);
    for (long n = 0; n < trials; n++) {
        Trial t; uint32_t pm_mode;
        if (getenv("SCAN_PROGRESS") && n % atol(getenv("SCAN_PROGRESS")) == 0) { fprintf(stderr, "[progress] trial %ld\n", n); }
        build_trial(g, t, pm_mode, (int)(n % 4));
        if (getenv("SCAN_ONLY") && n != atol(getenv("SCAN_ONLY"))) { g.below(15); continue; }
        if (getenv("SCAN_ONLY")) fprintf(stderr, "[only] trial %ld fn %d r1 %llx r3 %llx r4 %llx r2 %llx lr %llx pm %u virt %u\\n", n, t.fn, (unsigned long long)t.ctx.gpr[1], (unsigned long long)t.ctx.gpr[3], (unsigned long long)t.ctx.gpr[4], (unsigned long long)t.ctx.gpr[2], (unsigned long long)t.ctx.lr, pm_mode, g_virt_ret);
        Snap world; snap_take(world);
        std::vector<std::pair<uint32_t, uint32_t>> pend = g_pend_rows;
        Result a, b;
        if (getenv("SCAN_PROGRESS") && atol(getenv("SCAN_PROGRESS")) == 1) fprintf(stderr, "[progress] trial %ld fn %d run A\n", n, t.fn);
        set_hooks(0, false);
        run_one(t, world, pm_mode, a);
        g_pend_rows = pend;
        const unsigned mask = nohook ? 0u : 1u + g.below(15);
        if (getenv("SCAN_PROGRESS") && atol(getenv("SCAN_PROGRESS")) == 1) fprintf(stderr, "[progress] trial %ld run B mask %x\n", n, mask);
        set_hooks(mask, swap);
        run_one(t, world, pm_mode, b);
        set_hooks(0, false);
        ran[t.fn]++;
        const std::string d = diff_results(a, b);
        if (!d.empty()) {
            diff++;
            if (diff <= 8) printf("  trial %ld fn %d hooks %x: %s\n", n, t.fn, mask, d.c_str());
            if (getenv("SCAN_ONLY")) { fprintf(stderr, "log A:"); for (uint64_t w : a.log) fprintf(stderr, " %llx", (unsigned long long)w); fprintf(stderr, "\\nlog B:"); for (uint64_t w : b.log) fprintf(stderr, " %llx", (unsigned long long)w); fprintf(stderr, "\\n"); }
        }
    }
    ppu_scan_native_stats_t(after);
    CHECK(diff == 0, "%ld of %ld trials differ", diff, trials);
    // the hooks must have DONE the work (otherwise "identical" proves nothing)
    uint64_t d[48]; for (int i = 0; i < 48; i++) d[i] = after[i] - before[i];
    printf("  trials per function: %ld %ld %ld %ld; hook calls %llu %llu %llu %llu, native %llu %llu %llu %llu\n", ran[0], ran[1], ran[2], ran[3],
           (unsigned long long)d[0], (unsigned long long)d[1], (unsigned long long)d[2], (unsigned long long)d[3],
           (unsigned long long)d[4], (unsigned long long)d[5], (unsigned long long)d[6], (unsigned long long)d[7]);
    printf("  declines: abf8 %llu | 32f24: stack %llu alias %llu count0 %llu | 323d8c: stack %llu alias %llu count0 %llu virt %llu done %llu | abf8 early %llu done %llu wait %llu | drain nodes %llu\n",
           (unsigned long long)(d[8] + d[9] + d[10] + d[11] + d[12]), (unsigned long long)d[13], (unsigned long long)d[14], (unsigned long long)d[15],
           (unsigned long long)d[18], (unsigned long long)d[19], (unsigned long long)d[20], (unsigned long long)d[21], (unsigned long long)d[22],
           (unsigned long long)d[28], (unsigned long long)d[29], (unsigned long long)d[30], (unsigned long long)d[34]);
    const long q = trials / 4;
    CHECK(d[4] * 5 > (uint64_t)q, "func_0038ABF8 ran natively in %llu of ~%ld calls: the hook is not doing the work", (unsigned long long)d[4], q);
    CHECK(d[5] * 5 > (uint64_t)q, "func_00032F24 ran natively in %llu of ~%ld calls", (unsigned long long)d[5], q);
    CHECK(d[6] * 12 > (uint64_t)q, "func_00323D8C ran natively in %llu of ~%ld calls", (unsigned long long)d[6], q);
    CHECK(d[7] * 10 > (uint64_t)q, "func_0029A8EC ran through the idle scan in %llu of ~%ld calls", (unsigned long long)d[7], q);
    CHECK(d[28] > 0 && d[29] > 0 && d[30] > 0, "the row check saw early/done/wait outcomes %llu/%llu/%llu", (unsigned long long)d[28], (unsigned long long)d[29], (unsigned long long)d[30]);
    CHECK(d[13] > 0 || d[18] > 0, "no call took the stack-range decline");
    CHECK(d[15] > 0 && d[20] > 0 && d[21] > 0 && d[22] > 0, "the count0 / virtual / done declines were not all reached");
    return diff != 0;
}

// ------------------------------------------------------------------------------------------------ the drain waits for the SPUs
static int spin(uint64_t seed, int rounds)
{
    Rng g{seed};
    int bad = 0;
    for (int n = 0; n < rounds; n++) {
        Trial t; uint32_t pm;
        build_trial(g, t, pm, 3);
        // all pending: a list of 1-4 nodes, none finished; a writer thread finishes them one at a time
        world_clear();
        const int cnt = 1 + (int)g.below(4);
        std::vector<std::pair<uint32_t, uint32_t>> rows;
        uint32_t prev = 0, first = 0;
        std::vector<uint32_t> nodes;
        for (int i = 0; i < cnt; i++) {
            const uint32_t N = TOKB + 0x80u * (uint32_t)i, tk = 1 + g.below(60000);
            Slot s = make_slot(g, i + 1, tk, 1, i & 3);                    // slots 1..4: never -1, which would be a finished entry
            make_token(N + 0x18, i + 1, s.gen, tk);
            p8(s.obj + 0xB8, s.gen);
            const uint32_t ea = s.sync + 0x40;
            for (int l = 0; l < 7; l++) p16(ea + 2 + 2 * (uint32_t)l, (uint16_t)(tk - 1 - (uint32_t)l % 2));
            rows.push_back({ ea, tk });
            p32(N + 0x14, 0);
            nodes.push_back(N);
        }
        for (size_t i = 0; i < nodes.size(); i++) { p32(nodes[i] + 0x20, i + 1 < nodes.size() ? nodes[i + 1] : 0); p32(nodes[i] + 0x24, prev); if (!first) first = nodes[i]; prev = nodes[i]; }
        p32(MGR + 0x40000u + 0x144, first); p32(MGR + 0x40000u + 0x148, prev);
        t.ctx.gpr[3] = MGR; t.ctx.gpr[1] = STK_LO + 0x6000; t.ctx.gpr[2] = 0x009DB730ull;
        Snap world; snap_take(world);
        Result res[2];
        uint64_t st0[48], st1[48];
        for (int run = 0; run < 2; run++) {
            snap_put(world);
            g_pend_rows.clear();                                  // advance_world must not help: only the writer does
            set_hooks(run ? 15u : 0u, false);
            std::atomic<int> started{0};
            const uint32_t d0 = 200 + g.below(600), d1 = 100 + g.below(400);
            std::thread writer([&] {
                while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
                std::this_thread::sleep_for(std::chrono::microseconds(d0));
                for (size_t i = 0; i < rows.size(); i++) {
                    std::atomic_thread_fence(std::memory_order_release);
                    for (int l = 0; l < 7; l++) p16(rows[i].first + 2 + 2 * (uint32_t)l, (uint16_t)(rows[i].second + (uint32_t)l % 2));
                    std::this_thread::sleep_for(std::chrono::microseconds(d1));
                }
            });
            if (getenv("SCAN_PROGRESS")) { const uint32_t N = nodes[0]; const int ix = (int8_t)g8(N + 0x18); const uint32_t ob = (uint32_t)((int64_t)TB + (int64_t)ix * 0x180); const uint32_t ea = g32(ob + 0x80) + 0x40;
                fprintf(stderr, "[spin] run %d start: node0 idx %d gen %02x tk %04x obj gens %02x %02x row0 @%08x lanes", run, ix, g8(N + 0x19), g16(N + 0x1A), g8(ob + 0xB8), g8(ob + 0xD4), ea); for (int l = 0; l < 7; l++) fprintf(stderr, " %04x", g16(ea + 2 + 2 * l)); fprintf(stderr, "\\n"); }
            ppu_scan_native_stats_t(st0);
            res[run].ctx = t.ctx; g_log.clear();
            started.store(1, std::memory_order_release);
            func_0029A8EC(&res[run].ctx);
            while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(&res[run].ctx); }
            ppu_scan_native_stats_t(st1);
            writer.join();
            snap_take(res[run].mem);
            release_demand();
            // the log: completions only (the pass-end stub 006976C0 and the pop are pass-count dependent)
            for (size_t i = 0; i + 4 < g_log.size(); i += 5) if (g_log[i] == 0x00697720u) { res[run].log.push_back(g_log[i + 1]); res[run].log.push_back(g_log[i + 2]); }
            set_hooks(0, false);
        }
        const uint64_t passes = st1[32] - st0[32];
        if (getenv("SCAN_PROGRESS")) fprintf(stderr, "[spin] round %d: %d nodes, idle passes %llu, nodes scanned %llu, hook calls %llu\n", n, cnt, (unsigned long long)passes, (unsigned long long)(st1[34] - st0[34]), (unsigned long long)(st1[3] - st0[3]));
        // the stack scratch (the cursor of each lifted pass) and r0/r9.. temporaries depend on how many passes ran: compare the state the
        // function owns: callee-saves, r1, lr, and every byte of the world outside the stack
        std::string d;
        for (int i : { 1, 2, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31 }) if (res[0].ctx.gpr[i] != res[1].ctx.gpr[i]) { char b[80]; snprintf(b, sizeof b, "gpr[%d]", i); d = b; }
        if (res[0].ctx.lr != res[1].ctx.lr) d = "lr";
        size_t o = 0;
        for (const Reg& r : REG) {
            if (r.base != STK_LO && r.base != TOKB && r.base != MGR + 0x40000u && memcmp(res[0].mem.mem.data() + o, res[1].mem.mem.data() + o, r.size)) { char b[80]; snprintf(b, sizeof b, "memory in 0x%08x", r.base); d = b; }
            o += r.size;
        }
        { std::vector<uint64_t> l0 = res[0].log, l1 = res[1].log;     // pairs (r3, r4) of the completions, order-free
          auto key = [](const std::vector<uint64_t>& l) { std::vector<std::pair<uint64_t, uint64_t>> k; for (size_t i = 0; i + 1 < l.size(); i += 2) k.push_back({ l[i], l[i + 1] }); std::sort(k.begin(), k.end()); return k; };
          if (key(l0) != key(l1)) d = "completion set"; }
        if (!d.empty()) { bad++; if (bad < 6) printf("  round %d: %s differs (idle passes %llu)\n", n, d.c_str(), (unsigned long long)passes); }
        static uint64_t total_passes = 0; total_passes += passes;
        if (n == rounds - 1) {
            CHECK(total_passes > 0, "the native idle scan never ran a pass: nothing was waited for");
            printf("  idle passes in the hooked runs: %llu, sleeps %llu\n", (unsigned long long)total_passes, (unsigned long long)(st1[33]));
        }
    }
    CHECK(bad == 0, "%d of %d waits ended differently", bad, rounds);
    return bad != 0;
}

// ------------------------------------------------------------------------------------------------ unit checks
static uint64_t rlw64_ref(uint64_t rs, int sh, int mb, int me)       // ppc_rlw64 of the chunk preamble (insert = 0)
{
    uint32_t w = (uint32_t)rs; sh &= 31;
    uint32_t rw = sh ? ((w << sh) | (w >> (32 - sh))) : w;
    uint64_t r = ((uint64_t)rw << 32) | rw;
    int x = mb + 32, y = me + 32;
    uint64_t m = (x <= y) ? ((~0ull >> x) & (~0ull << (63 - y))) : ((~0ull >> x) | (~0ull << (63 - y)));
    return r & m;
}
static int unit()
{
    int bad = 0;
    Rng g{99};
    for (int idx = -128; idx < 128; idx++) {          // slot_to_object against the lifted rlwinm / subtract / add / rldicl
        const uint64_t r0 = (uint64_t)(int64_t)(int8_t)idx;
        for (int k = 0; k < 20; k++) {
            const uint32_t tab = (uint32_t)g.next();
            uint64_t r11 = rlw64_ref(r0, 9, 0, 22), r9 = rlw64_ref(r0, 7, 0, 24);
            r11 = r11 - r9;
            uint64_t r3 = r11 + tab; r3 = (uint32_t)r3;
            if (ppsn_t::slot_to_object(tab, idx) != (uint32_t)r3) { bad++; if (bad < 5) printf("  slot_to_object(%u, %d) = %08x, lifted %08x\n", tab, idx, ppsn_t::slot_to_object(tab, idx), (uint32_t)r3); }
        }
        if (ppsn_t::slot_to_object(0x508000u, idx) != (uint32_t)(0x508000 + idx * 0x180)) { bad++; printf("  slot_to_object is not idx*0x180 at %d\n", idx); }
    }
    CHECK(bad == 0, "%d slot_to_object differences", bad);
    return bad != 0;
}

// ------------------------------------------------------------------------------------------------ the animation LOD (HZ_ANIM_LOD)
// func_00032F24 on a job with the count 0, through the hook, against the lifted function alone.  A call is EVALUATED (registers, memory and
// the log of the guest functions it called all equal the lifted run's) or SKIPPED (the lifted body did not run: no guest call, no store,
// r3 = 2, r4 = the token's address, every other register as it was).  What the setting must do is read from the environment the header reads:
//   off    : every call evaluated; no counter moves; the gate of the func_000323C8 call stays closed
//   shadow : every call evaluated; the decisions are made and counted (HZ_ANIM_LOD=2, or 1 without HZ_ANIM_LOD_TIMEBASE_OK=1)
//   on     : the decisions are carried out (HZ_ANIM_LOD=1 with HZ_ANIM_LOD_TIMEBASE_OK=1)
enum LodMode { LM_OFF, LM_SHADOW, LM_ON };
enum Outcome { EVALUATED, SKIPPED, DIFFERENT };
// the layout of ppu_scan_native_lod_stats (the header's counters)
enum LodStat { S_C0 = 0, S_REAL, S_WOULD, S_C8OUT, S_C8IN, S_C8NOENT, S_WSSAME, S_WSNEXT, S_WSIN, S_EVAL = 9, S_SKIP = 12, S_FORCED = 15,
               S_MODE = 23, S_REFUSED, S_TICK, S_COLEN, S_COLEFAR, S_COLEMAXMILLI, S_C8OTHER };
struct LodStats { uint64_t v[32]; };
static LodStats lod_stats() { LodStats s; ppu_scan_native_lod_stats_t(s.v); return s; }
static uint64_t dlt(const LodStats& before, const LodStats& after, int i) { return after.v[i] - before.v[i]; }

static LodMode g_lod_expect = LM_OFF;
static bool g_lod_debug_all;
static long g_skips_seen;

static const uint32_t LOD_COLE_PTR = 0x00A6E9E4u, LOD_STAMP_CELL = 0x0099F610u;
static const uint32_t LOD_OWNERS = 0x00D00000u, LOD_COLE = 0x00D04000u, LOD_REC = 0x00D07F00u, LOD_SP = STK_LO + 0x6000u;
static const uint32_t LOD_NEAR_JOB = 0, LOD_MID_JOB = 1, LOD_FAR_JOB = 2, LOD_SPARE_JOB = 3, LOD_UNSEEN_JOB = 6, LOD_COLE_JOB_NO = 7;
static const float LOD_NEAR_UNITS = 1000.f, LOD_MID_UNITS = 3000.f, LOD_FAR_UNITS = 8000.f;   // owner to Cole, game units (about 1 cm): 10 m, 30 m, 80 m
static uint32_t lod_job(uint32_t k) { return JOBB + 0x700u * k; }
static uint32_t lod_owner(uint32_t k) { return LOD_OWNERS + 0x300u * k; }
static void pf(uint32_t ea, float v) { uint32_t b; memcpy(&b, &v, 4); p32(ea, b); }
static void lod_put_pos(uint32_t ea, float x, float y, float z) { pf(ea, x); pf(ea + 4, y); pf(ea + 8, z); }
static uint32_t g_lod_stamp_value;
static void lod_next_tick() { g_lod_stamp_value++; p32(LOD_REC + 4, g_lod_stamp_value); }     // the game's frame stamp changes

static void lod_state_reset()
{
    memset(ppsn_t::g_lod_tab, 0, sizeof ppsn_t::g_lod_tab);
    ppsn_t::g_lod_tick = 0; ppsn_t::g_lod_stamp = 0; ppsn_t::g_lod_main_tid = 0;
}

// Cole at (0, 0, 0) with his job (job 7, whose owner is 5 units away); jobs 0..2 at 10 / 30 / 80 m, jobs 3..6 at 80 m; owners 8 and 9 spare at 80 m
static void lod_world()
{
    world_clear();
    p32(LOD_STAMP_CELL, LOD_REC);
    p32(LOD_COLE_PTR, LOD_COLE);
    p32(LOD_COLE + 0x190, lod_job(LOD_COLE_JOB_NO));
    lod_put_pos(LOD_COLE + 0x1560, 0.f, 0.f, 0.f);
    for (uint32_t k = 0; k < 10; k++) {
        const uint32_t o = lod_owner(k);
        p32(o, VT);                                                   // the vtable the lifted count-0 body calls through
        if (k == LOD_COLE_JOB_NO) lod_put_pos(o + 0xE0, 3.f, 4.f, 0.f);
        else lod_put_pos(o + 0xE0, k == LOD_NEAR_JOB ? LOD_NEAR_UNITS : k == LOD_MID_JOB ? LOD_MID_UNITS : LOD_FAR_UNITS, 0.f, 0.f);
        if (k >= 8) continue;
        const uint32_t P = lod_job(k);
        make_token(P + 0x610, 5, 0x11, 1000);                         // a token in use (not 0xFF)
        p8(P + 0x66C, 0);                                             // the count 0: the call that submits
        p32(P + 0x614, 0x00C0DE00u + k);
        p32(P + 0x618, o);
    }
    g_lod_stamp_value = 5000; p32(LOD_REC + 4, g_lod_stamp_value);
    lod_state_reset();
}

static ppu_context lod_ctx(uint32_t job, uint64_t thread)
{
    ppu_context c; memset(&c, 0, sizeof c);
    for (int i = 14; i < 32; i++) c.gpr[i] = 0xAB00000000000000ull + (uint64_t)i;
    c.gpr[1] = LOD_SP; c.gpr[2] = 0x009DB730ull; c.gpr[3] = job; c.gpr[4] = 0x1111; c.gpr[5] = 0x2222;
    c.lr = 0x1234; c.ctr = 0x5555; c.cr = 0x24242424u; c.thread_id = thread;
    return c;
}

static bool is_native_skip(const Trial& t, const Snap& world, const Result& got, uint32_t job)
{
    ppu_context want = t.ctx; want.gpr[3] = 2; want.gpr[4] = (uint64_t)(job + 0x610u);
    return got.log.empty() && !memcmp(&want, &got.ctx, sizeof want) && got.mem.mem == world.mem;
}

// one call of func_00032F24 on `job` as guest thread `thread`: the lifted function alone, then through the hook, from the same memory;
// `nested_job` != 0: the owner's virtual call (run by the lifted body) reports a func_000323C8 call for that job
static Outcome lod_call(uint32_t job, uint64_t thread = 1, uint32_t nested_job = 0)
{
    Trial t; t.fn = 1; t.ctx = lod_ctx(job, thread);
    Snap world; snap_take(world);
    Result ref, got;
    g_nested_c8_job = 0;          set_hooks(0, false); run_one(t, world, 0, ref);
    g_nested_c8_job = nested_job; set_hooks(2u, false); run_one(t, world, 0, got);
    g_nested_c8_job = 0;          set_hooks(0, false);
    snap_put(world);                                                  // the next call starts from the same memory
    const std::string d = diff_results(ref, got);
    if (d.empty()) return EVALUATED;
    if (is_native_skip(t, world, got, job)) { g_skips_seen++; return SKIPPED; }
    printf("  call on job %08x thread %llu differs from the lifted function and is no skip: %s\n", job, (unsigned long long)thread, d.c_str());
    return DIFFERENT;
}

// func_000323C8 ran for `job` (what the gated call at its entry in the lifted unit does)
static void lod_323c8_runs(uint32_t job, uint64_t thread = 1)
{
    if (!ppu_anim_lod_diag_t) return;
    ppu_context c = lod_ctx(job, thread);
    ppu_anim_lod_note_323c8_t(&c);
}

static const char* outcome_name(Outcome o) { return o == EVALUATED ? "evaluated" : o == SKIPPED ? "skipped" : "differs"; }
static uint32_t lod_far_period() { return g_lod_debug_all ? 2u : 4u; }

// calls `job` (a far job) once, then once per tick until the next tick is one the policy skips for it
static void lod_drive_to_skip_tick(uint32_t job)
{
    lod_next_tick(); lod_call(job);
    for (int guard = 0; guard < 8; guard++) {
        if ((ppsn_t::g_lod_tick + 1u + ppsn_t::lod_hash(job)) % lod_far_period() != 0) return;
        lod_next_tick(); lod_call(job);
    }
    CHECK(false, "job %08x: no tick to skip within 8 ticks", job);
}

// 64 ticks of a near, a mid and a far job, called every tick: the rates, the first call, at most 3 skips in a row, the counters
static void lod_scenario_rates()
{
    lod_world();
    const int TICKS = 64;
    const uint32_t jobs[3] = { lod_job(LOD_NEAR_JOB), lod_job(LOD_MID_JOB), lod_job(LOD_FAR_JOB) };
    int tier[3]; for (int j = 0; j < 3; j++) tier[j] = g_lod_debug_all ? ppsn_t::LT_MID : j;
    uint64_t exp_eval[3] = { 0, 0, 0 }, exp_skip[3] = { 0, 0, 0 };
    int evaluated[3] = { 0, 0, 0 }, run[3] = { 0, 0, 0 }, longest_run[3] = { 0, 0, 0 };
    const LodStats before = lod_stats();
    for (int n = 0; n < TICKS; n++) {
        lod_next_tick();
        for (int j = 0; j < 3; j++) {
            const uint32_t tick = (uint32_t)n + 1u, period = tier[j] == ppsn_t::LT_MID ? 2u : 4u;
            const bool its_turn = tier[j] == ppsn_t::LT_NEAR || (tick + ppsn_t::lod_hash(jobs[j])) % period == 0;
            const bool model_skip = n != 0 && !its_turn;
            const Outcome want = g_lod_expect == LM_ON && model_skip ? SKIPPED : EVALUATED;
            const Outcome got = lod_call(jobs[j]);
            CHECK(got == want, "rates: tick %u job %d is %s, wanted %s", tick, j, outcome_name(got), outcome_name(want));
            if (model_skip) { exp_skip[tier[j]]++; if (++run[j] > longest_run[j]) longest_run[j] = run[j]; }
            else { evaluated[j]++; run[j] = 0; if (n != 0) exp_eval[tier[j]]++; }
        }
    }
    const LodStats after = lod_stats();
    CHECK(longest_run[0] == 0 || g_lod_debug_all, "rates: the near job was skipped");
    for (int j = 0; j < 3; j++) CHECK(longest_run[j] <= 3, "rates: job %d skipped %d times in a row", j, longest_run[j]);
    if (!g_lod_debug_all) {
        CHECK(evaluated[0] == TICKS, "rates: the near job was evaluated %d of %d ticks", evaluated[0], TICKS);
        CHECK(evaluated[1] >= TICKS / 2 && evaluated[1] <= TICKS / 2 + 1, "rates: the mid job was evaluated %d of %d ticks (every 2nd)", evaluated[1], TICKS);
        CHECK(evaluated[2] >= TICKS / 4 && evaluated[2] <= TICKS / 4 + 1, "rates: the far job was evaluated %d of %d ticks (every 4th)", evaluated[2], TICKS);
    } else {
        for (int j = 0; j < 3; j++) CHECK(evaluated[j] >= TICKS / 2 && evaluated[j] <= TICKS / 2 + 1, "rates: debug-all: job %d evaluated %d of %d ticks", j, evaluated[j], TICKS);
    }
    if (g_lod_expect == LM_OFF) {
        for (int i = 0; i < 23; i++) CHECK(dlt(before, after, i) == 0, "rates: counter %d moved with the LOD off", i);
        CHECK(after.v[S_TICK] == 0, "rates: the tick moved with the LOD off");
        return;
    }
    CHECK(dlt(before, after, S_C0) == 3u * (uint64_t)TICKS, "rates: %llu count-0 calls counted, %d made", (unsigned long long)dlt(before, after, S_C0), 3 * TICKS);
    CHECK(dlt(before, after, S_FORCED + ppsn_t::LF_NEW) == 3, "rates: %llu first calls counted, 3 made", (unsigned long long)dlt(before, after, S_FORCED + ppsn_t::LF_NEW));
    for (int t = 0; t < 3; t++) {
        CHECK(dlt(before, after, S_EVAL + t) == exp_eval[t], "rates: tier %d: %llu evaluations counted, %llu expected", t, (unsigned long long)dlt(before, after, S_EVAL + t), (unsigned long long)exp_eval[t]);
        CHECK(dlt(before, after, S_SKIP + t) == exp_skip[t], "rates: tier %d: %llu skips counted, %llu expected", t, (unsigned long long)dlt(before, after, S_SKIP + t), (unsigned long long)exp_skip[t]);
    }
    CHECK(dlt(before, after, S_WOULD) == exp_skip[ppsn_t::LT_MID] + exp_skip[ppsn_t::LT_FAR], "rates: would-skip %llu", (unsigned long long)dlt(before, after, S_WOULD));
    CHECK(after.v[S_TICK] == (uint64_t)TICKS, "rates: tick %llu after %d frame stamp changes", (unsigned long long)after.v[S_TICK], TICKS);
}

// Cole's own job is never skipped and his distance to his own owner is counted (it validates the offsets and the units: about 0)
static void lod_scenario_cole_own()
{
    lod_world();
    const uint32_t job = lod_job(LOD_COLE_JOB_NO);
    const LodStats before = lod_stats();
    for (int n = 0; n < 20; n++) { lod_next_tick(); CHECK(lod_call(job) == EVALUATED, "cole-own: tick %d skipped Cole's own job", n); }
    const LodStats mid = lod_stats();
    lod_put_pos(lod_owner(LOD_COLE_JOB_NO) + 0xE0, 500.f, 0.f, 0.f);
    lod_next_tick(); CHECK(lod_call(job) == EVALUATED, "cole-own: a far owner of Cole's job was skipped");
    const LodStats after = lod_stats();
    if (g_lod_expect == LM_OFF) return;
    CHECK(dlt(before, mid, S_FORCED + ppsn_t::LF_COLEOWN) == 20, "cole-own: %llu own-object calls counted, 20 made", (unsigned long long)dlt(before, mid, S_FORCED + ppsn_t::LF_COLEOWN));
    CHECK(dlt(before, mid, S_COLEN) == 20 && dlt(before, mid, S_COLEFAR) == 0, "cole-own: %llu distances counted, %llu beyond 100", (unsigned long long)dlt(before, mid, S_COLEN), (unsigned long long)dlt(before, mid, S_COLEFAR));
    CHECK(mid.v[S_COLEMAXMILLI] == 5000, "cole-own: the largest own distance is %llu thousandths, the owner stands 3 and 4 units away (5)", (unsigned long long)mid.v[S_COLEMAXMILLI]);
    CHECK(dlt(mid, after, S_COLEFAR) == 1 && after.v[S_COLEMAXMILLI] == 500000, "cole-own: an owner 500 units away: beyond-100 %llu, largest %llu", (unsigned long long)dlt(mid, after, S_COLEFAR), (unsigned long long)after.v[S_COLEMAXMILLI]);
}

// each precondition of a skip, taken away on a tick on which the policy would skip: the call must be evaluated, and counted as forced
struct Precondition { const char* name; int forced; void (*mutate)(uint32_t job); uint64_t thread; };
static void m_none(uint32_t) {}
static void m_token_none(uint32_t job) { p8(job + 0x610, 0xFF); }
static void m_cole_absent(uint32_t) { p32(LOD_COLE_PTR, 0); }
static void m_cole_own(uint32_t job) { p32(LOD_COLE + 0x190, job); }
static void m_owner_changed(uint32_t job) { p32(job + 0x618, lod_owner(8)); }
static void m_skeleton_changed(uint32_t job) { p32(job + 0x614, 0x00C0FFEEu); }
static void m_owner_unmapped(uint32_t job) { p32(job + 0x618, 0x00000F00u); }
static void m_position_nan(uint32_t job) { pf(g32(job + 0x618) + 0xE0, __builtin_nanf("")); }
static void m_position_inf(uint32_t job) { pf(g32(job + 0x618) + 0xE0, __builtin_inff()); }
static void m_position_absurd(uint32_t job) { pf(g32(job + 0x618) + 0xE0, 1e20f); }
static void m_cole_pointer_garbage(uint32_t) { p32(LOD_COLE_PTR, 0x00000100u); }
static const Precondition kPreconditions[] = {
    { "the token byte is 0xFF", ppsn_t::LF_TOKEN, m_token_none, 1 },
    { "Cole is absent", ppsn_t::LF_NOCOLE, m_cole_absent, 1 },
    { "the job is Cole's own", ppsn_t::LF_COLEOWN, m_cole_own, 1 },
    { "the owner changed (the address was reused)", ppsn_t::LF_NEW, m_owner_changed, 1 },
    { "the skeleton changed (the address was reused)", ppsn_t::LF_NEW, m_skeleton_changed, 1 },
    { "the owner pointer is outside the mapped range", ppsn_t::LF_BAD, m_owner_unmapped, 1 },
    { "the owner's position is NaN", ppsn_t::LF_BAD, m_position_nan, 1 },
    { "the owner's position is infinite", ppsn_t::LF_BAD, m_position_inf, 1 },
    { "the owner's position is absurd (1e20)", ppsn_t::LF_BAD, m_position_absurd, 1 },
    { "Cole's pointer is garbage", ppsn_t::LF_BAD, m_cole_pointer_garbage, 1 },
    { "the call is on another guest thread", ppsn_t::LF_THREAD, m_none, 2 },
};

static void lod_scenario_preconditions()
{
    {   // the control: nothing taken away, so the policy skips it (on) or would (shadow)
        lod_world();
        const uint32_t job = lod_job(LOD_FAR_JOB);
        lod_drive_to_skip_tick(job);
        lod_next_tick();
        const LodStats before = lod_stats();
        const Outcome o = lod_call(job);
        const LodStats after = lod_stats();
        const Outcome want = g_lod_expect == LM_ON ? SKIPPED : EVALUATED;
        CHECK(o == want, "control: the far job is %s on a skip tick, wanted %s", outcome_name(o), outcome_name(want));
        CHECK(dlt(before, after, S_WOULD) == 1, "control: %llu would-skip counted", (unsigned long long)dlt(before, after, S_WOULD));
        for (int w = 0; w < ppsn_t::NLF; w++) CHECK(dlt(before, after, S_FORCED + w) == 0, "control: forced reason %d counted", w);
    }
    for (const Precondition& pc : kPreconditions) {
        lod_world();
        const uint32_t job = lod_job(LOD_FAR_JOB);
        lod_drive_to_skip_tick(job);
        lod_next_tick();
        pc.mutate(job);
        const LodStats before = lod_stats();
        const Outcome o = lod_call(job, pc.thread);
        const LodStats after = lod_stats();
        CHECK(o == EVALUATED, "%s: the call is %s, it must be evaluated", pc.name, outcome_name(o));
        CHECK(dlt(before, after, S_WOULD) == 0, "%s: counted as a skip", pc.name);
        CHECK(dlt(before, after, S_FORCED + pc.forced) == 1, "%s: forced reason %d counted %llu times, once expected", pc.name, pc.forced, (unsigned long long)dlt(before, after, S_FORCED + pc.forced));
    }
}

// two ticks later without a call of the job: the evaluation 4 ticks old is stale
static void lod_scenario_stale()
{
    lod_world();
    const uint32_t job = lod_job(LOD_FAR_JOB), keeper = lod_job(LOD_SPARE_JOB);
    lod_next_tick(); lod_call(job);
    const uint32_t evaluated_at = ppsn_t::g_lod_tick;
    for (int guard = 0; guard < 16; guard++) {
        const uint32_t next = ppsn_t::g_lod_tick + 1u;
        if (next - evaluated_at > 4u && (next + ppsn_t::lod_hash(job)) % lod_far_period() != 0) break;
        lod_next_tick(); lod_call(keeper);
    }
    lod_next_tick();
    const LodStats before = lod_stats();
    const Outcome o = lod_call(job);
    const LodStats after = lod_stats();
    CHECK(o == EVALUATED, "stale: the job last evaluated %u ticks ago is %s", ppsn_t::g_lod_tick - evaluated_at, outcome_name(o));
    CHECK(dlt(before, after, S_FORCED + ppsn_t::LF_STALE) == 1 && dlt(before, after, S_WOULD) == 0, "stale: forced %llu times, would-skip %llu", (unsigned long long)dlt(before, after, S_FORCED + ppsn_t::LF_STALE), (unsigned long long)dlt(before, after, S_WOULD));
}

// three skips in a row, then its turn comes and the job is not called: the next call must be evaluated, never a 4th skip
static void lod_scenario_streak()
{
    if (g_lod_debug_all) return;                                      // every 2nd tick: never 3 skips in a row
    lod_world();
    const uint32_t job = lod_job(LOD_FAR_JOB), keeper = lod_job(LOD_SPARE_JOB);
    lod_next_tick(); lod_call(job);
    int in_a_row = 0;
    for (int guard = 0; guard < 16 && in_a_row < 3; guard++) {
        lod_next_tick();
        const LodStats b = lod_stats();
        lod_call(job);
        in_a_row = dlt(b, lod_stats(), S_WOULD) == 1 ? in_a_row + 1 : 0;
    }
    CHECK(in_a_row == 3, "streak: no 3 skips in a row within 16 ticks");
    lod_next_tick(); lod_call(keeper);                                // the job's turn: it is not called
    lod_next_tick();
    const LodStats before = lod_stats();
    const Outcome o = lod_call(job);
    const LodStats after = lod_stats();
    CHECK(o == EVALUATED, "streak: the call after 3 skips is %s", outcome_name(o));
    CHECK(dlt(before, after, S_FORCED + ppsn_t::LF_STREAK) == 1 && dlt(before, after, S_WOULD) == 0, "streak: forced %llu times, would-skip %llu", (unsigned long long)dlt(before, after, S_FORCED + ppsn_t::LF_STREAK), (unsigned long long)dlt(before, after, S_WOULD));
}

// a frame stamp that never changes: calls on the same tick count against the skip limit, so the job is evaluated after at most 3 skips
static void lod_scenario_frozen_tick()
{
    lod_world();
    const uint32_t job = lod_job(LOD_FAR_JOB);
    lod_drive_to_skip_tick(job);
    lod_next_tick();                                                  // and from here on the stamp stays as it is
    const LodStats before = lod_stats();
    int skipped = 0, longest_run = 0, run = 0;
    for (int n = 0; n < 12; n++) {
        const Outcome o = lod_call(job);
        CHECK(o != DIFFERENT, "frozen tick: call %d differs from the lifted function", n);
        if (o == SKIPPED) { skipped++; if (++run > longest_run) longest_run = run; } else run = 0;
    }
    const LodStats after = lod_stats();
    CHECK(longest_run <= 3, "frozen tick: %d skips in a row on one tick", longest_run);
    CHECK(g_lod_expect != LM_ON || skipped == 3, "frozen tick: %d of 12 calls skipped, the first 3 expected", skipped);
    CHECK(dlt(before, after, S_FORCED + ppsn_t::LF_STREAK) == 1, "frozen tick: the skip limit forced %llu evaluations, 1 expected", (unsigned long long)dlt(before, after, S_FORCED + ppsn_t::LF_STREAK));
}

// a second call on the same tick gets the first one's decision; a call with a count above 0 never reaches the decision
static void lod_scenario_same_tick_and_count()
{
    lod_world();
    const uint32_t job = lod_job(LOD_FAR_JOB);
    lod_drive_to_skip_tick(job);
    lod_next_tick();
    LodStats before = lod_stats();
    const Outcome first = lod_call(job), second = lod_call(job);
    LodStats after = lod_stats();
    CHECK(first == second, "same tick: %s, then %s", outcome_name(first), outcome_name(second));
    CHECK(dlt(before, after, S_C0) == 2 && dlt(before, after, S_WOULD) == 1, "same tick: %llu calls, %llu would-skip counted", (unsigned long long)dlt(before, after, S_C0), (unsigned long long)dlt(before, after, S_WOULD));
    lod_next_tick();
    p8(job + 0x66C, 5);
    before = lod_stats();
    const Outcome o = lod_call(job);
    after = lod_stats();
    CHECK(o == EVALUATED && dlt(before, after, S_C0) == 0, "count above 0: %s, %llu decisions", outcome_name(o), (unsigned long long)dlt(before, after, S_C0));
}

// which thread is MAIN: the first that decides; func_000323C8 on another thread, or before the latch, is not MAIN's
static void lod_scenario_threads()
{
    lod_world();
    const uint32_t job = lod_job(LOD_FAR_JOB);
    lod_next_tick();
    LodStats before = lod_stats();
    lod_323c8_runs(job, 7);
    CHECK(dlt(before, lod_stats(), S_C8OTHER) == 1 && ppsn_t::g_lod_main_tid == 0, "threads: func_000323C8 before any decision latched thread %u (counted %llu)", ppsn_t::g_lod_main_tid, (unsigned long long)dlt(before, lod_stats(), S_C8OTHER));
    lod_call(job, 3);
    CHECK(ppsn_t::g_lod_main_tid == 4, "threads: the first decision was thread 3, the latch is %u", ppsn_t::g_lod_main_tid);
    before = lod_stats();
    lod_323c8_runs(job, 7);
    CHECK(dlt(before, lod_stats(), S_C8OTHER) == 1, "threads: func_000323C8 on another thread counted %llu times", (unsigned long long)dlt(before, lod_stats(), S_C8OTHER));
    lod_next_tick();
    before = lod_stats();
    const Outcome o = lod_call(job, 1);
    CHECK(o == EVALUATED && dlt(before, lod_stats(), S_FORCED + ppsn_t::LF_THREAD) == 1, "threads: thread 1 after the latch to 3: %s, forced %llu", outcome_name(o), (unsigned long long)dlt(before, lod_stats(), S_FORCED + ppsn_t::LF_THREAD));
}

// the diagnostic: for a would-skip decision, did func_000323C8 run for that job on the same tick (outside the count-0 body), on the next
// tick only, or only inside the body?  `order`: 0 before the decision, 1 after it, 2 both, 3 not at all, 4 the next tick only, 5 inside the
// body (needs the body to run: shadow), 6 inside the body and after it
struct DiagCase { const char* name; int order; uint64_t same, next, inside, outside_calls; };
static void lod_scenario_diagnostic()
{
    const bool body_runs = g_lod_expect != LM_ON;                     // a skip does not run the body, so nothing can run inside it
    const DiagCase cases[] = {
        { "func_000323C8 ran before the decision", 0, 1, 0, 0, 1 },
        { "func_000323C8 ran after the decision", 1, 1, 0, 0, 1 },
        { "func_000323C8 ran before and after the decision", 2, 1, 0, 0, 2 },
        { "func_000323C8 did not run on that tick", 3, 0, 0, 0, 0 },
        { "func_000323C8 ran on the next tick only", 4, 0, 1, 0, 1 },
        { "func_000323C8 ran inside the body only", 5, 0, 0, body_runs ? 1u : 0u, 0 },
        { "func_000323C8 ran inside the body and after it", 6, 1, 0, body_runs ? 1u : 0u, 1 },
    };
    for (const DiagCase& dc : cases) {
        lod_world();
        const uint32_t job = lod_job(LOD_FAR_JOB);
        lod_drive_to_skip_tick(job);
        const LodStats before = lod_stats();
        lod_next_tick();
        if (dc.order == 0 || dc.order == 2) lod_323c8_runs(job);
        lod_call(job, 1, dc.order == 5 || dc.order == 6 ? job : 0);
        if (dc.order == 1 || dc.order == 2 || dc.order == 6) lod_323c8_runs(job);
        if (dc.order == 4) { lod_next_tick(); lod_323c8_runs(job); }
        const LodStats after = lod_stats();
        CHECK(dlt(before, after, S_WOULD) == 1, "%s: %llu would-skip counted", dc.name, (unsigned long long)dlt(before, after, S_WOULD));
        CHECK(dlt(before, after, S_WSSAME) == dc.same, "%s: same tick %llu, wanted %llu", dc.name, (unsigned long long)dlt(before, after, S_WSSAME), (unsigned long long)dc.same);
        CHECK(dlt(before, after, S_WSNEXT) == dc.next, "%s: next tick %llu, wanted %llu", dc.name, (unsigned long long)dlt(before, after, S_WSNEXT), (unsigned long long)dc.next);
        CHECK(dlt(before, after, S_WSIN) == dc.inside, "%s: inside the body %llu, wanted %llu", dc.name, (unsigned long long)dlt(before, after, S_WSIN), (unsigned long long)dc.inside);
        CHECK(dlt(before, after, S_C8OUT) == dc.outside_calls, "%s: %llu calls outside the body counted, wanted %llu", dc.name, (unsigned long long)dlt(before, after, S_C8OUT), (unsigned long long)dc.outside_calls);
    }
    lod_world();                                                      // a job the table has not seen
    lod_next_tick(); lod_call(lod_job(LOD_FAR_JOB));
    const LodStats before = lod_stats();
    lod_323c8_runs(lod_job(LOD_UNSEEN_JOB));
    CHECK(dlt(before, lod_stats(), S_C8NOENT) == 1, "func_000323C8 on a job with no table entry: counted %llu times", (unsigned long long)dlt(before, lod_stats(), S_C8NOENT));
}

static int lod()
{
    const char* env = getenv("PS3_MAIN_SCAN_NATIVE");
    const bool scan_native = env && env[0] == '1';
    env = getenv("HZ_ANIM_LOD");
    const long want = env && *env ? strtol(env, 0, 10) : 0;
    env = getenv("HZ_ANIM_LOD_TIMEBASE_OK");
    const bool timebase_ok = env && env[0] == '1';
    env = getenv("HZ_ANIM_LOD_DEBUG_ALL");
    g_lod_debug_all = env && env[0] == '1';
    const bool refused = scan_native && want == 1 && !timebase_ok;
    g_lod_expect = !scan_native ? LM_OFF : want == 2 ? LM_SHADOW : want == 1 ? (timebase_ok ? LM_ON : LM_SHADOW) : LM_OFF;
    printf("  lod: HZ_ANIM_LOD=%ld, TIMEBASE_OK=%d, DEBUG_ALL=%d: expecting %s%s\n", want, (int)timebase_ok, (int)g_lod_debug_all,
           g_lod_expect == LM_OFF ? "off" : g_lod_expect == LM_SHADOW ? "shadow (nothing is skipped)" : "on (skips happen)", refused ? " (mode 1 refused: no HZ_ANIM_LOD_TIMEBASE_OK)" : "");
    const int expect_mode = g_lod_expect == LM_ON ? ppsn_t::LOD_ON : g_lod_expect == LM_SHADOW ? ppsn_t::LOD_SHADOW : ppsn_t::LOD_OFF;
    CHECK((int)ppsn_t::g_lod_mode == expect_mode, "the mode is %u, expected %d", ppsn_t::g_lod_mode, expect_mode);
    CHECK((int)ppsn_t::g_lod_refused == (refused ? 1 : 0), "refused flag %u, expected %d", ppsn_t::g_lod_refused, (int)refused);
    CHECK((ppu_anim_lod_diag_t != 0) == (g_lod_expect != LM_OFF), "the func_000323C8 gate is %u with the LOD %s", (unsigned)ppu_anim_lod_diag_t, g_lod_expect == LM_OFF ? "off" : "on");
    if (g_lod_expect != LM_OFF) {
        CHECK(ppsn_t::g_lod_near_sq == 2000.0 * 2000.0 && ppsn_t::g_lod_far_sq == 5000.0 * 5000.0, "the default ranges are 20 m and 50 m: %.0f %.0f", ppsn_t::g_lod_near_sq, ppsn_t::g_lod_far_sq);
        CHECK((ppsn_t::g_lod_debug_all != 0) == g_lod_debug_all, "debug-all is %u", ppsn_t::g_lod_debug_all);
    }
    lod_scenario_rates();
    if (g_lod_expect != LM_OFF) {
        lod_scenario_cole_own();
        lod_scenario_preconditions();
        lod_scenario_stale();
        lod_scenario_streak();
        lod_scenario_frozen_tick();
        lod_scenario_same_tick_and_count();
        lod_scenario_threads();
        lod_scenario_diagnostic();
    } else lod_scenario_cole_own();
    const LodStats end = lod_stats();
    if (g_lod_expect != LM_ON) CHECK(g_skips_seen == 0 && end.v[S_REAL] == 0, "%ld skips seen, %llu counted: only the mode 'on' skips", g_skips_seen, (unsigned long long)end.v[S_REAL]);
    else {
        CHECK(g_skips_seen > 0, "no call was skipped in the mode 'on'");
        CHECK((uint64_t)g_skips_seen == end.v[S_REAL], "%ld skips seen, %llu counted", g_skips_seen, (unsigned long long)end.v[S_REAL]);
    }
    printf("  lod: %ld calls skipped; counters: count0 %llu, real skips %llu, would-skip %llu, same tick %llu, next %llu, inside %llu, 323C8 outside %llu inside %llu\n", g_skips_seen,
           (unsigned long long)end.v[S_C0], (unsigned long long)end.v[S_REAL], (unsigned long long)end.v[S_WOULD], (unsigned long long)end.v[S_WSSAME],
           (unsigned long long)end.v[S_WSNEXT], (unsigned long long)end.v[S_WSIN], (unsigned long long)end.v[S_C8OUT], (unsigned long long)end.v[S_C8IN]);
    return g_fail != 0;
}

// ------------------------------------------------------------------------------------------------ host timing (x86-64: not Horizon)
// A job that is still running (the case that repeats): func_0038ABF8 on its token, func_00032F24 on the job, func_00323D8C on the entity,
// lifted code alone against the native hooks, min of 7 rounds of 300000 calls.
static int bench()
{
    Rng g{7};
    world_clear();
    Slot s = make_slot(g, 5, 4000, 1, 0);
    for (int i = 0; i < 7; i++) p16(s.sync + 0x40 + 2 + 2 * (uint32_t)i, (uint16_t)(3990 + i));     // behind the ticket: running
    const uint32_t P = JOBB, E = ENTB;
    make_token(P + 0x610, 5, s.gen, 4000); p8(P + 0x66C, 1);
    make_token(TOKB, 5, s.gen, 4000);
    p32(E + 0x190, P); p32(E, OBJV); p32(OBJV, VT);
    ppu_context c; memset(&c, 0, sizeof c); c.thread_id = 1; c.gpr[2] = 0x009DB730ull;
    const uint32_t sp = STK_LO + 0x6000;
    const char* nm[3] = { "func_0038ABF8", "func_00032F24", "func_00323D8C" };
    for (int f = 0; f < 3; f++) {
        double best[2] = { 1e18, 1e18 };
        for (int mode = 0; mode < 2; mode++) {
            set_hooks(mode ? 15u : 0u, false);
            for (int round = 0; round < 7; round++) {
                const auto t0 = std::chrono::steady_clock::now();
                for (int n = 0; n < 300000; n++) {
                    c.gpr[1] = sp; c.lr = 0x1000;
                    c.gpr[3] = f == 0 ? s.obj : f == 1 ? P : E; c.gpr[4] = f == 0 ? TOKB : 0;
                    kFn[f](&c);
                }
                const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / 300000.0;
                if (ns < best[mode]) best[mode] = ns;
            }
            CHECK(c.gpr[3] == (f == 0 ? 0u : 1u), "%s result %llu", nm[f], (unsigned long long)c.gpr[3]);
        }
        printf("  %-14s lifted %6.1f ns/call   native %6.1f ns/call   (%.2fx)\n", nm[f], best[0], best[1], best[0] / best[1]);
    }
    set_hooks(0, false);
    return 0;
}

int main(int argc, char** argv)
{
    std::string mode = argc > 1 ? argv[1] : "equiv";
    signal(SIGALRM, [](int) { static const char m[] = "WATCHDOG: the test ran too long (an endless guest loop)\n"; if (write(2, m, sizeof m - 1) < 0) {} _exit(4); });
    alarm(getenv("SCAN_WATCHDOG_S") ? (unsigned)atoi(getenv("SCAN_WATCHDOG_S")) : 150u);
    long trials = 20000; uint64_t seed = 1;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--trials") && i + 1 < argc) trials = atol(argv[++i]);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) seed = strtoull(argv[++i], 0, 0);
    }
    vm_base = (uint8_t*)mmap(nullptr, 0x100010000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (vm_base == MAP_FAILED) { perror("mmap"); return 2; }
    for (const Reg& r : REG) if (mprotect(vm_base + r.base, r.size, PROT_READ | PROT_WRITE)) { perror("mprotect"); return 2; }
    { struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = segv_demand; sa.sa_flags = SA_SIGINFO | SA_NODEFER; sigaction(SIGSEGV, &sa, 0); }
    vm_inline_ok = 1; ppu_vm_size = 0;
    ppu_mm_gate_refresh();
    spu_coh_pmap_init(0x10000u, 0xE0000000u, 0, 0);           // the page map ppu_run builds: 1 = the store fast path
    ppu_register_function(CODE, test_virtual);
    ppu_scan_native_init_t();                                  // the init ppu_run calls: reads the environment, installs through the registry
    printf("scan test, mode %s, %ld trials, seed %llu, header %s\n", mode.c_str(), trials, (unsigned long long)seed, SCAN_HEADER);
    for (int f = 0; f < 4; f++) CHECK(ppu_hook_exists(ppsn_t::kAddr[f]), "the lift has no hook slot at 0x%08X", ppsn_t::kAddr[f]);
    if (mode == "equiv") { unit(); equiv(seed, trials, false, false); }
    else if (mode == "nohook") equiv(seed, trials, true, false);
    else if (mode == "swap") equiv(seed, trials, false, true);
    else if (mode == "spin") spin(seed, (int)std::min<long>(trials, 400));
    else if (mode == "off") {
        set_hooks(0, false);                                   // init left them empty; make it certain nothing else installed one
        Rng g{seed}; uint64_t s0[48], s1[48]; ppu_scan_native_stats_t(s0);
        for (long n = 0; n < std::min<long>(trials, 2000); n++) { Trial t; uint32_t pm; build_trial(g, t, pm, (int)(n % 4)); Snap w; snap_take(w); Result r; run_one(t, w, pm, r); }
        ppu_scan_native_stats_t(s1);
        CHECK(s0[0] == s1[0] && s0[1] == s1[1] && s0[2] == s1[2] && s0[3] == s1[3], "a hook ran with PS3_MAIN_SCAN_NATIVE=0");
    } else if (mode == "unit") unit();
    else if (mode == "lod") lod();
    else if (mode == "bench") bench();
    ppu_scan_native_report_t();
    printf("RESULT %s: %d checks passed, %d failed\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
