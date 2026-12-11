#!/usr/bin/env python3
"""patch_hooks.py <libsre_body_21480/spu_recomp.c> [--remove]   (python3 -I; idempotent; called by switch/scripts/lift_post.py)

Puts the call of the native SPURS-kernel idle select loop (switch/natives/spurs_kernel_native.c, spurs_ksel_run) at the head of the lifted
function 0xCC8 of libsre_body_21480 (image 102):

    { extern int spurs_ksel_run(spu_context*); const int _ks = spurs_ksel_run(ctx);
      if (_ks == 1) { SPU_RET(ctx); }                                              the lifted function's own bi $r0
      if (_ks == 2) { SPU_DIRECT(ctx, 0xA58, libsre_body_21480_spu_func_00000A58); } }   its other exit: the kernel's exit path

0 from the native = it declined and did nothing: the lifted statements run. The function's text is checked against the one the native was
written and verified against (kernel_text.EXPECTED_SHA256): any other lift stops the step (exit 1) and the file is left as it was.
The lifter has no native hooks for the firmware modules (lift_firmware_spu.py has no natives list), so, like the audio natives, this is a text patch."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kernel_text as kt

HOOKS = {
    "idle": ("    { extern int spurs_ksel_run(spu_context*); const int _ks = spurs_ksel_run(ctx); "
             "if (_ks == 1) { SPU_RET(ctx); } "
             "if (_ks == 2) { SPU_DIRECT(ctx, 0xA58, libsre_body_21480_spu_func_00000A58); } } " + kt.TARGETS["idle"]["mark"]),
    "sel290": ("    { extern int spurs_sel290_run(spu_context*); if (spurs_sel290_run(ctx)) { SPU_RET(ctx); } } " + kt.TARGETS["sel290"]["mark"]),
}


def main():
    path = sys.argv[1]
    remove = "--remove" in sys.argv[2:]
    target = "sel290" if "--sel290" in sys.argv[2:] else "idle"
    pre, clean, post, hooked, body = kt.read_function(path, target)
    kt.check_text(clean, target)
    want = list(clean[:2]) + ([] if remove else [HOOKS[target]]) + list(clean[2:])
    if body == want:
        print("spurs-kernel hook: %s already %s" % (path, "absent" if remove else "in place"))
        return
    if any(kt.TARGETS[target]["mark"] in l for l in body) and body != want and not remove:
        # a hook line of another shape: replace it by the current one
        pass
    text = "\n".join(pre + want + post)
    tmp = path + ".ksel.tmp"
    open(tmp, "wb").write(text.encode("latin-1"))
    os.replace(tmp, path)
    print("spurs-kernel hook: %s %s" % (path, "removed" if remove else "put in at the head of function " + ("0x290" if target == "sel290" else "0xCC8")))


if __name__ == "__main__":
    main()
