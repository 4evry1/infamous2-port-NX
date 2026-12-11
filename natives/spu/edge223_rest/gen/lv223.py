"""lv223.py -- what a lifted function of the Edge job reads before it writes (its entry reads) and may write, over its whole call closure:
liveness.py's statement-level analysis, with the statement forms of this module added (native hooks, conditional return / tail jump / halt
assertion, constant branch-indirect with an interrupt-enable prefix, stop). Used by gen223k.py for the call-outs and bail-outs of the generated
natives, and by callsites.py for the call-site proof."""
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import liveness as LV

MOD = "jobmod_d0d15ec83992_ea2a0"
TC = re.compile(r"^(?:if \((.*)\) )?\{ SPU_DIRECT\(ctx, 0x[0-9A-F]+, %s_spu_func_([0-9A-F]{8})\); \}$" % MOD)


class Fn2(LV.Fn):
    def stmt(self, s):
        if s.startswith("if (spu_native_entry(") or s.startswith("{ const int _ff = spu_native_entry("):
            return                                    # a native hook: the proof is about the lifted statements
        mh = re.match(r"^if \((.*?)\) \{ extern void spu_halt\(spu_context\*\);", s)
        if mh:                                        # a halt assertion (heqi): reads the condition; the halting path never returns here
            r, _ = LV.reads_writes(mh.group(1))
            self.add(text=s, kind="cond", reads=r, fall=True)
            return
        mr = re.match(r"^if \((.*)\) \{ SPU_RET\(ctx\); \}$", s)
        if mr:                                        # a conditional return: reads the condition, and what a return reads, and may fall through
            r, _ = LV.reads_writes(mr.group(1))
            self.add(text=s, kind="cond", reads=r | set(LV.RETREAD), fall=True)
            return
        mi = re.match(r"^if \((.*)\) \{ (?:ctx->int_enable = \d; )?ctx->pc = ctx->gpr\[(\d+)\]\._u32\[0\]; g_spu_trampoline_fn = spu_indirect_branch; return; \}$", s)
        if mi:                                        # a conditional indirect branch that leaves the function (a return through a register)
            r, _ = LV.reads_writes(mi.group(1))
            self.add(text=s, kind="cond", reads=r | set(LV.RETREAD) | {int(mi.group(2))} | set(LV.ICALL_READ), fall=True)
            return
        if re.match(r"^ctx->stop_code = 0x[0-9A-F]+u; ctx->status = SPU_STATUS_STOPPED_BY_STOP; spu_stop\(ctx\); return;$", s):
            self.add(text=s, kind="ret", reads=set(LV.RETREAD), fall=False)       # a stop: the job ends here (reads what a return reads, conservatively)
            return
        if s == "spu_arch_fence();":
            self.add(text=s, kind="other")
            return
        if re.match(r"^ctx->pc = 0x[0-9A-F]+u; g_spu_trampoline_fn = spu_indirect_branch; return;$", s):
            self.add(text=s, kind="ret", reads=set(LV.RETREAD), fall=False)      # a jump to a constant pc outside the function: leaves it
            return
        mp = re.match(r"^if \(g_spu_patch\[\d+\] == 1\) \{ /\* nop \*/; \} else \{ if \((.*)\) goto (loc_[0-9A-F]+); \}", s)
        if mp:                                        # a run-time patch alternative: either the branch or nothing
            r, _ = LV.reads_writes(mp.group(1))
            self.add(text=s, kind="cond", reads=r, targets=[mp.group(2)])
            return
        m = TC.match(s)
        if m:
            reads = set()
            if m.group(1):
                reads, _ = LV.reads_writes(m.group(1))
            self.add(text=s, kind="call", callee=m.group(2), reads=reads, fall=bool(m.group(1)), tail=True)
            return
        super().stmt(s)


_FNS = {}
_LINES = None
_SPANS = None
_MEMO = {}


def load(path):
    global _LINES, _SPANS
    _LINES = open(path, errors="replace").read().split("\n")
    _SPANS = LV.functions(_LINES, MOD)


def fn(a):
    a = a.upper().zfill(8)
    if a not in _FNS:
        i, e = _SPANS[a]
        _FNS[a] = Fn2(_LINES, a, i, e)
        for st in _FNS[a].stmts:
            if st["kind"] == "call" and st["callee"] not in _FNS:
                fn(st["callee"])
    return _FNS[a]


def entry_reads(a):
    """integer registers (and locals, none across a call) the function reads before writing them"""
    fn(a)
    return {x for x in LV.entry_reads(_FNS, a.upper().zfill(8), _MEMO) if isinstance(x, int)}


def may_write(a, seen=None):
    """registers the function or anything it calls may write (the link register of a call counts)"""
    a = a.upper().zfill(8)
    seen = seen if seen is not None else set()
    if a in seen:
        return set()
    seen.add(a)
    out = set()
    for st in fn(a).stmts:
        out |= {x for x in st["writes"] if isinstance(x, int)}
        if st["kind"] == "call":
            out |= may_write(st["callee"], seen)
    return out
