"""patch_hooks.py -- put the native hooks of the enemy-job natives into an existing lifted module (idempotent).

    python -I patch_hooks.py <lifted spu_recomp.c> <module name> <hex addr> [<hex addr> ...]

A full SPU lift emits the hook itself for every address natives-switch.txt names (spu_lifter.py's SPU_NATIVE_FILE): right after the
function's local declarations, `if (spu_native_entry(ctx, 0xADDRu)) { SPU_RET(ctx); }`. A full lift would also wipe the other agents'
patched relocmods, so for a lift that already exists this puts the very same statement in. A function that has it is left alone.
Stops (exit 1) on a missing function, on one that already has a different hook, and on anything else it does not expect."""
import re
import sys


def main():
    path, module, addrs = sys.argv[1], sys.argv[2], [int(a, 16) for a in sys.argv[3:]]
    lines = open(path, errors="replace").read().split("\n")
    added = []
    for a in addrs:
        head = "void %s_spu_func_%08X(spu_context* ctx) {" % (module, a)
        at = [i for i, l in enumerate(lines) if l == head]
        if len(at) != 1:
            sys.exit("FAIL: expected one definition of %s, found %d" % (head, len(at)))
        i = at[0] + 1
        while lines[i].startswith("    u128 "):
            i += 1
        hook = "        if (spu_native_entry(ctx, 0x%Xu)) { SPU_RET(ctx); }" % a
        if lines[i] == hook:
            continue
        if "spu_native_entry" in lines[i]:
            sys.exit("FAIL: function 0x%X has another hook: %s" % (a, lines[i].strip()))
        lines.insert(i, hook)
        added.append(a)
    if added:
        open(path, "w").write("\n".join(lines))
    print("hooks in %s: %s" % (path, ("added " + " ".join("0x%X" % a for a in added)) if added else "already there"))


main()
