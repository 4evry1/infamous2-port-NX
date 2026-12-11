"""liftparse.py -- parse a lifted SPU module (spu_recomp.c) into per-function CFGs of register uses / defs.

Used by liveproof.py.  The lifted code is regular C: ctx->gpr[N] are the architectural registers, Lx_y / _nN are function locals
(never visible to another function), control flow is goto / if-goto / structured if-blocks (speculative float runs) / call blocks.

Every statement is classified; anything that is not understood is recorded in Module.unclassified (the proof requires it to be empty
or reviewed), nothing is silently skipped.
"""
import re, sys, json, collections

GPR = re.compile(r"ctx->gpr\[(\d+)\]")
FNREF = re.compile(r"\w+_spu_func_([0-9A-Fa-f]{8})\b")
LOC = re.compile(r"\bgoto (\w+);")
ASSIGN_G = re.compile(r"^ctx->gpr\[(\d+)\]\s*=\s*(.*)$", re.S)
ASSIGN_LOCAL = re.compile(r"^(?:L\d+_\d+|_n\d+|_tg|_si|_sa)\s*=\s*(.*)$", re.S)


class Node:
    __slots__ = ("kind", "uses", "defs", "pdefs", "target", "succ", "text", "line", "label", "const_goto")

    def __init__(self, kind, text="", line=0):
        self.kind = kind          # stmt cond goto call icall tail ret ijmp halt
        self.uses = set()
        self.defs = set()         # full register writes
        self.pdefs = set()        # partial writes (do not kill)
        self.target = None        # callee / tail target address (int) or label name
        self.succ = []            # successor node indices inside the function
        self.text = text
        self.line = line
        self.label = None
        self.const_goto = None


class Func:
    def __init__(self, addr, first_line):
        self.addr = addr
        self.first_line = first_line
        self.nodes = []
        self.labels = {}


class Module:
    def __init__(self):
        self.funcs = {}
        self.unclassified = []
        self.hooks = collections.defaultdict(list)


def strip_comments(s):
    return re.sub(r"/\*.*?\*/", " ", s, flags=re.S)


def tokenize(text, line0):
    """yield (kind, text, line) with kind in '{', '}', 'stmt', 'if', 'label'"""
    i, n = 0, len(text)
    line = line0
    cur = []
    par = 0
    toks = []
    def flush():
        s = "".join(cur).strip()
        cur.clear()
        return s
    while i < n:
        c = text[i]
        if c == "\n":
            line += 1
        if par == 0 and c in "{}":
            s = flush()
            if s:
                toks.append(("stmt", s, line))
            toks.append((c, c, line))
            i += 1
            continue
        if c == "(":
            par += 1
        elif c == ")":
            par -= 1
        if par == 0 and c == ";":
            s = flush()
            if s:
                toks.append(("stmt", s, line))
            i += 1
            continue
        cur.append(c)
        i += 1
    s = flush()
    if s:
        toks.append(("stmt", s, line))
    return toks


def parse_stmt_text(s):
    """classify one simple statement (no braces): returns (kind, uses, defs, pdefs, target, label, const_goto, ok)"""
    s = " ".join(s.split())
    uses, defs, pdefs = set(), set(), set()
    m = ASSIGN_G.match(s)
    if m:
        defs.add(int(m.group(1)))
        rhs = m.group(2)
        uses |= {int(x) for x in GPR.findall(rhs)}
        return ("stmt", uses, defs, pdefs, None, None, None, True)
    # partial write: ctx->gpr[N]._u32[k] = ...
    m = re.match(r"^ctx->gpr\[(\d+)\]\._u\d+\[\d+\]\s*=\s*(.*)$", s, re.S)
    if m:
        pdefs.add(int(m.group(1)))
        uses |= {int(x) for x in GPR.findall(m.group(2))}
        return ("stmt", uses, defs, pdefs, None, None, None, True)
    m = ASSIGN_LOCAL.match(s)
    if m:
        uses |= {int(x) for x in GPR.findall(m.group(1))}
        return ("stmt", uses, defs, pdefs, None, None, None, True)
    return None


