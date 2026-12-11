#!/usr/bin/env python3
"""gen223k.py -- generate the native of one lifted SPU function of the Edge Geometry job (image 223, jobmod_d0d15ec83992_ea2a0) from the lifted C text.
(Adapted from switch/natives/enemy/gen217k.py of the job-217 work; additions: conditional returns, tail jumps, no PRNG model, a per-function
constant-pool list taken from pool223.py, per-function entry gate names.)

    python -I gen223k.py <lifted spu_recomp.c> <entry hex> <out.inc> [--check] [--no-fold] [--no-defer] [--no-probe-hooks]

    --check     generate to a temporary file and compare with <out.inc> (exit 1 when the committed text is stale: the lifted functions it was made from changed)
    --no-fold   no constant folding (and no deferred flush): the same statements on local registers, every operation the lifted helper
    --no-defer  fold constants but flush every float result at once, as the lifted code does
    --no-probe-hooks  leave out the three PS3_EDGE_PROBE hook calls and their fallback macros that entry 5740 otherwise carries (natives/spu/edge223_probe.h);
                the generation stops when an anchor of a hook is not found exactly once, so a regeneration cannot silently drop the probe

What a generated function is. The body of a lifted function is a list of statements on ctx->gpr[n] (the 128 registers, in memory).
The generated native is the same statements in the same order (every SPU operation is the lifted code's own helper, or a folded form
proved equal to it, see the passes below) on LOCAL copies of the registers: the registers the function reads before it writes them are
loaded from the context once at the entry, the ones the ABI lets a caller see (r0, r1, r3, r80..r127) are stored back once at the exit.
Local-store accesses, their order and their addresses are the lifted code's. Every lifted callee is pasted in at its call sites (its
statements on the same registers; its SPU_RET is a jump to the statement after the call), except the random number generator 0x9A78,
which is the model of job217_native.c.
Passes: 1 parse and inline (gen223k.py); 2 liveness (what the entry loads, what the exit stores, the PRNG call sites' dead registers);
3 constants (fold223.py): il/ila/ilhu/iohl/fsmbi and the insert masks cwd/cbd/chd are known values, a register's word 0 modulo 16 is
known where an ENTRY ASSUMPTION says so (r1, r3 ... are quadword aligned: the native checks that at its entry and declines otherwise),
so shufb with such a control, rotqby by such an amount and cwd of such an address become constant permutes; the stores are classified
(base + offset checked once at the entry against the constant pool, or guarded at run time); 4 the deferred flush of float results
(dflow223.py); 5 emission. The output is deterministic (--check).
"""
import os
import re
import sys
import collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

MOD = "jobmod_d0d15ec83992_ea2a0"
RETREAD = {0, 1, 3} | set(range(80, 128))
USED = set()                      # the lifted functions whose text the generated code is made from (for the source hash)
CALLOUT = set()                   # callees that are never pasted in: called as lifted functions (the registers they read are stored first, the ones they may write and
                                  # the code after the call reads are reloaded)
INLINE_MAX = 4000                 # a callee with more nodes than this is not pasted in (it is called out)
NOINLINE = CALLOUT


PROBE_HOOK_ENTRY = "5740"
PROBE_BEGIN_TARGET = "loc_000058B0"   # the segment's DMA wait: its conditional jump back is followed by the begin hook
PROBE_BLEND_TARGET = "loc_000059A8"   # the jump past the 0x41F8 blend-shape call: its fall-through is the blend segment
PROBE_BEGIN_CALL = "    edge_probe_segment_begin(ctx, R[85]._u32[0], R[82]._u32[0], R[81]._u32[0], R[84]._u32[0]);"
PROBE_BLEND_CALL = "    edge_probe_note_blend();"
PROBE_END_CALL = "    edge_probe_segment_end();"
PROBE_FALLBACK_MACROS = [
    "#ifndef EDGE223_PROBE_H",
    "#define edge_probe_segment_begin(...) ((void)0)",
    "#define edge_probe_note_blend() ((void)0)",
    "#define edge_probe_segment_end() ((void)0)",
    "#endif",
]


class Unsupported(Exception):
    """a statement form the generator does not model (a function that has one is called out, or the generation stops if it is the entry)"""


import lv223


def split_args(s):
    out, depth, cur = [], 0, ""
    for ch in s:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur.strip()); cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


def is_terminal(s):
    if re.match(r"^goto loc_[0-9A-F]+;$", s):
        return True
    if s == "SPU_RET(ctx);" or s.startswith("SPU_RET_REG("):
        return True
    if s.startswith("{ SPU_DIRECT("):
        return True
    if s.startswith("ctx->stop_code = ") and "spu_stop" in s:
        return True
    if re.match(r"^(ctx->int_enable = \d; )?ctx->pc = ", s) and s.endswith("return;"):     # an unconditional indirect branch (the const-bi form too)
        return True
    return False


def prune(lines):
    """the statements reachable from the first one (the lifter's function text can carry code of the next function after a return)"""
    n = len(lines)
    lab = {}
    for i, l in enumerate(lines):
        m = re.match(r"^\s*(loc_[0-9A-F]+):", l)
        if m:
            lab[m.group(1)] = i
    seen, todo = set(), [0]
    while todo:
        i = todo.pop()
        while 0 <= i < n and i not in seen:
            seen.add(i)
            s = lines[i].strip()
            for m in re.finditer(r"goto (loc_[0-9A-F]+);", s):
                if m.group(1) in lab:
                    todo.append(lab[m.group(1)])
            if is_terminal(s):
                break
            i += 1
    return [lines[i] for i in sorted(seen)]


def read_functions(path):
    pat = re.compile(r"^void %s_spu_func_([0-9A-F]{8})\(spu_context\* ctx\) \{$" % MOD)
    lines = open(path, errors="replace").read().split("\n")
    out, cur = {}, None
    for l in lines:
        m = pat.match(l)
        if m:
            cur = m.group(1).lstrip("0").upper() or "0"
            out[cur] = []
            continue
        if cur is None:
            continue
        if l == "}":
            cur = None
        else:
            out[cur].append(l)
    return out


NAME = re.compile(r"ctx->gpr\[(\d+)\]|\b(L\d+_\d+)\b|\b(_n\d+)\b")


def norm_names(s, pref):
    """ctx->gpr[n] -> r<n>; L.._.. -> <pref>L.._..; _nK stays"""
    def f(m):
        if m.group(1) is not None:
            return "r" + m.group(1)
        if m.group(2) is not None:
            return pref + m.group(2)
        return m.group(3)
    return NAME.sub(f, s)


class Node:
    def __init__(self, kind, **kw):
        self.kind = kind
        self.dst = None
        self.op = None
        self.args = []
        self.addr = None      # for ld/st: the address expression text (normalized names)
        self.text = ""
        self.label = None
        self.target = None
        self.cond = None
        self.n = None         # spec block number
        self.commits = []
        self.callee = None
        self.link = None
        self.__dict__.update(kw)

    def regs_read(self):
        out = set()
        for a in self.args + ([self.addr] if self.addr else []) + ([self.cond] if self.cond else []):
            for m in re.finditer(r"\b(r\d+|L\d+_\d+|\w*L\d+_\d+|_n\d+)\b", a):
                out.add(m.group(1))
        return out


