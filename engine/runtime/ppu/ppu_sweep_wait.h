/*
 * ppu_sweep_wait -- pace the lifted "wait for every node" sweep of func_0032E030 on MAIN (PS3_MAIN_SWEEP_WAIT)
 *
 * Included once by ppu_loader.cpp AFTER ppu_scan_native.h (it wraps ppsn::hook_323d8c and ppsn::hook_32f24) and by the real-path test
 * (runtime/ppu/tests/sweep/).  Needs the lifted ppu_recomp.h and ppu_scan_native.h in the same translation unit.
 *
 * What func_0032E030(manager, lockflag) is.  Entry 1 of the manager (at +0xC824: +4 node array, +8 count) is a list of entity
 * nodes with at most one parent each.  The function (1) orders the nodes parent-first (an iterative walk up the parent
 * virtual, +0xC of the node's vtable), (2) re-indexes them, (3) then SWEEPS: byte flags (one per node, vector at r1+0xBC)
 * say which nodes are done, the parent position of every node is in the vector at r1+0x7C; the sweep walks the window [lo, hi)
 * in index order, skips flagged nodes and nodes whose parent is not flagged yet, and calls virtual #0 of the others (vtable
 * +8: the status call); result 2 = done -> the node is flagged.  The window shrinks to [first, last + 1) of the nodes that
 * were not done, and the sweep starts over until every node is flagged.  There is no sleep and no other exit: it is a busy wait.
 *
 * Which status functions can be called.  Virtual #0 of a node is the call [[node]+8] with r3 = node, and the nodes are NOT the
 * entities: they are the secondary subobject at entity + 0xA0 (offset-to-top 0xFFFFFF60 in the vtable), whose slot-8 descriptor is an
 * adjustor thunk ("addi r3,r3,-160 ; b F") to the real status function F, which gets the entity (r3 = node - 160).  The EBOOT has 222
 * such vtables (tools/vtscan2.py, tests/sweep/check_slot8_table.py), they end in 11 final functions (the table kSlot8 below):
 *   class A  func_00323D8C  121 vtables, thunk 006AA824.  "Is the SPU job of this entity done": ppu_scan_native.h hook_323d8c.  PURE.
 *   class C  func_00462F38   40 vtables, thunk 006DA108.  The same question with another prologue: if [E+0x2C4] > 0 or byte [E+0x30E] != 0
 *            and the job [E+0x190] is not null, it calls func_00032F24 (the job status, hooked: hook_32f24, called from 0x00462F78) and
 *            returns its answer unless that is 2 (done); only then it does anything else.  [E+0x190] == 0 makes it call a virtual
 *            (+0xA4), and ([E+0x2C4] <= 0 and byte [E+0x30E] == 0) makes it finish at once (func_0002CD54, a virtual, return 2).
 *            PURE on the job-check path (E = node - 160, the entity, is what the predicate reads).
 *   class E  func_006B0E88    1 vtable, thunk 006B0E80.  `return`: no call, no store.  PURE (it never answers 2: such a node would stall the
 *            original sweep forever).
 *   class D  func_004A9EB0   48 vtables, thunk 006E3250.  Calls the virtual +0xA4 of the entity, then func_004A9CFC (4 more virtual calls and,
 *            when the entity's state differs from the wanted one, the setter virtual +0x90): guest code with writes.  NOT PROVABLE.
 *            It is polled on the console (run111 profile-2, the fight spot: func_004A9EB0 in 2 of 2000 MAIN samples, from the sweep's vcall),
 *            so the census will show whether it is what blocks the gate; PS3_MAIN_SWEEP_WAIT_TRUST=4A9EB0 is the experiment for that.
 *   others (not provable, one to five vtables each): 00398F34 (format-string scan + virtual +0x10), 002C6194 and 002E9660 (stores into
 *            the entity), 0046EA84 (a tail virtual +0x84), and the overrides 00014858 / 0007776C / 0037C26C (call func_00323D8C first, then
 *            do guest work: stores).
 * run110 (the console): 40.8 M polls of class A and 27.8 M job checks from class C in 334 s, about 6.4 + 4.4 polls per pass,
 * 10-15 ms of MAIN per frame at the city spot: a spin on the SPU workers (priority 59) that MAIN (58) starves.
 * run111 (hz-0.151, round 2): 0 sleeps; every verify was refused because round 2 compared the thunk's address with func_00323D8C /
 * func_00462F38 and read the class C fields from the node instead of the entity (node - 160).
 *
 * What this does.  Exactly what PS3_MAIN_DRAIN_WAIT does for func_0029A8EC: it adds time between two polls, never a different
 * poll.  The slots of hook_323d8c and hook_32f24 get wrappers that
 *   - act only for the sweep's own calls (class A: ctx->lr == 0x0032E764, the return address of its vcall; class C: the job
 *     check at lr 0x00462F78 whose caller was called from there: [frame+0xA4] == 0x0032E764);
 *   - call the wrapped hook exactly once for every call, with the unchanged context (its decline path runs the same lifted body,
 *     through a one-line wrapper that counts it), and change nothing it returns (so no poll is skipped, repeated or reordered, and
 *     every poll evaluates the rows after any sleep);
 *   - track the sweep per guest thread and per stack frame: the "anchor" is the first node found still running by a poll that
 *     took the native read-only path (a class A poll, or a class C job check); the anchor coming round again is one whole pass.
 *     A pass is "empty" when, between the two visits, nothing finished, no poll of this thread was declined to the lifted body (a
 *     poll that runs guest code is not a wait) and this thread made no other call of the two functions.  After
 *     PS3_MAIN_SWEEP_WAIT_SPIN empty passes in a row it sleeps PS3_MAIN_SWEEP_WAIT_US before each further visit of the anchor
 *     (before the poll is evaluated).  Any completion, decline, foreign call, new stack frame or lost anchor starts over.
 *   - sleep only after verify(): every node that the next pass will poll (not flagged, parent flagged or none) has a slot-8 descriptor
 *     that kSlot8 lists as pure: class A, class C with the job-check path (read at E = node + K, K = the thunk's adjustment from the
 *     table), or class E, so every poll of an empty pass is a read-only job check.  A node the sweep does not poll yet (its parent is
 *     not done) needs no check: its parent finishing is a completion, which starts over.  If a pollable node is of another class or
 *     takes another path (class D, an override, an unlisted descriptor, a null entry, a list longer than kMaxVerify) the sweep is
 *     "blocked" until the next reset: it never sleeps, as before.  Every refusal is counted per slot-8 descriptor (the census, printed
 *     in the periodic line: how often it was the first refusal of a verify, and how many pollable nodes of it were seen in refused
 *     verifies), and the first refusal of each (reason, descriptor) is printed once with the node, its vtable and the descriptor.
 * Why the game cannot tell: a sleep between two instructions of a thread is a schedule the original could also have had (the
 * thread was descheduled there); the sleeping thread holds no hook lock and no reservation; the poll that follows reads fresh
 * memory.  A job that finishes during a sleep is found on the next poll of its node.  What changes is only how long the wait
 * lasts after the last job finished (up to one sleep) and how much CPU it burns until then.  The classification above only
 * decides WHEN to sleep (it protects sweeps in which MAIN's own polls would have to make progress from being slowed down); it can
 * never change what a poll does.
 *
 * Switches (read once, in ppu_sweep_wait_init, called after ppu_scan_native_init):
 *   PS3_MAIN_SWEEP_WAIT=<0|1>        0 = off (the sweep spins, as before); 1 = on; unset = on exactly when the drain wait is
 *                                    on (PS3_MAIN_DRAIN_WAIT, i.e. PS3_MAIN_SCAN_IDLE_SLEEP_US > 0).  Needs the hook of
 *                                    func_00323D8C (PS3_MAIN_SCAN_NATIVE=1, PS3_MAIN_SCAN_NATIVE_FUNCS with bit 4); with bit 2
 *                                    too (hook_32f24, the default) class C is understood, without it class C nodes refuse
 *   PS3_MAIN_SWEEP_WAIT_US=<n>       sleep per empty pass once it is quiet (default: the drain wait's, else 50; 1..100000)
 *   PS3_MAIN_SWEEP_WAIT_SPIN=<n>     empty passes before the first sleep (default 8, at least 1)
 *   PS3_MAIN_SWEEP_WAIT_TRUST=<list> EXPERIMENT, default empty: hex addresses of status functions of kSlot8 that are NOT provably pure
 *                                    (e.g. 4A9EB0 = class D) which verify() then accepts as if they were.  Sleeping stays exact (it
 *                                    only delays); the risk is a sweep whose invisible polls make progress per poll, which would
 *                                    then advance one step per sleep.  For a console run that asks "is class D what blocks the gate".
 *   PS3_MAIN_SCAN_NATIVE_LOG=<s>     seconds between counter lines (shared with ppu_scan_native.h; default 10, 0 = none)
 */
