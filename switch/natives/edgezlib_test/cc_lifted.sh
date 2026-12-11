#!/bin/bash
# cc_lifted.sh <srcdir> <out.o> [extra flags] : compile one generated lifted module for the host (same flags as the j217 test)
set -eu
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
PROJ="$(cd "$ROOT/../../.." && pwd)"
R="$PROJ/upstream-052"
SRC="$1"; OUT="$2"; shift 2
FLAGS="-O2 -mavx2 -mfma -msse4.1 -DSPU_LS_FASTPATH=1 -DSPU_FLOAT_RZ_ONLY=1 -fno-strict-aliasing -fwrapv -ffp-contract=off -w"
INC="-I$R/engine/runtime/spu -I$R/engine/include -I$R/engine/runtime/ppu -I$R/engine/runtime/memory -I$R/engine/runtime/syscalls -I$R/engine/runtime/platform -I$SRC"
/usr/bin/time -f "compile %e s, %M KB" gcc $FLAGS $INC "$@" -c "$SRC/spu_recomp.c" -o "$OUT"
