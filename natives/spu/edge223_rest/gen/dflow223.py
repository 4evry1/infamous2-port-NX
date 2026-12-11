"""dflow223.py -- the deferred flush of float results (gen223k.py).

The lifted code makes every float result canonical at once (a zero is +0: spu__ln_flush). Under FPCR round-toward-zero + flush-to-zero the
host operation already has every bit right except one thing: a zero result may carry a minus sign. A "raw" result lane (a lane of a
speculative float operation) therefore differs from the lifted value only in the sign of a zero; the operations that cannot see it (the float
operations themselves, the float compares, which flush their inputs, the float-to-integer conversions, and pure moves of whole 32-bit words: a
lane shuffle, a word rotate, a select, a copy) take it as it is; every other consumer (integer arithmetic, byte-level shuffles, the reciprocal
estimates, a local-store write, a branch condition, the return) gets the raw lanes flushed first.

The flush must not touch a lane that holds DATA: the lifted code does not flush what it only moves (a -0 or a denormal loaded from the store is
stored back as it is). So each lane of each name is one of
    X  data (anything that is not the result of a float operation, unknown),
    C  canonical: a lane the lifted code would have flushed already (a lean float result, a flushed lane); a flush leaves it alone,
    R  raw: the lane of a speculative float result; a flush makes it C.
Join of paths (per lane): any X -> X (the lanes that are R on the other paths are flushed on their edge: after the flush they are C, and C joined
with X is X); else any R -> R; else C. A select with a runtime mask joins the two inputs lane by lane in the same way (an R lane against an X lane
is flushed first). Names not in a state are X in every lane.
"""
import os
import re
import sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fold223 import w0mod16, shuf_plan

X, C, R = 0, 1, 2
SPEC_FLT = {"spu_fa_spec", "spu_fs_spec", "spu_fm_spec", "spu_fma_spec", "spu_fms_spec", "spu_fnms_spec"}
LEAN_FLT = {"spu_fa_lean", "spu_fs_lean", "spu_fm_lean", "spu_fma_lean", "spu_fms_lean", "spu_fnms_lean"}
CMP_FLT = {"spu_fcgt_lean", "spu_fceq_lean", "spu_fcmgt_lean", "spu_fcmeq_lean"}
CVT_FLT = {"spu_cflts_spec", "spu_cfltu_spec"}
MASK_INT = {"spu_ceq", "spu_ceqi", "spu_cgt", "spu_cgti", "spu_clgt", "spu_clgti", "spu_fsm"}
MASK_LOGIC = {"spu_and", "spu_or", "spu_xor", "spu_nor", "spu_andc", "spu_orc"}
NAMEREF = re.compile(r"\b(r\d+|[A-Za-z0-9_]*L\d+_\d+|_n\d+)\b")
RETREAD = [0, 1, 3, *range(80, 128)]            # (gen223k.py sets this to the function's own set: --extra-ret)
ALLX = (X, X, X, X)
ALLC = (C, C, C, C)
ALLR = (R, R, R, R)


def is_name(a):
    return isinstance(a, str) and not re.match(r"^-?(0x[0-9A-Fa-f]+|\d+)$", a) and a != "&_sa"


def names_of(s):
    return NAMEREF.findall(s)


def lanemask(t):
    return sum(1 << j for j in range(4) if t[j] == R)