NAMEREF = re.compile(r"\b(r\d+|[A-Za-z0-9_]*L\d+_\d+|_n\d+)\b")


def names_in(s):
    return set(NAMEREF.findall(s))


_PROBE = {}
_WHY = {}


def can_inline(callee, fns):
    """True when the callee's text (and what it tail-jumps to, and what it inlines) is made only of statements the generator models"""
    if callee in _PROBE:
        return _PROBE[callee]
    _PROBE[callee] = False                                  # (recursion: a function that reaches itself is not pasted in)
    ok = True
    try:
        scratch, ctr, tl, loc, nt = [], [0], [], set(), []
        cc = {"k": 0, "link": "0x0", "after": "p_ret"}
        parse_body(prune(fns[callee]), "p_", fns, 1, ctr, scratch, loc, "p_", False, nt, "p_ret", tl, cc)
        while tl:
            lab_, c2, pf, rt, cc2 = tl.pop(0)
            scratch.append(Node("label", label=lab_))
            parse_body(prune(fns[c2]), pf, fns, 1, ctr, scratch, loc, pf, False, nt, rt, tl, cc2)
        if len(scratch) > INLINE_MAX:
            ok = False
    except Unsupported as e:
        ok = False
        _WHY[callee] = str(e)
    _PROBE[callee] = ok
    return ok


def parse_body(lines, pref, fns, depth, counter, out_nodes, locals_, label_pref, is_entry, notes, ret_target=None, tails=None, cctx=None):
    """append the nodes of one function body (pref/label_pref: the inline copy's prefixes)"""
    i, n = 0, len(lines)
    spec = None
    while i < n:
        s = lines[i].strip()
        i += 1
        if not s or s.startswith("/* nop */") or s.startswith("/* branch hint"):
            continue
        if s.startswith("if (spu_native_entry(") or s.startswith("{ const int _ff = spu_native_entry("):
            continue                                       # the hook of the function itself: not part of its meaning
        m = re.match(r"^u128 (.*);$", s)
        if m:
            for nm in m.group(1).split(","):
                nm = nm.strip()
                locals_.add(nm if nm.startswith("_n") else pref + nm)
            continue
        m = re.match(r"^\{ spu_spec_acc _sa = SPU_SPEC_INIT\(\);\s*/\* speculative float run (\d+): (\d+) ops \*/$", s)
        if m:
            N = int(m.group(1))
            out_nodes.append(Node("spec_begin", n=N, label=label_pref))
            m2 = re.match(r"^if \(__builtin_expect\(spu_spec_fail\[(\d+)\] < g_spu_spec_cap, 1\)\) \{$", lines[i].strip())
            assert m2 and int(m2.group(1)) == N, "spec head %s" % lines[i]
            i += 1
            # fast statements up to the commit line
            fast = []
            while True:
                t = lines[i].strip(); i += 1
                mc = re.match(r"^if \(__builtin_expect\(SPU_SPEC_OK\(_sa\), 1\)\) (?:\{ ((?:ctx->gpr\[\d+\] = _n\d+; )*)goto spu_spec_done_(\d+); \}|goto spu_spec_done_(\d+);)$", t)
                if mc:
                    commits = re.findall(r"ctx->gpr\[(\d+)\] = (_n\d+);", mc.group(1) or "")
                    assert int(mc.group(2) or mc.group(3)) == N
                    break
                fast.append(t)
            t = lines[i].strip(); i += 1
            assert t == "if (spu_spec_fail[%d] < 255) spu_spec_fail[%d]++;" % (N, N), t
            t = lines[i].strip(); i += 1
            assert t == "}", t
            sub = []
            parse_body(fast, pref, fns, depth, counter, sub, locals_, label_pref, False, notes, ret_target, tails, cctx)
            for nd in sub:
                assert nd.kind in ("asg", "st", "decl"), "control flow inside a speculative fast path: %s" % nd.kind
            out_nodes.extend(sub)
            out_nodes.append(Node("spec_commit", n=N, commits=[("r%s" % a, b) for a, b in commits], label=label_pref))
            # lean statements up to spu_spec_done_N:; }
            lean = []
            while True:
                t = lines[i].strip(); i += 1
                if t == "spu_spec_done_%d:; }" % N:
                    break
                lean.append(t)
            sub = []
            parse_body(lean, pref, fns, depth, counter, sub, locals_, label_pref, False, notes, ret_target, tails, cctx)
            for nd in sub:
                assert nd.kind in ("asg", "st", "decl"), "control flow inside a speculative lean path: %s" % nd.kind
            out_nodes.append(Node("spec_fail", n=N, label=label_pref))
            out_nodes.extend(sub)
            out_nodes.append(Node("spec_end", n=N, label=label_pref))
            continue
        m = re.match(r"^(loc_[0-9A-F]+):$", s)
        if m:
            out_nodes.append(Node("label", label=label_pref + m.group(1)))
            continue
        m = re.match(r"^goto (loc_[0-9A-F]+);$", s)
        if m:
            out_nodes.append(Node("goto", target=label_pref + m.group(1)))
            continue
        m = re.match(r"^if \((ctx->gpr\[\d+\]\._u(?:8|16|32)\[\d\] (?:==|!=) 0)\) goto (loc_[0-9A-F]+);$", s)
        if m:
            out_nodes.append(Node("cgoto", cond=norm_names(m.group(1), pref), target=label_pref + m.group(2)))
            continue
        m = re.match(r"^if \((ctx->gpr\[\d+\]\._u(?:8|16|32)\[\d\] (?:==|!=) 0)\) \{ SPU_RET\(ctx\); \}$", s)
        if m:                                              # a conditional return
            out_nodes.append(Node("cret", cond=norm_names(m.group(1), pref), target=ret_target))
            continue
        if s == "SPU_RET(ctx);":
            out_nodes.append(Node("ret", target=ret_target))
            continue
        m = re.match(r"^(?:if \((ctx->gpr\[\d+\]\._u(?:8|16|32)\[\d\] (?:==|!=) 0)\) )?\{ SPU_DIRECT\(ctx, 0x[0-9A-F]+, %s_spu_func_([0-9A-F]{8})\); \}$" % MOD, s)
        if m:                                              # a tail jump into another lifted function: its text is pasted in, its returns are ours
            callee = m.group(2).lstrip("0").upper()
            USED.add(callee)
            if callee not in fns or callee in NOINLINE:
                raise Unsupported("tail jump to 0x%s: not available for pasting" % callee)
            counter[0] += 1
            k = counter[0]
            lab = "t%d_start" % k
            tails.append((lab, callee, "t%d_" % k, ret_target, cctx))
            notes.append("tail jump to 0x%s pasted in as copy t%d" % (callee, k))
            if m.group(1):
                out_nodes.append(Node("cgoto", cond=norm_names(m.group(1), pref), target=lab))
            else:
                out_nodes.append(Node("goto", target=lab))
            continue
        m = re.match(r"^ctx->gpr\[0\] = spu_link\((0x[0-9A-F]+)\); \{ int32_t _si = \(int32_t\)ctx->image_id; ctx->host_depth\+\+; "
                     r"%s_spu_func_([0-9A-F]{8})\(ctx\); spu_drain_call\(ctx, 0x[0-9A-F]+\); ctx->host_depth--; spu_img_restore\(ctx, _si\); \}$" % MOD, s)
        if m:
            link = m.group(1)
            callee = m.group(2).lstrip("0").upper()
            USED.add(callee)
            out_nodes.append(Node("asg", dst="r0", op="spu_link", args=[link], text=""))
            if callee not in fns:
                raise Unsupported("call to 0x%s: no such function in the module" % callee)
            counter[0] += 1
            k = counter[0]
            if callee in CALLOUT or not can_inline(callee, fns):
                out_nodes.append(Node("callout", callee=callee, link=link, k=k))
                notes.append("call 0x%s called out (c%d)" % (callee, k))
                continue
            ncx = {"k": k, "link": link, "after": "c%d_ret" % k}
            nstart = len(out_nodes)
            out_nodes.append(Node("mark", k=k))
            parse_body(prune(fns[callee]), "c%d_" % k, fns, depth + 1, counter, out_nodes, locals_, "c%d_" % k, False, notes, "c%d_ret" % k, tails, ncx)
            out_nodes.append(Node("label", label="c%d_ret" % k))
            notes.append("call 0x%s inlined as copy c%d (%d nodes)" % (callee, k, len(out_nodes) - nstart))
            continue
        m = re.match(r"^ctx->int_enable = (\d); ctx->pc = ctx->gpr\[(\d+)\]\._u32\[0\]; if \(__builtin_expect\(ctx->pc == 0x([0-9A-F]+)u && SPU_CONST_BI_OK\(ctx, 0x([0-9A-F]+)u\), 1\)\) goto (loc_[0-9A-F]+); "
                     r"g_spu_trampoline_fn = spu_indirect_branch; return;$", s)
        if m:                                              # a constant branch-indirect (bid / bie): the interrupt window around a channel sequence
            X = int(m.group(3), 16)
            if X != int(m.group(4), 16) or label_pref + "loc_%08X" % X != label_pref + m.group(5):
                raise Unsupported("const-bi with a different test address: %s" % s)
            if "%X" % X not in fns:
                raise Unsupported("const-bi target 0x%X has no lifted entry function" % X)
            out_nodes.append(Node("cbi", ien=int(m.group(1)), reg="r%s" % m.group(2), X=X, target=label_pref + m.group(5), cctx=cctx))
            continue
        m = re.match(r"^if \(\(int32_t\)(ctx->gpr\[\d+\])\._u32\[0\] == \(int32_t\)\((-?\d+)\)\) \{ extern void spu_halt\(spu_context\*\); (fprintf\(stderr, [^;]*\);) "
                     r"ctx->status = SPU_STATUS_STOPPED_BY_HALT; spu_halt\(ctx\); return; \}$", s)
        if m:                                              # heqi: halt the SPU when the register equals the immediate (an assertion of the job's own)
            out_nodes.append(Node("halt", reg=norm_names(m.group(1), pref), imm=int(m.group(2)), log=m.group(3), cctx=cctx))
            continue
        m = re.match(r"^spu_wrch\(ctx, (\w+), (ctx->gpr\[\d+\]|L\d+_\d+)\);$", s)
        if m:
            out_nodes.append(Node("wrch", ch=m.group(1), args=[norm_names(m.group(2), pref)]))
            continue
        if s == "spu_arch_fence();":
            out_nodes.append(Node("fence"))
            continue
        m = re.match(r"^spu_ls_write128\(ctx, (.*), (ctx->gpr\[\d+\]|L\d+_\d+|_n\d+)\);$", s)
        if m:
            out_nodes.append(Node("st", addr=norm_names(m.group(1), pref), args=[norm_names(m.group(2), pref)]))
            continue
        m = re.match(r"^(ctx->gpr\[\d+\]|L\d+_\d+|_n\d+) = (spu_[a-z0-9_]+)\((.*)\);$", s)
        if m:
            dst = norm_names(m.group(1), pref)
            op = m.group(2)
            if op == "spu_ls_read128":
                a = split_args(m.group(3))
                assert a[0] == "ctx"
                out_nodes.append(Node("asg", dst=dst, op=op, addr=norm_names(a[1], pref), args=[]))
            else:
                a = [norm_names(x, pref) for x in split_args(m.group(3))]
                out_nodes.append(Node("asg", dst=dst, op=op, args=a))
            continue
        m = re.match(r"^(ctx->gpr\[\d+\]) = (_n\d+);$", s)
        if m:
            out_nodes.append(Node("asg", dst=norm_names(m.group(1), pref), op="copy", args=[m.group(2)]))
            continue
        raise Unsupported("unhandled statement in %s: %s" % (label_pref or "entry", s))
    return out_nodes


