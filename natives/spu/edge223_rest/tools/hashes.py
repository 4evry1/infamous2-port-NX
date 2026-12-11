import hashlib, sys, os
for p in sys.argv[1:]:
    if os.path.isdir(p):
        for r, d, f in sorted(os.walk(p)):
            d.sort()
            for n in sorted(f):
                q = os.path.join(r, n)
                print(hashlib.sha256(open(q, 'rb').read()).hexdigest(), os.path.getsize(q), q)
    else:
        print(hashlib.sha256(open(p, 'rb').read()).hexdigest(), os.path.getsize(p), p)
