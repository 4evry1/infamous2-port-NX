"""proof_mutations.py -- negative controls for liveproof.py: copies of the lifted source with ONE injected read of a register the decoders write (r40)
at a chosen place; the proof must then report NOT PROVED and name r40.  Controls (a write of r40 before the read, a read of a register the decoders do
not write) must stay PROVED.  Writes only under codex-work/2026-11-26/spu-natives/proofmut/."""
import os, re, subprocess, sys, json
import tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
S = os.environ.get("I2_SPIKE_ROOT") or os.path.abspath(os.path.join(HERE, "../../../../.."))      # the spike root (upstream-052/switch/natives/job218_test/liveproof/ is five levels down)
W = HERE
SRC = S + "/upstream-052/work/port-switch-i/spu/jobmod_ab654d30fd90_efe70/spu_recomp.c"
IMG = S + "/upstream-052/work/port-switch-i/spu/jobmods/jobmod_ab654d30fd90_efe70.bin"
PM = S + "/infamous2-port/work/port/spu/wwsjob_pm_at_008E5B00/spu_recomp.c"
L = open(SRC, errors="replace").read().split("\n")
fn = {}
for _i, _l in enumerate(L, 1):
    _m = re.match(r"^void \w+_spu_func_([0-9A-Fa-f]{8})\(", _l)
    if _m:
        fn[_m.group(1).upper()] = _i
TMP = tempfile.mkdtemp(prefix="proofmut_")


def fline(a):
    return fn["%08X" % a]


READ = "        ctx->gpr[9] = spu_ai(ctx->gpr[%d], 1);"
# (name, insert BEFORE this 1-based line, injected text lines, expect)
cases = [
    ("N1_after_call_same_function", 58006, [READ % 40], "r40"),               # right after the first 0x1B5F0 call (label loc_00019468 follows)
    ("N1b_r40_killed_first", 58006, ["        ctx->gpr[40] = spu_il(1);", READ % 40], None),        # control: written before the read
    ("N1c_read_of_unwritten_r12x", 58006, [READ % 100], None),                 # control: r100 is not written by the decoders (r80+ are restored)
    ("N2_after_pic_skip_thunk", 48109, [READ % 40], "r40"),                    # code reached only through the r2 PC-relative idiom of 0x15978
    ("N3_caller_continuation", 47951, [READ % 40], "r40"),                     # in the caller 0x15838, after the call of 0x18EC0
    ("N6_tail_chain", fline(0x1AF00) + 1, [READ % 40], "r40"),                 # a function 0x18F08 tail-jumps to
    # (function-pointer targets and jump-table targets are covered by selftest_liveproof.py: in this module every path from the decoders rewrites r40 before it reaches them)
    ("N7_other_decoder_site", 59024, [READ % 40], "r40"),                      # after the call of 0x19A20 in 0x1996C
]
rows = []
for name, before, txt, expect in cases:
    out = L[:before - 1] + txt + L[before - 1:]
    p = "%s/%s.c" % (TMP, name)
    open(p, "w").write("\n".join(out))
    r = subprocess.run([sys.executable, "-I", W + "/liveproof.py", p, "--image", IMG, "--env-pm", PM, "--quiet"], capture_output=True, text=True)
    res = [l for l in r.stdout.split("\n") if l.startswith("RESULT")]
    flagged = sorted({int(x) for l in r.stdout.split("\n") if "W & RET_OUT" in l for x in re.findall(r"\d+", l.split("W & RET_OUT =")[1])})
    proved = r.returncode == 0
    ok = (not proved and expect == "r40" and 40 in flagged) or (proved and expect is None)
    rows.append((name, "PROVED" if proved else "NOT PROVED", flagged, "as expected" if ok else "UNEXPECTED"))
    print("%-34s %-11s flagged %-24s %s" % rows[-1])
    os.remove(p)
print("negative controls: %d/%d as expected" % (sum(1 for r in rows if r[3] == "as expected"), len(rows)))
sys.exit(0 if all(r[3] == "as expected" for r in rows) else 1)
