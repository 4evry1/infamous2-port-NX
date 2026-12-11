#!/usr/bin/env python3
"""sum_campaign.py FILE... -- totals of the campaign logs: cases, native took, declined, lifted ok, failures, per generator."""
import re, sys, collections
tot = collections.OrderedDict()
for f in sys.argv[1:]:
    txt = open(f).read()
    blocks = txt.split('=== ')[1:]
    for b in blocks:
        head = b.split('\n', 1)[0]
        m = re.search(r'^(\w+) cases', head)
        mode = re.search(r'PS3_NATIVE_EDGEZLIB=(\d)', head)
        seq = head.startswith('blocks')
        key = ('real-seq' if seq else m.group(1) if m else '?') + (' (check run)' if mode and mode.group(1) == '2' else '')
        c = re.search(r': cases (\d+) \| native took (\d+), declined (\d+) \(lifted returned 0 in (\d+) of', b)
        fl = re.search(r'FAILURES: took-but-wrong (\d+), decline-changed-state (\d+), other (\d+)', b)
        ex = re.search(r'exit (\d+)', head)
        chk = re.search(r'compared (\d+), differ (\d+)', b)
        mis = re.search(r'canonical layout (\d+), odd layout (\d+) \(of them the stream was not taken by zlib: (\d+)\)', b)
        if not c or not fl: continue
        t = tot.setdefault(key, dict(pieces=0, cases=0, took=0, declined=0, lifted_ok=0, bad_took=0, bad_decl=0, other=0, cmp=0, differ=0, miss_stream=0, miss_canon=0, miss_odd=0))
        t['pieces'] += 1
        t['cases'] += int(c.group(1)); t['took'] += int(c.group(2)); t['declined'] += int(c.group(3)); t['lifted_ok'] += int(c.group(4))
        t['bad_took'] += int(fl.group(1)); t['bad_decl'] += int(fl.group(2)); t['other'] += int(fl.group(3))
        if chk: t['cmp'] += int(chk.group(1)); t['differ'] += int(chk.group(2))
        if mis: t['miss_canon'] += int(mis.group(1)); t['miss_odd'] += int(mis.group(2)); t['miss_stream'] += int(mis.group(3))
G = dict(cases=0, took=0, declined=0, lifted_ok=0, bad=0, cmp=0, differ=0, miss_stream=0)
print('%-22s %6s %10s %10s %10s %10s %6s %9s' % ('generator', 'pieces', 'cases', 'native', 'declined', 'lifted-ok', 'FAIL', 'zlib-miss'))
for k, t in tot.items():
    bad = t['bad_took'] + t['bad_decl'] + t['other']
    print('%-22s %6d %10d %10d %10d %10d %6d %9d%s' % (k, t['pieces'], t['cases'], t['took'], t['declined'], t['lifted_ok'], bad, t['miss_stream'],
          ('   check run: compared %d, differ %d' % (t['cmp'], t['differ'])) if t['cmp'] else ''))
    for q, v in (('cases', t['cases']), ('took', t['took']), ('declined', t['declined']), ('lifted_ok', t['lifted_ok']), ('bad', bad), ('cmp', t['cmp']), ('differ', t['differ']), ('miss_stream', t['miss_stream'])): G[q] += v
print('%-22s %6s %10d %10d %10d %10d %6d %9d   check-run compared %d differ %d' % ('TOTAL', '', G['cases'], G['took'], G['declined'], G['lifted_ok'], G['bad'], G['miss_stream'], G['cmp'], G['differ']))
