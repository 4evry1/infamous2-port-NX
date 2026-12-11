#!/usr/bin/env python3
"""liveness.py -- register liveness over a lifted SPU function (the C text the lifter emits), used to PROVE what the cull-loop
fast-forward (job213_220_native.c) may leave unwritten.

    python -I liveness.py <lifted spu_recomp.c> <module name> <function hex> <loop head label hex> <stop labels hex,hex> [--json out.json]

For one lifted function it builds the statement-level control flow graph and runs a backward may-liveness dataflow. A register
(ctx->gpr[N]; and the lifter's function-local temporaries L<n>_<m>) is live at a point when some path from there reads it before
writing it. Sound choices (every one errs toward MORE live registers):
  * a call to a lifted function reads what that function reads before it writes (computed the same way, recursively) and kills
    nothing; the link register write of the statement (`ctx->gpr[0] = spu_link(..)`) is a write of r0;
  * an indirect call (spu_indirect_branch: a game callback) reads r0, r1, r3..r10 (the SPU ABI passes the first arguments there; the
    code sets exactly the argument registers it passes) and the target register named in the statement; it kills nothing;
  * a return (SPU_RET) reads r0, r1, r3 and r80..r127 (the ABI-visible registers: link, stack, result, callee-saved);
  * a speculative float block `{ spu_spec_acc _sa ... spu_spec_done_N:; }`: its lean statements (the exact ones, which redo everything the
    speculative attempt did) are the semantics; the speculative attempt writes the same registers with the same values.
Prints: the registers live at the label, the registers written on the path from the label to the stop labels (the loop's skipped
iterations), the intersection, and the path's own inputs. patch_cull.py calls prove() and stops the lift step when the lifted text no
longer has the properties the native relies on."""
import json
import re
import sys

RETREAD = {0, 1, 3} | set(range(80, 128))
ICALL_READ = {0, 1} | set(range(3, 11))
ICALL_STRICT = 1
GPR = re.compile(r'ctx->gpr\[(\d+)\]')
LOC = re.compile(r'\b(L\d+_\d+)\b')
LABEL = re.compile(r'^(loc_[0-9A-F]+):')
CALL = re.compile(r'_spu_func_([0-9A-F]{8})\(ctx\)')


def functions(lines, module):
    pat = re.compile(r'^void %s_spu_func_([0-9A-F]{8})\(spu_context\* ctx\) \{' % re.escape(module))
    st = [(i, pat.match(l).group(1)) for i, l in enumerate(lines) if pat.match(l)]
    out = {}
    for k, (i, a) in enumerate(st):
        e = next(j for j in range(i + 1, len(lines)) if lines[j] == "}")
        out[a] = (i, e)
    return out


def reads_writes(text):
    """registers/locals read and written by one statement text (an assignment, a store, a condition ...)"""
    m = re.match(r'\s*(ctx->gpr\[(\d+)\]|(L\d+_\d+))\s*=\s*(.*);\s*$', text)
    if m and "==" not in text.split("=")[0]:
        w = {int(m.group(2))} if m.group(2) else {m.group(3)}
        rhs = m.group(4)
        r = {int(x) for x in GPR.findall(rhs)} | set(LOC.findall(rhs))
        return r, w
    r = {int(x) for x in GPR.findall(text)} | set(LOC.findall(text))
    return r, set()


