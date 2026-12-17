#!/bin/sh
# vk_threaded_host.sh [seeds [variant...]]: build and run the host proof of vk_threaded_rec.h / vk_threaded_be.h.
#
# variants (default: plain sw tsan):
#   plain  the headers as they are on Linux
#   sw     -D__SWITCH__ -DVKT_HOST_TEST: the Switch-only parts (sparse binds, depth tags, shadow flush) on Linux
#   tsan   plain, ThreadSanitizer
#   tsansw sw, ThreadSanitizer
# For each: the delta stream over seeds 1..<seeds> (default 8) in every configuration (the backend call log must be
# byte-identical with the layer off), the bind filter test (--filter, also without dedup), the ring matrix (--ring) and the
# Edge GPU skinning matrix (--edge, seeds 1..$VKT_EDGE_SEEDS, default 3; its model of the backend's glue is checked against
# rsx_vulkan_backend.c by vk_edge_glue_check.py first).
# Output in $VKT_OUT (default /tmp/vk_threaded_host). Exit status 0 when everything passed. Run it under heavy.sh --small.
# The mutation tests are not here: they patch copies of the headers, of vk_edge_gpu.inc, or the model's glue
# (see test_vk_threaded.c, -DBTH_REC_HDR / -DBTH_BE_HDR / -DBTH_EG_INC / -DBTH_GM).
here=$(cd "$(dirname "$0")" && pwd)
E=$(cd "$here/../../.." && pwd)
V=$E/libs/video
out=${VKT_OUT:-/tmp/vk_threaded_host}
seeds=${1:-8}
[ $# -gt 0 ] && shift
variants=${*:-plain sw tsan}
INC="-I$E/include -I$E/libs/system -I$E/libs/filesystem -I$E/libs/input -I$E/libs/audio -I$E/libs/video -I$E/libs/network -I$E/libs/spurs -I$E/libs/sync -I$E/libs/codec -I$E/libs/font -I$E/libs/misc -I$E/runtime/spu -I$E/libs/video/tests"
SRCS="$V/tests/test_vk_threaded.c $V/tests/delta_test_stubs.c $V/rsx_draw_engine.c $V/rsx_dispatch.c $V/rsx_vertex_compact.c $V/rsx_vertex_fetch.c $V/rsx_texture_layout.c $V/rsx_fp_decompiler.c $V/rsx_vp_decompiler.c $V/rsx_button_icons.c $V/rsx_wtrack.c $V/rsx_split.c"
for f in $V/rsx_replay.c $V/rsx_hash_epoch.c $V/hz_occl.c $E/runtime/spu/spu_edge_gpu.c; do [ -f "$f" ] && SRCS="$SRCS $f"; done
export BTH_ALARM_S=${BTH_ALARM_S:-100}

build() {   # build <dir> <extra cflags...>
    d=$out/$1; shift
    mkdir -p "$d"; rm -f "$d"/*.o "$d"/test_bin
    for s in $SRCS; do
        b=$(basename "$s" .c); w=-w
        [ "$b" = test_vk_threaded ] && w="-Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable"
        gcc -O1 $w -std=gnu17 -fno-strict-aliasing -ffp-contract=off -msse4.1 -DPS3RECOMP_RSX_VULKAN "$@" $INC -c "$s" -o "$d/$b.o" &
    done
    wait
    gcc "$@" -o "$d/test_bin" "$d"/*.o -lpthread -lm
}

edge_seeds=${VKT_EDGE_SEEDS:-3}
rc=0
echo "== the Edge model's glue against rsx_vulkan_backend.c"
python3 -I "$here/vk_edge_glue_check.py" "$V" | tail -n 3 || rc=1
python3 -I "$here/vk_edge_glue_check.py" "$V" > /dev/null || rc=1
for v in $variants; do
    case $v in
        plain)  flags="" ;;
        sw)     flags="-D__SWITCH__ -DVKT_HOST_TEST" ;;
        tsan)   flags="-g -fsanitize=thread" ;;
        tsansw) flags="-g -fsanitize=thread -D__SWITCH__ -DVKT_HOST_TEST" ;;
        *) echo "unknown variant $v"; exit 2 ;;
    esac
    echo "== $v: build"
    build "$v" $flags || { echo "BUILD FAILED ($v)"; exit 1; }
    bin=$out/$v/test_bin
    echo "== $v: filter"
    "$bin" --filter > "$out/$v/filter.txt" 2>&1; tail -n 1 "$out/$v/filter.txt"; grep -q FILTER_OK "$out/$v/filter.txt" || rc=1
    PS3RECOMP_VK_BT_DEDUP=0 "$bin" --filter > "$out/$v/filter-nodedup.txt" 2>&1; tail -n 1 "$out/$v/filter-nodedup.txt"
    grep -q FILTER_OK "$out/$v/filter-nodedup.txt" || rc=1
    case $v in sw|tsansw) groups="strict sw" ;; *) groups="plain strict" ;; esac
    for g in $groups; do
        echo "== $v: delta stream, group $g, seeds 1..$seeds"
        python3 -I "$here/vk_threaded_run.py" "$out/$v/o-$g" "$bin" "$g" 1 "$seeds" --quiet || rc=1
    done
    echo "== $v: ring matrix, seeds 1..3"
    python3 -I "$here/vk_threaded_ring.py" "$bin" 1 3 20000 --out "$out/$v" > "$out/$v/ring.txt" 2>&1 || rc=1
    tail -n 12 "$out/$v/ring.txt"
    echo "== $v: Edge GPU skinning matrix (the recorder on against off), seeds 1..${edge_seeds}"
    python3 -I "$here/vk_threaded_edge.py" "$bin" 1 "$edge_seeds" 20000 --out "$out/$v" > "$out/$v/edge.txt" 2>&1 || rc=1
    tail -n 16 "$out/$v/edge.txt"
done
[ $rc -eq 0 ] && echo VK_THREADED_HOST_OK || echo VK_THREADED_HOST_FAIL
exit $rc
