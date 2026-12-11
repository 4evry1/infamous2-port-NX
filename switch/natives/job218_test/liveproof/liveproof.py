"""liveproof.py -- machine-checked liveness of the volatile registers after the job-218 keyframe decoders return.

usage: liveproof.py <spu_recomp.c> [--targets 1B5F0,19A20] [--image module.bin] [--json out.json] [--icall-reads 3-79]

Claim checked.  W(F) = every register r2..r79 that the lifted function F (or anything it calls / tail-jumps to) may write.  A native replacement of F
leaves those registers at their entry value; the lifted F leaves whatever it computed.  The two final register files agree on every register that
is DEAD after F returns, i.e. is written before it is read on every path that follows the return.  For every call site of every target this script
computes the set LIVE_AFTER of registers that some path after the return reads before writing (whole-module, inter-procedural, context-insensitive,
may-analysis) and prints W & LIVE_AFTER.  The proof holds when that set is empty for every site (and for the union over all sites, RET_OUT).

Model (what is assumed; every assumption errs on the side of MORE live registers):
  * statement = one lifted C statement (liftparse.py).  Read = every ctx->gpr[N] on a right-hand side, condition or store operand.  Write =
    'ctx->gpr[N] = ...' (a lane write ctx->gpr[N]._uK[i] = ... does not kill).  Speculative float blocks: both paths are followed.
  * call = lifted call block: the callee's upward-exposed reads GEN(callee) are read; registers the callee writes on EVERY path (MUSTDEF) are killed;
    the rest pass through.  SPU_DIRECT = tail jump.  SPU_RET = return: live-out = RET_OUT(function) = union over all call sites (and tail-jumping
    predecessors) of what is live after the call.
  * `bi $reg` that is not SPU_RET (ijmp): constant (ila C) -> jump to function C / local label C; return address reloaded from the stack frame -> return;
    anything else UNKNOWN: reads --icall-reads and every function of IT may return into the live-after set.
  * icall (bisl through a register): reads the target register and --icall-reads (default r3..r79: nothing assumed about the callee); every function of
    IT (function pointers found in the module image / as immediates) may return into our continuation.
"""
import sys, json, argparse, collections, os, re, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from liftparse import parse_module

ALL = (1 << 128) - 1


def bits(s):
    m = 0
    for r in s:
        m |= 1 << r
    return m


def regs(m):
    return [r for r in range(128) if m >> r & 1]


def rng(a, b):
    return bits(range(a, b + 1))


R_VOL = rng(2, 79)


def image_words(binpath, base=0x4000):
    if not binpath:
        return None
    b = open(binpath, "rb").read()
    return lambda addr: (struct.unpack(">I", b[addr - base:addr - base + 4])[0] if base <= addr <= base + len(b) - 4 else None)


def jtable_targets(M, f, img):
    """jump tables: an `ila C` of the function whose image words C+4k are offsets that, added to C, give function starts / local labels"""
    if img is None:
        return None
    cands = set()
    for nd in f.nodes:
        for m in re.finditer(r"spu_ila\((0x[0-9A-Fa-f]+|\d+)\)", nd.text):
            c = int(m.group(1), 0)
            if 0x4000 <= c < 0x1EA00 and c % 4 == 0:
                cands.add(c)
    best = {}
    for c in sorted(cands):
        tg = []
        for k in range(64):
            w = img(c + 4 * k)
            if w is None or w > 0x20000:
                break
            t = (c + w) & 0xFFFFFFFF
            if t in M.funcs or ("loc_%08X" % t) in f.labels:
                tg.append(t)
            else:
                break
        if len(tg) >= 2:
            best[c] = tg
    return best


