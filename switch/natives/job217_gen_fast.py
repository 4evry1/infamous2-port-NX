#!/usr/bin/env python3
"""job217_gen_fast.py -- generate the FAST variant of one enemy kernel of job 217 (job217_f_<addr>.inc, fp3c j217, 2026-12-06) from the lifted C text.

    J217_GEN_TOOLS=<dir with fold217.py and dflow217.py> python3 -I job217_gen_fast.py <lifted spu_recomp.c> <entry hex> <out.inc> [--check] [--no-fold] [--no-defer]

This is a modified copy of gen217k.py (the generator of job217_k_<addr>.inc; read its docstring for the passes). Only the emission differs:
  1. a local-store access whose address is an ENTRY base register + a constant (the abstract value of the constant pass, the one that classifies the stores) goes
     through K_LDB / K_STB on a pointer made once at the entry (job217_fast.h); the base's alignment and its range (K_RANGE_BOUNDS) are checked once at the entry,
     a call that fails them is declined before anything is written; every other access stays the lifted accessor;
  2. the speculation cap and the failure counters are read through locals (k_sf, k_cap);
  3. spu_fi is K_FI (job217_fast.h).
The statements, their order and the folds are the base generator's. Run with the fold217.py / dflow217.py of the generation that made the committed
job217_k_<addr>.inc files (they live in upstream-052/switch/natives/enemy/; the copies in this tree's switch/natives/enemy/ are older and cannot generate
job217_k_5E58.inc): J217_GEN_TOOLS names that directory. The output is deterministic; --check compares it with the committed text.
Use: for each of 46D0 6740 5E58 run it on port-switch-i/spu/jobmod_a8878f357356_e58a0/spu_recomp.c.
"""
import os
import re
import sys
import collections
sys.path.insert(0, os.environ.get("J217_GEN_TOOLS") or os.path.dirname(os.path.abspath(__file__)))

MOD = "jobmod_a8878f357356_e58a0"
RETREAD = {0, 1, 3} | set(range(80, 128))
USED = set()                      # the lifted functions whose text the generated code is made from (for the source hash)
INLINE = {"9310", "9168", "9478", "97C0", "9800", "9830", "9BC8"}
PRNG = "9A78"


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


def parse_body(lines, pref, fns, depth, counter, out_nodes, locals_, label_pref, is_entry, notes):
    """append the nodes of one function body (pref/label_pref: the inline copy's prefixes)"""
    i, n = 0, len(lines)
    ret_label = label_pref + "ret"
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
            parse_body(fast, pref, fns, depth, counter, sub, locals_, label_pref, False, notes)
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
            parse_body(lean, pref, fns, depth, counter, sub, locals_, label_pref, False, notes)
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
        m = re.match(r"^if \(ctx->gpr\[(\d+)\]\._u(16|32)\[0\] (==|!=) 0\) goto (loc_[0-9A-F]+);$", s)
        if m:
            out_nodes.append(Node("cgoto", cond="r%s._u%s[0] %s 0" % (m.group(1), m.group(2), m.group(3)), target=label_pref + m.group(4)))
            continue
        if s == "SPU_RET(ctx);":
            out_nodes.append(Node("ret", target=ret_label if depth else None))
            continue
        m = re.match(r"^if \(ctx->gpr\[(\d+)\]\._u(16|32)\[0\] (==|!=) 0\) \{ SPU_RET\(ctx\); \}$", s)
        if m:                                                  # a conditional return of an inlined callee: a conditional jump to the statement after its call
            if not depth:
                raise SystemExit("a conditional return in the entry function is not supported: %s" % s)
            out_nodes.append(Node("cgoto", cond="r%s._u%s[0] %s 0" % (m.group(1), m.group(2), m.group(3)), target=ret_label))
            continue
        m = re.match(r"^ctx->gpr\[0\] = spu_link\((0x[0-9A-F]+)\); \{ int32_t _si = \(int32_t\)ctx->image_id; ctx->host_depth\+\+; "
                     r"%s_spu_func_([0-9A-F]{8})\(ctx\); spu_drain_call\(ctx, 0x[0-9A-F]+\); ctx->host_depth--; spu_img_restore\(ctx, _si\); \}$" % MOD, s)
        if m:
            callee = m.group(2).lstrip("0").upper()
            USED.add(callee)
            out_nodes.append(Node("asg", dst="r0", op="spu_link", args=[m.group(1)], text=""))
            if callee == PRNG:
                out_nodes.append(Node("prng"))
                continue
            if callee not in fns:
                raise SystemExit("call to 0x%s: no such function in the module" % callee)
            counter[0] += 1
            k = counter[0]
            body = fns[callee]
            nstart = len(out_nodes)
            parse_body(body, "c%d_" % k, fns, depth + 1, counter, out_nodes, locals_, "c%d_" % k, False, notes)
            out_nodes.append(Node("label", label="c%d_ret" % k))
            notes.append("call 0x%s inlined as copy c%d (%d nodes)" % (callee, k, len(out_nodes) - nstart))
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
        raise SystemExit("unhandled statement in %s: %s" % (label_pref or "entry", s))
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
    elif nd.kind == "ret":
        if not nd.target:                                     # the entry function's own return reads what the ABI makes visible
            r |= {"r%d" % x for x in RETREAD}
    elif nd.kind == "spec_commit":
        for d, s in nd.commits:
            r.add(s); w.add(d)
    elif nd.kind == "prng":
        w.add("r3")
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
        elif nd.kind == "ret":
            if nd.target:
                s.append(lab[nd.target])
        elif nd.kind == "spec_commit":
            s.append(lab["%sspu_spec_done_%d" % (nd.label, nd.n)]); s.append(i + 1)
        elif i + 1 < len(nodes):
            s.append(i + 1)
        succ.append(s)
    return lab, succ


