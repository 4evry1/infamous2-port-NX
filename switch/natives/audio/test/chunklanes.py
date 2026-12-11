"""chunklanes.py -- lanes.py's taint analysis over a lifted module's chunk functions (SPU_DIRECT transfers followed).

lanes.py works inside ONE lifted function. relocmod_008ff380 (the Vorbis codebook builder) is lifted as ~290 small chunk functions that hand over to
each other with SPU_DIRECT, so a region of it (a loop that crosses two chunks) and what follows it cannot be checked function by function. This tool
runs the same lane-mask model (lanes.py's Analysis.op_mask: element-wise ops, cross-lane ops, insertion shuffles, ...) over the whole module's
control-flow graph:

    python -I chunklanes.py <spu_recomp.c> A <entry func> <region funcs, comma separated> [<exact regs>]
        (A) starts at the entry chunk with words 1..3 of EVERY register marked tainted (they may differ between the lifted run and the native's) and
            runs the region (the listed chunks; a SPU_DIRECT out of the region ends the path). Prints, per exit chunk, which lanes of which registers
            are tainted at that exit. The registers a native computes from word 0 alone must have word 0 clean there.
    python -I chunklanes.py <spu_recomp.c> B <exit func> <tainted spec> [--indirect FUNC=A,B,..] [--stop F1,F2..]
        (B) starts at the exit chunk with the lanes given in <tainted spec> tainted: `r5:E,r10:0,r30-r59:F` = register (or range): hex lane mask (bit i =
            word i differs from the lifted run; F = stale register, 0 = exact). Follows every path to the end of the module's code reachable from the exit
            (a chunk's SPU_DIRECT, goto, indirect branch table, call = the callee is not followed, its arguments r3..r10 are checked) and reports each
            statement where a tainted lane reaches a sink: the data of a store, a lane read by a branch condition / an address / a channel write, a call
            argument, a register a return makes visible (r0, r1, r80..r127; r3's word 0).
The lane model and its sink rules are lanes.py's (see its header); only the control flow is new."""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
_src = open(os.path.join(HERE, "lanes.py")).read()
_ns = {"__name__": "lanes_lib"}
exec(compile(_src[:_src.index("def main():")], "lanes.py", "exec"), _ns)
Analysis = _ns["Analysis"]
regs_of = _ns["regs_of"]

RE_FUNC = re.compile(r"^void (\w+)\(spu_context\* ctx\) \{$")
RE_DIRECT = re.compile(r"SPU_DIRECT\(ctx, \([^;]*?\), (\w+)\);")
RE_LABEL = re.compile(r"^(loc_[0-9A-F]+):$")


class Module:
    def __init__(self, path):
        self.L = open(path, errors="replace").read().split("\n")
        self.fstart, self.fend, self.fname = {}, {}, []
        for i, l in enumerate(self.L):
            m = RE_FUNC.match(l)
            if m:
                self.fstart[m.group(1)] = i + 1
                j = i + 1
                while self.L[j] != "}":
                    j += 1
                self.fend[m.group(1)] = j
        self.labels = {}                      # (function name, label) -> line index
        for n, s in self.fstart.items():
            for i in range(s, self.fend[n]):
                m = RE_LABEL.match(self.L[i].strip())
                if m:
                    self.labels[(n, m.group(1))] = i
        self.owner = {}
        for n, s in self.fstart.items():
            for i in range(s, self.fend[n]):
                self.owner[i] = n

    def func_by_suffix(self, suf):
        c = [n for n in self.fstart if n.endswith("_" + suf.upper().rjust(8, "0"))]
        if len(c) != 1:
            sys.exit("no unique function with suffix %s: %s" % (suf, c))
        return c[0]