#ifndef PPU_SWEEP_WAIT_H
#define PPU_SWEEP_WAIT_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

namespace ppsw {

#define PPSW_LIKELY(x)   __builtin_expect(!!(x), 1)
#define PPSW_UNLIKELY(x) __builtin_expect(!!(x), 0)

static const uint32_t kStatusAddr = 0x00323D8Cu;      /* class A: func_00323D8C (the slot wrapped by hook_status) */
static const uint32_t kStatusC    = 0x00462F38u;      /* class C: func_00462F38 */
static const uint32_t kJobAddr    = 0x00032F24u;      /* func_00032F24, the job status (the slot wrapped by hook_job) */
static const uint32_t kSweepRet   = 0x0032E764u;      /* func_0032E030's status vcall returns here (ctx->lr in hook_status) */
static const uint32_t kCRet       = 0x00462F78u;      /* func_00462F38's call of func_00032F24 returns here (ctx->lr in hook_job) */
static const uint32_t kFlagsOff   = 0xBCu;            /* [r1 + 0xBC]: begin of the sweep's done-flag bytes (r1 = the sweep's frame) */
static const uint32_t kParentOff  = 0x7Cu;            /* [r1 + 0x7C]: begin of the parent positions (int32 each, -1 = none) */
static const uint32_t kNodesOff   = 4u, kCountOff = 8u;   /* [entry + 4]: node pointers, [entry + 8]: count (entry = the sweep's r31) */
static const uint32_t kMaxVerify  = 8192u;            /* a longer list is never verified: no sleep */
enum { kRunCap = 4096 };                              /* polls without the anchor coming round: take a new one */

static uint32_t g_on, g_sleep_us = 50, g_spin = 8, g_job_wrapped;
static uint64_t g_polls, g_passes, g_clean, g_dirty, g_sleeps, g_sleep_total_us, g_finished, g_reanchor, g_blocked, g_verifies, g_newframe;
static uint64_t g_cpolls;                             /* of g_polls: the class C job checks */
enum { WHY_OK = 0, WHY_STRUCT = 1, WHY_CODE = 2, WHY_CPATH = 3, NWHY = 4 };
static uint64_t g_why[NWHY];                            /* verify() refusals by reason (the first offender of each refused verify): bad structure, a pollable node of another class, a class C node on another path */
static unsigned long long g_next_us;

/* The slot-8 descriptors of the node vtables (tools/vtscan2.py over the EBOOT; tests/sweep/check_slot8_table.py proves every row from the
 * EBOOT's bytes and that no other slot-8 function exists among the 222 vtables whose offset-to-top is -0xA0).  code = the code address in the
 * slot-8 descriptor of the node's vtable (the thunk, or the function itself), k = the thunk's adjustment of r3 (the function gets
 * r3 = node + k), fn = the status function.
 * cls: CL_A, CL_C, CL_E = provably pure (see the header comment); CL_X = known, not provable (never accepted, except by PS3_MAIN_SWEEP_WAIT_TRUST). */
enum { CL_A = 1, CL_C = 2, CL_E = 3, CL_X = 4 };
struct Slot8 { uint32_t code; int32_t k; uint32_t fn; uint8_t cls; char tag; };
static const Slot8 kSlot8[] = {
    { kStatusAddr,    0, kStatusAddr, CL_A, 'A' },   /* direct (no vtable of the EBOOT has it: the harness and any future class) */
    { 0x006AA824u, -160, kStatusAddr, CL_A, 'A' },   /* x121 */
    { kStatusC,       0, kStatusC,    CL_C, 'C' },
    { 0x006DA108u, -160, kStatusC,    CL_C, 'C' },   /* x40 */
    { 0x006B0E88u,    0, 0x006B0E88u, CL_E, 'E' },
    { 0x006B0E80u, -160, 0x006B0E88u, CL_E, 'E' },   /* x1 */
    { 0x006E3250u, -160, 0x004A9EB0u, CL_X, 'D' },   /* x48: virtual +0xA4, then func_004A9CFC (virtuals +0x8 +0x10 +0x80 +0x90) */
    { 0x006B7074u, -160, 0x00398F34u, CL_X, 'X' },   /* x5 */
    { 0x0064E530u, -160, 0x0007776Cu, CL_X, 'O' },   /* x2: override, calls func_00323D8C first */
    { 0x00645C54u, -160, 0x00014858u, CL_X, 'O' },   /* x1 */
    { 0x006B3490u, -160, 0x0037C26Cu, CL_X, 'O' },   /* x1 */
    { 0x0069E324u, -160, 0x002C6194u, CL_X, 'X' },   /* x1: stores into the entity */
    { 0x006A2B50u, -160, 0x002E9660u, CL_X, 'X' },   /* x1 */
    { 0x006DA91Cu, -160, 0x0046EA84u, CL_X, 'X' },   /* x1: tail virtual +0x84 */
};
static const Slot8* slot8_of(uint32_t code)
{
    for (const Slot8& t : kSlot8) if (t.code == code) return &t;
    return 0;
}
enum { kMaxTrust = 4 };
static uint32_t g_trust[kMaxTrust], g_ntrust;           /* PS3_MAIN_SWEEP_WAIT_TRUST: status functions (fn of kSlot8, class CL_X) verify() accepts */
static bool trusted(const Slot8& t)
{
    if (t.cls != CL_X) return false;
    for (uint32_t i = 0; i < g_ntrust; i++) if (g_trust[i] == t.fn) return true;
    return false;
}

struct Sweep {
    uint32_t r1;            /* the sweep's stack frame: another frame is another sweep */
    uint32_t anchor;        /* entity of the anchor poll */
    uint32_t run;           /* 1: an anchor is set */
    uint32_t passes;        /* empty passes in a row */
    uint32_t polls;         /* polls since the last visit of the anchor */
    uint32_t blocked;       /* verify() said no: never sleep until the next reset */
    uint32_t foreign_snap;  /* this thread's t_foreign / t_lifted at the end of the last anchor poll */
    uint32_t lifted_snap;
};
static __thread Sweep t_sw;
/* What this thread's polls did, counted per thread (another thread's calls say nothing about this sweep):
 * t_foreign = calls of func_00323D8C / func_00032F24 that are not the sweep's (the overrides call the first one, the lifted
 * bodies of declined polls the second), t_lifted = polls that ran the lifted body (a decline: the entity had a virtual call to
 * make, the job was done, ...), counted by the body wrapper below. */
static __thread uint32_t t_foreign, t_lifted;
static __thread ppu_hook_body t_body;
static void body_wrapper(ppu_context* c) { t_lifted++; t_body(c); }

static inline void bump(uint64_t& c) { __atomic_store_n(&c, __atomic_load_n(&c, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED); }
static inline void bump_n(uint64_t& c, uint64_t n) { __atomic_store_n(&c, __atomic_load_n(&c, __ATOMIC_RELAXED) + n, __ATOMIC_RELAXED); }
static inline uint64_t ld(const uint64_t& c) { return __atomic_load_n(&c, __ATOMIC_RELAXED); }

/* The census of refusals: one row per (reason, descriptor).  For WHY_STRUCT the "code" is the detail number of the structure check
 * (1 frame/entry, 2 list header, 3 null node, 4 null vtable, 5 null descriptor); otherwise it is the slot-8 descriptor's code (0 = the
 * descriptor points to code outside the table).  first = verifies whose first refusal it was, nodes = pollable nodes of it seen in
 * refused verifies (a verify counts every pollable node of the list, so the table shows the whole picture, not only the first node).
 * A row is created under a spin lock (a refused verify is rare: at most once per blocked sweep). */
enum { kCensus = 16 };
struct CenRow { uint32_t why, code; uint64_t first, nodes; };
static CenRow g_cen[kCensus];
static uint32_t g_ncen, g_cen_lock;
static uint64_t g_cen_lost;                             /* nodes of rows that did not fit */
struct Hit { uint32_t why, code, j, count, node, vt, opd, extra; uint64_t n; };
static const char* const kWhyName[NWHY] = { "ok", "structure", "pollable node of another class", "class C node off the job-check path" };
static void census_lock(void) { while (__atomic_exchange_n(&g_cen_lock, 1u, __ATOMIC_ACQUIRE)) { } }
static void census_unlock(void) { __atomic_store_n(&g_cen_lock, 0u, __ATOMIC_RELEASE); }
/* merge the offenders of one refused verify: hits[0] is the first node that made it refuse */
static void census_merge(const Hit* hits, uint32_t nh, uint64_t lost)
{
    bool is_new[kCensus]; uint32_t nnew = 0;
    census_lock();
    bump(g_why[hits[0].why]);
    bump_n(g_cen_lost, lost);
    for (uint32_t i = 0; i < nh; i++) {
        uint32_t r = 0;
        while (r < g_ncen && !(g_cen[r].why == hits[i].why && g_cen[r].code == hits[i].code)) r++;
        is_new[i] = false;
        if (r == g_ncen) {
            if (g_ncen >= (uint32_t)kCensus) { bump_n(g_cen_lost, hits[i].n); continue; }
            g_cen[r].why = hits[i].why; g_cen[r].code = hits[i].code; g_cen[r].first = 0; g_cen[r].nodes = 0; g_ncen++;
            is_new[i] = true; nnew++;
        }
        if (i == 0) bump(g_cen[r].first);
        bump_n(g_cen[r].nodes, hits[i].n);
    }
    census_unlock();
    if (nnew) for (uint32_t i = 0; i < nh; i++) if (is_new[i]) {
        const Hit& h = hits[i];
        const Slot8* t = h.why == WHY_STRUCT ? 0 : slot8_of(h.code);
        fprintf(stderr, "[sweep-wait] first refusal (%s): node #%u of %u, node 0x%08X, vtable 0x%08X, slot-8 descriptor 0x%08X, code 0x%08X (%s), detail 0x%08X\n",
                kWhyName[h.why], h.j, h.count, h.node, h.vt, h.opd, h.code,
                t ? (t->cls == CL_X ? "known, not provable" : t->cls == CL_C ? "pure on the job-check path" : "pure") : h.why == WHY_STRUCT ? "structure" : "not in the table", h.extra);
        if (t) fprintf(stderr, "[sweep-wait]   = status function 0x%08X (class %c), thunk adjustment %d\n", t->fn, t->tag, (int)t->k);
    }
}
static void refuse_struct(uint32_t detail, uint32_t count, uint32_t a, uint32_t b, uint32_t c, uint32_t extra)
{
    Hit h; h.why = WHY_STRUCT; h.code = detail; h.j = 0; h.count = count; h.node = a; h.vt = b; h.opd = c; h.extra = extra; h.n = 1;
    census_merge(&h, 1, 0);
}

/* The nodes the next pass will poll (not flagged, parent flagged or none) have pure slot-8 descriptors: class A, class C on the job-check path,
 * class E (kSlot8).  r1 = the sweep's frame, entry = the sweep's r31.  Reads only (the sweep reads the same words).  Conservative: anything
 * unexpected (a null or wild pointer, a long list) says no.  On a refusal it walks the rest of the list to count every pollable node that
 * is not accepted, per descriptor (the census). */
static bool verify(uint32_t r1, uint32_t entry)
{
    bump(g_verifies);
    const ppu_mm m = ppu_mm_take();
    if (r1 < 0x10000u || entry < 0x10000u) { refuse_struct(1, 0, entry, r1, 0, 1); return false; }
    const uint32_t flags = ppsn::rd32(m, r1 + kFlagsOff), parents = ppsn::rd32(m, r1 + kParentOff);
    const uint32_t nodes = ppsn::rd32(m, entry + kNodesOff);
    const int32_t count = (int32_t)ppsn::rd32(m, entry + kCountOff);
    if (count <= 0 || (uint32_t)count > kMaxVerify || flags < 0x10000u || nodes < 0x10000u || parents < 0x10000u) {
        refuse_struct(2, (uint32_t)count, entry, flags, nodes, parents);
        return false;
    }
    Hit hits[kCensus]; uint32_t nh = 0; uint64_t lost = 0;
    for (uint32_t j = 0; j < (uint32_t)count; j++) {
        if (ppsn::rd8(m, flags + j) != 0) continue;                      /* done: the sweep skips it */
        const int32_t par = (int32_t)ppsn::rd32(m, parents + 4u * j);
        if (par >= 0 && (uint32_t)par < (uint32_t)count && ppsn::rd8(m, flags + (uint32_t)par) == 0) continue;   /* its parent is not done: not polled in this pass */
        const uint32_t node = ppsn::rd32(m, nodes + 4u * j);
        if (node < 0x10000u) { refuse_struct(3, (uint32_t)count, node, 0, 0, j); return false; }
        const uint32_t vt = ppsn::rd32(m, node);
        if (vt < 0x10000u) { refuse_struct(4, (uint32_t)count, node, vt, 0, j); return false; }
        const uint32_t opd = ppsn::rd32(m, vt + 8u);
        if (opd < 0x10000u) { refuse_struct(5, (uint32_t)count, node, vt, opd, j); return false; }
        const uint32_t code = ppsn::rd32(m, opd);
        const Slot8* t = slot8_of(code);
        uint32_t why = WHY_CODE, extra = 0;
        if (t) {
            if (t->cls == CL_A || t->cls == CL_E || trusted(*t)) continue;       /* class A: a decline or a foreign call during the pass says if it is not a wait */
            if (t->cls == CL_C && g_job_wrapped) {
                const uint32_t E = node + (uint32_t)t->k;                        /* the entity: what the thunk hands to func_00462F38 */
                const uint32_t job = ppsn::rd32(m, E + 0x190u);
                const int32_t c4 = (int32_t)ppsn::rd32(m, E + 0x2C4u);
                const uint32_t b = ppsn::rd8(m, E + 0x30Eu);
                if (job != 0 && (c4 > 0 || b != 0)) continue;                    /* the job-check path of func_00462F38 */
                why = WHY_CPATH; extra = (job != 0) | ((uint32_t)(c4 > 0) << 1) | (b << 8);
            }
        }
        uint32_t i = 0;
        while (i < nh && !(hits[i].why == why && hits[i].code == code)) i++;
        if (i == nh) {
            if (nh >= (uint32_t)kCensus) { lost++; continue; }
            Hit& h = hits[nh++]; h.why = why; h.code = code; h.j = j; h.count = (uint32_t)count; h.node = node; h.vt = vt; h.opd = opd; h.extra = extra; h.n = 0;
        }
        hits[i].n++;
    }
    if (nh == 0) return true;
    census_merge(hits, nh, lost);
    return false;
}

static inline void sleep_once(void)
{
    const unsigned long long t0 = ps3_qpc_us();
    struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = (long)g_sleep_us * 1000L;
    nanosleep(&ts, 0);
    bump_n(g_sleep_total_us, ps3_qpc_us() - t0);
    bump(g_sleeps);
}

static void report(int force);

/* The bookkeeping around one visible poll (a class A poll, or a class C job check): before it, and after it.  id = the entity. */
struct Pre { bool at_anchor; uint32_t f0, l0; };
static inline Pre poll_pre(Sweep& s, uint32_t r1, uint32_t entry, uint32_t id)
{
    Pre p; p.at_anchor = false; p.f0 = 0; p.l0 = 0;
    if (s.run && s.r1 != r1) { s = Sweep{}; bump(g_newframe); }             /* another sweep: nested, or the next call */
    p.at_anchor = s.run && id == s.anchor;
    if (p.at_anchor) {
        if (s.passes >= g_spin && !s.blocked) {
            if (verify(r1, entry)) sleep_once();                             /* before the poll: the evaluation reads fresh rows */
            else { s.blocked = 1; bump(g_blocked); }
        }
    } else if (!s.run) { p.f0 = t_foreign; p.l0 = t_lifted; }
    bump(g_polls);
    return p;
}
static inline void poll_post(Sweep& s, const Pre& p, uint32_t r1, uint32_t id, bool done)
{
    if (done) {                                                              /* this node finished: the sweep makes progress */
        if (s.run) bump(g_finished);
        s = Sweep{};
        return;
    }
    if (p.at_anchor) {
        bump(g_passes);
        if (t_foreign == s.foreign_snap && t_lifted == s.lifted_snap) { if (s.passes < 0xFFFFu) s.passes++; bump(g_clean); }
        else { s.passes = 0; bump(g_dirty); }
        s.foreign_snap = t_foreign; s.lifted_snap = t_lifted; s.polls = 0;
    } else if (!s.run) {
        if (t_foreign == p.f0 && t_lifted == p.l0) {                         /* a native read-only poll found it running: the anchor */
            s.r1 = r1; s.anchor = id; s.run = 1; s.passes = 0; s.polls = 0; s.blocked = 0;
            s.foreign_snap = t_foreign; s.lifted_snap = t_lifted;
        }
    } else {
        if (++s.polls > (uint32_t)kRunCap) { s = Sweep{}; bump(g_reanchor); }  /* the anchor left the list without a poll saying so */
    }
    if (PPSW_UNLIKELY((ld(g_polls) & 0x3FFFu) == 0)) report(0);
}

/* class A: the sweep's own poll (ctx->lr == kSweepRet); out of line so that every other call of func_00323D8C costs a compare, a counter and a tail call */
__attribute__((noinline)) static void sweep_poll(ppu_context* ctx, ppu_hook_body body)
{
    Sweep& s = t_sw;
    const uint32_t r1 = (uint32_t)ctx->gpr[1], node = (uint32_t)ctx->gpr[3];
    const Pre p = poll_pre(s, r1, (uint32_t)ctx->gpr[31], node);
    t_body = body;                                                           /* a decline runs the lifted body through body_wrapper, which counts it */
    ppsn::hook_323d8c(ctx, body_wrapper);
    poll_post(s, p, r1, node, (uint32_t)ctx->gpr[3] == 2u);
}

static void hook_status(ppu_context* ctx, ppu_hook_body body)
{
    if (PPSW_LIKELY((uint32_t)ctx->lr != kSweepRet)) { t_foreign++; ppsn::hook_323d8c(ctx, body); return; }
    sweep_poll(ctx, body);
}

/* class C: the job check of func_00462F38 (ctx->lr == kCRet).  Its frame is ctx->gpr[1]: [+4] = the caller's r1 (the sweep's frame),
 * [+0x8C] = the caller's r31 (the sweep's entry), [+0xA4] = the saved lr = kSweepRet when the sweep's vcall called it; r31 = the entity. */
__attribute__((noinline)) static void job_poll(ppu_context* ctx, ppu_hook_body body)
{
    const uint32_t f = (uint32_t)ctx->gpr[1];
    const ppu_mm m = ppu_mm_take();
    if (ppsn::rd32(m, f + 0xA4u) != kSweepRet) { t_foreign++; ppsn::hook_32f24(ctx, body); return; }   /* func_00462F38 called by something else */
    Sweep& s = t_sw;
    const uint32_t r1 = ppsn::rd32(m, f + 4u), entry = ppsn::rd32(m, f + 0x8Cu), id = (uint32_t)ctx->gpr[31];
    const Pre p = poll_pre(s, r1, entry, id);
    bump(g_cpolls);
    t_body = body;
    ppsn::hook_32f24(ctx, body_wrapper);
    poll_post(s, p, r1, id, (uint32_t)ctx->gpr[3] == 2u);
}

static void hook_job(ppu_context* ctx, ppu_hook_body body)
{
    if (PPSW_LIKELY((uint32_t)ctx->lr != kCRet)) { t_foreign++; ppsn::hook_32f24(ctx, body); return; }
    job_poll(ctx, body);
}

static void report(int force)
{
    const unsigned long long now = ps3_qpc_us();
    if (!force && (ppsn::g_log_us == 0 || now < __atomic_load_n(&g_next_us, __ATOMIC_RELAXED))) return;
    __atomic_store_n(&g_next_us, now + (ppsn::g_log_us ? ppsn::g_log_us : 10000000ull), __ATOMIC_RELAXED);
    const uint64_t sl = ld(g_sleeps);
    fprintf(stderr, "[sweep-wait] t=%llus %s: %llu polls (%llu job checks), %llu sweeps (%llu empty, %llu not), %llu sleeps (%llu us, avg %llu us), "
            "%llu finished, %llu re-anchored, %llu new frames, %llu verifies (%llu refused: structure %llu, class %llu, class C path %llu)\n",
            (now - ppsn::g_t0_us) / 1000000ull, g_on ? "on" : "off", (unsigned long long)ld(g_polls), (unsigned long long)ld(g_cpolls),
            (unsigned long long)ld(g_passes), (unsigned long long)ld(g_clean), (unsigned long long)ld(g_dirty), (unsigned long long)sl,
            (unsigned long long)ld(g_sleep_total_us), (unsigned long long)(sl ? ld(g_sleep_total_us) / sl : 0), (unsigned long long)ld(g_finished),
            (unsigned long long)ld(g_reanchor), (unsigned long long)ld(g_newframe), (unsigned long long)ld(g_verifies), (unsigned long long)ld(g_blocked),
            (unsigned long long)ld(g_why[WHY_STRUCT]), (unsigned long long)ld(g_why[WHY_CODE]), (unsigned long long)ld(g_why[WHY_CPATH]));
    if (ld(g_verifies) == 0) return;
    /* the census, one line: <code>:<function><class>/<reason> first <verifies it blocked first> nodes <pollable nodes seen in refused verifies> */
    CenRow rows[kCensus]; uint32_t n; uint64_t lost;
    census_lock(); n = g_ncen; memcpy(rows, g_cen, sizeof rows); lost = ld(g_cen_lost); census_unlock();
    char buf[2048]; size_t o = 0;
    buf[0] = 0;
    for (uint32_t i = 0; i < n && o + 160 < sizeof buf; i++) {
        const Slot8* t = rows[i].why == WHY_STRUCT ? 0 : slot8_of(rows[i].code);
        if (rows[i].why == WHY_STRUCT) o += (size_t)snprintf(buf + o, sizeof buf - o, "%sstructure#%u first %llu nodes %llu", o ? "; " : "", rows[i].code, (unsigned long long)rows[i].first, (unsigned long long)rows[i].nodes);
        else if (t) o += (size_t)snprintf(buf + o, sizeof buf - o, "%s%08X=func_%08X(%c%s) first %llu nodes %llu", o ? "; " : "", rows[i].code, t->fn, t->tag, rows[i].why == WHY_CPATH ? ",off the job-check path" : "",
                                          (unsigned long long)rows[i].first, (unsigned long long)rows[i].nodes);
        else o += (size_t)snprintf(buf + o, sizeof buf - o, "%s%08X=?(not in the table) first %llu nodes %llu", o ? "; " : "", rows[i].code, (unsigned long long)rows[i].first, (unsigned long long)rows[i].nodes);
    }
    fprintf(stderr, "[sweep-wait]   refusals by slot-8 descriptor: %s%s(%llu nodes in rows that did not fit)\n", buf, o ? "; " : "", (unsigned long long)lost);
}

} /* namespace ppsw */

/* After ppu_scan_native_init() (ppu_run): installs the wrappers over hook_323d8c's (and hook_32f24's) slots when the wait is on. */
extern "C" void ppu_sweep_wait_init(void)
{
    using namespace ppsw;
    static int done = 0;
    if (done++) return;
    const char* e = getenv("PS3_MAIN_SWEEP_WAIT");
    const bool want = (e && *e) ? (e[0] != '0') : ppsn::g_dw_on != 0;
    g_sleep_us = ppsn::g_dw_sleep_us ? ppsn::g_dw_sleep_us : 50;
    if ((e = getenv("PS3_MAIN_SWEEP_WAIT_US")) && *e) g_sleep_us = (uint32_t)strtoul(e, 0, 10);
    if ((e = getenv("PS3_MAIN_SWEEP_WAIT_SPIN")) && *e) g_spin = (uint32_t)strtoul(e, 0, 10);
    if (g_spin < 1) g_spin = 1;
    if (g_sleep_us > 100000) g_sleep_us = 100000;
    if ((e = getenv("PS3_MAIN_SWEEP_WAIT_TRUST")) && *e) {                       /* "4A9EB0,398F34": status functions of kSlot8 (class not provable) to accept */
        while (*e) {
            char* end = 0;
            const uint32_t fn = (uint32_t)strtoul(e, &end, 16);
            if (end == e) break;
            bool known = false;
            for (const Slot8& t : kSlot8) if (t.cls == CL_X && t.fn == fn) known = true;
            if (known && g_ntrust < (uint32_t)kMaxTrust) g_trust[g_ntrust++] = fn;
            else fprintf(stderr, "[sweep-wait] PS3_MAIN_SWEEP_WAIT_TRUST: 0x%08X ignored (%s)\n", fn, known ? "too many" : "not a not-provable status function of the table");
            e = end; while (*e == ',' || *e == ' ') e++;
        }
    }
    const bool have = (ppsn::g_enabled_mask & (1u << ppsn::F_323D8C)) != 0 && ppu_hook_exists(kStatusAddr);
    const bool have_job = (ppsn::g_enabled_mask & (1u << ppsn::F_32F24)) != 0 && ppu_hook_exists(kJobAddr);
    g_on = want && g_sleep_us > 0 && have && ppu_hook_set(kStatusAddr, hook_status) ? 1u : 0u;
    g_job_wrapped = g_on && have_job && ppu_hook_set(kJobAddr, hook_job) ? 1u : 0u;
    if (g_on) fprintf(stderr, "[sweep-wait] ON (the lifted func_0032E030 sweep sleeps %u us before each visit of its anchor after %u empty passes; classes: func_00323D8C%s, func_006B0E88, through direct or adjustor-thunk slot-8 descriptors; PS3_MAIN_SWEEP_WAIT=0 kills it)\n",
                      g_sleep_us, g_spin, g_job_wrapped ? ", func_00462F38" : " only (no hook of func_00032F24: class C nodes refuse)");
    if (g_on) for (uint32_t i = 0; i < g_ntrust; i++) fprintf(stderr, "[sweep-wait] TRUSTING func_%08X: NOT proven pure, accepted by PS3_MAIN_SWEEP_WAIT_TRUST (an experiment)\n", g_trust[i]);
    else fprintf(stderr, "[sweep-wait] off (%s)\n", !want ? "PS3_MAIN_SWEEP_WAIT=1 turns it on" : !have ? "it needs the hook of func_00323D8C (PS3_MAIN_SCAN_NATIVE=1)" : "a sleep of 0 us");
}

/* test access: every counter */
extern "C" void ppu_sweep_wait_stats(uint64_t out[16])
{
    using namespace ppsw;
    memset(out, 0, 16 * sizeof(uint64_t));
    out[0] = ld(g_polls); out[1] = ld(g_passes); out[2] = ld(g_clean); out[3] = ld(g_dirty); out[4] = ld(g_sleeps); out[5] = ld(g_sleep_total_us);
    out[6] = ld(g_finished); out[7] = ld(g_reanchor); out[8] = ld(g_blocked); out[9] = ld(g_verifies); out[10] = ld(g_cpolls); out[11] = ld(g_newframe); out[12] = g_on;
    out[13] = ld(g_why[WHY_STRUCT]); out[14] = ld(g_why[WHY_CODE]); out[15] = ld(g_why[WHY_CPATH]);
}
extern "C" void ppu_sweep_wait_report(void) { ppsw::report(1); }

#endif /* PPU_SWEEP_WAIT_H */
