#!/bin/bash
# stage_edgezlib.sh -- what lift.sh does for a native, for the EXISTING lift (no re-lift): the translation unit that builds
# switch/natives/edgezlib_native.c like the lifted SPU TUs. The hook itself is already in
# work/port-switch-i/spu/spu_0000_at_007FA100/spu_recomp.c (work/port-switch is a link to port-switch-i).
# After this the port's CMake must be re-configured (its glob of spu/*/spu_recomp.c is evaluated at configure time):
# delete work/build-switch/CMakeCache.txt's cache of the glob or run cmake again, then switch/build.sh compile.
# NOT run by the worker that wrote it (the directory is outside its files).
set -eu
R="$(cd "$(dirname "$(readlink -f "$0")")/../../../../upstream-052" && pwd)"
W="$R/work/port-switch/spu/zz_native_edgezlib_native"
mkdir -p "$W"
printf '%s\n' '/* native SPU rewrite, built like the lifted SPU TUs */' "#include \"$R/switch/natives/edgezlib_native.c\"" > "$W/spu_recomp.c"
echo "staged $W/spu_recomp.c"
grep -c 'spu_native_entry(ctx, 0x3D80u)' "$R/work/port-switch/spu/spu_0000_at_007FA100/spu_recomp.c" | awk '{print "hooks of 0x3D80 in the lifted module:", $1}'