class ChunkAnalysis(Analysis):
    def __init__(self, mod, indirect, stop, region=None):
        Analysis.__init__(self, mod.L)
        self.mod, self.indirect, self.stop, self.region = mod, indirect, stop, region
        self.exits = {}                       # exit function -> merged state

    def go(self, fn):
        return self.mod.fstart[fn]

    def call_args(self, callee):
        """the registers r3..r74 a callee reads: for a straight-line leaf (no branch, no call, no transfer) those it reads before it writes them;
        for any other callee r3..r10 (the SPU ABI's first eight argument registers; the same rule lanes.py uses)"""
        c = getattr(self, "_ca", None)
        if c is None:
            c = self._ca = {}
        if callee in c:
            return c[callee]
        mod = self.mod
        body = [l.strip() for l in mod.L[mod.fstart[callee]:mod.fend[callee]]]
        straight = all(not (l.startswith("if (") or "goto " in l or "SPU_DIRECT" in l or "spu_link" in l or "_spu_func_" in l or "spu_indirect" in l) for l in body)
        if not straight:
            c[callee] = list(range(3, 11))
            return c[callee]
        written, read = set(), set()
        for l in body:
            m = re.match(r"(?:ctx->gpr\[(\d+)\]|(L\d+_\d+)) = (.*);$", l) or re.match(r"(spu_ls_write128)\(ctx, (.*)\);$", l)
            if not m:
                continue
            rhs = m.group(3) if m.re.pattern.startswith("(?:ctx") else m.group(2)
            for r in regs_of(rhs):
                if r not in written:
                    read.add(r)
            if m.re.pattern.startswith("(?:ctx"):
                written.add(("r" + m.group(1)) if m.group(1) else m.group(2))
        c[callee] = sorted(int(r[1:]) for r in read if r.startswith("r") and 3 <= int(r[1:]) <= 74)
        return c[callee]

    def run_from(self, start_fn, st0):
        L, mod = self.mod.L, self.mod
        states = {}
        work = [(self.go(start_fn), dict(st0), frozenset())]
        seen_viol = set()
        steps = 0
        while work:
            i, st, pat = work.pop()
            while True:
                steps += 1
                if steps > 6000000:
                    sys.exit("analysis did not converge")
                prev = states.get(i)
                if prev is not None:
                    pst, ppat = prev
                    if all((st.get(r, 0) | pst.get(r, 0)) == pst.get(r, 0) for r in st) and ppat <= pat | ppat:
                        break
                    st = {r: st.get(r, 0) | pst.get(r, 0) for r in set(st) | set(pst)}
                    pat = pat & ppat
                states[i] = (dict(st), pat)
                fn = mod.owner.get(i)
                s = L[i].strip()
                if fn is None:
                    break
                if i >= mod.fend[fn]:
                    break
                if not s or s.startswith("/*") or s.startswith("u128 ") or s == "}" or RE_LABEL.match(s) or s.startswith("spu_spec_done_") or "spu_native_entry(" in s or s.startswith("{ extern int g_aud"):
                    i += 1
                    continue
                if s.startswith("goto "):
                    i = mod.labels[(fn, re.match(r"goto (loc_[0-9A-F]+);", s).group(1))]
                    continue
                dm = RE_DIRECT.search(s)
                if dm:
                    tgt = dm.group(1)
                    cond = s.startswith("if (")
                    if cond:
                        for r, lane in self.lane_reads(s[:s.index("{")]):
                            if st.get(r, 0) >> lane & 1:
                                self.report(seen_viol, i, "condition reads a tainted word", r, lane)
                    if tgt in self.stop:
                        ex = self.exits.get(tgt)
                        self.exits[tgt] = dict(st) if ex is None else {r: ex.get(r, 0) | st.get(r, 0) for r in set(ex) | set(st)}
                    elif tgt in mod.fstart:
                        if cond:
                            work.append((self.go(tgt), dict(st), pat))
                        else:
                            i = self.go(tgt)
                            continue
                    else:
                        self.unknown["direct to unknown " + tgt] = 1
                    if cond:
                        i += 1
                        continue
                    break
                if s.startswith("if ("):
                    for r, lane in self.lane_reads(s):
                        if st.get(r, 0) >> lane & 1:
                            self.report(seen_viol, i, "condition reads a tainted word", r, lane)
                    g = re.search(r"goto (loc_[0-9A-F]+);", s)
                    if "SPU_RET" in s:
                        self.check_ret(st, i, seen_viol)
                    elif g:
                        work.append((mod.labels[(fn, g.group(1))], dict(st), pat))
                    elif "spu_halt" not in s and "spu_stop" not in s:
                        self.unknown["if: " + re.sub(r"\d+", "N", s)[:70]] = 1
                    i += 1
                    continue
                if s.startswith("SPU_RET") or s.startswith("{ SPU_RET"):
                    self.check_ret(st, i, seen_viol)
                    break
                if "g_spu_trampoline_fn = spu_indirect_branch" in s and "ctx->pc = " in s:
                    for r, lane in self.lane_reads(s):
                        if st.get(r, 0) >> lane & 1:
                            self.report(seen_viol, i, "indirect branch target reads a tainted word", r, lane)
                    tg = self.indirect.get(fn)
                    if tg is None:
                        self.report(seen_viol, i, "indirect branch with no target table", "-", 0)
                    else:
                        for t in tg:
                            work.append((self.go(t), dict(st), pat))
                    break
                if "spu_stop(" in s or s.startswith("return;"):
                    break
                m = re.match(r"spu_ls_write128\(ctx, (.*), ((?:ctx->gpr\[\d+\])|L\d+_\d+)\);$", s)
                if m:
                    for r, lane in self.lane_reads(m.group(1)):
                        if st.get(r, 0) >> lane & 1:
                            self.report(seen_viol, i, "store address reads a tainted word", r, lane)
                    dr = regs_of(m.group(2))[0]
                    if st.get(dr, 0):
                        self.report(seen_viol, i, "store of a quadword with tainted words", dr, st.get(dr, 0))
                    i += 1
                    continue
                m = re.match(r"spu_wrch\(ctx, (\w+), ((?:ctx->gpr\[\d+\])|L\d+_\d+)\);", s)
                if m:
                    dr = regs_of(m.group(2))[0]
                    if st.get(dr, 0) & 1:
                        self.report(seen_viol, i, "channel write of a tainted word 0", dr, st.get(dr, 0))
                    i += 1
                    continue
                mc = re.search(r"(relocmod_\w+_spu_func_[0-9A-F]+)\(ctx\)", s)
                if mc and not s.startswith("void"):
                    for a in self.call_args(mc.group(1)):
                        if st.get("r%d" % a, 0):
                            self.report(seen_viol, i, "call argument is tainted", "r%d" % a, st.get("r%d" % a, 0))
                    i += 1
                    continue
                m = re.match(r"(?:ctx->gpr\[(\d+)\]|(L\d+_\d+)) = (.*);$", s)
                if m:
                    dst = ("r" + m.group(1)) if m.group(1) else m.group(2)
                    rhs = m.group(3)
                    mo = re.match(r"(spu_\w+)\((.*)\)$", rhs)
                    if mo and mo.group(1) == "spu_ls_read128":
                        # a load: the data is the store's (the same in both runs), unless the ADDRESS reads a tainted word (lanes.py takes loads as clean
                        # whatever their address: a stale register that is only used as an address would pass; here the loaded quadword is then tainted)
                        addr = self.split_args(mo.group(2))[1]
                        bad = any(st.get(r, 0) >> lane & 1 for r, lane in self.lane_reads(addr))
                        st[dst] = 0xF if bad else 0
                        pat = pat - {dst}
                    elif mo:
                        args = [a for a in self.split_args(mo.group(2)) if a not in ("&_sa",)]
                        mask, is_pat = self.op_mask(mo.group(1), args, st, pat)
                        st[dst] = mask
                        pat = (pat | {dst}) if is_pat else (pat - {dst})
                    else:
                        rr = regs_of(rhs)
                        st[dst] = st.get(rr[0], 0) if rr else 0
                        pat = pat - {dst}
                        if rr and rr[0] in pat:
                            pat = pat | {dst}
                    i += 1
                    continue
                self.unknown["stmt:" + re.sub(r"\d+", "N", s)[:70]] = self.unknown.get("stmt:" + re.sub(r"\d+", "N", s)[:70], 0) + 1
                i += 1
        return states


