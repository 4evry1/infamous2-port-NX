#!/bin/bash
# The audio natives' whole test matrix, one test at a time (they are heavy: run it under `systemd-run --user --scope -p MemoryMax=6G`).
#   OUT=<scratch dir> bash switch/natives/audio/test/run_all.sh [quick|full]
# Every replay test goes through the engine's own dispatch code (real_dispatch.h), compares the native with the lifted code on the whole local
# store and the registers it promises, and ends with negative controls (broken image match). Prints one line per step; exit 1 on the first failure
# (a negative control that PASSES is a failure too).
set -u
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
R="$(cd "$HERE/../../../.." && pwd)"
OUT="${OUT:-$R/work/aud-test-all}"
LEVEL="${1:-quick}"
if [ "$LEVEL" = full ]; then N=100000; NS=15000; NB=60000; else N=6000; NS=2500; NB=2500; fi
mkdir -p "$OUT"
fail=0
step() {     # step <name> <expect: 0 pass | 1 must fail> <command...>
    local name="$1" expect="$2"; shift 2
    "$@" > "$OUT/$name.log" 2>&1; local rc=$?
    local res; res=$(python3 -I -c "
import sys
l = open('$OUT/$name.log', errors='replace').read().split('\n')
r = [x for x in l if x.startswith('RESULT') or x.startswith('cases') or x.startswith('FAIL') or 'differ' in x and 'check:' in x]
print(' | '.join(r[-3:])[:230])")
    if { [ "$expect" = 0 ] && [ $rc -eq 0 ]; } || { [ "$expect" = 1 ] && [ $rc -ne 0 ]; }; then echo "ok   $name: $res"; else echo "FAIL $name (exit $rc, wanted $([ "$expect" = 0 ] && echo pass || echo fail)): $res"; fail=1; fi
}
python3 -I "$HERE/check_twin.py" "$R/work/port-switch/spu/relocmod_0090ce80/spu_recomp.c" > "$OUT/check_twin.log" 2>&1 && echo "ok   check_twin: $(cat "$OUT/check_twin.log")" || { echo "FAIL check_twin"; fail=1; }
step ops 0 env OMP_NUM_THREADS=4 bash -c "cd '$OUT' && gcc -O2 -fopenmp -mavx2 -mfma -msse4.1 -DSPU_LS_FASTPATH=1 -DSPU_FLOAT_RZ_ONLY=1 -fno-strict-aliasing -fwrapv -ffp-contract=off -w -I'$HERE/..' -I'$R/engine/runtime/spu' -I'$R/engine/include' -I'$R/engine/runtime/ppu' -I'$R/engine/runtime/memory' -I'$R/engine/runtime/syscalls' -I'$R/engine/runtime/platform' '$HERE/test_aud_ops.c' -o test_aud_ops -lm && ./test_aud_ops $([ "$LEVEL" = full ] && echo 20000000 || echo 2000000)"
for san in plain san; do
    n=$N; [ $san = san ] && n=$NS
    step fdn_$san        0 env OUT="$OUT/fdn_$san"      bash "$HERE/run_test.sh"        $n 11 $san
    step fdn_neon_$san   0 env OUT="$OUT/fdnn_$san" NEON=1 bash "$HERE/run_test.sh"     $n 12 $san
    step bq_$san         0 env OUT="$OUT/bq_$san"       bash "$HERE/run_test_bq.sh"     $n 13 $san
    step flt4_$san       0 env OUT="$OUT/flt4_$san"     bash "$HERE/run_test_flt4.sh"   $n 14 $san
    step gain_$san       0 env OUT="$OUT/gain_$san"     bash "$HERE/run_test_gain.sh"   $n 15 $san
    step allpass_$san    0 env OUT="$OUT/ap_$san"       bash "$HERE/run_test_allpass.sh" $n 16 $san
    step tabmul_$san     0 env OUT="$OUT/tm_$san"       bash "$HERE/run_test_tabmul.sh"  $n 17 $san
    step dec_$san        0 env OUT="$OUT/dec_$san"      bash "$HERE/run_test_dec.sh"     $n 18 $san
    step cbook_$san      0 env OUT="$OUT/cb_$san"       bash "$HERE/run_test_cbook.sh"   $n 19 $san
done
step fdn_check       0 env OUT="$OUT/fdn_chk"  bash "$HERE/run_test.sh"         $NS 21 plain check
step bq_check        0 env OUT="$OUT/bq_chk"   bash "$HERE/run_test_bq.sh"      $NS 22 plain 1
step flt4_check      0 env OUT="$OUT/flt4_chk" bash "$HERE/run_test_flt4.sh"    $NS 23 plain 1
step gain_check      0 env OUT="$OUT/gain_chk" bash "$HERE/run_test_gain.sh"    $NS 24 plain 1
step allpass_check   0 env OUT="$OUT/ap_chk"   bash "$HERE/run_test_allpass.sh" $NS 25 plain 1
step tabmul_check    0 env OUT="$OUT/tm_chk"   bash "$HERE/run_test_tabmul.sh"  $NS 26 plain 1
step dec_check       0 env OUT="$OUT/dec_chk"  bash "$HERE/run_test_dec.sh"     $NS 27 plain 1
step cbook_check     0 env OUT="$OUT/cb_chk"   bash "$HERE/run_test_cbook.sh"   $NS 28 plain 1
step cbook_lanes     0 bash "$HERE/run_proof_cbook.sh"
# negative controls: each must FAIL
step fdn_matcher     1 env MUTATE_MATCHER=1 OUT="$OUT/fdn_mm"  bash "$HERE/run_test.sh"         500 5 plain
step bq_matcher      1 env MUTATE_MATCHER=1 OUT="$OUT/bq_mm"   bash "$HERE/run_test_bq.sh"      500 5 plain
step flt4_matcher    1 env MUTATE_MATCHER=1 OUT="$OUT/flt4_mm" bash "$HERE/run_test_flt4.sh"    500 5 plain
step gain_matcher    1 env MUTATE_MATCHER=1 OUT="$OUT/gain_mm" bash "$HERE/run_test_gain.sh"    500 5 plain
step allpass_matcher 1 env MUTATE_MATCHER=1 OUT="$OUT/ap_mm"   bash "$HERE/run_test_allpass.sh" 500 5 plain
step tabmul_matcher  1 env MUTATE_MATCHER=1 OUT="$OUT/tm_mm"   bash "$HERE/run_test_tabmul.sh"  500 5 plain
step dec_matcher     1 env MUTATE_MATCHER=1 OUT="$OUT/dec_mm"  bash "$HERE/run_test_dec.sh"     300 5 plain
step cbook_matcher   1 env MUTATE_MATCHER=1 OUT="$OUT/cb_mm"   bash "$HERE/run_test_cbook.sh"   500 5 plain
for m in 1 2 3 4; do step fdn_mut$m 1 env MUTATE=$m OUT="$OUT/fdn_m$m" bash "$HERE/run_test.sh" 2500 5 plain; done
step fdn_neon_mut3   1 env MUTATE=3 NEON=1 OUT="$OUT/fdnn_m3" bash "$HERE/run_test.sh" 2000 5 plain
for m in 1 2 3; do step bq_mut$m 1 env MUTATE=$m OUT="$OUT/bq_m$m" bash "$HERE/run_test_bq.sh" 2500 5 plain; done
for m in 1 2 3 4; do step flt4_mut$m 1 env MUTATE=$m OUT="$OUT/flt4_m$m" bash "$HERE/run_test_flt4.sh" 2500 5 plain; done
for m in 1 2 3; do step gain_mut$m 1 env MUTATE=$m OUT="$OUT/gain_m$m" bash "$HERE/run_test_gain.sh" 2500 5 plain; done
for m in 1 2 3 4; do step allpass_mut$m 1 env MUTATE=$m OUT="$OUT/ap_m$m" bash "$HERE/run_test_allpass.sh" 2500 5 plain; done
for m in 1 2 3 4; do step tabmul_mut$m 1 env MUTATE=$m OUT="$OUT/tm_m$m" bash "$HERE/run_test_tabmul.sh" 2500 5 plain; done
for m in 1 2 3 4 5 6; do step dec_mut$m 1 env MUTATE=$m OUT="$OUT/dec_m$m" bash "$HERE/run_test_dec.sh" 1500 5 plain; done
for m in 1 2 3 4 5 6 7 8 9 10; do step cbook_mut$m 1 env MUTATE=$m OUT="$OUT/cb_m$m" bash "$HERE/run_test_cbook.sh" 2500 5 plain; done
[ $fail -eq 0 ] && echo "ALL PASS" || echo "SOMETHING FAILED"
exit $fail
