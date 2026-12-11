#!/usr/bin/env python3
"""vk_threaded_ring.py <binary> <seed-from> <seed-to> <iters> [--out dir]: test_vk_threaded --ring over a matrix of settings.
RING_FAILFAST=1: stop a configuration at its first failing seed. BTH_ALARM_S: seconds before a hung run is killed."""
import os, subprocess, sys, re
binary, s_from, s_to, iters = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
out = sys.argv[6] if len(sys.argv) > 6 and sys.argv[5] == '--out' else '/tmp'
ENV0 = {k: v for k, v in os.environ.items() if not k.startswith('PS3RECOMP_') and not k.startswith('BTH_')}
ENV0['BTH_ALARM_S'] = os.environ.get('BTH_ALARM_S', '100')
T = {'PS3RECOMP_VK_THREADED': '1'}
CONFIGS = [
    ('default', {}),
    ('ring1mb(full ring, big records)', {'PS3RECOMP_VK_TQ_RING_MB': '1'}),
    ('drainer thread', {'BTH_DRAINER': '1'}),
    ('idle gaps (worker sleeps)', {'BTH_IDLE_US': '3000'}),
    ('idle gaps, no spin', {'BTH_IDLE_US': '3000', 'PS3RECOMP_VK_TQ_SPIN_US': '0', 'PS3RECOMP_VK_TQ_PSPIN_US': '0'}),
    ('slow driver 5us, ring1mb', {'BTH_DELAY_NS': '5000', 'PS3RECOMP_VK_TQ_RING_MB': '1'}),
    ('wake threshold 64 KB, idle', {'PS3RECOMP_VK_TQ_WAKE_KB': '64', 'BTH_IDLE_US': '3000'}),
    ('ring full (no syncs, 1 MB, slow)', {'BTH_NOSYNC': '1', 'PS3RECOMP_VK_TQ_RING_MB': '1', 'BTH_DELAY_NS': '3000'}),
    ('ring full + drainer + no spin', {'BTH_NOSYNC': '1', 'PS3RECOMP_VK_TQ_RING_MB': '1', 'BTH_DELAY_NS': '2000', 'BTH_DRAINER': '1', 'PS3RECOMP_VK_TQ_PSPIN_US': '0'}),
    ('all: ring1mb drainer idle slow', {'PS3RECOMP_VK_TQ_RING_MB': '1', 'BTH_DRAINER': '1', 'BTH_IDLE_US': '2000', 'BTH_DELAY_NS': '2000'}),
]
tot = {}
bad = 0
for name, env in CONFIGS:
    runs = ok = 0
    calls = onw = viol = pres = drains = full = wakes = cyc = 0
    for seed in range(s_from, s_to + 1):
        if os.environ.get('RING_FAILFAST') and runs > ok: break   # mutant runs: one failing run per config is enough
        e = dict(ENV0); e.update(T); e.update(env)
        try:
            p = subprocess.run([binary, '--ring', str(int(iters) * (8 if 'ring full' in name else 1)), str(seed)], env=e, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=130)
            txt = p.stdout.decode('utf8', 'replace'); rc = p.returncode
        except subprocess.TimeoutExpired:
            txt = 'TIMEOUT'; rc = 124
        runs += 1
        good = rc == 0 and 'RING_OK' in txt and 'ThreadSanitizer' not in txt and 'DIFFERENT' not in txt
        for m in re.finditer(r'ring cycle \d+: (\d+) calls \((\d+) on the worker\), log \w+ vs \w+ direct, empty-ring violations (\d+), presents (\d+)/\d+ on worker (\d+), records (\d+) drains (\d+) ring-full (\d+) wakes (\d+)', txt):
            cyc += 1; calls += int(m.group(1)); onw += int(m.group(2)); viol += int(m.group(3)); pres += int(m.group(4))
            full = max(full, int(m.group(8)))
        if good: ok += 1
        else:
            bad += 1
            fn = f'{out}/ringfail.{name.split()[0]}.{seed}.txt'
            open(fn, 'w').write(txt)
            print(f'FAIL {name} seed {seed} rc={rc} (kept {fn})')
    print(f'{name:36} runs {runs:3} ok {ok:3}  cycles {cyc:4}  calls {calls:9}  on worker {onw:9}  presents {pres:6}  empty-ring violations {viol}  max ring-full waits in a cycle {full}')
print('RING_MATRIX_OK' if not bad else f'RING_MATRIX_FAIL {bad}')
sys.exit(1 if bad else 0)
