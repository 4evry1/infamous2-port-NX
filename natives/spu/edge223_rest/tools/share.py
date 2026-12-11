"""share.py <elf> profile.bin... -- addr addr ... : the share of the workers' busy samples in the given lifted functions of image 223 (self samples)."""
import bisect, re, struct, subprocess, sys
a = sys.argv[1:]
i = a.index("--")
elf, profiles, fns = a[0], a[1:i], {x.upper().zfill(8) for x in a[i + 1:]}
WORKERS = {6, 7, 8, 10, 12}
syms = []
for line in subprocess.run(["nm", "-n", "--defined-only", elf], capture_output=True, text=True).stdout.splitlines():
    p = line.split(None, 2)
    if len(p) == 3 and p[1] in "tTwW":
        syms.append((int(p[0], 16), p[2]))
syms.sort(); starts = [x for x, _ in syms]
handler = next(x for x, n in syms if n == "__libnx_exception_handler")
busy = hit = 0
for path in profiles:
    d = open(path, "rb").read(); _, ref, _, _ = struct.unpack_from("<8sQQQ", d, 0); base = ref - handler
    for k in range((len(d) - 32) // 24):
        t, _, pc, lr = struct.unpack_from("<IIQQ", d, 32 + k * 24)
        if t not in WORKERS: continue
        n = syms[bisect.bisect_right(starts, pc - base) - 1][1]
        if n.startswith("svc"): continue
        busy += 1
        m = re.match(r"jobmod_d0d15ec83992_ea2a0_spu_func_([0-9A-F]{8})$", n)
        if m and m.group(1) in fns: hit += 1
print("busy %d, in the functions %d = %.2f%%" % (busy, hit, 100.0 * hit / busy))