def reads_writes(nd):
    """(reads, writes) of a node as sets of names"""
    r, w = set(), set()
    if nd.kind == "asg":
        for a in nd.args:
            r |= names_in(a)
        if nd.addr:
            r |= names_in(nd.addr)
        w.add(nd.dst)
    elif nd.kind == "st":
        r |= names_in(nd.addr)
        for a in nd.args:
            r |= names_in(a)
    elif nd.kind == "cgoto":
        r |= names_in(nd.cond)
    elif nd.kind == "cret":
        r |= names_in(nd.cond)
        if not nd.target:                                     # the entry function's own return reads what the ABI makes visible
            r |= {"r%d" % x for x in RETREAD}
    elif nd.kind == "ret":
        if not nd.target:
            r |= {"r%d" % x for x in RETREAD}
    elif nd.kind == "spec_commit":
        for d, s in nd.commits:
            r.add(s); w.add(d)
    elif nd.kind == "wrch":
        for a in nd.args:
            r |= names_in(a)
    elif nd.kind == "halt":
        r.add(nd.reg)
    elif nd.kind == "cbi":
        r.add(nd.reg)                                         # (+ what the bail-out hands to the lifted continuation: see liveness())
    return r, w


def build_cfg(nodes):
    lab = {}
    for i, nd in enumerate(nodes):
        if nd.kind == "label":
            lab[nd.label] = i
        if nd.kind == "spec_end":
            lab["%sspu_spec_done_%d" % (nd.label, nd.n)] = i
    succ = []
    for i, nd in enumerate(nodes):
        s = []
        if nd.kind == "goto":
            s.append(lab[nd.target])
        elif nd.kind == "cgoto":
            s.append(lab[nd.target]); s.append(i + 1)
        elif nd.kind == "cbi":
            s.append(lab[nd.target])                           # the const branch is taken in place
            if nd.cctx:                                        # a bail-out inside a pasted-in call: the lifted continuation completes the callee, the native goes on after the call
                s.append(lab[nd.cctx["after"]])
        elif nd.kind == "cret":
            if nd.target:
                s.append(lab[nd.target])
            s.append(i + 1)
        elif nd.kind == "ret":
            if nd.target:
                s.append(lab[nd.target])
        elif nd.kind == "spec_commit":
            s.append(lab["%sspu_spec_done_%d" % (nd.label, nd.n)]); s.append(i + 1)
        elif i + 1 < len(nodes):
            s.append(i + 1)
        succ.append(s)
    return lab, succ


