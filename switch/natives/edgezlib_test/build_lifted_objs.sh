#!/bin/bash
# build_lifted_objs.sh : generate + compile the hooked and the reference lifted module for the host (one locked job).
set -eu
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
cd "$ROOT"
python3 tools/gen_lifted.py build/gen ${HOOKS:-0x3D80}
(tools/cc_lifted.sh build/gen/ref build/ref.o) &
(tools/cc_lifted.sh build/gen/hooked build/hooked.o) &
wait
ls -la build/*.o
