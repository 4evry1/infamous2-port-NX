#!/usr/bin/env python3
import sys, collections
rows = [l.rstrip('\n').split('\t') for l in open(sys.argv[1])]
c = collections.Counter()
tc = tu = 0
big = 0
for p, off, cs, us, ei in rows:
    cs = int(cs); us = int(us)
    tc += cs; tu += us
    c[us] += 1
    if cs > 0x10000 or us > 0x10000: big += 1
print('blocks', len(rows), 'compressed bytes %.1f MB' % (tc / 1e6), 'uncompressed %.1f MB' % (tu / 1e6), 'ratio %.2f' % (tu / tc))
print('uncompressed size == 65536:', c[65536], ' others:', len(rows) - c[65536], ' blocks over 64KB either side:', big)
print('min/max compressed', min(int(r[2]) for r in rows), max(int(r[2]) for r in rows))
us = sorted(int(r[3]) for r in rows)
print('uncompressed size quantiles', [us[int(len(us) * q)] for q in (0.01, 0.1, 0.5, 0.9, 0.99)])
