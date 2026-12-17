"""patch_hook201.py -- put the native hooks of the job-201 effect item into an existing lifted module (idempotent), after checking that the lifted text
is the one the native was generated from.

    python -I patch_hook201.py <lifted spu_recomp.c> [--inc <job201_k_item.inc>] [--check]

natives-switch.txt names `jobmod_14e77a6441c8_e6ce0 0x6D28 0x7840:0x7830 0x7830`, so a full lift emits the hooks itself (spu_lifter.py, SPU_NATIVE_FILE):
right after a function's local declarations, `if (spu_native_entry(ctx, 0x7840u)) { SPU_DIRECT(ctx, 0x7830, <module>_spu_func_00007830); }` (the item
native hands the loop back at its control block) and `if (spu_native_entry(ctx, 0x7830u)) { SPU_RET(ctx); }` (a check run's stop; job201_native.c registers
0x7830 in that mode only, so otherwise this hook finds nothing). For a lift that already exists this puts the very same statements in. A function that has its hook is left alone; a function with a
different hook, or a different head, stops it (exit 1). --check only reports (exit 1 when a hook is missing).

THE TEXT CHECK (before anything is written, also with --check): job201_k_item.inc is generated from the lifted text of 48 functions (its header comment
`source: sha256 of the text of lifted functions 0x4280 0x58C0 ... = <hex>`: the lines of each function between its head and its closing brace, without the lines that
call spu_native_entry, joined by newlines, in that order). This tool computes the same hash over the file it is asked to hook and REFUSES (exit 1, nothing written) when it
differs: the native would then run statements the lift no longer has. The lift step of a build (lift_post.py) stops on that exit status. Regenerate the .inc with
job201_tools/gen201.py and rerun its proofs (run_k201.sh, batch_rep.sh) after a change of the lift. --inc names another .inc (default: ../job201_k_item.inc)."""
import hashlib
import os
import re
import sys

MOD = "jobmod_14e77a6441c8_e6ce0"
HOOKS = {
    0x7840: "        if (spu_native_entry(ctx, 0x7840u)) { SPU_DIRECT(ctx, 0x7830, %s_spu_func_00007830); }" % MOD,
    0x7830: "        if (spu_native_entry(ctx, 0x7830u)) { SPU_RET(ctx); }",
}


def lifted_functions(lines):
    """{address without leading zeros: its lines between the head and the closing brace}, as gen201.py reads them"""
    pat = re.compile(r"^void %s_spu_func_([0-9A-F]{8})\(spu_context\* ctx\) \{$" % MOD)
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


def check_text(lines, inc):
    """None when the lifted text is the one the .inc was generated from, else the reason"""
    if not os.path.exists(inc):
        return "no generated native %s to compare the lifted text with" % inc
    m = re.search(r"^/\* source: sha256 of the text of lifted functions ((?:0x[0-9A-F]+ )+)= ([0-9a-f]{64}) \*/$", open(inc, errors="replace").read(), re.M)
    if not m:
        return "%s has no `source: sha256 of the text of lifted functions` line (not made by gen201.py?)" % inc
    addrs = [a[2:] for a in m.group(1).split()]
    fns = lifted_functions(lines)
    missing = [a for a in addrs if a not in fns]
    if missing:
        return "the lifted file has no function 0x%s of the %d the native was generated from" % (missing[0], len(addrs))
    got = hashlib.sha256("\n".join("\n".join(l for l in fns[a] if "spu_native_entry" not in l) for a in addrs).encode()).hexdigest()
    if got != m.group(2):
        return ("the lifted text of the %d functions the native was generated from has sha256 %s, %s says %s: the lift changed since the native was generated"
                % (len(addrs), got, os.path.basename(inc), m.group(2)))
    return None


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    inc = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "job201_k_item.inc")
    if "--inc" in sys.argv:
        inc = sys.argv[sys.argv.index("--inc") + 1]
        args = [a for a in args if a != inc]
    path = args[0]
    check = "--check" in sys.argv
    lines = open(path, errors="replace").read().split("\n")
    why = check_text(lines, inc)
    if why:
        sys.exit("FAIL: %s: %s (switch/natives/job201_tools/gen201.py regenerates the native; nothing was changed)" % (path, why))
    added = []
    for a, hook in sorted(HOOKS.items()):
        head = "void %s_spu_func_%08X(spu_context* ctx) {" % (MOD, a)
        at = [i for i, l in enumerate(lines) if l == head]
        if len(at) != 1:
            sys.exit("FAIL: expected one definition of %s, found %d" % (head, len(at)))
        i = at[0] + 1
        while lines[i].startswith("    u128 "):
            i += 1
        if lines[i].strip() == hook.strip():
            continue
        if "spu_native_entry" in lines[i]:
            sys.exit("FAIL: function 0x%X has another hook: %s" % (a, lines[i].strip()))
        if not check:
            lines.insert(i, hook)
        added.append(a)
    if added and not check:
        open(path, "w").write("\n".join(lines))
    print("hooks in %s: %s (lifted text matches %s)" % (path, ("%s " % ("missing" if check else "added") + " ".join("0x%X" % a for a in added)) if added else "already there",
                                                        os.path.basename(inc)))
    sys.exit(1 if (added and check) else 0)


main()
