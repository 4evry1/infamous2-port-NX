#!/usr/bin/env python3
"""patch_ppu_hooks.py -- put the hook slots of the native WWS job runner into the EXISTING PPU lift (idempotent).

    python3 -I patch_ppu_hooks.py <ppu_recomp_007.cpp> [--check] [--remove]

A full PPU lift emits a run-time hook slot for every function entry that switch/hooks-switch.txt lists (PPU_HOOK_FILE_EXTRA,
switch/scripts/lift.sh): the function is renamed func_XXXXXXXX_lifted, and a wrapper with the old name follows it:

    static ppu_hook_fn volatile s_ppu_hook_XXXXXXXX;
    static const int s_ppu_hook_XXXXXXXX_reg = ppu_hook_register(0xXXXXXXXXu, &s_ppu_hook_XXXXXXXX);
    void func_XXXXXXXX(ppu_context* ctx) { ppu_hook_fn _h = s_ppu_hook_XXXXXXXX; if (__builtin_expect(_h != 0, 0)) { _h(ctx, func_XXXXXXXX_lifted); return; } func_XXXXXXXX_lifted(ctx); }

For a lift that already exists (the one in port-switch-i/recompiled was made before the runner's four slots were added to
hooks-switch.txt) this script writes the very same text for the four functions of the WWS job manager, so no re-lift is needed:

    0x0038AC78  flush            (the runner takes ownership of a manager here)
    0x0038B43C  token wait
    0x0038AA14  array wait       (also reached from the swap 0x38AE0C and the reset 0x38BA78)
    0x0038AAB8  arena wait

All four are defined in port-switch-i/recompiled/ppu_recomp_007.cpp, which is the only file this script changes. The callers
(other TUs) call func_XXXXXXXX, which is now the wrapper, and need no change; the function table entries point at the wrapper
too. An empty slot costs one load and a never-taken branch per call, and with PS3_WWS_NATIVE unset nothing is ever put in a slot.
The token test 0x38ABF8 already has its slot in this lift (shared with PS3_MAIN_SCAN_NATIVE): not touched.

Idempotent: a function that has the wrapper is left alone. --check changes nothing and exits 1 if a function lacks its slot.
--remove puts the original text back. Stops (exit 1, file untouched) on anything it does not expect: a missing or duplicated
definition, a function that has only half of the text, a function that does not end with a closing brace in column 0.
A later full lift with hooks-switch.txt emits the same text itself; run on that output the script finds every slot and does nothing."""
import os
import re
import sys

ADDRS = [0x0038AC78, 0x0038B43C, 0x0038AA14, 0x0038AAB8]


def wrapper(a):
    s = "%08X" % a
    return [
        "static ppu_hook_fn volatile s_ppu_hook_%s;" % s,
        "static const int s_ppu_hook_%s_reg = ppu_hook_register(0x%su, &s_ppu_hook_%s);" % (s, s, s),
        "void func_%s(ppu_context* ctx) { ppu_hook_fn _h = s_ppu_hook_%s; if (__builtin_expect(_h != 0, 0)) "
        "{ _h(ctx, func_%s_lifted); return; } func_%s_lifted(ctx); }" % (s, s, s, s),
    ]


def fail(msg):
    sys.exit("FAIL: " + msg)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    flags = [a for a in sys.argv[1:] if a.startswith("--")]
    if len(args) != 1 or any(f not in ("--check", "--remove") for f in flags):
        sys.exit(__doc__)
    path = args[0]
    check, remove = "--check" in flags, "--remove" in flags
    raw = open(path, "rb").read()
    text = raw.decode("latin-1")
    nl = "\r\n" if "\r\n" in text[:200000] else "\n"
    lines = text.split(nl)
    state = {}
    edits = []          # (kind, index, address)
    for a in ADDRS:
        s = "%08X" % a
        plain = "void func_%s(ppu_context* ctx) {" % s
        lifted = "void func_%s_lifted(ppu_context* ctx) {" % s
        w = wrapper(a)
        i_plain = [i for i, l in enumerate(lines) if l == plain]
        i_lifted = [i for i, l in enumerate(lines) if l == lifted]
        i_wrap = [i for i, l in enumerate(lines) if l == w[2]]
        if len(i_plain) + len(i_lifted) != 1:
            fail("expected one definition of func_%s, found %d plain and %d _lifted" % (s, len(i_plain), len(i_lifted)))
        if i_lifted:
            head = i_lifted[0]
            end = next((i for i in range(head + 1, len(lines)) if lines[i] == "}"), None)
            if end is None or lines[end + 1:end + 4] != w:
                fail("func_%s_lifted has no complete wrapper after its closing brace (half-patched text?)" % s)
            if len(i_wrap) != 1:
                fail("func_%s: wrapper definition found %d times" % (s, len(i_wrap)))
            state[a] = True
            if remove:
                edits.append(("remove", head, a, end))
        else:
            head = i_plain[0]
            if i_wrap or any(("s_ppu_hook_%s" % s) in l for l in lines[head:head + 4]):
                fail("func_%s has hook text but no _lifted function (unknown shape)" % s)
            end = next((i for i in range(head + 1, len(lines)) if lines[i] == "}"), None)
            if end is None:
                fail("func_%s: no closing brace in column 0" % s)
            nh = next((i for i in range(head + 1, len(lines)) if lines[i].startswith("void func_")), len(lines))
            if end > nh:
                fail("func_%s: the closing brace in column 0 is past the next function" % s)
            nxt = lines[end + 1] if end + 1 < len(lines) else ""
            if nxt.strip() != "":
                fail("func_%s: unexpected text after the function: %r" % (s, nxt[:80]))
            state[a] = False
            if not remove:
                edits.append(("add", head, a, end))
    missing = [a for a in ADDRS if not state[a]]
    if check:
        print("%s: %s" % (path, "all four slots present" if not missing else "missing " + " ".join("0x%08X" % a for a in missing)))
        sys.exit(0 if not missing else 1)
    if not edits:
        print("%s: %s" % (path, "slots already absent" if remove else "all four slots already in place"))
        return
    # apply from the bottom up so the indices stay valid
    for kind, head, a, end in sorted(edits, key=lambda e: -e[1]):
        s = "%08X" % a
        if kind == "add":
            lines[head] = "void func_%s_lifted(ppu_context* ctx) {" % s
            lines[end + 1:end + 1] = wrapper(a)
        else:
            lines[head] = "void func_%s(ppu_context* ctx) {" % s
            del lines[end + 1:end + 4]
    out = nl.join(lines).encode("latin-1")
    tmp = path + ".wwshook.tmp"
    with open(tmp, "wb") as f:
        f.write(out)
    os.replace(tmp, path)
    print("%s: %s %s" % (path, "removed" if remove else "put in", " ".join("0x%08X" % a for _, _, a, _ in sorted(edits, key=lambda e: e[1]))))


if __name__ == "__main__":
    main()
