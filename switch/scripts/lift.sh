#!/bin/bash
# Host step (Linux x86-64): translate the game for the Switch into work/port-switch, with the PPU x86-SIMD paths off
# (they emit x86 intrinsics) and the Switch natives list (switch/natives-switch.txt). Needs what
# tools/setup.sh --prepare-only makes: game/, eboot/, tools-cache/llvm, work/venv, deps/.
#   switch/scripts/lift.sh            the lift and the post steps
#   switch/scripts/lift.sh post-only  the post steps only, on an existing lift
# JOBS (default: half the CPU threads, at most 8) sets the lifter's and the compiler's job counts.
set -eu
R="$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)"
P="$R/work/port-switch"
fail() { echo "== FAILED: $*"; exit 1; }
[ -x "$R/work/venv/bin/python" ] || fail "no work/venv: run tools/setup.sh --prepare-only first"
[ -x "$R/tools-cache/llvm/bin/clang" ] || fail "no tools-cache/llvm: run tools/setup.sh --prepare-only first"
[ -d "$R/game" ] && [ -d "$R/eboot" ] || fail "no game/ or eboot/: run tools/setup.sh --prepare-only first"
jobs="${JOBS:-$(( $(nproc) / 2 ))}"; [ "$jobs" -gt 8 ] && jobs=8; [ "$jobs" -lt 1 ] && jobs=1
export PORT_LLVM="$R/tools-cache/llvm" PORT_SDL2_DIR="$R/deps/sdl2-cmake" PORT_JOBS="$jobs" PORT_LIFT_JOBS="$jobs"
export PORT_DIR="$P" PORT_SPU_NATIVES_FILE="$R/switch/natives-switch.txt"
export PPU_VMX_SSE=0 PPU_VMX_FAST=0 PPU_VMX_CLEAN=0 PPU_VMX_INT=0 PPU_FP_SINGLE=0 PPU_FP_CVT=0
# ppu-gate (2026-11-19, run91: the main thread's lifted code is 89% of its busy samples, and a third of a small hot
# function's instructions were the entry copy of the memory gates, six GOT-indirect globals and their arithmetic):
# PPU_MM_GATE=1 reads one runtime-published 16-byte gate instead and tests the load range with one compare
# (runtime/ppu/ppu_mm_gate.h, ppu_run -> ppu_mm_gate_refresh); PPU_VM_RUNS_LOADS=1 tests the range once for a run
# of loads off one register (not the TOC's). Either =0 in the environment = the old lift.
export PPU_MM_GATE="${PPU_MM_GATE:-1}" PPU_VM_RUNS_LOADS="${PPU_VM_RUNS_LOADS:-1}"
# ppu-scan (2026-11-20): hook slots for the main thread's job-status scan (func_0038ABF8, 00032F24, 00323D8C, 0029A8EC;
# switch/hooks-switch.txt) next to the cheats' own. The natives are runtime/ppu/ppu_scan_native.h, run-time switch
# PS3_MAIN_SCAN_NATIVE. PPU_HOOK_FILE_EXTRA= (set and empty) = a lift without them. The list is NOT part of the lift's
# fingerprint (tools/rebuild.py): after editing it lift with --only ppu.
export PPU_HOOK_FILE_EXTRA="${PPU_HOOK_FILE_EXTRA-$R/switch/hooks-switch.txt}"
cd "$R"
if [ "${1:-}" != "post-only" ]; then
    mkdir -p "$R/work/logs"
    echo "== lift for the Switch -> work/port-switch (log: work/logs/lift-switch.log; 15-60 min)"
    "$R/work/venv/bin/python" -I tools/rebuild.py --only inputs,port,firmware,ppu,spu,jobs > "$R/work/logs/lift-switch.log" 2>&1 \
        || fail "the lift (see work/logs/lift-switch.log)"
fi
# The native SPU rewrites as TUs of their own, built like the lifted SPU TUs (the port's CMake globs spu/*/spu_recomp.c).
# job210, job208, job209, job211, job218, job201 and job212 are Switch-only (switch/natives): the PC build compiles every natives/spu/*.c on its own.
# aud_*_native.c (switch/natives/audio) are the audio SPURS group's natives: the reverb loop (relocmod_0090ce80), the biquad bank (00907980), the
# four-state filter (008f4300), the channel gain curve (00905b00), the reverb's all-pass loops (0090ce80), a table-gain loop (008f7300) and the decoder's whole IMDCT / FFT function 0x3650 (008f7300, aud_dec_native.c);
# aud_cbook_native.c: the codebook builder's tree walk and marker loop (relocmod_008ff380, image 315; off by default: PS3_NATIVE_AUD_CBOOK=1 turns it on, =2 is a check run).
# lift_post.py puts their hooks into the lifted modules (switch/natives/audio/patch_lifted.py).
# bink_spu_native.c (switch/natives/) is the Bink video frame decode of the RADG5 SPU thread (spu_0001_at_008BCE00, function 0xB490); it links
# libbink_native.a + libavcodec.a + libavutil.a (work/bink-sdk-switch; codex-work/2026-11-26/bink/RESULT.md); PS3_NATIVE_BINK=0 in env.txt turns it off, =2 is a check run.
# spurs_kernel_native.c (switch/natives/spurs_kernel/) is the SPURS kernel's idle select loop, libsre_body_21480 function 0xCC8 (lle_spu, not spu/): lift_post.py puts its
# call at the head of that function (switch/natives/spurs_kernel/patch_hooks.py); PS3_NATIVE_SPURS_KSEL=0 in env.txt turns it off, =2 is a check run.
# spurs_select290_native.c is the kernel image's workload select function, libsre_spu_20380 function 0x290, the same way (off by default: PS3_NATIVE_SPURS_SEL290=1 turns it on).
for f in natives/spu/job204_native.c natives/spu/edge223_native.c natives/spu/job216_bsp_native.c \
         switch/natives/job210_native.c switch/natives/job208_native.c switch/natives/job209_native.c \
         switch/natives/job211_native.c switch/natives/job218_native.c switch/natives/job201_native.c \
         switch/natives/job218_clip_native.c \
         switch/natives/job212_native.c switch/natives/job217_native.c switch/natives/job213_220_native.c switch/natives/audio/aud_fdn_native.c switch/natives/audio/aud_biquad_native.c \
         switch/natives/audio/aud_flt4_native.c switch/natives/audio/aud_gain_native.c switch/natives/audio/aud_allpass_native.c switch/natives/audio/aud_tabmul_native.c switch/natives/audio/aud_dec_native.c switch/natives/audio/aud_bits_native.c switch/natives/audio/aud_out_native.c switch/natives/audio/aud_cbook_native.c \
         switch/natives/spurs_kernel_native.c switch/natives/spurs_select290_native.c switch/natives/bink_spu_native.c; do
    W="$P/spu/zz_native_$(basename "$f" .c)"
    mkdir -p "$W"
    printf '%s\n' '/* native SPU rewrite, built like the lifted SPU TUs */' "#include \"$R/$f\"" > "$W/spu_recomp.c"
done
"$R/work/venv/bin/python" -I "$R/switch/scripts/lift_post.py" "$P/spu" || fail "the post check"
"$R/work/venv/bin/python" -I "$R/switch/scripts/route_put_sites.py" "$P/recompiled"
echo "== lift ready: next switch/build.sh compile"
