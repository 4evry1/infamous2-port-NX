#!/bin/bash
# asan_run.sh -- the harness built with -fsanitize=address,undefined (build_harness.sh asan): the native, the harness and the host side of the
# replay are instrumented; each generator is its own short job.
cd "$(dirname "$0")/.."
for g in "fuzz 6000 77" "real 3000 78" "mut 6000 79" "dynv 6000 80" "synth 20000 81"; do
    set -- $g
    ASAN_OPTIONS=detect_leaks=0 tools/heavy.sh --small build/asan/ez_harness $1 $2 $3 build/psarc_blocks.tsv > build/asan_$1.log 2>&1
    echo "$1 rc=$?"
done