def prune_unreachable(nodes, notes):
    """drop the nodes no path from the entry reaches (the code after an unconditional jump that nothing jumps to: the lifted functions have some,
    0x9638's tail is one). A text without any is returned as it is. A speculative block is kept or dropped whole."""
    lab, succ = build_cfg(nodes)
    seen, work = {0}, [0]
    while work:
        for j in succ[work.pop()]:
            if j not in seen:
                seen.add(j); work.append(j)
    if len(seen) == len(nodes):
        return nodes
    open_spec = {}
    for i, nd in enumerate(nodes):
        if nd.kind in ("spec_begin", "spec_commit", "spec_fail", "spec_end"):
            open_spec.setdefault((nd.label, nd.n), set()).add(i in seen)
    for key, v in open_spec.items():
        if len(v) != 1:
            raise SystemExit("a speculative block %s is reachable in part only" % (key,))
    kept = [nd for i, nd in enumerate(nodes) if i in seen]
    notes.append("unreachable: %d nodes dropped (code after an unconditional jump that nothing jumps to)" % (len(nodes) - len(kept)))
    return kept


def liveness(nodes, succ, prng_kill):
    n = len(nodes)
    live_in = [set() for _ in range(n)]
    rw = [reads_writes(nd) for nd in nodes]
    ch = True
    while ch:
        ch = False
        for i in range(n - 1, -1, -1):
            out = set()
            for j in succ[i]:
                out |= live_in[j]
            r, w = rw[i]
            if nodes[i].kind == "prng":
                w = {"r3"}                                      # the model writes r3; the lifted function's other temporaries are checked dead
            new = (out - w) | r
            if new != live_in[i]:
                live_in[i] = new
                ch = True
    return live_in, rw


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
    parse_body(fns[entry], "", fns, 0, [0], nodes, locals_, "", True, notes)
    nodes = prune_unreachable(nodes, notes)
    lab, succ = build_cfg(nodes)
    live_in, rw = liveness(nodes, succ, None)
    entry_live = live_in[0]
    written = set()
    for r, w in rw:
        written |= w
    # --- the PRNG call sites: nothing the lifted 9A78 writes (other than r3) may be live after the call
    prng_w = prng_writes(fns[PRNG])
    for i, nd in enumerate(nodes):
        if nd.kind == "prng":
            out = set()
            for j in succ[i]:
                out |= live_in[j]
            bad = {x for x in out if x != "r3" and x.startswith("r") and int(x[1:]) in prng_w}
            if bad:
                raise SystemExit("PRNG call node %d: registers live after the call that the lifted function writes: %s" % (i, sorted(bad)))
            notes.append("prng call node %d: live after the call %s; the lifted 9A78 writes r%s (none of them live but r3)" %
                         (i, sorted(out, key=lambda x: (len(x), x)), ",".join(map(str, sorted(prng_w)))))
    import fold217 as F
    F.configure(entry)                       # the analysis settings of this kernel (0x46D0 and 0x6740: the defaults, unchanged)
    fold = "--no-fold" not in sys.argv
    ins = F.absint(nodes, succ, lab) if fold else None
    flush_at = dsin = eflush = None
    if fold and "--no-defer" not in sys.argv:
        import dflow217 as DF
        flush_at, eflush, dsin = DF.run(nodes, succ, ins, live_in)
    import hashlib
    USED.add(entry)
    USED.add(PRNG)
    src_hash = hashlib.sha256("\n".join("\n".join(l for l in fns[a] if "spu_native_entry" not in l) for a in sorted(USED)).encode()).hexdigest()   # (a hook line is not part of the function)
    notes.append("source: sha256 of the text of lifted functions %s = %s" % (" ".join("0x" + a for a in sorted(USED)), src_hash))
    emit(nodes, succ, lab, entry, entry_live, written, locals_, out_path, notes, ins, fold, flush_at, dsin, eflush)
    if check:
        new_t = open(out_path).read()
        os.remove(out_path)
        old_t = open(final_path).read() if os.path.exists(final_path) else ""
        print("%s: generated text %s the file %s" % (entry, "equals" if new_t == old_t else "DIFFERS from", final_path))
        sys.exit(0 if new_t == old_t else 1)
    for nline in notes:
        print(nline)
    print("%s: %d nodes, %d registers read at the entry, %d written" % (entry, len(nodes), len([x for x in entry_live if x.startswith("r")]), len([x for x in written if x.startswith("r")])))