def ijmp_resolve(M, img=None):
    """for every indirect jump node (f, i): ('stack-return',) | ('func', addr) | ('label', name) | ('unknown', why)"""
    out = {}
    for a, f in M.funcs.items():
        n = len(f.nodes)
        preds = [[] for _ in range(n)]
        for i, nd in enumerate(f.nodes):
            for s in nd.succ:
                if s < n:
                    preds[s].append(i)
        for i, nd in enumerate(f.nodes):
            if nd.kind != "ijmp":
                continue
            reg, j = None, i - 1
            while j >= 0 and j >= i - 6:
                m = re.match(r"^ctx->pc = ctx->gpr\[(\d+)\]", f.nodes[j].text)
                if m:
                    reg = int(m.group(1))
                    break
                j -= 1
            if reg is None:
                out[(a, i)] = ("unknown", "no pc statement")
                continue
            defs_found, entry_reached, seen = set(), (j == 0), set()
            st = list(preds[j])
            while st:
                k = st.pop()
                if k in seen:
                    continue
                seen.add(k)
                nk = f.nodes[k]
                if reg in nk.defs:
                    defs_found.add(nk.text)
                    continue
                if reg in nk.pdefs:
                    defs_found.add("PARTIAL " + nk.text)
                    continue
                if nk.kind == "call":
                    defs_found.add("CALL")
                    continue
                if k == 0:
                    entry_reached = True
                st.extend(preds[k])
            if not defs_found or entry_reached:
                if reg == 2 and not defs_found:
                    out[(a, i)] = ("pic-skip",)       # bihz/bihnz $2 with the link register of the PC-relative idiom: the branch target is the next instruction
                else:
                    out[(a, i)] = ("unknown", "r%d from entry/none: %s" % (reg, sorted(defs_found)[:2]))
                continue
            aiskip = re.compile(r"^ctx->gpr\[%d\] = spu_ai\(ctx->gpr\[%d\], 8\)$" % (reg, reg))
            if len(defs_found) == 1 and aiskip.match(next(iter(defs_found))) and i + 1 < n:
                out[(a, i)] = ("pic-skip",)       # r = r + 8; bi r : jumps to the instruction after the bi (PC-relative idiom): the next statements of the text
                continue
            stack = re.compile(r"^ctx->gpr\[%d\] = spu_ls_read128\(ctx, ctx->gpr\[1\]\._u32\[0\] \+ 0x[0-9A-Fa-f]+\)$" % reg)
            const = re.compile(r"^ctx->gpr\[%d\] = spu_ila\((0x[0-9A-Fa-f]+|\d+)\)$" % reg)
            if all(stack.match(d) for d in defs_found):
                out[(a, i)] = ("stack-return",)
            elif len(defs_found) == 1 and const.match(next(iter(defs_found))):
                c = int(const.match(next(iter(defs_found))).group(1), 0)
                if c in M.funcs:
                    out[(a, i)] = ("func", c)
                elif ("loc_%08X" % c) in f.labels:
                    out[(a, i)] = ("label", "loc_%08X" % c)
                else:
                    out[(a, i)] = ("unknown", "constant 0x%X is no function start / local label" % c)
            else:
                jt = jtable_targets(M, f, img) if any(d.startswith("ctx->gpr[%d] = spu_a(" % reg) for d in defs_found) else None
                if jt:
                    tg = sorted({t for v in jt.values() for t in v})
                    out[(a, i)] = ("jtable", tg)
                else:
                    out[(a, i)] = ("unknown", "r%d from %s" % (reg, sorted(defs_found)[:2]))
    return out


def address_taken(M, binpath, base=0x4000, ijr=None):
    """IT = functions whose entry address may be used as a function pointer: an aligned big-endian word of the module image, or the immediate of an
    il/ila/ilhu/iohl/ai/ori statement that is not the target of a call / jump of the very same function"""
    junk = min([u[0] for u in M.unclassified if u[2].startswith("spu_unsupported")] or [1 << 30])
    addrs = {a for a in M.funcs if a < junk}       # the code ends at the first undecodable word: what follows is the constant pool (decoded linearly by the lifter)
    IT, why = set(), {}
    if binpath:
        b = open(binpath, "rb").read()
        for off in range(0, len(b) - 3, 4):
            v = struct.unpack(">I", b[off:off + 4])[0]
            if v in addrs and v % 4 == 0:
                IT.add(v)
                why.setdefault(v, "image word @0x%X" % (base + off))
    pat = re.compile(r"spu_(?:ila|il|ilhu|iohl|ilh|ai|ori)\((?:[^()]*?,\s*)?(0x[0-9A-Fa-f]+|-?\d+)\)")
    for a, f in M.funcs.items():
        tgts = {nd.target for nd in f.nodes if nd.kind in ("tail", "call")}
        if ijr:
            tgts |= {v[1] for (fa, i), v in ijr.items() if fa == a and v[0] == "func"}
            for (fa, i), v in ijr.items():
                if fa == a and v[0] == "jtable":
                    tgts |= set(v[1])
        for nd in f.nodes:
            for m in pat.finditer(nd.text):
                try:
                    v = int(m.group(1), 0)
                except ValueError:
                    continue
                if v in addrs and v % 4 == 0 and v not in tgts:
                    IT.add(v)
                    why.setdefault(v, "immediate in %08X line %d" % (a, nd.line))
    return IT, why


