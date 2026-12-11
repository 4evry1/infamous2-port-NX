#!/usr/bin/env python3
"""gen_lifted.py OUTDIR [HOOKS...] -- build the host-test sources of the lifted module (image 1, spu_0000_at_007FA100).

  OUTDIR/hooked/spu_recomp.c,.h  : the ORIGINAL lifted file (orig/, a copy of work/port-switch-i/... from before any change) with
                                    `if (spu_native_entry(ctx, 0xADDRu)) { SPU_RET(ctx); }` put in at each HOOK function (hex), by
                                    the very same patch script the lift uses (switch/natives/enemy/patch_hooks.py)
  OUTDIR/ref/spu_recomp.c,.h     : the original with the prefix renamed to ref_ and NO hook (the reference)
"""
import os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
PROJ = os.path.abspath(os.path.join(ROOT, "..", "..", ".."))
MOD = "spu_0000_at_007FA100"
out = sys.argv[1]
hooks = [h.replace("0x", "") for h in sys.argv[2:]]
src_c = open(os.path.join(ROOT, "orig", "spu_recomp.c"), errors="replace").read()
src_h = open(os.path.join(ROOT, "orig", "spu_recomp.h"), errors="replace").read()
os.makedirs(out + "/hooked", exist_ok=True)
os.makedirs(out + "/ref", exist_ok=True)
open(out + "/hooked/spu_recomp.c", "w").write(src_c)
open(out + "/hooked/spu_recomp.h", "w").write(src_h)
# the reference: same code, different symbol prefix (the header's `#pragma once` and includes are per directory)
open(out + "/ref/spu_recomp.c", "w").write(src_c.replace(MOD + "_", "ref_"))
open(out + "/ref/spu_recomp.h", "w").write(src_h.replace(MOD + "_", "ref_"))
if hooks:
    r = subprocess.run([sys.executable, "-I", os.path.join(PROJ, "upstream-052/switch/natives/enemy/patch_hooks.py"),
                        out + "/hooked/spu_recomp.c", MOD] + hooks)
    if r.returncode:
        sys.exit(1)
print("generated", out)
