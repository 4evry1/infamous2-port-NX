# SPURS kernel natives (Switch)

Two natives of the firmware SPURS kernel (`lle_spu`, lifted by `engine/tools/lift_firmware_spu.py`, which has no natives list):

| native | lifted function | env switch | file |
|---|---|---|---|
| idle select loop | `libsre_body_21480` (image 102) 0xCC8 | `PS3_NATIVE_SPURS_KSEL` 1 on (default), 0 off, 2 check run | `../spurs_kernel_native.c` (+ `../spurs_kernel_ref.inc`, generated) |
| workload select | `libsre_spu_20380` (image 100) 0x290 | `PS3_NATIVE_SPURS_SEL290` 1 on, 0 off (default) | `../spurs_select290_native.c` (+ `../spurs_select290_body.inc`, generated) |

`PS3_SPU_NATIVE=0` turns both off too. Stats lines on stderr: `[spurs-ksel]`, `[spurs-sel290]`.

* `kernel_text.py`  the function texts (sha256) the natives were verified against. Every tool refuses another lift.
* `patch_hooks.py <spu_recomp.c> [--sel290] [--remove]`  the text patch that puts the native's call at the head of the lifted function (idempotent). `switch/scripts/lift_post.py`
  runs it on `<work>/lle_spu/libsre_body_21480/spu_recomp.c` and `libsre_spu_20380/spu_recomp.c`; `switch/scripts/lift.sh` builds the two natives as `zz_native_*` TUs.
* `gen_ref.py`, `gen_sel290.py`  regenerate the two `.inc` files from a lift (`python3 -I gen_ref.py <lifted file> ../spurs_kernel_ref.inc`).

Verification harness, receipts and the argument: `codex-work/2026-11-26/spurs-kernel/` (RESULT.md).
