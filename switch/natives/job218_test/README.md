# job 218 native tests (host, x86-64)

Tests of `switch/natives/job218_native.c` through the engine's own dispatch path (hooks in the Switch lift, `spu_native_entry`,
the job replay of the recordings of `native-jobs/rec_all/ovl218_*`). Nothing here is part of the Switch build.

The harness is the job-replay oracle of `codex-work/2026-11-20/spurs-replay/host` (copied to `codex-work/2026-11-20/job218-decoders/host`
with three changes: `build.py` takes the job modules from the SWITCH lift (`JLIFT`, default `upstream-052/work/port-switch/spu`, the one with the
native hooks) and compiles `NATIVE_SRCS` (NEON natives; `x86neon.h` stands in for `arm_neon.h`), and the default runtime tree is a snapshot `eng/`).

* `x86neon.h`     the NEON intrinsics the natives use, on SSE4.1/AVX2/FMA (MXCSR in round-toward-zero + FTZ + DAZ, as the SPU run sets it)
* `rb.py`         rebuild + replay the 60 recordings with the natives on (mode 1) and as a check run (mode 2, `PS3_NATIVE_J218=2`): pass counts and per-function native / declined / differ
* `fuzz_native.c` `PS3_J218_FUZZ=<rounds>`: every call that reaches a native first runs <rounds> mutated copies of itself, native model vs lifted function, whole local store + ABI registers;
                  `PS3_J218_HDEP=0..5` the dependency pattern of the hierarchy lists, `PS3_J218_BENCH=<reps>` timing (x86, model alone). The keyframe samplers 0x19A20 / 0x1B5F0 get a
                  structure-aware mutation (`fz_mutate_trk`): random sparse bitmaps and prefix or arbitrary masks, headers with random widths, random records, slots with collisions,
                  stores aimed at what the call reads (bitmaps, keyframe arrays, slots, headers, the job's pool, the spilled registers), inputs placed inside the spill area, a frame distance of zero, lane-wise register variants
* `fz.py`         build + run the fuzz exe (`fz.py <rounds> [PS3_J218_FUZZ_SEED=n ...]`)
* `mut.py`        mutation and negative controls: one text mutation of the native a variant, replay (and with --fuzz the fuzz) must fail; `img_219` registers the natives for another image: none may run;
                  `tg_equiv` is an equal-result change, the control that the harness does not flag everything
* `trace_native.c` records entry/exit state of lifted functions (used to read the formats); `tb.py` builds it with extra hooks (a scratch copy of the lift, `JLIFT`) and records the recordings' calls
* `tm.c`, `tmb.py` offline test: the model (`j218_core`) on every recorded call of a trace directory against the recorded exit state of the lifted function, no replay needed (seconds):
                  `python3 -I tmb.py run <trace dir> <function index> <addr hex>` (function index = FN_ enum of the source: 9 = 0x19A20, 10 = 0x1B5F0)
* `est_test.c`    all 2^32 words through `frest_` / `frsqest_` (the NEON estimates of the natives) and the helpers `spu_frest` / `spu_frsqest`: must print 0 mismatches (about 20 s)

`python3 -I rb.py nat2`; `python3 -I fz.py 150`; `python3 -I mut.py [--fuzz] [names]`. Each needs the clang of `infamous2-port/tools-cache`
and `systemd-run` (memory cap 4G, no swap); the scripts use absolute paths of this machine's tree.

`host/` is a copy of the scratch harness sources (build.py, replay_suite.py, replay_main.c, stubs.c, gen_register.py, gen_pm_cont.py) for reference; the scripts above run from
`codex-work/2026-11-20/job218-decoders` (the same files, plus the runtime snapshot `eng/`, the recording links `rec218/` and the build directories). Results: that folder's RESULT.md
(and `codex-work/2026-11-20/job218-native/RESULT.md` for the first three natives).

## The keyframe samplers 0x19A20 / 0x1B5F0 (2026-11-26)

Registers. The lifted samplers leave their temporaries in r2, r3, r14..r17 and r19..r79 (W, 67 registers); the models leave them as they were on entry.
`liveproof/liveproof.py` proves that none of W is read after either function returns before it is written:

    python3 -I liveproof/liveproof.py <work/port-switch-i/spu/jobmod_ab654d30fd90_efe70/spu_recomp.c> --image <.../spu/jobmods/jobmod_ab654d30fd90_efe70.bin> \
        --env-pm <infamous2-port/work/port/spu/wwsjob_pm_at_008E5B00/spu_recomp.c> [--nokill 16320,17280,1C510,17780,18B80,5814,13FC0,1A570,179C0,19A20,1B5F0]

It parses the lifted C (`liftparse.py`: 933 functions, every statement classified, nothing skipped), builds whole-module backward liveness with callee
summaries (read-before-write sets, must-write sets), resolves the module's indirect transfers (constant `bi`, PC-relative idiom, jump tables from the
module image, function pointers = image words and immediates) and prints, for the 6 call sites of 0x1B5F0 and the 2 of 0x19A20, the registers live after
the return and their intersection with W. The policy module's own reads after the job returns (r3, r4) are the environment.
`selftest_liveproof.py` (17 hand-written micro modules) and `proof_mutations.py` (one injected read in the real module: 7 cases) show the engine is not blind.
The sampler natives compare every register but W in the check run and in the fuzz (`j218_dead_after`); `-DJ218_TEST_POISON` (host builds only) fills W with
garbage after each native call, `-DJ218_POISON_ALSO='||r==81'` poisons a live register as a control.

Test drivers (they use the scratch tree `codex-work/2026-11-26/spu-natives/j218/`, which holds `host/`, the lifted-module copy with the hooks, the build
dirs): `run.py build|replay|fuzz` (replay modes 0 off / 1 on / 2 check), `batch_fuzz.sh <variant> <rounds> <seeds...>`, `mutate.py` + `mut.json` (the
mutation / control list; each variant is built as a fuzz exe and run in replay mode 1, mode 2 and the fuzz), `est_build.py` (est_test.c: all 2^32 words
through the NEON estimate code of the natives vs spu_frest / spu_frsqest). Run each under `heavy.sh`.
