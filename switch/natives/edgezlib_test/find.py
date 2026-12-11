#!/usr/bin/env python3
"""find.py FILE REGEX [CTX_AFTER] [CTX_BEFORE] [MAXHITS] -- print matching lines with line numbers and context."""
import re, sys
f, rx = sys.argv[1], sys.argv[2]
after = int(sys.argv[3]) if len(sys.argv) > 3 else 0
before = int(sys.argv[4]) if len(sys.argv) > 4 else 0
maxhits = int(sys.argv[5]) if len(sys.argv) > 5 else 60
lines = open(f, errors='replace').read().split('\n')
r = re.compile(rx)
hits = 0
last = -1
for i, l in enumerate(lines):
    if r.search(l):
        hits += 1
        if hits > maxhits:
            print('... more hits'); break
        lo = max(i - before, last + 1); hi = min(len(lines), i + after + 1)
        if lo > last + 1 and last >= 0: print('--')
        for j in range(lo, hi):
            print('%d:%s' % (j + 1, lines[j][:400]))
        last = hi - 1
