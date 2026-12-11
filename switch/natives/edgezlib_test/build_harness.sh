#!/bin/bash
# build_harness.sh [MUT]  -- build test/ez_harness against build/ref.o + build/hooked.o (tools/build_lifted_objs.sh / cc_lifted.sh).
#   OUT dir: build/h (the shipped native) or build/mut/<MUT> (the native with a seeded bug: tools/mutate.py)
# Short job (a few TUs, seconds): run it as   tools/heavy.sh --small tools/build_harness.sh [MUT]
set -eu
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
PROJ="$(cd "$ROOT/../../.." && pwd)"
R="$PROJ/upstream-052"
MUT="${1:-}"
cd "$ROOT"
if [ "$MUT" = asan ]; then OUT="build/asan"; MUT=""; ASAN="-fsanitize=address,undefined -fno-omit-frame-pointer -g"; elif [ -n "$MUT" ]; then OUT="build/mut/$MUT"; else OUT="build/h"; fi
ASAN="${ASAN:-}"
mkdir -p "$OUT"
NAT="$R/switch/natives"
NATDIR="$NAT"
if [ -n "$MUT" ]; then
    python3 -I tools/mutate.py "$NAT/edgezlib_native.c" "$OUT/edgezlib_native.c" "$MUT"
    NATDIR="$ROOT/$OUT"
fi
python3 -I "$R/switch/natives/enemy/test/extract_real_dispatch.py" "$R/engine/runtime/spu/spu_channels.c" "$OUT/real_dispatch.inc"
FLAGS="-O2 -mavx2 -mfma -msse4.1 -DSPU_LS_FASTPATH=1 -DSPU_FLOAT_RZ_ONLY=1 -fno-strict-aliasing -fwrapv -ffp-contract=off -w"
INC="-I$R/engine/runtime/spu -I$R/engine/include -I$R/engine/runtime/ppu -I$R/engine/runtime/memory -I$R/engine/runtime/syscalls -I$R/engine/runtime/platform"
gcc $FLAGS $ASAN -DELF_PATH="\"$ROOT/orig/spu_0000_at_007FA100.elf\"" -DREAL_DISPATCH=1 $INC -I"$OUT" -I"$R/switch/natives/enemy/test" -I"$NATDIR" \
    -c test/ez_harness.c -o "$OUT/ez_harness.o"
gcc $FLAGS -c test/stubs_ez.c -o "$OUT/stubs_ez.o"
gcc $ASAN "$OUT/ez_harness.o" build/hooked.o build/ref.o "$OUT/stubs_ez.o" -o "$OUT/ez_harness" -lz -lm -lpthread
if [ -z "$MUT" ]; then   # the native on its own, with warnings
    gcc -O2 -Wall -Wextra -DSPU_LS_FASTPATH=1 -DSPU_FLOAT_RZ_ONLY=1 -mavx2 -mfma -msse4.1 $INC -fsyntax-only -x c "$NAT/edgezlib_native.c" 2>&1 \
        | awk '/edgezlib_native.c/ && /warning|error/' > "$OUT/native_warnings.txt" || true
    echo "native warnings: $(wc -l < "$OUT/native_warnings.txt")"
fi
ls -la "$OUT/ez_harness"