class Fn:
    def __init__(self, lines, name, i0, i1):
        self.name = name
        self.stmts = []     # dicts: text, reads, writes, kind, targets, callee
        self.label = {}     # label -> stmt index
        self.parse(lines[i0 + 1:i1])

    def add(self, **kw):
        kw.setdefault("reads", set()); kw.setdefault("writes", set()); kw.setdefault("targets", [])
        kw.setdefault("callee", None); kw.setdefault("fall", True)
        self.stmts.append(kw)
        return len(self.stmts) - 1

    def parse(self, body):
        i = 0
        n = len(body)
        while i < n:
            l = body[i]
            s = l.strip()
            if not s or s.startswith("u128 ") or s.startswith("/*"):
                i += 1
                continue
            mlab = LABEL.match(s)
            if mlab:
                self.label[mlab.group(1)] = len(self.stmts)
                self.add(text=s, kind="label")
                i += 1
                continue
            if s.startswith("{ spu_spec_acc _sa"):
                # speculative block: skip to the lean part, then to the closing `spu_spec_done_N:; }`
                depth = 0
                j = i
                started = False
                lean_start = None
                while j < n:
                    t = body[j]
                    if "if (__builtin_expect(spu_spec_fail[" in t and not started:
                        started = True
                        depth = 1
                        j += 1
                        continue
                    if started and lean_start is None:
                        depth += t.count("{") - t.count("}")
                        if depth == 0:
                            lean_start = j + 1
                    if re.match(r'^\s*spu_spec_done_\d+:; \}', t):
                        break
                    j += 1
                if lean_start is None or j >= n:
                    sys.exit("liveness: cannot parse speculative block at %s" % s)
                for k in range(lean_start, j):
                    self.stmt(body[k].strip())
                i = j + 1
                continue
            self.stmt(s)
            i += 1

    def stmt(self, s):
        if not s or s.startswith("/*"):
            return
        if s.startswith(("(void)spu_native_entry(", "{ const int _ff = spu_native_entry(")):   # a native's hook: the analysis is of the lifted statements, not of what the hook may skip
            return
        # calls (lifted function)
        mc = CALL.search(s)
        if "spu_indirect_branch(ctx)" in s:
            mt = re.search(r'uint32_t _tg = ctx->gpr\[(\d+)\]', s)
            # the arguments: the SPU ABI passes them in r3, r4, ... in order, and the code sets exactly the ones it passes just before the call:
            # the callee reads r3 .. the highest of r3..r10 that the run of assignments right before the call sets (at least r3). ICALL_STRICT = 0 keeps
            # the wider r3..r10 of the first version.
            hi = 3
            if ICALL_STRICT:
                for prev in reversed(self.stmts):
                    if prev["kind"] != "assign":
                        break
                    hi = max([hi] + [w for w in prev["writes"] if isinstance(w, int) and 3 <= w <= 10])
                args = set(range(3, hi + 1))
            else:
                args = set(range(3, 11))
            r = {0, 1} | args | ({int(mt.group(1))} if mt else set())
            self.add(text=s, kind="icall", reads=r, writes={0})
            return
        if mc:
            ml = re.match(r'ctx->gpr\[0\] = spu_link\(', s)
            self.add(text=s, kind="call", callee=mc.group(1), writes={0})
            return
        if re.match(r'SPU_RET\(ctx\);|SPU_RET_REG\(ctx, \d+\);', s):
            self.add(text=s, kind="ret", reads=set(RETREAD), fall=False)
            return
        mb = re.match(r'(?:ctx->int_enable = \d; )?ctx->pc = ctx->gpr\[(\d+)\]\._u32\[0\]; (?:if \(.*\) goto (loc_[0-9A-F]+); )?'
                      r'g_spu_trampoline_fn = spu_indirect_branch; return;$', s)
        if mb:        # `bi $N` that is not a plain return: a possible known target, else the trampoline (a return as far as this function goes)
            if mb.group(2):
                # a constant branch-indirect (bid / bie): the target is a label of this function, the trampoline path (taken when an interrupt may be
                # delivered) goes on at the lifted entry of the same label, whose code is this function's code from there: the label's own flow says what
                # is read, nothing more
                self.add(text=s, kind="ibranch", reads={int(mb.group(1))}, targets=[mb.group(2)], fall=False)
                return
            self.add(text=s, kind="ibranch", reads=set(RETREAD) | {int(mb.group(1))} | set(ICALL_READ),
                     targets=[], fall=False)
            return
        mg = re.match(r'if \((.*)\) goto (loc_[0-9A-F]+);$', s)
        if mg:
            r, _ = reads_writes(mg.group(1))
            self.add(text=s, kind="cond", reads=r, targets=[mg.group(2)])
            return
        mg = re.match(r'goto (loc_[0-9A-F]+);$', s)
        if mg:
            self.add(text=s, kind="goto", targets=[mg.group(1)], fall=False)
            return
        if s.startswith("spu_ls_write128("):
            r, _ = reads_writes(s)
            self.add(text=s, kind="store", reads=r)
            return
        if re.match(r'(ctx->gpr\[\d+\]|L\d+_\d+) = ', s):
            r, w = reads_writes(s)
            self.add(text=s, kind="assign", reads=r, writes=w)
            return
        if re.match(r'(spu_wrch|spu_mfc_\w+|spu_stop|spu_sync|spu_dsync|spu_syncc|ctx->int_enable = \d)\(?', s) and "goto" not in s and "return" not in s:
            r, _ = reads_writes(s)               # channel writes and the like: they read registers, write none
            self.add(text=s, kind="other", reads=r)
            return
        sys.exit("liveness: unhandled statement: %s" % s)


def entry_reads(fns, a, memo, stack=()):
    """registers a function reads before writing them (live-in at its first statement, with nothing live at its returns beyond RETREAD)"""
    if a in memo:
        return memo[a]
    if a in stack:
        return set()
    fn = fns[a]
    live = analyse(fns, fn, memo, stack + (a,))
    memo[a] = live[0] if live else set()
    return memo[a]