class Analysis:
    def __init__(self, M, icall_reads, IT, ijr, env_roots=None, it_mode="IT", nokill=()):
        self.M, self.icall_reads, self.IT, self.eff, self.it_mode = M, icall_reads, set(IT), ijr, it_mode
        F = M.funcs
        self.nokill = set(nokill)
        self.MD = {a: (0 if a in self.nokill else ALL) for a in F}
        self.GEN = {a: 0 for a in F}
        self.RET = {a: 0 for a in F}
        self.LIVE = {a: [0] * len(f.nodes) for a, f in F.items()}
        self._tmp = {a: [0] * len(f.nodes) for a, f in F.items()}
        for a, r in (env_roots or {}).items():
            self.RET[a] |= r
        self.mustdef()
        self.run("gen")
        self.run("live")

    def succs(self, a, i, nd):
        out = list(nd.succ)
        if nd.kind == "ijmp":
            r = self.eff.get((a, i))
            if r and r[0] == "label":
                out.append(self.M.funcs[a].labels[r[1]])
            if r and r[0] == "pic-skip":
                out.append(i + 1)
            if r and r[0] == "jtable":
                for t in r[1]:
                    lb = "loc_%08X" % t
                    if t not in self.M.funcs and lb in self.M.funcs[a].labels:
                        out.append(self.M.funcs[a].labels[lb])
        return out

    def unk_reads(self):
        """registers an unknown (function-pointer) callee may read: --icall-reads (pessimistic) or the union of GEN over the candidate set IT"""
        if self.it_mode == "pess":
            return self.icall_reads
        r = 0
        for t in self.IT:
            r |= self.GEN[t]
        return r | 1

    def mustdef(self):
        F, MD = self.M.funcs, self.MD
        changed = True
        while changed:
            changed = False
            for a, f in F.items():
                n = len(f.nodes)
                if not n or a in self.nokill:
                    continue
                IN = [ALL] * n
                IN[0] = 0
                work, inq = collections.deque([0]), {0}
                rets, seen_ret = ALL, False
                while work:
                    i = work.popleft()
                    inq.discard(i)
                    nd = f.nodes[i]
                    out = IN[i] | bits(nd.defs)
                    k = nd.kind
                    if k == "call":
                        out |= MD.get(nd.target, 0)
                    if k in ("ret", "halt"):
                        rets &= out
                        seen_ret = True
                    elif k == "tail":
                        rets &= out | MD.get(nd.target, 0)
                        seen_ret = True
                    elif k == "ijmp":
                        r = self.eff.get((a, i), ("unknown",))
                        if r[0] == "func":
                            rets &= out | MD.get(r[1], 0)
                            seen_ret = True
                        elif r[0] not in ("label", "pic-skip"):
                            rets &= out
                            seen_ret = True
                    for s in self.succs(a, i, nd):
                        if s >= n:
                            continue
                        new = IN[s] & out
                        if new != IN[s]:
                            IN[s] = new
                            if s not in inq:
                                work.append(s)
                                inq.add(s)
                new_md = (rets if seen_ret else ALL) & MD[a]
                if new_md != MD[a]:
                    MD[a] = new_md
                    changed = True

    def transfer(self, a, i, nd, out, live):
        MD, GEN, RET, F = self.MD, self.GEN, self.RET, self.M.funcs
        k = nd.kind
        u, d = bits(nd.uses), bits(nd.defs)
        if k in ("stmt", "cond", "goto"):
            return u | (out & ~d)
        if k == "call":
            t = nd.target
            if t not in F:
                return ALL
            if live and RET[t] | out != RET[t]:
                RET[t] |= out
                self.changed = True
            return GEN[t] | (out & ~MD[t])
        if k == "icall":
            if live:
                for t in self.IT:
                    if RET[t] | out != RET[t]:
                        RET[t] |= out
                        self.changed = True
            return u | self.unk_reads() | out
        ra = RET[a] if live else 0
        if k == "tail":
            t = nd.target
            if t not in F:
                return ALL
            if live and RET[t] | ra != RET[t]:
                RET[t] |= ra
                self.changed = True
            return GEN[t] | (ra & ~MD[t])
        if k in ("ret", "halt"):
            return ra | 1 | u
        if k == "ijmp":
            r = self.eff.get((a, i), ("unknown",))
            if r[0] == "stack-return":
                return ra | 1 | u
            if r[0] == "func":
                t = r[1]
                if live and RET[t] | ra != RET[t]:
                    RET[t] |= ra
                    self.changed = True
                return u | GEN[t] | (ra & ~MD[t])
            if r[0] in ("label", "pic-skip"):
                return u | out
            if r[0] == "jtable":
                ft = [t for t in r[1] if t in F]
                if live:
                    for t in ft:
                        if RET[t] | ra != RET[t]:
                            RET[t] |= ra
                            self.changed = True
                kill = ALL
                rd = 0
                for t in ft:
                    kill &= MD[t]
                    rd |= GEN[t]
                if not ft:
                    kill = 0
                return u | out | rd | (ra & ~kill if ft else 0)
            if live:
                for t in self.IT:
                    if RET[t] | ra != RET[t]:
                        RET[t] |= ra
                        self.changed = True
            return u | self.unk_reads() | ra | 1
        return ALL

    def run(self, ctx):
        F = self.M.funcs
        live = ctx == "live"
        self.changed = True
        while self.changed:
            self.changed = False
            for a, f in F.items():
                n = len(f.nodes)
                LI = self.LIVE[a] if live else self._tmp[a]
                for i in range(n - 1, -1, -1):
                    nd = f.nodes[i]
                    out = 0
                    for s in self.succs(a, i, nd):
                        if s < n:
                            out |= LI[s]
                    new = self.transfer(a, i, nd, out, live)
                    if new != LI[i]:
                        LI[i] = new
                        self.changed = True
                if not live and n and LI[0] != self.GEN[a]:
                    self.GEN[a] = LI[0]
                    self.changed = True


