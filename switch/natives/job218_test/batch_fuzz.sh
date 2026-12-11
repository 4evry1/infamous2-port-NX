#!/bin/bash
# batch_fuzz.sh <variant> <rounds> <seed...>   (run under heavy.sh --small; each run ~ rounds * 0.08 s)
cd "$(dirname "$0")"
v=$1; r=$2; shift 2
rc=0
for s in "$@"; do
  python3 -I run.py fuzz "$v" "$r" --seed "$s" --env PS3_NATIVE_J218_FN=7ff --tag "${v}_fz${r}_s${s}" || rc=1
done
exit $rc
