# edgezlib_test -- host proof of switch/natives/edgezlib_native.c

The native takes over `edgeZlibInflateRawData` (0x3D80) of SPU image 1 (`spu_0000_at_007FA100`, the Edge Zlib inflate task). These files are the
test the native was proved with, copied as they ran. Their paths assume the layout of the session directory they were written in
(`codex-work/2026-11-26/edgezlib/`: `orig/` holds the unhooked lifted module and the SPU ELF, `build/` the objects, `tools/` and `test/` these files);
that directory also holds the logs and `RESULT.md` (what was run, with the numbers).

| file | what |
|---|---|
| `ez_harness.c`, `stubs_ez.c` | the replay: two SPU contexts run the same call sequence, B the lifted module without a hook (`ref_*`), A the module with its hook through the engine's REAL native dispatch (cut out of spu_channels.c by `enemy/test/extract_real_dispatch.py`) and the real native. Generators: `real` (the game's PSARC blocks, read in place), `fuzz`, `mut`, `synth`, `dyn`, `dynv`, `rand`, `bench`. What is compared, and the dead-scratch rules, are in the header comment |
| `mt_native.c` | the native's per-thread state under 4 real threads (ASAN/UBSAN, TSAN) |
| `bench_inflate.c` | zlib against libdeflate on the real blocks (informational) |
| `gen_lifted.py`, `cc_lifted.sh`, `build_harness.sh` | the hooked and the reference copy of the lifted module for the host, the harness build (`build_harness.sh [mutant-name|asan]`) |
| `mutate.py`, `run_mutants.sh` | the mutation check: 16 seeded bugs of the native, each must make the harness fail |
| `campaign.sh`, `campaign_seq.sh` | the campaign in pieces of a few minutes (heavy.sh --small); `_seq` runs every block of the archives |
| `psarc_index.py`, `blockstats.py` | lists the compressed blocks of the PSARC archives (nothing copied) and their size statistics |
| `callgraph.py`, `closure.py`, `live_after_call.py`, `find.py` | static facts from the lifted C: the function map, the call closure and stack bound, and the check that no volatile register but r3 is live after a return from 0x3D80 |
| `cc_aarch64.sh` | the native and the hooked module compiled for AArch64 in the Switch build image, with the port's flags |

Short form (from the session directory): `tools/build_lifted_objs.sh`-style objects, `tools/build_harness.sh`, then
`build/h/ez_harness <real|fuzz|mut|synth|dyn|dynv|rand> <cases> <seed> build/psarc_blocks.tsv`; exit status 0 = no difference.
`EZ_MODE=2` runs the native in its own check mode, `EZ_SEQ=<first block>` makes `real` walk the blocks in order, `EZ_STOP=1` stops at the first failure.
