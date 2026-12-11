"""gen_out.py -- the straight-line part of the native for relocmod_008f7300 function 0x4398 (aud_out_native.c): the lifted function with its registers in locals and its four hot loops
taken out and replaced by calls of hand-written loop functions.

    python -I gen_out.py gen <lifted spu_recomp.c> <out.inc>        write the include (prints the lifted function's digest and the loop digests)
    python -I gen_out.py sha <lifted spu_recomp.c>                  the digests only

The 4398 function (the decoder's float -> 16-bit sample output with the window overlap) is a preamble of ~55 scalar statements (flags from the arguments turned into masks, selects of the
window lengths and pointers), four loops of ~70 statements each (four floats per pass: scale, clamp, convert, four halfword stores into four channel positions) with a short
scalar piece between them, and three returns. What this script does, mechanically and with nothing else changed:
  1. ctx->gpr[N] -> R[N], a local array indexed by constants only (the compiler keeps the values in registers); the registers the function reads before it writes (r3..r14, from the
     liveness of the module, tools/liveness.py of the aud-dec2 report) are loaded from ctx at the start. The function writes only r2..r79: the volatile registers no caller reads
     (see aud_out_native.c), so nothing is stored back.
  2. each of the four loops (label ... back-branch) becomes one call `aud_out_loop_<x>(ctx, R);`: its text must hash to the digest recorded here (a different lift stops the generator),
     the hand-written function leaves the loop's live-out registers (the ones the straight-line code reads after it) as the lifted loop would.
  3. SPU_RET(ctx); -> return 1; (the lifted function's own SPU_RET runs in the hook).
Everything else is the lifted statements, text for text, on the engine's own helpers."""
import importlib.util
import os
import re
import sys

NAME = "relocmod_008f7300_spu_func_00004398"
LOOPS = {"A": "loc_000044D8", "B": "loc_000045F8", "C": "loc_00004728", "D": "loc_00004858"}
# digests of the loops' lifted statements (blocktool.digest of the stripped non-empty lines from the label's next line to the back-branch), filled in by `sha` and checked by `gen`
LOOP_SHA = {"A": "7c7182125fd63e4b", "B": "16f2a528a1b8c32d", "C": "320f2e9caabea1b5", "D": "9e40fd1bfe3b33a1"}
ARGS = list(range(3, 15))


def blocktool():
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location("blocktool", os.path.join(os.path.dirname(os.path.abspath(__file__)), "blocktool.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def funcgen():
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location("funcgen", os.path.join(os.path.dirname(os.path.abspath(__file__)), "funcgen.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def split(lines):
    fg = funcgen()
    s, e = fg.function_text(lines, NAME)
    d = next((i for i in range(s + 1, min(s + 4, e)) if lines[i].startswith("    u128 L")), None)
    if d is None:
        sys.exit("FAIL: %s does not start with the temporaries declaration" % NAME)
    body = [l for l in lines[d + 1:e] if not any(h in l for h in fg.HOOK_MARK)]
    return fg, lines[d], body


def loop_ranges(body):
    out = {}
    for k, lab in LOOPS.items():
        a = [i for i, l in enumerate(body) if l == lab + ":"]
        b = [i for i, l in enumerate(body) if re.match(r"^\s*if \(ctx->gpr\[\d+\]\._u32\[0\] != 0\) goto %s;$" % lab, l)]
        if len(a) != 1 or len(b) != 1 or not a[0] < b[0]:
            sys.exit("FAIL: loop %s (%s): %d labels, %d back-branches" % (k, lab, len(a), len(b)))
        out[k] = (a[0], b[0])
    return out


def loop_digest(bt, body, a, b):
    return bt.digest([l.strip() for l in body[a + 1:b + 1] if l.strip()])


def main():
    mode = sys.argv[1]
    lines = open(sys.argv[2], errors="replace").read().split("\n")
    fg, decl, body = split(lines)
    bt = blocktool()
    rg = loop_ranges(body)
    digest, nst = fg.digest_of(lines, NAME)
    sums = {k: loop_digest(bt, body, a, b) for k, (a, b) in rg.items()}
    if mode == "sha":
        print('#define AUD_OUT4398_SHA "%s"   /* %d statements */' % (digest, nst))
        for k in sorted(sums):
            print("loop %s %s: %s" % (k, LOOPS[k], sums[k]))
        return
    for k in sums:
        if sums[k] != LOOP_SHA[k]:
            sys.exit("FAIL: loop %s of the lifted %s hashes to %s, this script has %s: the hand-written loop must be re-checked" % (k, NAME, sums[k], LOOP_SHA[k] or "(none)"))
    for i, l in enumerate(body):
        t = l.strip()
        if any(x in t for x in ("SPU_DIRECT", "spu_drain", "spu_rdch", "spu_wrch", "spu_indirect", "spu_halt", "spu_stop", "host_depth", "spu_link")):
            sys.exit("FAIL: line %d is a call or a channel / control operation: %s" % (i, t[:100]))
    out = []
    i = 0
    starts = {a: (k, b) for k, (a, b) in rg.items()}
    while i < len(body):
        if i in starts:
            k, b = starts[i]
            out.append("    aud_out_loop_%s(ctx, R, rec);   /* the lifted loop %s: %d statements */" % (k.lower(), LOOPS[k], sum(1 for l in body[i + 1:b + 1] if l.strip())))
            i = b + 1
            continue
        out.append(body[i])
        i += 1
    text = "\n".join(out)
    text = re.sub(r"\bSPU_RET\(ctx\);", "return 1;", text)
    text = re.sub(r"ctx->gpr\[(\d+)\]", r"R[\1]", text)
    rest = re.sub(r"spu_ls_(read|write)128\(ctx, ", "spu_ls_\\1128(CTX, ", text)
    rest = rest.replace("ctx->code_base", "CODE_BASE")
    rest = re.sub(r"aud_out_loop_[abcd]\(ctx, R, rec\);", "", rest)
    if re.search(r"\bctx\b", rest):
        sys.exit("FAIL: the body still names ctx outside the LS accessors / code_base / the loop calls: %s" % re.search(r".*\bctx\b.*", rest).group(0).strip()[:120])
    bad = [m for m in re.findall(r"\b(SPU_[A-Z0-9_]+)\b", rest)]
    if bad:
        sys.exit("FAIL: the body uses the macro %s, which the rewrite does not model" % bad[0])
    res = ["/* GENERATED by gen_out.py from the lifted %s (%d statements, digest %s): do not edit; regenerate with" % (NAME, nst, digest),
           " *   python -I switch/natives/audio/gen_out.py gen work/port-switch/spu/relocmod_008f7300/spu_recomp.c switch/natives/audio/gen/aud_out_4398.inc",
           " * the four loops are replaced by calls of aud_out_loop_a .. d (aud_out_native.c); rec = 1 is the check run's instance (the halfword stores are logged). */",
           '#define AUD_OUT_GEN_SHA "%s"' % digest,
           "static inline __attribute__((always_inline)) int aud_out_4398_t(spu_context* ctx, const int rec)", "{", "    u128 R[128];", decl]
    for r in ARGS:
        res.append("    R[%d] = ctx->gpr[%d];" % (r, r))
    res.append(text)
    res.append("    return 1;")
    res.append("}")
    open(sys.argv[3], "w").write("\n".join(res) + "\n")
    print("generated %s: %d lines" % (sys.argv[3], len(res)))


if __name__ == "__main__":
    if len(sys.argv) not in (3, 4) or sys.argv[1] not in ("gen", "sha"):
        sys.exit(__doc__)
    main()
