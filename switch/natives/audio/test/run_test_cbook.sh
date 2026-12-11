#!/bin/bash
# Replay test of the native codebook builder loops (relocmod_008ff380: tree walk chunks 0xC24 / 0xBD0, marker loop chunks 0xDF8 / 0xDD4, aud_cbook_native.c) against the
# lifted chunks, through the engine's own dispatch code (x86-64 host, AVX2 + FMA).
#   run_test_cbook.sh [cases] [seed] [san|plain] [mode: 0 replay (default), 1 the native's check run, 2 benchmark]
#   MUTATE=1..10  builds the native with one deliberate error (a negative control: the run must FAIL):
#                 1 walk reads two bits, 2 walk's second new-node word one word too far, 3 walk's node compare unsigned, 4 walk's empty-slot test inverted,
#                 5 walk reads the next node from the wrong slot after an allocation, 6 walk shifts by the count mod 32 (bits past 31), 7 marker loop ends at 32,
#                 8 marker loop compares the marker, not the marker >> 1, 9 marker loop adds 1 instead of doubling, 10 walk does not return r85
#   MUTATE_MATCHER=1  takes the resident_code / code_base clause out of the engine's matcher (the run92 bug): must FAIL.
#   LIFT=<dir>  the lifted relocmod_008ff380 (default: the tree's port-switch-i/spu/relocmod_008ff380; the Switch lift's work/port-switch/spu/... in a full checkout)
set -eu
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
R="$(cd "$HERE/../../../.." && pwd)"
OUT="${OUT:-$R/work/aud-test-cbook}"
CASES="${1:-20000}"; SEED="${2:-1}"; SAN="${3:-san}"; MODE="${4:-0}"
if [ -z "${LIFT:-}" ]; then
    for d in "$R/work/port-switch/spu/relocmod_008ff380" "$R/port-switch-i/spu/relocmod_008ff380"; do [ -f "$d/spu_recomp.c" ] && { LIFT="$d"; break; }; done
fi
[ -f "${LIFT:-/nonexistent}/spu_recomp.c" ] || { echo "no lifted relocmod_008ff380 (set LIFT=)"; exit 1; }
mkdir -p "$OUT"
FLAGS="-mavx2 -mfma -msse4.1 -DSPU_LS_FASTPATH=1 -DSPU_FLOAT_RZ_ONLY=1 -fno-strict-aliasing -fwrapv -ffp-contract=off -w"
INC="-I$R/engine/runtime/spu -I$R/engine/include -I$R/engine/runtime/ppu -I$R/engine/runtime/memory -I$R/engine/runtime/syscalls -I$R/engine/runtime/platform -I$LIFT -I$HERE/.."
if [ "$SAN" = san ]; then OPT="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"; else OPT="-O2"; fi
RFLAGS="-I$OUT -I$HERE"
python3 -I "$HERE/extract_real_dispatch.py" "$R/engine/runtime/spu/spu_channels.c" "$OUT/real_dispatch.inc"
if [ -n "${MUTATE_MATCHER:-}" ]; then
    [ -f "$OUT/spu_native_dispatch.inc" ] || { [ -f "$R/engine/runtime/spu/spu_native_dispatch.inc" ] && cp "$R/engine/runtime/spu/spu_native_dispatch.inc" "$OUT/spu_native_dispatch.inc"; }
    python3 -I - "$OUT/real_dispatch.inc" "$OUT/spu_native_dispatch.inc" <<'PYEOF'
import os, re, sys
done = False
for p in sys.argv[1:]:
    if not os.path.exists(p): continue
    s = open(p).read()
    t = re.sub(r"\|\|\s*spu_native_reloc_running\([^)]*\)", "", s)
    if t != s: open(p, "w").write(t); done = True
if not done: sys.exit("MUTATE_MATCHER: the matcher text was not found")
PYEOF
fi
python3 -I "$HERE/../patch_lifted.py" cbook-twin "$LIFT/spu_recomp.c" "$OUT/lifted_cbook.c"
cp "$HERE/../aud_cbook_native.c" "$HERE/../aud_common.h" "$HERE/../aud_float.h" "$OUT/"
if [ -n "${MUTATE:-}" ]; then
    case "$MUTATE" in
    1) sed -i 's/(r86 >> sh) \& 1u/(r86 >> sh) \& 3u/' "$OUT/aud_cbook_native.c" ;;
    2) sed -i 's/cb_st(ls, a + 4u, r13);/cb_st(ls, a + 8u, r13);/' "$OUT/aud_cbook_native.c" ;;
    3) sed -i 's/if ((int32_t)r85 > (int32_t)r5) {/if (r85 > r5) {/' "$OUT/aud_cbook_native.c" ;;
    4) sed -i 's/if (w == 0) { w = r85; cb_st(ls, a, w); }/if (w != 0) { w = r85; cb_st(ls, a, w); }/' "$OUT/aud_cbook_native.c" ;;
    5) sed -i 's/r5 = cb_ld(ls, r80 + off);/r5 = cb_ld(ls, a);/' "$OUT/aud_cbook_native.c" ;;
    6) sed -i 's/const uint32_t bit = sh < 32u ? (r86 >> sh) \& 1u : 0u;/const uint32_t bit = (r86 >> (sh \& 31u)) \& 1u;/' "$OUT/aud_cbook_native.c" ;;
    7) sed -i 's/if (r5 == 33u) break;/if (r5 == 32u) break;/' "$OUT/aud_cbook_native.c" ;;
    8) sed -i 's/if ((r3 >> 1) != r8) break;/if (r3 != r8) break;/' "$OUT/aud_cbook_native.c" ;;
    9) sed -i 's/r7 += r7;/r7 += 1u;/' "$OUT/aud_cbook_native.c" ;;
    10) sed -i 's/\*p5 = r5; \*p10 = r10; \*p85 = r85;/*p5 = r5; *p10 = r10;/' "$OUT/aud_cbook_native.c" ;;
    *) echo "unknown mutation $MUTATE"; exit 1 ;;
    esac
    cmp -s "$HERE/../aud_cbook_native.c" "$OUT/aud_cbook_native.c" && { echo "mutation $MUTATE did not change the source"; exit 1; }
fi
cp "$HERE/test_aud_cbook.c" "$OUT/test_aud_cbook.c"
${CC:-gcc} $OPT $FLAGS $INC -c "$OUT/lifted_cbook.c" -o "$OUT/lifted_cbook.o"
${CC:-gcc} $OPT $FLAGS $RFLAGS -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -I"$OUT" $INC -c "$OUT/test_aud_cbook.c" -o "$OUT/test_aud_cbook.o"
${CC:-gcc} $OPT -c "$HERE/stubs.c" -o "$OUT/stubs.o"
${CC:-gcc} $OPT "$OUT/test_aud_cbook.o" "$OUT/lifted_cbook.o" "$OUT/stubs.o" -o "$OUT/test_aud_cbook" -lm
ASAN_OPTIONS=detect_leaks=0 "$OUT/test_aud_cbook" "$CASES" "$SEED" "$MODE"