def classify_simple(s):
    s = " ".join(s.split())
    uses = {int(x) for x in GPR.findall(s)}
    if s.startswith("goto "):
        return ("goto", set(), set(), set(), None, LOC.search(s + ";").group(1), None, True)
    if re.match(r"^SPU_RET\(ctx\)$", s):
        return ("ret", set(), set(), set(), None, None, None, True)
    m = re.match(r"^SPU_DIRECT\(ctx, (0x[0-9A-Fa-f]+), (\w+)\)$", s)
    if m:
        f = FNREF.search(m.group(2))
        return ("tail", set(), set(), set(), int(f.group(1), 16), None, None, True)
    m = re.match(r"^(\w+_spu_func_[0-9A-Fa-f]{8})\(ctx\)$", s)
    if m:
        f = FNREF.search(m.group(1))
        return ("call", set(), set(), set(), int(f.group(1), 16), None, None, True)
    if s == "spu_indirect_branch(ctx)":
        return ("icall", set(), set(), set(), None, None, None, True)
    r = parse_stmt_text(s)
    if r:
        return r
    # simple side-effect statements that read registers but write none
    if re.match(r"^spu_(ls_write128|wrch|stop|halt|ls_write\w*|mfc\w*|sync|dsync|nop|lnop)\(", s) or s.startswith(("ctx->host_depth", "ctx->image_id", "ctx->int_enable", "spu_img_restore", "spu_drain_call", "int32_t _si", "uint32_t _tg", "u128 ", "spu_spec_acc", "if (spu_spec_fail", "spu_spec_fail", "ctx->stop_code", "ctx->status", "ctx->pc =", "g_spu_", "extern ", "fprintf", "return", "(void)")):
        if s.startswith("uint32_t _tg"):
            return ("stmt", uses, set(), set(), None, "_tg", None, True)
        if s.startswith("ctx->pc =") and "ctx->gpr" in s:
            return ("stmt", uses, set(), set(), None, "pc", None, True)
        return ("stmt", uses, set(), set(), None, None, None, True)
    if s.startswith("_n") or re.match(r"^\w+\s*=\s*", s):
        r2 = re.match(r"^(\w+)\s*=\s*(.*)$", s, re.S)
        if r2 and not r2.group(1).startswith("ctx"):
            return ("stmt", {int(x) for x in GPR.findall(r2.group(2))}, set(), set(), None, None, None, True)
    return ("stmt", uses, set(), set(), None, None, None, False)


def parse_module(path):
    L = open(path, errors="replace").read().split("\n")
    M = Module()
    starts = []
    pat = re.compile(r"^(?:static\s+)?void\s+\w+_spu_func_([0-9A-Fa-f]{8})\s*\(")
    for i, l in enumerate(L):
        m = pat.match(l)
        if m:
            starts.append((i, int(m.group(1), 16)))
    for k, (i, addr) in enumerate(starts):
        j = starts[k + 1][0] if k + 1 < len(starts) else len(L)
        body = "\n".join(L[i + 1:j])
        # cut at the end of the function table etc.: functions end with a line '}' at column 0
        e = body.find("\n}\n")
        if e >= 0:
            body = body[:e]
        F = Func(addr, i + 1)
        build_func(M, F, strip_comments(body), i + 2)
        M.funcs[addr] = F
    return M