def analyse(fns, fn, memo, stack=()):
    n = len(fn.stmts)
    live_in = [set() for _ in range(n + 1)]
    succ = []
    for i, st in enumerate(fn.stmts):
        s = []
        for t in st["targets"]:
            if t not in fn.label:
                sys.exit("liveness: unknown label %s in %s" % (t, fn.name))
            s.append(fn.label[t])
        if st["fall"] and i + 1 < n:
            s.append(i + 1)
        succ.append(s)
    changed = True
    while changed:
        changed = False
        for i in range(n - 1, -1, -1):
            st = fn.stmts[i]
            out = set()
            for j in succ[i]:
                out |= live_in[j]
            reads = set(st["reads"])
            if st["kind"] == "call" and st.get("tail"):
                # a tail jump (SPU_DIRECT): no link write, the target returns through the caller's r0: it reads what the target reads, r0 included
                reads |= {x for x in entry_reads(fns, st["callee"], memo, stack) if isinstance(x, int)}
                new = out | reads
            elif st["kind"] == "call":
                # the link statement writes r0 before the callee runs; the callee reads what it reads before writing, and
                # kills nothing the caller can rely on (a callee may leave any register as it was)
                reads |= {x for x in entry_reads(fns, st["callee"], memo, stack) if isinstance(x, int)} - {0}
                new = (out - {0}) | reads
            else:
                new = (out - st["writes"]) | reads
            if new != live_in[i]:
                live_in[i] = new
                changed = True
    return live_in


def regname(x):
    return "r%d" % x if isinstance(x, int) else x


def srt(s):
    return sorted(s, key=lambda x: (isinstance(x, str), x))


def prove(path, module, fhex, head_hex, stops_hex, quiet=False):
    """The facts the fast-forward needs about the loop whose head is label head_hex of function fhex; stops_hex = the labels where the
    skipped path ends (the candidate's code, the loop's exit). Returns a dict (sets of register numbers / local names)."""
    lines = open(path, errors="replace").read().split("\n")
    spans = functions(lines, module)
    fa = fhex.upper().zfill(8)
    fns, todo = {}, [fa]
    while todo:                                        # parse the function and its callee closure
        a = todo.pop()
        if a in fns:
            continue
        i, e = spans[a]
        fns[a] = Fn(lines, a, i, e)
        for st in fns[a].stmts:
            if st["kind"] == "call" and st["callee"] not in fns:
                todo.append(st["callee"])
    memo = {}
    fn = fns[fa]
    live = analyse(fns, fn, memo)
    lab = "loc_%08X" % int(head_hex, 16)
    at = fn.label[lab]
    stops = ["loc_%08X" % int(x, 16) for x in stops_hex.split(",")]
    # the skipped path: from the head, every statement reachable without entering a stop label
    seen, todo, W, R, flagged = set(), [at], set(), set(), []
    while todo:
        i = todo.pop()
        if i in seen:
            continue
        seen.add(i)
        st = fn.stmts[i]
        if st["kind"] == "label" and st["text"][:-1] in stops and i != at:
            continue
        if st["kind"] in ("call", "icall", "ret", "ibranch", "store", "other"):
            flagged.append("%s: %s" % (st["kind"], st["text"][:100]))
        W |= st["writes"]
        R |= st["reads"]
        for t in st["targets"]:
            todo.append(fn.label[t])
        if st["fall"] and i + 1 < len(fn.stmts):
            todo.append(i + 1)
    # the path's own inputs: what it reads before writing it, with nothing live beyond its end (the stop labels)
    inreg = {i: set() for i in seen}
    ch = True
    while ch:
        ch = False
        for i in sorted(seen, reverse=True):
            st = fn.stmts[i]
            out = set()
            for t in st["targets"]:
                j = fn.label[t]
                if j in seen and not (fn.stmts[j]["kind"] == "label" and fn.stmts[j]["text"][:-1] in stops and j != at):
                    out |= inreg[j]
            if st["fall"] and i + 1 in seen:
                out |= inreg[i + 1]
            new = (out - st["writes"]) | st["reads"]
            if new != inreg[i]:
                inreg[i] = new
                ch = True
    r = {"function": fa, "label": lab, "stmts": len(fn.stmts), "closure": len(fns) - 1, "live": live[at], "written": W,
         "both": W & live[at], "inputs": inreg[at], "skipped_stmts": len(seen), "flagged": flagged}
    if not quiet:
        print("function %s/%s: %d statements, callee closure %d functions" % (module, fa, r["stmts"], r["closure"]))
        print("live at %s (%d): %s" % (lab, len(r["live"]), " ".join(regname(x) for x in srt(r["live"]))))
        print("written on the skipped path (%d): %s" % (len(W), " ".join(regname(x) for x in srt(W))))
        print("written AND live at the head (must be only r81): %s" % " ".join(regname(x) for x in srt(r["both"])))
        print("statements on the skipped path: %d; calls / stores / channel ops among them: %d" % (len(seen), len(flagged)))
        for f in flagged:
            print("  FLAGGED %s" % f)
        print("inputs of the skipped path (read before written, %d): %s" % (len(r["inputs"]), " ".join(regname(x) for x in srt(r["inputs"]))))
    return r


if __name__ == "__main__":
    path, module, fhex, lhex = sys.argv[1:5]
    r = prove(path, module, fhex, lhex, sys.argv[5] if len(sys.argv) > 5 else lhex)
    if len(sys.argv) > 7 and sys.argv[6] == "--json":
        json.dump({k: [regname(x) for x in srt(v)] if isinstance(v, set) else v for k, v in r.items()}, open(sys.argv[7], "w"))
