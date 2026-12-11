#!/bin/bash
# Host test of switch/natives/job217_native.c through the engine's real dispatch code (x86-64, AVX2 + FMA, the Switch build's flags).
#   run_test_j217.sh [cases] [seed] [mode: 0 replay (default), 1 the native's check run, 2 benchmark]
#   MUTATE=1 builds the native with a wrong LCG constant: the run must FAIL (negative control).
#   MUTATE_MATCHER=1 breaks the engine's image matcher (no image match at all): the run must FAIL (the run92 class of bug).
set -eu
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
R="$(cd "$HERE/../../../.." && pwd)"
OUT="${OUT:-${TMPDIR:-/tmp}/j217-test}"
CASES="${1:-20000}"; SEED="${2:-1}"; MODE="${3:-0}"
MOD=jobmod_a8878f357356_e58a0
LIFT="$R/work/port-switch/spu/$MOD/spu_recomp.c"
mkdir -p "$OUT"
python3 -I "$HERE/extract_real_dispatch.py" "$R/engine/runtime/spu/spu_channels.c" "$OUT/real_dispatch.inc"
if [ -n "${MUTATE_MATCHER:-}" ]; then python3 -I - "$OUT/spu_native_dispatch.inc" <<'PYEOF'
import sys
p = sys.argv[1]; s = open(p).read()
old = ("if (s_native[i].image_id == ctx->resident_ovl || s_native[i].image_id == ctx->image_id ||\n"
       "            spu_native_reloc_running(ctx, s_native[i].image_id, addr)) {")
if old not in s: sys.exit("MUTATE_MATCHER: the matcher text was not found")
open(p, "w").write(s.replace(old, "if (0) {"))
PYEOF
fi
# the function twice from the lifted file: with its hook (patch_hooks.py, the text a full lift emits) and as the reference
python3 -I - "$LIFT" "$MOD" "$OUT" <<'PYEOF'
import sys
lift, mod, out = sys.argv[1:4]
lines = open(lift, errors="replace").read().split("\n")
head = "void %s_spu_func_00009A78(spu_context* ctx) {" % mod
st = lines.index(head)
en = next(i for i in range(st, len(lines)) if lines[i] == "}")
body = lines[st:en + 1]
pre = ['#include "spu_recomp.h"', '#include "../../runtime/spu/spu_helpers.h"', "static unsigned char spu_spec_fail[149];"]
open(out + "/lifted_hooked.c", "w").write("\n".join(pre + body) + "\n")
open(out + "/lifted_ref.c", "w").write("\n".join(pre + [l.replace(mod + "_spu_func_00009A78", "ref_9A78") for l in body]) + "\n")
PYEOF
python3 -I "$HERE/../patch_hooks.py" "$OUT/lifted_hooked.c" $MOD 9A78
python3 -I - "$OUT/lifted_hooked.c" <<'PYEOF'
import sys
if "if (spu_native_entry(ctx, 0x9A78u)) { SPU_RET(ctx); }" not in open(sys.argv[1]).read(): sys.exit("the hook is not in the lifted function")
print("hook present in the lifted function")
PYEOF
cp "$R/switch/natives/job217_native.c" "$R/switch/natives/job217_k_46D0.inc" "$R/switch/natives/job217_k_6740.inc" "$OUT/"
if [ -n "${MUTATE:-}" ]; then
    sed -i 's/#define LCG_C 1013904223u/#define LCG_C 1013904224u/' "$OUT/job217_native.c"
    cmp -s "$R/switch/natives/job217_native.c" "$OUT/job217_native.c" && { echo "mutation did not change the source"; exit 1; }
fi
FLAGS="-O2 -mavx2 -mfma -msse4.1 -DSPU_LS_FASTPATH=1 -DSPU_FLOAT_RZ_ONLY=1 -fno-strict-aliasing -fwrapv -ffp-contract=off -w"
INC="-I$R/engine/runtime/spu -I$R/engine/include -I$R/engine/runtime/ppu -I$R/engine/runtime/memory -I$R/engine/runtime/syscalls -I$R/engine/runtime/platform -I$R/work/port-switch/spu/$MOD"
gcc $FLAGS $INC -c "$OUT/lifted_hooked.c" -o "$OUT/lifted_hooked.o"
gcc $FLAGS $INC -c "$OUT/lifted_ref.c" -o "$OUT/lifted_ref.o"
gcc $FLAGS -DREAL_DISPATCH=1 $INC -I"$OUT" -I"$HERE" -c "$HERE/test_j217.c" -o "$OUT/test_j217.o"
gcc $FLAGS -c "$HERE/stubs.c" -o "$OUT/stubs.o"
gcc "$OUT/test_j217.o" "$OUT/lifted_hooked.o" "$OUT/lifted_ref.o" "$OUT/stubs.o" -o "$OUT/test_j217" -lm -lpthread
"$OUT/test_j217" "$CASES" "$SEED" "$MODE"