def setof(regs):
    return {"r%d" % x for x in regs}


def liveness(nodes, succ, lab):
    """backward liveness over the node graph. A call-out reads what its callee reads before writing and kills nothing (the callee may or may not write what
    it may write); a bail-out (cbi) reads what the lifted continuation of its target reads, and, inside a pasted-in call, what the code after the call needs of
    what the continuation may write. Returns (live_in, per-node (reads, writes))."""
    n = len(nodes)
    live_in = [set() for _ in range(n)]
    rw = [reads_writes(nd) for nd in nodes]
    for nd in nodes:
        if nd.kind == "callout":
            nd.rc = setof(lv223.entry_reads(nd.callee))
            nd.wc = setof(lv223.may_write(nd.callee))
        elif nd.kind == "cbi":
            nd.rcY = setof(lv223.entry_reads("%X" % nd.X))
            if not nd.cctx:                                # the function ends inside the lifted continuation: what the caller reads of the return must be in the context
                nd.rcY |= setof(RETREAD - ({0, 1, 3} | set(range(80, 128))))
            nd.rc = {nd.reg} | nd.rcY
            nd.wc = setof(lv223.may_write("%X" % nd.X)) if nd.cctx else set()
    ch = True
    while ch:
        ch = False
        for i in range(n - 1, -1, -1):
            nd = nodes[i]
            out = set()
            for j in succ[i]:
                out |= live_in[j]
            r, w = rw[i]
            if nd.kind == "callout":
                new = out | nd.rc
            elif nd.kind == "cbi":
                new = out | nd.rc
                if nd.cctx:
                    new |= nd.wc & live_in[lab[nd.cctx["after"]]]
            else:
                new = (out - w) | r
            if new != live_in[i]:
                live_in[i] = new
                ch = True
    return live_in, rw


def materialise(nodes, succ, lab, live_in):
    """per call-out / bail-out node: the registers stored before it (nd.store) and reloaded after it (nd.reload)"""
    for i, nd in enumerate(nodes):
        if nd.kind == "callout":
            out = set()
            for j in succ[i]:
                out |= live_in[j]
            nd.reload = sorted(nd.wc & out, key=lambda x: int(x[1:]))
            nd.store = sorted(nd.rc | (nd.wc & out), key=lambda x: int(x[1:]))
        elif nd.kind == "halt":
            out = set()
            for j in succ[i]:
                out |= live_in[j]
            nd.store = sorted(out | {nd.reg}, key=lambda x: int(x[1:]))
        elif nd.kind == "cbi":
            after = live_in[lab[nd.cctx["after"]]] if nd.cctx else set()
            nd.reload = sorted(nd.wc & after, key=lambda x: int(x[1:]))
            nd.store = sorted(nd.rcY | (nd.wc & after), key=lambda x: int(x[1:]))


def main():
    path, entry, out_path = sys.argv[1], sys.argv[2].upper().lstrip("0") or "0", sys.argv[3]
    check = "--check" in sys.argv
    final_path = out_path
    if check:
        out_path = out_path + ".check.tmp"
    fns = read_functions(path)
    notes = []
    nodes = []
    locals_ = set()
    counter = [0]
    tails = []
    lv223.load(path)
    for a in sys.argv[4:]:
        if a.startswith("--extra-ret="):                     # volatile registers a caller reads after the return (the call-site proof): matched exactly
            RETREAD.update(int(x) for x in a.split("=", 1)[1].split(",") if x)
        if a.startswith("--callout="):
            CALLOUT.update(x.upper().lstrip("0") for x in a.split("=", 1)[1].split(",") if x)
    try:
        parse_body(prune(fns[entry]), "", fns, 0, counter, nodes, locals_, "", True, notes, None, tails, None)
        while tails:                                        # the pasted-in targets of tail jumps, after the function's own text
            tl, callee, pf, rt, cc = tails.pop(0)
            nodes.append(Node("label", label=tl))
            parse_body(prune(fns[callee]), pf, fns, 1, counter, nodes, locals_, pf, False, notes, rt, tails, cc)
    except Unsupported as e:
        raise SystemExit("0x%s: %s" % (entry, e))
    lab, succ = build_cfg(nodes)
    live_in, rw = liveness(nodes, succ, lab)
    materialise(nodes, succ, lab, live_in)
    entry_live = live_in[0]
    written = set()
    for r, w in rw:
        written |= w
    import fold223 as F
    if "--no-pool" in sys.argv:
        F.USE_POOL = False
    import dflow223 as DF0
    DF0.RETREAD = sorted(RETREAD)
    fold = "--no-fold" not in sys.argv
    ins = F.absint(nodes, succ, lab) if fold else None
    flush_at = dsin = eflush = None
    if fold and "--no-defer" not in sys.argv:
        import dflow223 as DF
        flush_at, eflush, dsin = DF.run(nodes, succ, ins, live_in)
    import hashlib
    USED.add(entry)
    src_hash = hashlib.sha256("\n".join("\n".join(l for l in fns[a] if "spu_native_entry" not in l) for a in sorted(USED)).encode()).hexdigest()   # (a hook line is not part of the function)
    notes.append("source: sha256 of the text of lifted functions %s = %s" % (" ".join("0x" + a for a in sorted(USED)), src_hash))
    probe_hooks = entry == PROBE_HOOK_ENTRY and "--no-probe-hooks" not in sys.argv
    emit(nodes, succ, lab, entry, entry_live, written, locals_, out_path, notes, ins, fold, flush_at, dsin, eflush, probe_hooks)
    if check:
        new_t = open(out_path).read()
        os.remove(out_path)
        old_t = open(final_path).read() if os.path.exists(final_path) else ""
        print("%s: generated text %s the file %s" % (entry, "equals" if new_t == old_t else "DIFFERS from", final_path))
        sys.exit(0 if new_t == old_t else 1)
    for nline in notes:
        print(nline)
    print("%s: %d nodes, %d registers read at the entry, %d written" % (entry, len(nodes), len([x for x in entry_live if x.startswith("r")]), len([x for x in written if x.startswith("r")])))


RAWMAP = {"spu_fa_spec": "K_RAW_FA", "spu_fs_spec": "K_RAW_FS", "spu_fm_spec": "K_RAW_FM", "spu_fma_spec": "K_RAW_FMA", "spu_fms_spec": "K_RAW_FMS",
          "spu_fnms_spec": "K_RAW_FNMS"}


def keep4(d):
    """the lane-keep words of K_FL for a mask of raw lanes d: all ones where the lane is not flushed"""
    return ", ".join("0x%08XU" % (0 if (d >> j) & 1 else 0xFFFFFFFF) for j in range(4))


