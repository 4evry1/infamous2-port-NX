#!/usr/bin/env python3
"""vk_threaded_edge.py <binary> <seed-from> <seed-to> <iters> [--out dir]: test_vk_threaded --edge over a matrix of settings.
Each run: the Edge program once without the recorder (the reference) and three times through it; the fake driver's call log
(with every submit's command buffers and every row the GPU model read) must equal the reference's and the GPU model must find
no violation. EDGE_FAILFAST=1: stop a configuration at its first failing seed (mutant runs). BTH_ALARM_S: seconds before a hung
run is killed."""
import os, subprocess, sys, re
binary, s_from, s_to, iters = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
out = sys.argv[6] if len(sys.argv) > 6 and sys.argv[5] == '--out' else '/tmp'
ENV0 = {k: v for k, v in os.environ.items() if not k.startswith('PS3RECOMP_') and not k.startswith('BTH_')}
ENV0['BTH_ALARM_S'] = os.environ.get('BTH_ALARM_S', '100')
T = {'PS3RECOMP_VK_THREADED': '1'}
CONFIGS = [
    ('async present', {}),
    ('sync present', {'BTH_EDGE_ASYNC': '0'}),
    ('async, ring 1 MB (big pushes go direct)', {'PS3RECOMP_VK_TQ_RING_MB': '1'}),
    ('sync, ring 1 MB', {'BTH_EDGE_ASYNC': '0', 'PS3RECOMP_VK_TQ_RING_MB': '1'}),
    ('async, slow driver 5us', {'BTH_DELAY_NS': '5000'}),
    ('async, slow driver 20us, ring 1 MB', {'BTH_DELAY_NS': '20000', 'PS3RECOMP_VK_TQ_RING_MB': '1'}),
    ('async, idle gaps (worker sleeps)', {'BTH_IDLE_US': '3000'}),
    ('async, idle gaps, no spin', {'BTH_IDLE_US': '3000', 'PS3RECOMP_VK_TQ_SPIN_US': '0', 'PS3RECOMP_VK_TQ_PSPIN_US': '0'}),
    ('async, drainer thread', {'BTH_DRAINER': '1'}),
    ('sync, drainer thread, idle', {'BTH_EDGE_ASYNC': '0', 'BTH_DRAINER': '1', 'BTH_IDLE_US': '2000'}),
    ('async, slot-filling (jobs refused)', {'BTH_EDGE_FULL': '1'}),
    ('sync, slot-filling, slow driver', {'BTH_EDGE_FULL': '1', 'BTH_EDGE_ASYNC': '0', 'BTH_DELAY_NS': '2000'}),
    ('async: ring 1 MB drainer idle slow', {'PS3RECOMP_VK_TQ_RING_MB': '1', 'BTH_DRAINER': '1', 'BTH_IDLE_US': '2000', 'BTH_DELAY_NS': '5000'}),
    # one very long frame: the ring (1 MB) fills before the frame's dispatch record and the present record are queued
    ('async, one long frame, ring 1 MB (ring full)', {'BTH_EDGE_FULL': '1', 'PS3RECOMP_VK_TQ_RING_MB': '1', 'BTH_DELAY_NS': '5000'}),
    ('sync, one long frame, ring 1 MB (ring full)', {'BTH_EDGE_FULL': '1', 'BTH_EDGE_ASYNC': '0', 'PS3RECOMP_VK_TQ_RING_MB': '1', 'BTH_DELAY_NS': '5000'}),
]
bad = 0
for name, env in CONFIGS:
    runs = ok = 0
    cyc = calls = onw = subm = disp = rows = viol = jobs = pres = refused = full = 0
    for seed in range(s_from, s_to + 1):
        if os.environ.get('EDGE_FAILFAST') and runs > ok: break   # mutant runs: one failing run per config is enough
        e = dict(ENV0); e.update(T); e.update(env)
        n = int(iters)
        try:
            p = subprocess.run([binary, '--edge', str(n), str(seed)], env=e, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=130)
            txt = p.stdout.decode('utf8', 'replace'); rc = p.returncode
        except subprocess.TimeoutExpired:
            txt = 'TIMEOUT'; rc = 124
        runs += 1
        good = rc == 0 and 'EDGE_OK' in txt and 'ThreadSanitizer' not in txt and 'DIFFERENT' not in txt and '[FAIL]' not in txt
        for m in re.finditer(r'edge cycle \d+: (\d+) calls \((\d+) on the worker\), log \w+ vs \w+ direct, GPU model (\d+) submits (\d+) dispatches (\d+) rows (\d+) draws, '
                             r'violations (\d+) .*?jobs (\d+) dispatches \d+ refused-for-room (\d+), presents (\d+)/\d+, records \d+ drains \d+ ring-full (\d+)', txt):
            cyc += 1; calls += int(m.group(1)); onw += int(m.group(2)); subm += int(m.group(3)); disp += int(m.group(4)); rows += int(m.group(5))
            viol += int(m.group(7)); jobs += int(m.group(8)); refused += int(m.group(9)); pres += int(m.group(10)); full = max(full, int(m.group(11)))
        if good: ok += 1
        else:
            bad += 1
            fn = f'{out}/edgefail.{name.split()[0]}.{seed}.txt'
            open(fn, 'w').write(txt)
            print(f'FAIL {name} seed {seed} rc={rc} (kept {fn})')
    print(f'{name:44} runs {runs:3} ok {ok:3} cycles {cyc:4} calls {calls:9} on worker {onw:9} submits {subm:6} dispatches {disp:6} rows filled {rows:9} '
          f'jobs {jobs:7} refused-for-room {refused:6} presents {pres:5} violations {viol} max ring-full waits {full}')
print('EDGE_MATRIX_OK' if not bad else f'EDGE_MATRIX_FAIL {bad}')
sys.exit(1 if bad else 0)
