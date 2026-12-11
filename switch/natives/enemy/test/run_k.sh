#!/bin/bash
# run_k.sh <mutants per state> <seed> [maxfiles] [kernels]: build the host test in three variants and run it over the captured entry states of each kernel:
#   plain (the shipped build flags), verify (-DK_VERIFY -DK_POISON: every constant / base+offset claim of the generator's analysis checked at run time,
#   every raw zero result made -0), rzcheck (the lifted float helpers cross-checked against their exact integer path, plus verify). Then the aimed-pointer
#   test (pointers set so that stores land in the constant pool), the native's own check run (PS3_NATIVE_J217_K=2) and the benchmark, on the plain build.
# CAPS=<dir> holds <addr>_<n>.cap (captured by batch_cap.sh). One heavy.sh (small) submission; raise HEAVY_TIMEOUT for large mutant counts.
set -u
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
D="$(cd "$HERE/.." && pwd)"
MUT="${1:-20}"; SEED="${2:-1}"; MAXF="${3:-0}"; KERNELS="${4:-46D0 6740}"
CAPS="${CAPS:-$D/cap}"
rc=0
for v in plain verify rzcheck; do
    case $v in
        plain)   EXTRA=""; RZ=0;;
        verify)  EXTRA="-DK_VERIFY -DK_POISON"; RZ=0;;
        rzcheck) EXTRA="-DK_VERIFY -DK_POISON"; RZ=1;;
    esac
    RZCHECK=$RZ "$HERE/build_k.sh" "$D/build/k_$v" $EXTRA > "$D/build/k_$v.build.log" 2>&1 || { echo "build $v FAILED"; python3 -c "print(open('$D/build/k_$v.build.log').read()[-3000:])"; rc=1; continue; }
    for k in $KERNELS; do
        echo "== $v, kernel 0x$k: test_k cap $CAPS $MUT $SEED $MAXF"
        KERNEL=$k "$D/build/k_$v/test_k" cap "$CAPS" "$MUT" "$SEED" "$MAXF" 2>&1 | python3 -c "import sys; [print(l.rstrip()[:300]) for l in list(sys.stdin)[:40]]"
        [ "${PIPESTATUS[0]}" = 0 ] || rc=1
    done
done
for k in $KERNELS; do
    echo "== aimed pointers (plain), kernel 0x$k"
    KERNEL=$k "$D/build/k_plain/test_k" aim "$CAPS" 0 1 40 2>&1 | python3 -c "import sys; [print(l.rstrip()[:300]) for l in list(sys.stdin)[:12]]"
    [ "${PIPESTATUS[0]}" = 0 ] || rc=1
    echo "== check run (PS3_NATIVE_J217_K=2), kernel 0x$k"
    KERNEL=$k "$D/build/k_plain/test_k" check "$CAPS" 0 1 0 2>&1 | python3 -c "import sys; [print(l.rstrip()[:300]) for l in list(sys.stdin)[:12]]"
    [ "${PIPESTATUS[0]}" = 0 ] || rc=1
    echo "== benchmark (plain build), kernel 0x$k"
    KERNEL=$k "$D/build/k_plain/test_k" bench "$CAPS" 5 0 2>&1 | python3 -c "import sys; [print(l.rstrip()[:300]) for l in list(sys.stdin)[:6]]"
done
exit $rc