def step(nd, st, cv):
    """one node: (state after, [(name, mask of the R lanes to flush)] to flush before it). st: name -> ((lane states), is-a-lane-mask)"""
    def get(a):
        return st.get(a, (ALLX, False)) if is_name(a) else (ALLX, False)
    flush = []
    pend = {}

    def need_clean(names, lanes=15):
        for a in names:
            t, _ = get(a)
            m = lanemask(t) & lanes
            if m:
                pend[a] = pend.get(a, 0) | m
    val = None
    if nd.kind == "asg":
        op, args, dst = nd.op, nd.args, nd.dst
        val = (ALLX, False)
        if op == "spu_ls_read128":
            need_clean(names_of(nd.addr))
        elif op in SPEC_FLT:
            val = (ALLR, False)
        elif op in LEAN_FLT or op in CVT_FLT:
            val = (ALLC, False)
        elif op in CMP_FLT:
            val = (ALLC, True)
        elif op == "copy" or (op in ("spu_ori", "spu_shlqbyi") and args[1] == "0"):
            val = get(args[0])
        elif op == "spu_shufb":
            c = cv.get(args[2]) if is_name(args[2]) else None
            plan = shuf_plan(c[1]) if c and c[0] == "C" else None
            if plan is not None:
                (ta, ma), (tb, mb) = get(args[0]), get(args[1])
                t = []
                allmask = True
                for kind, k in plan:
                    if kind == "c":
                        s, sm = (ta, ma) if k < 4 else (tb, mb)
                        t.append(s[k & 3]); allmask = allmask and sm
                    else:
                        t.append(X); allmask = allmask and k in (0, 0xFFFFFFFF)
                val = (tuple(t), allmask)
            else:
                need_clean([a for a in args if is_name(a)])
        elif op in ("spu_rotqby", "spu_rotqbyi"):
            if op == "spu_rotqbyi":
                amt = int(args[1], 0) & 15
            else:
                m = w0mod16(cv.get(args[1]) if is_name(args[1]) else None)
                amt = m[0] if m else None
            if amt is not None and amt % 4 == 0:
                ta, ma = get(args[0]); q = amt // 4
                val = (tuple(ta[(j + q) & 3] for j in range(4)), ma)
            else:
                need_clean([a for a in args if is_name(a)])
        elif op == "spu_selb":
            c = cv.get(args[2]) if is_name(args[2]) else None
            (ta, ma), (tb, mb) = get(args[0]), get(args[1])
            if c and c[0] == "C" and all(w in (0, 0xFFFFFFFF) for w in c[1]):
                val = (tuple((tb if w else ta)[j] for j, w in enumerate(c[1])), ma and mb)
            elif get(args[2])[1] and not lanemask(get(args[2])[0]):
                t = []
                fa = fb = 0
                for j in range(4):
                    if X in (ta[j], tb[j]):                     # an R lane against a data lane: the R lane is flushed first
                        if ta[j] == R: fa |= 1 << j
                        if tb[j] == R: fb |= 1 << j
                        t.append(X)
                    elif R in (ta[j], tb[j]):
                        t.append(R)
                    else:
                        t.append(C)
                need_clean([args[0]], fa); need_clean([args[1]], fb)
                val = (tuple(t), ma and mb)
            else:
                need_clean([a for a in args if is_name(a)])
        else:
            need_clean([a for a in args if is_name(a)])
            if op in MASK_INT:
                val = (ALLX, True)
            elif op in MASK_LOGIC and all(get(a)[1] for a in args if is_name(a)):
                val = (ALLX, True)
    elif nd.kind == "st":
        need_clean(names_of(nd.addr) + [nd.args[0]])
    elif nd.kind == "cgoto":
        need_clean(names_of(nd.cond))
    elif nd.kind == "cret":
        need_clean(names_of(nd.cond))
        if not nd.target:
            need_clean(["r%d" % x for x in RETREAD])
    elif nd.kind == "wrch":
        need_clean([a for a in nd.args if is_name(a)])
    elif nd.kind in ("callout", "cbi"):
        need_clean(list(nd.store) + ([nd.reg] if nd.kind == "cbi" else []))
    elif nd.kind == "ret" and not nd.target:
        need_clean(["r%d" % x for x in RETREAD])
    s2 = st
    if pend:
        s2 = dict(st)
        for a, m in pend.items():
            t, mk = get(a)
            s2[a] = (tuple(C if (m >> j) & 1 else t[j] for j in range(4)), mk)
            flush.append((a, m))
    if nd.kind == "asg":
        # the selb mask flags of a name that was flushed (above) stay; the destination takes its new value
        s2 = dict(s2) if s2 is st else s2
        if val == (ALLX, False):
            s2.pop(nd.dst, None)
        else:
            s2[nd.dst] = val
    elif nd.kind == "callout":
        s2 = {k: v for k, v in s2.items() if k not in nd.wc}      # the callee wrote them (data lanes)
    return s2, flush


def join_states(states):
    """lane-wise join over the states of the incoming edges (a missing name is data). Returns the joined state."""
    keys = set()
    for s in states:
        keys |= set(s)
    out = {}
    for k in sorted(keys):
        lanes = []
        mk = True
        for s in states:
            t, m = s.get(k, (ALLX, False))
            lanes.append(t); mk = mk and m
        res = []
        for j in range(4):
            v = [t[j] for t in lanes]
            res.append(X if X in v else (R if R in v else C))
        res = tuple(res)
        if res != ALLX or mk:
            out[k] = (res, mk)
    return out


def edge_flush(out_state, in_state, live):
    """names/lane masks of the R lanes of out_state that the join into in_state turns into X-joined lanes (flushed on the edge)"""
    fl = []
    st = {}
    for k, (t, mk) in out_state.items():
        if k not in live:
            continue                                  # a name nothing reads before it is written again need not be canonical
        it = in_state.get(k, (ALLX, False))[0]
        m = sum(1 << j for j in range(4) if t[j] == R and it[j] == X)
        if m:
            fl.append((k, m))
            st[k] = (tuple(C if (m >> j) & 1 else t[j] for j in range(4)), mk)
    return fl


def run(nodes, succ, ins, live_in):
    n = len(nodes)
    preds = [[] for _ in range(n)]            # (node, successor index)
    for i in range(n):
        for k, j in enumerate(succ[i]):
            preds[j].append((i, k))
    out = {}                                  # (node, successor index) -> state on that edge (before any edge flush)
    sin = [None] * n
    flush_at = [[] for _ in range(n)]
    changed = True
    sin[0] = {}
    first = True
    while changed:
        changed = False
        for i in range(n):
            if sin[i] is None:
                continue
            nd = nodes[i]
            if nd.kind == "spec_commit":
                s_ok = dict(sin[i])
                for d, s in nd.commits:
                    if s in sin[i]:
                        s_ok[d] = sin[i][s]
                    else:
                        s_ok.pop(d, None)
                edges = [s_ok, sin[i]]
                fl = []
            elif nd.kind == "cbi":
                o, fl = step(nd, sin[i], ins[i])
                edges = [o] + ([{k: v for k, v in o.items() if k not in nd.wc}] if len(succ[i]) > 1 else [])
            else:
                o, fl = step(nd, sin[i], ins[i])
                edges = [o] * len(succ[i])
            flush_at[i] = fl
            for k in range(len(succ[i])):
                if out.get((i, k)) != edges[k]:
                    out[(i, k)] = edges[k]
                    changed = True
        # recompute the in-states
        for j in range(1, n):
            ps = [out[p] for p in preds[j] if p in out]
            if not ps:
                continue
            new = {k: v for k, v in join_states(ps).items() if k in live_in[j]}
            if sin[j] != new:
                sin[j] = new
                changed = True
    eflush = {}
    for j in range(n):
        for (i, k) in preds[j]:
            if (i, k) in out and sin[j] is not None:
                fl = edge_flush(out[(i, k)], sin[j], live_in[j])
                if fl:
                    eflush[(i, k)] = fl
    return flush_at, eflush, sin
