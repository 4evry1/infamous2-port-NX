#!/bin/bash
# run_mutants.sh [mutant ...] -- the mutation check: for each seeded bug in tools/mutate.py build the harness against the mutated native and
# run the generators; the mutant is KILLED when any run exits nonzero (the harness printed FAIL), SURVIVED otherwise (that would be a hole in
# the harness). Each mutant is one short job (--small slot). Output: build/mutants.txt
set -u
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
cd "$ROOT"
names="$*"
[ -n "$names" ] || names="$(python3 tools/mutate.py x y list | awk '{print $1}')"
: > build/mutants.txt
for m in $names; do
    cat > build/mutant_job.sh <<EOF
#!/bin/bash
set -u
cd "$ROOT"
tools/build_harness.sh $m > build/mut_$m.build.log 2>&1 || { echo "BUILD-FAILED"; exit 9; }
killed=""
for g in "real 600" "fuzz 1200" "mut 1500" "synth 1000"; do
    set -- \$g
    build/mut/$m/ez_harness \$1 \$2 11 build/psarc_blocks.tsv > build/mut_$m.\$1.log 2>&1
    rc=\$?
    if [ \$rc -ne 0 ]; then killed="\$killed \$1(rc=\$rc)"; fi
done
echo "\$killed"
EOF
    chmod +x build/mutant_job.sh
    res="$(tools/heavy.sh --small build/mutant_job.sh 2>&1 | awk 'END{print}')"
    if [ "$res" = "BUILD-FAILED" ]; then echo "$m: BUILD FAILED (see build/mut_$m.build.log)" | tee -a build/mutants.txt
    elif [ -n "$(echo "$res" | tr -d ' ')" ]; then echo "$m: KILLED by$res" | tee -a build/mutants.txt
    else echo "$m: SURVIVED" | tee -a build/mutants.txt; fi
done
