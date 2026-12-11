"""Profile analysis for image 223: per-function self share of worker busy time, callers by LR.
usage: prof.py <elf> <prefix-regex> profile.bin [...]   (worker threads 6 7 8 10 12 only)"""
import bisect, collections, re, struct, subprocess, sys
elf, pat = sys.argv[1], re.compile(sys.argv[2]); profiles = sys.argv[3:]
WORKERS = {6, 7, 8, 10, 12}
syms = []
for line in subprocess.run(["nm", "-n", "--defined-only", elf], capture_output=True, text=True).stdout.splitlines():
    p = line.split(None, 2)
    if len(p) == 3 and p[1] in "tTwW":
        syms.append((int(p[0], 16), p[2]))
syms.sort(); starts = [x for x, _ in syms]
handler = next(x for x, n in syms if n == "__libnx_exception_handler")
def name(o):
    k = bisect.bisect_right(starts, o) - 1
    return syms[k][1] if k >= 0 else "?"
tot = 0; busy = 0
selfc = collections.Counter(); callers = collections.defaultdict(collections.Counter)
for path in profiles:
    d = open(path, "rb").read(); _, ref, _, _ = struct.unpack_from("<8sQQQ", d, 0); base = ref - handler
    for i in range((len(d) - 32) // 24):
        t, _, pc, lr = struct.unpack_from("<IIQQ", d, 32 + i * 24)
        if t not in WORKERS: continue
        tot += 1
        n = name(pc - base)
        if n.startswith("svc"): continue
        busy += 1
        selfc[n] += 1
        callers[n][name(lr - base)] += 1
print("worker samples %d busy %d" % (tot, busy))
rows = [(v, n) for n, v in selfc.items() if pat.search(n)]
rows.sort(reverse=True)
s = 0
for v, n in rows[:60]:
    top = ", ".join("%s %d" % (k[-30:], x) for k, x in callers[n].most_common(3))
    print("%6.2f%%  %5d  %-62s <- %s" % (100.0 * v / busy, v, n[-62:], top))
print("matching total %.2f%%" % (100.0 * sum(v for v, _ in rows) / busy))