def cexpr(s):
    """normalized name text -> C: r<n> -> R[n] (with ._u32[..] suffixes left alone)"""
    return re.sub(r"\br(\d+)\b", r"R[\1]", s)


HEADER = r"""
#ifndef E223_K_HEADER_DONE            /* the helpers are shared by every generated kernel of the module (one .inc each) */
#define E223_K_HEADER_DONE
/* ---- helpers of the generated code (gen223k.py) ---- */
#define K_AI static inline __attribute__((always_inline))      /* (a helper left out of line passes a u128 in two general registers) */
typedef uint32_t kv4 __attribute__((vector_size(16)));
/* u128 <-> vector, as macros of statement expressions: every use stays attributed to its own line (the cost listing of the machine code) */
#define K_V(X) ({ const u128 _kx = (X); kv4 _kv; __builtin_memcpy(&_kv, &_kx, 16); _kv; })
#define K_U(V) ({ const kv4 _kv = (V); u128 _kx; __builtin_memcpy(&_kx, &_kv, 16); _kx; })
#define K128(a, b, c, d) K_U(((kv4){ (a), (b), (c), (d) }))
/* a shufb / rotqbyi whose control is a known constant of whole words: a lane shuffle (SPU word i = lane i of the host quad) */
#define K_SHW(A, B, i0, i1, i2, i3) K_U(__builtin_shufflevector(K_V(A), K_V(B), i0, i1, i2, i3))
#define K_SHWC(A, B, i0, i1, i2, i3, c0, c1, c2, c3, m0, m1, m2, m3) \
    K_U(__builtin_shufflevector(__builtin_shufflevector(K_V(A), K_V(B), i0, i1, i2, i3), (kv4){ (c0), (c1), (c2), (c3) }, \
                                (m0) ? 4 : 0, (m1) ? 5 : 1, (m2) ? 6 : 2, (m3) ? 7 : 3))
#define K_ROTW(A, q) K_U(__builtin_shufflevector(K_V(A), K_V(A), ((q) + 0) & 3, ((q) + 1) & 3, ((q) + 2) & 3, ((q) + 3) & 3))
/* the lanes of a quadword that hold a raw float result (see dflow223.py): a zero that carries a minus sign becomes +0, as the lifted code's
 * flush after every operation makes it; the lanes whose keep word is all ones are left as they are (data) */
#define K_FL(X, k0, k1, k2, k3) ({ const kv4 _fv = K_V(X); const kv4 _fe = _fv & (kv4){ 0x7F800000u, 0x7F800000u, 0x7F800000u, 0x7F800000u }; \
    const kv4 _fnz = (kv4)(_fe != (kv4){ 0, 0, 0, 0 }); K_U(_fv & (_fnz | (kv4){ (k0), (k1), (k2), (k3) })); })
/* the speculative float operations without the flush: the host operation (round toward zero, flush to zero) and the accumulator update of
 * the lifted code's spu_*_spec, nothing else. A -0 may come out of a zero result: dflow223.py flushes it where something can see it. */
#if SPU_A64_FPCR && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
#ifdef K_POISON     /* a test build: every zero result comes out as -0 (the worst case the dirty-lane analysis has to cover) */
#define K_RAW_RES(S) vorrq_u32((S), vandq_u32(vceqzq_u32(S), vdupq_n_u32(0x80000000u)))
#else
#define K_RAW_RES(S) (S)
#endif
#define K_RAW_OUT(S, acc) ({ const uint32x4_t _s = (S); *(acc) = vmaxq_u32(*(acc), vandq_u32(_s, vdupq_n_u32(0x7FFFFFFFu))); u128 _r; vst1q_u32(_r._u32, K_RAW_RES(_s)); _r; })
#define K_RAW_ADD(a, b, negb) ({ float32x4_t _x = vreinterpretq_f32_u32(vld1q_u32((a)._u32)); \
    const float32x4_t _y = vreinterpretq_f32_u32(veorq_u32(vld1q_u32((b)._u32), vdupq_n_u32(negb))); __asm__("" : "+w"(_x)); \
    vreinterpretq_u32_f32(vaddq_f32(_x, _y)); })
#define K_RAW_MUL(a, b) ({ float32x4_t _x = vreinterpretq_f32_u32(vld1q_u32((a)._u32)); __asm__("" : "+w"(_x)); \
    vreinterpretq_u32_f32(vmulq_f32(_x, vreinterpretq_f32_u32(vld1q_u32((b)._u32)))); })
#define K_RAW_FMA_(a, b, c, negp, negc) ({ float32x4_t _x = vreinterpretq_f32_u32(veorq_u32(vld1q_u32((a)._u32), vdupq_n_u32(negp))); \
    const float32x4_t _z = vreinterpretq_f32_u32(veorq_u32(vld1q_u32((c)._u32), vdupq_n_u32(negc))); __asm__("" : "+w"(_x)); \
    vreinterpretq_u32_f32(vfmaq_f32(_z, _x, vreinterpretq_f32_u32(vld1q_u32((b)._u32)))); })
#elif SPU_X86_SIMD && SPU_X64_MXCSR && !defined(SPU_FLOAT_RZ_CHECK)
#ifdef K_POISON
#define K_RAW_RES(S) _mm_or_si128((S), _mm_and_si128(_mm_cmpeq_epi32((S), _mm_setzero_si128()), _mm_set1_epi32((int)0x80000000u)))
#else
#define K_RAW_RES(S) (S)
#endif
#define K_RAW_OUT(S, acc) ({ const __m128i _s = (S); *(acc) = _mm_max_epu32(*(acc), _mm_and_si128(_s, _mm_set1_epi32(0x7FFFFFFF))); spu__xs(K_RAW_RES(_s)); })
#define K_RAW_ADD(a, b, negb) ({ __m128 _x = _mm_castsi128_ps(spu__xl(a)); \
    const __m128 _y = _mm_castsi128_ps(_mm_xor_si128(spu__xl(b), _mm_set1_epi32((int)(negb)))); __asm__("" : "+x"(_x)); _mm_castps_si128(_mm_add_ps(_x, _y)); })
#define K_RAW_MUL(a, b) ({ __m128 _x = _mm_castsi128_ps(spu__xl(a)); const __m128 _y = _mm_castsi128_ps(spu__xl(b)); __asm__("" : "+x"(_x)); \
    _mm_castps_si128(_mm_mul_ps(_x, _y)); })
#define K_RAW_FMA_(a, b, c, negp, negc) ({ __m128 _x = _mm_castsi128_ps(_mm_xor_si128(spu__xl(a), _mm_set1_epi32((int)(negp)))); \
    const __m128 _y = _mm_castsi128_ps(spu__xl(b)); \
    const __m128 _z = _mm_castsi128_ps(_mm_xor_si128(spu__xl(c), _mm_set1_epi32((int)(negc)))); __asm__("" : "+x"(_x)); \
    _mm_castps_si128(_mm_fmadd_ps(_x, _y, _z)); })
#else      /* a configuration without speculation (the per-op forms, which are exact): the same names over the lifted helpers */
#define K_RAW_FA(a, b, acc)        spu_fa_spec((a), (b), (acc))
#define K_RAW_FS(a, b, acc)        spu_fs_spec((a), (b), (acc))
#define K_RAW_FM(a, b, acc)        spu_fm_spec((a), (b), (acc))
#define K_RAW_FMA(a, b, c, acc)    spu_fma_spec((a), (b), (c), (acc))
#define K_RAW_FMS(a, b, c, acc)    spu_fms_spec((a), (b), (c), (acc))
#define K_RAW_FNMS(a, b, c, acc)   spu_fnms_spec((a), (b), (c), (acc))
#define K_RAW_NONE 1
#endif
#ifndef K_RAW_NONE
#define K_RAW_FA(a, b, acc)        K_RAW_OUT(K_RAW_ADD((a), (b), 0u), (acc))
#define K_RAW_FS(a, b, acc)        K_RAW_OUT(K_RAW_ADD((a), (b), 0x80000000u), (acc))
#define K_RAW_FM(a, b, acc)        K_RAW_OUT(K_RAW_MUL((a), (b)), (acc))
#define K_RAW_FMA(a, b, c, acc)    K_RAW_OUT(K_RAW_FMA_((a), (b), (c), 0u, 0u), (acc))
#define K_RAW_FMS(a, b, c, acc)    K_RAW_OUT(K_RAW_FMA_((a), (b), (c), 0u, 0x80000000u), (acc))
#define K_RAW_FNMS(a, b, c, acc)   K_RAW_OUT(K_RAW_FMA_((a), (b), (c), 0x80000000u, 0u), (acc))
#endif
#ifdef K_VERIFY
#include <stdlib.h>
#define K_VER_C(X, a, b, c, d, id) do { const u128 _x = (X); if (_x._u32[0] != (a) || _x._u32[1] != (b) || _x._u32[2] != (c) || _x._u32[3] != (d)) { \
    fprintf(stderr, "K_VERIFY: constant claim %s wrong: %08X %08X %08X %08X\n", id, _x._u32[0], _x._u32[1], _x._u32[2], _x._u32[3]); abort(); } } while (0)
#define K_VER_S(X, E, off, id) do { const u128 _x = (X); if (_x._u32[0] != (uint32_t)((E) + (uint32_t)(off))) { \
    fprintf(stderr, "K_VERIFY: base+offset claim %s wrong: %08X\n", id, _x._u32[0]); abort(); } } while (0)
#endif
#endif      /* E223_K_HEADER_DONE */
"""