def build_func(M, F, body, line0):
    toks = tokenize(body, line0)
    pos = 0
    nodes = F.nodes
    pending_labels = []

    def add(node):
        for lb in pending_labels:
            F.labels[lb] = len(nodes)
        pending_labels.clear()
        nodes.append(node)
        return len(nodes) - 1

    # recursive descent producing nodes in order; returns nothing.  A conditional construct adds a 'cond' node whose succ are
    # [index after cond (then-branch start), index after the then-branch] patched when the then-branch is complete.
    def parse_block_items(stop_on_close):
        nonlocal pos
        while pos < len(toks):
            kind, txt, line = toks[pos]
            if kind == "}":
                if stop_on_close:
                    return
                pos += 1
                continue
            parse_item()

    def parse_item():
        nonlocal pos
        kind, txt, line = toks[pos]
        if kind == "{":
            pos += 1
            parse_block_items(True)
            if pos < len(toks) and toks[pos][0] == "}":
                pos += 1
            return
        if kind == "}":
            pos += 1
            return
        s = " ".join(txt.split())
        # declarations and labels
        if re.match(r"^u128 ", s) or s.startswith("spu_spec_acc "):
            pos += 1
            return
        # label (possibly with trailing text)
        m = re.match(r"^(\w+):(.*)$", s)
        if m and not s.startswith(("case ", "default", "ctx", "if ")) and m.group(1) not in ("ctx",) and "?" not in s.split(":")[0]:
            pending_labels.append(m.group(1))
            rest = m.group(2).strip()
            if rest:
                toks[pos] = ("stmt", rest, line)
            else:
                pos += 1
            return
        if s.startswith("if ") or s.startswith("if("):
            # find the end of the condition (balanced parens)
            d, k = 0, s.index("(")
            for k2 in range(k, len(s)):
                if s[k2] == "(":
                    d += 1
                elif s[k2] == ")":
                    d -= 1
                    if d == 0:
                        break
            cond = s[k + 1:k2]
            rest = s[k2 + 1:].strip()
            cu = {int(x) for x in GPR.findall(cond)}
            n = Node("cond", s, line)
            n.uses = cu
            ci = add(n)
            if rest:
                # inline then-statement: 'goto X' or a simple stmt
                toks[pos] = ("stmt", rest, line)
            else:
                pos += 1
            before = len(nodes)
            # then branch: either a block or a single item
            if pos < len(toks) and toks[pos][0] == "{":
                pos += 1
                parse_block_items(True)
                if pos < len(toks) and toks[pos][0] == "}":
                    pos += 1
            else:
                parse_item()
            n.succ = [ci + 1]       # the then-branch (may be empty -> falls to the next node anyway)
            n.label = ("join", len(nodes))   # the false edge goes to the first node after the branch
            # if the then-branch was empty, both edges are the same
            return
        c = classify_simple(s)
        kind2, uses, defs, pdefs, target, label, cg, ok = c
        n = Node(kind2, s, line)
        n.uses, n.defs, n.pdefs, n.target = uses, defs, pdefs, target
        if kind2 == "goto":
            n.label = label
        if not ok:
            M.unclassified.append((F.addr, line, s[:160]))
        # 'return' statements that end an indirect branch / stop
        if s.startswith("return"):
            n.kind = "halt" if not any(x.kind == "ijmp" for x in nodes[-1:]) else "stmt"
        # classify the indirect-branch idiom: ctx->pc = <reg>; ... g_spu_trampoline_fn = spu_indirect_branch; return;
        if s.startswith("g_spu_trampoline_fn") or s.startswith("ctx->tramp_fn"):
            n.kind = "ijmp"
        if label == "pc":
            n.kind = "stmt"
        if s.startswith("if (__builtin_expect(ctx->pc ==") or "SPU_CONST_BI_OK" in s:
            m2 = re.search(r"goto (loc_\w+)", s)
            if m2:
                n.kind = "cond"
                n.label = ("goto", m2.group(1))
        add(n)
        pos += 1

    parse_block_items(False)
    # attach leftover labels to a terminal pseudo node
    if pending_labels:
        n = Node("stmt", "<end>")
        add(n)
    # patch edges
    for i, n in enumerate(nodes):
        if n.kind == "cond":
            lab = n.label
            if isinstance(lab, tuple) and lab[0] == "join":
                n.succ = sorted({i + 1, lab[1]})
                n.label = None
            elif isinstance(lab, tuple) and lab[0] == "goto":
                n.succ = sorted({i + 1})
                n.const_goto = lab[1]
        elif n.kind == "goto":
            n.succ = []
            n.const_goto = n.label
        elif n.kind in ("stmt", "call", "icall"):
            n.succ = [i + 1] if i + 1 < len(nodes) else []
        elif n.kind in ("tail", "ret", "ijmp", "halt"):
            n.succ = []
    # cond nodes of the form 'if (X) goto L;' (the then-branch is the goto node, handled as a goto node following): fine.
    # resolve the const gotos
    for i, n in enumerate(nodes):
        if n.const_goto:
            if n.const_goto in F.labels:
                tgt = F.labels[n.const_goto]
                if n.kind == "goto":
                    n.succ = [tgt]
                else:
                    n.succ = sorted(set(n.succ) | {tgt})
            else:
                M.unclassified.append((F.addr, n.line, "goto to unknown label " + str(n.const_goto)))
    # a cond node whose then-branch holds a tail / ret keeps both edges (then = the tail node, join = after)


def summarize(M):
    kinds = collections.Counter()
    for F in M.funcs.values():
        for n in F.nodes:
            kinds[n.kind] += 1
    return kinds


if __name__ == "__main__":
    M = parse_module(sys.argv[1])
    print(len(M.funcs), "functions", dict(summarize(M)))
    print("unclassified:", len(M.unclassified))
    for u in M.unclassified[:60]:
        print("  %08X line %d: %s" % u)
