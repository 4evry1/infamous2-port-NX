"""Negative controls: one-line corruptions of ppu_scan_native.h.  build_test.py --mutant=N applies number N (1-based) to a
copy of the header; the test built from it MUST fail (run_scan_tests.sh checks).  MUTANTS = [(name, old text, new text)].
The old text occurs exactly once in the header.  The last entry is the one a host test cannot see (an arm64 barrier)."""
_SCAN_MUTANTS = [
    ("done is min > ticket, not >=", "o.result = fin >= ticket ? 1u : 0u;", "o.result = fin > ticket ? 1u : 0u;"),
    ("lane 6 left out of the minimum", "fin = r9 < l6 ? r9 : l6;", "fin = r9;"),
    ("r9 (min of lanes 0..5) is the middle lanes only", "r9 = lane0 < mid ? lane0 : mid;", "r9 = mid;"),
    ("lane 0 is not masked out of the middle minimum", "const u16x8 keep = { 0xFFFF, 0xFFFF, 0, 0, 0, 0, 0, 0xFFFF };", "const u16x8 keep = { 0xFFFF, 0, 0, 0, 0, 0, 0, 0xFFFF };"),
    ("the saved-LR store of func_0038ABF8 goes to the wrong slot", "const uint32_t ea[2] = { fc, fc + 0x90u };", "const uint32_t ea[2] = { fc, fc + 0x98u };"),
    ("a stale token reads as not done", "o.early = 1; o.result = 1; o.r4 = 1;", "o.early = 1; o.result = 0; o.r4 = 1;"),
    ("func_00032F24 does not clear the token count when done", "if (o.result) { wr8(m, r3 + 0x66C, 0); ctx->gpr[3] = 2; } else ctx->gpr[3] = 1;", "if (o.result) { ctx->gpr[3] = 2; } else ctx->gpr[3] = 1;"),
    ("func_00323D8C returns 2 for a running job", "ctx->gpr[3] = 1;                                                  /* r4: func_0038ABF8's, which func_00032F24 passes on */", "ctx->gpr[3] = 2;                                                  /* r4: func_0038ABF8's, which func_00032F24 passes on */"),
    ("func_00032F24 handles the count 0 path itself", "if (rd8(m, a_cnt) == 0) { lod_site(ctx, body, m, (uint32_t)r3); return; }", "if (rd8(m, a_cnt) == 0) { ctx->gpr[3] = 2; return; }"),
    ("the stack stores are not byte swapped", "VM_MM_ST(uint64_t, &m, ea[i], __builtin_bswap64(v[i]));", "VM_MM_ST(uint64_t, &m, ea[i], v[i]);"),
    ("the frame-alias test of func_00323D8C is gone", "if (PPSN_UNLIKELY(hit(a_1d8, 4, lo, size) || hit(a_190, 4, lo, size))) { decline(ctx, body, F_323D8C, D_ALIAS); return; }", "if (0) { decline(ctx, body, F_323D8C, D_ALIAS); return; }"),
    ("the idle scan of func_0029A8EC writes", "            nodes++;\n            if (!o.result && wws_assist(obj, tok, kDrainRet, 0))", "            nodes++; wr8(m, tok + 1, 0);\n            if (!o.result && wws_assist(obj, tok, kDrainRet, 0))"),
    ("func_00323D8C does not write its callee frames", "st_run<13>(m, ea, v, fc, fa + 0xB0u);", "(void)ea; (void)v;"),
    ("[arm64 only] the acquire fence after the first lane is gone", "PPU_FENCE(acq_rel);                                         /* lwsync */", "/* no fence */"),
]
# The animation LOD (HZ_ANIM_LOD): (name, old text, new text, run arguments, environment).  Each is killed by `test_scan_real lod` under the
# environment given: the settings of the run are part of the mutant, because mode 1 without HZ_ANIM_LOD_TIMEBASE_OK=1 is a case of its own.
_ON = "HZ_ANIM_LOD=1 HZ_ANIM_LOD_TIMEBASE_OK=1"
_SHADOW = "HZ_ANIM_LOD=2"
_LOD_MUTANTS = [
    ("LOD: HZ_ANIM_LOD=1 without HZ_ANIM_LOD_TIMEBASE_OK=1 is the mode on", "g_lod_mode = want == LOD_ON && timebase_ok ? LOD_ON : LOD_SHADOW;", "g_lod_mode = want == LOD_ON ? LOD_ON : LOD_SHADOW;", "lod", "HZ_ANIM_LOD=1"),
    ("LOD: a changed skeleton is not a new object", "if (e->owner != owner || e->skeleton != skeleton) {", "if (e->owner != owner) {", "lod", _SHADOW),
    ("LOD: Cole's own job is decided like any other", "if (rd32(m, cole + kLodColeAnim) == job) {", "if (0) {", "lod", _SHADOW),
    ("LOD: no limit on the skips in a row", "kLodMaxSkips = 3,", "kLodMaxSkips = 99,", "lod", _ON),
    ("LOD: an old evaluation is no reason to evaluate", "if (tick - e->eval_tick > (uint32_t)kLodMaxSkips + 1u) return lod_forced(LF_STALE, e, tick);", "if (0) return lod_forced(LF_STALE, e, tick);", "lod", _ON),
    ("LOD: a token byte of 0xFF is no reason to evaluate", "if (rd8(m, job + kLodJobToken) == kLodNoToken) return lod_forced(LF_TOKEN, e, tick);", "if (0) return lod_forced(LF_TOKEN, e, tick);", "lod", _ON),
    ("LOD: a NaN position counts as a distance", "if (!(s >= 0.0) || s > 1e30) return false;", "if (s > 1e30) return false;", "lod", _ON),
    ("LOD: another thread is decided like MAIN", "if (!lod_is_main(ctx->thread_id, true)) { bump(g_lod_forced[LF_THREAD]); return false; }", "if (0) { bump(g_lod_forced[LF_THREAD]); return false; }", "lod", _ON),
    ("LOD: the skip stores the count byte", "bump(g_lod_real);", "bump(g_lod_real); wr8(m, job + 0x66C, 1);", "lod", _ON),
    ("LOD: the skip returns 0, not 2", "ctx->gpr[3] = 2; ctx->gpr[4] = (uint32_t)(job + kLodJobToken);", "ctx->gpr[3] = 0; ctx->gpr[4] = (uint32_t)(job + kLodJobToken);", "lod", _ON),
    ("LOD: func_000323C8 before the decision is not counted", "if (e->c8_out_tick == tick) { bump(g_lod_ws_same); e->ws_hit |= 1; }", "if (0) { bump(g_lod_ws_same); e->ws_hit |= 1; }", "lod", _SHADOW),
    ("LOD: a func_000323C8 call inside the count-0 body counts as outside", "const bool inside = t_lod_body != 0;", "const bool inside = false;", "lod", _SHADOW),
    ("LOD: the far tier runs at the mid rate", "const uint32_t period = tier == LT_MID ? 2u : 4u;", "const uint32_t period = 2u;", "lod", _ON),
    ("LOD: a second call on a tick decides again", "if (e->dec_tick == tick) {", "if (0) {", "lod", _ON),
    ("LOD: a second call on a tick is not counted against the skip limit", "        e->streak++;\n        return g_lod_mode == LOD_ON;\n    }", "        return g_lod_mode == LOD_ON;\n    }", "lod", _ON),
    ("LOD: Cole absent is no reason to evaluate", "if (cole == 0) return lod_forced(LF_NOCOLE, e, tick);", "if (0) return lod_forced(LF_NOCOLE, e, tick);", "lod", _SHADOW),
    ("LOD: the skip limit is not checked (calls on later ticks)", "\n    if (e->streak >= kLodMaxSkips) return lod_forced(LF_STREAK, e, tick);", "\n    if (0) return lod_forced(LF_STREAK, e, tick);", "lod", _ON),
    ("LOD: the decision runs although HZ_ANIM_LOD is off", "if (PPSN_LIKELY(!g_lod_mode)) { decline(ctx, body, F_32F24, D_COUNT0); return; }", "if (0) { decline(ctx, body, F_32F24, D_COUNT0); return; }", "lod", "HZ_ANIM_LOD=0"),
]
# the arm64 barrier stays the last mutant: SURVIVES_ON_X86 below counts it from the end
MUTANTS = _SCAN_MUTANTS[:-1] + [m[:3] for m in _LOD_MUTANTS] + _SCAN_MUTANTS[-1:]
MUTANT_RUN = {len(_SCAN_MUTANTS) - 1 + i + 1: (m[3], m[4]) for i, m in enumerate(_LOD_MUTANTS)}    # 1-based number -> (test mode, environment); the others run `equiv --trials 4000`
SURVIVES_ON_X86 = {4, len(MUTANTS)}    # 1-based numbers a host test cannot kill: #4 reads lane 0 a second time after the fence, which only a CONCURRENT write
                                       # can tell from the first read (equivalent on static memory); the last is the barrier itself
