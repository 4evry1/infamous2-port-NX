"""a64stat.py <objdump -d output>: per function instruction counts; mnemonic histogram of the function k_46D0"""
import collections, re, sys
cur = None; cnt = collections.Counter(); mn = collections.defaultdict(collections.Counter)
for l in open(sys.argv[1]):
    m = re.match(r"^[0-9a-f]+ <(.+)>:", l)
    if m:
        cur = m.group(1); continue
    m = re.match(r"^\s+[0-9a-f]+:\s+(\S+)", l)
    if m and cur:
        cnt[cur] += 1; mn[cur][m.group(1)] += 1
for k, v in cnt.most_common(8):
    print("%-50s %7d instructions" % (k, v))
k = [x for x in cnt if x.endswith("k_46D0")]
if k:
    h = mn[k[0]]
    print("k_46D0 mnemonics:", ", ".join("%s %d" % kv for kv in h.most_common(24)))