def prng_writes(body):
    w = set()
    for l in body:
        m = re.match(r"^\s*ctx->gpr\[(\d+)\] = ", l)
        if m:
            w.add(int(m.group(1)))
    return w


RAWMAP = {"spu_fa_spec": "K_RAW_FA", "spu_fs_spec": "K_RAW_FS", "spu_fm_spec": "K_RAW_FM", "spu_fma_spec": "K_RAW_FMA", "spu_fms_spec": "K_RAW_FMS",
          "spu_fnms_spec": "K_RAW_FNMS"}


def keep4(d):
    """the lane-keep words of K_FL for a mask of raw lanes d: all ones where the lane is not flushed"""
    return ", ".join("0x%08XU" % (0 if (d >> j) & 1 else 0xFFFFFFFF) for j in range(4))


def cexpr(s):
    """normalized name text -> C: r<n> -> R[n] (with ._u32[..] suffixes left alone)"""
    return re.sub(r"\br(\d+)\b", r"R[\1]", s)


HEADER = r"""
#ifndef J217_K_HEADER_DONE            /* the helpers are shared by every generated kernel of the module (one .inc each) */
#define J217_K_HEADER_DONE
/* ---- helpers of the generated code (gen217k.py) ---- */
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
/* the lanes of a quadword that hold a raw float result (see dflow217.py): a zero that carries a minus sign becomes +0, as the lifted code's
 * flush after every operation makes it; the lanes whose keep word is all ones are left as they are (data) */
#define K_FL(X, k0, k1, k2, k3) ({ const kv4 _fv = K_V(X); const kv4 _fe = _fv & (kv4){ 0x7F800000u, 0x7F800000u, 0x7F800000u, 0x7F800000u }; \
    const kv4 _fnz = (kv4)(_fe != (kv4){ 0, 0, 0, 0 }); K_U(_fv & (_fnz | (kv4){ (k0), (k1), (k2), (k3) })); })
/* the speculative float operations without the flush: the host operation (round toward zero, flush to zero) and the accumulator update of
 * the lifted code's spu_*_spec, nothing else. A -0 may come out of a zero result: dflow217.py flushes it where something can see it. */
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
#endif      /* J217_K_HEADER_DONE */
"""