def r0_audit(M):
    """every write of the link register r0 must be 'spu_link(..)' (a call) or a reload from the stack frame: otherwise a function could return somewhere
    other than the instruction after its call and the call-continuation model would be wrong"""
    ok = re.compile(r"^ctx->gpr\[0\] = (spu_a\(L0_\d+, ctx->gpr\[126\]\)|spu_link\(0x[0-9A-Fa-f]+\)|spu_ls_read128\(ctx, ctx->gpr\[1\]\._u32\[0\] \+ -?0x[0-9A-Fa-f]+\))$")
    bad = []
    for a, f in M.funcs.items():
        for nd in f.nodes:
            if 0 in nd.defs or 0 in nd.pdefs:
                if not ok.match(nd.text):
                    bad.append((a, nd.line, nd.text[:100]))
    return bad


def written_set(M, addr):
    seen, st, W = set(), [addr], 0
    while st:
        a = st.pop()
        if a in seen or a not in M.funcs:
            continue
        seen.add(a)
        for n in M.funcs[a].nodes:
            W |= bits(n.defs | n.pdefs)
            if n.kind in ("call", "tail") and n.target is not None:
                st.append(n.target)
    return W, seen


def env_after_job(pm_src, cont_addr):
    """registers of r2..r79 the policy module may read after the job returns to its continuation <cont_addr> (0x3218): upward-exposed reads of that
    function, computed with the same engine (the PM's own indirect jumps are modelled like the job's: every address-taken function)"""
    PM = parse_module(pm_src)
    ijr = ijmp_resolve(PM, None)
    IT, _ = address_taken(PM, None, ijr=ijr)
    AP = Analysis(PM, rng(3, 79), IT, ijr, it_mode="pess")
    live = 0
    sites = []
    for fa, f in PM.funcs.items():
        for i, nd in enumerate(f.nodes):
            if nd.kind == "icall" and i + 1 < len(f.nodes) and ("spu_drain_call(ctx, 0x%X)" % cont_addr) in f.nodes[i + 1].text:
                live |= AP.LIVE[fa][i + 1]
                sites.append((fa, nd.line))
    return live, AP, PM, sites


