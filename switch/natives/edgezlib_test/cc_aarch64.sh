#!/bin/bash
# cc_aarch64.sh -- compile the edgezlib native, and the lifted module with its hook, for the Switch (AArch64) in the project's toolchain
# image, with the flags the port's CMake build uses for its SPU TUs (taken from work/build-switch/compile_commands.json), -Wall -Wextra.
# Then: the undefined symbols of the native's object, and whether the portlibs libz.a defines each of them.
# Run as: tools/heavy.sh tools/cc_aarch64.sh        (docker has its own -m cap)
set -eu
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
PROJ="$(cd "$ROOT/../../.." && pwd)"
R="$PROJ/upstream-052"
IMG="${SWITCH_DEV_IMAGE:-local/autorun-switch-dev-safe:2026.10.01}"
OUT="$ROOT/build/aarch64"
mkdir -p "$OUT/zz_native_edgezlib_native"
printf '%s\n' '/* native SPU rewrite, built like the lifted SPU TUs */' "#include \"$R/switch/natives/edgezlib_native.c\"" > "$OUT/zz_native_edgezlib_native/spu_recomp.c"
cat > "$OUT/inside.sh" <<EOF
set -eu
R="$R"; OUT="$OUT"
CC="\$R/tools-cache/llvm/bin/clang"
FLAGS="--target=aarch64-none-elf --sysroot=/opt/devkitpro/devkitA64/aarch64-none-elf -DPS3RECOMP_RSX_VULKAN -DSPU_USE_DISPATCH_MT \
 -I\$R/engine/runtime/spu -I\$R/work/port-switch/recompiled -I\$R/engine/include -I\$R/engine/runtime/ppu -I\$R/engine/runtime/memory \
 -I\$R/engine/runtime/syscalls -I\$R/engine/runtime/prx -I\$R/engine/runtime/platform -I\$R/engine/libs/video -I\$R/work/port-switch \
 --no-default-config -march=armv8-a+crc+crypto -mtune=cortex-a57 -fno-math-errno -fPIE -fdirect-access-external-data -D__SWITCH__ \
 -isystem \$R/switch/cmake/../horizon/include -include \$R/switch/cmake/../horizon/horizon_pre.h -isystem /opt/devkitpro/libnx/include \
 -isystem /opt/devkitpro/portlibs/switch/include -O2 -DNDEBUG -std=gnu17 -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing -fwrapv \
 -ffp-contract=off -DSPU_LS_FASTPATH=1 -DSPU_FLOAT_RZ_ONLY=1"
echo "== native TU"
\$CC \$FLAGS -c "\$OUT/zz_native_edgezlib_native/spu_recomp.c" -o "\$OUT/native.o" 2>&1 | tee "\$OUT/native.warnings.txt"
echo "== native TU: \$(wc -l < "\$OUT/native.warnings.txt") warning/error lines"
echo "== lifted module with the hook"
\$CC \$FLAGS -c "\$R/work/port-switch/spu/spu_0000_at_007FA100/spu_recomp.c" -o "\$OUT/module.o" 2>&1 | awk 'NR<20' | tee "\$OUT/module.warnings.txt"
NM=/opt/devkitpro/devkitA64/bin/aarch64-none-elf-nm
echo "== undefined symbols of the native object"
\$NM -u "\$OUT/native.o" | awk '{print \$2}' | sort > "\$OUT/native.undef.txt"
cat "\$OUT/native.undef.txt"
echo "== defined by portlibs libz.a:"
\$NM -g --defined-only /opt/devkitpro/portlibs/switch/lib/libz.a 2>/dev/null | awk '\$2 ~ /^[TDBR]\$/ {print \$3}' | sort -u > "\$OUT/libz.defs.txt"
for s in \$(cat "\$OUT/native.undef.txt"); do if grep -qx "\$s" "\$OUT/libz.defs.txt"; then echo "  \$s: libz.a"; fi; done
echo "== module object: the hook's call"
\$NM -u "\$OUT/module.o" | awk '/spu_native_entry/'
ls -la "\$OUT/native.o" "\$OUT/module.o"
EOF
TC="$(readlink -f "$R/tools-cache")"; DP="$(readlink -f "$R/deps")"
docker run --rm -m 4g --memory-swap 4g --user "$(id -u):$(id -g)" -e HOME=/tmp -v "$R:$R" -v "$ROOT:$ROOT" -v "$TC:$TC:ro" -v "$DP:$DP:ro" -w "$ROOT" "$IMG" sh "$OUT/inside.sh"
