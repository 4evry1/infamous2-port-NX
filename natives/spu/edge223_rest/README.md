# edge223_rest: a generated native for the Edge Geometry job's per-segment driver (image 223, function 0x5740)

Image 223 is `jobmod_d0d15ec83992_ea2a0`, Sony's Edge Geometry job. Its heavy kernels are hand-written natives in `../edge223_native.c`
(skinning 0xD0A8, cull 0xA3C8 / 0xA798, vertex decompression 0x4448, vertex compression 0x99E8, index decompression 0xC7B8). What stayed lifted
was the code around them: **0x5740**, which runs once per segment, and the functions it calls. On the console (runs 102 and 105, hz-0.134 / hz-0.135)
that remainder was 2.85 to 4.3 % of the SPURS workers' busy time; 0x5740 and what it calls was about two thirds of it.

## What 0x5740 does (read from the lifted statements and the call graph, not decompiled)

Arguments: r3 .. r9 (the job's context, the segment's descriptor in r7, ...). It builds the segment's work area (0x7198), runs vertex decompression (0x4448) and
waits for its DMA (the tag-wait loop at 0x58B0: `wrch MFC_WrTagMask / WrTagUpdate`, `rdch MFC_RdTagStat`, with interrupts disabled around the channel
writes), transforms the bone matrices (0x5490) and skins (0xD0A8), accumulates blend shapes (0x41F8), decompresses indices (0xD030 -> 0xC7B8), culls
(0xA798), then walks the output streams: 0x7860 (+ 0x6608, 0x68C0), 0x4100 (-> 0x7B70, 0x7EC0), 0x7570, 0x42E8 (-> 0x9780: vertex compression), 0x76C0,
0x6A40, 0x7B70, 0x7EC0 build and issue the DMA that puts the results out (every `MFC_LSA / EAL / Size / TagID / Cmd` quintuple is a `spu_wrch` sequence
in the lifted text), and returns. Between the calls sits straight-line code and three table-fill loops (0x5C98, 0x5CD8, 0x5DA0). It is called from the
job's driver loop at 0x6138 (`jobmod_..._spu_func_00006138`), the only caller.

## What is native

`edge223_rest_k_5740.inc` is **generated** by `gen/gen223k.py` from the lifted text (`work/port-switch/spu/jobmod_d0d15ec83992_ea2a0/spu_recomp.c`).
It is the lifted statements of 0x5740, in the same order, on local copies of the registers, with the callees pasted in at their call sites
(0x7198 0xE200 0x6E08 0x4100 0x7B70 0x7EC0 0x7860 0x6608 0x68C0 and the small helpers 0x6498 / 0x64A8). Everything that is a heavy kernel or a loop
the lifted code already compiles well stays a call: 0x4448 0xD0A8 0xA798 0xD030 0x5490 0x41F8 (native or lifted, whatever is hooked there), and the
functions with statement forms the generator does not model (0x83C8 a jump-table switch, 0x7570 0x76C0 0x42E8 0x6A40: conditional or computed
branch-indirect, indirect calls, 0x9780 ...). A call-out stores the registers its callee reads (and may write and the code after the call needs), makes
the call exactly as the lifted code does (`spu_link`, host depth, `spu_drain_call`, image restore), and reloads what it may have written. The
registers are `R[n]` locals; the exit stores r0 r1 r3 r80..r127 and the matched volatile registers r2 r6..r10 that the written ones.

What makes it faster (job-217 work, `switch/natives/enemy/gen217k.py`, adapted): no register traffic through the context, no per-call link /
depth / drain / restore for the pasted-in calls, constant shuffle controls (immediates, insert masks of the aligned stack pointer) turned into lane shuffles,
`rotqby` by a known amount into a lane rotate. The job's constant pool (poolscan.py: 90 quadwords of the data area that every recording holds identically)
is **not** folded in this native (`--no-pool`): the guard it needs on stores of unknown address cost more than the folds saved (dynamic aarch64
instructions per call over 300 captured calls: 7,945 with the pool, 4,356 without; the lifted closure it replaces 11,782).