def parse_spec(spec):
    st = {}
    for part in spec.split(","):
        if not part:
            continue
        k, v = part.split(":")
        v = int(v, 16)
        if "-" in k:
            a, b = k.split("-")
            for r in range(int(a[1:]), int(b[1:]) + 1):
                st["r%d" % r] = v
        else:
            st[k] = v
    return st


def main():
    path, mode = sys.argv[1], sys.argv[2]
    mod = Module(path)
    args = sys.argv[3:]
    indirect, stop = {}, set()
    rest = []
    k = 0
    while k < len(args):
        if args[k] == "--indirect":
            f, ts = args[k + 1].split("=")
            indirect[mod.func_by_suffix(f)] = [mod.func_by_suffix(t) for t in ts.split(",")]
            k += 2
        elif args[k] == "--stop":
            stop |= {mod.func_by_suffix(t) for t in args[k + 1].split(",")}
            k += 2
        else:
            rest.append(args[k])
            k += 1
    if mode == "A":
        entry = mod.func_by_suffix(rest[0])
        region = [mod.func_by_suffix(t) for t in rest[1].split(",")]
        exact = {"r" + x for x in rest[2].split(",")} if len(rest) > 2 and rest[2] else set()
        # every function the region's chunks transfer to outside the region is an exit
        outs = set()
        for n in region:
            for i in range(mod.fstart[n], mod.fend[n]):
                for m in RE_DIRECT.finditer(mod.L[i]):
                    if m.group(1) not in region:
                        outs.add(m.group(1))
        an = ChunkAnalysis(mod, indirect, outs)
        st0 = {"r%d" % r: (0 if "r%d" % r in exact else 0xE) for r in range(128)}
        an.run_from(entry, st0)
        print("region %s, exits %s" % ([n[-8:] for n in region], sorted(n[-8:] for n in outs)))
        for e, st in sorted(an.exits.items()):
            bad0 = sorted(int(r[1:]) for r, v in st.items() if r.startswith("r") and v & 1)
            lanes = {r: v for r, v in st.items() if r.startswith("r") and v != 0xE}
            print("exit %s: word 0 tainted in %s" % (e[-8:], bad0 or "none"))
            print("   registers whose lane mask is not E: %s" % {r: "%X" % v for r, v in sorted(lanes.items(), key=lambda x: int(x[0][1:]))})
        print("unknown ops/statements:", an.unknown or "none")
        for v in an.viol:
            print("  note line %d: %s (%s %s): %s" % v)
        return 0
    if mode == "B":
        exitf = mod.func_by_suffix(rest[0])
        st0 = parse_spec(rest[1])
        an = ChunkAnalysis(mod, indirect, stop)
        an.run_from(exitf, st0)
        print("from %s: tainted %s" % (exitf[-8:], rest[1]))
        print("unknown ops/statements:", an.unknown or "none")
        for v in an.viol:
            print("  VIOLATION line %d: %s (%s %s): %s" % v)
        ok = not an.viol and not an.unknown
        print("RESULT B:", "PASS (no tainted word reaches a store, branch, address, call or return)" if ok else "FAIL")
        return 0 if ok else 1


sys.exit(main())
