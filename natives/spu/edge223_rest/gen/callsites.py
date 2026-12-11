#!/usr/bin/env python3
"""callsites.py <lifted spu_recomp.c> <callee hex> <caller hex>...: the registers live after every call of <callee> in the given callers
(machine-checked liveness over the lifted statements, the module's own callee closure, liveness.py's analysis with lv223.py's statement forms; a
tail jump SPU_DIRECT is a call that does not fall through). A native leaves r2 and r4..r79 as they were at its entry where the lifted
function would have changed them: that is exact only if none of them is live after any call site. r0, r1, r3 and r80..r127 are set as
the lifted function leaves them (the native's exit stores them).
Prints per call site the live-after registers and the verdict; exit 1 when a volatile register is live.
With --all it also lists the callers it finds itself (every function of the module that calls <callee>) and checks them all."""
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import liveness as LV
import lv223

MOD = lv223.MOD


def main():
    args = [a for a in sys.argv[1:] if a != "--all"]
    path, callee = args[0], args[1].upper().zfill(8)
    lines = open(path, errors="replace").read().split("\n")
    spans = LV.functions(lines, MOD)
    lv223.load(path)
    callers = [c.upper().zfill(8) for c in args[2:]]
    if "--all" in sys.argv:
        for a in sorted(spans):
            if a != callee and a not in callers:
                f = lv223.fn(a)
                if any(st["kind"] == "call" and st["callee"] == callee for st in f.stmts):
                    callers.append(a)
        print("callers found: %s" % " ".join(callers))
    for c in callers:
        lv223.fn(c)
    fns = lv223._FNS
    memo = {}
    bad = False
    allowed_vol = (set(range(4, 80)) | {2}) - set(int(x) for x in os.environ.get("MATCHED", "").split(",") if x)
    for c in callers:
        fn = fns[c]
        live = LV.analyse(fns, fn, memo)
        for i, st in enumerate(fn.stmts):
            if st["kind"] == "call" and st["callee"] == callee:
                out = set()
                for j in ([i + 1] if st["fall"] and i + 1 < len(fn.stmts) else []):
                    out |= live[j]
                # statements that are targets of nothing else: live-out of a call is live_in of the next statement (a call has no other successor)
                regs = sorted(x for x in out if isinstance(x, int))
                loc = sorted(x for x in out if not isinstance(x, int))
                vol = sorted(x for x in regs if x in allowed_vol)
                print("%s statement %d: live after the call: %s%s -> volatile registers live: %s" % (
                    c, i, " ".join("r%d" % x for x in regs), (" + locals " + " ".join(loc)) if loc else "", vol if vol else "none"))
                if vol or loc:
                    bad = True
    print("VERDICT: %s" % ("a volatile register is live after a call site" if bad else "no volatile register (r2, r4..r79) is live after any call site"))
    sys.exit(1 if bad else 0)


main()
