#!/usr/bin/env python3
"""Matrix runner for test_vk_threaded (the delta stream behind the real recorder); vk_threaded_host.sh calls it.
usage: vk_threaded_run.py <out-dir> <t-binary> <group> <seed-from> <seed-to> [--base <base-binary>] [--only name,name] [--quiet] [--list]
(--base: the delta test built from the frozen tree, compared with the layer off; BTH_ALARM_S: seconds before a hung run is killed)
group: plain | strict | sw  (sw: the -D__SWITCH__ build: tag_depth_offset, sparse constants, shadow flush)
For every seed the reference run (layer off) is the group's own; every config must give the same main log (the
vbuf_create / image_save lines, which the thunks do not order, are compared as a second log).
"""
import os, subprocess, sys, re, time

out, tbin, group = sys.argv[1], sys.argv[2], sys.argv[3]
s_from, s_to = int(sys.argv[4]), int(sys.argv[5])
base = None; only = None; quiet = False; firstbad = []
args = sys.argv[6:]
while args:
    a = args.pop(0)
    if a == '--base': base = args.pop(0)
    elif a == '--only': only = set(args.pop(0).split(','))
    elif a == '--quiet': quiet = True
os.makedirs(out, exist_ok=True)

G = {
    'plain': {},
    'strict': {'BTH_STRICT': '1'},
    'sw': {'BTH_STRICT': '1', 'BTH_TAG': '1', 'BTH_SPANS': '1', 'PS3RECOMP_VK_SPARSE_CONSTANTS': '1'},
}[group]
T = {'PS3RECOMP_VK_THREADED': '1'}
BT = dict(T, PS3RECOMP_VK_BT='1')
CONFIGS = [
    ('off+replay2', {'PS3RECOMP_RSX_REPLAY': '2'}),
    ('threaded', T),
    ('bt', BT),
    ('bt+replay2', dict(BT, PS3RECOMP_RSX_REPLAY='2')),
    ('bt+nodedup', dict(BT, PS3RECOMP_VK_BT_DEDUP='0')),
    ('bt+delay20us', dict(BT, BTH_DELAY_NS='20000')),
    ('bt+delay20us+hook1', dict(BT, BTH_DELAY_NS='20000', BTH_DRAIN_EVERY='1')),
    ('bt+nohook', dict(BT, BTH_DRAIN_EVERY='0')),
    ('bt+ring1mb', dict(BT, PS3RECOMP_VK_TQ_RING_MB='1')),
    ('bt+nospin', dict(BT, PS3RECOMP_VK_TQ_SPIN_US='0', PS3RECOMP_VK_TQ_PSPIN_US='0')),
    ('bt+wake64k', dict(BT, PS3RECOMP_VK_TQ_WAKE_KB='64')),
    ('bt+delay100us+ring1mb', dict(BT, BTH_DELAY_NS='100000', PS3RECOMP_VK_TQ_RING_MB='1')),
]
if len(sys.argv) > 1 and '--list' in sys.argv:
    for n, e in CONFIGS: print(n, e)
    sys.exit(0)
if only: CONFIGS = [c for c in CONFIGS if c[0] in only]

ENV0 = {k: v for k, v in os.environ.items() if not k.startswith('PS3RECOMP_') and not k.startswith('BTH_') and not k.startswith('DELTA_')}
ENV0['BTH_ALARM_S'] = os.environ.get('BTH_ALARM_S', '100')
SIDE = re.compile(rb'^(vbuf_create|image_save)')

