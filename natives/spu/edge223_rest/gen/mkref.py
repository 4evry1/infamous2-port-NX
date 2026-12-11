#!/usr/bin/env python3
"""mkref.py <lifted spu_recomp.c> <out.c> <entry hex>... : the call closure of the given functions of the lifted module, renamed ref_<addr>,
without any native hook: the reference the generated native is compared with."""
import re, sys
MOD = "jobmod_d0d15ec83992_ea2a0"
src, out = sys.argv[1], sys.argv[2]
allfns = "ALL" in sys.argv[3:]
roots = [a.upper().zfill(8) for a in sys.argv[3:] if a != "ALL"]
lines = open(src, errors="replace").read().split("\n")
pat = re.compile(r"^void %s_spu_func_([0-9A-F]{8})\(spu_context\* ctx\) \{$" % MOD)
spans = {}
cur = None
for i, l in enumerate(lines):
    m = pat.match(l)
    if m:
        cur = m.group(1); st = i
    elif l == "}" and cur:
        spans[cur] = (st, i); cur = None
ref = re.compile(MOD + r"_spu_func_([0-9A-F]{8})")
need, todo = set(), list(roots)
while todo:
    a = todo.pop()
    if a in need:
        continue
    need.add(a)
    s, e = spans[a]
    for l in lines[s:e + 1]:
        for m in ref.finditer(l):
            if m.group(1) != a:
                todo.append(m.group(1))
        # trampoline targets: the entry functions the lifted code leaves by (const branch-indirect, ila'd return addresses) and a drain dispatches
        for m in re.finditer(r"SPU_CONST_BI_OK\(ctx, 0x([0-9A-F]+)u\)|spu_ila\(0x([0-9A-F]+)\)", l):
            x = int(m.group(1) or m.group(2), 16)
            if "%08X" % x in spans and "%08X" % x != a:
                todo.append("%08X" % x)
if allfns:
    need = set(spans)
o = ['#include "spu_recomp.h"', '#include "spu_helpers.h"', '#include "spu_patch.h"', "static unsigned char spu_spec_fail[256];",
     "#ifndef REF_NOLOG", '#include "refhook.h"', "#endif"]
o += ["void ref_%s(spu_context* ctx);" % a for a in sorted(need)]
for a in sorted(need):
    s, e = spans[a]
    for l in lines[s:e + 1]:
        if "spu_native_entry" in l:
            continue
        o.append(ref.sub(lambda m: "ref_" + m.group(1), l))
    o.append("")
o.append("typedef struct { uint32_t a; void (*f)(spu_context*); } ref_ent;")
o.append("const ref_ent ref_table[] = {")
o += ["    { 0x%sU, ref_%s }," % (a, a) for a in sorted(need)]
o.append("    { 0, 0 } };")
open(out, "w").write("\n".join(o) + "\n")
print("reference of %s: %d functions: %s" % (",".join(roots), len(need), " ".join(sorted(need))))
