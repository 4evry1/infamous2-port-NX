#!/bin/bash
# campaign_seq.sh -- every compressed PSARC block of the game's archives (64224), in file order, 8 variants each (EZ_SEQ), in pieces of
# about three minutes. Appends to build/campaign_seq.txt.
set -u
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
cd "$ROOT"
OUT=build/campaign_seq.txt
: > $OUT
total=$(wc -l < build/psarc_blocks.tsv)
step=11000
for first in $(seq 0 $step $((total - 1))); do
    log="build/campaign_seq_$first.log"
    EZ_SEQ=$first EZ_MODE=1 EZ_REQUIRE_TAKEN=1 tools/heavy.sh --small build/h/ez_harness real $((step * 8)) 1 build/psarc_blocks.tsv > "$log" 2>&1
    rc=$?
    { echo "=== blocks $first .. $((first + step - 1)) (of $total), 8 variants each: exit $rc"; python3 tools/find.py "$log" '^[a-z]+: cases|missed|FAILURES|CONTRACT|WATCHDOG|^FAIL' 0 0 12 | cut -c1-400; } >> $OUT
done
echo "campaign_seq done" >> $OUT
