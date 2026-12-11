#!/bin/bash
# The lane proof behind aud_cbook_native.c (chunklanes.py, see its header): for both loops
#   A  word 0 of every register the loop writes depends on word 0 of what it reads (and the local store): the loop can run on the words;
#   B  from the exit chunk on, every path to the end of the module reads no lane of the registers the loop assigns that the native does not write
#      exactly (walk: r5, r10, r85 word 0 only; marker loop: r5, r6 word 0 only; the other assigned registers are dead).
# Then the controls: with a register the loop's exit really needs marked stale, B must report violations (a proof that cannot fail proves nothing).
#   run_proof_cbook.sh            prints one line per check and RESULT: PASS / FAIL
set -u
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
R="$(cd "$HERE/../../../.." && pwd)"
for d in "$R/work/port-switch/spu/relocmod_008ff380" "$R/port-switch-i/spu/relocmod_008ff380"; do [ -f "${LIFT:-$d}/spu_recomp.c" ] && { LIFT="${LIFT:-$d}"; break; }; done
F="$LIFT/spu_recomp.c"
[ -f "$F" ] || { echo "no lifted relocmod_008ff380 (set LIFT=)"; echo "RESULT: FAIL"; exit 1; }
T="$HERE/chunklanes.py"
IND="E58=ED4,EE0,F64,1050"          # the jump table at 0xE5C of the module (4 entries, +0xE5C): targets 0xED4 0xEE0 0xF64 0x1050
fail=0
check() {      # check <name> <expect: pass|fail> <command...>
    local name="$1" expect="$2"; shift 2
    out=$("$@" 2>&1); rc=$?
    last=$(printf '%s\n' "$out" | tail -1 | cut -c1-150)
    if { [ "$expect" = pass ] && [ $rc -eq 0 ]; } || { [ "$expect" = fail ] && [ $rc -ne 0 ]; }; then echo "ok   $name: $last"; else echo "FAIL $name (exit $rc, wanted $expect): $last"; fail=1; fi
}
a_check() {    # A passes when the exit lists no tainted word 0
    local out; out=$(python3 -I "$T" "$F" A "$@" 2>&1); echo "$out" | head -3 | cut -c1-200
    printf '%s\n' "$out" | grep -q 'word 0 tainted in none' && ! printf '%s\n' "$out" | grep -q 'unknown ops/statements: {'
}
a_check C24 C24,BD0 > /dev/null && echo "ok   A walk (chunks 0xC24, 0xBD0): word 0 closed" || { echo "FAIL A walk"; fail=1; }
a_check DF8 DF8,DD4 > /dev/null && echo "ok   A marker loop (chunks 0xDF8, 0xDD4): word 0 closed" || { echo "FAIL A marker loop"; fail=1; }
# B: what the native writes (r5 r10 r85 word 0 exact, lanes 1..3 free) and the assigned registers it leaves stale
check "B walk"    pass python3 -I "$T" "$F" B C88 "r5:E,r10:E,r85:E,r7:F,r9:F,r30-r59:F" --indirect "$IND"
check "B marker"  pass python3 -I "$T" "$F" B AF4 "r5:E,r6:E,r3:F,r7:F,r8:F,r12-r19:F,r86:F" --indirect "$IND"
# controls: registers the exits really read, marked stale, must be caught
check "B walk, r5 stale (control)"   fail python3 -I "$T" "$F" B C88 "r5:F,r10:E,r85:E,r7:F,r9:F,r30-r59:F" --indirect "$IND"
check "B walk, r10 stale (control)"  fail python3 -I "$T" "$F" B C88 "r5:E,r10:F,r85:E,r7:F,r9:F,r30-r59:F" --indirect "$IND"
check "B walk, r85 stale (control)"  fail python3 -I "$T" "$F" B C88 "r5:E,r10:E,r85:F,r7:F,r9:F,r30-r59:F" --indirect "$IND"
check "B walk, r87 stale (control)"  fail python3 -I "$T" "$F" B C88 "r5:E,r10:E,r85:E,r7:F,r9:F,r30-r59:F,r87:F" --indirect "$IND"
check "B marker, r81 stale (control)" fail python3 -I "$T" "$F" B AF4 "r5:E,r6:E,r3:F,r7:F,r8:F,r12-r19:F,r86:F,r81:F" --indirect "$IND"
check "B marker, r80 stale (control)" fail python3 -I "$T" "$F" B AF4 "r5:E,r6:E,r3:F,r7:F,r8:F,r12-r19:F,r86:F,r80:F" --indirect "$IND"
check "B walk, no jump table (control)" fail python3 -I "$T" "$F" B C88 "r5:E,r10:E,r85:E,r7:F,r9:F,r30-r59:F"
[ $fail -eq 0 ] && echo "RESULT: PASS" || echo "RESULT: FAIL"
exit $fail