def build(src, image, icall_reads="3-79", quiet=True, it_mode="IT", env_roots=None, nokill=()):
    M = parse_module(src)
    allow = ("spu_unsupported", "spu_arch_fence")
    bad = [u for u in M.unclassified if not any(u[2].startswith(x) for x in allow)]
    lo, hi = icall_reads.split("-")
    ijr = ijmp_resolve(M, image_words(image))
    IT, itwhy = address_taken(M, image, ijr=ijr)
    A = Analysis(M, rng(int(lo), int(hi)), IT, ijr, env_roots=env_roots, it_mode=it_mode, nokill=nokill)
    return M, A, ijr, IT, bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("--targets", default="1B5F0,19A20")
    ap.add_argument("--icall-reads", default="3-79")
    ap.add_argument("--json", default=None)
    ap.add_argument("--image", default=None)
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--it-mode", default="IT", choices=["IT", "pess"])
    ap.add_argument("--nokill", default="", help="comma list of function addresses whose must-written registers are NOT assumed rewritten at their calls (functions that a native replaces: the native need not write what the lifted code writes)")
    ap.add_argument("--env-pm", default=None, help="policy-module lifted source: what it reads after the job returns (continuation --env-cont)")
    ap.add_argument("--env-cont", default="3218")
    ap.add_argument("--job-entry", default="13E70")
    a = ap.parse_args()
    env_roots = None
    if a.env_pm:
        envg, AP, PM, psites = env_after_job(a.env_pm, int(a.env_cont, 16))
        print("environment: policy-module call sites of the job (link 0x%s): %s" % (a.env_cont, ["%X line %d" % x for x in psites]))
        print("  what the policy module reads after the job returns (live after the call): r2..r79 %s ; all %s" % (regs(envg & R_VOL), regs(envg)))
        env_roots = {int(a.job_entry, 16): envg}
    M, A, ijr, IT, bad = build(a.src, a.image, a.icall_reads, it_mode=a.it_mode, env_roots=env_roots, nokill=[int(x, 16) for x in a.nokill.split(",") if x])
    print("functions %d, unclassified statements %d (not on the allow-list: %d)" % (len(M.funcs), len(M.unclassified), len(bad)))
    for u in bad:
        print("  UNCLASSIFIED %08X line %d: %s" % u)
    r0bad = r0_audit(M)
    print("r0 audit: %d writes of the link register that are neither spu_link(..) nor a stack reload%s" % (len(r0bad), "" if not r0bad else ": %s" % r0bad[:3]))
    ok0 = not r0bad
    cls = collections.Counter(v[0] for v in ijr.values())
    print("indirect jumps %d: %s; indirect-call/jump candidate functions IT: %d" % (len(ijr), dict(cls), len(IT)))
    if not a.quiet:
        for (f, i), v in sorted(ijr.items()):
            if v[0] == "unknown":
                print("   unknown ijmp %08X node %d (line %d): %s" % (f, i, M.funcs[f].nodes[i].line, v[1]))
    out = {"icall_reads": a.icall_reads, "IT": sorted(IT), "unclassified": len(bad), "targets": {}}
    ok = not bad and ok0
    for t in a.targets.split(","):
        T = int(t, 16)
        W, reach = written_set(M, T)
        W &= R_VOL
        print("== target 0x%X: W = %d registers of r2..r79 (%d functions reached): %s" % (T, len(regs(W)), len(reach), regs(W)))
        sites = []
        for fa, f in M.funcs.items():
            for i, nd in enumerate(f.nodes):
                if nd.kind in ("call", "tail") and nd.target == T:
                    after = (A.LIVE[fa][i + 1] if i + 1 < len(f.nodes) else 0) if nd.kind == "call" else A.RET[fa]
                    live = after & R_VOL
                    sites.append({"func": "%08X" % fa, "line": nd.line, "kind": nd.kind, "live_after": regs(live), "W_and_live": regs(live & W)})
                    print("  site %-4s %08X line %d: live after = %s ; W & live = %s" % (nd.kind, fa, nd.line, regs(live), regs(live & W)))
                    ok &= not (live & W)
        ro = A.RET[T] & R_VOL
        print("  RET_OUT (union of live-after over the call sites) = %s ; W & RET_OUT = %s" % (regs(ro), regs(ro & W)))
        ok &= not (ro & W)
        out["targets"]["%X" % T] = {"W": regs(W), "sites": sites, "RET_OUT": regs(ro), "W_and_RET_OUT": regs(ro & W)}
    print("RESULT:", "PROVED (every register the decoders may write is dead after every return)" if ok else "NOT PROVED")
    out["proved"] = bool(ok)
    if a.json:
        json.dump(out, open(a.json, "w"), indent=1)
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