def check_probe_hooks(lines, entry):
    """the generated text of entry 5740 carries each probe hook call and the fallback macro block exactly once (a lift that moved an anchor stops the generation)"""
    for call in (PROBE_BEGIN_CALL, PROBE_BLEND_CALL, PROBE_END_CALL):
        found = sum(1 for l in lines if l == call)
        if found != 1:
            raise SystemExit("0x%s: the probe hook %r is in the generated text %d times, expected once (the anchor %s / %s / nat_exit moved in the lift?)" %
                             (entry, call.strip(), found, PROBE_BEGIN_TARGET, PROBE_BLEND_TARGET))
    macros = sum(1 for l in lines if l == PROBE_FALLBACK_MACROS[0])
    if macros != 1:
        raise SystemExit("0x%s: the probe fallback macro block is in the generated text %d times, expected once" % (entry, macros))


def emit(nodes, succ, lab, entry, entry_live, written, locals_, out_path, notes, ins, fold, flush_at=None, dsin=None, eflush=None, probe_hooks=False):
    import fold223 as F
    flush_at = flush_at or [[] for _ in nodes]
    eflush = eflush or {}
    hook_after_jump_to = {PROBE_BEGIN_TARGET: PROBE_BEGIN_CALL, PROBE_BLEND_TARGET: PROBE_BLEND_CALL} if probe_hooks else {}
    L = []
    w = L.append
    regs_entry = sorted(int(x[1:]) for x in entry_live if x.startswith("r") and x[1:].isdigit())
    stores = sorted(r for r in (int(x[1:]) for x in written if x.startswith("r") and x[1:].isdigit()) if r in RETREAD)
    # ---- pass 1: the folds
    text = {}                       # node index -> replacement statement text
    deps_used = set()
    pool_used = False
    cnt = collections.Counter()
    for i, nd in enumerate(nodes):
        if nd.kind != "asg" or not fold:
            continue
        st = ins[i]
        op = nd.op

        def g(a):
            return st.get(a) if isinstance(a, str) and not re.match(r"^-?(0x[0-9A-Fa-f]+|\d+)$", a) else None
        d = cexpr(nd.dst)
        if op == "spu_shufb":
            c = g(nd.args[2])
            if c and c[0] == "C":
                A, B = cexpr(nd.args[0]), cexpr(nd.args[1])
                f = F.shuf_fold(A, B, c[1])
                if f is None and c[3] != "pool":
                    f = "spu_shufb(%s, %s, %s)" % (A, B, F.k128(c[1]))
                    cnt["shufb pattern constant, byte form"] += 1
                elif f is not None:
                    cnt["shufb -> lane shuffle"] += 1
                if f is not None:
                    deps_used |= c[2]
                    if c[3] == "pool":
                        pool_used = True
                        import dflow223 as DFm
                        da = DFm.lanemask(dsin[i].get(nd.args[0], (DFm.ALLX, False))[0]) if dsin is not None and dsin[i] is not None and DFm.is_name(nd.args[0]) else 0
                        db = DFm.lanemask(dsin[i].get(nd.args[1], (DFm.ALLX, False))[0]) if dsin is not None and dsin[i] is not None and DFm.is_name(nd.args[1]) else 0
                        SA = "K_FL(%s, %s)" % (A, keep4(da)) if da else A      # the slow arm is the byte-level helper: raw lanes flushed first
                        SB = "K_FL(%s, %s)" % (B, keep4(db)) if db else B
                        f = "k_pd ? spu_shufb(%s, %s, %s) : %s" % (SA, SB, cexpr(nd.args[2]), f)
                        cnt["  (of which pool-pattern, guarded)"] += 1
                    text[i] = "    %s = %s;" % (d, f)
        elif op == "spu_rotqbyi" and int(nd.args[1], 0) % 4 == 0:
            amt = int(nd.args[1], 0) & 15
            A = cexpr(nd.args[0])
            text[i] = "    %s = %s;" % (d, A if amt == 0 else "K_ROTW(%s, %d)" % (A, amt // 4))
            cnt["rotqbyi by whole words -> lane rotate"] += 1
        elif op == "spu_rotqby":
            m = F.w0mod16(g(nd.args[1]))
            if m:
                amt = m[0]
                A = cexpr(nd.args[0])
                deps_used |= m[1]
                text[i] = "    %s = %s;" % (d, A if amt == 0 else ("K_ROTW(%s, %d)" % (A, amt // 4) if amt % 4 == 0 else "spu_rotqbyi(%s, %d)" % (A, amt)))
                cnt["rotqby by a known amount"] += 1
        elif op in ("spu_cwd", "spu_cbd", "spu_chd", "spu_cdd", "spu_cwx", "spu_cbx", "spu_chx", "spu_cdx"):
            v = F.eval_asg(nd, st)
            if v and v[0] == "C":
                deps_used |= v[2]
                text[i] = "    %s = %s;" % (d, F.k128(v[1]))
                cnt["insert mask %s -> constant" % op] += 1
    # ---- stores: classified by the address expression
    sbase = {}                      # base -> [lo, hi] of the offsets stored at
    guard_store = set()
    nstore = collections.Counter()
    for i, nd in enumerate(nodes):
        if nd.kind != "st":
            continue
        st = ins[i]
        total_const, base, off, ok = 0, None, 0, True
        for t in [x.strip() for x in nd.addr.split(" + ")]:
            mm = re.match(r"^(\S+?)\._u32\[0\]$", t)
            if mm:
                v = st.get(mm.group(1))
                if v is None:
                    ok = False; break
                if v[0] == "C":
                    total_const += v[1][0]
                else:
                    if base is not None:
                        ok = False; break
                    base, off = v[1], v[2]
            else:
                total_const += int(t, 0)
        if ok and base is None:
            a = total_const & 0x3FFF0
            if F.POOL_LO <= a < F.POOL_HI:
                raise SystemExit("a store into the constant pool at node %d" % i)
            nstore["constant address"] += 1
        elif ok:
            o = (off + total_const) & 0xFFFFFFFF
            if o >= 0x80000000:
                o -= 1 << 32
            lo, hi = sbase.get(base, [o, o])
            sbase[base] = [min(lo, o), max(hi, o)]
            nstore["base %s + offset (checked once at the entry)" % base] += 1
        else:
            guard_store.add(i)
            nstore["unknown address"] += 1
    notes.append("folds: %s" % dict(cnt))
    notes.append("stores: %s" % dict(nstore))
    # ---- header and function
    w("/* GENERATED by switch/natives/enemy/gen223k.py from the lifted %s function 0x%s: do not edit; rerun the generator. */" % (MOD, entry))
    for nline in notes:
        if nline.startswith(("source:", "folds:", "stores:", "deferred", "call 0x")):
            w("/* %s */" % nline)
    L.extend(HEADER.split("\n"))
    for cn in sorted({nd.callee for nd in nodes if nd.kind == "callout"}, key=lambda x: int(x, 16)):
        w("extern void %s_spu_func_%08X(spu_context* ctx);" % (MOD, int(cn, 16)))
    pool_reads = sorted({int(nd.addr, 16) for nd in nodes if nd.kind == "asg" and nd.op == "spu_ls_read128" and re.match(r"^0x[0-9A-Fa-f]+$", nd.addr or "") and int(nd.addr, 16) in F.POOL}) if pool_used else []
    if pool_used:
        w("static const uint32_t kp_%s[][5] = {" % entry)
        for a in pool_reads:
            w("    { 0x%05XU, 0x%08XU, 0x%08XU, 0x%08XU, 0x%08XU }," % (a, *F.POOL[a]))
        w("};")
    if probe_hooks:
        L.extend(PROBE_FALLBACK_MACROS)
    w("static int k_%s(spu_context* ctx)\n{" % entry)
    w("    u128 R[128];")
    nm = sorted(x for x in locals_ if not x.startswith("_n"))
    nn = sorted(x for x in locals_ if x.startswith("_n"))
    for chunk in (nm[i:i + 12] for i in range(0, len(nm), 12)):
        w("    u128 __attribute__((unused)) %s;" % ", ".join(chunk))
    for chunk in (nn[i:i + 12] for i in range(0, len(nn), 12)):
        w("    u128 __attribute__((unused)) %s;" % ", ".join(chunk))
    for r in regs_entry:
        w("    R[%d] = ctx->gpr[%d];" % (r, r))
    w("    K_PRECONDITIONS(R);")
    bases = sorted(set(deps_used) | set(sbase), key=lambda x: int(x[1:]))
    w("    /* the entry assumptions of the folds (a call that does not meet them is declined before anything is written) */")
    for b in sorted(deps_used, key=lambda x: int(x[1:])):
        w("    if (R[%s]._u32[0] & 15u) { K_PRE_FAIL(K_ID_%s); return 0; }     /* %s is quadword aligned */" % (b[1:], entry, b))
    for b in (sorted(sbase, key=lambda x: int(x[1:])) if pool_used else []):
        lo, hi = sbase[b]
        w("    if (!K_RANGE_OK(R[%s]._u32[0], %d, %d)) { K_PRE_FAIL(K_ID_%s); return 0; }   /* the stores at %s%+d..%+d stay clear of the constant pool */" % (b[1:], lo, hi, entry, b, lo, hi))
    if pool_used:
        w("    if (!K_POOL_OK(ctx, kp_%s, %d)) { K_PRE_FAIL(K_ID_%s); return 0; }          /* the constant pool holds what the folds assume */" % (entry, len(pool_reads), entry))
    w("    uint32_t k_pd = 0; (void)k_pd;                                        /* set when a store may have reached the pool */")
    marks = sorted({nd.k for nd in nodes if nd.kind == "mark"})
    if marks:
        w("    int32_t __attribute__((unused)) %s;                                   /* the image id at each pasted-in call (the bail-out restores it) */" % ", ".join("si_%d" % k for k in marks))
    if any(nd.kind == "cbi" and not nd.cctx for nd in nodes):
        w("    const uint32_t k_retpc = ctx->gpr[0]._u32[0];                          /* where the function returns to: the bail-out's drain ends there */")
    w("#ifdef K_VERIFY")
    for b in F.ENTRY_BASES:
        w("    const uint32_t E_%s = R[%s]._u32[0];" % (b, b[1:]))
    w("#endif")
    flush_at_on = dsin is not None
    nfl = [0, 0]

    def fl_lines(lst, indent="    "):
        out = []
        for name, dm in lst:
            out.append("%s%s = K_FL(%s, %s);" % (indent, cexpr(name), cexpr(name), keep4(dm)))
        return out
    for i, nd in enumerate(nodes):
        k = nd.kind
        for ln in fl_lines(flush_at[i]):
            w(ln); nfl[0] += 1
        e0, e1 = eflush.get((i, 0), []), eflush.get((i, 1), [])
        if k == "label":
            w("%s:;" % nd.label)
        elif k == "goto":
            for ln in fl_lines(e0):
                w(ln); nfl[1] += 1
            w("    goto %s;" % nd.target)
        elif k == "cgoto":
            if e0:
                w("    if (%s) {" % cexpr(nd.cond))
                for ln in fl_lines(e0, "        "):
                    w(ln); nfl[1] += 1
                w("        goto %s; }" % nd.target)
            else:
                w("    if (%s) goto %s;" % (cexpr(nd.cond), nd.target))
            if nd.target in hook_after_jump_to:
                w(hook_after_jump_to[nd.target])
        elif k == "cret":
            if e0:
                w("    if (%s) {" % cexpr(nd.cond))
                for ln in fl_lines(e0, "        "):
                    w(ln); nfl[1] += 1
                w("        goto %s; }" % (nd.target or "nat_exit"))
            else:
                w("    if (%s) goto %s;" % (cexpr(nd.cond), nd.target or "nat_exit"))
        elif k == "ret":
            for ln in fl_lines(e0):
                w(ln); nfl[1] += 1
            w("    goto %s;" % (nd.target or "nat_exit"))
        elif k == "wrch":
            w("    spu_wrch(ctx, %s, %s);" % (nd.ch, cexpr(nd.args[0])))
        elif k == "fence":
            w("    spu_arch_fence();")
        elif k == "halt":
            w("    if ((int32_t)%s._u32[0] == (int32_t)(%d)) {" % (cexpr(nd.reg), nd.imm))
            for x in nd.store:
                w("        ctx->gpr[%s] = R[%s];" % (x[1:], x[1:]))
            w("        extern void spu_halt(spu_context*); %s ctx->status = SPU_STATUS_STOPPED_BY_HALT; spu_halt(ctx);" % nd.log)
            if nd.cctx:
                w("        ctx->host_depth++; spu_drain_call(ctx, %s); ctx->host_depth--; spu_img_restore(ctx, si_%d); return 1;   /* (the lifted callee returns: the caller's drain, then the unwind) */" % (nd.cctx["link"], nd.cctx["k"]))
            else:
                w("        return 1;")
            w("    }")
        elif k == "mark":
            w("    si_%d = (int32_t)ctx->image_id;" % nd.k)
        elif k == "callout":
            w("    {   /* call out to the lifted function 0x%s (it, or the native hooked at its head): its registers go through the context */" % nd.callee)
            for x in nd.store:
                w("        ctx->gpr[%s] = R[%s];" % (x[1:], x[1:]))
            w("        const int32_t si_c = (int32_t)ctx->image_id;")
            w("        ctx->host_depth++; %s_spu_func_%08X(ctx); spu_drain_call(ctx, %s); ctx->host_depth--; spu_img_restore(ctx, si_c);" % (MOD, int(nd.callee, 16), nd.link))
            for x in nd.reload:
                w("        R[%s] = ctx->gpr[%s];" % (x[1:], x[1:]))
            w("    }")
        elif k == "cbi":
            w("    ctx->int_enable = %d;" % nd.ien)
            w("    {   const uint32_t pcv = %s._u32[0];" % cexpr(nd.reg))
            w("        ctx->pc = pcv;")
            w("        if (__builtin_expect(pcv == 0x%Xu && SPU_CONST_BI_OK(ctx, 0x%Xu), 1)) goto %s;" % (nd.X, nd.X, nd.target))
            w("        /* an interrupt can be taken (or a stop is requested) here: the lifted code leaves the function by the trampoline, the lifted entry 0x%X goes on */" % nd.X)
            for x in nd.store:
                w("        ctx->gpr[%s] = R[%s];" % (x[1:], x[1:]))
            w("        g_spu_trampoline_fn = spu_indirect_branch;")
            if nd.cctx:
                w("        ctx->host_depth++; spu_drain_call(ctx, %s); ctx->host_depth--; spu_img_restore(ctx, si_%d);" % (nd.cctx["link"], nd.cctx["k"]))
                for x in nd.reload:
                    w("        R[%s] = ctx->gpr[%s];" % (x[1:], x[1:]))
                w("        goto %s;" % nd.cctx["after"])
            else:
                w("        spu_drain_call(ctx, k_retpc);")
                w("        return 1;")
            w("    }")
        elif k == "spec_begin":
            w("    { spu_spec_acc sa = SPU_SPEC_INIT();")
            w("      if (__builtin_expect(k_spec_fail[%d] < g_spu_spec_cap, 1)) {" % nd.n)
        elif k == "spec_commit":
            nfl[1] += len(e0)
            w("        if (__builtin_expect(SPU_SPEC_OK(sa), 1)) { %s%sgoto %sspu_spec_done_%d; }" %
              ("".join("%s = %s; " % (cexpr(d), s) for d, s in nd.commits), "".join(l.strip() + " " for l in fl_lines(e0)), nd.label, nd.n))
            w("        if (k_spec_fail[%d] < 255) k_spec_fail[%d]++;" % (nd.n, nd.n))
            w("      }")
            for ln in fl_lines(e1):
                w(ln); nfl[1] += 1
        elif k == "spec_fail":
            pass
        elif k == "spec_end":
            w("    %sspu_spec_done_%d:; }" % (nd.label, nd.n))
        elif k == "st":
            if i in guard_store and pool_used:
                w("    { const uint32_t ka = %s; k_pd |= (uint32_t)(((ka & 0x3FFF0u) - 0x%XU) < 0x%XU); spu_ls_write128(ctx, ka, %s); }" % (cexpr(nd.addr), F.POOL_LO, F.POOL_HI - F.POOL_LO, cexpr(nd.args[0])))
            else:
                w("    spu_ls_write128(ctx, %s, %s);" % (cexpr(nd.addr), cexpr(nd.args[0])))
        elif k == "asg":
            if i in text:
                w(text[i])
            elif nd.op == "spu_ls_read128":
                w("    %s = spu_ls_read128(ctx, %s);" % (cexpr(nd.dst), cexpr(nd.addr)))
            elif nd.op == "copy":
                w("    %s = %s;" % (cexpr(nd.dst), cexpr(nd.args[0])))
            else:
                args = ", ".join(cexpr(a).replace("&_sa", "&sa") for a in nd.args)
                opn = RAWMAP.get(nd.op, nd.op) if flush_at_on else nd.op
                w("    %s = %s(%s);" % (cexpr(nd.dst), opn, args))
            if fold:     # the claims of the analysis, checked at run time in a K_VERIFY build
                post = F.transfer(nd, ins[i])
                v = post.get(nd.dst)
                if v and v[0] == "C":
                    w("#ifdef K_VERIFY\n    %sK_VER_C(%s, 0x%08XU, 0x%08XU, 0x%08XU, 0x%08XU, \"n%d\");\n#endif" % (("if (!k_pd) " if v[3] == "pool" else ""), cexpr(nd.dst), *v[1], i))
                elif v and v[0] == "S":
                    w("#ifdef K_VERIFY\n    K_VER_S(%s, E_%s, 0x%08XU, \"n%d\");\n#endif" % (cexpr(nd.dst), v[1], v[2], i))
        else:
            raise SystemExit("emit: %s" % k)
        if k in ("asg", "st", "spec_begin", "spec_fail", "spec_end", "label"):
            for ln in fl_lines(e0):
                w(ln); nfl[1] += 1
    notes.append("deferred flush of float results: %d flush statements before consumers, %d on edges (lane-precise), spec float ops emitted raw: %s" % (nfl[0], nfl[1], flush_at_on))
    w("nat_exit:")
    if probe_hooks:
        w(PROBE_END_CALL)
    for r in stores:
        w("    ctx->gpr[%d] = R[%d];" % (r, r))
    w("    return 1;")
    w("}")
    if probe_hooks:
        check_probe_hooks(L, entry)
    open(out_path, "w").write("\n".join(L) + "\n")


if __name__ == "__main__":
    main()
