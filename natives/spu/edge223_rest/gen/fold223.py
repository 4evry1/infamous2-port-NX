"""fold223.py -- the constant-value analysis and the folded forms of gen223k.py.

Abstract values (per register / local name):
    ('C', (w0, w1, w2, w3), deps, tag)   the whole quadword is this constant (tag 'pool': it is the content of a read-only constant-pool quad
                                          of the job, valid while no store has touched the pool: see POOL)
    ('S', base, off)                     word 0 is <entry word 0 of register `base`> + off (mod 2^32); the other words are not known
deps = the entry registers whose alignment assumption (word 0 modulo 16 == 0) the constant relies on.
Everything else is None (not known). The analysis is a forward dataflow over the statement graph (join: equal or unknown).
"""
import re

M32 = 0xFFFFFFFF
ENTRY_BASES = ["r1", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11"]
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pool223 import POOL as _POOL, POOL_LO, POOL_HI      # the constant quadwords of the Edge job's data area (poolscan.py)
USE_POOL = True                                            # gen223k --no-pool: the pool quadwords are plain loads (no constant fold, no store guards, no range checks)
POOL = _POOL


def C(w, deps=frozenset(), tag=None):
    return ("C", tuple(x & M32 for x in w), frozenset(deps), tag)


def splat(x, deps=frozenset()):
    return C((x, x, x, x), deps)


def w0mod16(v):
    """(word 0 mod 16, deps) of a value, or None"""
    if v is None:
        return None
    if v[0] == "C":
        return v[1][0] & 15, v[2]
    return v[2] & 15, frozenset([v[1]])


def bytes_to_words(b):
    return tuple((b[4 * j] << 24) | (b[4 * j + 1] << 16) | (b[4 * j + 2] << 8) | b[4 * j + 3] for j in range(4))


def ins_pattern(kind, pos):
    """cbd/chd/cwd/cdd control words for a position, as the helpers spu_cXd_pos build them"""
    b = [0x10 + t for t in range(16)]
    if kind == "b":
        b[pos & 15] = 0x03
    elif kind == "h":
        p = (pos & 15) & ~1
        b[p] = 0x02; b[p + 1] = 0x03
    elif kind == "w":
        p = (pos & 15) & ~3
        for k in range(4):
            b[p + k] = k
    else:
        p = (pos & 15) & ~7
        for k in range(8):
            b[p + k] = k
    return bytes_to_words(b)


def join(a, b):
    if a == b:
        return a
    if a is None or b is None:
        return None
    if a[0] == "C" and b[0] == "C" and a[1] == b[1] and a[3] == b[3]:
        return ("C", a[1], a[2] | b[2], a[3])
    return None


def eval_asg(nd, st):
    """abstract value of the destination after an assignment node, given the incoming state st"""
    op, args = nd.op, nd.args

    def g(a):
        return st.get(a) if isinstance(a, str) and not re.match(r"^-?(0x[0-9A-Fa-f]+|\d+)$", a) else None

    def num(a):
        return int(a, 0)
    if op == "spu_il":
        return splat(num(args[0]))
    if op == "spu_ila":
        return splat(num(args[0]) & 0x3FFFF)
    if op == "spu_ilhu":
        return splat((num(args[0]) & 0xFFFF) << 16)
    if op == "spu_ilh":
        h = num(args[0]) & 0xFFFF
        return splat((h << 16) | h)
    if op == "spu_iohl":
        x = g(args[0])
        if x and x[0] == "C":
            return C(tuple(w | (num(args[1]) & 0xFFFF) for w in x[1]), x[2])
        return None
    if op == "spu_fsmbi":
        v = num(args[0]) & 0xFFFF
        b = [0xFF if (v >> (15 - i)) & 1 else 0 for i in range(16)]
        return C(bytes_to_words(b))
    if op == "spu_ai":
        x = g(args[0])
        imm = num(args[1])
        if x and x[0] == "C":
            return C(tuple(w + imm for w in x[1]), x[2])
        if x and x[0] == "S":
            return ("S", x[1], (x[2] + imm) & M32)
        return None
    if op == "spu_a":
        x, y = g(args[0]), g(args[1])
        if x and y and x[0] == "C" and y[0] == "C":
            return C(tuple(p + q for p, q in zip(x[1], y[1])), x[2] | y[2])
        if x and y and x[0] == "S" and y[0] == "C":
            return ("S", x[1], (x[2] + y[1][0]) & M32)
        if x and y and x[0] == "C" and y[0] == "S":
            return ("S", y[1], (y[2] + x[1][0]) & M32)
        return None
    if op in ("spu_ori", "spu_shlqbyi") and num(args[1]) == 0:
        return g(args[0])
    if op == "spu_ori":
        x = g(args[0])
        if x and x[0] == "C":
            return C(tuple(w | (num(args[1]) & M32) for w in x[1]), x[2])
        return None
    if op == "spu_andi":
        x = g(args[0])
        if x and x[0] == "C":
            return C(tuple(w & (num(args[1]) & M32) for w in x[1]), x[2])
        return None
    if op in ("spu_cwd", "spu_cbd", "spu_chd", "spu_cdd"):
        m = w0mod16(g(args[0]))
        if m:
            return C(ins_pattern(op[5], m[0] + num(args[1])), m[1])
        return None
    if op in ("spu_cwx", "spu_cbx", "spu_chx", "spu_cdx"):
        m1, m2 = w0mod16(g(args[0])), w0mod16(g(args[1]))
        if m1 and m2:
            return C(ins_pattern(op[5], m1[0] + m2[0]), m1[1] | m2[1])
        return None
    if op == "spu_selb":
        a, b, c = g(args[0]), g(args[1]), g(args[2])
        if a and b and c and a[0] == b[0] == c[0] == "C":
            return C(tuple((x & ~z & M32) | (y & z) for x, y, z in zip(a[1], b[1], c[1])), a[2] | b[2] | c[2])
        return None
    if op == "spu_ls_read128":
        m = re.match(r"^(0x[0-9A-Fa-f]+)$", nd.addr)
        if m and USE_POOL and int(m.group(1), 16) in POOL:
            return C(POOL[int(m.group(1), 16)], (), "pool")
        return None
    return None


def transfer(nd, st):
    """state after node nd (no branch edge distinction: the spec commit is handled by the caller)"""
    if nd.kind == "asg":
        v = eval_asg(nd, st)
        if st.get(nd.dst) == v and (nd.dst in st or v is None):
            return st
        s2 = dict(st)
        if v is None:
            s2.pop(nd.dst, None)
        else:
            s2[nd.dst] = v
        return s2
    if nd.kind == "callout":
        s2 = {k: v for k, v in st.items() if k not in nd.wc}
        return s2
    return st


def absint(nodes, succ, lab):
    n = len(nodes)
    ins = [None] * n
    ins[0] = {b: ("S", b, 0) for b in ENTRY_BASES}
    work = [0]
    inq = {0}
    while work:
        i = work.pop(0)
        inq.discard(i)
        st = ins[i]
        nd = nodes[i]
        outs = []
        if nd.kind == "spec_commit":
            s_ok = dict(st)
            for d, s in nd.commits:
                if s in st:
                    s_ok[d] = st[s]
                else:
                    s_ok.pop(d, None)
            outs = [(succ[i][0], s_ok), (succ[i][1], st)]
        elif nd.kind == "cbi":
            outs = [(succ[i][0], st)]
            if len(succ[i]) > 1:                               # the bail-out edge: the lifted continuation may have written what it may write
                outs.append((succ[i][1], {k: v for k, v in st.items() if k not in nd.wc}))
        else:
            o = transfer(nd, st)
            outs = [(j, o) for j in succ[i]]
        for j, o in outs:
            if ins[j] is None:
                ins[j] = o
                if j not in inq:
                    work.append(j); inq.add(j)
            else:
                cur = ins[j]
                new = {k: v for k, v in ((k, join(cur.get(k), o.get(k))) for k in cur) if v is not None}
                if new != cur:
                    ins[j] = new
                    if j not in inq:
                        work.append(j); inq.add(j)
    return ins


# ------------------------------------------------------------------ the folded forms (C text)
def k128(w):
    return "K128(0x%08XU, 0x%08XU, 0x%08XU, 0x%08XU)" % tuple(w)


def shuf_fold(a, b, pat):
    """C expression for spu_shufb(a, b, <constant pattern>) as a constant permute, or None when the pattern is not whole words"""
    idx, const = [], []
    for w in pat:
        bt = [(w >> 24) & 255, (w >> 16) & 255, (w >> 8) & 255, w & 255]
        k = bt[0] >> 2
        if bt[0] < 32 and bt[0] % 4 == 0 and bt == [4 * k, 4 * k + 1, 4 * k + 2, 4 * k + 3]:
            idx.append(k); const.append(None)
            continue
        f = {0: 0x00, 1: 0xFF, 2: 0x80}
        cls = []
        for x in bt:
            if x & 0xE0 == 0xE0:
                cls.append(0x80)
            elif x & 0xC0 == 0xC0:
                cls.append(0xFF)
            elif x & 0xC0 == 0x80:
                cls.append(0x00)
            else:
                cls.append(None)
        if None not in cls and len(set(cls)) == 1:
            idx.append(0); const.append(cls[0] * 0x01010101)
            continue
        return None
    if all(c is None for c in const):
        return "K_SHW(%s, %s, %d, %d, %d, %d)" % (a, b, *idx)
    return "K_SHWC(%s, %s, %d, %d, %d, %d, 0x%08XU, 0x%08XU, 0x%08XU, 0x%08XU, %d, %d, %d, %d)" % (
        a, b, *idx, *[c if c is not None else 0 for c in const], *[1 if c is not None else 0 for c in const])


def shuf_plan(pat):
    """per result word: ('c', k) copy of source word k (0..3 from a, 4..7 from b), ('k', constant word), or None for the whole pattern
    when some word is neither (byte-level mixing). Same classification as shuf_fold's."""
    out = []
    for w in pat:
        bt = [(w >> 24) & 255, (w >> 16) & 255, (w >> 8) & 255, w & 255]
        k = bt[0] >> 2
        if bt[0] < 32 and bt[0] % 4 == 0 and bt == [4 * k, 4 * k + 1, 4 * k + 2, 4 * k + 3]:
            out.append(("c", k))
            continue
        cls = [0x80 if x & 0xE0 == 0xE0 else 0xFF if x & 0xC0 == 0xC0 else 0x00 if x & 0xC0 == 0x80 else None for x in bt]
        if None not in cls and len(set(cls)) == 1:
            out.append(("k", cls[0] * 0x01010101))
            continue
        return None
    return out
