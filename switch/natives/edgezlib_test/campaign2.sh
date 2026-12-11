#!/bin/bash
# campaign.sh -- the replay campaign, in pieces of a few minutes each (every piece is its own short job: heavy.sh --small).
# Appends one block per piece to build/campaign.txt: the harness's own summary (cases, taken, declined, failures) and its exit status.
set -u
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
cd "$ROOT"
OUT=build/campaign2.txt
H=build/h/ez_harness
BLK=build/psarc_blocks.tsv
piece() {   # piece <mode env> <generator> <cases> <seed>
    local mode="$1" gen="$2" n="$3" seed="$4"
    local log="build/campaign_${gen}_${seed}_m${mode}.log"
    EZ_MODE="$mode" EZ_REQUIRE_TAKEN=1 tools/heavy.sh --small $H "$gen" "$n" "$seed" $BLK > "$log" 2>&1
    local rc=$?
    { echo "=== $gen cases=$n seed=$seed PS3_NATIVE_EDGEZLIB=$mode: exit $rc"; python3 tools/find.py "$log" '^[a-z]+: cases|missed|poisoned|timing|FAILURES|CONTRACT|WATCHDOG|^FAIL|check run' 0 0 12 | cut -c1-400; } >> $OUT
}
: > $OUT
piece 1 fuzz 100000 211
piece 1 fuzz 100000 212
piece 1 mut 150000 311
piece 1 mut 150000 312
piece 1 synth 400000 411
piece 1 synth 400000 412
echo "campaign done" >> $OUT