def addr_form(nd, st):
    """the address of a local-store access node as ('const', a) / ('base', entry base, signed offset) / None, from the abstract state st (the same reading
    as the store classification in emit)"""
    total_const, base, off = 0, None, 0
    for t in [x.strip() for x in nd.addr.split(" + ")]:
        mm = re.match(r"^(\S+?)\._u32\[0\]$", t)
        if mm:
            v = st.get(mm.group(1))
            if v is None:
                return None
            if v[0] == "C":
                total_const += v[1][0]
            elif v[0] == "S":
                if base is not None:
                    return None
                base, off = v[1], v[2]
            else:
                return None
        else:
            try:
                total_const += int(t, 0)
            except ValueError:
                return None
    if base is None:
        return ("const", total_const & 0x3FFF0)
    o = (off + total_const) & 0xFFFFFFFF
    if o >= 0x80000000:
        o -= 1 << 32
    return ("base", base, o)


def emit(nodes, succ, lab, entry, entry_live, written, locals_, out_path, notes, ins, fold, flush_at=None, dsin=None, eflush=None):
    import fold217 as F
    flush_at = flush_at or [[] for _ in nodes]
    eflush = eflush or {}
    L = []
    w = L.append
    regs_entry = sorted(int(x[1:]) for x in entry_live if x.startswith("r") and x[1:].isdigit())
    stores = sorted(r for r in (int(x[1:]) for x in written if x.startswith("r") and x[1:].isdigit()) if r in RETREAD)
    # ---- (fast variant) every local-store access whose address is an ENTRY base + a constant (the same abstract value the store classification below
    # uses) goes through a pointer made once at the entry: no per-access address arithmetic and no mask. Its range is checked once at the entry.
    fb = {}                         # base -> [lo, hi] of the (16-byte aligned) offsets accessed
    fast_nodes = {}                 # node index -> (base, offset)
    for i, nd in enumerate(nodes):
        if not (nd.kind == "st" or (nd.kind == "asg" and nd.op == "spu_ls_read128")) or ins is None or ins[i] is None:
            continue
        af = addr_form(nd, ins[i])
        if af and af[0] == "base":
            o16 = af[2] & ~15
            lo, hi = fb.get(af[1], [o16, o16])
            fb[af[1]] = [min(lo, o16), max(hi, o16)]
            fast_nodes[i] = (af[1], o16)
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
    # the nodes a guarded store can precede (k_pd can be set only at those stores): before them the pool is clean by construction, no flag test is needed
    # (the kernels with their own pool settings only: 0x46D0 and 0x6740 keep the test on every pool-pattern shuffle)
    dirty = set()
    work = [j for i in guard_store for j in succ[i]]
    while work:
        j = work.pop()
        if j not in dirty:
            dirty.add(j)
            work.extend(succ[j])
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
                        import dflow217 as DFm
                        da = DFm.lanemask(dsin[i].get(nd.args[0], (DFm.ALLX, False))[0]) if dsin is not None and dsin[i] is not None and DFm.is_name(nd.args[0]) else 0
                        db = DFm.lanemask(dsin[i].get(nd.args[1], (DFm.ALLX, False))[0]) if dsin is not None and dsin[i] is not None and DFm.is_name(nd.args[1]) else 0
                        SA = "K_FL(%s, %s)" % (A, keep4(da)) if da else A      # the slow arm is the byte-level helper: raw lanes flushed first
                        SB = "K_FL(%s, %s)" % (B, keep4(db)) if db else B
                        if not F.SFX:
                            f = "k_pd ? spu_shufb(%s, %s, %s) : %s" % (SA, SB, cexpr(nd.args[2]), f)
                            cnt["  (of which pool-pattern, guarded)"] += 1
                        elif i in dirty:       # (the arms on lines of their own: a line count of the compiled code then charges the arm that ran)
                            f = "__builtin_expect(k_pd != 0, 0)\n        ? k_slow_shufb(%s, %s, %s)\n        : %s" % (SA, SB, cexpr(nd.args[2]), f)
                            cnt["  (of which pool-pattern, guarded)"] += 1
                        else:
                            cnt["  (of which pool-pattern, no guard needed: no store of unknown address before it)"] += 1
                    text[i] = "    %s = %s;" % (d, f)
        elif op == "spu_rotqbyi" and int(nd.args[1], 0) % 4 == 0:
            amt = int(nd.args[1], 0) & 15
            A = cexpr(nd.args[0])
            text[i] = "    %s = %s;" % (d, A if amt == 0 else "K_ROTW(%s, %d)" % (A, amt // 4))
            cnt["rotqbyi by whole words -> lane rotate"] += 1
        elif op == "spu_rotqby":
            m = F.w0mod16(g(nd.args[1]))
            if m and F.SFX and g(nd.args[1])[0] == "C" and g(nd.args[1])[3] == "pool":
                m = None                                   # (a rotate amount read from the pool has no guard: left to the lifted helper)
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
    notes.append("folds: %s" % dict(cnt))
    notes.append("stores: %s" % dict(nstore))
    # ---- header and function
    w("/* GENERATED by switch/natives/job217_gen_fast.py from the lifted %s function 0x%s: do not edit; rerun the generator. */" % (MOD, entry))
    w("/* The FAST variant of job217_k_%s.inc (PS3_J217_FAST): the same statements in the same order, with (1) every local-store access of an entry base + a constant"
      " through a pointer made once at the entry (no per-access address arithmetic or mask; the range and the alignment of the base are checked once, a call that fails them is declined),"
      " (2) the speculative runs' failure counters and the cap read through locals, (3) spu_fi as K_FI (job217_fast.h). Include it AFTER job217_k_%s.inc (the helpers and the pool come from there). */" % (entry, entry))
    for nline in notes:
        if nline.startswith(("source:", "folds:", "stores:", "deferred", "call 0x", "pool:", "unreachable")):
            w("/* %s */" % nline)
    nfast = len(fast_nodes)
    w("/* fast accesses: %d of the %d local-store accesses of the function go through the entry-base pointers %s */" % (nfast, sum(1 for nd in nodes if nd.kind == "st" or (nd.kind == "asg" and nd.op == "spu_ls_read128")),
      ", ".join("%s[%d..%d]" % (b_, fb[b_][0], fb[b_][1]) for b_ in sorted(fb, key=lambda x: int(x[1:])))))
    w("static int k_%sf(spu_context* ctx)\n{" % entry)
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
    for b in sorted(sbase, key=lambda x: int(x[1:])):
        lo, hi = sbase[b]
        w("    if (!K_RANGE_OK%s(R[%s]._u32[0], %d, %d)) { K_PRE_FAIL(K_ID_%s); return 0; }   /* the stores at %s%+d..%+d stay clear of the constant pool */" % (F.SFX, b[1:], lo, hi, entry, b, lo, hi))
    if pool_used:
        w("    if (!K_POOL_OK%s(ctx)) { K_PRE_FAIL(K_ID_%s); return 0; }          /* the constant pool holds what the folds assume */" % (F.SFX if F.SFX else "_F", entry))
    fbases = sorted(fb, key=lambda x: int(x[1:]))
    for b in fbases:
        if b not in deps_used:
            w("    if (R[%s]._u32[0] & 15u) { K_PRE_FAIL(K_ID_%s); return 0; }     /* %s is quadword aligned (its accesses are made through a pointer) */" % (b[1:], entry, b))
    for b in fbases:
        lo, hi = fb[b]
        w("    if (!K_RANGE_BOUNDS(R[%s]._u32[0], %d, %d)) { K_PRE_FAIL(K_ID_%s); return 0; }   /* the accesses at %s%+d..%+d stay inside the store */" % (b[1:], lo, hi, entry, b, lo, hi))
    w("    uint8_t* const k_ls = SPU_LS_BASE(ctx);")
    for b in fbases:
        w("    uint8_t* const P_%s = k_ls + (uint32_t)(R[%s]._u32[0] + (uint32_t)(%d));      /* the lowest address the accesses at %s%+d.. reach: every offset below is >= 0 (an immediate) */" % (b, b[1:], fb[b][0], b, fb[b][0]))
    w("    unsigned char* const k_sf = k_spec_fail; const int k_cap = g_spu_spec_cap;       /* the speculation gate: read once */")
    w("    uint32_t k_pd = 0; (void)k_pd;                                        /* set when a store may have reached the pool */")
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
        elif k == "ret":
            for ln in fl_lines(e0):
                w(ln); nfl[1] += 1
            w("    goto %s;" % (nd.target or "nat_exit"))
        elif k == "spec_begin":
            w("    { spu_spec_acc sa = SPU_SPEC_INIT();")
            w("      if (__builtin_expect(k_sf[%d] < k_cap, 1)) {" % nd.n)
        elif k == "spec_commit":
            nfl[1] += len(e0)
            w("        if (__builtin_expect(SPU_SPEC_OK(sa), 1)) { %s%sgoto %sspu_spec_done_%d; }" %
              ("".join("%s = %s; " % (cexpr(d), s) for d, s in nd.commits), "".join(l.strip() + " " for l in fl_lines(e0)), nd.label, nd.n))
            w("        if (k_sf[%d] < 255) k_sf[%d]++;" % (nd.n, nd.n))
            w("      }")
            for ln in fl_lines(e1):
                w(ln); nfl[1] += 1
        elif k == "spec_fail":
            pass
        elif k == "spec_end":
            w("    %sspu_spec_done_%d:; }" % (nd.label, nd.n))
        elif k == "prng":
            w("    j217_model(ctx); R[3] = ctx->gpr[3];")
        elif k == "st":
            if i in fast_nodes:
                b_, o_ = fast_nodes[i]
                w("#ifdef K_VERIFY\n    K_VER_A(%s, E_%s, %d, \"n%d\");\n#endif" % (cexpr(nd.addr), b_, o_, i))
                w("    K_STB(P_%s, %d, %s);" % (b_, o_ - fb[b_][0], cexpr(nd.args[0])))
            elif i in guard_store and pool_used:
                w("    { const uint32_t ka = %s; k_pd |= (uint32_t)(((ka & 0x3FFF0u) - 0x%Xu) < 0x%Xu); spu_ls_write128(ctx, ka, %s); }" %
                  (cexpr(nd.addr), F.POOL_LO, F.POOL_HI - F.POOL_LO, cexpr(nd.args[0])))
            else:
                w("    spu_ls_write128(ctx, %s, %s);" % (cexpr(nd.addr), cexpr(nd.args[0])))
        elif k == "asg":
            if i in text:
                w(text[i])
            elif nd.op == "spu_ls_read128" and i in fast_nodes:
                b_, o_ = fast_nodes[i]
                w("#ifdef K_VERIFY\n    K_VER_A(%s, E_%s, %d, \"n%d\");\n#endif" % (cexpr(nd.addr), b_, o_, i))
                w("    %s = K_LDB(P_%s, %d);" % (cexpr(nd.dst), b_, o_ - fb[b_][0]))
            elif nd.op == "spu_ls_read128":
                w("    %s = spu_ls_read128(ctx, %s);" % (cexpr(nd.dst), cexpr(nd.addr)))
            elif nd.op == "copy":
                w("    %s = %s;" % (cexpr(nd.dst), cexpr(nd.args[0])))
            else:
                args = ", ".join(cexpr(a).replace("&_sa", "&sa") for a in nd.args)
                opn = RAWMAP.get(nd.op, nd.op) if flush_at_on else nd.op
                if opn == "spu_fi":
                    opn = "K_FI"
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
        if k in ("asg", "st", "prng", "spec_begin", "spec_fail", "spec_end", "label"):
            for ln in fl_lines(e0):
                w(ln); nfl[1] += 1
    notes.append("deferred flush of float results: %d flush statements before consumers, %d on edges (lane-precise), spec float ops emitted raw: %s" % (nfl[0], nfl[1], flush_at_on))
    w("nat_exit:")
    for r in stores:
        w("    ctx->gpr[%d] = R[%d];" % (r, r))
    w("    return 1;")
    w("}")
    open(out_path, "w").write("\n".join(L) + "\n")


if __name__ == "__main__":
    main()