def run(binary, env, log, seed):
    e = dict(ENV0); e.update(env)
    t0 = time.time()
    p = subprocess.run([binary, log, str(seed)], env=e, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    return p.returncode, p.stdout.decode('utf8', 'replace'), time.time() - t0

def split(path):
    main, side = [], []
    for ln in open(path, 'rb').read().splitlines(True):
        (side if SIDE.match(ln) else main).append(ln)
    return b''.join(main), b''.join(side)

res = {}                      # config -> [runs, same, bad, queued, hooks, mism, valid, draws, dedup, flushes]
ref_fail = 0; base_fail = 0; base_runs = 0
for seed in range(s_from, s_to + 1):
    rlog = f'{out}/ref.{seed}.log'
    rc, txt, _ = run(tbin, G, rlog, seed)
    if rc != 0: ref_fail += 1; print(f'seed {seed}: reference run rc={rc}'); continue
    rmain, rside = split(rlog)
    if base and group == 'plain':
        blog = f'{out}/base.{seed}.log'
        rc2, _, _ = run(base, {}, blog, seed)
        base_runs += 1
        if rc2 != 0 or open(blog, 'rb').read() != open(rlog, 'rb').read(): base_fail += 1; print(f'seed {seed}: harness off differs from the base test')
        else: os.remove(blog)
    for name, env in CONFIGS:
        r = res.setdefault(name, [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0])
        log = f'{out}/c.{seed}.log'
        try:
            rc, txt, dt = run(tbin, dict(G, **env), log, seed)
        except subprocess.TimeoutExpired:
            r[0] += 1; r[2] += 1; print(f'seed {seed} {name}: TIMEOUT'); continue
        r[0] += 1
        bt = 'PS3RECOMP_VK_BT' in env
        ok = rc == 0
        if ok:
            m, s = split(log)
            side = open(log + '.side', 'rb').read() if os.path.exists(log + '.side') else b''
            if bt:
                ok = (m == rmain) and (side == rside)
            else:
                ok = (m + s) == (rmain + rside) and open(log, 'rb').read() == open(rlog, 'rb').read()
        mm = re.search(r'rsx-replay\] exit.*?valid=(\d+).*?MISMATCH=(\d+)', txt)
        dr = re.search(r'rsx-replay\] exit draws=(\d+)', txt)
        if mm: r[5] += int(mm.group(2)); r[6] += int(mm.group(1))
        if dr: r[7] += int(dr.group(1))
        if 'PS3RECOMP_RSX_REPLAY' in env and (not mm or int(mm.group(2)) != 0): ok = False
        b = re.search(r'\[bth\] layer (\w+), (\d+) drain-end hooks, (\d+) records queued, (\d+) binds not resent, .*?, (\d+) shadow flushes, \d+ present records, (\d+) sparse binds, (\d+) depth tags', txt)
        if b: r[3] += int(b.group(3)); r[4] += int(b.group(2)); r[8] += int(b.group(4)); r[9] += int(b.group(5)); r[10] += int(b.group(6)); r[11] += int(b.group(7))
        if bt and b and b.group(1) != 'on': ok = False
        if group == 'sw' and bt and b and int(b.group(5)) == 0: ok = False      # the shadow flush record never ran
        if 'ThreadSanitizer' in txt: ok = False
        if ok: r[1] += 1
        else:
            r[2] += 1
            if not quiet: print(f'seed {seed} {name}: DIFFERENT (rc={rc}); output kept in {out}/fail.{seed}.{name}.txt')
            if len(firstbad) < 3: firstbad.append(f'seed {seed} {name} rc={rc}')
            open(f'{out}/fail.{seed}.{name}.txt', 'w').write(txt)
            continue
        for ext in ('', '.side'):
            if os.path.exists(log + ext): os.remove(log + ext)
    os.remove(rlog)
    if os.path.exists(rlog + '.side'): os.remove(rlog + '.side')

tot_runs = sum(v[0] for v in res.values()); tot_same = sum(v[1] for v in res.values()); tot_bad = sum(v[2] for v in res.values())
print(f'group {group}, seeds {s_from}..{s_to}')
if base and group == 'plain': print(f'  harness off vs the base test binary: {base_runs} runs, {base_fail} differ')
print(f'  {"config":28} {"runs":>5} {"same":>5} {"bad":>4} {"records":>9} {"hooks":>7} {"not-resent":>10} {"flushes":>8} {"sparse":>7} {"tags":>6} {"MISMATCH":>8} {"valid":>7} {"draws":>7}')
for name, _ in CONFIGS:
    v = res.get(name)
    if not v: continue
    print(f'  {name:28} {v[0]:5} {v[1]:5} {v[2]:4} {v[3]:9} {v[4]:7} {v[8]:10} {v[9]:8} {v[10]:7} {v[11]:6} {v[5]:8} {v[6]:7} {v[7]:7}')
if firstbad: print('  first differences: ' + '; '.join(firstbad))
print(f'  TOTAL {tot_runs} runs, {tot_same} identical, {tot_bad} different, reference failures {ref_fail}')
sys.exit(1 if (tot_bad or ref_fail or base_fail) else 0)