## Why it is exact

* **Local store**: every `spu_ls_write128` / `spu_ls_read128` of the lifted text, with the lifted address expression and in the lifted order (the dead
  stack frames of the pasted-in callees are written too). **Channel / DMA / event effects**: every `spu_wrch` / `spu_rdch` / `spu_rchcnt` is the same call,
  in the same order, with the same value, between the same stores; the runtime does the DMA.
* **Interrupts**: the lifted code takes an interrupt (or a stop request) only where it leaves a function by the trampoline: the constant
  branch-indirect around a channel sequence (`bid` / `bie`) when `SPU_CONST_BI_OK` says no. The native evaluates the same macro at the same place. When it
  says no, the native stores the registers the lifted continuation reads, sets `pc` / the trampoline exactly as the lifted code does, and runs
  `spu_drain_call(ctx, <the return address of the call it is inside, or of 0x5740 itself>)`: the runtime's own drain dispatches the interrupt handler and the lifted
  entry function of the branch target, which completes the callee (or the function). The native reloads what the continuation wrote and goes on after the call.
  A transfer the native cannot continue (anything but a constant bi) is not generated: such a callee is a call-out.
* **Registers**: r0, r1, r3, r80..r127 as the lifted function leaves them; r2 and r6..r10 matched too (below); the other volatile registers (r4 r5 r11..r79)
  are left as they were at entry where the lifted function would have changed them. `gen/callsites.py` proves, by liveness over the lifted statements
  (the module's own call graph, `liveness.py`), that none of them is live after the only call site (0x6138) except r2 r6..r10, which the native
  matches. The proof is conservative (a call reads what any path of its callee closure reads).
* **Floats**: the only float operation of the pasted-in code is `spu_fcgt_lean`, the lifted helper; there is no speculative float block in this native.
* **Declined, before anything is written** (the lifted function runs): FPCR not round-toward-zero + flush-to-zero (aarch64), r1 / r7 not quadword
  aligned (the folds assume it).

## Switches

`PS3_NATIVE_EDGE_REST` 1 (default) on, 0 off, 2 check run (for functions with channel access, this one included, a check run cannot run the function twice:
the lifted function runs); `PS3_NATIVE_EDGE_REST_FN` hex mask; `PS3_NATIVE_EDGE=0` turns every Edge native off. `-DEDGE_NO_REST` leaves it out of
`edge223_native.c`. One line per SPU thread every 10 s on stderr: `[edge-rest] (this SPU thread) 0x5740: calls, native, declined (...)`.

## Files

`edge223_rest.inc` the glue (gate, statistics, registration, call-out table), `edge223_rest_tab.inc` the function list, `edge223_rest_callouts.inc` the lifted
functions the native calls (test builds define them), `edge223_rest_k_5740.inc` the generated function (and `edge223_rest_k_all.inc`).
`gen/` the generator and its tools, `test/` the host tests. Regenerate (from the repository root):

```
python3 -I natives/spu/edge223_rest/gen/gen_all.py work/port-switch/spu/jobmod_d0d15ec83992_ea2a0/spu_recomp.c natives/spu/edge223_rest \
    5740:chan -- --callout=4448,D0A8,A798,A3C8,C7B8,99E8,D030,9930,5490,41F8 --no-pool --extra-ret=2,6,7,8,9,10
python3 -I natives/spu/edge223_rest/gen/callsites.py <lifted spu_recomp.c> 5740 --all      (MATCHED=2,6,7,8,9,10 in the environment)
python3 -I natives/spu/edge223_rest/gen/patch_hooks.py <lifted spu_recomp.c> jobmod_d0d15ec83992_ea2a0 5740   (or lift with switch/natives-switch.txt)
python3 -I switch/tools/check_sysregs.py natives/spu/edge223_native.c natives/spu/edge223_rest/*.inc
```

The generated text carries the sha256 of the lifted functions it was made from; a changed lift needs a regeneration (`gen223k.py ... --check` of the
job-217 tool is not ported: compare the header comment).
