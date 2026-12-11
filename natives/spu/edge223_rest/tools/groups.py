"""groups.py <elf> <lifted.c> profile.bin... : worker-busy share of the lifted Edge functions by owner group (static call graph closures).
groups: G5740 = closure of 5740 (calls) minus natives' bodies; G4DF8; DRV = the driver 5E98 region functions; REST."""
import bisect, collections, re, struct, subprocess, sys
elf, lifted = sys.argv[1], sys.argv[2]; profiles = sys.argv[3:]
MOD = "jobmod_d0d15ec83992_ea2a0"
WORKERS = {6, 7, 8, 10, 12}
L = open(lifted, errors="replace").read().split("\n")
pat = re.compile(r"^void %s_spu_func_([0-9A-F]{8})\(spu_context\* ctx\) \{$" % MOD)
fns = {}; cur = None
for l in L:
    m = pat.match(l)
    if m: cur = m.group(1).lstrip("0") or "0"; fns[cur] = []; continue
    if cur is not None:
        if l == "}": cur = None
        else: fns[cur].append(l)
def callees(a):
    out = set()
    for l in fns[a]:
        for m in re.finditer(r"%s_spu_func_([0-9A-F]{8})\(ctx\)" % MOD, l): out.add(m.group(1).lstrip("0"))
        for m in re.finditer(r"SPU_DIRECT\(ctx, 0x[0-9A-F]+, %s_spu_func_([0-9A-F]{8})\)" % MOD, l): out.add(m.group(1).lstrip("0"))
    return out
NAT = {"4448", "D0A8", "A798", "A3C8", "C7B8", "99E8"}
def closure(root, stop=()):
    seen = set(); todo = [root]
    while todo:
        a = todo.pop()
        if a in seen or a in stop or a not in fns: continue
        seen.add(a)
        if a in NAT: continue
        todo.extend(callees(a))
    return seen
g5740 = closure("5740"); g4df8 = closure("4DF8")
# the driver: 5E98 and the block functions of its region (5EF8..61D8 etc.), without 5740 and 4DF8 closures
drv = set()
for a in fns:
    v = int(a, 16)
    if 0x5E98 <= v <= 0x6238: drv.add(a)
def group(a):
    if a in g5740 and a not in g4df8: return "G5740"
    if a in g4df8 and a not in g5740: return "G4DF8"
    if a in g5740 and a in g4df8: return "SHARED(5740,4DF8)"
    if a in drv: return "DRIVER 5E98.."
    return "other"
syms = []
for line in subprocess.run(["nm", "-n", "--defined-only", elf], capture_output=True, text=True).stdout.splitlines():
    p = line.split(None, 2)
    if len(p) == 3 and p[1] in "tTwW": syms.append((int(p[0], 16), p[2]))
syms.sort(); starts = [x for x, _ in syms]
handler = next(x for x, n in syms if n == "__libnx_exception_handler")
busy = 0; c = collections.Counter(); per = collections.defaultdict(collections.Counter)
for path in profiles:
    d = open(path, "rb").read(); _, ref, _, _ = struct.unpack_from("<8sQQQ", d, 0); base = ref - handler
    for i in range((len(d) - 32) // 24):
        t, _, pc, lr = struct.unpack_from("<IIQQ", d, 32 + i * 24)
        if t not in WORKERS: continue
        k = bisect.bisect_right(starts, pc - base) - 1
        n = syms[k][1]
        if n.startswith("svc"): continue
        busy += 1
        m = re.match(r"%s_spu_func_([0-9A-F]{8})$" % MOD, n)
        if m:
            a = m.group(1).lstrip("0")
            g = group(a); c[g] += 1; per[g][a] += 1
print("busy %d" % busy)
tot = 0
for g, v in c.most_common():
    tot += v
    print("%-22s %5d  %5.2f%%   top: %s" % (g, v, 100.0 * v / busy, ", ".join("%s %.2f" % (a, 100.0 * x / busy) for a, x in per[g].most_common(6))))
print("all lifted 223: %.2f%%" % (100.0 * tot / busy))
